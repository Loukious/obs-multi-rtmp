// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#include "anchor_socket.hpp"

#include "domain_routing.hpp"
#include "passport_token.hpp"
#include "request_cancellation.hpp"
#include "tiktok_request_signer.hpp"
#include "tiktok_studio_session.hpp"
#include "client_versions.hpp"
#include "zstd_dict.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QUuid>
#include <QVariant>

#include <curl/curl.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

namespace tiktok_anchor {
namespace {
using namespace std::chrono_literals;
constexpr qsizetype PacketLimit = 8 * 1024 * 1024;
constexpr qsizetype ChunkSize = 16384;

const QStringList SocketCommonKeys{
    "app_language", "app_type", "channel", "device_type", "language", "resolution", "update_version_code", "cdid",
    "sys_region", "uoo", "last_install_time", "timezone_name", "residence", "ac", "effect_sdk_version",
    "current_network_quality_info", "device_id", "mcc_mnc", "version_code", "ab_version", "device_platform",
    "region", "aid", "_rticket", "manifest_version_code", "current_region", "iid", "host_abi", "locale", "openudid",
    "content_language", "is_pad", "ac2", "os_api", "webcast_locale", "dpi", "carrier_region", "os", "os_version",
    "timezone_offset", "carrier_region_v2", "webcast_sdk_version", "app_name", "version_name", "device_brand",
    "op_region", "webcast_language", "build_number", "ts"};

void Varint(QByteArray& out, quint64 value)
{
    while (value > 127) { out.append(char((value & 127) | 128)); value >>= 7; }
    out.append(char(value));
}
void Uint(QByteArray& out, int number, quint64 value) { Varint(out, quint64(number) << 3); Varint(out, value); }
void Float(QByteArray& out, int number, double value)
{
    Varint(out, (quint64(number) << 3) | 5);
    const float single = float(value);
    char bytes[4];
    std::memcpy(bytes, &single, 4);   // little-endian on every supported platform
    out.append(bytes, 4);
}
void Bytes(QByteArray& out, int number, const QByteArray& value)
{
    Varint(out, (quint64(number) << 3) | 2);
    Varint(out, quint64(value.size()));
    out += value;
}
void String(QByteArray& out, int number, const QByteArray& value) { if (!value.isEmpty()) Bytes(out, number, value); }

bool ReadVarint(const QByteArray& data, qsizetype& offset, quint64& value)
{
    value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (offset >= data.size()) return false;
        const auto byte = quint8(data[offset++]);
        value |= quint64(byte & 127) << shift;
        if (!(byte & 128)) return true;
    }
    return false;
}

struct Field { int number = 0; int wire = 0; quint64 value = 0; QByteArray bytes; };
bool Fields(const QByteArray& data, QList<Field>& out)
{
    qsizetype offset = 0;
    while (offset < data.size()) {
        quint64 tag = 0;
        if (!ReadVarint(data, offset, tag) || !(tag >> 3)) return false;
        Field field{int(tag >> 3), int(tag & 7)};
        if (field.wire == 0) {
            if (!ReadVarint(data, offset, field.value)) return false;
        } else if (field.wire == 2) {
            quint64 size = 0;
            if (!ReadVarint(data, offset, size) || size > quint64(data.size() - offset)) return false;
            field.bytes = data.mid(offset, qsizetype(size));
            offset += qsizetype(size);
        } else if (field.wire == 1 || field.wire == 5) {
            const qsizetype size = field.wire == 1 ? 8 : 4;
            if (offset + size > data.size()) return false;
            offset += size;
        } else {
            return false;
        }
        out.push_back(std::move(field));
    }
    return true;
}

QByteArray Gunzip(const QByteArray& input, bool* ok)
{
    *ok = false;
    z_stream stream{};
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) return {};
    QByteArray out;
    std::array<char, ChunkSize> buffer;
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = uInt(input.size());
    int code = Z_OK;
    while (code == Z_OK) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = uInt(buffer.size());
        code = inflate(&stream, Z_NO_FLUSH);
        out.append(buffer.data(), qsizetype(buffer.size() - stream.avail_out));
        if (out.size() > PacketLimit) { code = Z_DATA_ERROR; break; }
        if (code == Z_BUF_ERROR && stream.avail_in == 0) break;
    }
    inflateEnd(&stream);
    *ok = code == Z_STREAM_END;
    return out;
}

// Chromium's net error numbers for x-tt-request-tag's wsr-nerr (1006 = closed abnormally).
constexpr int ErrFailed = -2, ErrTimedOut = -7, ErrClosed = 1006;

QByteArray TraceId(const QString& deviceId)
{
    bool valid = false;
    const qulonglong device = deviceId.toULongLong(&valid);
    if (!valid || !device) return {};
    const auto hex = [](qulonglong value, int width) { return QByteArray::number(value, 16).rightJustified(width, '0'); };
    const QByteArray trace = hex(quint32(QDateTime::currentMSecsSinceEpoch()), 8) + "10" + hex(device, 16) +
        hex(QRandomGenerator::global()->bounded(256), 2) + hex(1233, 4);
    return "00-" + trace + '-' + trace.left(16) + "-01";
}

QByteArray RandomBytes(qsizetype count)
{
    QByteArray result(count, '\0');
    for (auto& byte : result) byte = char(QRandomGenerator::system()->generate() & 0xff);
    return result;
}

// A WebSocket client with Chromium's handshake tail, permessage-deflate offer and pbbp2 subprotocol.
class Socket {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle_{curl_easy_init(), curl_easy_cleanup};
    const std::atomic_bool& stop_;
    QByteArray input_, fragments_;
    int fragmentType_ = 0;
    bool fragmentCompressed_ = false;
    bool deflate_ = false, serverNoContext_ = false, clientNoContext_ = false;
    int clientBits_ = 15;
    int pingInterval_ = 0;   // the server's Handshake-Options ping-interval, seconds
    z_stream inflater_{}, deflater_{};
    bool inflaterReady_ = false, deflaterReady_ = false;

