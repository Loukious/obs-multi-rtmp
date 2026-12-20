#include "tiktok-chat-dock.h"
#include "chat-overlay-server.h"
#include "platform-chat.h"
#include "tiktok-dock-size.h"
#include "tiktok-native/live_chat.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <obs.hpp>
#include <util/bmem.h>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QQueue>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace {
constexpr int historyLimit = 300;
constexpr int maxTickDisplay = 40;
constexpr int seenLimit = 2000;

QString DefaultChatConfigPath()
{
    char* path = obs_module_config_path("chat-channels.json");
    if (!path) return {};
    const QString result = QString::fromUtf8(path);
    bfree(path);
    return result;
}

QColor PlatformBadgeColor(ChatPlatform platform)
{
    switch (platform) {
    case ChatPlatform::TikTok: return QColor(QStringLiteral("#fe2c55"));
    case ChatPlatform::Twitch: return QColor(QStringLiteral("#a970ff"));
    case ChatPlatform::Kick: return QColor(QStringLiteral("#53fc18"));
    }
    return QColor(QStringLiteral("#fe2c55"));
}

struct RenderedLine {
    QString stamp;
    QString roomLabel; // empty in single-room view
    ChatPlatform platform = ChatPlatform::TikTok;
    QString name;
    QString userColor;
    QString body;
    bool gift = false;
    bool like = false;
};

void AppendStyledLine(QTextCursor& cursor, const RenderedLine& line, bool first)
{
    if (!first) cursor.insertText(QStringLiteral("\n"));

    QTextCharFormat dimFmt;
    dimFmt.setForeground(QColor(QStringLiteral("#9aa0a6")));
    cursor.insertText(QStringLiteral("[%1] ").arg(line.stamp), dimFmt);

    if (!line.roomLabel.isEmpty()) {
        QTextCharFormat platFmt;
        platFmt.setForeground(PlatformBadgeColor(line.platform));
        platFmt.setFontWeight(QFont::DemiBold);
        cursor.insertText(QStringLiteral("[%1] ").arg(line.roomLabel), platFmt);
    }

    if (line.gift || line.like) {
        QTextCharFormat iconFmt;
        iconFmt.setForeground(QColor(line.gift ? QStringLiteral("#f5b041") : QStringLiteral("#fe2c55")));
        cursor.insertText(line.gift ? QStringLiteral("🎁 ") : QStringLiteral("♥ "), iconFmt);
    }

    QTextCharFormat userFmt;
    userFmt.setForeground(QColor(line.userColor));
    userFmt.setFontWeight(QFont::Bold);
    cursor.insertText(line.name, userFmt);

    QTextCharFormat bodyFmt;
    if (line.gift) {
        bodyFmt.setForeground(QColor(QStringLiteral("#f5b041")));
        bodyFmt.setFontWeight(QFont::DemiBold);
    } else if (line.like) {
        bodyFmt.setForeground(QColor(QStringLiteral("#ff8aa1")));
        bodyFmt.setFontWeight(QFont::DemiBold);
    }
    cursor.insertText(line.body, bodyFmt);
}

void AppendStyledBatch(QPlainTextEdit* edit, const QList<RenderedLine>& lines, bool emptyBefore)
{
    if (lines.isEmpty()) return;
    QTextCursor cursor(edit->document());
    cursor.movePosition(QTextCursor::End);
    cursor.beginEditBlock();
    for (int i = 0; i < lines.size(); ++i)
        AppendStyledLine(cursor, lines[i], emptyBefore && i == 0);
    cursor.endEditBlock();
}

bool AddOverlayBrowserSourceToScene(const QString& url, const char* sourceName = "Stream Chat Overlay")
{
    if (url.isEmpty()) return false;
    OBSSourceAutoRelease current(obs_frontend_get_current_scene());
    if (!current) return false;
    auto* scene = obs_scene_from_source(current);
    if (!scene) return false;

    if (obs_sceneitem_t* existing = obs_scene_find_source(scene, sourceName)) {
        obs_source_t* src = obs_sceneitem_get_source(existing);
        if (src) {
            OBSDataAutoRelease settings(obs_source_get_settings(src));
            obs_data_set_string(settings, "url", url.toUtf8().constData());
            obs_source_update(src, settings);
            obs_sceneitem_set_visible(existing, true);
            return true;
        }
    }

    OBSDataAutoRelease settings(obs_data_create());
    obs_data_set_string(settings, "url", url.toUtf8().constData());
    obs_data_set_int(settings, "width", 420);
    obs_data_set_int(settings, "height", 600);
    obs_data_set_bool(settings, "shutdown", false);
    OBSSourceAutoRelease source(obs_source_create("browser_source", sourceName, settings, nullptr));
    if (!source) return false;
    obs_scene_add(scene, source);
    return true;
}

class ChatChannelsDialog : public QDialog {
    ChatDockConfig& config_;
    ChatOverlayServer& overlayServer_;
    std::function<void(const ExternalChatChannel&)> onAdd_;
    std::function<void(const ExternalChatChannel&)> onRemove_;
    std::function<void()> onSettingsChanged_;
    std::function<void()> onTestReactions_;

    QListWidget* list_ = new QListWidget(this);
    QComboBox* platform_ = new QComboBox(this);
    QLineEdit* username_ = new QLineEdit(this);
    QPushButton* addButton_ = new QPushButton(obs_module_text("Chat.AddChannel"), this);
    QPushButton* removeButton_ = new QPushButton(obs_module_text("Chat.RemoveChannel"), this);
    QLabel* error_ = new QLabel(this);

    // Overlay tab widgets
    QCheckBox* overlayEnabled_ = nullptr;
    QSpinBox* overlayPort_ = nullptr;
    QLineEdit* overlayUrl_ = nullptr;
    QPushButton* copyUrl_ = nullptr;
    QPushButton* addScene_ = nullptr;
    QPushButton* addAlertsScene_ = nullptr;
    QSpinBox* fontSize_ = nullptr;
    QCheckBox* showIcons_ = nullptr;
    QCheckBox* showTimestamps_ = nullptr;
    QCheckBox* showGifts_ = nullptr;
    QCheckBox* showLikes_ = nullptr;
    QCheckBox* showFloatingHearts_ = nullptr;
    QCheckBox* showJoins_ = nullptr;
    QSpinBox* fadeSeconds_ = nullptr;
    QSlider* bgOpacity_ = nullptr;

    // Sound tab widgets
    QCheckBox* soundEnabled_ = nullptr;
    QComboBox* soundTone_ = nullptr;
    QWidget* customWavRow_ = nullptr;
    QLineEdit* customWavEdit_ = nullptr;
    QSlider* soundVolume_ = nullptr;
    QLabel* soundVolumeLabel_ = nullptr;
    QSpinBox* soundCooldown_ = nullptr;

