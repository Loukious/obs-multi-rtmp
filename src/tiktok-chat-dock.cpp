#include "tiktok-chat-dock.h"
#include "tiktok-dock-size.h"
#include "tiktok-native/live_chat.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <QComboBox>
#include <QDateTime>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QQueue>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <future>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace {
constexpr int historyLimit = 500;
constexpr int seenLimit = 2000;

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
        TikTokStudioAccountCredentials account;
        QString cursor, internalExt;
        QStringList lines;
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
    QStringList combined_;
    QComboBox* roomSelect_ = new QComboBox(this);
    QPushButton* reconnect_ = new QPushButton(obs_module_text("Chat.Reconnect"), this);
    QLabel* status_ = new QLabel(obs_module_text("Chat.Idle"), this);
    QPlainTextEdit* transcript_ = new QPlainTextEdit(this);
    QTimer poll_;
    decltype(&RunTikTokChat) runChat_;
    std::shared_ptr<Inbox> inbox_ = std::make_shared<Inbox>();
    std::vector<std::shared_ptr<Connection>> retired_;
    bool stopping_ = false;

    QString CurrentRoom() const { return roomSelect_->currentData().toString(); }

    void ShowHistory()
    {
        const auto room = rooms_.constFind(CurrentRoom());
        transcript_->setPlainText((room == rooms_.cend() ? combined_ : room->lines).join('\n'));
        transcript_->verticalScrollBar()->setValue(transcript_->verticalScrollBar()->maximum());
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
                connection->thread = std::async(std::launch::async, [run = runChat_, inbox = inbox_,
                    worker = connection->worker, id = it.key(), account = room.account,
                    cursor = room.cursor, ext = room.internalExt] {
                    run(account, id, cursor, ext, worker->stop, [worker, inbox](TikTokChatBatch batch) {
                        std::lock_guard lock(inbox->mutex);
                        if (!batch.cursor.isEmpty()) worker->cursor = std::move(batch.cursor);
                        if (!batch.internalExt.isEmpty()) worker->internalExt = std::move(batch.internalExt);
                        for (auto& message : batch.messages)
                            worker->pending.push_back({++inbox->sequence, std::move(message)});
                        const auto overflow = worker->pending.size() - historyLimit;
                        if (overflow > 0) worker->pending.remove(0, overflow);
                    }, [worker, inbox](TikTokChatStatus status, int delay) {
                        std::lock_guard lock(inbox->mutex);
                        worker->status = status;
                        worker->delay = delay;
                    });
                });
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

    void Poll()
    {
        struct Delivery {
            QString id;
            QList<QueuedMessage> messages;
            bool done;
        };
        const auto selected = CurrentRoom();
        QList<QPair<quint64, QString>> combinedMessages;
        QStringList displayed;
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
        for (const auto& delivery : deliveries) {
            auto room = rooms_.find(delivery.id);
            for (const auto& item : delivery.messages) {
                const auto& event = item.event;
                if (!event.room.isEmpty() && event.room != delivery.id) continue;
                const auto key = event.giftCombo.isEmpty() ? event.id : QStringLiteral("gift:") + event.giftCombo;
                if (!room->Remember(key)) continue;
                const auto time = event.timestamp ? QDateTime::fromSecsSinceEpoch(event.timestamp) : QDateTime::currentDateTime();
                const auto stamp = time.toString("HH:mm:ss");
                const auto name = event.name.isEmpty() ? QString::fromUtf8(obs_module_text("Chat.Viewer")) : event.name.simplified();
                const auto body = event.gift ? QString::fromUtf8(obs_module_text("Chat.Gift"))
                    .arg(event.text.isEmpty() ? QString::fromUtf8(obs_module_text("Chat.AGift")) : event.text.simplified())
                    : QStringLiteral(": %1").arg(event.text.simplified());
                const auto line = QStringLiteral("[%1] %2%3").arg(stamp, name, body);
                room->lines.push_back(line);
                if (selected == delivery.id) displayed.push_back(line);
                combinedMessages.push_back({item.sequence, QStringLiteral("[%1] [%2] %3%4").arg(stamp, room->name, name, body)});
            }
            Trim(room->lines);
            if (delivery.done) {
                room->failed = !room->connection->worker->stop;
                try { room->connection->thread.get(); } catch (...) {}
                room->connection.reset();
            }
        }

        std::sort(combinedMessages.begin(), combinedMessages.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& message : combinedMessages) {
            combined_.push_back(message.second);
            if (selected.isEmpty()) displayed.push_back(message.second);
        }
        Trim(combined_);
        if (!displayed.isEmpty()) {
            auto scroll = transcript_->verticalScrollBar();
            const int previous = scroll->value();
            const bool atBottom = previous >= scroll->maximum() - 2;
            transcript_->appendPlainText(displayed.join('\n'));
            scroll->setValue(atBottom ? scroll->maximum() : previous);
        }

        const auto finished = std::remove_if(retired_.begin(), retired_.end(),
            [](const auto& connection) { return connection->Done(); });
        retired_.erase(finished, retired_.end());
        if (retired_.empty() && std::none_of(rooms_.cbegin(), rooms_.cend(),
                [](const Room& room) { return bool(room.connection); }))
            poll_.stop();
        ConnectRooms();
        UpdateStatus();
    }

    static void Trim(QStringList& lines)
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
        const int transcriptWidth = font.averageCharWidth() * 44 + transcript_->verticalScrollBar()->sizeHint().width();
        const int roomControls = controls.width() + layout()->spacing() + roomSelect_->sizeHint().width();
        const int width = std::max({transcriptWidth, roomControls, status_->sizeHint().width()});
        const int height = std::max(controls.height(), roomSelect_->sizeHint().height()) +
            status_->sizeHint().height() + font.lineSpacing() * 12 + layout()->spacing() * 2;
        return QSize(width + margin.left() + margin.right(), height + margin.top() + margin.bottom());
    }

    explicit ChatDock(decltype(&RunTikTokChat) run = RunTikTokChat) : runChat_(run)
    {
        auto layout = new QVBoxLayout(this);
        auto controls = new QHBoxLayout;
        roomSelect_->setAccessibleName(obs_module_text("Chat.Room"));
        roomSelect_->addItem(obs_module_text("Chat.AllRooms"), QString());
        roomSelect_->hide();
        controls->addWidget(roomSelect_, 1);
        controls->addWidget(reconnect_);
        layout->addLayout(controls);
        status_->setWordWrap(true);
        layout->addWidget(status_);
        transcript_->setReadOnly(true);
        transcript_->setAccessibleName(obs_module_text("Chat.Title"));
        transcript_->setMaximumBlockCount(historyLimit);
        layout->addWidget(transcript_, 1);
        reconnect_->setEnabled(false);
        connect(reconnect_, &QPushButton::clicked, this, [this] { Reconnect(); });
        connect(roomSelect_, &QComboBox::currentIndexChanged, this, [this] { ShowHistory(); });
        connect(&poll_, &QTimer::timeout, this, [this] { Poll(); });
    }

    ~ChatDock() override { CancelAll(); }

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
        rooms_.insert(id, Room{label, account});
        roomSelect_->addItem(label, id);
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

#ifdef TIKTOK_NATIVE_TESTING
QWidget* MakeTikTokChatDockForTest(decltype(&RunTikTokChat) run)
{
    auto widget = new ChatDock(run);
    dock = widget;
    return widget;
}
#endif