    bool Write(QByteArrayView bytes)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        for (qsizetype offset = 0; offset < bytes.size();) {
            if (stop_ || std::chrono::steady_clock::now() >= deadline) return false;
            size_t sent = 0;
            const auto code = curl_easy_send(handle_.get(), bytes.data() + offset, size_t(bytes.size() - offset), &sent);
            if (code == CURLE_AGAIN) { std::this_thread::sleep_for(10ms); continue; }
            if (code != CURLE_OK || !sent) return false;
            offset += qsizetype(sent);
        }
        return true;
    }
    int Fill()   // 1 data, 0 nothing yet, -1 closed
    {
        std::array<char, ChunkSize> buffer;
        size_t read = 0;
        const auto code = curl_easy_recv(handle_.get(), buffer.data(), buffer.size(), &read);
        if (code == CURLE_AGAIN) return 0;
        if (code != CURLE_OK || !read || input_.size() + qsizetype(read) > PacketLimit + ChunkSize) return -1;
        input_.append(buffer.data(), qsizetype(read));
        return 1;
    }
    bool SendFrame(int opcode, QByteArrayView payload, bool compressed)
    {
        QByteArray frame;
        frame.append(char(0x80 | (compressed ? 0x40 : 0) | opcode));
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
        for (qsizetype i = 0; i < payload.size(); ++i) frame.append(char(payload[i] ^ mask[i % 4]));
        return Write(frame);
    }
    bool Deflate(const QByteArray& message, QByteArray& out)
    {
        if (!deflaterReady_) {
            if (deflateInit2(&deflater_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -std::clamp(clientBits_, 9, 15), 8,
                    Z_DEFAULT_STRATEGY) != Z_OK) return false;
            deflaterReady_ = true;
        }
        std::array<char, ChunkSize> buffer;
        deflater_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(message.data()));
        deflater_.avail_in = uInt(message.size());
        do {
            deflater_.next_out = reinterpret_cast<Bytef*>(buffer.data());
            deflater_.avail_out = uInt(buffer.size());
            if (deflate(&deflater_, Z_SYNC_FLUSH) == Z_STREAM_ERROR) return false;
            out.append(buffer.data(), qsizetype(buffer.size() - deflater_.avail_out));
        } while (deflater_.avail_out == 0);
        if (out.endsWith(QByteArrayView("\x00\x00\xff\xff", 4))) out.chop(4);
        if (clientNoContext_) deflateReset(&deflater_);
        return true;
    }
    bool Inflate(QByteArray message, QByteArray& out)
    {
        if (!inflaterReady_) {
            if (inflateInit2(&inflater_, -15) != Z_OK) return false;
            inflaterReady_ = true;
        }
        message.append(QByteArrayView("\x00\x00\xff\xff", 4));
        std::array<char, ChunkSize> buffer;
        inflater_.next_in = reinterpret_cast<Bytef*>(message.data());
        inflater_.avail_in = uInt(message.size());
        while (inflater_.avail_in > 0) {
            inflater_.next_out = reinterpret_cast<Bytef*>(buffer.data());
            inflater_.avail_out = uInt(buffer.size());
            const int code = inflate(&inflater_, Z_SYNC_FLUSH);
            if (code != Z_OK && code != Z_BUF_ERROR && code != Z_STREAM_END) return false;
            out.append(buffer.data(), qsizetype(buffer.size() - inflater_.avail_out));
            if (out.size() > PacketLimit) return false;
            if (code == Z_BUF_ERROR || code == Z_STREAM_END) break;
        }
        if (serverNoContext_) inflateReset(&inflater_);
        return true;
    }
    bool Accept(QByteArrayView response, const QByteArray& nonce)
    {
        const auto lines = response.toByteArray().split('\n');
        const auto status = lines.value(0).trimmed();
        if (status != "HTTP/1.1 101" && !status.startsWith("HTTP/1.1 101 ")) return false;
        const auto expected = QCryptographicHash::hash(nonce + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
            QCryptographicHash::Sha1).toBase64();
        bool upgraded = false, connection = false, accepted = false;
        for (const auto& line : lines) {
            const auto colon = line.indexOf(':');
            if (colon < 0) continue;
            const auto key = line.first(colon).trimmed().toLower();
            const auto value = line.sliced(colon + 1).trimmed();
            if (key == "upgrade") upgraded = value.toLower() == "websocket";
            if (key == "connection")
                for (const auto& token : value.toLower().split(',')) connection |= token.trimmed() == "upgrade";
            if (key == "sec-websocket-accept") accepted = value == expected;
            if (key == "sec-websocket-protocol" && value != "pbbp2") return false;
            if (key == "handshake-options")
                for (const auto& option : value.split(';')) {
                    const auto parts = option.split('=');
                    if (parts.size() == 2 && parts[0].trimmed() == "ping-interval") pingInterval_ = parts[1].trimmed().toInt();
                }
            if (key == "sec-websocket-extensions") {
                const auto parts = value.split(';');
                if (parts.value(0).trimmed().toLower() != "permessage-deflate" || deflate_) return false;
                deflate_ = true;
                for (qsizetype i = 1; i < parts.size(); ++i) {
                    const auto param = parts[i].trimmed().toLower();
                    if (param == "server_no_context_takeover") serverNoContext_ = true;
                    else if (param == "client_no_context_takeover") clientNoContext_ = true;
                    else if (param.startsWith("client_max_window_bits")) {
                        const auto eq = param.indexOf('=');
                        if (eq > 0) clientBits_ = param.sliced(eq + 1).trimmed().toInt();
                    } else if (!param.startsWith("server_max_window_bits")) return false;
                }
            }
        }
        return upgraded && connection && accepted;
    }