    void RefreshList()
    {
        list_->clear();
        for (const auto& channel : config_.channels) {
            auto* item = new QListWidgetItem(channel.Label(), list_);
            item->setData(Qt::UserRole, channel.Id());
        }
        removeButton_->setEnabled(list_->currentRow() >= 0);
    }

    void AddCurrent()
    {
        const auto platform = static_cast<ChatPlatform>(platform_->currentData().toInt());
        const auto normalized = NormalizeChatUsername(platform, username_->text());
        if (normalized.isEmpty()) {
            error_->setText(obs_module_text("Chat.InvalidUsername"));
            error_->show();
            return;
        }
        ExternalChatChannel channel{platform, normalized};
        if (config_.channels.contains(channel)) {
            error_->setText(obs_module_text("Chat.DuplicateChannel"));
            error_->show();
            return;
        }
        error_->hide();
        config_.channels.push_back(channel);
        username_->clear();
        RefreshList();
        if (onAdd_) onAdd_(channel);
    }

    void RemoveSelected()
    {
        const int row = list_->currentRow();
        if (row < 0 || row >= config_.channels.size()) return;
        const auto removed = config_.channels.takeAt(row);
        error_->hide();
        RefreshList();
        if (onRemove_) onRemove_(removed);
    }

    void ApplyOverlayAndSound()
    {
        config_.overlay.enabled = overlayEnabled_->isChecked();
        config_.overlay.port = overlayPort_->value();
        config_.overlay.fontSize = fontSize_->value();
        config_.overlay.showIcons = showIcons_->isChecked();
        config_.overlay.showTimestamps = showTimestamps_->isChecked();
        config_.overlay.showGifts = showGifts_->isChecked();
        config_.overlay.showLikes = showLikes_->isChecked();
        config_.overlay.showFloatingHearts = showFloatingHearts_->isChecked();
        config_.overlay.showJoins = showJoins_->isChecked();
        config_.overlay.fadeSeconds = fadeSeconds_->value();
        config_.overlay.bgOpacity = bgOpacity_->value();

        config_.sound.enabled = soundEnabled_->isChecked();
        config_.sound.toneHz = soundTone_->currentData().toInt();
        config_.sound.customWavPath = customWavEdit_->text().trimmed();
        config_.sound.volume = soundVolume_->value();
        config_.sound.cooldownSeconds = soundCooldown_->value();

        customWavRow_->setVisible(config_.sound.toneHz == 0);
        soundVolumeLabel_->setText(QStringLiteral("%1%").arg(config_.sound.volume));

        if (onSettingsChanged_) onSettingsChanged_();
        const QString url = overlayServer_.Url();
        overlayUrl_->setText(url.isEmpty() ? obs_module_text("Chat.OverlayStopped") : url);
        copyUrl_->setEnabled(!url.isEmpty());
        addScene_->setEnabled(!url.isEmpty());
        addAlertsScene_->setEnabled(!url.isEmpty());
    }

public:
    ChatChannelsDialog(ChatDockConfig& config, ChatOverlayServer& overlayServer,
        std::function<void(const ExternalChatChannel&)> onAdd,
        std::function<void(const ExternalChatChannel&)> onRemove,
        std::function<void()> onSettingsChanged,
        std::function<void()> onTestReactions,
        int initialTab,
        QWidget* parent)
        : QDialog(parent), config_(config), overlayServer_(overlayServer),
          onAdd_(std::move(onAdd)), onRemove_(std::move(onRemove)),
          onSettingsChanged_(std::move(onSettingsChanged)),
          onTestReactions_(std::move(onTestReactions))
    {
        setObjectName("chatChannelsDialog");
        setWindowTitle(obs_module_text("Chat.SettingsTitle"));
        setModal(true);
        resize(440, 380);

        auto* root = new QVBoxLayout(this);
        auto* tabs = new QTabWidget(this);
        tabs->setObjectName("chatSettingsTabs");

        // --- Tab 1: Platforms ---
        auto* platformsTab = new QWidget(tabs);
        auto* pLayout = new QVBoxLayout(platformsTab);
        auto* hint = new QLabel(obs_module_text("Chat.SettingsHint"), platformsTab);
        hint->setWordWrap(true);
        pLayout->addWidget(hint);

        auto* addRow = new QHBoxLayout;
        platform_->setObjectName("chatPlatformCombo");
        platform_->addItem(QStringLiteral("Twitch"), static_cast<int>(ChatPlatform::Twitch));
        platform_->addItem(QStringLiteral("Kick"), static_cast<int>(ChatPlatform::Kick));
        username_->setObjectName("chatUsernameEdit");
        username_->setPlaceholderText(obs_module_text("Chat.UsernamePlaceholder"));
        addButton_->setObjectName("chatAddChannel");
        addButton_->setAutoDefault(false);
        addRow->addWidget(platform_);
        addRow->addWidget(username_, 1);
        addRow->addWidget(addButton_);
        pLayout->addLayout(addRow);

        error_->setObjectName("chatChannelError");
        error_->setWordWrap(true);
        error_->setStyleSheet(QStringLiteral("color: #d9534f;"));
        error_->hide();
        pLayout->addWidget(error_);

        list_->setObjectName("chatChannelsList");
        pLayout->addWidget(list_, 1);

        auto* removeRow = new QHBoxLayout;
        removeButton_->setObjectName("chatRemoveChannel");
        removeButton_->setAutoDefault(false);
        removeButton_->setEnabled(false);
        removeRow->addWidget(removeButton_);
        removeRow->addStretch();
        pLayout->addLayout(removeRow);
        tabs->addTab(platformsTab, obs_module_text("Chat.TabPlatforms"));

        // --- Tab 2: Overlay ---
        auto* overlayTab = new QWidget(tabs);
        auto* oForm = new QFormLayout(overlayTab);
        overlayEnabled_ = new QCheckBox(obs_module_text("Chat.OverlayEnable"), overlayTab);
        overlayEnabled_->setObjectName("chatOverlayEnabled");
        overlayEnabled_->setChecked(config_.overlay.enabled);
        oForm->addRow(overlayEnabled_);

        auto* urlRow = new QHBoxLayout;
        overlayUrl_ = new QLineEdit(overlayTab);
        overlayUrl_->setObjectName("chatOverlayUrl");
        overlayUrl_->setReadOnly(true);
        copyUrl_ = new QPushButton(obs_module_text("Chat.OverlayCopy"), overlayTab);
        copyUrl_->setObjectName("chatOverlayCopy");
        copyUrl_->setAutoDefault(false);
        addScene_ = new QPushButton(obs_module_text("Chat.OverlayAddScene"), overlayTab);
        addScene_->setObjectName("chatOverlayAddScene");
        addScene_->setAutoDefault(false);
        addAlertsScene_ = new QPushButton(obs_module_text("Chat.OverlayAddAlertsScene"), overlayTab);
        addAlertsScene_->setObjectName("chatOverlayAddAlertsScene");
        addAlertsScene_->setAutoDefault(false);
        urlRow->addWidget(overlayUrl_, 1);
        urlRow->addWidget(copyUrl_);
        oForm->addRow(obs_module_text("Chat.OverlayUrl"), urlRow);
        auto* sceneBtnRow = new QHBoxLayout;
        sceneBtnRow->addWidget(addScene_);
        sceneBtnRow->addWidget(addAlertsScene_);
        oForm->addRow(QString(), sceneBtnRow);

        auto* testReactionsBtn = new QPushButton(obs_module_text("Chat.TestReactions"), overlayTab);
        testReactionsBtn->setObjectName("chatOverlayTestReactions");
        testReactionsBtn->setAutoDefault(false);
        oForm->addRow(QString(), testReactionsBtn);
        connect(testReactionsBtn, &QPushButton::clicked, this, [this] {
            if (onTestReactions_) onTestReactions_();
        });

        overlayPort_ = new QSpinBox(overlayTab);
        overlayPort_->setObjectName("chatOverlayPort");
        overlayPort_->setRange(1024, 65535);
        overlayPort_->setValue(config_.overlay.port);
        oForm->addRow(obs_module_text("Chat.OverlayPort"), overlayPort_);

        fontSize_ = new QSpinBox(overlayTab);
        fontSize_->setObjectName("chatOverlayFontSize");
        fontSize_->setRange(10, 36);
        fontSize_->setSuffix(QStringLiteral(" px"));
        fontSize_->setValue(config_.overlay.fontSize);
        oForm->addRow(obs_module_text("Chat.OverlayFontSize"), fontSize_);

        showIcons_ = new QCheckBox(obs_module_text("Chat.OverlayIcons"), overlayTab);
        showIcons_->setObjectName("chatOverlayShowIcons");
        showIcons_->setChecked(config_.overlay.showIcons);
        oForm->addRow(showIcons_);

        showTimestamps_ = new QCheckBox(obs_module_text("Chat.OverlayTimestamps"), overlayTab);
        showTimestamps_->setObjectName("chatOverlayShowTimestamps");
        showTimestamps_->setChecked(config_.overlay.showTimestamps);
        oForm->addRow(showTimestamps_);

        showGifts_ = new QCheckBox(obs_module_text("Chat.OverlayShowGifts"), overlayTab);
        showGifts_->setObjectName("chatOverlayShowGifts");
        showGifts_->setChecked(config_.overlay.showGifts);
        oForm->addRow(showGifts_);

        showLikes_ = new QCheckBox(obs_module_text("Chat.OverlayShowLikes"), overlayTab);
        showLikes_->setObjectName("chatOverlayShowLikes");
        showLikes_->setChecked(config_.overlay.showLikes);
        oForm->addRow(showLikes_);

        showFloatingHearts_ = new QCheckBox(obs_module_text("Chat.OverlayShowFloatingHearts"), overlayTab);
        showFloatingHearts_->setObjectName("chatOverlayShowFloatingHearts");
        showFloatingHearts_->setChecked(config_.overlay.showFloatingHearts);
        oForm->addRow(showFloatingHearts_);

        showJoins_ = new QCheckBox(obs_module_text("Chat.OverlayShowJoins"), overlayTab);
        showJoins_->setObjectName("chatOverlayShowJoins");
        showJoins_->setChecked(config_.overlay.showJoins);
        oForm->addRow(showJoins_);

        fadeSeconds_ = new QSpinBox(overlayTab);
        fadeSeconds_->setObjectName("chatOverlayFade");
        fadeSeconds_->setRange(0, 300);
        fadeSeconds_->setSpecialValueText(obs_module_text("Chat.OverlayNeverFade"));
        fadeSeconds_->setSuffix(QStringLiteral(" s"));
        fadeSeconds_->setValue(config_.overlay.fadeSeconds);
        oForm->addRow(obs_module_text("Chat.OverlayFade"), fadeSeconds_);

        bgOpacity_ = new QSlider(Qt::Horizontal, overlayTab);
        bgOpacity_->setObjectName("chatOverlayOpacity");
        bgOpacity_->setRange(0, 100);
        bgOpacity_->setValue(config_.overlay.bgOpacity);
        oForm->addRow(obs_module_text("Chat.OverlayOpacity"), bgOpacity_);
        tabs->addTab(overlayTab, obs_module_text("Chat.TabOverlay"));

        // --- Tab 3: Sound ---
        auto* soundTab = new QWidget(tabs);
        auto* sForm = new QFormLayout(soundTab);
        soundEnabled_ = new QCheckBox(obs_module_text("Chat.SoundEnable"), soundTab);
        soundEnabled_->setObjectName("chatSoundEnabled");
        soundEnabled_->setChecked(config_.sound.enabled);
        sForm->addRow(soundEnabled_);

        soundTone_ = new QComboBox(soundTab);
        soundTone_->setObjectName("chatSoundTone");
        soundTone_->addItem(obs_module_text("Chat.SoundMessenger"), 1);
        soundTone_->addItem(obs_module_text("Chat.SoundApple"), 2);
        soundTone_->addItem(obs_module_text("Chat.SoundSamsung"), 3);
        soundTone_->addItem(obs_module_text("Chat.SoundAndroid"), 4);
        soundTone_->addItem(obs_module_text("Chat.SoundBubble"), 5);
        soundTone_->addItem(obs_module_text("Chat.SoundCustomWav"), 0);
        const int toneIdx = soundTone_->findData(config_.sound.toneHz);
        soundTone_->setCurrentIndex(toneIdx >= 0 ? toneIdx : 0);
        sForm->addRow(obs_module_text("Chat.SoundTone"), soundTone_);

        customWavRow_ = new QWidget(soundTab);
        auto* wavLayout = new QHBoxLayout(customWavRow_);
        wavLayout->setContentsMargins(0, 0, 0, 0);
        customWavEdit_ = new QLineEdit(config_.sound.customWavPath, customWavRow_);
        customWavEdit_->setObjectName("chatSoundWavPath");
        auto* browseWav = new QPushButton(obs_module_text("Connection.Browse"), customWavRow_);
        browseWav->setAutoDefault(false);
        wavLayout->addWidget(customWavEdit_, 1);
        wavLayout->addWidget(browseWav);
        sForm->addRow(obs_module_text("Chat.SoundFile"), customWavRow_);

        auto* volRow = new QHBoxLayout;
        soundVolume_ = new QSlider(Qt::Horizontal, soundTab);
        soundVolume_->setObjectName("chatSoundVolume");
        soundVolume_->setRange(0, 100);
        soundVolume_->setValue(config_.sound.volume);
        soundVolumeLabel_ = new QLabel(QStringLiteral("%1%").arg(config_.sound.volume), soundTab);
        volRow->addWidget(soundVolume_, 1);
        volRow->addWidget(soundVolumeLabel_);
        sForm->addRow(obs_module_text("Chat.SoundVolume"), volRow);

        soundCooldown_ = new QSpinBox(soundTab);
        soundCooldown_->setObjectName("chatSoundCooldown");
        soundCooldown_->setRange(0, 30);
        soundCooldown_->setSuffix(QStringLiteral(" s"));
        soundCooldown_->setValue(config_.sound.cooldownSeconds);
        sForm->addRow(obs_module_text("Chat.SoundCooldown"), soundCooldown_);

        auto* testSound = new QPushButton(obs_module_text("Chat.SoundTest"), soundTab);
        testSound->setObjectName("chatSoundTest");
        testSound->setAutoDefault(false);
        sForm->addRow(QString(), testSound);
        tabs->addTab(soundTab, obs_module_text("Chat.TabSound"));
        if (initialTab >= 0 && initialTab < tabs->count())
            tabs->setCurrentIndex(initialTab);

        root->addWidget(tabs, 1);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
        root->addWidget(buttons);

        RefreshList();
        const QString url = overlayServer_.Url();
        overlayUrl_->setText(url.isEmpty() ? obs_module_text("Chat.OverlayStopped") : url);
        copyUrl_->setEnabled(!url.isEmpty());
        addScene_->setEnabled(!url.isEmpty());
        addAlertsScene_->setEnabled(!url.isEmpty());
        customWavRow_->setVisible(config_.sound.toneHz == 0);

        connect(addButton_, &QPushButton::clicked, this, [this] { AddCurrent(); });
        connect(username_, &QLineEdit::returnPressed, this, [this] { AddCurrent(); });
        connect(username_, &QLineEdit::textChanged, error_, &QWidget::hide);
        connect(removeButton_, &QPushButton::clicked, this, [this] { RemoveSelected(); });
        connect(list_, &QListWidget::currentRowChanged, this, [this](int row) {
            removeButton_->setEnabled(row >= 0);
        });
        connect(copyUrl_, &QPushButton::clicked, this, [this] {
            if (auto* cb = QApplication::clipboard()) cb->setText(overlayServer_.Url());
        });
        connect(addScene_, &QPushButton::clicked, this, [this] {
            if (!AddOverlayBrowserSourceToScene(overlayServer_.Url(), "Stream Chat Overlay"))
                QMessageBox::warning(this, obs_module_text("Chat.Title"), obs_module_text("Chat.OverlayAddFailed"));
        });
        connect(addAlertsScene_, &QPushButton::clicked, this, [this] {
            const QString base = overlayServer_.Url();
            if (!AddOverlayBrowserSourceToScene(base.isEmpty() ? QString() : (base + QStringLiteral("?mode=alerts")),
                    "Stream Reactions & Gifts Overlay"))
                QMessageBox::warning(this, obs_module_text("Chat.Title"), obs_module_text("Chat.OverlayAddFailed"));
        });
        connect(browseWav, &QPushButton::clicked, this, [this] {
            const auto path = QFileDialog::getOpenFileName(this, obs_module_text("Chat.SoundFile"),
                customWavEdit_->text(), QStringLiteral("WAV audio (*.wav)"));
            if (!path.isEmpty()) customWavEdit_->setText(path);
        });
        connect(testSound, &QPushButton::clicked, this, [this] {
            ApplyOverlayAndSound();
            PlayChatBeep(config_.sound);
        });

        const auto onChanged = [this] { ApplyOverlayAndSound(); };
        connect(overlayEnabled_, &QCheckBox::toggled, this, onChanged);
        connect(overlayPort_, qOverload<int>(&QSpinBox::valueChanged), this, onChanged);
        connect(fontSize_, qOverload<int>(&QSpinBox::valueChanged), this, onChanged);
        connect(showIcons_, &QCheckBox::toggled, this, onChanged);
        connect(showTimestamps_, &QCheckBox::toggled, this, onChanged);
        connect(showGifts_, &QCheckBox::toggled, this, onChanged);
        connect(showLikes_, &QCheckBox::toggled, this, onChanged);
        connect(showFloatingHearts_, &QCheckBox::toggled, this, onChanged);
        connect(showJoins_, &QCheckBox::toggled, this, onChanged);
        connect(fadeSeconds_, qOverload<int>(&QSpinBox::valueChanged), this, onChanged);
        connect(bgOpacity_, &QSlider::valueChanged, this, onChanged);
        connect(soundEnabled_, &QCheckBox::toggled, this, onChanged);
        connect(soundTone_, &QComboBox::currentIndexChanged, this, onChanged);
        connect(customWavEdit_, &QLineEdit::textChanged, this, onChanged);
        connect(soundVolume_, &QSlider::valueChanged, this, onChanged);
        connect(soundCooldown_, qOverload<int>(&QSpinBox::valueChanged), this, onChanged);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::accept);
    }
};

