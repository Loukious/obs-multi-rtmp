#include "live_chat.hpp"
#include "request_cancellation.hpp"

#include <QCryptographicHash>
#include <QRandomGenerator>
#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr qsizetype chunkSize = 16384;

bool Wait(const std::atomic_bool& stop, Clock::time_point deadline)
{
    while (!stop && Clock::now() < deadline)
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + 50ms));
    return !stop;
}

QByteArray RandomBytes(qsizetype count)
{
    QByteArray result(count, '\0');
    for (auto& byte : result) byte = char(QRandomGenerator::system()->generate() & 0xff);
    return result;
}

bool ValidUpgrade(QByteArrayView response, const QByteArray& nonce)
{
    const auto lines = response.toByteArray().split('\n');
    const auto status = lines.value(0).trimmed();
    if (status != "HTTP/1.1 101" && !status.startsWith("HTTP/1.1 101 ")) return false;
    const auto accept = QCryptographicHash::hash(nonce + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
        QCryptographicHash::Sha1).toBase64();
    bool upgraded = false, connection = false, accepted = false;
    for (const auto& line : lines) {
        const auto colon = line.indexOf(':');
        if (colon < 0) continue;
        const auto key = line.first(colon).toLower();
        const auto value = line.sliced(colon + 1).trimmed();
        if (key == "upgrade") upgraded = value.toLower() == "websocket";
        if (key == "connection") {
            for (const auto& token : value.toLower().split(','))
                if (token.trimmed() == "upgrade") connection = true;
        }
        if (key == "sec-websocket-accept") accepted = value == accept;
        if (key == "sec-websocket-extensions" || key == "sec-websocket-protocol") return false;
    }
    return upgraded && connection && accepted;
}

enum class Progress { Waiting, Activity, Disconnected };

class ChatSocket {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle_{curl_easy_init(), curl_easy_cleanup};
    const std::atomic_bool& stop_;
    QByteArray input_, fragments_;
    int fragmentType_ = 0;

#if LIBCURL_VERSION_NUM >= 0x075600
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers_{nullptr, curl_slist_free_all};
    QByteArray upgrade_, nonce_;
    bool nativeWebSocket_ = false;

    static int ObserveHandshake(CURL*, curl_infotype type, char* data, size_t size, void* opaque)
    {
        if (type != CURLINFO_HEADER_OUT) return 0;
        auto& self = *static_cast<ChatSocket*>(opaque);
        for (const auto& line : QByteArray(data, qsizetype(size)).split('\n')) {
            const auto colon = line.indexOf(':');
            if (colon >= 0 && line.first(colon).compare("Sec-WebSocket-Key", Qt::CaseInsensitive) == 0)
                self.nonce_ = line.sliced(colon + 1).trimmed();
        }
        return 0;
    }

    static size_t ReadHeader(char* data, size_t size, size_t count, void* opaque)
    {
        auto& self = *static_cast<ChatSocket*>(opaque);
        const QByteArrayView line(data, qsizetype(size * count));
        if (line.startsWith("HTTP/")) self.upgrade_.clear();
        if (line.size() > chunkSize - self.upgrade_.size()) return 0;
        self.upgrade_.append(line.data(), line.size());
        return size * count;
    }

    Progress ReadWebSocket(QByteArray& message)
    {
        std::array<char, chunkSize> buffer;
        size_t read = 0;
        const curl_ws_frame* frame = nullptr;
        const auto code = curl_ws_recv(handle_.get(), buffer.data(), buffer.size(), &read, &frame);
        if (code == CURLE_AGAIN) return Progress::Waiting;
        if (code != CURLE_OK || !frame || (frame->flags & CURLWS_CLOSE))
            return Progress::Disconnected;
        if (frame->flags & (CURLWS_PING | CURLWS_PONG)) return Progress::Activity;
        if (!fragmentType_) {
            if (frame->flags & CURLWS_BINARY) fragmentType_ = 2;
            else if (frame->flags & CURLWS_TEXT) fragmentType_ = 1;
            else return Progress::Disconnected;
        }
        if (frame->bytesleft > TikTokChatPacketLimit - fragments_.size() - qsizetype(read))
            return Progress::Disconnected;
        if (fragmentType_ == 2) fragments_.append(buffer.data(), qsizetype(read));
        if (!frame->bytesleft && !(frame->flags & CURLWS_CONT)) {
            if (fragmentType_ == 2) message = std::move(fragments_);
            fragments_.clear();
            fragmentType_ = 0;
        }
        return Progress::Activity;
    }

