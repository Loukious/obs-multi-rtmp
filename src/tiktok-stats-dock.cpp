#include "tiktok-stats-dock.h"
#include "tiktok-dock-size.h"
#include "tiktok-safety.h"
#include "tiktok-native/request_cancellation.hpp"
#include "tiktok-native/tiktok_studio_topics.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Count = std::optional<quint64>;
constexpr auto refreshInterval = std::chrono::seconds(15);
constexpr qsizetype sampleLimit = 60;
struct Metric {
    const char* label;
    Count TikTokLiveStats::*field;
};
constexpr std::array metrics{
    Metric{"Stats.Watching", &TikTokLiveStats::watching},
    Metric{"Stats.Views", &TikTokLiveStats::views},
    Metric{"Stats.Likes", &TikTokLiveStats::likes},
    Metric{"Stats.Comments", &TikTokLiveStats::comments},
    Metric{"Stats.Shares", &TikTokLiveStats::shares},
    Metric{"Stats.Followers", &TikTokLiveStats::newFollowers},
};

struct ViewerTrend {
    QList<Count> samples;
    Count peak;

    void Add(Count watching)
    {
        if (watching && (!peak || *watching > *peak)) peak = watching;
        samples.append(watching);
        if (samples.size() > sampleLimit) samples.removeFirst();
    }
};

class ViewerChart : public QWidget {
    QList<Count> samples_;

    void paintEvent(QPaintEvent*) override
    {
        if (samples_.size() < 2) return;
        const auto area = QRectF(rect()).adjusted(5, 5, -5, -5);
        double scale = 1;
        for (auto count : samples_)
            if (count) scale = std::max(scale, double(*count));

        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(palette().highlight().color(), 2));
        bool previous = false;
        QPainterPath path;
        for (qsizetype i = 0; i < samples_.size(); ++i) {
            const auto count = samples_[i];
            if (!count) { previous = false; continue; }
            const QPointF point(area.left() + area.width() * i / (samples_.size() - 1),
                area.bottom() - area.height() * (double(*count) / scale));
            if (previous) path.lineTo(point);
            else path.moveTo(point);
            previous = true;
        }
        painter.drawPath(path);
    }

public:
    void SetSamples(const QList<Count>& samples)
    {
        samples_ = samples;
        update();
    }
};

class LiveCategoryDialog : public QDialog {
    TikTokStudioAccountCredentials account_;
    QString roomId_;
    QString anchorId_;
    QString selectedGameId_;
    QString selectedGameName_;
    QComboBox* topic_ = new QComboBox(this);
    QComboBox* game_ = new QComboBox(this);
    QLabel* gameLabel_ = new QLabel(obs_module_text("Topic.Game"), this);
    QLabel* status_ = new QLabel(this);
    QPushButton* apply_ = new QPushButton(obs_module_text("Stats.CategoryApply"), this);
    QPushButton* cancel_ = new QPushButton(obs_module_text("Cancel"), this);
    std::shared_ptr<std::atomic_bool> cancelFlag_ = std::make_shared<std::atomic_bool>(false);
    struct GameLoadResult {
        QVector<TikTokStudioGameTag> games;
        QString error;
    };
    std::future<GameLoadResult> gamesFuture_;
    std::future<QString> updateFuture_;
    QTimer poll_;
    bool gamesLoaded_ = false;
    bool updating_ = false;

    void UpdateGameVisibility()
    {
        const bool gaming = tiktok_studio_topic_is_gaming(topic_->currentData().toString());
        gameLabel_->setVisible(gaming);
        game_->setVisible(gaming);
        if (gaming && !gamesLoaded_ && !gamesFuture_.valid())
            StartLoadGames();
        UpdateApplyEnabled();
    }

    void UpdateApplyEnabled()
    {
        const QString topicId = topic_->currentData().toString();
        const bool gaming = tiktok_studio_topic_is_gaming(topicId);
        const bool hasGame = !gaming || !CurrentGameId().isEmpty();
        apply_->setEnabled(!updating_ && !topicId.isEmpty() && hasGame);
    }

    QString CurrentGameId() const
    {
        const int idx = game_->currentIndex();
        if (idx >= 0 && game_->itemText(idx).compare(game_->currentText().trimmed(), Qt::CaseInsensitive) == 0)
            return game_->itemData(idx).toString();
        const int found = game_->findText(game_->currentText().trimmed(), Qt::MatchFixedString);
        return found >= 0 ? game_->itemData(found).toString() : QString();
    }

