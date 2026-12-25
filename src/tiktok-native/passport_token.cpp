// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#include "passport_token.hpp"

#include "sdk_session_store.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QUrl>

#include <algorithm>
#include <mutex>

extern "C" {
#include "uECC.h"
}

namespace {

constexpr qint64 BeatMs = 600000;
constexpr qint64 DsignRestMs = 300000;
// The app's retry_error_codes for device guard.
constexpr int DsignRetryCodes[] = {1003, 1103, 1202, 1203, 1204, 1005};
// The app's share_cookie_host_list.
const char* const SharedHosts[] = {"tiktok.com", "tiktokv.com", "tiktokv.us", "tiktokv.eu", "tiktokw.eu",
    "tiktokw.us", "byteoversea.com", "ttapis.com"};
// token_guard_config: every path under these prefixes ...
const char* const GuardPrefixes[] = {"/passport/", "/aweme/comment/", "/aweme/v1/comment/", "/aweme/v2/comment/",
    "/tiktok/upvote/", "/tiktok/v1/upvote/", "/tiktok/v2/upvote/", "/tiktok/bulletin/", "/aweme/v2/commit/",
    "/aweme/v1/commit/", "/aweme/commit/", "/tiktok/v1/im/", "/tiktok/v2/im/", "/tiktok/im/", "/aweme/v1/create/",
    "/aweme/v2/create/", "/aweme/create/", "/aweme/upload/", "/aweme/v1/upload/", "/aweme/v2/upload/",
    "/tiktok/thought/", "/tiktok/v1/thought/", "/tiktok/v2/thought/", "/v1/conversation/", "/v2/conversation/",
    "/tiktok/ba/", "/tiktok/v1/ba/", "/tiktok/v2/ba/"};
// ... and these LIVE paths (the config's webcast entries; its other exact paths are outside LIVE).
const char* const GuardLivePaths[] = {"/tikcast/linkmic/apply/", "/webcast/anchor/live_fragment/post/",
    "/webcast/envelope/rush/", "/webcast/envelope/send/", "/webcast/game_revenue/guess/bet/",
    "/webcast/game_revenue/guess/claim_task_reward/", "/webcast/game_revenue/guess/create_guess/",
    "/webcast/gift/send/", "/webcast/goody_bag/send/", "/webcast/goody_bag/signup/",
    "/webcast/linkmic_multi_guest/reserve/", "/webcast/partnership/reward/drops_claim/", "/webcast/portal/send/",
    "/webcast/privilege/star_comment/purchase/", "/webcast/room/chat/", "/webcast/room/create/",
    "/webcast/room/enter/", "/webcast/room/like/", "/webcast/room/pin/", "/webcast/room/share/",
    "/webcast/sub/contract/create/", "/webcast/sub/gift/contract_create/", "/webcast/user/relation/update/",
    "/webcast/wallet_api/diamond_buy/", "/webcast/wallet_api/diamond_buy_external/",
    "/webcast/wallet_api/diamond_exchange/", "/webcast/wallet_api_tiktok/withdraw/get_withdraw_version/"};

// iOS 46.5.0: TikTok's needTokenDomins and the ticket guard's default token_guard_config (version 5).
const char* const IosTokenDomains[] = {".tiktok.com", ".byteoversea.com", ".tiktokv.com", ".xzcs3zlph.com",
    ".mzfvozqybf.com", ".qfyf1toi.com"};
const char* const IosGuardPrefixes[] = {"/passport/", "/aweme/comment/", "/aweme/v1/comment/", "/aweme/v2/comment/",
    "/tiktok/upvote/", "/tiktok/v1/upvote/", "/tiktok/v2/upvote/", "/tiktok/bulletin/", "/aweme/v2/commit/",
    "/aweme/v1/commit/", "/aweme/commit/", "/tiktok/v1/im/", "/tiktok/v2/im/", "/tiktok/im/", "/aweme/v1/create/",
    "/aweme/v2/create/", "/aweme/create/"};
const char* const IosGuardLivePaths[] = {"/webcast/envelope/rush/", "/webcast/envelope/send/",
    "/webcast/game_revenue/guess/bet/", "/webcast/game_revenue/guess/claim_task_reward/",
    "/webcast/game_revenue/guess/create_guess/", "/webcast/gift/send/", "/webcast/goody_bag/send/",
    "/webcast/goody_bag/signup/", "/webcast/partnership/reward/drops_claim/", "/webcast/portal/send/",
    "/webcast/privilege/star_comment/purchase/", "/webcast/room/chat/", "/webcast/room/create/", "/webcast/room/enter/",
    "/webcast/room/like/", "/webcast/room/pin/", "/webcast/room/share/", "/webcast/sub/contract/create/",
    "/webcast/sub/gift/contract_create/", "/webcast/user/relation/update/", "/webcast/wallet_api/diamond_buy/",
    "/webcast/wallet_api/diamond_buy_external/", "/webcast/wallet_api/diamond_exchange/",
    "/webcast/wallet_api_tiktok/withdraw/get_withdraw_version/"};
// TTInstall's device guard: retry_error_codes (no 1005 on iOS).
constexpr int IosDsignRetryCodes[] = {1003, 1103, 1202, 1203, 1204};

struct State {
    std::mutex mutex;
    QJsonObject devices;
    QString loadedFrom;
    bool loaded = false;
#ifdef TIKTOK_NATIVE_TESTING
    bool beatsEnabled = false;     // test binaries never send the beat or sign up unless a test switches it on
    bool signupsEnabled = false;
#else
    bool beatsEnabled = true;
    bool signupsEnabled = true;
#endif
    QHash<QString, qint64> beats;   // device + session -> this run's last beat (ms on the clock below)
    QHash<QString, qint64> signups; // device -> this run's last device-guard sign-up attempt
    QElapsedTimer clock;
};

State& state()
{
    static State s;
    return s;
}

QString filePath()
{
    const QString directory = tiktok_sdk_session_directory();
    return directory.isEmpty() ? QString{} : QDir(directory).filePath(QStringLiteral("passport_tokens.json"));
}

// Caller holds the mutex.
void load(State& s)
{
    const QString path = filePath();
    if (s.loaded && s.loadedFrom == path) return;
    s.loaded = true;
    s.loadedFrom = path;
    s.devices = {};
    QFile file(path);
    if (!path.isEmpty() && file.open(QIODevice::ReadOnly))
        s.devices = QJsonDocument::fromJson(file.read(1024 * 1024)).object().value("devices").toObject();
}

void save(State& s)
{
    const QString path = filePath();
    if (path.isEmpty()) return;   // Still used for this session.
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(QJsonObject{{"schema", 1}, {"devices", s.devices}}).toJson());
        file.commit();
    }
}