public:
    explicit Socket(const std::atomic_bool& stop) : stop_(stop) {}
    ~Socket()
    {
        if (inflaterReady_) inflateEnd(&inflater_);
        if (deflaterReady_) deflateEnd(&deflater_);
    }
    bool Open(const QUrl& url, const HeaderList& headers, int* error)
    {
        *error = ErrFailed;
        if (!handle_ || stop_) return false;
        auto endpoint = url;
#ifdef TIKTOK_NATIVE_TESTING
        if (endpoint.scheme() == "ws" && endpoint.host() == "127.0.0.1") endpoint.setScheme("http");
        else
#endif
        if (endpoint.scheme() == "wss") endpoint.setScheme("https");
        else return false;
        auto* curl = handle_.get();
        const auto address = endpoint.toEncoded();
        curl_easy_setopt(curl, CURLOPT_URL, address.constData());
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 12000L);
        set_tiktok_request_cancellation(curl);
        const auto connected = curl_easy_perform(curl);
        if (connected != CURLE_OK) {
            *error = connected == CURLE_OPERATION_TIMEDOUT ? ErrTimedOut : connected == CURLE_COULDNT_RESOLVE_HOST ? -105
                : connected == CURLE_COULDNT_CONNECT ? -102 : ErrFailed;
            return false;
        }
        const auto nonce = RandomBytes(16).toBase64();
        auto target = endpoint.path(QUrl::FullyEncoded).toLatin1();
        if (target.isEmpty()) target = "/";
        if (endpoint.hasQuery()) target += '?' + endpoint.query(QUrl::FullyEncoded).toLatin1();
        auto host = endpoint.host().toLatin1();
        if (endpoint.port() != -1) host += ':' + QByteArray::number(endpoint.port());
        QByteArray request = "GET " + target + " HTTP/1.1\r\nHost: " + host + "\r\n";
        for (const auto& [name, value] : headers) request += name + ": " + value + "\r\n";
        request += "Sec-WebSocket-Key: " + nonce + "\r\nSec-WebSocket-Extensions: permessage-deflate; client_max_window_bits"
            "\r\nSec-WebSocket-Protocol: pbbp2\r\n\r\n";
        if (!Write(request)) return false;
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!stop_ && std::chrono::steady_clock::now() < deadline) {
            const auto end = input_.indexOf("\r\n\r\n");
            if (end >= 0) {
                if (end > ChunkSize || !Accept(QByteArrayView(input_).first(end), nonce)) return false;
                input_.remove(0, end + 4);
                return true;
            }
            if (input_.size() > ChunkSize) return false;
            const auto progress = Fill();
            if (progress < 0) { *error = ErrClosed; return false; }
            if (!progress) std::this_thread::sleep_for(20ms);
        }
        *error = ErrTimedOut;
        return false;
    }
    [[nodiscard]] int PingInterval() const { return pingInterval_; }
    bool Ping() { return SendFrame(9, {}, false); }
    bool Send(const QByteArray& message)
    {
        if (!deflate_) return SendFrame(2, message, false);
        QByteArray compressed;
        return Deflate(message, compressed) && SendFrame(2, compressed, true);
    }
    // 1 message, 0 nothing complete yet, -1 disconnected.
    int Read(QByteArray& message)
    {
        for (;;) {
            const auto byte = [&](qsizetype index) { return quint8(input_[index]); };
            if (input_.size() >= 2) {
                const auto first = byte(0), second = byte(1);
                if ((first & 0x30) || (second & 0x80)) return -1;
                const bool final = first & 0x80, rsv1 = first & 0x40;
                const int opcode = first & 0xf;
                quint64 size = second & 0x7f;
                qsizetype offset = 2;
                bool complete = true;
                if (size >= 126) {
                    const int extra = size == 126 ? 2 : 8;
                    if (input_.size() < 2 + extra) complete = false;
                    else { size = 0; for (int i = 0; i < extra; ++i) size = (size << 8) | byte(offset++); }
                }
                if (complete && size > quint64(PacketLimit)) return -1;
                if (complete && size <= quint64(input_.size() - offset)) {
                    const auto payload = input_.mid(offset, qsizetype(size));
                    input_.remove(0, offset + qsizetype(size));
                    if (opcode == 8) return -1;
                    if (opcode == 9) { if (!SendFrame(10, payload, false)) return -1; continue; }
                    if (opcode == 10) continue;
                    if (opcode == 1 || opcode == 2) {
                        if (fragmentType_) return -1;
                        fragmentType_ = opcode;
                        fragmentCompressed_ = rsv1 && deflate_;
                        fragments_ = payload;
                    } else if (opcode == 0) {
                        if (!fragmentType_ || fragments_.size() + payload.size() > PacketLimit) return -1;
                        fragments_ += payload;
                    } else {
                        return -1;
                    }
                    if (!final) continue;
                    const int type = fragmentType_;
                    fragmentType_ = 0;
                    QByteArray data = std::move(fragments_);
                    fragments_.clear();
                    if (fragmentCompressed_) {
                        QByteArray inflated;
                        if (!Inflate(data, inflated)) return -1;
                        data = std::move(inflated);
                    }
                    if (type != 2) continue;
                    message = std::move(data);
                    return 1;
                }
            }
            const int progress = Fill();
            if (progress <= 0) return progress;
        }
    }
};

struct Frame {
    QString id;
    quint64 seqid = 0, logid = 0;
    quint32 service = ImService;
    HeaderList headers;
    QByteArray encoding, type, payload;
    qint64 timestamp = 0;
};

struct Planned {
    qint64 dueMs = 0;
    bool heartbeat = true;
    quint64 seq = 0;
    Frame frame;
    QByteArray cylons;
    // A status message's counters before it was prepared (to prepare it again) and its status.
    qint64 rollbackSeq = 0, rollbackDueMs = 0;
    int rollbackMode = 1, status = 2;
};

class Runner {
public:
    Runner(const TikTokStudioLive& live, const std::atomic_bool& stop, Hooks hooks)
        : live_(live), stop_(stop), hooks_(std::move(hooks)),
          telemetry_(1080, 1920, 30, 2500, QRandomGenerator::system()->generate())
    {
        if (!hooks_.nowMs) hooks_.nowMs = [] { return QDateTime::currentMSecsSinceEpoch(); };
        if (!hooks_.status) hooks_.status = [] { return 2; };
        if (!hooks_.sign) hooks_.sign = [this](const QList<SignItem>& items, QString* error) {
            HostedSigningServiceConfig service;
            service.base_url = HostedSigningServiceConfig::resolve_url(live_.account.signer_api_url);
            service.api_key = live_.account.rapidapi_key;
            service.api_key_header = live_.account.signer_api_key_header;
            QList<TikTokWebSocketSignatureItem> list;
            for (const auto& item : items) list.push_back({item.id, item.url, item.timestamp, item.body, item.hasBody});
            auto result = RapidApiRequestSigner::fetch_websocket(service, list);
            if (error) *error = result.error;
            return result.cylons;
        };
        if (!hooks_.uplink) hooks_.uplink = [this](qint64 seq, const QByteArray& payload, const QString& msgId, qint64 ms) {
            send_tiktok_room_uplink(live_, seq, StatusService, payload, msgId, ms);
        };
        nextStatusMs_ = Now() + StatusIntervalSeconds * 1000;
    }