    void StartLoadGames()
    {
        status_->setStyleSheet(QString());
        status_->setText(obs_module_text("Topic.LoadingGames"));
        status_->show();
        const auto cookies = account_.cookie_jar;
        const auto cancel = cancelFlag_;
        gamesFuture_ = std::async(std::launch::async, [cookies, cancel] {
            const TikTokRequestCancellation guard(cancel.get());
            GameLoadResult res;
            res.games = fetch_tiktok_game_tags(cookies, &res.error);
            return res;
        });
        if (!poll_.isActive()) poll_.start(50);
    }

    void Poll()
    {
        if (gamesFuture_.valid() && gamesFuture_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const auto res = gamesFuture_.get();
            gamesLoaded_ = res.error.isEmpty() && !res.games.isEmpty();
            const QSignalBlocker block(game_);
            const QString targetId = CurrentGameId().isEmpty() ? selectedGameId_ : CurrentGameId();
            game_->clear();
            for (const auto& g : res.games)
                game_->addItem(g.name, g.id);
            if (!targetId.isEmpty()) {
                const int idx = game_->findData(targetId);
                if (idx >= 0) game_->setCurrentIndex(idx);
            } else if (!selectedGameName_.isEmpty()) {
                const int idx = game_->findText(selectedGameName_, Qt::MatchFixedString);
                if (idx >= 0) game_->setCurrentIndex(idx);
            }
            if (!res.error.isEmpty()) {
                status_->setStyleSheet(QStringLiteral("color: #d9534f;"));
                status_->setText(res.error);
                status_->show();
            } else {
                status_->hide();
            }
            UpdateApplyEnabled();
        }
        if (updateFuture_.valid() && updateFuture_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const QString err = updateFuture_.get();
            updating_ = false;
            topic_->setEnabled(true);
            game_->setEnabled(true);
            if (err.isEmpty()) {
                selectedGameId_ = CurrentGameId();
                selectedGameName_ = game_->currentText().trimmed();
                accept();
                return;
            }
            status_->setStyleSheet(QStringLiteral("color: #d9534f;"));
            status_->setText(err);
            status_->show();
            UpdateApplyEnabled();
        }
        if (!gamesFuture_.valid() && !updateFuture_.valid())
            poll_.stop();
    }

    void Apply()
    {
        if (updating_) return;
        const QString topicId = topic_->currentData().toString();
        const QString gameId = tiktok_studio_topic_is_gaming(topicId) ? CurrentGameId() : QStringLiteral("0");
        updating_ = true;
        topic_->setEnabled(false);
        game_->setEnabled(false);
        apply_->setEnabled(false);
        status_->setStyleSheet(QString());
        status_->setText(obs_module_text("Stats.CategoryUpdating"));
        status_->show();
        const auto cancel = cancelFlag_;
        updateFuture_ = std::async(std::launch::async, [account = account_, room = roomId_, anchor = anchorId_,
            topicId, gameId, cancel] {
            const TikTokRequestCancellation guard(cancel.get());
            return update_tiktok_live_category(account, room, anchor, topicId, gameId);
        });
        if (!poll_.isActive()) poll_.start(50);
    }

public:
    LiveCategoryDialog(TikTokStudioAccountCredentials account, QString roomId, QString anchorId,
        const QString& currentTopic, const QString& currentGameId, const QString& currentGameName, QWidget* parent)
        : QDialog(parent), account_(std::move(account)), roomId_(std::move(roomId)),
          anchorId_(std::move(anchorId)), selectedGameId_(currentGameId), selectedGameName_(currentGameName)
    {
        setObjectName("liveCategoryDialog");
        setWindowTitle(obs_module_text("Stats.CategoryTitle"));
        setModal(true);
        resize(360, 170);

        auto* root = new QVBoxLayout(this);
        auto* form = new QFormLayout;
        topic_->setObjectName("liveCategoryTopic");
        for (const auto& t : tiktok_studio_topics())
            topic_->addItem(t.name, t.id);
        const int tIdx = topic_->findData(currentTopic);
        if (tIdx >= 0) topic_->setCurrentIndex(tIdx);
        form->addRow(obs_module_text("Topic.Topic"), topic_);

        game_->setObjectName("liveCategoryGame");
        game_->setEditable(true);
        game_->setInsertPolicy(QComboBox::NoInsert);
        game_->completer()->setFilterMode(Qt::MatchContains);
        game_->completer()->setCaseSensitivity(Qt::CaseInsensitive);
        if (!currentGameId.isEmpty() && !currentGameName.isEmpty())
            game_->addItem(currentGameName, currentGameId);
        form->addRow(gameLabel_, game_);
        root->addLayout(form);

        status_->setWordWrap(true);
        status_->hide();
        root->addWidget(status_);

        auto* btnRow = new QHBoxLayout;
        btnRow->addStretch();
        apply_->setObjectName("liveCategoryApply");
        apply_->setDefault(true);
        cancel_->setAutoDefault(false);
        btnRow->addWidget(apply_);
        btnRow->addWidget(cancel_);
        root->addLayout(btnRow);

        connect(topic_, &QComboBox::currentIndexChanged, this, [this] { UpdateGameVisibility(); });
        connect(game_, &QComboBox::currentTextChanged, this, [this] { UpdateApplyEnabled(); });
        connect(apply_, &QPushButton::clicked, this, [this] { Apply(); });
        connect(cancel_, &QPushButton::clicked, this, &QDialog::reject);
        connect(&poll_, &QTimer::timeout, this, [this] { Poll(); });
        UpdateGameVisibility();
    }