class ChatDock : public QWidget {
    struct QueuedMessage {
        quint64 sequence;
        TikTokChatMessage event;
    };

    // One lock preserves the observed arrival order across all room connections.
    struct Inbox {
        std::mutex mutex;
        quint64 sequence = 0;
    };

    struct Worker {
        std::atomic_bool stop{false};
        QList<QueuedMessage> pending;
        QString cursor, internalExt;
        TikTokChatStatus status = TikTokChatStatus::Connecting;
        int delay = 0;
    };

    struct Connection {
        std::shared_ptr<Worker> worker = std::make_shared<Worker>();
        std::future<void> thread;

        bool Done() const
        {
            return thread.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        }
    };

    struct Room {
        QString name;
        ChatPlatform platform = ChatPlatform::TikTok;
        QString channel;
        TikTokStudioAccountCredentials account;
        QString cursor, internalExt;
        QList<RenderedLine> lines;
        QSet<QString> seen;
        QQueue<QString> seenOrder;
        std::shared_ptr<Connection> connection;
        TikTokChatStatus status = TikTokChatStatus::Connecting;
        int delay = 0;
        bool failed = false;

        bool Remember(const QString& key)
        {
            if (key.isEmpty()) return true;
            if (seen.contains(key)) return false;
            seen.insert(key);
            seenOrder.enqueue(key);
            if (seenOrder.size() > seenLimit) seen.remove(seenOrder.dequeue());
            return true;
        }
    };

