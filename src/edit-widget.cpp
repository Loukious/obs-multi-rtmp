#include "edit-widget.h"
#include "output-config.h"
#include "output-scene.h"
#include "connection-settings.h"
#include "layout-scene.h"
#include "json-util.hpp"
#include "obs.hpp"
#include <QMenu>
#include <QTabWidget>
#include <qevent.h>
#include <QComboBox>
#include <QStandardItemModel>
#include <QSignalBlocker>

#include <regex>

#include "obs-properties-widget.h"
#include "helpers.h"
#include "protocols.h"
#include "dual-layout-widget.h"
#include "streaming-video-encoder.h"
#include <QDialogButtonBox>
#include <QMessageBox>

static std::optional<int> ParseStringToInt(const QString& str) {
    try {
        return std::stoi(tostdu8(str));
    }
    catch(...)
    {
        return {};
    }
}


static nlohmann::json to_json(obs_data* data) {
    if (!data)
        return {};
    auto jsonstr = obs_data_get_json(data);
    if (!jsonstr)
        return {};
    try {
        return nlohmann::json::parse(jsonstr);
    }
    catch (...) {
        return {};
    }
}

static OBSData from_json(nlohmann::json j) {
    if (j.type() == nlohmann::json::value_t::null)
        return OBSDataAutoRelease(obs_data_create()).Get();
    
    auto jstr = j.dump();
    OBSData r = obs_data_create_from_json(jstr.c_str());
    if (!r)
        return {};
    obs_data_release(r);
    return r;
}

static obs_properties* AddBF(obs_properties* p) {
    auto bfp = obs_properties_get(p, "bf");
    if (!bfp) {
        bfp = obs_properties_get(p, "bframes");
        if (!bfp)
            obs_properties_add_int(p, "bf", obs_module_text("BFrames"), 0, 16, 1);
    }
    return p;
}

bool EditLayoutEncoder(QWidget* parent, const std::string& id, nlohmann::json& params, int& bitrate, bool audio)
{
    OBSPropertiesPtr properties(obs_get_encoder_properties(id.c_str()), obs_properties_destroy);
    if (!properties) { QMessageBox::warning(parent, obs_module_text("Encoder"), obs_module_text("Dual.Error.Encoder")); return false; }
    OBSDataAutoRelease settings = obs_encoder_defaults(id.c_str());
    if (!settings) settings = obs_data_create();
    if (!audio) { obs_data_set_string(settings, "rate_control", "CBR"); obs_data_set_int(settings, "keyint_sec", 2); }
    OBSData saved = from_json(params); obs_data_apply(settings, saved); obs_data_set_int(settings, "bitrate", bitrate);
    QDialog dialog(parent); dialog.setWindowTitle(obs_encoder_get_display_name(id.c_str()));
    auto layout = new QVBoxLayout(&dialog);
    auto scroll = new QScrollArea(&dialog); scroll->setWidgetResizable(true);
    obs_data_addref(settings);
    auto widget = createPropertyWidget(properties, settings, scroll);
    scroll->setWidget(widget); layout->addWidget(scroll);
    auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.resize(620, 580);
    if (dialog.exec() != QDialog::Accepted) return false;
    widget->Save(); params = to_json(settings); bitrate = static_cast<int>(obs_data_get_int(settings, "bitrate"));
    return true;
}

class ContentSizeTabWidget: public QTabWidget {
public:
    using QTabWidget::QTabWidget;

    QSize sizeHint() const override {
        return CalculateTabSize([](QWidget* widget) { return widget->sizeHint(); });
    }

    QSize minimumSizeHint() const override {
        return CalculateTabSize([](QWidget* widget) { return widget->minimumSizeHint(); });
    }

    bool hasHeightForWidth() const override {
        return currentWidget() && currentWidget()->hasHeightForWidth();
    }

    int heightForWidth(int width) const override {
        const int frame = style()->pixelMetric(QStyle::PM_DefaultFrameWidth, nullptr, this) * 2;
        const int barWidth = tabPosition() == West || tabPosition() == East ? tabBar()->sizeHint().width() : 0;
        return CalculateTabSize([=](QWidget* widget) {
            auto hint = widget->sizeHint();
            if (widget->hasHeightForWidth())
                hint.setHeight(widget->heightForWidth((std::max)(0, width - frame - barWidth)));
            return hint;
        }).height();
    }

private:
    template<class T>
    QSize CalculateTabSize(T getWidgetSize) const {
        auto current = currentWidget();
        auto bar = tabBar();
        if (!current || !bar)
            return QTabWidget::sizeHint();

        auto pageSize = getWidgetSize(current);
        if (!pageSize.isValid())
            pageSize = current->sizeHint();

        auto tabSize = bar->sizeHint();
        auto result = pageSize;
        switch (tabPosition()) {
        case QTabWidget::West:
        case QTabWidget::East:
            result.rwidth() += tabSize.width();
            result.setHeight((std::max)(result.height(), tabSize.height()));
            break;
        case QTabWidget::North:
        case QTabWidget::South:
        default:
            result.setWidth((std::max)(result.width(), tabSize.width()));
            result.rheight() += tabSize.height();
            break;
        }

        const int frame = style()->pixelMetric(QStyle::PM_DefaultFrameWidth, nullptr, this) * 2;
        result.rwidth() += frame;
        result.rheight() += frame;
        return result;
    }
};

class ContentSizeScrollArea: public QScrollArea {
public:
    using QScrollArea::QScrollArea;

    QSize sizeHint() const override {
        auto hint = viewportSizeHint();
        if (!hint.isValid())
            return QScrollArea::sizeHint();

        const int frame = frameWidth() * 2;
        hint.rwidth() += frame;
        hint.rheight() += frame;
        return hint;
    }

    QSize minimumSizeHint() const override {
        return QScrollArea::minimumSizeHint();
    }

protected:
    QSize viewportSizeHint() const override {
        auto content = widget();
        if (!content)
            return QScrollArea::viewportSizeHint();

        if (auto contentLayout = content->layout()) {
            auto hint = contentLayout->totalSizeHint();
            if (hint.isValid())
                return hint;
        }

        auto hint = content->sizeHint();
        if (hint.isValid())
            return hint;

        return QScrollArea::viewportSizeHint();
    }
};


// The reusable per-target editor. It owns every control of the "streaming
// settings" page but neither the scroll area nor the OK button, so it can be
// dropped into a plain dialog or into a master-detail dialog.
class EditTargetPanelImpl: public EditTargetPanel
{
    class PropertiesWidget: public QWidget {
    public:
        PropertiesWidget(std::function<void()> onContentSizeChanged, QWidget* parent)
            : QWidget(parent)
            , onContentSizeChanged_(std::move(onContentSizeChanged))
        {
            layout_ = new QGridLayout(this);
            layout_->setColumnStretch(0, 1);
            layout_->setContentsMargins(0, 0, 0, 0);
            layout_->setSizeConstraint(QLayout::SetMinAndMaxSize);
        }

        // owner of props and settings is transfered to the created widget
        void UpdateProperties(OBSPropertiesPtr props, obs_data* settings) {
            ResetWid();
            wid_ = createPropertyWidget(std::move(props), settings_ = settings, this);
            layout_->addWidget(wid_, 0, 0, 1, 1, Qt::AlignTop);
            wid_->SetGeometryChangeCallback(onContentSizeChanged_);
            NotifyContentSizeChanged();
        }

