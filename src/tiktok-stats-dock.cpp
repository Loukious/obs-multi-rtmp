#include "tiktok-stats-dock.h"
#include "tiktok-dock-size.h"
#include "tiktok-native/request_cancellation.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <QComboBox>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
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

class TikTokStatsDock : public QWidget {
    struct Job {
        std::shared_ptr<std::atomic_bool> cancel;
        std::future<TikTokLiveStats> result;
    };
    struct Room {
        QString label;
        TikTokStudioAccountCredentials account;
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
        status_->setText(obs_module_text("Stats.Idle"));
        status_->setWordWrap(true);
        status_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        layout->addWidget(status_);
        accounts_->setAccessibleName(obs_module_text("Stats.Account"));
        accounts_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        layout->addWidget(accounts_);
        table_->setColumnCount(2);
        table_->setRowCount(int(metrics.size()) + 1);
        table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table_->horizontalHeader()->hide();
        table_->verticalHeader()->hide();
        table_->verticalHeader()->setDefaultSectionSize(table_->fontMetrics().height() + 10);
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
        chart_->setFixedHeight(54);
        chart_->setAccessibleName(obs_module_text("Stats.ViewerTrend"));
        trendLabel_->setWordWrap(true);
        layout->addWidget(trendLabel_);
        layout->addWidget(chart_);
        connect(&timer_, &QTimer::timeout, this, [this] { Poll(); });
        connect(accounts_, &QComboBox::currentIndexChanged, this, [this] { Render(); });
        Render();
    }

    ~TikTokStatsDock() override { Stop(); }

    void Add(const QString& room, const QString& targetName, const TikTokStudioAccountCredentials& account)
    {
        if (stopping_ || room.isEmpty() || rooms_.find(room) != rooms_.end()) return;
        QString label = account.username.trimmed();
        if (label.isEmpty()) label = targetName.isEmpty() ? room : targetName;
        else if (!label.startsWith('@')) label.prepend('@');
        rooms_.emplace(room, Room{label, account});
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

void AddTikTokStatsRoom(const QString& room, const QString& targetName, const TikTokStudioAccountCredentials& account)
{
    if (dock) dock->Add(room, targetName, account);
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