    QHash<QString, Room> rooms_;
    ChatDockConfig config_;
    QString configPath_;
    ChatOverlayServer overlay_;
    QList<RenderedLine> combined_;
    QComboBox* roomSelect_ = new QComboBox(this);
    QPushButton* reconnect_ = new QPushButton(obs_module_text("Chat.Reconnect"), this);
    QPushButton* overlays_ = new QPushButton(obs_module_text("Chat.OverlaysButton"), this);
    QToolButton* settings_ = new QToolButton(this);
    QLabel* status_ = new QLabel(obs_module_text("Chat.Idle"), this);
    QPlainTextEdit* transcript_ = new QPlainTextEdit(this);
    QPushButton* resumeScroll_ = new QPushButton(obs_module_text("Chat.ResumeScroll"), this);
    QLabel* joinBar_ = new QLabel(this);
    QTimer joinTimer_;
    QTimer poll_;
    decltype(&RunTikTokChat) runChat_;
    ExternalChatRunner runExternal_;
    std::shared_ptr<Inbox> inbox_ = std::make_shared<Inbox>();
    std::vector<std::shared_ptr<Connection>> retired_;
    std::chrono::steady_clock::time_point lastBeep_{};
    bool autoScroll_ = true;
    bool programmaticScroll_ = false;
    bool stopping_ = false;