        void ClearProperties() {
            ResetWid();
            placeholder_ = new QWidget(this);
            layout_->addWidget(placeholder_, 0, 0, 1, 1);
            NotifyContentSizeChanged();
        }

        nlohmann::json Save() {
            if (!wid_ || !settings_)
                return {};
            wid_->Save();
            return to_json(settings_);
        }

    private:
        QGridLayout* layout_ = nullptr;
        QPropertiesWidget* wid_ = nullptr;
        QWidget* placeholder_ = nullptr;
        OBSData settings_;
        std::function<void()> onContentSizeChanged_;

        void ResetWid() {
            if (wid_) {
                // Destroy the old property widget outside of the current
                // event handler. Tearing down OBS property widgets in the
                // middle of a button/list signal can crash Qt while child
                // widgets are being removed.
                layout_->removeWidget(wid_);
                wid_->hide();
                wid_->deleteLater();
                wid_ = nullptr;
            }
            if (placeholder_) {
                layout_->removeWidget(placeholder_);
                placeholder_->hide();
                placeholder_->deleteLater();
                placeholder_ = nullptr;
            }
        }

        void NotifyContentSizeChanged() {
            layout_->activate();
            updateGeometry();
            adjustSize();
            if (onContentSizeChanged_)
                onContentSizeChanged_();
        }
    };

    MultiOutputConfig& globalConfig_;
    const GlobalEditSnapshot* snapshot_ = nullptr;
    OutputTargetConfigPtr config_;
    std::function<void()> onContentSizeChanged_;
    QTabWidget* outputSettingsTabs_ = nullptr;
    QGroupBox *singleVideo_ = nullptr, *singleAudio_ = nullptr;
    QWidget *videoPage_ = nullptr, *audioPage_ = nullptr;
    QGroupBox* videoGroup_ = nullptr;
    QGroupBox* audioGroup_ = nullptr;

    QLineEdit* name_ = 0;

    PropertiesWidget* serviceSettings_ = nullptr;
    PropertiesWidget* outputSettings_ = nullptr;
    std::string supported_video_encoders_;
    std::string supported_audio_encoders_;
    PropertiesWidget* videoEncoderSettings_ = nullptr;
    PropertiesWidget* audioEncoderSettings_ = nullptr;

    QComboBox* protocolSelector_ = 0;
    QLabel* protocolLabel_ = nullptr;
    ConnectionSettingsWidget* connectionSettings_ = nullptr;
    QComboBox* venc_ = 0;
    QComboBox* v_scene_ = 0;
    static constexpr int CanvasUuidRole = Qt::UserRole + 3;
    int regularVideoEncoderCount_ = 0;
    QLineEdit* v_resolution_ = 0;
    QComboBox* v_fpsdenumerator_ = 0;
    QLabel* v_share_notify_ = 0;

    QComboBox* aenc_ = 0;
    QComboBox* a_mixer_ = 0;
    QComboBox* a_vod_track_ = nullptr;
    QLabel* a_share_notify_ = 0;

    QCheckBox* syncStart_ = 0;
    QCheckBox* syncStop_ = 0;

    std::vector<std::string> EnumEncodersByCodec(const char* codec)
    {
        if (!codec)
            return {};

        std::vector<std::string> result;
        int i = 0;
        for(;;)
        {
            const char* encid;
            if (!obs_enum_encoder_types(i++, &encid))
                break;
            auto caps = obs_get_encoder_caps(encid);
            if (caps & OBS_ENCODER_CAP_DEPRECATED)
                continue;
            auto enc_codec = obs_get_encoder_codec(encid);
            if (strcmp(enc_codec, codec) == 0)
                result.emplace_back(encid);
        }
        return result;
    }


    template<class T>
    static std::optional<std::string> DuplicateConfig(MultiOutputConfig& global, std::list<T>& list, std::string oldid) {
        auto cfg = FindById(list, oldid);
        if (!cfg) {
            return {};
        }
        auto newid = global.GenerateId();
        auto newcfg = std::make_shared<typename T::element_type>(*cfg);
        newcfg->id = newid;
        list.push_back(newcfg);
        return newid;
    }


    void PopupShareMenu(bool isAudio) {
        auto menu = new QMenu(this);
        auto& global = globalConfig_;

        {
            auto action = menu->addAction(obs_module_text("NoShare"));
            QObject::connect(action, &QAction::triggered, [this, isAudio]() {
                auto& global = globalConfig_;
                if (isAudio) {
                    if (!config_->audioConfig.has_value())
                        return;
                    auto newid = DuplicateConfig(global, global.audioConfig, *config_->audioConfig);
                    if (!newid.has_value()) {
                        config_->audioConfig.reset();
                        return;
                    }
                    config_->audioConfig = *newid;
                }
                else {
                    if (!config_->videoConfig.has_value())
                        return;
                    auto newid = DuplicateConfig(global, global.videoConfig, *config_->videoConfig);
                    if (!newid.has_value()) {
                        config_->videoConfig.reset();
                        return;
                    }
                    config_->videoConfig = *newid;
                }
            });
        }

        std::unordered_map<std::string, std::string> items;
        for(auto& target: global.targets) {
            if (isAudio) {
                if (target->audioConfig.has_value()) {
                    auto id = *target->audioConfig;
                    auto it = items.find(id);
                    if (it != items.end()) {
                        it->second += ", " + target->name;
                    }
                    else {
                        items.insert(std::make_pair(id, target->name));
                    }
                }
            } else {
                if (target->videoConfig.has_value()) {
                    auto id = *target->videoConfig;
                    auto it = items.find(id);
                    if (it != items.end()) {
                        it->second += ", " + target->name;
                    }
                    else {
                        items.insert(std::make_pair(id, target->name));
                    }
                }
            }
        }

        for (auto& item : items) {
            auto action = menu->addAction(QString::fromUtf8(item.second));
            QObject::connect(action, &QAction::triggered, [=]() {
                if (isAudio)
                    config_->audioConfig = item.first;
                else
                    config_->videoConfig = item.first;
            });
        }

        menu->exec(QCursor::pos());
    }

    void NotifyContentSizeChanged() {
        if (outputSettingsTabs_) {
            for (int i = 0; i < outputSettingsTabs_->count(); ++i) {
                auto page = outputSettingsTabs_->widget(i);
                const auto policy = i == outputSettingsTabs_->currentIndex() ? QSizePolicy::Preferred : QSizePolicy::Ignored;
                page->setSizePolicy(policy, policy);
            }
            outputSettingsTabs_->updateGeometry();
        }
        if (onContentSizeChanged_)
            onContentSizeChanged_();
    }