    ~LiveCategoryDialog() override
    {
        *cancelFlag_ = true;
        poll_.stop();
        if (gamesFuture_.valid()) gamesFuture_.wait();
        if (updateFuture_.valid()) updateFuture_.wait();
    }

    QString TopicId() const { return topic_->currentData().toString(); }
    QString GameId() const { return tiktok_studio_topic_is_gaming(TopicId()) ? selectedGameId_ : QString(); }
    QString GameName() const { return tiktok_studio_topic_is_gaming(TopicId()) ? selectedGameName_ : QString(); }
};

class TikTokStatsDock : public QWidget {
    struct Job {
        std::shared_ptr<std::atomic_bool> cancel;
        std::future<TikTokLiveStats> result;
    };
    struct Room {
        QString label;
        TikTokStudioAccountCredentials account;
        QString anchorId;
        QString topicId;
        QString gameId;
        QString gameName;
        TikTokLiveStats stats;
        ViewerTrend trend;
        std::optional<Job> job;
    };

    std::map<QString, Room> rooms_;
    std::vector<Job> retired_;
    ViewerTrend allViewers_;
    Clock::time_point nextRefresh_{};
    QTimer timer_;
    QLabel* status_ = new QLabel(this);
    QComboBox* accounts_ = new QComboBox(this);
    QTableWidget* table_ = new QTableWidget(this);
    QLabel* trendLabel_ = new QLabel(obs_module_text("Stats.ViewerTrend"), this);
    ViewerChart* chart_ = new ViewerChart;
    QPushButton* changeCategory_ = new QPushButton(obs_module_text("Stats.ChangeCategory"), this);
    QPushButton* checkViolations_ = new QPushButton(obs_module_text("Safety.Check"), this);
    decltype(&fetch_tiktok_live_stats) fetch_;
    bool stopping_ = false;

    TikTokLiveStats Totals() const
    {
        TikTokLiveStats stats;
        for (const auto& metric : metrics) {
            Count total = 0;
            for (const auto& [id, room] : rooms_) {
                const auto count = room.stats.*metric.field;
                if (!count || *count > std::numeric_limits<quint64>::max() - *total) {
                    total.reset();
                    break;
                }
                *total += *count;
            }
            stats.*metric.field = total;
        }
        return stats;
    }

    void UpdateAccounts()
    {
        const auto selected = accounts_->count() > 1 ? accounts_->currentData().toString() : QString{};
        const QSignalBlocker blockSelection(accounts_);
        accounts_->clear();
        if (rooms_.size() > 1) accounts_->addItem(obs_module_text("Stats.AllAccounts"), QString{});
        for (const auto& [id, room] : rooms_) accounts_->addItem(room.label, id);
        if (accounts_->count()) accounts_->setCurrentIndex(std::max(0, accounts_->findData(selected)));
    }

    void Render()
    {
        const bool active = !rooms_.empty();
        status_->setVisible(!active);
        accounts_->setVisible(active);
        changeCategory_->setVisible(active);
        checkViolations_->setVisible(active);
        table_->setVisible(active);
        accounts_->setToolTip(accounts_->currentText());
        const auto room = rooms_.find(accounts_->currentData().toString());
        const auto stats = room != rooms_.end() ? room->second.stats : Totals();
        const auto& trend = room != rooms_.end() ? room->second.trend : allViewers_;
        const QLocale locale;
        const auto setNumber = [&](int row, Count count) {
            const auto text = count ? locale.toString(*count) : QStringLiteral("—");
            auto* item = table_->item(row, 1);
            item->setText(text);
            item->setToolTip(text);
        };
        setNumber(0, stats.watching);
        setNumber(1, trend.peak);
        for (size_t i = 1; i < metrics.size(); ++i) setNumber(int(i) + 1, stats.*metrics[i].field);
        const bool show = active && std::count_if(trend.samples.begin(), trend.samples.end(), [](Count count) {
            return count.has_value();
        }) > 1;
        trendLabel_->setVisible(show);
        chart_->setVisible(show);
        if (show) chart_->SetSamples(trend.samples);
    }

