#include "platform-chat.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUrl>
#include <QUuid>
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <memory>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr qsizetype kHttpLimit = 2 * 1024 * 1024;
constexpr qsizetype kWsMessageLimit = 512 * 1024;
constexpr char kBrowserUserAgent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

bool WaitUntil(const std::atomic_bool& stop, Clock::time_point deadline)
{
    while (!stop && Clock::now() < deadline)
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + 50ms));
    return !stop;
}

int CancelProgress(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    const auto* stop = static_cast<const std::atomic_bool*>(opaque);
    return stop && stop->load(std::memory_order_relaxed) ? 1 : 0;
}

size_t WriteResponse(char* data, size_t size, size_t count, void* opaque)
{
    auto* out = static_cast<QByteArray*>(opaque);
    if (!out || (count != 0 && size > std::numeric_limits<size_t>::max() / count)) return 0;
    const size_t bytes = size * count;
    if (bytes > static_cast<size_t>(kHttpLimit - out->size())) return 0;
    out->append(data, static_cast<qsizetype>(bytes));
    return bytes;
}

struct HttpJsonResult {
    long status = 0;
    QJsonObject object;
    bool ok = false;
};

HttpJsonResult HttpJsonRequest(const char* method, const QString& url, const QByteArray& body,
    const QList<QByteArray>& extraHeaders, const std::atomic_bool& stop)
{
    HttpJsonResult result;
    static const auto curlInit = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (curlInit != CURLE_OK || stop) return result;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    if (!handle) return result;

    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    auto appendHeader = [&](const char* h) {
        if (auto* next = curl_slist_append(headers.get(), h)) {
            headers.release();
            headers.reset(next);
        }
    };
    appendHeader("Accept: application/json");
    if (!body.isEmpty()) appendHeader("Content-Type: application/json");
    for (const auto& h : extraHeaders) appendHeader(h.constData());

    QByteArray response;
    const QByteArray encodedUrl = url.toUtf8();
    curl_easy_setopt(handle.get(), CURLOPT_URL, encodedUrl.constData());
    curl_easy_setopt(handle.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(handle.get(), CURLOPT_USERAGENT, kBrowserUserAgent);
    curl_easy_setopt(handle.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle.get(), CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(handle.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(handle.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(handle.get(), CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT_MS, 15000L);
    curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle.get(), CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, WriteResponse);
    curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(handle.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(handle.get(), CURLOPT_XFERINFOFUNCTION, CancelProgress);
    curl_easy_setopt(handle.get(), CURLOPT_XFERINFODATA, const_cast<std::atomic_bool*>(&stop));
    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(handle.get(), CURLOPT_POST, 1L);
        curl_easy_setopt(handle.get(), CURLOPT_POSTFIELDS, body.constData());
        curl_easy_setopt(handle.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    }
    const CURLcode code = curl_easy_perform(handle.get());
    curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &result.status);
    if (code == CURLE_OK && result.status >= 200 && result.status < 300) {
        const auto doc = QJsonDocument::fromJson(response);
        if (doc.isObject()) {
            result.object = doc.object();
            result.ok = true;
        }
    }
    return result;
}

class TextWebSocket {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle_{curl_easy_init(), curl_easy_cleanup};
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers_{nullptr, curl_slist_free_all};
    QByteArray fragments_;
    int fragmentType_ = 0;

public:
    enum class RecvState { Waiting, Message, Ping, Closed };

    bool Connect(const QString& url, const QList<QByteArray>& extraHeaders, const std::atomic_bool& stop)
    {
        static const auto curlInit = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (curlInit != CURLE_OK || !handle_ || stop) return false;
#if LIBCURL_VERSION_NUM >= 0x075600
        for (const auto& h : extraHeaders) {
            if (auto* next = curl_slist_append(headers_.get(), h.constData())) {
                headers_.release();
                headers_.reset(next);
            }
        }
        const QByteArray encoded = url.toUtf8();
        curl_easy_setopt(handle_.get(), CURLOPT_URL, encoded.constData());
        curl_easy_setopt(handle_.get(), CURLOPT_HTTPHEADER, headers_.get());
        curl_easy_setopt(handle_.get(), CURLOPT_USERAGENT, kBrowserUserAgent);
        curl_easy_setopt(handle_.get(), CURLOPT_CONNECT_ONLY, 2L);
        curl_easy_setopt(handle_.get(), CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(handle_.get(), CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(handle_.get(), CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(handle_.get(), CURLOPT_TIMEOUT_MS, 15000L);
        curl_easy_setopt(handle_.get(), CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(handle_.get(), CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(handle_.get(), CURLOPT_XFERINFOFUNCTION, CancelProgress);
        curl_easy_setopt(handle_.get(), CURLOPT_XFERINFODATA, const_cast<std::atomic_bool*>(&stop));
        if (curl_easy_perform(handle_.get()) != CURLE_OK) return false;
        curl_easy_setopt(handle_.get(), CURLOPT_TIMEOUT_MS, 0L);
        return true;
#else
        (void)url; (void)extraHeaders;
        return false;
#endif
    }

    bool SendText(const QByteArray& text)
    {
#if LIBCURL_VERSION_NUM >= 0x075600
        if (!handle_) return false;
        qsizetype offset = 0;
        while (offset < text.size()) {
            size_t sent = 0;
            const auto code = curl_ws_send(handle_.get(), text.constData() + offset,
                static_cast<size_t>(text.size() - offset), &sent, 0, CURLWS_TEXT);
            if (code == CURLE_AGAIN) {
                std::this_thread::sleep_for(10ms);
                continue;
            }
            if (code != CURLE_OK) return false;
            offset += static_cast<qsizetype>(sent);
        }
        return true;
#else
        (void)text;
        return false;
#endif
    }

    RecvState Receive(QByteArray& message)
    {
        message.clear();
#if LIBCURL_VERSION_NUM >= 0x075600
        if (!handle_) return RecvState::Closed;
        std::array<char, 16384> buffer;
        size_t read = 0;
        const curl_ws_frame* frame = nullptr;
        const auto code = curl_ws_recv(handle_.get(), buffer.data(), buffer.size(), &read, &frame);
        if (code == CURLE_AGAIN) return RecvState::Waiting;
        if (code != CURLE_OK || !frame || (frame->flags & CURLWS_CLOSE)) return RecvState::Closed;
        if (frame->flags & CURLWS_PING) {
            size_t sent = 0;
            curl_ws_send(handle_.get(), buffer.data(), read, &sent, 0, CURLWS_PONG);
            return RecvState::Ping;
        }
        if (frame->flags & CURLWS_PONG) return RecvState::Ping;
        if (!fragmentType_) {
            if (frame->flags & CURLWS_TEXT) fragmentType_ = 1;
            else if (frame->flags & CURLWS_BINARY) fragmentType_ = 2;
            else return RecvState::Closed;
        }
        if (static_cast<qsizetype>(read) > kWsMessageLimit - fragments_.size()) return RecvState::Closed;
        fragments_.append(buffer.data(), static_cast<qsizetype>(read));
        if (!frame->bytesleft && !(frame->flags & CURLWS_CONT)) {
            message = std::move(fragments_);
            fragments_.clear();
            fragmentType_ = 0;
            return RecvState::Message;
        }
        return RecvState::Waiting;
#else
        return RecvState::Closed;
#endif
    }
};

QString UnescapeIrcTagValue(const QString& raw)
{
    QString out;
    out.reserve(raw.size());
    for (int i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            const QChar next = raw[++i];
            if (next == ':') out += ';';
            else if (next == 's') out += ' ';
            else if (next == '\\') out += '\\';
            else if (next == 'r') out += '\r';
            else if (next == 'n') out += '\n';
            else out += next;
        } else {
            out += raw[i];
        }
    }
    return out;
}

QString CleanKickEmotes(QString text)
{
    static const QRegularExpression emoteRe(QStringLiteral(R"(\[emote:\d+:([^\]]+)\])"));
    text.replace(emoteRe, QStringLiteral("\\1"));
    return text;
}

qint64 ParseIsoTimestamp(const QString& value)
{
    const auto dt = QDateTime::fromString(value, Qt::ISODateWithMs);
    if (dt.isValid()) return dt.toSecsSinceEpoch();
    const auto dt2 = QDateTime::fromString(value, Qt::ISODate);
    return dt2.isValid() ? dt2.toSecsSinceEpoch() : 0;
}

std::optional<TikTokChatMessage> DecodeKickEvent(const QString& eventName, const QString& dataString,
    const QJsonObject& dataObject, const QString& roomId)
{
    QJsonObject payload = dataObject;
    if (payload.isEmpty() && !dataString.isEmpty()) {
        const auto doc = QJsonDocument::fromJson(dataString.toUtf8());
        if (doc.isObject()) payload = doc.object();
    }
    if (payload.isEmpty()) return std::nullopt;

    if (eventName.endsWith(QStringLiteral("ChatMessageEvent"))) {
        const auto content = CleanKickEmotes(payload.value(QStringLiteral("content")).toString()).simplified();
        if (content.isEmpty()) return std::nullopt;
        const auto sender = payload.value(QStringLiteral("sender")).toObject();
        const auto name = sender.value(QStringLiteral("username")).toString().simplified();
        TikTokChatMessage msg;
        msg.id = payload.value(QStringLiteral("id")).toString();
        msg.room = roomId;
        msg.name = name;
        msg.text = content;
        msg.timestamp = ParseIsoTimestamp(payload.value(QStringLiteral("created_at")).toString());
        msg.color = sender.value(QStringLiteral("identity")).toObject().value(QStringLiteral("color")).toString();
        return msg;
    }
    if (eventName.endsWith(QStringLiteral("GiftedSubscriptionsEvent"))) {
        const auto gifter = payload.value(QStringLiteral("gifter_username")).toString().simplified();
        const auto recipients = payload.value(QStringLiteral("gifted_usernames")).toArray();
        const int count = std::max(1, static_cast<int>(recipients.size()));
        TikTokChatMessage msg;
        msg.id = QStringLiteral("kick-gift-%1-%2").arg(gifter).arg(QDateTime::currentMSecsSinceEpoch());
        msg.room = roomId;
        msg.name = gifter;
        msg.text = count == 1 ? QStringLiteral("1 gifted subscription")
                              : QStringLiteral("%1 gifted subscriptions").arg(count);
        msg.gift = true;
        return msg;
    }
    if (eventName.endsWith(QStringLiteral("SubscriptionEvent"))) {
        const auto user = payload.value(QStringLiteral("username")).toString().simplified();
        const int months = payload.value(QStringLiteral("months")).toInt(1);
        TikTokChatMessage msg;
        msg.id = QStringLiteral("kick-sub-%1-%2").arg(user).arg(QDateTime::currentMSecsSinceEpoch());
        msg.room = roomId;
        msg.name = user;
        msg.text = months > 1 ? QStringLiteral("a %1-month subscription").arg(months)
                              : QStringLiteral("a subscription");
        msg.gift = true;
        return msg;
    }
    return std::nullopt;
}

void RunTwitchChat(const QString& username, const QString& roomId, const std::atomic_bool& stop,
    const std::function<void(TikTokChatBatch)>& deliver,
    const std::function<void(TikTokChatStatus, int)>& status)
{
    const QString channel = NormalizeChatUsername(ChatPlatform::Twitch, username);
    if (channel.isEmpty()) return;
    int attempt = 0;
    while (!stop) {
        status(attempt == 0 ? TikTokChatStatus::Connecting : TikTokChatStatus::Reconnecting, 0);
        TextWebSocket socket;
        const bool connected = socket.Connect(QStringLiteral("wss://irc-ws.chat.twitch.tv:443/"), {}, stop);
        if (connected) {
            const int anon = 10000 + static_cast<int>(QRandomGenerator::system()->bounded(90000));
            const bool sentAuth =
                socket.SendText("CAP REQ :twitch.tv/tags twitch.tv/commands") &&
                socket.SendText("PASS SCHMOOPIIE") &&
                socket.SendText(QStringLiteral("NICK justinfan%1").arg(anon).toUtf8()) &&
                socket.SendText(QStringLiteral("JOIN #%1").arg(channel).toUtf8());
            if (sentAuth) {
                bool joined = false;
                auto lastActivity = Clock::now();
                while (!stop) {
                    QByteArray frame;
                    const auto state = socket.Receive(frame);
                    if (state == TextWebSocket::RecvState::Closed) break;
                    if (state == TextWebSocket::RecvState::Waiting) {
                        if (Clock::now() - lastActivity > 180s) {
                            if (!socket.SendText("PING :tmi.twitch.tv")) break;
                            lastActivity = Clock::now();
                        }
                        std::this_thread::sleep_for(50ms);
                        continue;
                    }
                    lastActivity = Clock::now();
                    if (state != TextWebSocket::RecvState::Message) continue;
                    TikTokChatBatch batch;
                    bool reconnectRequested = false;
                    for (const auto& rawLine : QString::fromUtf8(frame).split('\n', Qt::SkipEmptyParts)) {
                        const QString line = rawLine.trimmed();
                        if (line.isEmpty()) continue;
                        if (line.startsWith(QStringLiteral("PING"))) {
                            QString payload = line.mid(4).trimmed();
                            if (payload.isEmpty()) payload = QStringLiteral(":tmi.twitch.tv");
                            socket.SendText((QStringLiteral("PONG ") + payload).toUtf8());
                            continue;
                        }
                        if (line.contains(QStringLiteral(" RECONNECT"))) {
                            reconnectRequested = true;
                            break;
                        }
                        if (!joined && (line.contains(QStringLiteral(" 001 ")) || line.contains(QStringLiteral(" JOIN #")))) {
                            joined = true;
                            attempt = 0;
                            status(TikTokChatStatus::Connected, 0);
                        }
                        if (auto msg = ParseTwitchIrcLine(line, roomId))
                            batch.messages.push_back(std::move(*msg));
                    }
                    if (!batch.messages.isEmpty()) deliver(std::move(batch));
                    if (reconnectRequested) break;
                }
            }
        }
        if (stop) break;
        const int delay = std::min(30, 2 << std::min(attempt, 4));
        ++attempt;
        status(TikTokChatStatus::Reconnecting, delay);
        if (!WaitUntil(stop, Clock::now() + std::chrono::seconds(delay))) break;
    }
}

QString ResolveKickChatroomId(const QString& slug, const std::atomic_bool& stop)
{
    for (const char* version : {"v2", "v1"}) {
        if (stop) return {};
        const auto res = HttpJsonRequest("GET",
            QStringLiteral("https://kick.com/api/%1/channels/%2").arg(QLatin1String(version), slug),
            {}, {}, stop);
        if (!res.ok) continue;
        const auto chatroom = res.object.value(QStringLiteral("chatroom")).toObject();
        const auto id = chatroom.value(QStringLiteral("id")).toVariant().toString().trimmed();
        if (!id.isEmpty() && id != QStringLiteral("0")) return id;
    }
    return {};
}

void RunKickChat(const QString& username, const QString& roomId, const std::atomic_bool& stop,
    const std::function<void(TikTokChatBatch)>& deliver,
    const std::function<void(TikTokChatStatus, int)>& status)
{
    const QString slug = NormalizeChatUsername(ChatPlatform::Kick, username);
    if (slug.isEmpty()) return;

    QString chatroomId;
    int attempt = 0;
    while (!stop) {
        status(attempt == 0 ? TikTokChatStatus::Connecting : TikTokChatStatus::Reconnecting, 0);
        if (chatroomId.isEmpty()) chatroomId = ResolveKickChatroomId(slug, stop);
        if (!chatroomId.isEmpty() && !stop) {
            const QString clientId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const QList<QByteArray> kickHeaders{"Origin: https://kick.com", "Referer: https://kick.com/"};
            const QJsonObject negotiateBody{
                {QStringLiteral("client"), QJsonObject{{QStringLiteral("id"), clientId}, {QStringLiteral("type"), QStringLiteral("web")}}},
                {QStringLiteral("capabilities"), QJsonObject{{QStringLiteral("accepted_providers"),
                    QJsonArray{QJsonObject{{QStringLiteral("provider"), QStringLiteral("centrifugo")}},
                               QJsonObject{{QStringLiteral("provider"), QStringLiteral("pusher")}}}}}}
            };
            const auto negotiated = HttpJsonRequest("POST",
                QStringLiteral("https://web.kick.com/api/v1/realtime/connection"),
                QJsonDocument(negotiateBody).toJson(QJsonDocument::Compact), kickHeaders, stop);

            QString provider;
            QJsonObject creds;
            if (negotiated.ok) {
                const auto connections = negotiated.object.value(QStringLiteral("data")).toObject()
                    .value(QStringLiteral("connections")).toArray();
                if (!connections.isEmpty() && connections[0].isObject()) {
                    const auto first = connections[0].toObject();
                    provider = first.value(QStringLiteral("provider")).toString();
                    creds = first.value(QStringLiteral("credentials")).toObject();
                }
            }

            if (provider == QStringLiteral("centrifugo")) {
                const QString wsUrl = creds.value(QStringLiteral("url")).toString();
                const auto auth = HttpJsonRequest("POST",
                    QStringLiteral("https://web.kick.com/api/v1/realtime/auth/connection"),
                    QJsonDocument(QJsonObject{{QStringLiteral("client_id"), clientId}}).toJson(QJsonDocument::Compact),
                    kickHeaders, stop);
                const QString token = auth.ok ? auth.object.value(QStringLiteral("data")).toObject()
                    .value(QStringLiteral("token")).toString() : QString();
                TextWebSocket socket;
                if (!wsUrl.isEmpty() && !token.isEmpty() && socket.Connect(wsUrl, kickHeaders, stop)) {
                    const QByteArray connectCmd = QJsonDocument(QJsonObject{
                        {QStringLiteral("connect"), QJsonObject{{QStringLiteral("token"), token}, {QStringLiteral("name"), QStringLiteral("js")}}},
                        {QStringLiteral("id"), 1}
                    }).toJson(QJsonDocument::Compact);
                    const QByteArray sub1 = QJsonDocument(QJsonObject{
                        {QStringLiteral("subscribe"), QJsonObject{{QStringLiteral("channel"), QStringLiteral("chatrooms.%1.v2").arg(chatroomId)}}},
                        {QStringLiteral("id"), 2}
                    }).toJson(QJsonDocument::Compact);
                    const QByteArray sub2 = QJsonDocument(QJsonObject{
                        {QStringLiteral("subscribe"), QJsonObject{{QStringLiteral("channel"), QStringLiteral("chatroom_%1").arg(chatroomId)}}},
                        {QStringLiteral("id"), 3}
                    }).toJson(QJsonDocument::Compact);

                    if (socket.SendText(connectCmd) && socket.SendText(sub1) && socket.SendText(sub2)) {
                        bool connectedOk = false;
                        auto refreshDeadline = Clock::now() + 40min;
                        auto lastActivity = Clock::now();
                        while (!stop && Clock::now() < refreshDeadline) {
                            QByteArray frame;
                            const auto state = socket.Receive(frame);
                            if (state == TextWebSocket::RecvState::Closed) break;
                            if (state == TextWebSocket::RecvState::Waiting) {
                                if (Clock::now() - lastActivity > 90s) break;
                                std::this_thread::sleep_for(50ms);
                                continue;
                            }
                            lastActivity = Clock::now();
                            if (state != TextWebSocket::RecvState::Message) continue;
                            for (const auto& rawLine : frame.split('\n')) {
                                const auto trimmed = rawLine.trimmed();
                                if (trimmed == "{}") {
                                    socket.SendText("{}");
                                    continue;
                                }
                                if (!connectedOk && trimmed.contains("\"connect\"")) {
                                    connectedOk = true;
                                    attempt = 0;
                                    status(TikTokChatStatus::Connected, 0);
                                }
                            }
                            auto messages = ParseKickRealtimeFrame(frame, roomId);
                            if (!messages.isEmpty()) {
                                TikTokChatBatch batch;
                                batch.messages = std::move(messages);
                                deliver(std::move(batch));
                            }
                        }
                    }
                }
            } else if (provider == QStringLiteral("pusher")) {
                const QString appKey = creds.value(QStringLiteral("app_key")).toString();
                const QString cluster = creds.value(QStringLiteral("cluster")).toString(QStringLiteral("us2"));
                const QString wsUrl = QStringLiteral("wss://ws-%1.pusher.com/app/%2?protocol=7&client=js&version=8.4.0-rc2&flash=false")
                    .arg(cluster, appKey);
                TextWebSocket socket;
                if (!appKey.isEmpty() && socket.Connect(wsUrl, kickHeaders, stop)) {
                    const QByteArray sub = QJsonDocument(QJsonObject{
                        {QStringLiteral("event"), QStringLiteral("pusher:subscribe")},
                        {QStringLiteral("data"), QJsonObject{
                            {QStringLiteral("auth"), QStringLiteral("")},
                            {QStringLiteral("channel"), QStringLiteral("chatrooms.%1.v2").arg(chatroomId)}
                        }}
                    }).toJson(QJsonDocument::Compact);
                    if (socket.SendText(sub)) {
                        attempt = 0;
                        status(TikTokChatStatus::Connected, 0);
                        auto lastPing = Clock::now();
                        while (!stop) {
                            QByteArray frame;
                            const auto state = socket.Receive(frame);
                            if (state == TextWebSocket::RecvState::Closed) break;
                            if (state == TextWebSocket::RecvState::Waiting) {
                                if (Clock::now() - lastPing > 30s) {
                                    if (!socket.SendText(R"({"event":"pusher:ping","data":{}})")) break;
                                    lastPing = Clock::now();
                                }
                                std::this_thread::sleep_for(50ms);
                                continue;
                            }
                            if (state != TextWebSocket::RecvState::Message) continue;
                            auto messages = ParseKickRealtimeFrame(frame, roomId);
                            if (!messages.isEmpty()) {
                                TikTokChatBatch batch;
                                batch.messages = std::move(messages);
                                deliver(std::move(batch));
                            }
                        }
                    }
                }
            }
        }
        if (stop) break;
        const int delay = std::min(30, 2 << std::min(attempt, 4));
        ++attempt;
        status(TikTokChatStatus::Reconnecting, delay);
        if (!WaitUntil(stop, Clock::now() + std::chrono::seconds(delay))) break;
    }
}
} // namespace

QString ChatPlatformKey(ChatPlatform platform)
{
    switch (platform) {
    case ChatPlatform::TikTok: return QStringLiteral("tiktok");
    case ChatPlatform::Twitch: return QStringLiteral("twitch");
    case ChatPlatform::Kick: return QStringLiteral("kick");
    }
    return QStringLiteral("tiktok");
}

QString ChatPlatformDisplayName(ChatPlatform platform)
{
    switch (platform) {
    case ChatPlatform::TikTok: return QStringLiteral("TikTok");
    case ChatPlatform::Twitch: return QStringLiteral("Twitch");
    case ChatPlatform::Kick: return QStringLiteral("Kick");
    }
    return QStringLiteral("TikTok");
}

std::optional<ChatPlatform> ParseChatPlatformKey(const QString& key)
{
    const auto normalized = key.trimmed().toLower();
    if (normalized == QStringLiteral("twitch")) return ChatPlatform::Twitch;
    if (normalized == QStringLiteral("kick")) return ChatPlatform::Kick;
    if (normalized == QStringLiteral("tiktok")) return ChatPlatform::TikTok;
    return std::nullopt;
}

QString NormalizeChatUsername(ChatPlatform platform, const QString& input)
{
    QString value = input.trimmed();
    if (value.contains(QStringLiteral("://")) || value.contains('/')) {
        const QUrl url = value.contains(QStringLiteral("://"))
            ? QUrl(value) : QUrl(QStringLiteral("https://") + value);
        if (url.isValid() && !url.path().isEmpty()) {
            const auto parts = url.path().split('/', Qt::SkipEmptyParts);
            if (!parts.isEmpty()) value = parts.first();
        }
    }
    while (value.startsWith('@') || value.startsWith('#')) value.remove(0, 1);
    value = value.trimmed().toLower();
    if (value.isEmpty() || value.size() > 64) return {};
    static const QRegularExpression twitchRe(QStringLiteral("^[a-z0-9_]{1,64}$"));
    static const QRegularExpression kickRe(QStringLiteral("^[a-z0-9_-]{1,64}$"));
    const auto& re = platform == ChatPlatform::Twitch ? twitchRe : kickRe;
    return re.match(value).hasMatch() ? value : QString();
}

QString ExternalChatChannel::Id() const
{
    return ChatPlatformKey(platform) + QLatin1Char(':') + username.trimmed().toLower();
}

QString ExternalChatChannel::Label() const
{
    return QStringLiteral("%1: %2").arg(ChatPlatformDisplayName(platform), username);
}

ChatDockConfig LoadChatDockConfig(const QString& path)
{
    ChatDockConfig config;
    if (path.isEmpty()) return config;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return config;
    const auto doc = QJsonDocument::fromJson(file.readAll());
    const auto root = doc.isObject() ? doc.object() : QJsonObject();
    const auto array = doc.isObject() ? root.value(QStringLiteral("channels")).toArray()
                                      : (doc.isArray() ? doc.array() : QJsonArray());
    for (const auto& item : array) {
        if (!item.isObject()) continue;
        const auto obj = item.toObject();
        const auto platform = ParseChatPlatformKey(obj.value(QStringLiteral("platform")).toString());
        if (!platform || *platform == ChatPlatform::TikTok) continue;
        const auto user = NormalizeChatUsername(*platform, obj.value(QStringLiteral("username")).toString());
        if (user.isEmpty()) continue;
        ExternalChatChannel channel{*platform, user};
        if (!config.channels.contains(channel)) config.channels.push_back(std::move(channel));
    }
    if (const auto ov = root.value(QStringLiteral("overlay")).toObject(); !ov.isEmpty()) {
        config.overlay.enabled = ov.value(QStringLiteral("enabled")).toBool(true);
        config.overlay.port = std::clamp(ov.value(QStringLiteral("port")).toInt(18765), 1024, 65535);
        config.overlay.fontSize = std::clamp(ov.value(QStringLiteral("fontSize")).toInt(15), 10, 36);
        config.overlay.showIcons = ov.value(QStringLiteral("showIcons")).toBool(true);
        config.overlay.showTimestamps = ov.value(QStringLiteral("showTimestamps")).toBool(false);
        config.overlay.fadeSeconds = std::clamp(ov.value(QStringLiteral("fadeSeconds")).toInt(0), 0, 300);
        config.overlay.bgOpacity = std::clamp(ov.value(QStringLiteral("bgOpacity")).toInt(45), 0, 100);
        config.overlay.showGifts = ov.value(QStringLiteral("showGifts")).toBool(true);
        config.overlay.showLikes = ov.value(QStringLiteral("showLikes")).toBool(true);
        config.overlay.showFloatingHearts = ov.value(QStringLiteral("showFloatingHearts")).toBool(true);
        config.overlay.showJoins = ov.value(QStringLiteral("showJoins")).toBool(true);
    }
    if (const auto snd = root.value(QStringLiteral("sound")).toObject(); !snd.isEmpty()) {
        config.sound.enabled = snd.value(QStringLiteral("enabled")).toBool(false);
        config.sound.volume = std::clamp(snd.value(QStringLiteral("volume")).toInt(50), 0, 100);
        config.sound.toneHz = std::clamp(snd.value(QStringLiteral("toneHz")).toInt(1), 0, 3000);
        config.sound.customWavPath = snd.value(QStringLiteral("customWavPath")).toString();
        config.sound.cooldownSeconds = std::clamp(snd.value(QStringLiteral("cooldownSeconds")).toInt(1), 0, 30);
    }
    return config;
}

bool SaveChatDockConfig(const QString& path, const ChatDockConfig& config)
{
    if (path.isEmpty()) return false;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QJsonArray array;
    for (const auto& channel : config.channels) {
        if (channel.platform == ChatPlatform::TikTok) continue;
        const auto user = NormalizeChatUsername(channel.platform, channel.username);
        if (user.isEmpty()) continue;
        array.push_back(QJsonObject{
            {QStringLiteral("platform"), ChatPlatformKey(channel.platform)},
            {QStringLiteral("username"), user},
        });
    }
    const QJsonObject root{
        {QStringLiteral("channels"), array},
        {QStringLiteral("overlay"), QJsonObject{
            {QStringLiteral("enabled"), config.overlay.enabled},
            {QStringLiteral("port"), config.overlay.port},
            {QStringLiteral("fontSize"), config.overlay.fontSize},
            {QStringLiteral("showIcons"), config.overlay.showIcons},
            {QStringLiteral("showTimestamps"), config.overlay.showTimestamps},
            {QStringLiteral("fadeSeconds"), config.overlay.fadeSeconds},
            {QStringLiteral("bgOpacity"), config.overlay.bgOpacity},
            {QStringLiteral("showGifts"), config.overlay.showGifts},
            {QStringLiteral("showLikes"), config.overlay.showLikes},
            {QStringLiteral("showFloatingHearts"), config.overlay.showFloatingHearts},
            {QStringLiteral("showJoins"), config.overlay.showJoins},
        }},
        {QStringLiteral("sound"), QJsonObject{
            {QStringLiteral("enabled"), config.sound.enabled},
            {QStringLiteral("volume"), config.sound.volume},
            {QStringLiteral("toneHz"), config.sound.toneHz},
            {QStringLiteral("customWavPath"), config.sound.customWavPath},
            {QStringLiteral("cooldownSeconds"), config.sound.cooldownSeconds},
        }},
    };
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (file.write(payload) != payload.size()) return false;
    return file.commit();
}

QList<ExternalChatChannel> LoadExternalChatChannels(const QString& path)
{
    return LoadChatDockConfig(path).channels;
}

bool SaveExternalChatChannels(const QString& path, const QList<ExternalChatChannel>& channels)
{
    ChatDockConfig config = LoadChatDockConfig(path);
    config.channels = channels;
    return SaveChatDockConfig(path, config);
}

std::optional<TikTokChatMessage> ParseTwitchIrcLine(const QString& line, const QString& roomId)
{
    QString rest = line.trimmed();
    if (rest.isEmpty()) return std::nullopt;

    QHash<QString, QString> tags;
    if (rest.startsWith('@')) {
        const int space = rest.indexOf(' ');
        if (space < 0) return std::nullopt;
        const auto tagPart = rest.mid(1, space - 1);
        for (const auto& entry : tagPart.split(';', Qt::SkipEmptyParts)) {
            const int eq = entry.indexOf('=');
            if (eq > 0) tags.insert(entry.left(eq), UnescapeIrcTagValue(entry.mid(eq + 1)));
        }
        rest = rest.mid(space + 1).trimmed();
    }

    QString prefix;
    if (rest.startsWith(':')) {
        const int space = rest.indexOf(' ');
        if (space < 0) return std::nullopt;
        prefix = rest.mid(1, space - 1);
        rest = rest.mid(space + 1).trimmed();
    }

    const int cmdSpace = rest.indexOf(' ');
    if (cmdSpace < 0) return std::nullopt;
    const QString command = rest.left(cmdSpace);
    rest = rest.mid(cmdSpace + 1);

    QString trailing;
    const int trailIdx = rest.indexOf(QStringLiteral(" :"));
    if (trailIdx >= 0) trailing = rest.mid(trailIdx + 2);

    if (command == QStringLiteral("PRIVMSG")) {
        QString text = trailing;
        if (text.startsWith(QStringLiteral("\x01" "ACTION ")) && text.endsWith(QChar('\x01')))
            text = text.mid(8, text.size() - 9);
        text = text.simplified();
        if (text.isEmpty()) return std::nullopt;

        QString name = tags.value(QStringLiteral("display-name")).simplified();
        if (name.isEmpty()) {
            const int bang = prefix.indexOf('!');
            name = (bang > 0 ? prefix.left(bang) : prefix).simplified();
        }
        TikTokChatMessage msg;
        msg.id = tags.value(QStringLiteral("id"));
        msg.room = roomId;
        msg.name = name;
        msg.text = text;
        msg.color = tags.value(QStringLiteral("color"));
        bool okTs = false;
        const qint64 tsMs = tags.value(QStringLiteral("tmi-sent-ts")).toLongLong(&okTs);
        if (okTs && tsMs > 0) msg.timestamp = tsMs / 1000;
        return msg;
    }

    if (command == QStringLiteral("USERNOTICE")) {
        const QString sysMsg = tags.value(QStringLiteral("system-msg")).simplified();
        const QString extra = trailing.simplified();
        QString text = sysMsg;
        if (!extra.isEmpty()) text = text.isEmpty() ? extra : QStringLiteral("%1 (%2)").arg(text, extra);
        if (text.isEmpty()) return std::nullopt;
        TikTokChatMessage msg;
        msg.id = tags.value(QStringLiteral("id"));
        msg.room = roomId;
        msg.name = tags.value(QStringLiteral("display-name")).simplified();
        if (msg.name.isEmpty()) msg.name = tags.value(QStringLiteral("login")).simplified();
        msg.text = text;
        bool okTs = false;
        const qint64 tsMs = tags.value(QStringLiteral("tmi-sent-ts")).toLongLong(&okTs);
        if (okTs && tsMs > 0) msg.timestamp = tsMs / 1000;
        return msg;
    }

    return std::nullopt;
}

QList<TikTokChatMessage> ParseKickRealtimeFrame(const QByteArray& frame, const QString& roomId)
{
    QList<TikTokChatMessage> messages;
    for (const auto& rawLine : frame.split('\n')) {
        const auto line = rawLine.trimmed();
        if (line.isEmpty() || line == "{}") continue;
        const auto doc = QJsonDocument::fromJson(line);
        if (!doc.isObject()) continue;
        const auto root = doc.object();

        // Centrifugo format: {"push":{"channel":"...","pub":{"data":{"event":"...","data":"..."}}}}
        if (root.value(QStringLiteral("push")).isObject()) {
            const auto pubData = root.value(QStringLiteral("push")).toObject()
                .value(QStringLiteral("pub")).toObject()
                .value(QStringLiteral("data")).toObject();
            const QString eventName = pubData.value(QStringLiteral("event")).toString();
            const QJsonValue dataVal = pubData.value(QStringLiteral("data"));
            if (auto msg = DecodeKickEvent(eventName,
                    dataVal.isString() ? dataVal.toString() : QString(),
                    dataVal.isObject() ? dataVal.toObject() : QJsonObject(),
                    roomId)) {
                messages.push_back(std::move(*msg));
            }
            continue;
        }

        // Pusher format: {"event":"...","data":"..."}
        const QString eventName = root.value(QStringLiteral("event")).toString();
        if (!eventName.isEmpty() && !eventName.startsWith(QStringLiteral("pusher:"))) {
            const QJsonValue dataVal = root.value(QStringLiteral("data"));
            if (auto msg = DecodeKickEvent(eventName,
                    dataVal.isString() ? dataVal.toString() : QString(),
                    dataVal.isObject() ? dataVal.toObject() : QJsonObject(),
                    roomId)) {
                messages.push_back(std::move(*msg));
            }
        }
    }
    return messages;
}

void RunExternalPlatformChat(ChatPlatform platform, const QString& username, const QString& roomId,
    const std::atomic_bool& stop, const std::function<void(TikTokChatBatch)>& deliver,
    const std::function<void(TikTokChatStatus, int)>& status)
{
    if (platform == ChatPlatform::Twitch) {
        RunTwitchChat(username, roomId, stop, deliver, status);
    } else if (platform == ChatPlatform::Kick) {
        RunKickChat(username, roomId, stop, deliver, status);
    }
}