int systemRandom(uint8_t* dest, unsigned size)
{
    QRandomGenerator* random = QRandomGenerator::system();
    for (unsigned i = 0; i < size; ++i) dest[i] = static_cast<uint8_t>(random->bounded(256));
    return 1;
}

uECC_Curve curve()
{
    static const uECC_Curve p256 = [] {
        uECC_set_rng(&systemRandom);
        return uECC_secp256r1();
    }();
    return p256;
}

struct Key {
    QByteArray secret;   // 32 bytes
    QByteArray point;    // 65 bytes, uncompressed
};

// The device's ticket-guard key, made on first use (caller holds the mutex).
Key deviceKey(State& s, const QString& deviceId)
{
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    Key key;
    key.secret = QByteArray::fromHex(entry.value("ticket_guard_key").toString().toLatin1());
    QByteArray xy(64, '\0');
    if (key.secret.size() != 32 || !uECC_compute_public_key(reinterpret_cast<const uint8_t*>(key.secret.constData()),
            reinterpret_cast<uint8_t*>(xy.data()), curve())) {
        key.secret = QByteArray(32, '\0');
        if (!uECC_make_key(reinterpret_cast<uint8_t*>(xy.data()), reinterpret_cast<uint8_t*>(key.secret.data()), curve()))
            return {};
        entry.insert("ticket_guard_key", QString::fromLatin1(key.secret.toHex()));
        s.devices.insert(deviceId, entry);
        save(s);
    }
    key.point = QByteArray(1, '\x04') + xy;
    return key;
}

QByteArray derInteger(QByteArray value)
{
    while (value.size() > 1 && value.at(0) == '\0' && !(static_cast<uchar>(value.at(1)) & 0x80)) value.remove(0, 1);
    if (static_cast<uchar>(value.at(0)) & 0x80) value.prepend('\0');
    return QByteArray(1, '\x02') + char(value.size()) + value;
}