    void ScrollToBottom()
    {
        auto* scroll = transcript_->verticalScrollBar();
        programmaticScroll_ = true;
        scroll->setValue(scroll->maximum());
        programmaticScroll_ = false;
    }

    QString CurrentRoom() const { return roomSelect_->currentData().toString(); }

    void ShowHistory()
    {
        const auto room = rooms_.constFind(CurrentRoom());
        const auto& source = room == rooms_.cend() ? combined_ : room->lines;
        programmaticScroll_ = true;
        transcript_->setUpdatesEnabled(false);
        transcript_->clear();
        AppendStyledBatch(transcript_, source, true);
        transcript_->setUpdatesEnabled(true);
        programmaticScroll_ = false;
        autoScroll_ = true;
        resumeScroll_->hide();
        ScrollToBottom();
        UpdateStatus();
    }

    void UpdateStatus()
    {
        reconnect_->setEnabled(!stopping_ && !rooms_.isEmpty());
        if (rooms_.isEmpty()) {
            status_->setText(obs_module_text(combined_.isEmpty() ? "Chat.Idle" : "Chat.Ended"));
            return;
        }
        auto room = rooms_.constFind(CurrentRoom());
        if (room == rooms_.cend() && rooms_.size() > 1) {
            const auto connected = std::count_if(rooms_.cbegin(), rooms_.cend(),
                [](const Room& item) { return item.status == TikTokChatStatus::Connected && !item.failed; });
            status_->setText(QString::fromUtf8(obs_module_text("Chat.RoomCount")).arg(connected).arg(rooms_.size()));
            return;
        }
        if (room == rooms_.cend()) room = rooms_.cbegin();
        if (room->failed) {
            status_->setText(obs_module_text("Chat.Error"));
        } else {
            switch (room->status) {
            case TikTokChatStatus::Connecting: status_->setText(obs_module_text("Chat.Loading")); break;
            case TikTokChatStatus::Connected: status_->setText(obs_module_text("Chat.Connected")); break;
            case TikTokChatStatus::Reconnecting:
                status_->setText(QString::fromUtf8(obs_module_text("Chat.Retrying")).arg(room->delay));
                break;
            }
        }
    }

    void ConnectRooms()
    {
        if (stopping_ || !isVisible()) return;
        for (auto it = rooms_.begin(); it != rooms_.end(); ++it) {
            auto& room = it.value();
            if (room.connection || room.failed) continue;
            auto connection = std::make_shared<Connection>();
            try {
                auto deliver = [worker = connection->worker, inbox = inbox_](TikTokChatBatch batch) {
                    std::lock_guard lock(inbox->mutex);
                    if (!batch.cursor.isEmpty()) worker->cursor = std::move(batch.cursor);
                    if (!batch.internalExt.isEmpty()) worker->internalExt = std::move(batch.internalExt);
                    for (auto& message : batch.messages)
                        worker->pending.push_back({++inbox->sequence, std::move(message)});
                    const auto overflow = worker->pending.size() - historyLimit;
                    if (overflow > 0) worker->pending.remove(0, overflow);
                };
                auto reportStatus = [worker = connection->worker, inbox = inbox_](TikTokChatStatus status, int delay) {
                    std::lock_guard lock(inbox->mutex);
                    worker->status = status;
                    worker->delay = delay;
                };
                if (room.platform == ChatPlatform::TikTok) {
                    connection->thread = std::async(std::launch::async, [run = runChat_, worker = connection->worker,
                        id = it.key(), account = room.account, cursor = room.cursor, ext = room.internalExt,
                        deliver = std::move(deliver), reportStatus = std::move(reportStatus)] {
                        run(account, id, cursor, ext, worker->stop, deliver, reportStatus);
                    });
                } else {
                    connection->thread = std::async(std::launch::async, [run = runExternal_, worker = connection->worker,
                        platform = room.platform, channel = room.channel, id = it.key(),
                        deliver = std::move(deliver), reportStatus = std::move(reportStatus)] {
                        run(platform, channel, id, worker->stop, deliver, reportStatus);
                    });
                }
            } catch (...) {
                room.failed = true;
                continue;
            }
            room.status = TikTokChatStatus::Connecting;
            room.connection = std::move(connection);
            if (!poll_.isActive()) poll_.start(100);
        }
    }

    void Reconnect()
    {
        const auto selected = CurrentRoom();
        for (auto it = rooms_.begin(); it != rooms_.end(); ++it) {
            if (!selected.isEmpty() && it.key() != selected) continue;
            it->failed = false;
            it->status = TikTokChatStatus::Connecting;
            if (it->connection) it->connection->worker->stop = true;
        }
        ConnectRooms();
        UpdateStatus();
    }

public:
    void OpenSettings(int initialTab = 0)
    {
        ChatChannelsDialog dialog(
            config_, overlay_,
            [this](const ExternalChatChannel& channel) {
                SaveChatDockConfig(configPath_, config_);
                AddExternal(channel);
            },
            [this](const ExternalChatChannel& channel) {
                SaveChatDockConfig(configPath_, config_);
                Remove(channel.Id());
            },
            [this] {
                SaveChatDockConfig(configPath_, config_);
                overlay_.UpdateSettings(config_.overlay);
            },
            [this] { SendTestReactions(); },
            initialTab,
            this);
        dialog.exec();
    }