    void Run()
    {
        constexpr std::array delays{1, 2, 4, 8, 15, 30};
        int reconnects = 0, lastError = 0;
        size_t failures = 0;
        while (!stop_) {
            openedMs_ = 0;
            lastError = Session(reconnects, lastError);
            if (stop_) break;
            if (openedMs_ && Now() - openedMs_ >= 30000) failures = 0;
            const int delay = delays[std::min(failures, delays.size() - 1)];
            ++failures;
            ++reconnects;
            Idle(qint64(delay) * 1000);
        }
    }

private:
    qint64 Now() const { return hooks_.nowMs(); }
    void Pause() const { std::this_thread::sleep_for(15ms); }
    quint64 Random63() { return (QRandomGenerator::system()->generate64() >> 1) | 1; }

    QByteArray StatusMessage(qint64 nowMs, quint64* seq, QString* msgId)
    {
        *seq = quint64(++statusSeq_);
        const int mode = reportMode_;
        reportMode_ = 1 - reportMode_;
        *msgId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        return StatusPayload(telemetry_.Values(mode, live_.room_id.toULongLong(), live_.stream_id.toULongLong(),
            hooks_.status(), nowMs));
    }
    void Idle(qint64 waitMs)
    {
        const auto deadline = Now() + waitMs;
        while (!stop_ && Now() < deadline) {
            if (Now() >= nextStatusMs_) {
                const auto now = Now();
                nextStatusMs_ = now + StatusIntervalSeconds * 1000;
                quint64 seq = 0; QString msgId;
                const auto payload = StatusMessage(now, &seq, &msgId);
                hooks_.uplink(qint64(seq), payload, msgId, now);
                continue;
            }
            Pause();
        }
    }

    QHash<QString, QByteArray> Sign(const QList<Frame>& frames, const QString& url, QString* error)
    {
        QList<SignItem> items;
        for (const auto& frame : frames) items.push_back({frame.id, url, frame.timestamp, frame.payload, true});
        return hooks_.sign(items, error);
    }
    static QByteArray Encoded(const Frame& frame, const QByteArray& cylons)
    {
        auto headers = frame.headers;
        headers.push_back({"X-Cylons", cylons});
        return EncodeFrame(frame.seqid, frame.logid, frame.service, 1, headers, frame.encoding, frame.type, frame.payload);
    }
    Frame Heartbeat(quint64 seq, qint64 timestamp, double exp) const
    {
        HeaderList headers{{"nqe_score", "8"}};
        if (exp > 0) headers.push_back({"exp_score", QByteArray::number(exp, 'f', 2)});   // HashMap order
        return {QStringLiteral("hb%1").arg(seq), seq, seq, ImService, headers, "pb", "hb",
            HeartbeatPayload(live_.room_id.toULongLong(), seq), timestamp};
    }
    Planned StatusFrame(qint64 dueMs)
    {
        Planned entry;
        entry.dueMs = dueMs;
        entry.heartbeat = false;
        entry.rollbackSeq = statusSeq_;
        entry.rollbackMode = reportMode_;
        entry.rollbackDueMs = nextStatusMs_;
        entry.status = hooks_.status();
        quint64 seq = 0; QString msgId;
        const auto payload = StatusMessage(dueMs, &seq, &msgId);
        entry.seq = seq;
        entry.frame = {QStringLiteral("st%1").arg(seq), seq, quint64(dueMs), StatusService,
            {{"livesdk_ws_up_msg_id", msgId.toUtf8()}, {"livesdk_ws_up_client_time_ms", QByteArray::number(dueMs)}},
            "pb", "", payload, dueMs / 1000};
        return entry;
    }
    void DropStatuses(QList<Planned>& planned)
    {
        for (const auto& entry : planned) {
            if (entry.heartbeat) continue;
            statusSeq_ = entry.rollbackSeq; reportMode_ = entry.rollbackMode; nextStatusMs_ = entry.rollbackDueMs;
            break;
        }
        planned.removeIf([](const Planned& entry) { return !entry.heartbeat; });
    }

    int Session(int reconnects, int lastError)
    {
        const auto& account = live_.account;
        const auto ids = account.device_profile.value("identifiers").toObject();
        const auto common = mobile_request_params(account, {});
        // The app asks for zstd_dict once its Gecko dictionary is on the device, gzip until then.
        dictionary_ = hooks_.dictionary ? hooks_.dictionary() : tiktok_zstd_dictionary(account);
        const auto params = SocketParams(common, live_.room_id,
            QString::fromUtf8(tiktok_cookie_value(account.cookie_jar, "sessionid")),
            ids.value("cdid").toString(), ids.value("openudid").toString(),
            dictionary_ ? QStringLiteral("zstd_dict") : QStringLiteral("gzip"), dictionary_ ? dictionary_->version() : QString());
        // TTNet sends the socket to TNC's host for webcast-ws.tiktokv.com, keeping it as Origin.
        const auto tnc = hooks_.tnc ? hooks_.tnc() : tiktok_tnc_state(account);
        QString host = tiktok_resolve_host(SocketHost, tnc.maps);
        if (host.isEmpty()) host = SocketHost;
        const QString query = QString::fromLatin1(AndroidQuery(params));
        const QString frameUrl = QStringLiteral("wss://%1%2").arg(SocketHost, SocketPath);
        const QString url = QStringLiteral("wss://%1%2?").arg(host, SocketPath) + query;
        QByteArray sdkVersion;
        for (const auto& [key, value] : common) if (key == "webcast_sdk_version") sdkVersion = value.toUtf8();
        QUrl target = hooks_.socketUrlOverride.isEmpty() ? QUrl(url, QUrl::StrictMode) : hooks_.socketUrlOverride;
        if (!hooks_.socketUrlOverride.isEmpty()) target.setQuery(query, QUrl::StrictMode);
        QString error;
        const auto handshake = hooks_.sign({{QStringLiteral("handshake"), url, Now() / 1000, {}, false}}, &error);
        if (!handshake.contains("handshake")) return ErrFailed;
        const auto headers = HandshakeHeaders(mobile_user_agent(account.device_profile), sdkVersion,
            tiktok_android_release().value("ttnet_version").toString().toUtf8(), tnc.abtest, tnc.etag,
            tiktok_session_cookie_header(account.cookie_jar), TraceId(account.device_id), reconnects, lastError,
            handshake.value("handshake"),
            tiktok_passport_token(account.device_id, tiktok_cookie_value(account.cookie_jar, "sessionid")));
        Socket socket(stop_);
        int openError = ErrFailed;
        if (!socket.Open(target, headers, &openError)) return openError;
        openedMs_ = Now();
        return Converse(socket, frameUrl);
    }