// Base64 of the DER ECDSA-SHA256 signature of content with the device key (empty without a key).
QByteArray derSignature(const Key& key, const QByteArray& content)
{
    if (key.secret.isEmpty()) return {};
    const QByteArray digest = QCryptographicHash::hash(content, QCryptographicHash::Sha256);
    QByteArray raw(64, '\0');
    if (!uECC_sign(reinterpret_cast<const uint8_t*>(key.secret.constData()), reinterpret_cast<const uint8_t*>(digest.constData()),
            unsigned(digest.size()), reinterpret_cast<uint8_t*>(raw.data()), curve()))
        return {};
    const QByteArray body = derInteger(raw.left(32)) + derInteger(raw.mid(32));
    return (QByteArray(1, '\x30') + char(body.size()) + body).toBase64();
}

QByteArray sessionHash(const QByteArray& sessionId)
{
    return sessionId.isEmpty() ? QByteArray{}
                               : QCryptographicHash::hash(sessionId, QCryptographicHash::Sha256).toHex().left(16);
}

// The fields in a Java HashMap's iteration order: by bucket (String.hashCode spread over the table), then
// insertion order within a bucket.
TikTokPassportHeaders javaHashMapOrder(const TikTokPassportHeaders& fields)
{
    qsizetype size = 16;
    while (fields.size() > size * 3 / 4) size *= 2;
    const auto bucket = [size](const QByteArray& key) {
        quint32 hash = 0;
        for (const char c : key) hash = 31 * hash + static_cast<uchar>(c);
        return (hash ^ (hash >> 16)) & quint32(size - 1);
    };
    TikTokPassportHeaders result = fields;
    std::stable_sort(result.begin(), result.end(), [&](const auto& a, const auto& b) { return bucket(a.first) < bucket(b.first); });
    return result;
}

void put(TikTokPassportHeaders& fields, const QByteArray& name, const QByteArray& value)
{
    for (auto& field : fields)
        if (field.first == name) { field.second = value; return; }
    fields.push_back({name, value});
}

} // namespace

bool tiktok_passport_shared_host(const QString& host)
{
    const QString lower = host.toLower();
    for (const char* item : SharedHosts) {
        const QString name = QString::fromLatin1(item);
        if (lower == name || lower.endsWith(QLatin1Char('.') + name)) return true;
    }
    return false;
}

bool tiktok_passport_guarded(const QString& path)
{
    const QString normal = path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/');
    for (const char* item : GuardLivePaths)
        if (normal == QLatin1String(item)) return true;
    for (const char* item : GuardPrefixes)
        if (normal.startsWith(QLatin1String(item))) return true;
    return false;
}

QByteArray tiktok_passport_public_key(const QString& deviceId)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    return deviceKey(s, deviceId).point.toBase64();
}

QByteArray tiktok_passport_client_data(const QString& deviceId, const QByteArray& ticket, const QByteArray& path,
    qint64 timestampSeconds)
{
    Key key;
    {
        auto& s = state();
        std::lock_guard lock(s.mutex);
        key = deviceKey(s, deviceId);
    }
    QByteArray signature;
    if (!key.secret.isEmpty()) {
        const QByteArray content = "ticket=" + ticket + "&path=" + path + "&timestamp=" + QByteArray::number(timestampSeconds);
        const QByteArray digest = QCryptographicHash::hash(content, QCryptographicHash::Sha256);
        QByteArray raw(64, '\0');
        if (uECC_sign(reinterpret_cast<const uint8_t*>(key.secret.constData()), reinterpret_cast<const uint8_t*>(digest.constData()),
                unsigned(digest.size()), reinterpret_cast<uint8_t*>(raw.data()), curve())) {
            const QByteArray body = derInteger(raw.left(32)) + derInteger(raw.mid(32));
            signature = (QByteArray(1, '\x30') + char(body.size()) + body).toBase64();
        }
    }
    // ClientData in Gson's field order; a default Gson writes '=' (the Base64 padding) as \u003d.
    signature.replace("=", "\\u003d");
    const QByteArray json = "{\"req_content\":\"ticket,path,timestamp\",\"req_sign\":\"" + signature + "\",\"timestamp\":" +
        QByteArray::number(timestampSeconds) + ",\"ts_sign\":\"\"}";
    return json.toBase64();
}