    bool AddOverlayToScene(bool alertsOnly)
    {
        if (!config_.overlay.enabled || !overlay_.Running()) {
            config_.overlay.enabled = true;
            SaveChatDockConfig(configPath_, config_);
            overlay_.Start(config_.overlay);
        }
        const QString base = overlay_.Url();
        const QString url = alertsOnly && !base.isEmpty() ? (base + QStringLiteral("?mode=alerts")) : base;
        const char* sourceName = alertsOnly ? "Stream Reactions & Gifts Overlay" : "Stream Chat Overlay";
        const bool ok = AddOverlayBrowserSourceToScene(url, sourceName);
        if (!ok) {
            QMessageBox::warning(this, obs_module_text("Chat.Title"), obs_module_text("Chat.OverlayAddFailed"));
        }
        return ok;
    }

    void SendTestReactions()
    {
        if (!config_.overlay.enabled || !overlay_.Running()) {
            config_.overlay.enabled = true;
            SaveChatDockConfig(configPath_, config_);
            overlay_.Start(config_.overlay);
        }
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        const QString stamp = QDateTime::fromSecsSinceEpoch(now).toString("HH:mm:ss");
        const QString idBase = QString::number(QDateTime::currentMSecsSinceEpoch());
        const auto appendPreview = [&](const QString& name, const QString& color, const QString& dockBody,
            const QString& overlayText, bool gift, bool like, quint64 count, const QString& suffix) {
            const bool emptyBefore = transcript_->document()->isEmpty();
            RenderedLine line{stamp, QString(), ChatPlatform::TikTok, name, color, dockBody, gift, like};
            combined_.push_back(line);
            Trim(combined_);
            programmaticScroll_ = true;
            AppendStyledBatch(transcript_, {line}, emptyBefore);
            programmaticScroll_ = false;
            if (autoScroll_) ScrollToBottom();
            overlay_.PushMessage({
                QStringLiteral("test:%1:%2").arg(idBase, suffix),
                QStringLiteral("tiktok"),
                QStringLiteral("Preview"),
                name,
                color,
                overlayText,
                now,
                gift,
                like,
                false,
                count,
            });
        };
        appendPreview(QStringLiteral("TikTokViewer"), QStringLiteral("#70a1ff"),
            QStringLiteral(": Hello stream!"), QStringLiteral("Hello stream!"), false, false, 0, QStringLiteral("msg"));
        appendPreview(QStringLiteral("Supporter"), QStringLiteral("#ffa502"),
            QString::fromUtf8(obs_module_text("Chat.Gift")).arg(QStringLiteral("Rose ×5")),
            QStringLiteral("Rose ×5"), true, false, 5, QStringLiteral("gift"));
        appendPreview(QStringLiteral("Fan123"), QStringLiteral("#ff6b81"),
            QString::fromUtf8(obs_module_text("Chat.LikedCount")).arg(15),
            QStringLiteral("×15"), false, true, 15, QStringLiteral("like"));
        ShowJoinNotice(QStringLiteral("NewViewer"), QStringLiteral("#25f4ee"));
        overlay_.PushMessage({
            QStringLiteral("test:%1:join").arg(idBase),
            QStringLiteral("tiktok"),
            QStringLiteral("Preview"),
            QStringLiteral("NewViewer"),
            QStringLiteral("#25f4ee"),
            {},
            now,
            false,
            false,
            true,
            0,
        });
    }

private:
    void ShowJoinNotice(const QString& name, const QString& color)
    {
        if (!config_.overlay.showJoins) {
            joinBar_->hide();
            return;
        }
        joinBar_->setText(QStringLiteral("👋 <b style=\"color:%1\">%2</b> %3")
            .arg(color, name.toHtmlEscaped(), QString::fromUtf8(obs_module_text("Chat.Joined")).toHtmlEscaped()));
        joinBar_->show();
        joinTimer_.start(8000);
    }

    void MaybeBeep()
    {
        if (!config_.sound.enabled || config_.sound.volume <= 0) return;
        const auto now = std::chrono::steady_clock::now();
        if (lastBeep_.time_since_epoch().count() != 0 &&
            now - lastBeep_ < std::chrono::seconds(config_.sound.cooldownSeconds))
            return;
        lastBeep_ = now;
        PlayChatBeep(config_.sound);
    }