    int Converse(Socket& socket, const QString& frameUrl)
    {
        const quint64 room = live_.room_id.toULongLong();
        const quint64 enterId = Random63();
        const qint64 started = Now();
        QString error;
        {
            const QList<Frame> first{{QStringLiteral("enter"), enterId, enterId, ImService, {}, "pb", "im_enter_room",
                EnterRoomPayload(room, enterId, cursor_), started / 1000}, Heartbeat(1, started / 1000, 0)};
            const auto signed1 = Sign(first, frameUrl, &error);
            for (const auto& frame : first) {
                if (!signed1.contains(frame.id) || !socket.Send(Encoded(frame, signed1.value(frame.id)))) return ErrClosed;
            }
        }
        quint64 hbNext = 2;
        qint64 hbLastDue = started, hbInterval = heartbeatSeconds_ * 1000;
        double exp = 0;
        QList<Planned> planned;
        struct Ack { quint64 logid; QByteArray ext; qint64 handleMs; };
        QList<Ack> acks;
        qint64 planAfter = started + 3000;
        const qint64 pingMs = qint64(socket.PingInterval()) * 1000;
        qint64 nextPing = pingMs > 0 ? started + pingMs : 0;
        int result = ErrClosed;
        while (!stop_) {
            const qint64 now = Now();
            if (hbInterval != heartbeatSeconds_ * 1000) {
                for (const auto& entry : planned)
                    if (entry.heartbeat) { hbNext = entry.seq; hbLastDue = entry.dueMs - hbInterval; break; }
                planned.removeIf([](const Planned& entry) { return entry.heartbeat; });
                hbInterval = heartbeatSeconds_ * 1000;
            }
            const int status = hooks_.status();
            if (std::any_of(planned.begin(), planned.end(), [&](const Planned& e) { return !e.heartbeat && e.status != status; }))
                DropStatuses(planned);
            QList<Planned> fresh;
            if (now >= planAfter && std::none_of(planned.begin(), planned.end(),
                    [&](const Planned& e) { return e.heartbeat && e.dueMs > now + 15000; })) {
                const qint64 horizon = now + 60000;
                while (hbLastDue + hbInterval <= horizon) {
                    const qint64 due = std::max(now, hbLastDue + hbInterval);
                    if (hbNext >= 3) {
                        if (exp <= 0) exp = 96.8 + QRandomGenerator::global()->bounded(1.1);
                        exp += QRandomGenerator::global()->bounded(0.07) - 0.05;
                    }
                    Planned entry;
                    entry.dueMs = due; entry.seq = hbNext; entry.frame = Heartbeat(hbNext, due / 1000, hbNext >= 3 ? exp : 0);
                    fresh.push_back(entry);
                    ++hbNext; hbLastDue = due;
                }
                while (nextStatusMs_ <= horizon) {
                    const qint64 due = std::max(now, nextStatusMs_);
                    auto entry = StatusFrame(due);
                    nextStatusMs_ = due + StatusIntervalSeconds * 1000;
                    fresh.push_back(entry);
                }
            }
            if (nextPing && now >= nextPing) {
                if (!socket.Ping()) goto done;
                nextPing = now + pingMs;
            }
            QList<Frame> ackFrames;
            if (!acks.isEmpty()) {
                // client_handle_ms is the app's own handling time (decode to ack), not the network.
                for (const auto& ack : acks)
                    ackFrames.push_back({QStringLiteral("ack%1").arg(ack.logid), AckSeqId(ack.logid), ack.logid, ImService,
                        {{"queue_length", "0"}, {"client_handle_ms", QByteArray::number(std::max<qint64>(1, ack.handleMs))}},
                        "none", "ack", ack.ext, Now() / 1000});
                acks.clear();
            }
            if (!fresh.isEmpty() || !ackFrames.isEmpty()) {
                QList<Frame> frames = ackFrames;
                for (const auto& entry : fresh) frames.push_back(entry.frame);
                const auto signedNow = Sign(frames, frameUrl, &error);
                for (const auto& frame : frames)
                    if (!signedNow.contains(frame.id)) { result = ErrFailed; goto done; }
                for (const auto& frame : ackFrames)
                    if (!socket.Send(Encoded(frame, signedNow.value(frame.id)))) goto done;
                for (auto& entry : fresh) { entry.cylons = signedNow.value(entry.frame.id); planned.push_back(entry); }
                std::stable_sort(planned.begin(), planned.end(), [](const Planned& a, const Planned& b) { return a.dueMs < b.dueMs; });
            }
            while (!planned.isEmpty() && planned.front().dueMs <= Now()) {
                const auto entry = planned.takeFirst();
                if (!socket.Send(Encoded(entry.frame, entry.cylons))) goto done;
            }
            QByteArray packet;
            const int read = socket.Read(packet);
            if (read < 0) goto done;
            if (!read) { Pause(); continue; }
            {
                const auto received = std::chrono::steady_clock::now();
                const auto downlink = DecodeDownlink(packet, dictionary_.get());
                if (!downlink.valid) continue;
                if (downlink.type == "close") goto done;
                if (downlink.heartbeatDuration) {
                    qint64 seconds = qint64(downlink.heartbeatDuration);
                    if (seconds >= 1000) seconds /= 1000;
                    heartbeatSeconds_ = std::clamp<qint64>(seconds, MinHeartbeatSeconds, 120);
                    planAfter = std::min(planAfter, Now());
                }
                if (!downlink.cursor.isEmpty()) cursor_ = downlink.cursor;
                if (downlink.needAck && !downlink.internalExt.isEmpty() &&
                    (downlink.type == "msg" || downlink.type == "im_enter_room_resp"))
                    acks.push_back({downlink.logid, downlink.internalExt, std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - received).count()});
            }
        }
    done:
        DropStatuses(planned);   // unsent status messages go out again (over HTTP while the socket is down)
        return result;
    }

    TikTokStudioLive live_;
    std::shared_ptr<const TikTokZstdDictionary> dictionary_;
    const std::atomic_bool& stop_;
    Hooks hooks_;
    StatusTelemetry telemetry_;
    qint64 statusSeq_ = 0, nextStatusMs_ = 0, openedMs_ = 0, heartbeatSeconds_ = MinHeartbeatSeconds;
    int reportMode_ = 1;
    QByteArray cursor_ = "0";
};
} // namespace