    static bool Ready(const Job& job)
    {
        return job.result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }

    void Poll()
    {
        bool collected = false;
        for (auto& [id, room] : rooms_) {
            if (!room.job || !Ready(*room.job)) continue;
            try { room.stats = room.job->result.get(); }
            catch (...) { room.stats = {}; }
            room.job.reset();
            room.trend.Add(room.stats.watching);
            collected = true;
        }
        retired_.erase(std::remove_if(retired_.begin(), retired_.end(), Ready), retired_.end());
        if (collected) {
            if (rooms_.size() > 1 && std::none_of(rooms_.begin(), rooms_.end(),
                    [](const auto& entry) { return entry.second.job.has_value(); }))
                allViewers_.Add(Totals().watching);
            Render();
        }
        if (rooms_.empty() && retired_.empty()) timer_.stop();
        if (!isVisible() || rooms_.empty() || Clock::now() < nextRefresh_) return;

        nextRefresh_ = Clock::now() + refreshInterval;
        for (auto& [id, room] : rooms_) {
            if (room.job) continue;
            auto cancel = std::make_shared<std::atomic_bool>(false);
            try {
                auto result = std::async(std::launch::async, [fetch = fetch_, cancel, account = room.account, id] {
                    const TikTokRequestCancellation cancellation(cancel.get());
                    return fetch(account, id);
                });
                room.job = Job{std::move(cancel), std::move(result)};
            } catch (...) {}
        }
    }

    void showEvent(QShowEvent* event) override
    {
        QWidget::showEvent(event);
        if (!stopping_) Poll();
    }

public:
    QSize sizeHint() const override
    {
        const auto margin = layout()->contentsMargins();
        const int width = std::max(210, table_->fontMetrics().horizontalAdvance(QStringLiteral("0")) * 27);
        const int height = accounts_->sizeHint().height() +
            table_->verticalHeader()->defaultSectionSize() * table_->rowCount() +
            trendLabel_->heightForWidth(width) + chart_->height() + layout()->spacing() * 3;
        return QSize(width + margin.left() + margin.right(), height + margin.top() + margin.bottom());
    }