    bool OpenWebSocket(const TikTokChatRoute& route)
    {
        for (const auto& header : {"Origin: file://", "Pragma: no-cache", "Cache-Control: no-cache",
                 "Accept-Language: en-US"}) {
            auto* next = curl_slist_append(headers_.get(), header);
            if (!next) return false;
            if (!headers_) headers_.reset(next);
        }
        auto* curl = handle_.get();
        const auto url = route.url.toEncoded();
        curl_easy_setopt(curl, CURLOPT_URL, url.constData());
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 12000L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, route.userAgent.constData());
        curl_easy_setopt(curl, CURLOPT_COOKIE, route.cookies.constData());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers_.get());
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, ReadHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, this);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
            +[](char*, size_t size, size_t count, void*) -> size_t { return size * count; });
        // Capture libcurl's generated key to validate the server's response.
        // The callback discards all debug output.
        curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, ObserveHandshake);
        curl_easy_setopt(curl, CURLOPT_DEBUGDATA, this);
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
        const auto result = curl_easy_perform(curl);
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 0L);
        // This deadline is for the upgrade only. Older libcurl versions
        // continue to apply it to WebSocket sends after curl_easy_perform.
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 0L);
        nativeWebSocket_ = result == CURLE_OK && !nonce_.isEmpty() && ValidUpgrade(upgrade_, nonce_);
        return nativeWebSocket_;
    }
#endif

    Progress Fill()
    {
        std::array<char, chunkSize> buffer;
        size_t read = 0;
        const auto code = curl_easy_recv(handle_.get(), buffer.data(), buffer.size(), &read);
        if (code == CURLE_AGAIN) return Progress::Waiting;
        if (code != CURLE_OK || !read || input_.size() + qsizetype(read) > TikTokChatPacketLimit + chunkSize)
            return Progress::Disconnected;
        input_.append(buffer.data(), qsizetype(read));
        return Progress::Activity;
    }

    bool Write(QByteArrayView bytes, bool binary = false)
    {
#if LIBCURL_VERSION_NUM < 0x075600
        (void)binary;
#endif
        const auto deadline = Clock::now() + 5s;
        for (qsizetype offset = 0; offset < bytes.size();) {
            if (stop_ || Clock::now() >= deadline) return false;
            size_t sent = 0;
            const auto length = size_t(bytes.size() - offset);
#if LIBCURL_VERSION_NUM >= 0x075600
            const auto code = nativeWebSocket_ && binary
                ? curl_ws_send(handle_.get(), bytes.data() + offset, length, &sent, 0, CURLWS_BINARY)
                : curl_easy_send(handle_.get(), bytes.data() + offset, length, &sent);
#else
            const auto code = curl_easy_send(handle_.get(), bytes.data() + offset, length, &sent);
#endif
            if (code == CURLE_AGAIN) { Wait(stop_, Clock::now() + 25ms); continue; }
            if (code != CURLE_OK || !sent) return false;
            offset += qsizetype(sent);
        }
        return true;
    }

    bool Send(int opcode, QByteArrayView payload)
    {
        QByteArray frame;
        frame.reserve(payload.size() + 14);
        frame.append(char(0x80 | opcode));
        if (payload.size() < 126) {
            frame.append(char(0x80 | payload.size()));
        } else if (payload.size() <= 65535) {
            frame.append(char(0x80 | 126));
            frame.append(char(payload.size() >> 8));
            frame.append(char(payload.size()));
        } else {
            frame.append(char(0x80 | 127));
            for (int shift = 56; shift >= 0; shift -= 8) frame.append(char(quint64(payload.size()) >> shift));
        }
        const auto mask = RandomBytes(4);
        frame += mask;
        for (qsizetype i = 0; i < payload.size(); ++i)
            frame.append(char(payload[i] ^ mask[i % 4]));
        return Write(frame);
    }

    Progress Parse(QByteArray& message)
    {
        const auto byte = [&](qsizetype index) { return static_cast<unsigned char>(input_[index]); };
        if (input_.size() < 2) return Progress::Waiting;
        const auto first = byte(0), second = byte(1);
        if ((first & 0x70) || (second & 0x80)) return Progress::Disconnected;
        const bool final = (first & 0x80) != 0;
        const int opcode = first & 0xf;
        quint64 size = second & 0x7f;
        qsizetype offset = 2;
        if (size >= 126) {
            const auto extra = size == 126 ? 2 : 8;
            if (input_.size() < 2 + extra) return Progress::Waiting;
            size = 0;
            for (int i = 0; i < extra; ++i) size = (size << 8) | byte(offset++);
            if (size < (extra == 2 ? 126u : 65536u)) return Progress::Disconnected;
        }
        const bool control = opcode >= 8;
        if (size > quint64(TikTokChatPacketLimit) || (control && (!final || size > 125)))
            return Progress::Disconnected;
        if (size > quint64(input_.size() - offset)) return Progress::Waiting;
        const auto payload = input_.sliced(offset, qsizetype(size));
        input_.remove(0, offset + qsizetype(size));
        switch (opcode) {
        case 8: return Progress::Disconnected;
        case 9: return Send(10, payload) ? Progress::Activity : Progress::Disconnected;
        case 10: return Progress::Activity;
        case 0:
            if (!fragmentType_ || payload.size() > TikTokChatPacketLimit - fragments_.size())
                return Progress::Disconnected;
            fragments_ += payload;
            if (final) {
                if (fragmentType_ == 2) message = std::move(fragments_);
                fragments_.clear();
                fragmentType_ = 0;
            }
            break;
        case 1:
        case 2:
            if (fragmentType_) return Progress::Disconnected;
            if (!final) {
                fragmentType_ = opcode;
                fragments_ = payload;
            } else if (opcode == 2) {
                message = payload;
            }
            break;
        default: return Progress::Disconnected;
        }
        return Progress::Activity;
    }