    QTabWidget* CreateOutputSettingsWidget(QWidget* parent) {
        auto tab = new ContentSizeTabWidget(parent);
        outputSettingsTabs_ = tab;

        // service
        {
            serviceSettings_ = new PropertiesWidget([this]() { NotifyContentSizeChanged(); }, tab);
            updateServiceTab();
            connectionSettings_ = new ConnectionSettingsWidget(serviceSettings_, tab);
            connectionSettings_->SetContentChangedCallback([this] {
                if (singleVideo_) singleVideo_->setVisible(!connectionSettings_->ShowsDualLayout());
                if (singleAudio_) singleAudio_->setVisible(!connectionSettings_->ShowsDualLayout());
                NotifyContentSizeChanged();
            });
            connectionSettings_->SetLayoutPreview([this](const LayoutVideoConfig& config) { ShowLayoutPreview(config, this); });
            connectionSettings_->LayoutSettings()->editEncoder = [this](const std::string& id, nlohmann::json& params, int& bitrate, bool audio) {
                return EditLayoutEncoder(this, id, params, bitrate, audio);
            };
            tab->addTab(connectionSettings_, obs_module_text("Tab.Service"));
        }

        videoPage_ = new QWidget(tab); audioPage_ = new QWidget(tab);
        videoPage_->setObjectName("videoSettingsPage"); audioPage_->setObjectName("audioSettingsPage");
        for (auto page : {videoPage_, audioPage_}) { auto layout = new QVBoxLayout(page); layout->setAlignment(Qt::AlignTop); }
        videoPage_->layout()->addWidget(connectionSettings_->LayoutSettings()->VideoSettings());
        audioPage_->layout()->addWidget(connectionSettings_->LayoutSettings()->AudioSettings());
        tab->addTab(videoPage_, obs_module_text("VideoSettings"));
        tab->addTab(audioPage_, obs_module_text("AudioSettings"));

        // output
        {
            outputSettings_ = new PropertiesWidget([this]() { NotifyContentSizeChanged(); }, tab);
            updateOutputTab();
            tab->addTab(outputSettings_, obs_module_text("Tab.Output"));
        }

        QObject::connect(tab, &QTabWidget::currentChanged, [this, tab](int index) {
            if (tab->widget(index) == videoPage_) {
                if (connectionSettings_->ShowsDualLayout())
                    connectionSettings_->LayoutSettings()->RefreshCatalog();
                else if (v_scene_ && venc_)
                    RefreshSingleStreamingEncoders();
            }
            NotifyContentSizeChanged();
        });

        tab->setCurrentIndex(0);

        return tab;
    }

    void updateServiceTab()
    {
        // Keep the custom form intact while a TikTok method is selected.
        auto protocol_info = GetProtocolInfos()->GetInfo(config_->protocol.c_str());
        assert(protocol_info);
        if (!protocol_info) {
        	blog(LOG_ERROR, TAG "Invalid protocol \"%s\", maybe broken config file.", config_->protocol.c_str());
            protocol_info = GetProtocolInfos()->GetList();
        }

        auto service = obs_service_create(protocol_info->serviceId, ("tmp_service_" + config_->id).c_str(), from_json(config_->serviceParam), nullptr);
        OBSPropertiesPtr properties(obs_service_properties(service), [service](obs_properties_t* properties) {
            if (properties)
                obs_properties_destroy(properties);
            obs_service_release(service);
        });
        serviceSettings_->UpdateProperties(
            std::move(properties),
            obs_service_get_settings(service));
    }