QByteArray tiktok_org_json_string(const QByteArray& value)
{
    QByteArray out;
    for (const char c : value) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '/': out += "\\/"; break;
        case '\b': out += "\\b"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\f': out += "\\f"; break;
        case '\r': out += "\\r"; break;
        default:
            if (static_cast<uchar>(c) < 0x20) out += "\\u00" + QByteArray::number(static_cast<uchar>(c), 16).rightJustified(2, '0');
            else out += c;
        }
    }
    return out;
}

QPair<QByteArray, QByteArray> tiktok_passport_device_token(const QString& deviceId)
{
    const QByteArray key = tiktok_passport_public_key(deviceId);
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    const QJsonObject entry = s.devices.value(deviceId).toObject();
    if (entry.value("device_token").toString().isEmpty() || entry.value("device_token_key").toString().toLatin1() != key) return {};
    return {entry.value("device_token").toString().toUtf8(), entry.value("dtoken_sign").toString().toUtf8()};
}

void tiktok_passport_store_device_token(const QString& deviceId, const QByteArray& token, const QByteArray& sign)
{
    const QByteArray key = tiktok_passport_public_key(deviceId);
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    entry.insert("device_token", QString::fromUtf8(token));
    entry.insert("dtoken_sign", QString::fromUtf8(sign));
    entry.insert("device_token_key", QString::fromLatin1(key));
    s.devices.insert(deviceId, entry);
    save(s);
}

bool tiktok_passport_signups_enabled()
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    return s.signupsEnabled;
}

QString tiktok_passport_ios_install_id(const QString& deviceId)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    return s.devices.value(deviceId).toObject().value("ios_install_id").toString();
}

void tiktok_passport_set_ios_install_id(const QString& deviceId, const QString& installId)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    if (entry.value("ios_install_id").toString() == installId) return;
    entry.insert("ios_install_id", installId);
    s.devices.insert(deviceId, entry);
    save(s);
}

bool tiktok_passport_ios_activated(const QString& deviceId, const QString& version, const QString& channel)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    return s.devices.value(deviceId).toObject().value("ios_activated").toString() == version + QLatin1Char('|') + channel;
}

void tiktok_passport_set_ios_activated(const QString& deviceId, const QString& version, const QString& channel, bool activated)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    const QString value = activated ? version + QLatin1Char('|') + channel : QString{};
    if (entry.value("ios_activated").toString() == value) return;
    if (value.isEmpty()) entry.remove("ios_activated"); else entry.insert("ios_activated", value);
    s.devices.insert(deviceId, entry);
    save(s);
}

bool tiktok_passport_dsign_due(const QString& deviceId, bool force)
{
    {
        auto& s = state();
        std::lock_guard lock(s.mutex);
        if (!s.signupsEnabled) return false;
    }
    if (!force && !tiktok_passport_device_token(deviceId).first.isEmpty()) return false;
    auto& s = state();
    std::lock_guard lock(s.mutex);
    if (!s.clock.isValid()) s.clock.start();
    const qint64 now = s.clock.elapsed();
    const auto last = s.signups.constFind(deviceId);
    if (last != s.signups.constEnd() && now - *last < DsignRestMs) return false;
    s.signups.insert(deviceId, now);
    return true;
}

QByteArray tiktok_passport_device_client_data(const QString& deviceId, const QByteArray& path, qint64 timestampSeconds)
{
    const auto [token, sign] = tiktok_passport_device_token(deviceId);
    Key key;
    {
        auto& s = state();
        std::lock_guard lock(s.mutex);
        key = deviceKey(s, deviceId);
    }
    QByteArray signature;
    if (!key.secret.isEmpty()) {
        const QByteArray content = "device_token=" + token + "&path=" + path + "&timestamp=" + QByteArray::number(timestampSeconds);
        const QByteArray digest = QCryptographicHash::hash(content, QCryptographicHash::Sha256);
        QByteArray raw(64, '\0');
        if (uECC_sign(reinterpret_cast<const uint8_t*>(key.secret.constData()), reinterpret_cast<const uint8_t*>(digest.constData()),
                unsigned(digest.size()), reinterpret_cast<uint8_t*>(raw.data()), curve())) {
            const QByteArray body = derInteger(raw.left(32)) + derInteger(raw.mid(32));
            signature = (QByteArray(1, '\x30') + char(body.size()) + body).toBase64();
        }
    }
    // The org.json object the app builds, in its insertion order.
    const QByteArray json = "{\"device_token\":\"" + tiktok_org_json_string(token) + "\",\"timestamp\":" +
        QByteArray::number(timestampSeconds) + ",\"req_content\":\"device_token,path,timestamp\",\"dtoken_sign\":\"" +
        tiktok_org_json_string(sign) + "\",\"dreq_sign\":\"" + tiktok_org_json_string(signature) + "\"}";
    return json.toBase64();
}

