#include "tiktok-stats-dock.h"
#include "tiktok-dock-size.h"
#include "tiktok-native/request_cancellation.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QScrollBar>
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
struct Column {
    const char* label;
    Count TikTokLiveStats::*field;
};
constexpr std::array columns{
    Column{"Stats.Watching", &TikTokLiveStats::watching},
    Column{"Stats.Views", &TikTokLiveStats::views},
    Column{"Stats.Comments", &TikTokLiveStats::comments},
    Column{"Stats.Likes", &TikTokLiveStats::likes},
    Column{"Stats.Shares", &TikTokLiveStats::shares},
    Column{"Stats.Followers", &TikTokLiveStats::newFollowers},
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
    QTableWidget* table_ = new QTableWidget(this);
    QLabel* trendLabel_ = new QLabel(obs_module_text("Stats.ViewerTrend"), this);
    ViewerChart* chart_ = new ViewerChart;
    decltype(&fetch_tiktok_live_stats) fetch_;
    bool stopping_ = false;

    TikTokLiveStats Totals() const
    {
        TikTokLiveStats stats;
        for (const auto& column : columns) {
            Count total = 0;
            for (const auto& [id, room] : rooms_) {
                const auto count = room.stats.*column.field;
                if (!count || *count > std::numeric_limits<quint64>::max() - *total) {
                    total.reset();
                    break;
                }
                *total += *count;
            }
            stats.*column.field = total;
        }
        return stats;
    }

    void SetRow(int row, const QString& id, const QString& label, const TikTokLiveStats& stats, Count peak)
    {
        auto* name = new QTableWidgetItem(label);
        name->setData(Qt::UserRole, id);
        table_->setItem(row, 0, name);
        const QLocale locale;
        const auto setNumber = [&](int col, Count count) {
            auto* item = new QTableWidgetItem(count ? locale.toString(*count) : QStringLiteral("—"));
            item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            table_->setItem(row, col, item);
        };
        for (size_t i = 0; i < columns.size(); ++i)
            setNumber(int(i) + 1, stats.*columns[i].field);
        setNumber(int(columns.size()) + 1, peak);
    }

    void UpdateChart()
    {
        const auto* selection = table_->item(table_->currentRow(), 0);
        const auto room = selection ? rooms_.find(selection->data(Qt::UserRole).toString()) : rooms_.end();
        const auto& trend = room != rooms_.end() ? room->second.trend : allViewers_;
        const bool show = std::count_if(trend.samples.begin(), trend.samples.end(), [](Count count) {
            return count.has_value();
        }) > 1;
        trendLabel_->setVisible(show);
        chart_->setVisible(show);
        if (show) chart_->SetSamples(trend.samples);
    }

    void Render()
    {
        const auto* selection = table_->item(table_->currentRow(), 0);
        const auto selected = selection ? selection->data(Qt::UserRole).toString() : QString();
        const QSignalBlocker blockSelection(table_);
        const bool summary = rooms_.size() > 1;
        table_->setRowCount(int(rooms_.size()) + int(summary));
        int row = 0, select = 0;
        if (summary) SetRow(row++, {}, obs_module_text("Stats.AllAccounts"), Totals(), allViewers_.peak);
        for (const auto& [id, room] : rooms_) {
            if (id == selected) select = row;
            SetRow(row++, id, room.label, room.stats, room.trend.peak);
        }
        if (row) table_->selectRow(select);
        status_->setVisible(rooms_.empty());
        UpdateChart();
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
        auto* header = table_->horizontalHeader();
        int width = table_->frameWidth() * 2 + table_->verticalScrollBar()->sizeHint().width();
        for (int column = 0; column < table_->columnCount(); ++column)
            width += std::max(header->sectionSizeHint(column), header->sectionSize(column));
        const int rows = std::clamp(table_->rowCount(), 3, 8);
        const int height = header->sizeHint().height() + table_->verticalHeader()->defaultSectionSize() * rows +
            status_->sizeHint().height() + trendLabel_->sizeHint().height() + chart_->height() + layout()->spacing() * 3;
        return QSize(std::max(width, status_->sizeHint().width()) + margin.left() + margin.right(),
            height + margin.top() + margin.bottom());
    }

    explicit TikTokStatsDock(decltype(&fetch_tiktok_live_stats) fetch = fetch_tiktok_live_stats) : fetch_(fetch)
    {
        auto* layout = new QVBoxLayout(this);
        status_->setText(obs_module_text("Stats.Idle"));
        status_->setWordWrap(true);
        layout->addWidget(status_);
        QStringList headers{obs_module_text("Stats.Account")};
        for (const auto& col : columns) headers.append(obs_module_text(col.label));
        headers.append(obs_module_text("Stats.Peak"));
        table_->setColumnCount(headers.size());
        table_->setHorizontalHeaderLabels(headers);
        table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        table_->resizeColumnsToContents();
        table_->verticalHeader()->hide();
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setSelectionMode(QAbstractItemView::SingleSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        layout->addWidget(table_, 1);
        chart_->setFixedHeight(54);
        chart_->setAccessibleName(obs_module_text("Stats.ViewerTrend"));
        layout->addWidget(trendLabel_);
        layout->addWidget(chart_);
        trendLabel_->hide();
        chart_->hide();
        connect(&timer_, &QTimer::timeout, this, [this] { Poll(); });
        connect(table_, &QTableWidget::currentItemChanged, this, [this] { UpdateChart(); });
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
        TrackTikTokDockSize(widget.get());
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