    void updateOutputTab()
    {
        auto protocol_info = GetProtocolInfos()->GetInfo(config_->OutputProtocol());
        assert(protocol_info);
        if (!protocol_info) {
        	blog(LOG_ERROR, TAG "Invalid protocol \"%s\", maybe broken config file.", config_->protocol.c_str());
            protocol_info = GetProtocolInfos()->GetList();
        }

        auto output = obs_output_create(protocol_info->outputId, ("tmp_output_" + config_->id).c_str(), from_json(config_->outputParam), nullptr);
        OBSPropertiesPtr properties(obs_output_properties(output), [output](obs_properties_t* properties) {
            if (properties)
                obs_properties_destroy(properties);
            obs_output_release(output);
        });
        outputSettings_->UpdateProperties(
            std::move(properties),
            obs_output_get_settings(output));
        supported_audio_encoders_ = obs_output_get_supported_audio_codecs(output);
        supported_video_encoders_ = obs_output_get_supported_video_codecs(output);

        if (aenc_ && venc_) {
            // LoadEncoders() no longer touches the config, sync UI explicitly.
            LoadEncoders();
            LoadConfig();
            UpdateUI();
        }
    }

public:
    EditTargetPanelImpl(
        MultiOutputConfig& globalConfig,
        OutputTargetConfigPtr config,
        std::function<void()> onContentSizeChanged,
        const GlobalEditSnapshot* snapshot,
        QWidget* parent = 0)
        : QWidget(parent)
        , globalConfig_(globalConfig)
        , snapshot_(snapshot)
        , config_(std::move(config))
        , onContentSizeChanged_(std::move(onContentSizeChanged))
    {
        setSizePolicy(QSizePolicy::Policy::Preferred, QSizePolicy::Policy::Preferred);

        auto layout = new QVBoxLayout(this);
        layout->setAlignment(Qt::AlignTop);

        int currow = 0;
        {
            auto sublayout = new QGridLayout();
            sublayout->setColumnStretch(0, 0);
            sublayout->setColumnStretch(1, 1);
            sublayout->addWidget(new QLabel(obs_module_text("StreamingName"), this), 0, 0);
            sublayout->addWidget(name_ = new QLineEdit("", this), 0, 1);
            sublayout->addWidget(protocolLabel_ = new QLabel(obs_module_text("Protocol"), this), 1, 0);
            sublayout->addWidget(protocolSelector_ = new QComboBox(this), 1, 1);
            layout->addLayout(sublayout);
        }
        ++currow;

        {
            auto w = CreateOutputSettingsWidget(this);
            layout->addWidget(w);
        }
        ++currow;
        {
            {
                {
                    auto gp = videoGroup_ = singleVideo_ = new QGroupBox(obs_module_text("VideoSettings"), this);
                    gp->setObjectName("singleVideoSettings"); videoPage_->layout()->addWidget(gp);
                    auto encLayout = new QGridLayout();
                    int currow = 0;
                    {
                        int curcol = 0;
                        auto sublayout = new QHBoxLayout();
                        sublayout->addWidget(v_share_notify_ = new QLabel(gp), 1);
                        auto shareButton = new QPushButton(obs_module_text("Btn.EncoderShare"), gp);
                        sublayout->addWidget(shareButton);
                        encLayout->addLayout(sublayout, currow, curcol++, 1, 2);

                        QObject::connect(shareButton, &QPushButton::clicked, [this]() {
                            SaveConfig();
                            PopupShareMenu(false);
                            LoadConfig();
                            UpdateUI();
                        });
                    }
                    ++currow;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("VideoSource"), gp), currow, curcol++);
                        encLayout->addWidget(v_scene_ = new QComboBox(gp), currow, curcol++);
                        v_scene_->setObjectName("singleOutputScene");
                    }
                    ++currow;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("Encoder"), gp), currow, curcol++);
                        encLayout->addWidget(venc_ = new QComboBox(gp), currow, curcol++);
                        venc_->setObjectName("singleVideoEncoder");
                    }
                    ++currow;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("VideoResolution"), gp), currow, curcol++);
                        encLayout->addWidget(v_resolution_ = new QLineEdit("", gp), currow, curcol++);
                        v_resolution_->setPlaceholderText(obs_module_text("SameAsOBSNow"));
                    }
                    ++currow;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("VideoFPSDenumerator"), gp), currow, curcol++);
                        encLayout->addWidget(v_fpsdenumerator_ = new QComboBox(gp), currow, curcol++);
                    }
                    ++currow;
                    {
                        encLayout->addWidget(videoEncoderSettings_ = new PropertiesWidget([this]() { NotifyContentSizeChanged(); }, gp), currow, 0, 1, 2);
                    }
                    gp->setLayout(encLayout);
                }

                {
                    auto gp = audioGroup_ = singleAudio_ = new QGroupBox(obs_module_text("AudioSettings"), this);
                    gp->setObjectName("singleAudioSettings"); audioPage_->layout()->addWidget(gp);
                    auto encLayout = new QGridLayout();
                    encLayout->setColumnStretch(1, 1);
                    encLayout->setHorizontalSpacing(16);
                    encLayout->setVerticalSpacing(12);
                    int currow = 0;
                    {
                        int curcol = 0;
                        auto sublayout = new QHBoxLayout();
                        sublayout->addWidget(a_share_notify_ = new QLabel(gp), 1);
                        auto shareButton = new QPushButton(obs_module_text("Btn.EncoderShare"), gp);
                        sublayout->addWidget(shareButton);
                        encLayout->addLayout(sublayout, currow, curcol++, 1, 2);

                        QObject::connect(shareButton, &QPushButton::clicked, [this]() {
                            SaveConfig();
                            PopupShareMenu(true);
                            LoadConfig();
                            UpdateUI();
                        });
                    }
                    ++currow;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("Encoder"), gp), currow, curcol++);
                        encLayout->addWidget(aenc_ = new QComboBox(gp), currow, curcol++);
                        aenc_->setObjectName("singleAudioEncoder");
                        aenc_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
                        aenc_->setMinimumContentsLength(24);
                    }
                    ++currow;
                    const int NUM_MIXER_TRACKS = 6;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("AudioMixerID"), gp), currow, curcol++);
                        encLayout->addWidget(a_mixer_ = new QComboBox(gp), currow, curcol++);
                        a_mixer_->setObjectName("singleAudioTrack");

                        for(int i = 1; i <= NUM_MIXER_TRACKS; ++i)
                            a_mixer_->addItem(QString(std::to_string(i).c_str()), i - 1);
                    }
                    ++currow;
                    {
                        int curcol = 0;
                        encLayout->addWidget(new QLabel(obs_module_text("AudioVODTrack"), gp), currow, curcol++);
                        encLayout->addWidget(a_vod_track_ = new QComboBox(gp), currow, curcol++);

                        // Placeholder item for setting no VOD track
                        a_vod_track_->addItem("", -1);

                        for(int i = 1; i <= NUM_MIXER_TRACKS; ++i)
                            a_vod_track_->addItem(QString(std::to_string(i).c_str()), i - 1);
                    }
                    ++currow;
                    {
                        encLayout->addWidget(audioEncoderSettings_ = new PropertiesWidget([this]() { NotifyContentSizeChanged(); }, gp), currow, 0, 1, 2);
                    }
                    gp->setLayout(encLayout);
                }

                {
                    auto gp = new QGroupBox(obs_module_text("OtherSettings"), this);
                    gp->setObjectName("otherSettingsPage");
                    outputSettingsTabs_->addTab(gp, obs_module_text("OtherSettings"));
                    auto otherLayout = new QVBoxLayout(gp);
                    otherLayout->setSpacing(8);
                    otherLayout->addWidget(syncStart_ = new QCheckBox(obs_module_text("SyncStart"), gp));
                    otherLayout->addWidget(syncStop_ = new QCheckBox(obs_module_text("SyncStop"), gp));
                    otherLayout->addStretch();
                }

            }
        }
        ++currow;
        layout->setSizeConstraint(QLayout::SetMinimumSize);

        LoadProtocols();
        LoadFPSDenumerator();
        LoadEncoders();
        LoadScenes();

        LoadConfig();
        ConnectWidgetSignals();
        UpdateUI();
        UpdateEncoderEditability();
    }

    ~EditTargetPanelImpl() override
    {
        // Members are destroyed before ~QWidget deletes the children, and
        // child teardown can fire focus/layout callbacks that use them. Delete
        // the children here, while every member is still alive.
        onContentSizeChanged_ = nullptr;
        for (auto combo : { venc_, aenc_, v_scene_, protocolSelector_ })
            combo->blockSignals(true);

        for (auto child : findChildren<QWidget*>(Qt::FindDirectChildrenOnly))
            delete child;
    }

    void ConnectWidgetSignals()
    {
        connectionSettings_->SetMethodChangedCallback([this] {
            // Retain custom connection values while changing the active output protocol.
            SaveConfig();
            updateOutputTab();
            UpdateUI();
            NotifyContentSizeChanged();
        });
        QObject::connect(venc_, (void (QComboBox::*)(int)) &QComboBox::currentIndexChanged, [this](){
            SaveConfig();
            LoadConfig();
            UpdateUI();
        });
        QObject::connect(aenc_, (void (QComboBox::*)(int)) &QComboBox::currentIndexChanged, [this](){
            SaveConfig();
            LoadConfig();
            UpdateUI();
        });
        QObject::connect(v_scene_, (void (QComboBox::*)(int)) &QComboBox::currentIndexChanged, [this]() {
            const auto oldEncoder = venc_->currentData().toString();
            const auto canvasId = SingleCanvasId();
            auto encoder = oldEncoder;
            if (IsStreamingVideoEncoder(oldEncoder.toStdString())) {
                const auto automatic = QString::fromStdString(AutomaticStreamingVideoEncoderId(canvasId.toStdString()));
                if (canvasId.isEmpty()) encoder = QString::fromUtf8(OBS_STREAMING_ENC_PLACEHOLDER);
                else if (!oldEncoder.startsWith(automatic.chopped(4))) encoder = automatic;
            } else if (v_scene_->currentIndex() > 0 && IsSpecialEncoder(oldEncoder.toStdString())) {
                encoder = "";
            }
            RefreshSingleStreamingEncoders(encoder);
            const auto newEncoder = venc_->currentData().toString().toStdString();
            if (newEncoder != oldEncoder.toStdString())
                LoadVideoEncoderProperties(newEncoder, nlohmann::json::object());
            UpdateUI();
        });

        QObject::connect(protocolSelector_, (void (QComboBox::*)(int)) &QComboBox::currentIndexChanged, [this](){
            blog(LOG_DEBUG, "Changing protocol to %s", tostdu8(protocolSelector_->currentText()).c_str());
            SaveConfig();
            LoadConfig();
            UpdateUI();
            updateServiceTab();
            updateOutputTab();
        });
    }

    void LoadProtocols()
    {
        auto protocol_cur = GetProtocolInfos()->GetList();
        while(protocol_cur->protocol) {
            protocolSelector_->addItem(protocol_cur->label, protocol_cur->protocol);
            ++protocol_cur;
        }
    }

    int max_video_encoder_placeholder_index = 0;
    int max_audio_encoder_placeholder_index = 0;
    void LoadEncoders()
    {
        auto ui_text = [](auto id) {
            return std::string(obs_encoder_get_display_name(id.c_str())) + " [" + id + "]";
        };

        std::regex sp(";");
        {
            // Video encoders
            // Rebuilding emits currentIndexChanged; the handler would then
            // rewrite the config id and break encoder sharing.
            QSignalBlocker blocker(venc_);
            auto old_venc = venc_->currentData();
            std::sregex_token_iterator it(supported_video_encoders_.begin(), supported_video_encoders_.end(), sp, -1), itend;
            venc_->clear();
	        venc_->addItem(obs_module_text("SameAsOBS"), OBS_STREAMING_ENC_PLACEHOLDER);
	        venc_->addItem(obs_module_text("SameAsOBSRecording"), OBS_RECORDING_ENC_PLACEHOLDER);
            max_video_encoder_placeholder_index = venc_->count() - 1;

	        while(it != itend) {
                for(auto x : EnumEncodersByCodec(it->str().c_str()))
                    venc_->addItem(ui_text(x).c_str(), x.c_str());
                ++it;
            }
            auto idx = venc_->findData(old_venc);
            if (idx >= 0)
                venc_->setCurrentIndex(idx);
            regularVideoEncoderCount_ = venc_->count();
        }

        {
            // Audio encoders
            QSignalBlocker blocker(aenc_);
            auto old_aenc = aenc_->currentData();
            std::sregex_token_iterator it(supported_audio_encoders_.begin(), supported_audio_encoders_.end(), sp, -1), itend;
            aenc_->clear();
	        aenc_->addItem(obs_module_text("SameAsOBS"), OBS_STREAMING_ENC_PLACEHOLDER);
	        aenc_->addItem(obs_module_text("SameAsOBSRecording"), OBS_RECORDING_ENC_PLACEHOLDER);
            max_audio_encoder_placeholder_index = aenc_->count() - 1;
            
            while(it != itend) {
                for(auto x : EnumEncodersByCodec(it->str().c_str()))
                    aenc_->addItem(ui_text(x).c_str(), x.c_str());
                ++it;
            }
            auto idx = aenc_->findData(old_aenc);
            if (idx >= 0)
                aenc_->setCurrentIndex(idx);
        }
    }

    void LoadFPSDenumerator()
    {
        static const char* scales[] = {
            nullptr,
            (const char*)u8"1x",
            (const char*)u8"½x", 
            (const char*)u8"⅓x", 
            (const char*)u8"¼x", 
        };
        QSignalBlocker blocker(v_fpsdenumerator_);
        const int divisor = v_fpsdenumerator_->currentData().toInt();
        v_fpsdenumerator_->clear();
        obs_video_info ovi{};
        OBSCanvasAutoRelease canvas = obs_get_canvas_by_uuid(SingleCanvasId().toUtf8().constData());
        if (!ReadFollowCanvasVideo(canvas, ovi)) obs_get_video_info(&ovi);
        if (!ovi.fps_den) ovi.fps_den = 1;
        for(int i = 1; i <= 4; ++i) {
            auto fps = 1.0 * ovi.fps_num / ovi.fps_den / i;
            auto fps_decimal_part = (int)(fps * 100) - (int)((int)fps * 100);
            std::string strfps;
            if (fps_decimal_part)
                strfps = std::to_string((int)fps) + "." + std::to_string(fps_decimal_part);
            else
                strfps = std::to_string((int)fps);
            auto text = std::string(scales[i]) + " (" + strfps + " FPS)";
            v_fpsdenumerator_->addItem(text.c_str(), i);
        }
        v_fpsdenumerator_->setCurrentIndex(std::max(0, v_fpsdenumerator_->findData(divisor)));
    }

    void LoadScenes()
    {
        v_scene_->clear();
        v_scene_->addItem(obs_module_text("SameAsOBSScene"), "");
        // Enumerate native canvases, including Aitum Vertical. Display the
        // canvas in the label, but identify the selected scene by UUID.
        const auto catalog = ReadDualUiCatalog();
        for (const auto& canvas : catalog.liveCanvases) {
            v_scene_->addItem(QString::fromUtf8(obs_module_text("Dual.CanvasSource")).arg(canvas.name), canvas.name);
            v_scene_->setItemData(v_scene_->count() - 1, canvas.id, CanvasUuidRole);
        }
        for (const auto& choice : catalog.scenes) {
            OBSSourceAutoRelease source = obs_get_source_by_uuid(choice.id.toUtf8().constData());
            if (!IsSelectableOutputScene(source))
                continue;
            v_scene_->addItem(choice.name, QString::fromUtf8(obs_source_get_name(source)));
            v_scene_->setItemData(v_scene_->count() - 1, choice.id, Qt::UserRole + 1);
        }
    }

    QString SingleCanvasId() const
    {
        return v_scene_->currentData(CanvasUuidRole).toString();
    }

    void RefreshSingleStreamingEncoders(QString preferred = {})
    {
        QSignalBlocker blocker(venc_);
        if (preferred.isNull()) preferred = venc_->currentData().toString();
        while (venc_->count() > regularVideoEncoderCount_)
            venc_->removeItem(venc_->count() - 1);

        const auto canvasId = SingleCanvasId();
        const bool hasSource = v_scene_->currentIndex() > 0;
        if (auto model = qobject_cast<QStandardItemModel*>(venc_->model())) {
            for (int i = 0; i <= max_video_encoder_placeholder_index; ++i)
                if (auto* item = model->item(i)) item->setEnabled(!hasSource);
        }
        if (!canvasId.isEmpty()) {
            venc_->addItem(obs_module_text("Dual.StreamingEncoderAutomatic"),
                QString::fromStdString(AutomaticStreamingVideoEncoderId(canvasId.toStdString())));
            OBSCanvasAutoRelease canvas = obs_get_canvas_by_uuid(canvasId.toUtf8().constData());
            OBSOutputAutoRelease stream = obs_frontend_get_streaming_output();
            for (const auto& track : ReadStreamingVideoEncoders(stream, canvas, supported_video_encoders_.c_str())) {
                OBSDataAutoRelease settings = obs_encoder_get_settings(track.encoder);
                const auto bitrate = obs_data_get_int(settings, "bitrate");
                const auto fps = video_output_get_frame_rate(obs_encoder_parent_video(track.encoder)) / track.fpsDivisor;
                auto label = QString::fromUtf8(obs_module_text("Dual.StreamingEncoderTrack"))
                    .arg(track.track + 1).arg(track.width).arg(track.height).arg(fps, 0, 'g', 4)
                    .arg(QString::fromUtf8(track.codec).toUpper());
                if (bitrate > 0) label += QString::fromUtf8(obs_module_text("Dual.StreamingEncoderBitrate")).arg(bitrate);
                venc_->addItem(label, QString::fromStdString(track.id));
            }
            if (IsStreamingVideoEncoder(preferred.toStdString()) && venc_->findData(preferred) < 0)
                venc_->addItem(obs_module_text("Dual.StreamingEncoderSelected"), preferred);
        }
        auto index = venc_->findData(preferred);
        if (hasSource && index <= max_video_encoder_placeholder_index)
            index = max_video_encoder_placeholder_index + 1;
        venc_->setCurrentIndex(index >= 0 && index < venc_->count() ? index : 0);
    }

    void UpdateUI()
    {
        const bool custom = config_->connectionMethod == ConnectionMethod::Custom;
        protocolLabel_->setVisible(custom);
        protocolSelector_->setVisible(custom);
        auto newProtocolIndex = protocolSelector_->findData(QString::fromUtf8(config_->protocol));
        // fallback to RTMP if protocol is invalid - do we really need this line?
        if (newProtocolIndex == -1) newProtocolIndex = 0;
        protocolSelector_->setCurrentIndex(newProtocolIndex);

        auto ve = venc_->currentData();

        const auto encoder = ve.toString().toStdString();
        const bool shared = IsSpecialEncoder(encoder) || IsStreamingVideoEncoder(encoder);
        v_resolution_->setEnabled(!shared);
        v_fpsdenumerator_->setEnabled(!shared);
        LoadFPSDenumerator();
        obs_video_info sourceInfo{};
        OBSCanvasAutoRelease sourceCanvas = obs_get_canvas_by_uuid(SingleCanvasId().toUtf8().constData());
        v_resolution_->setPlaceholderText(ReadFollowCanvasVideo(sourceCanvas, sourceInfo)
            ? QStringLiteral("%1x%2").arg(sourceInfo.output_width).arg(sourceInfo.output_height)
            : QString::fromUtf8(obs_module_text("SameAsOBSNow")));
        UpdateSceneModeLock();

        auto makeShareNotify = [&](auto& targets) {
            std::string sharedTargets;
            for (auto& x : targets) {
                if (!sharedTargets.empty())
                    sharedTargets += ", ";
                sharedTargets += x;
            }
            if (sharedTargets.empty())
                sharedTargets = obs_module_text("NoShare");
            return sharedTargets;
        };

        auto sharedVideoTargets = GetEncoderShareTargets(false);
        v_share_notify_->setText(QString::fromUtf8(obs_module_text("EncoderShare") + makeShareNotify(sharedVideoTargets)));

        auto ae = aenc_->currentData();
        if (ae.isValid() && IsSpecialEncoder(ae.toString().toStdString()))
        {
            a_mixer_->setEnabled(false);
            a_vod_track_->setEnabled(false);
        }
        else
        {
            a_mixer_->setEnabled(true);
            a_vod_track_->setEnabled(true);
        }

        auto sharedAudioTargets = GetEncoderShareTargets(true);
        a_share_notify_->setText(QString::fromUtf8(obs_module_text("EncoderShare") + makeShareNotify(sharedAudioTargets)));

        UpdateEncoderEditability();
    }

    void UpdateSceneModeLock()
    {
        auto model = qobject_cast<QStandardItemModel*>(v_scene_->model());
        if (!model)
            return;

        bool locked = false;
        if (snapshot_) {
            locked = snapshot_->activeTargetIds.find(config_->id) != snapshot_->activeTargetIds.end();
            if (config_->videoConfig) {
                locked = locked || snapshot_->activeVideoConfigIds.find(*config_->videoConfig)
                    != snapshot_->activeVideoConfigIds.end();
            }
        }

        const int selected = v_scene_->currentIndex();
        const bool fixedScene = selected > 0 && SingleCanvasId().isEmpty();
        for (int row = 0; row < model->rowCount(); ++row) {
            auto item = model->item(row);
            if (!item)
                continue;
            auto flags = item->flags();
            const bool canSwitch = fixedScene && row > 0 && v_scene_->itemData(row, CanvasUuidRole).toString().isEmpty();
            if (locked && row != selected && !canSwitch)
                flags &= ~Qt::ItemIsEnabled;
            else
                flags |= Qt::ItemIsEnabled;
            item->setFlags(flags);
        }
    }

    void UpdateEncoderEditability()
    {
        const bool targetIsActive = snapshot_
            && snapshot_->activeTargetIds.find(config_->id) != snapshot_->activeTargetIds.end();

        bool videoConfigIsActive = false;
        if (snapshot_ && config_->videoConfig) {
            videoConfigIsActive = snapshot_->activeVideoConfigIds.find(*config_->videoConfig)
                != snapshot_->activeVideoConfigIds.end();
        }

        bool audioConfigIsActive = false;
        if (snapshot_ && config_->audioConfig) {
            audioConfigIsActive = snapshot_->activeAudioConfigIds.find(*config_->audioConfig)
                != snapshot_->activeAudioConfigIds.end();
        }

        venc_->setEnabled(!targetIsActive && !videoConfigIsActive);
        aenc_->setEnabled(!targetIsActive && !audioConfigIsActive);
        // Dual encoders belong to this target and are not updated by the
        // shared-encoder reconciliation used for ordinary outputs.
        connectionSettings_->LayoutSettings()->setEnabled(!targetIsActive);
        connectionSettings_->LayoutSettings()->VideoSettings()->setEnabled(!targetIsActive);
        connectionSettings_->LayoutSettings()->AudioSettings()->setEnabled(!targetIsActive);
    }

    std::vector<std::string> GetEncoderShareTargets(bool isAudio) {
        std::string configId;
        if (isAudio) {
            if (!config_->audioConfig.has_value())
                return { "OBS" };
            configId = *config_->audioConfig;
        }
        else {
            if (!config_->videoConfig.has_value())
                return { "OBS" };
            configId = *config_->videoConfig;
        }

        if (IsSpecialEncoder(configId)) {
		    return { obs_module_text("NoShare") };
	    }

        std::vector<std::string> ret;
        auto& global = globalConfig_;
        for(auto& x: global.targets) {
            if (isAudio) {
                if (x->id != config_->id && x->audioConfig.has_value() && *x->audioConfig == configId)
                    ret.emplace_back(x->name);
            }
            else {
                if (x->id != config_->id && x->videoConfig.has_value() && *x->videoConfig == configId)
                    ret.emplace_back(x->name);
            }
        }
        return ret;
    }



    void SaveVideoConfig() {
        if (!config_->videoConfig.has_value() || IsSpecialEncoder(*config_->videoConfig))
            return;
        
        auto& global = globalConfig_;
        auto it = global.FindVideoConfig(*config_->videoConfig);
        if (it == nullptr) {
            auto new_item = global.videoConfig.emplace_back(new VideoEncoderConfig{});
            it = new_item;
        }
        it->id = *config_->videoConfig;
        it->encoderId = tostdu8(venc_->currentData().toString());

        const auto canvasId = SingleCanvasId();
        it->outputCanvas.reset();
        it->outputCanvasUuid.reset();
        if (!canvasId.isEmpty()) {
            it->outputCanvas = tostdu8(v_scene_->currentData().toString());
            it->outputCanvasUuid = canvasId.toStdString();
        }
        if (v_scene_->currentIndex() > 0 && canvasId.isEmpty()) {
            it->outputScene = tostdu8(v_scene_->currentData().toString());
            const auto uuid = tostdu8(v_scene_->currentData(Qt::UserRole + 1).toString());
            it->outputSceneUuid = uuid.empty() ? std::nullopt : std::optional<std::string>(uuid);
        } else {
            it->outputScene.reset();
            it->outputSceneUuid.reset();
        }
        
        auto resolution = v_resolution_->text().toUtf8();
        if (!resolution.isEmpty())
            it->resolution = resolution.constData();
        else
            it->resolution.reset();

        it->fpsDenumerator = v_fpsdenumerator_->currentData().toInt();
        
        it->encoderParams = videoEncoderSettings_->Save();
    }

    void SaveAudioConfig() {
        if (!config_->audioConfig.has_value() || IsSpecialEncoder(*config_->audioConfig))
            return;
        
        auto& global = globalConfig_;
        auto it = global.FindAudioConfig(*config_->audioConfig);
        if (it == nullptr) {
            auto new_item = global.audioConfig.emplace_back(new AudioEncoderConfig{});
            it = new_item;
        }
        it->id = *config_->audioConfig;
        it->encoderId = tostdu8(aenc_->currentData().toString());
        it->mixerId = a_mixer_->currentData().toInt();
        it->encoderParams = audioEncoderSettings_->Save();
        
        it->audioTracks.clear();

        // First item is a placeholder
        if (a_vod_track_->currentIndex() > 0) {
            auto audio_track = std::make_shared<AudioTrackConfig>();

            audio_track->mixer_track = a_vod_track_->currentData().toInt();
            audio_track->output_track = 1;
            it->audioTracks.push_back(audio_track);
        }
    }

    bool Validate() override
    {
        const bool valid = connectionSettings_->Validate();
        if (!valid)
            NotifyContentSizeChanged();
        return valid;
    }

    void SaveConfig() override
    {
        auto& global = globalConfig_;

        config_->name = tostdu8(name_->text());
        config_->protocol = tostdu8(protocolSelector_->itemData(protocolSelector_->currentIndex()).toString());
        config_->syncStart = syncStart_->isChecked();
        config_->syncStop = syncStop_->isChecked();
        connectionSettings_->Save(*config_);
        config_->outputParam = outputSettings_->Save();
        config_->serviceParam = serviceSettings_->Save();

        if (venc_->currentData().isValid()) {
            std::string encoderId = venc_->currentData().toString().toStdString();
            if (IsSpecialEncoder(encoderId))
                config_->videoConfig = encoderId;
	        else if (!config_->videoConfig.has_value() || IsSpecialEncoder(*config_->videoConfig)) {
                config_->videoConfig = global.GenerateId();
            }
		    SaveVideoConfig();
        }
        else
        {
            config_->videoConfig.reset();
        }

        if (aenc_->currentData().isValid()) {
            std::string encoderId = aenc_->currentData().toString().toStdString();

            if (IsSpecialEncoder(encoderId))
                config_->audioConfig = encoderId;
	        else if (!config_->audioConfig.has_value() || IsSpecialEncoder(*config_->audioConfig)) {
                config_->audioConfig = global.GenerateId();
            }
		    SaveAudioConfig();
        }
        else
        {
            config_->audioConfig.reset();
        }
    }


    void LoadTargetConfig(OutputTargetConfig& target) {
        name_->setText(QString::fromUtf8(target.name));
        auto protocolIndex = protocolSelector_->findData(QString::fromUtf8(target.protocol));
        if (protocolIndex < 0) protocolIndex = 0;
        protocolSelector_->setCurrentIndex(protocolIndex);
        syncStart_->setChecked(target.syncStart);
        syncStop_->setChecked(target.syncStop);
        connectionSettings_->Load(target);
    }

    using IdOrVideoConfig = std::variant<std::string_view, VideoEncoderConfig*>;
    void LoadVideoConfig(IdOrVideoConfig idOrConfig) {
        QSignalBlocker sourceBlocker(v_scene_);
        if (auto placeholder = std::get_if<std::string_view>(&idOrConfig)) {
            v_scene_->setCurrentIndex(0);
            RefreshSingleStreamingEncoders(QString::fromStdString(std::string(*placeholder)));
            videoEncoderSettings_->ClearProperties();
            return;
        }
        const auto& config = *std::get<VideoEncoderConfig*>(idOrConfig);

        if (config.outputCanvasUuid) {
            const auto uuid = QString::fromStdString(*config.outputCanvasUuid);
            auto idx = v_scene_->findData(uuid, CanvasUuidRole);
            if (idx < 0) {
                const auto name = QString::fromStdString(config.outputCanvas.value_or(*config.outputCanvasUuid));
                v_scene_->addItem(QString::fromUtf8(obs_module_text("Scene.Unavailable")).arg(name), name);
                idx = v_scene_->count() - 1;
                v_scene_->setItemData(idx, uuid, CanvasUuidRole);
            }
            v_scene_->setCurrentIndex(idx);
        } else if (config.outputScene.has_value() || config.outputSceneUuid.has_value()) {
            OBSSourceAutoRelease source = ResolveConfiguredScene(config);
            const auto uuid = source ? QString::fromUtf8(obs_source_get_uuid(source))
                : QString::fromStdString(config.outputSceneUuid.value_or(""));
            auto idx = uuid.isEmpty() ? -1 : v_scene_->findData(uuid, Qt::UserRole + 1);
            if (idx < 0) {
                const auto name = QString::fromStdString(config.outputScene.value_or(""));
                // Reuse a missing name-only placeholder when the form reloads.
                // This is display state only; names never resolve a source.
                for (int i = 1; i < v_scene_->count(); ++i) {
                    if (uuid.isEmpty() && v_scene_->itemData(i, Qt::UserRole + 2).toBool()
                        && v_scene_->itemData(i).toString() == name) {
                        idx = i;
                        break;
                    }
                }
                if (idx < 0) {
                    auto unavailable = QString::fromUtf8(obs_module_text("Scene.Unavailable"));
                    if (unavailable == "Scene.Unavailable") unavailable = "%1 (unavailable)";
                    v_scene_->addItem(unavailable.arg(name), name);
                    idx = v_scene_->count() - 1;
                    v_scene_->setItemData(idx, uuid, Qt::UserRole + 1);
                    v_scene_->setItemData(idx, true, Qt::UserRole + 2);
                }
            }
            v_scene_->setCurrentIndex(idx);
        } else {
            v_scene_->setCurrentIndex(0);
        }
        RefreshSingleStreamingEncoders(QString::fromStdString(config.encoderId));
        LoadFPSDenumerator();

        v_resolution_->setText(QString::fromUtf8(
            config.resolution.value_or("")
        ));

        {
            auto idx = v_fpsdenumerator_->findData(config.fpsDenumerator);
            if (idx < 0)
                idx = 0;
            v_fpsdenumerator_->setCurrentIndex(idx);
        }

        const auto encoder = venc_->currentData().toString().toStdString();
        LoadVideoEncoderProperties(encoder, encoder == config.encoderId ? config.encoderParams : nlohmann::json::object());
    }

    void LoadVideoEncoderProperties(const std::string& id, const nlohmann::json& params)
    {
        if (id.empty() || IsSpecialEncoder(id) || IsStreamingVideoEncoder(id)) {
            videoEncoderSettings_->ClearProperties();
            return;
        }
        auto encoder = obs_video_encoder_create(id.c_str(), ("tmp_video_encoder_" + config_->id).c_str(), from_json(params), nullptr);
        if (!encoder) {
            videoEncoderSettings_->ClearProperties();
            return;
        }
        OBSPropertiesPtr properties(AddBF(obs_encoder_properties(encoder)), [encoder](obs_properties_t* properties) {
            if (properties) obs_properties_destroy(properties);
            obs_encoder_release(encoder);
        });
        videoEncoderSettings_->UpdateProperties(std::move(properties), obs_encoder_get_settings(encoder));
    }

    using IdOrAudioConfig = std::variant<std::string_view, AudioEncoderConfig*>;
    void LoadAudioConfig(IdOrAudioConfig idOrConfig) {
        AudioEncoderConfig* pconfig = nullptr;
        {
            QString encoderId;
            if (auto placeholder = std::get_if<std::string_view>(&idOrConfig)) {
                encoderId = QString::fromStdString(std::string(*placeholder));
            } else if (auto rconfig = std::get_if<AudioEncoderConfig*>(&idOrConfig)) {
                encoderId = QString::fromStdString((*rconfig)->encoderId);
                pconfig = *rconfig;
            } else {
                return;
            }

            auto idx = aenc_->findData(encoderId);
            if (idx > max_audio_encoder_placeholder_index)
                aenc_->setCurrentIndex(idx);
            else {
                if (idx < 0)
                    idx = 0;
                aenc_->setCurrentIndex(idx);
                audioEncoderSettings_->ClearProperties();
                return;
            }
        }

        assert(pconfig != nullptr);
        if (pconfig == nullptr)
            return;

        auto& config = *pconfig;

        {
            auto idx = a_mixer_->findData(config.mixerId);
            if (idx < 0)
                idx = 0;
            a_mixer_->setCurrentIndex(idx);
        }

        {
            if (config.audioTracks.empty()) {
                a_vod_track_->setCurrentIndex(0);
            } else {
                // NOTE: at this time we assume only one audio track. This needs to be updated
                // if we ever actually add UI support for more.
                auto idx = a_vod_track_->findData(config.audioTracks.front()->mixer_track);
                if (idx < 0)
                    idx = 0;
                // This is a combobox index, not the track index
                a_vod_track_->setCurrentIndex(idx);
            }
        }

        {
            auto encoder = obs_audio_encoder_create(config.encoderId.c_str(), ("tmp_audio_encoder_" + config_->id + "_" + config.id).c_str(), from_json(config.encoderParams), 0, nullptr);
            OBSPropertiesPtr properties(obs_encoder_properties(encoder), [encoder](obs_properties_t* properties) {
                if (properties)
                    obs_properties_destroy(properties);
                obs_encoder_release(encoder);
            });
            audioEncoderSettings_->UpdateProperties(
                std::move(properties),
                obs_encoder_get_settings(encoder)
            );
        }
    }

    void LoadConfig() {
        if (!config_)
            return;

        auto& global = globalConfig_;

        if (config_->name.empty())
            config_->name = obs_module_text("NewStreaming");

        LoadTargetConfig(*config_);

        auto videoConfigId = config_->videoConfig.value_or(OBS_STREAMING_ENC_PLACEHOLDER);
        if (IsSpecialEncoder(videoConfigId)) {
            LoadVideoConfig(videoConfigId);
        } else {
            auto it = global.FindVideoConfig(*config_->videoConfig);
            if (it != nullptr) {
                LoadVideoConfig(&*it);
            }
        }

        auto audioConfigId = config_->audioConfig.value_or(OBS_STREAMING_ENC_PLACEHOLDER);
        if (IsSpecialEncoder(audioConfigId)) {
            LoadAudioConfig(audioConfigId);
        } else {
            auto it = global.FindAudioConfig(*config_->audioConfig);
            if (it != nullptr) {
                LoadAudioConfig(&*it);
            }
        }
        
        UpdateUI();
    }
};