QByteArray tiktok_passport_token(const QString& deviceId, const QByteArray& sessionId)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    const QJsonObject entry = s.devices.value(deviceId).toObject();
    const QByteArray session = sessionHash(sessionId);
    return !session.isEmpty() && entry.value("session").toString().toLatin1() == session
        ? entry.value("token").toString().toUtf8() : QByteArray{};
}

void tiktok_passport_store_token(const QString& deviceId, const QByteArray& sessionId, const QByteArray& token)
{
    const QByteArray session = sessionHash(sessionId);
    if (session.isEmpty()) return;
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    if (entry.value("token").toString().toUtf8() == token && entry.value("session").toString().toLatin1() == session) return;
    entry.insert("token", QString::fromUtf8(token));
    entry.insert("session", QString::fromLatin1(session));
    entry.insert("saved_at", QDateTime::currentSecsSinceEpoch());
    s.devices.insert(deviceId, entry);
    save(s);
}

TikTokPassportHeaders tiktok_passport_request_headers(const QString& deviceId, const QByteArray& sessionId,
    const QString& url, qint64 timestampSeconds)
{
    const QUrl parsed(url);
    if (!tiktok_passport_shared_host(parsed.host())) return {};
    const QString path = parsed.path().isEmpty() ? QStringLiteral("/") : parsed.path();
    const QByteArray held = tiktok_passport_token(deviceId, sessionId);
    TikTokPassportHeaders fields;
    if (!held.isEmpty()) fields.push_back({"X-Tt-Token", held});
    fields += TikTokPassportHeaders{{"sdk-version", "2"}, {"passport-sdk-version", "1"}};
    QByteArray publicKey;
    if (path.startsWith(QLatin1String("/passport/"))) {
        publicKey = tiktok_passport_public_key(deviceId);
        fields += TikTokPassportHeaders{{"passport-sdk-settings", "x-tt-token"}, {"passport-sdk-sign", "x-tt-token"},
            {"tt-ticket-guard-public-key", publicKey}, {"tt-ticket-guard-version", "3"}, {"tt-ticket-guard-iteration-version", "0"}};
    }
    if (!held.isEmpty() && tiktok_passport_guarded(path)) {
        put(fields, "tt-ticket-guard-version", "3");
        put(fields, "tt-ticket-guard-iteration-version", "0");
        put(fields, "tt-ticket-guard-public-key", publicKey.isEmpty() ? tiktok_passport_public_key(deviceId) : publicKey);
        put(fields, "tt-ticket-guard-client-data", tiktok_passport_client_data(deviceId, held, path.toUtf8(), timestampSeconds));
    }
    TikTokPassportHeaders ordered = javaHashMapOrder(fields);
    const QString guardPath = path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/');
    if (path.startsWith(QLatin1String("/passport/")) && guardPath != QLatin1String("/passport/popup/configuration/")) {
        // BDDeviceTokenInterceptor adds these after TokenFactory's (its public key is already there).
        ordered += TikTokPassportHeaders{{"tt-device-guard-iteration-version", "1"},
            {"tt-device-guard-client-data", tiktok_passport_device_client_data(deviceId, path.toUtf8(), QDateTime::currentSecsSinceEpoch())}};
    }
    return ordered;
}

bool tiktok_passport_ios_token_host(const QString& url)
{
    const QUrl parsed(url);
    const QString host = QLatin1Char('.') + parsed.host().toLower();
    if (parsed.scheme() != QLatin1String("https")) return false;
    for (const char* item : IosTokenDomains)
        if (host.endsWith(QLatin1String(item))) return true;
    return false;
}

bool tiktok_passport_ios_guarded(const QString& path)
{
    const QString normal = path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/');
    for (const char* item : IosGuardLivePaths)
        if (normal == QLatin1String(item)) return true;
    for (const char* item : IosGuardPrefixes)
        if (normal.startsWith(QLatin1String(item))) return true;
    return false;
}