// Acks repeat the message's logid as seqid. Logids of 2^63 and above are negative as the app's Java long,
// and TTNet then numbers the frame from its own process-wide uplink counter instead.
quint64 AckSeqId(quint64 logid)
{
    static std::atomic<quint64> counter{0};
    return logid < (quint64(1) << 63) ? logid : ++counter;
}

QString AccessKey(const QString& deviceId)
{
    return QString::fromLatin1(QCryptographicHash::hash(
        ("9e1bd35ec9db7b8d846de66ed140b1ad9" + deviceId + "f8a69f1719916z").toUtf8(), QCryptographicHash::Md5).toHex());
}

TikTokParams JavaHashMapOrder(const TikTokParams& fields)
{
    qsizetype size = 16;
    while (fields.size() > size * 3 / 4) size *= 2;
    const auto bucket = [size](const QString& key) {
        quint32 hash = 0;
        for (const QChar c : key) hash = 31 * hash + c.unicode();
        return (hash ^ (hash >> 16)) & quint32(size - 1);
    };
    TikTokParams result = fields;
    std::stable_sort(result.begin(), result.end(), [&](const auto& a, const auto& b) { return bucket(a.first) < bucket(b.first); });
    return result;
}

QByteArray AndroidQuery(const TikTokParams& params)
{
    QByteArray query;
    for (const auto& [key, value] : params) {
        if (!query.isEmpty()) query += '&';
        query += QUrl::toPercentEncoding(key, "!*'()") + '=' + QUrl::toPercentEncoding(value, "!*'()");
    }
    return query;
}

TikTokParams SocketParams(const TikTokParams& common, const QString& roomId, const QString& sessionId,
    const QString& cdid, const QString& openudid, const QString& compress, const QString& zstdDictVersion)
{
    QHash<QString, QString> values;
    for (const auto& [key, value] : common) values.insert(key, value);
    TikTokParams base;
    for (const auto& key : SocketCommonKeys) {
        if (key == "cdid" || key == "openudid") continue;
        if (!values.value(key).isEmpty()) base.push_back({key, values.value(key)});
    }
    if (!cdid.isEmpty()) base.push_back({"cdid", cdid});
    if (!openudid.isEmpty()) base.push_back({"openudid", openudid});
    TikTokParams merged = JavaHashMapOrder(base);
    const QString aid = values.value("aid", "1233");
    const auto set = [&](const QString& key, const QString& value) {
        const auto found = std::find_if(merged.begin(), merged.end(), [&](const auto& entry) { return entry.first == key; });
        if (found != merged.end()) found->second = value;
        else merged.push_back({key, value});
    };
    set("room_id", roomId); set("rid", roomId); set("aid", aid); set("identity", "anchor"); set("live_id", "12");
    set("sup_ws_ds_opt", "1"); set("sid", sessionId); set("compress", compress);
    if (!zstdDictVersion.isEmpty()) set("zstd_dict_version", zstdDictVersion);
    TikTokParams result = JavaHashMapOrder(merged);
    const QString device = values.value("device_id", "0");
    result += TikTokParams{{"aid", aid}, {"device_id", device}, {"access_key", AccessKey(device)}, {"fpid", "9"},
        {"sdk_version", "3"}, {"iid", values.value("iid", "0")}, {"pl", "0"}, {"ne", "1"},
        {"version_code", values.value("version_code")}, {"is_background", "0"},
        {"x_update_version", values.value("update_version_code")}, {"x_fsdk_v", "1.1.1"}, {"ttnet_ignore_offline", "1"}};
    return result;
}

HeaderList HandshakeHeaders(const QByteArray& userAgent, const QByteArray& sdkVersion, const QByteArray& ttnetVersion,
    const QByteArray& abtest, const QByteArray& etag, const QByteArray& cookie, const QByteArray& traceId, int reconnects,
    int lastError, const QByteArray& cylons, const QByteArray& ttToken)
{
    // TikTok 48.3.3's room socket handshake, in its wire order. x-tt-abtest and x-tt-ext-info repeat TNC's
    // A/B-test list and config etag; X-Tt-Token is the passport token (passport_token.hpp) when one is held.
    HeaderList headers{{"Connection", "Upgrade"}, {"Pragma", "no-cache"}, {"Cache-Control", "no-cache"}, {"x-support-ack", "1"}};
    // TTNet sends TNC's A/B-test list with repeated IDs removed (checked against the app's stored list).
    QByteArrayList ids;
    for (const auto& id : abtest.split(',')) if (!id.isEmpty() && !ids.contains(id)) ids << id;
    if (!ids.isEmpty()) headers.push_back({"x-tt-abtest", ids.join(',')});
    if (!etag.isEmpty()) headers.push_back({"x-tt-ext-info", "etag=" + etag + ";net_type=2;version=" + ttnetVersion});
    if (!ttToken.isEmpty()) headers.push_back({"X-Tt-Token", ttToken});
    headers += HeaderList{{"fallback_timeout_mills", "1000"}, {"sdk-version", sdkVersion}, {"x-bd-kmsv", "0"},
        {"x-tt-request-tag", "wsr-cnt=" + QByteArray::number(reconnects) + ";wsr-nerr=" + QByteArray::number(lastError) + ";s=-1;p=0"},
        {"Upgrade", "websocket"}, {"Origin", QByteArray("wss://") + SocketHost}, {"Sec-WebSocket-Version", "13"},
        {"rpc-persist-pyxis-policy-v-tnc", "1"}, {"X-SS-DP", "1233"}};
    if (!traceId.isEmpty()) headers.push_back({"x-tt-trace-id", traceId});
    if (!cookie.isEmpty()) headers.push_back({"Cookie", cookie});
    headers += HeaderList{{"User-Agent", userAgent}, {"Accept-Encoding", "gzip, deflate, br"}, {"x-tt-pba-encode", "4040"}};
    if (!cylons.isEmpty()) headers.push_back({"X-Cylons", cylons});
    return headers;
}