public:
    explicit ChatSocket(const std::atomic_bool& stop) : stop_(stop) {}

    bool Open(const TikTokChatRoute& route)
    {
        if (!handle_ || !route.url.isValid() || route.url.host().isEmpty() || stop_) return false;
        auto endpoint = route.url;
#ifdef TIKTOK_NATIVE_TESTING
        if (endpoint.scheme() == "ws" && endpoint.host() == "127.0.0.1") endpoint.setScheme("http");
        else
#endif
        if (endpoint.scheme() == "wss") endpoint.setScheme("https");
        else return false;
        const auto url = endpoint.toEncoded();
        auto* curl = handle_.get();
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        set_tiktok_request_cancellation(curl);
#if LIBCURL_VERSION_NUM >= 0x075600
        const auto* info = curl_version_info(CURLVERSION_NOW);
        const auto scheme = route.url.scheme().toLatin1();
        for (auto protocols = info->protocols; *protocols; ++protocols) {
            if (QByteArrayView(*protocols) == scheme)
                return OpenWebSocket(route);
        }
#endif
        curl_easy_setopt(curl, CURLOPT_URL, url.constData());
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 12000L);
        if (curl_easy_perform(curl) != CURLE_OK) return false;

        const auto nonce = RandomBytes(16).toBase64();
        auto target = endpoint.path(QUrl::FullyEncoded).toLatin1();
        if (target.isEmpty()) target = "/";
        if (endpoint.hasQuery()) target += '?' + endpoint.query(QUrl::FullyEncoded).toLatin1();
        auto host = endpoint.host().toLatin1();
        if (endpoint.port() != -1) host += ':' + QByteArray::number(endpoint.port());
        QByteArray request = "GET " + target + " HTTP/1.1\r\nHost: " + host +
            "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13"
            "\r\nSec-WebSocket-Key: " + nonce + "\r\nOrigin: file://"
            "\r\nPragma: no-cache\r\nCache-Control: no-cache\r\nAccept-Language: en-US\r\n";
        if (!route.userAgent.isEmpty()) request += "User-Agent: " + route.userAgent + "\r\n";
        if (!route.cookies.isEmpty()) request += "Cookie: " + route.cookies + "\r\n";
        request += "\r\n";
        if (!Write(request)) return false;
        const auto deadline = Clock::now() + 10s;
        while (!stop_ && Clock::now() < deadline) {
            const auto end = input_.indexOf("\r\n\r\n");
            if (end >= 0) {
                if (end > chunkSize || !ValidUpgrade(QByteArrayView(input_).first(end), nonce)) return false;
                input_.remove(0, end + 4);
                return true;
            }
            if (input_.size() > chunkSize) return false;
            const auto progress = Fill();
            if (progress == Progress::Disconnected) return false;
            if (progress == Progress::Waiting) Wait(stop_, Clock::now() + 25ms);
        }
        return false;
    }

    bool SendBinary(QByteArrayView data)
    {
#if LIBCURL_VERSION_NUM >= 0x075600
        if (nativeWebSocket_) return Write(data, true);
#endif
        return Send(2, data);
    }

    Progress Read(QByteArray& message)
    {
#if LIBCURL_VERSION_NUM >= 0x075600
        if (nativeWebSocket_) return ReadWebSocket(message);
#endif
        const auto buffered = Parse(message);
        if (buffered != Progress::Waiting) return buffered;
        const auto received = Fill();
        return received == Progress::Activity ? Parse(message) : received;
    }
};