QByteArray tiktok_passport_ios_client_data(const QString& deviceId, const QByteArray& ticket, const QByteArray& path,
    qint64 timestampSeconds)
{
    Key key;
    {
        auto& s = state();
        std::lock_guard lock(s.mutex);
        key = deviceKey(s, deviceId);
    }
    const QByteArray stamp = QByteArray::number(timestampSeconds);
    const QByteArray signature = derSignature(key, "ticket=" + ticket + "&path=" + path + "&timestamp=" + stamp);
    // NSJSONSerialization's text ('/' as '\/'); its key order (NSDictionary hash order) is not established, so the
    // keys keep the order the app adds them in. No ts_sign without one: the app leaves the key out.
    const QByteArray json = "{\"timestamp\":" + stamp + ",\"req_content\":\"ticket,path,timestamp\",\"req_sign\":\"" +
        tiktok_org_json_string(signature) + "\"}";
    return json.toBase64();
}

QByteArray tiktok_passport_ios_device_client_data(const QString& deviceId, const QByteArray& path, qint64 timestampSeconds)
{
    const auto [token, sign] = tiktok_passport_device_token(deviceId);
    Key key;
    {
        auto& s = state();
        std::lock_guard lock(s.mutex);
        key = deviceKey(s, deviceId);
    }
    const QByteArray stamp = QByteArray::number(timestampSeconds);
    const QByteArray signature = derSignature(key, "device_token=" + token + "&path=" + path + "&timestamp=" + stamp);
    // Without a device token the app's dictionary has neither of its two keys.
    QByteArray json = "{";
    if (!token.isEmpty()) json += "\"device_token\":\"" + tiktok_org_json_string(token) + "\",";
    json += "\"timestamp\":" + stamp + ",\"req_content\":\"device_token,path,timestamp\",";
    if (!sign.isEmpty()) json += "\"dtoken_sign\":\"" + tiktok_org_json_string(sign) + "\",";
    json += "\"dreq_sign\":\"" + tiktok_org_json_string(signature) + "\"}";
    return json.toBase64();
}

TikTokPassportHeaders tiktok_passport_ios_request_headers(const QString& deviceId, const QByteArray& sessionId,
    const QString& url, qint64 timestampSeconds)
{
    const QUrl parsed(url);
    const QString path = parsed.path().isEmpty() ? QStringLiteral("/") : parsed.path();
    const QString slashed = path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/');
    const bool tokenHost = tiktok_passport_ios_token_host(url);
    const QByteArray held = tokenHost ? tiktok_passport_token(deviceId, sessionId) : QByteArray{};
    TikTokPassportHeaders out;
    if (tokenHost) {   // TTAccountSessionXTTToken addXTokenToRequest:
        if (!held.isEmpty()) out.push_back({"x-Tt-Token", held});
        out += TikTokPassportHeaders{{"sdk-version", "2"}, {"passport-sdk-version", TikTokIosPassportSdkVersion}};
    }
    // TTAccountTicketGuard's request filters (by path, on any host): get-ticket on /passport/, then use-ticket.
    if (slashed.startsWith(QLatin1String("/passport/")))
        out += TikTokPassportHeaders{{"passport-sdk-settings", "x-tt-token"}, {"passport-sdk-sign", "x-tt-token"},
            {"tt-ticket-guard-version", "3"}, {"tt-ticket-guard-iteration-version", "1"},
            {"tt-ticket-guard-public-key", tiktok_passport_public_key(deviceId)}};
    if (tiktok_passport_ios_guarded(path)) {
        put(out, "tt-ticket-guard-iteration-version", "1");
        put(out, "tt-ticket-guard-version", "3");
        put(out, "tt-ticket-guard-public-key", tiktok_passport_public_key(deviceId));
        put(out, "tt-ticket-guard-client-data", tiktok_passport_ios_client_data(deviceId, held, path.toUtf8(), timestampSeconds));
    }
    // TTInstall's device guard: /passport/ (not popup/configuration) and /aweme/v1/aweme/stats/.
    if ((slashed.startsWith(QLatin1String("/passport/")) && slashed != QLatin1String("/passport/popup/configuration/")) ||
        slashed == QLatin1String("/aweme/v1/aweme/stats/")) {
        put(out, "tt-device-guard-iteration-version", "1");
        put(out, "tt-ticket-guard-public-key", tiktok_passport_public_key(deviceId));
        out.push_back({"tt-device-guard-client-data",
            tiktok_passport_ios_device_client_data(deviceId, path.toUtf8(), QDateTime::currentSecsSinceEpoch())});
    }
    return out;
}