QByteArray EncodeFrame(quint64 seqid, quint64 logid, quint32 service, quint32 method, const HeaderList& headers,
    const QByteArray& encoding, const QByteArray& type, const QByteArray& payload)
{
    QByteArray out;
    Uint(out, 1, seqid); Uint(out, 2, logid); Uint(out, 3, service); Uint(out, 4, method);
    for (const auto& [key, value] : headers) {
        QByteArray entry;
        Bytes(entry, 1, key); Bytes(entry, 2, value);
        Bytes(out, 5, entry);
    }
    Bytes(out, 6, encoding); Bytes(out, 7, type); Bytes(out, 8, payload);
    return out;
}

QByteArray HeartbeatPayload(quint64 roomId, quint64 seq)
{
    QByteArray out;
    Uint(out, 1, roomId); Uint(out, 2, seq);
    return out;
}

QByteArray EnterRoomPayload(quint64 roomId, quint64 enterId, const QByteArray& cursor)
{
    // ImEnterRoom: room, live ID 12, identity, cursor, account type 0, enter ID, filter_welcome_msg "0".
    QByteArray out;
    Uint(out, 1, roomId); Uint(out, 4, 12); String(out, 5, "anchor"); String(out, 6, cursor); Uint(out, 7, 0);
    Uint(out, 8, enterId); String(out, 9, "0"); Uint(out, 10, 0);
    return out;
}

QByteArray StatusPayload(const StatusValues& values)
{
    // _UpdateStatusReqMessage_ProtoEncoder: integers and floats always written, strings only when non-empty.
    struct Spec { int number; const char* name; char kind; };
    static const Spec specs[] = {
        {1, "room_id", 'u'}, {2, "stream_id", 'u'}, {3, "status", 'u'}, {4, "reason_no", 'u'}, {5, "source", 's'},
        {6, "frame_rate", 'u'}, {7, "bit_rate", 'u'}, {8, "push_fps", 'f'}, {9, "thermal_value", 'f'},
        {10, "thermal_level", 'u'}, {11, "pss_app_usage", 'f'}, {12, "memory_usage_rate_android", 'f'},
        {13, "memory_usage_rate_ios", 'f'}, {14, "cpu_speed", 'f'}, {15, "cpu_rate", 'f'}, {16, "broadcast_scene", 's'},
        {17, "resolution_height", 'u'}, {18, "resolution_width", 'u'}, {19, "is_charging", 'u'}, {20, "is_hw", 'u'},
        {21, "drop_3_duration_ratio", 'f'}, {22, "ui_fps", 'f'}, {23, "battery_level", 'f'}, {24, "battery_value", 'f'},
        {25, "push_param_invalid", 's'}, {26, "event_key", 's'}, {27, "camera_mode", 's'}, {28, "report_mode", 'u'},
        {29, "transport_send_video_stall_time", 'u'}, {30, "drop_count", 'u'}, {31, "transport_send_video_stall_count", 'u'},
        {32, "pusher_type", 's'}, {33, "reconnect_count", 'u'}, {34, "request_time_ms", 's'}, {35, "volume", 'f'},
        {36, "camera_target_fps", 'f'}, {37, "out_cap_fps", 'f'}, {38, "effect_process_time", 'f'},
        {39, "realtime_cpu_speed_score_host", 'f'}, {40, "realtime_thermal_score_host", 'f'},
        {41, "realtime_stream_drop_score", 'f'}, {42, "realtime_effect_process_score", 'f'},
        {43, "realtime_performance_host_score", 'f'}, {44, "realtime_performance_normalized_host_score", 'f'},
        {45, "needs_store", 'u'}, {46, "extra_info", 's'}, {47, "go_live_session_id", 's'}, {48, "client_ts", 'u'},
        {49, "is_foreground", 'u'}, {50, "live_type", 's'}, {51, "stream_stall100_duration_ratio", 'f'},
        {52, "stream_stall200_duration_ratio", 'f'}, {53, "stream_stall500_duration_ratio", 'f'},
        {54, "livesdk_anchor_stable_mode_button", 'u'}, {55, "model_stable_degrade_level", 'u'},
        {56, "adaptive_strategy_status", 's'}, {57, "resolution_strategy_extra_status", 's'}, {58, "cpu_rate_main_thread", 'f'}};
    QByteArray out;
    for (const auto& spec : specs) {
        const auto value = values.value(QString::fromLatin1(spec.name));
        if (spec.kind == 'u') Uint(out, spec.number, value.toULongLong());
        else if (spec.kind == 'f') Float(out, spec.number, value.toDouble());
        else String(out, spec.number, value.toString().toUtf8());
    }
    return out;
}

StatusTelemetry::StatusTelemetry(int width, int height, int fps, int bitrateKbps, quint32 seed)
    : state_(seed ? seed : 0x9e3779b9u), width_(width), height_(height), fps_(fps), bitrate_(bitrateKbps)
{
    thermal_ = Uniform(31, 34);
    battery_ = Uniform(0.6, 0.98);
    pss_ = std::floor(Uniform(1.25e9, 1.55e9) / 4096) * 4096;
    memory_ = Uniform(0.90, 0.98);
    static const int volumes[] = {20, 24, 28, 32, 36};
    volume_ = volumes[int(Uniform(0, 4.999))];
    effect_ = Uniform(94.0, 97.5);
}