// The original single-target dialog: a scrollable EditTargetPanel plus an OK
// button at the bottom of the scrollable content.
class EditOutputWidgetImpl: public EditOutputWidget
{
    QWidget* container_;
    ContentSizeScrollArea* scroll_;
    EditTargetPanel* panel_ = nullptr;

    std::string targetid_;
    OutputTargetConfigPtr config_ = nullptr;

    bool resizeToContentPending_ = false;
    bool initialSizeApplied_ = false;

    void RefreshContentGeometry() {
        layout()->activate();
        container_->layout()->activate();
        container_->adjustSize();
        container_->updateGeometry();
        scroll_->adjustSize();
        scroll_->updateGeometry();
    }

    QSize CalculateMaximumDialogSize() const {
        QSize maxSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
        auto currentScreen = screen();
        if (!currentScreen)
            return maxSize;

        auto available = currentScreen->availableGeometry().size();
        auto frame = frameSize() - size();
        return QSize(
            (std::max)(0, available.width() - frame.width()),
            (std::max)(0, available.height() - frame.height()));
    }

    void ApplyAutoDialogSize() {
        if (initialSizeApplied_ || !isVisible())
            return;
        initialSizeApplied_ = true;
        auto targetSize = sizeHint().expandedTo(QSize(980, 720));
        if (!targetSize.isValid())
            return;

        auto maxSize = CalculateMaximumDialogSize();
        setMaximumSize(maxSize);
        resize(targetSize.boundedTo(maxSize).expandedTo(minimumSizeHint()));
    }

