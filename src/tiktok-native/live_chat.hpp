#pragma once

#include "tiktok_studio_account.hpp"
#include <QByteArrayView>
#include <QList>
#include <QUrl>
#include <atomic>
#include <functional>

struct TikTokChatMessage {
    QString id, room, name, text, giftCombo;
    qint64 timestamp = 0;
    bool gift = false;
    bool like = false;
    bool join = false;
    quint64 likeCount = 0;
    QString color;
};

struct TikTokChatBatch {
    QList<TikTokChatMessage> messages;
    QString cursor, internalExt, pushServer, routeToken;
    QByteArray ack;
    int heartbeatMs = 10000;
    bool needsAck = false;
    bool closed = false;
    bool valid = false;
};

constexpr qsizetype TikTokChatPacketLimit = 8 * 1024 * 1024;
TikTokChatBatch DecodeTikTokChatBatch(QByteArrayView data);
TikTokChatBatch DecodeTikTokChatPush(QByteArrayView data);
QByteArray TikTokChatHeartbeat();

// Read-only Studio chat fetch. Run it on a worker with TikTokRequestCancellation.
TikTokChatBatch FetchTikTokChat(TikTokStudioAccountCredentials& account, const QString& room,
    const QString& cursor, const QString& internalExt);

struct TikTokChatRoute {
    QUrl url;
    QByteArray userAgent, cookies;
};

TikTokChatRoute MakeTikTokChatRoute(const TikTokStudioAccountCredentials& account, const QString& room,
    const TikTokChatBatch& bootstrap, const QString& cursor, const QString& internalExt);

using TikTokChatDeliver = std::function<void(TikTokChatBatch)>;
enum class TikTokChatStatus { Connecting, Connected, Reconnecting };
using TikTokChatStatusChanged = std::function<void(TikTokChatStatus, int)>;
void RunTikTokChat(TikTokStudioAccountCredentials account, const QString& room, QString cursor,
    QString internalExt, const std::atomic_bool& stop, TikTokChatDeliver deliver, TikTokChatStatusChanged status);

#ifdef TIKTOK_NATIVE_TESTING
bool TestTikTokChatSocket(const QUrl& url, const std::atomic_bool& stop, TikTokChatDeliver deliver);
#endif