double StatusTelemetry::Uniform(double low, double high)
{
    state_ ^= state_ << 13; state_ ^= state_ >> 17; state_ ^= state_ << 5;
    return low + (high - low) * (double(state_) / 4294967296.0);
}

StatusValues StatusTelemetry::Values(int reportMode, quint64 roomId, quint64 streamId, int status, qint64 requestTimeMs)
{
    StatusValues values{{"room_id", roomId}, {"stream_id", streamId}, {"status", status}, {"reason_no", 0},
        {"report_mode", reportMode}, {"request_time_ms", QString::number(requestTimeMs)}};
    if (reportMode != 1) return values;
    const auto round = [](double value, int digits) { const double scale = std::pow(10.0, digits); return std::round(value * scale) / scale; };
    thermal_ = std::clamp(thermal_ + Uniform(-0.4, 0.7), 30.0, 41.0);
    battery_ = std::max(0.05, battery_ - Uniform(0, 0.004));
    const double cpuSpeed = Uniform(0.6, 0.72);
    const double cpuScore = 100 - (cpuSpeed - 0.5) * 60 + Uniform(-1.5, 1.5);
    const double thermalScore = std::max(40.0, 100 - (thermal_ - 30) * 2.4 + Uniform(-1, 1));
    const double dropScore = Uniform(0, 1) < 0.8 ? 100.0 : Uniform(45, 99);
    const double pushFps = std::max(1, fps_ - (Uniform(0, 1) < 0.6 ? 5 : 0));
    const qint64 bitRate = std::max<qint64>(1, std::llround(bitrate_ / 8.0 * Uniform(0.9, 1.1) / 25));
    static const int effects[] = {3, 4, 4, 5};
    const StatusValues full{{"bit_rate", bitRate}, {"push_fps", pushFps}, {"thermal_value", round(thermal_, 1)}, {"thermal_level", 0},
        {"pss_app_usage", pss_}, {"memory_usage_rate_android", round(memory_, 4)}, {"cpu_speed", round(cpuSpeed, 4)},
        {"broadcast_scene", "normal_video_live"}, {"resolution_height", height_}, {"resolution_width", width_},
        {"is_charging", 0}, {"is_hw", 1}, {"ui_fps", 60.0}, {"battery_value", round(battery_, 2)},
        {"push_param_invalid", "false"}, {"event_key", "push_stream"}, {"camera_mode", "1"},
        {"pusher_type", "anchor_net_noroom_native"}, {"volume", volume_}, {"camera_target_fps", double(fps_)},
        {"out_cap_fps", pushFps}, {"effect_process_time", double(effects[int(Uniform(0, 3.999))])},
        {"realtime_cpu_speed_score_host", round(cpuScore, 4)}, {"realtime_thermal_score_host", round(thermalScore, 4)},
        {"realtime_stream_drop_score", round(dropScore, 4)}, {"realtime_effect_process_score", round(effect_, 3)},
        {"realtime_performance_host_score", round((cpuScore + thermalScore + dropScore + effect_) / 4, 4)}};
    for (auto it = full.begin(); it != full.end(); ++it) values.insert(it.key(), it.value());
    return values;
}

Downlink DecodeDownlink(const QByteArray& data, const TikTokZstdDictionary* dictionary)
{
    Downlink result;
    QList<Field> frame;
    if (!Fields(data, frame)) return result;
    for (const auto& field : frame) {
        if (field.number == 1) result.seqid = field.value;
        else if (field.number == 2) result.logid = field.value;
        else if (field.number == 3) result.service = quint32(field.value);
        else if (field.number == 7) result.type = field.bytes;
        else if (field.number == 8) result.payload = field.bytes;
        else if (field.number == 5) {
            QList<Field> entry;
            if (!Fields(field.bytes, entry)) return result;
            QByteArray key, value;
            for (const auto& part : entry) (part.number == 1 ? key : value) = part.bytes;
            result.headers.insert(key, value);
        }
    }
    result.valid = true;
    if (result.type != "msg" && result.type != "im_enter_room_resp") return result;
    QByteArray body = result.payload;
    const auto compress = result.headers.value("compress_type");
    if (compress == "gzip" || body.startsWith("\x1f\x8b")) {
        bool ok = false;
        body = Gunzip(body, &ok);
        if (!ok) { result.valid = false; return result; }
    } else if (compress == "zstd_dict" && dictionary) {
        bool ok = false;
        body = dictionary->Decompress(body, PacketLimit, &ok);
        if (!ok) { result.valid = false; return result; }
    } else if (!compress.isEmpty() && compress != "none") {
        return result;
    }
    QList<Field> response;
    if (!Fields(body, response)) return result;
    for (const auto& field : response) {
        if (field.number == 2) result.cursor = field.bytes;
        else if (field.number == 5) result.internalExt = field.bytes;
        else if (field.number == 8 && field.wire == 0) result.heartbeatDuration = field.value;
        else if (field.number == 9 && field.wire == 0) result.needAck = field.value != 0;
    }
    return result;
}

QByteArray InflateMessage(const QByteArray& compressed, bool* ok)
{
    z_stream stream{};
    *ok = false;
    if (inflateInit2(&stream, -15) != Z_OK) return {};
    QByteArray input = compressed + QByteArray("\x00\x00\xff\xff", 4), out;
    std::array<char, ChunkSize> buffer;
    stream.next_in = reinterpret_cast<Bytef*>(input.data());
    stream.avail_in = uInt(input.size());
    int code = Z_OK;
    while (stream.avail_in > 0 && code == Z_OK) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = uInt(buffer.size());
        code = inflate(&stream, Z_SYNC_FLUSH);
        out.append(buffer.data(), qsizetype(buffer.size() - stream.avail_out));
    }
    inflateEnd(&stream);
    *ok = code == Z_OK || code == Z_BUF_ERROR || code == Z_STREAM_END;
    return out;
}

void RunTikTokAnchorSocket(const TikTokStudioLive& live, const std::atomic_bool& stop, Hooks hooks)
{
    TikTokRequestCancellation cancellation(&stop);
    Runner(live, stop, std::move(hooks)).Run();
}

} // namespace tiktok_anchor