    void Poll()
    {
        struct Delivery {
            QString id;
            QList<QueuedMessage> messages;
            bool done;
        };
        const auto selected = CurrentRoom();
        QList<QPair<quint64, RenderedLine>> combinedMessages;
        QList<RenderedLine> displayed;
        QList<Delivery> deliveries;
        {
            std::lock_guard lock(inbox_->mutex);
            for (auto it = rooms_.begin(); it != rooms_.end(); ++it) {
                auto& room = it.value();
                if (!room.connection) continue;
                auto& worker = *room.connection->worker;
                if (!worker.cursor.isEmpty()) room.cursor = std::exchange(worker.cursor, {});
                if (!worker.internalExt.isEmpty()) room.internalExt = std::exchange(worker.internalExt, {});
                if (!worker.stop) {
                    room.status = worker.status;
                    room.delay = worker.delay;
                }
                deliveries.push_back({it.key(), std::exchange(worker.pending, {}), room.connection->Done()});
            }
        }
        bool anyNew = false;
        std::optional<ChatOverlayMessage> latestJoin;
        bool latestJoinVisible = false;
        int tickLikes = 0;
        for (const auto& delivery : deliveries) {
            auto room = rooms_.find(delivery.id);
            if (room == rooms_.end()) continue;
            for (const auto& item : delivery.messages) {
                const auto& event = item.event;
                if (!event.room.isEmpty() && event.room != delivery.id) continue;
                const auto key = event.giftCombo.isEmpty() ? event.id : QStringLiteral("gift:") + event.giftCombo;
                if (!room->Remember(key)) continue;
                const auto name = event.name.isEmpty() ? QString::fromUtf8(obs_module_text("Chat.Viewer")) : event.name.simplified();
                const auto userColor = ResolveChatUsernameColor(name, event.color);
                if (event.join) {
                    // Coalesce joins: only render/push the latest viewer per 100ms tick.
                    latestJoin = ChatOverlayMessage{
                        event.id,
                        ChatPlatformKey(room->platform),
                        room->name,
                        name,
                        userColor,
                        {},
                        event.timestamp ? event.timestamp : QDateTime::currentSecsSinceEpoch(),
                        false,
                        false,
                        true,
                        0,
                    };
                    if (selected.isEmpty() || selected == delivery.id)
                        latestJoinVisible = true;
                    continue;
                }
                if (event.like) {
                    // Cap rapid like bursts to at most 3 events per 100ms tick to avoid flooding OBS/CEF.
                    if (++tickLikes > 3) continue;
                } else {
                    anyNew = true;
                }
                const auto time = event.timestamp ? QDateTime::fromSecsSinceEpoch(event.timestamp) : QDateTime::currentDateTime();
                const auto stamp = time.toString("HH:mm:ss");
                const auto cleanText = event.text.isEmpty() ? QString::fromUtf8(obs_module_text("Chat.AGift")) : event.text.simplified();
                QString body;
                if (event.gift) {
                    body = QString::fromUtf8(obs_module_text("Chat.Gift")).arg(cleanText);
                } else if (event.like) {
                    body = event.likeCount > 1
                        ? QString::fromUtf8(obs_module_text("Chat.LikedCount")).arg(event.likeCount)
                        : QString::fromUtf8(obs_module_text("Chat.Liked"));
                } else {
                    body = QStringLiteral(": %1").arg(event.text.simplified());
                }

                const bool showInDock = (!event.gift || config_.overlay.showGifts) && (!event.like || config_.overlay.showLikes);
                if (showInDock) {
                    RenderedLine roomLine{stamp, QString(), room->platform, name, userColor, body, event.gift, event.like};
                    room->lines.push_back(roomLine);
                    if (selected == delivery.id) displayed.push_back(roomLine);

                    RenderedLine combinedLine{stamp, room->name, room->platform, name, userColor, body, event.gift, event.like};
                    combinedMessages.push_back({item.sequence, combinedLine});
                }

                overlay_.PushMessage({
                    event.id,
                    ChatPlatformKey(room->platform),
                    room->name,
                    name,
                    userColor,
                    event.gift ? cleanText : event.text.simplified(),
                    event.timestamp ? event.timestamp : QDateTime::currentSecsSinceEpoch(),
                    event.gift,
                    event.like,
                    false,
                    event.likeCount,
                });
            }
            Trim(room->lines);
            if (delivery.done) {
                room->failed = !room->connection->worker->stop;
                try { room->connection->thread.get(); } catch (...) {}
                room->connection.reset();
            }
        }
        if (latestJoin) {
            if (latestJoinVisible) ShowJoinNotice(latestJoin->name, latestJoin->color);
            overlay_.PushMessage(*latestJoin);
        }

        std::sort(combinedMessages.begin(), combinedMessages.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& message : combinedMessages) {
            combined_.push_back(message.second);
            if (selected.isEmpty()) displayed.push_back(message.second);
        }
        Trim(combined_);
        if (!displayed.isEmpty()) {
            if (displayed.size() > maxTickDisplay)
                displayed.remove(0, displayed.size() - maxTickDisplay);
            auto* scroll = transcript_->verticalScrollBar();
            const int previous = scroll->value();
            const bool emptyBefore = transcript_->document()->isEmpty();
            const bool freezePaint = displayed.size() > 8;
            programmaticScroll_ = true;
            if (freezePaint) transcript_->setUpdatesEnabled(false);
            AppendStyledBatch(transcript_, displayed, emptyBefore);
            if (freezePaint) transcript_->setUpdatesEnabled(true);
            scroll->setValue(autoScroll_ ? scroll->maximum() : previous);
            programmaticScroll_ = false;
        }
        if (anyNew) MaybeBeep();

        const auto finished = std::remove_if(retired_.begin(), retired_.end(),
            [](const auto& connection) { return connection->Done(); });
        retired_.erase(finished, retired_.end());
        if (retired_.empty() && std::none_of(rooms_.cbegin(), rooms_.cend(),
                [](const Room& room) { return bool(room.connection); }))
            poll_.stop();
        ConnectRooms();
        UpdateStatus();
    }

    static void Trim(QList<RenderedLine>& lines)
    {
        const auto overflow = lines.size() - historyLimit;
        if (overflow > 0) lines.remove(0, overflow);
    }

    void CancelAll()
    {
        for (auto& room : rooms_)
            if (room.connection) room.connection->worker->stop = true;
    }

protected:
    void showEvent(QShowEvent* event) override
    {
        QWidget::showEvent(event);
        ConnectRooms();
        UpdateStatus();
    }

    void hideEvent(QHideEvent* event) override
    {
        QWidget::hideEvent(event);
        CancelAll();
    }

public:
    QSize sizeHint() const override
    {
        const auto margin = layout()->contentsMargins();
        const auto font = transcript_->fontMetrics();
        const auto controls = reconnect_->sizeHint();
        const auto overlayBtn = overlays_->sizeHint();
        const auto gear = settings_->sizeHint();
        const int transcriptWidth = font.averageCharWidth() * 44 + transcript_->verticalScrollBar()->sizeHint().width();
        const int roomControls = controls.width() + overlayBtn.width() + gear.width() + layout()->spacing() * 3 + roomSelect_->sizeHint().width();
        const int width = std::max({transcriptWidth, roomControls, status_->sizeHint().width()});
        const int height = std::max({controls.height(), overlayBtn.height(), gear.height(), roomSelect_->sizeHint().height()}) +
            status_->sizeHint().height() + font.lineSpacing() * 12 + layout()->spacing() * 2;
        return QSize(width + margin.left() + margin.right(), height + margin.top() + margin.bottom());
    }