QJsonObject tiktok_passport_ios_device_values(const QString& deviceId, const QString& model)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    QJsonObject values = entry.value("ios_device_values").toObject();
    if (values.value("generated").toBool() && !values.value("snapshot").toString().isEmpty()) return values;
    QRandomGenerator* random = QRandomGenerator::system();
    QByteArray snapshot(48, '\0');
    for (auto& c : snapshot) c = static_cast<char>(random->bounded(256));
    const qint64 gib = model == QLatin1String("iPhone14,5") ? 4 : model == QLatin1String("iPad14,8") ? 8 : 6;
    values = QJsonObject{{"generated", true}, {"snapshot", QString::fromLatin1(snapshot.toHex().toUpper() + "@/dev/disk1s1")},
        {"disk_size", 127900000000LL + qint64(random->bounded(24000)) * 4096},
        {"memory_size", gib * 1024 * 1024 * 1024 - qint64(random->bounded(64)) * 1024 * 1024}};
    entry.insert("ios_device_values", values);
    s.devices.insert(deviceId, entry);
    save(s);
    return values;
}

void tiktok_passport_observe(const QString& deviceId, const QByteArray& sessionId, const QString& url, const QByteArray& token,
    const QByteArray& deviceGuardResult, bool ios)
{
    if (!token.isEmpty() && (ios ? tiktok_passport_ios_token_host(url) : tiktok_passport_shared_host(QUrl(url).host())))
        tiktok_passport_store_token(deviceId, sessionId, token);
    bool numeric = false;
    const int code = deviceGuardResult.trimmed().toInt(&numeric);
    const bool retry = ios ? std::find(std::begin(IosDsignRetryCodes), std::end(IosDsignRetryCodes), code) != std::end(IosDsignRetryCodes)
                           : std::find(std::begin(DsignRetryCodes), std::end(DsignRetryCodes), code) != std::end(DsignRetryCodes);
    if (!numeric || !retry) return;
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    if (!entry.contains("device_token")) return;
    entry.remove("device_token");
    entry.remove("dtoken_sign");
    s.devices.insert(deviceId, entry);
    save(s);
}

QList<QPair<QString, QString>> tiktok_passport_beat_due(const QString& deviceId, const QByteArray& sessionId, bool ios)
{
    const QByteArray session = sessionHash(sessionId);
    auto& s = state();
    std::lock_guard lock(s.mutex);
    if (session.isEmpty() || !s.beatsEnabled) return {};
    if (!s.clock.isValid()) s.clock.start();
    const QString id = deviceId + QLatin1Char('/') + QString::fromLatin1(session);
    const auto last = s.beats.constFind(id);
    const qint64 now = s.clock.elapsed();
    if (last != s.beats.constEnd() && now - *last < BeatMs) return {};
    const bool boot = last == s.beats.constEnd();
    s.beats.insert(id, now);
    load(s);
    const bool first = !s.devices.value(deviceId).toObject().value("first_beat_done").toBool();
    return {{QStringLiteral("scene"), boot ? QStringLiteral("boot") : QStringLiteral("polling")},
        {QStringLiteral("first_beat"), ios ? (first ? QStringLiteral("1") : QStringLiteral("0"))   // NSNumber BOOL
                                           : (first ? QStringLiteral("true") : QStringLiteral("false"))}};
}

void tiktok_passport_beat_done(const QString& deviceId, const QByteArray& sessionId, const QJsonObject& reply)
{
    Q_UNUSED(sessionId);
    const QJsonObject data = reply.value("data").toObject();
    const QString name = data.value("name").toString(data.value("error_name").toString());
    auto& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    QJsonObject entry = s.devices.value(deviceId).toObject();
    bool changed = !entry.value("first_beat_done").toBool();
    entry.insert("first_beat_done", true);
    if (name == QLatin1String("session_expired")) {
        changed = changed || entry.contains("token");
        entry.remove("token");
        entry.remove("session");
    }
    if (changed) {
        s.devices.insert(deviceId, entry);
        save(s);
    }
}

void tiktok_passport_set_beats_enabled(bool enabled)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    s.beatsEnabled = enabled;
}

void tiktok_passport_set_signups_enabled(bool enabled)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    s.signupsEnabled = enabled;
}

void tiktok_passport_reset()
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    s.loaded = false;
    s.devices = {};
    s.beats.clear();
    s.signups.clear();
}