    void ScheduleResizeToContent() {
        if (resizeToContentPending_)
            return;

        resizeToContentPending_ = true;
        QTimer::singleShot(0, this, [this]() {
            resizeToContentPending_ = false;
            ResizeToContent();
        });
    }

    void ResizeToContent() {
        if (!layout() || !container_ || !container_->layout() || !scroll_)
            return;

        RefreshContentGeometry();
        ApplyAutoDialogSize();
    }

protected:
    void showEvent(QShowEvent* event) override {
        QDialog::showEvent(event);
        ScheduleResizeToContent();
    }

public:
    EditOutputWidgetImpl(const std::string& targetid, QWidget* parent = 0)
        : QDialog(parent)
        , targetid_(targetid)
    {
        auto& global = GlobalMultiOutputConfig();
        auto found = global.FindTarget(targetid_);
        if (found == nullptr) {
            return;
        }
        config_ = std::make_shared<OutputTargetConfig>(*found);

        setWindowTitle(obs_module_text("StreamingSettings"));
        setSizeGripEnabled(true);

        scroll_ = new ContentSizeScrollArea(this);
        scroll_->setObjectName("outputEditorScroll");
        scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarPolicy::ScrollBarAsNeeded);
        scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarPolicy::ScrollBarAsNeeded);
        scroll_->setSizePolicy(QSizePolicy::Policy::Preferred, QSizePolicy::Policy::Preferred);
        scroll_->setSizeAdjustPolicy(QScrollArea::SizeAdjustPolicy::AdjustToContents);

        container_ = new QWidget(scroll_);
        container_->setSizePolicy(QSizePolicy::Policy::Preferred, QSizePolicy::Policy::Preferred);

        auto layout = new QVBoxLayout(container_);
        layout->setAlignment(Qt::AlignTop);

        panel_ = createEditTargetPanel(global, config_, [this]() { ScheduleResizeToContent(); }, container_);
        layout->addWidget(panel_);

        auto okbtn = new QPushButton(obs_module_text("OK"), this);
        okbtn->setObjectName("saveOutputSettings");
        {
            QObject::connect(okbtn, &QPushButton::clicked, [this]() {
                if (!panel_->Validate())
                    return;
                panel_->SaveConfig();
                auto& global = GlobalMultiOutputConfig();
                auto it = global.FindTarget(config_->id);
                if (it != nullptr) {
                    *it = *config_;
                }
                done(DialogCode::Accepted);
            });
        }

        layout->setSizeConstraint(QLayout::SetMinimumSize);

        scroll_->setWidget(container_);
        scroll_->setWidgetResizable(true);

        auto fullLayout = new QGridLayout(this);
        fullLayout->setContentsMargins(0, 0, 0, 0);
        fullLayout->addWidget(scroll_, 0, 0);
        fullLayout->addWidget(okbtn, 1, 0);
        fullLayout->setRowStretch(0, 1);
        fullLayout->setColumnStretch(0, 1);
    }
};


EditTargetPanel* createEditTargetPanel(
    MultiOutputConfig& config,
    OutputTargetConfigPtr target,
    std::function<void()> onContentSizeChanged,
    QWidget* parent,
    const GlobalEditSnapshot* snapshot)
{
    return new EditTargetPanelImpl(config, std::move(target), std::move(onContentSizeChanged), snapshot, parent);
}

EditOutputWidget* createEditOutputWidget(const std::string& targetid, QWidget* parent) {
    return new EditOutputWidgetImpl(targetid, parent);
}