void StreamChat(ChatSocket& socket, int heartbeatMs, const std::atomic_bool& stop,
    const TikTokChatDeliver& deliver)
{
    const auto heartbeat = TikTokChatHeartbeat();
    const auto interval = std::chrono::milliseconds(heartbeatMs);
    const auto timeout = std::max(45000ms, interval * 3);
    auto lastReceived = Clock::now();
    auto nextHeartbeat = lastReceived;
    while (!stop) {
        const auto now = Clock::now();
        if (now >= nextHeartbeat) {
            if (!socket.SendBinary(heartbeat)) return;
            nextHeartbeat = now + interval;
        }
        QByteArray packet;
        const auto progress = socket.Read(packet);
        if (progress == Progress::Disconnected || now - lastReceived > timeout) return;
        if (progress == Progress::Waiting) { Wait(stop, now + 30ms); continue; }
        lastReceived = now;
        if (packet.isEmpty()) continue;
        auto batch = DecodeTikTokChatPush(packet);
        if (!batch.valid || batch.closed) return;
        if (!batch.ack.isEmpty() && !socket.SendBinary(batch.ack)) return;
        deliver(std::move(batch));
    }
}
}

void RunTikTokChat(TikTokStudioAccountCredentials account, const QString& room, QString cursor,
    QString internalExt, const std::atomic_bool& stop, TikTokChatDeliver deliver, TikTokChatStatusChanged status)
{
    TikTokRequestCancellation cancellation(&stop);
    constexpr std::array delays{1, 2, 4, 8, 15, 30};
    size_t retry = 0;
    bool freshRoute = false;
    const auto receive = [&](TikTokChatBatch batch) {
        if (!batch.cursor.isEmpty()) cursor = batch.cursor;
        if (!batch.internalExt.isEmpty()) internalExt = batch.internalExt;
        if (!stop) deliver(std::move(batch));
    };
    while (!stop) {
        status(TikTokChatStatus::Connecting, 0);
        const auto requestCursor = freshRoute ? QString() : cursor;
        const auto requestExt = freshRoute ? QString() : internalExt;
        auto bootstrap = FetchTikTokChat(account, room, requestCursor, requestExt);
        if (stop) return;
        if (bootstrap.valid) {
            const auto route = MakeTikTokChatRoute(account, room, bootstrap,
                bootstrap.cursor.isEmpty() ? requestCursor : bootstrap.cursor,
                bootstrap.internalExt.isEmpty() ? requestExt : bootstrap.internalExt);
            if (freshRoute && !route.url.isEmpty()) {
                cursor.clear();
                internalExt.clear();
            }
            // A cursor fetch can return missed events without a socket route.
            // Keep those events and request a fresh route for the next attempt.
            freshRoute = route.url.isEmpty() && (!requestCursor.isEmpty() || !requestExt.isEmpty());
            const auto interval = bootstrap.heartbeatMs;
            receive(std::move(bootstrap));
            ChatSocket socket(stop);
            if (socket.Open(route)) {
                status(TikTokChatStatus::Connected, 0);
                const auto opened = Clock::now();
                StreamChat(socket, interval, stop, receive);
                if (Clock::now() - opened >= 30s) retry = 0;
            }
        }
        if (stop) return;
        const auto delay = delays[retry];
        if (retry + 1 < delays.size()) ++retry;
        status(TikTokChatStatus::Reconnecting, delay);
        Wait(stop, Clock::now() + std::chrono::seconds(delay));
    }
}

#ifdef TIKTOK_NATIVE_TESTING
bool TestTikTokChatSocket(const QUrl& url, const std::atomic_bool& stop, TikTokChatDeliver deliver)
{
    TikTokRequestCancellation cancellation(&stop);
    ChatSocket socket(stop);
    if (!socket.Open({url, {}, {}})) return false;
    StreamChat(socket, 5000, stop, deliver);
    return true;
}
#endif