    explicit ChatDock(decltype(&RunTikTokChat) run = RunTikTokChat,
        ExternalChatRunner runExternal = RunExternalPlatformChat,
        QString configPath = DefaultChatConfigPath(),
        bool startOverlay = true)
        : configPath_(std::move(configPath)), runChat_(run), runExternal_(runExternal)
    {
        auto layout = new QVBoxLayout(this);
        auto controls = new QHBoxLayout;
        roomSelect_->setAccessibleName(obs_module_text("Chat.Room"));
        roomSelect_->addItem(obs_module_text("Chat.AllRooms"), QString());
        roomSelect_->hide();
        overlays_->setObjectName("chatOverlays");
        overlays_->setToolTip(obs_module_text("Chat.OverlaysTooltip"));
        overlays_->setAutoDefault(false);
        auto* overlayMenu = new QMenu(overlays_);
        overlayMenu->addAction(obs_module_text("Chat.OverlayAddScene"), this, [this] { AddOverlayToScene(false); });
        overlayMenu->addAction(obs_module_text("Chat.OverlayAddAlertsScene"), this, [this] { AddOverlayToScene(true); });
        overlayMenu->addSeparator();
        overlayMenu->addAction(obs_module_text("Chat.TestReactions"), this, [this] { SendTestReactions(); });
        overlayMenu->addAction(obs_module_text("Chat.OverlaySettingsMenu"), this, [this] { OpenSettings(1); });
        overlays_->setMenu(overlayMenu);

        settings_->setObjectName("chatSettings");
        settings_->setText(QStringLiteral("\u2699"));
        settings_->setToolTip(obs_module_text("Chat.Settings"));
        settings_->setAccessibleName(obs_module_text("Chat.Settings"));
        settings_->setAutoRaise(true);
        controls->addWidget(roomSelect_, 1);
        controls->addWidget(reconnect_);
        controls->addWidget(overlays_);
        controls->addWidget(settings_);
        layout->addLayout(controls);
        status_->setWordWrap(true);
        layout->addWidget(status_);
        transcript_->setReadOnly(true);
        transcript_->setAccessibleName(obs_module_text("Chat.Title"));
        transcript_->setMaximumBlockCount(historyLimit);
        layout->addWidget(transcript_, 1);
        resumeScroll_->setObjectName("chatResumeScroll");
        resumeScroll_->setAutoDefault(false);
        resumeScroll_->hide();
        layout->addWidget(resumeScroll_);
        auto* vScroll = transcript_->verticalScrollBar();
        connect(vScroll, &QScrollBar::valueChanged, this, [this, vScroll](int value) {
            if (programmaticScroll_) return;
            autoScroll_ = value >= vScroll->maximum() - 2;
            resumeScroll_->setVisible(!autoScroll_);
        });
        connect(vScroll, &QScrollBar::rangeChanged, this, [this](int, int) {
            if (autoScroll_) ScrollToBottom();
        });
        connect(resumeScroll_, &QPushButton::clicked, this, [this] {
            autoScroll_ = true;
            resumeScroll_->hide();
            ScrollToBottom();
        });
        joinBar_->setObjectName("chatJoinBar");
        joinBar_->setTextFormat(Qt::RichText);
        joinBar_->setStyleSheet(QStringLiteral(
            "QLabel { padding: 4px 8px; border-radius: 6px; background: rgba(37, 244, 238, 0.12); "
            "border-left: 3px solid #25f4ee; color: #e8eaed; }"));
        joinBar_->hide();
        layout->addWidget(joinBar_);
        joinTimer_.setSingleShot(true);
        connect(&joinTimer_, &QTimer::timeout, joinBar_, &QWidget::hide);
        reconnect_->setEnabled(false);
        connect(reconnect_, &QPushButton::clicked, this, [this] { Reconnect(); });
        connect(settings_, &QToolButton::clicked, this, [this] { OpenSettings(); });
        connect(roomSelect_, &QComboBox::currentIndexChanged, this, [this] { ShowHistory(); });
        connect(&poll_, &QTimer::timeout, this, [this] { Poll(); });

        if (!configPath_.isEmpty()) {
            config_ = LoadChatDockConfig(configPath_);
            for (const auto& channel : config_.channels)
                AddExternal(channel);
        }
        if (startOverlay && config_.overlay.enabled)
            overlay_.Start(config_.overlay);
    }

    ~ChatDock() override
    {
        CancelAll();
        overlay_.Stop();
    }

    void Add(const QString& id, const QString& name, const TikTokStudioAccountCredentials& account)
    {
        if (stopping_ || id.isEmpty() || rooms_.contains(id)) return;
        if (rooms_.isEmpty()) {
            combined_.clear();
            transcript_->clear();
        }
        const auto username = account.username.simplified();
        auto label = username.startsWith('@') ? username : QStringLiteral("@") + username;
        if (username.isEmpty()) {
            label = name.simplified();
            if (label.isEmpty()) label = id;
        }
        if (std::any_of(rooms_.cbegin(), rooms_.cend(), [&](const Room& room) { return room.name == label; }))
            label += QStringLiteral(" (%1)").arg(id);
        Room room;
        room.name = label;
        room.platform = ChatPlatform::TikTok;
        room.account = account;
        rooms_.insert(id, std::move(room));
        roomSelect_->addItem(label, id);
        roomSelect_->setVisible(rooms_.size() > 1);
        ConnectRooms();
        UpdateStatus();
    }

    void AddExternal(const ExternalChatChannel& channel)
    {
        const QString id = channel.Id();
        if (stopping_ || id.isEmpty() || rooms_.contains(id)) return;
        if (rooms_.isEmpty()) {
            combined_.clear();
            transcript_->clear();
        }
        Room room;
        room.name = channel.Label();
        room.platform = channel.platform;
        room.channel = channel.username;
        rooms_.insert(id, std::move(room));
        roomSelect_->addItem(channel.Label(), id);
        roomSelect_->setVisible(rooms_.size() > 1);
        ConnectRooms();
        UpdateStatus();
    }

    void Remove(const QString& id)
    {
        const auto room = rooms_.find(id);
        if (room == rooms_.end()) return;
        if (room->connection) {
            room->connection->worker->stop = true;
            retired_.push_back(std::move(room->connection));
        }
        const bool selected = CurrentRoom() == id;
        rooms_.erase(room);
        {
            const QSignalBlocker block(roomSelect_);
            roomSelect_->removeItem(roomSelect_->findData(id));
            if (selected || rooms_.size() <= 1) roomSelect_->setCurrentIndex(0);
        }
        roomSelect_->setVisible(rooms_.size() > 1);
        if (selected || rooms_.size() <= 1) ShowHistory();
        else UpdateStatus();
    }

    void Stop()
    {
        stopping_ = true;
        CancelAll();
        overlay_.Stop();
        reconnect_->setEnabled(false);
    }
};

QPointer<ChatDock> dock;
}

void RegisterTikTokChatDock()
{
    auto widget = std::make_unique<ChatDock>();
    if (obs_frontend_add_dock_by_id("obs-multi-rtmp-tiktok-chat", obs_module_text("Chat.Title"), widget.get())) {
        TrackTikTokDockSize(widget.get());
        dock = widget.release();
    }
}

void AddTikTokChatRoom(const QString& id, const QString& name, const TikTokStudioAccountCredentials& account)
{
    if (dock) dock->Add(id, name, account);
}

void RemoveTikTokChatRoom(const QString& id)
{
    if (dock) dock->Remove(id);
}

void StopTikTokChatDock()
{
    if (dock) dock->Stop();
}

bool AddChatOverlayToCurrentScene(bool alertsOnly)
{
    return dock ? dock->AddOverlayToScene(alertsOnly) : false;
}

void SendTestChatReactions()
{
    if (dock) dock->SendTestReactions();
}

void OpenChatOverlaySettings()
{
    if (dock) dock->OpenSettings(1);
}

#ifdef TIKTOK_NATIVE_TESTING
QWidget* MakeTikTokChatDockForTest(decltype(&RunTikTokChat) run)
{
    auto widget = new ChatDock(run, RunExternalPlatformChat, QString(), false);
    dock = widget;
    return widget;
}

QWidget* MakeMultiPlatformChatDockForTest(decltype(&RunTikTokChat) runTikTok,
    ExternalChatRunner runExternal, const QString& configPath)
{
    auto widget = new ChatDock(runTikTok, runExternal, configPath, true);
    dock = widget;
    return widget;
}
#endif