    explicit TikTokStatsDock(decltype(&fetch_tiktok_live_stats) fetch = fetch_tiktok_live_stats) : fetch_(fetch)
    {
        auto* layout = new QVBoxLayout(this);
        layout->setSpacing(4);
        status_->setText(obs_module_text("Stats.Idle"));
        status_->setWordWrap(true);
        status_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        layout->addWidget(status_);
        accounts_->setAccessibleName(obs_module_text("Stats.Account"));
        accounts_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        changeCategory_->setObjectName("statsChangeCategory");
        changeCategory_->setAutoDefault(false);
        checkViolations_->setObjectName("statsCheckViolations");
        checkViolations_->setAutoDefault(false);
        auto* headerRow = new QHBoxLayout;
        headerRow->addWidget(accounts_, 1);
        headerRow->addWidget(changeCategory_);
        headerRow->addWidget(checkViolations_);
        layout->addLayout(headerRow);
        connect(changeCategory_, &QPushButton::clicked, this, [this] {
            const auto selected = accounts_->currentData().toString();
            auto it = rooms_.find(selected);
            if (it == rooms_.end()) it = rooms_.begin();
            if (it == rooms_.end()) return;
            LiveCategoryDialog dlg(it->second.account, it->first, it->second.anchorId,
                it->second.topicId, it->second.gameId, it->second.gameName, this);
            if (dlg.exec() == QDialog::Accepted) {
                it->second.topicId = dlg.TopicId();
                it->second.gameId = dlg.GameId();
                it->second.gameName = dlg.GameName();
            }
        });
        connect(checkViolations_, &QPushButton::clicked, this, [this] {
            const auto selected = accounts_->currentData().toString();
            if (OpenLiveTikTokSafety(selected, this)) return;
            auto it = rooms_.find(selected);
            if (it == rooms_.end()) it = rooms_.begin();
            if (it != rooms_.end()) {
                TikTokSafetyContext ctx;
                ctx.account = it->second.account;
                ctx.roomId = it->first;
                ctx.label = it->second.label;
                ctx.cookieIdentity = TikTokSafetyCookieIdentity(ctx.account.cookie_jar);
                auto* dlg = ShowTikTokSafety(std::move(ctx), {}, {}, this);
                dlg->raise();
                dlg->activateWindow();
            }
        });
        table_->setColumnCount(2);
        table_->setRowCount(int(metrics.size()) + 1);
        table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table_->horizontalHeader()->hide();
        table_->verticalHeader()->hide();
        table_->verticalHeader()->setDefaultSectionSize(table_->fontMetrics().height() + 6);
        table_->setAlternatingRowColors(true);
        table_->setShowGrid(false);
        table_->setFrameShape(QFrame::NoFrame);
        table_->setSelectionMode(QAbstractItemView::NoSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        const auto addMetric = [&](int row, const char* key) {
            const QString label = QString::fromUtf8(obs_module_text(key));
            auto* title = new QTableWidgetItem(label);
            title->setToolTip(label);
            table_->setItem(row, 0, title);
            auto* value = new QTableWidgetItem;
            value->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto font = table_->font();
            font.setBold(true);
            value->setFont(font);
            table_->setItem(row, 1, value);
        };
        addMetric(0, metrics[0].label);
        addMetric(1, "Stats.Peak");
        for (size_t i = 1; i < metrics.size(); ++i) addMetric(int(i) + 1, metrics[i].label);
        layout->addWidget(table_, 1);
        chart_->setFixedHeight(28);
        chart_->setAccessibleName(obs_module_text("Stats.ViewerTrend"));
        auto trendFont = trendLabel_->font();
        trendFont.setPointSizeF(std::max(8.0, trendFont.pointSizeF() - 1.0));
        trendLabel_->setFont(trendFont);
        trendLabel_->setWordWrap(false);
        layout->addWidget(trendLabel_);
        layout->addWidget(chart_);
        connect(&timer_, &QTimer::timeout, this, [this] { Poll(); });
        connect(accounts_, &QComboBox::currentIndexChanged, this, [this] { Render(); });
        Render();
    }

    ~TikTokStatsDock() override { Stop(); }

    void Add(const QString& room, const QString& targetName, const TikTokStudioAccountCredentials& account,
        const QString& anchorId = {}, const QString& topicId = {}, const QString& gameId = {}, const QString& gameName = {})
    {
        if (stopping_ || room.isEmpty() || rooms_.find(room) != rooms_.end()) return;
        QString label = account.username.trimmed();
        if (label.isEmpty()) label = targetName.isEmpty() ? room : targetName;
        else if (!label.startsWith('@')) label.prepend('@');
        rooms_.emplace(room, Room{label, account, anchorId, topicId, gameId, gameName});
        allViewers_ = {};
        nextRefresh_ = {};
        UpdateAccounts();
        Render();
        if (!timer_.isActive()) timer_.start(500);
    }

    void Remove(const QString& room)
    {
        const auto found = rooms_.find(room);
        if (found == rooms_.end()) return;
        if (found->second.job) {
            *found->second.job->cancel = true;
            retired_.push_back(std::move(*found->second.job));
        }
        rooms_.erase(found);
        allViewers_ = {};
        UpdateAccounts();
        Render();
    }

    void Stop()
    {
        stopping_ = true;
        timer_.stop();
        for (auto& [id, room] : rooms_) if (room.job) *room.job->cancel = true;
        for (auto& job : retired_) *job.cancel = true;
        rooms_.clear();
        retired_.clear();
    }
};

QPointer<TikTokStatsDock> dock;
}

void RegisterTikTokStatsDock()
{
    auto widget = std::make_unique<TikTokStatsDock>();
    if (obs_frontend_add_dock_by_id("obs-multi-rtmp-tiktok-stats", obs_module_text("Stats.Title"), widget.get())) {
        TrackTikTokDockSize(widget.get(), true);
        dock = widget.release();
    }
}

void AddTikTokStatsRoom(const QString& room, const QString& targetName, const TikTokStudioAccountCredentials& account,
    const QString& anchorId, const QString& topicId, const QString& gameId, const QString& gameName)
{
    if (dock) dock->Add(room, targetName, account, anchorId, topicId, gameId, gameName);
}

void RemoveTikTokStatsRoom(const QString& room)
{
    if (dock) dock->Remove(room);
}

void StopTikTokStatsDock()
{
    if (dock) dock->Stop();
}

#ifdef TIKTOK_NATIVE_TESTING
QWidget* MakeTikTokStatsDockForTest(decltype(&fetch_tiktok_live_stats) fetch)
{
    auto widget = new TikTokStatsDock(fetch);
    dock = widget;
    return widget;
}
#endif
