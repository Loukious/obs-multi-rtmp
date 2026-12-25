// Offline protocol fixtures; never contacts RapidAPI or TikTok.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include "client_versions.hpp"
#include "sdk_session_store.hpp"
#include <QTemporaryDir>
#include "live_client.hpp"
#include "anchor_socket.hpp"
#include "zstd_dict.hpp"
#include "passport_token.hpp"
extern "C" {
#include "uECC.h"
}
#include <zlib.h>
#include <zstd.h>
#include "live_chat.hpp"
#include "mobile_profile.hpp"
#include "mobile_device.hpp"
#include "frame_signing.hpp"
#include "rapidapi_quota.hpp"
#include "sei_metadata.hpp"
#include "tiktok_request_signer.hpp"
#include "tiktok_studio_device.hpp"
#include "tiktok_studio_session.hpp"
#include "http_fixture.hpp"
#include "account-info.h"
#include "streamlabs-info.h"
#include "tiktok-game-info.h"
#include "request_cancellation.hpp"
#include "domain_routing.hpp"
#include "api_error.hpp"
#include "qr_login.hpp"
#include "tiktok_studio_qr.hpp"
#include "streamlabs-desktop.h"
#include <QImage>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUrlQuery>
#include <iostream>
#include <stdexcept>

QString text(const char *key) { return QString::fromUtf8(key); }
QString translated_or(const char *, const QString &fallback) { return fallback; }
void Check(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
QByteArray Json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }
#include "live-safety-fixtures.hpp"

void CookieAndDeviceFixtures()
{
    QTemporaryDir temp;
    const auto path = temp.filePath("cookies 日本語.json");
    QFile file(path);
    Check(file.open(QIODevice::WriteOnly), "create cookie fixture");
    file.write(R"([{"domain":".tiktok.com","name":"sessionid","value":"dummy-session"},
        {"domain":"unrelated.example","name":"private","value":"never-send"}])");
    file.close();
    QString error;
    const auto jar = read_tiktok_cookie_file(path, &error);
    Check(error.isEmpty() && jar.contains("dummy-session") && !jar.contains("never-send"), "import only TikTok cookies");
    for (const auto payload : {
        QByteArray(R"([{"domain":"","name":"sessionid","value":"python-session","path":"/","secure":false},
            {"name":"sessionid_ss","value":"python-session"},{"domain":"","name":"store-idc","value":"alisg"},
            {"domain":"unrelated.example","name":"private","value":"never-send"}])"),
        QByteArray(R"({"cookies":[{"name":"sid_tt","value":"python-session"},
            {"name":"store-idc","value":"alisg"}]})")}) {
        Check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "rewrite Python cookie fixture");
        file.write(payload); file.close();
        const auto imported = read_tiktok_cookie_file(path, &error);
        Check(error.isEmpty() && imported.contains(".tiktok.com\tTRUE\t/\tTRUE\t0\t") &&
            !TikTokSafetyCookieIdentity(imported).isEmpty() && tiktok_cookie_value(imported, "store-idc") == "alisg" &&
            !imported.contains("never-send"), "Python cookies with blank or missing domains retain their login and routing cookies, scoped to TikTok");
    }
    for (const auto payload : {
        QByteArray(R"([{"domain":"unrelated.example","name":"sessionid","value":"not-tiktok"}])"),
        QByteArray(R"([{"domain":false,"name":"sessionid","value":"invalid-domain"}])"),
        QByteArray(R"([{"name":"sessionid","value":""},{"name":"other","value":"sessionid=not-a-login"}])")}) {
        Check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "rewrite invalid session fixture");
        file.write(payload); file.close();
        Check(read_tiktok_cookie_file(path, &error).isEmpty() && !error.isEmpty(),
            "Unrelated domains, malformed domains and empty or substring-only sessions are rejected");
    }
    Check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "rewrite fixture");
    file.write("# Netscape HTTP Cookie File\n#HttpOnly_.tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tdummy\n");
    file.close();
    Check(!read_tiktok_cookie_file(path, &error).isEmpty() && error.isEmpty(), "Netscape HttpOnly cookie import");
    Check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "rewrite invalid fixture");
    file.write("[]"); file.close();
    Check(read_tiktok_cookie_file(path, &error).isEmpty() && !error.isEmpty(), "empty cookies rejected before requests");
    const auto encrypted = encrypt_tiktok_device_registration_payload("{\"hello\":\"world\"}", 1700000000);
    Check(encrypted == QByteArray::fromHex("7463030b0003fbcc2b94447748e36092f9046c26b920e6aa2cf76f8f7165ae48a"
        "1aeb031d51e5a737894ceb12ee32908b1549a79c0b6"), "desktop device encryption matches upstream fixture");
}

void MobileDeviceFixtures()
{
    // The hash is the original app's independently captured native vector.
    const auto encrypted = encrypt_mobile_registration(QByteArray(16, 'a'), QByteArray(32, char(12345678 & 255)));
    Check(QCryptographicHash::hash(encrypted, QCryptographicHash::Sha256).toHex() ==
        "4cd42c6b1db433a09d3fbe9736acf8525c5859cf3c8210290990079fd18b0a5e", "Android ttEncrypt matches original native vector");
    const auto profile = complete_mobile_device_profile({{"broadcast_type", "screen_record"},
        {"fingerprint", QJsonObject{{"model", "Pixel 7"}}}, {"identifiers", QJsonObject{{"android_id", "abcdef0123456789"}}}});
    Check(profile.value("fingerprint").toObject().value("os_api") == "37" &&
        profile.value("fingerprint").toObject().value("build_id") == "CP4A.261205.008.B2" &&
        profile.value("identifiers").toObject().value("openudid") == "abcdef0123456789", "Partial profiles retain matching hardware and Android identity");
    Check(complete_mobile_device_profile(profile) == profile, "Completing an existing profile never rotates its identity");
    {
        auto earlier = profile;
        auto fp = earlier.value("fingerprint").toObject();
        fp["os_version"] = "13"; fp["os_api"] = "33"; fp.remove("build_id");
        earlier["fingerprint"] = fp;
        const auto updated = complete_mobile_device_profile(earlier).value("fingerprint").toObject();
        Check(updated.value("os_version") == "17" && updated.value("os_api") == "37" &&
            updated.value("build_id") == "CP4A.261205.008.B2", "Devices from the earlier presets take the OS update");
        fp["os_version"] = "16"; fp["os_api"] = "36"; fp["build_id"] = "BP3A.251105.015";
        earlier["fingerprint"] = fp;
        const auto kept = complete_mobile_device_profile(earlier).value("fingerprint").toObject();
        Check(kept.value("os_version") == "16" && kept.value("build_id") == "BP3A.251105.015",
            "Imported or edited OS values are left alone");
    }
    auto inspect = profile;
    inspect["registration_options"] = QJsonObject{{"encoding", "json"}, {"host", "api-boot.tiktokv.com"}};
    const auto plain = prepare_mobile_registration(inspect, 1700000000000, "00000000-0000-0000-0000-000000000001");
    const auto header = QJsonDocument::fromJson(plain.body).object().value("header").toObject();
    Check(header.value("aid").toInt() == 1233 && header.value("version_code").toInt() == 480303 &&
        header.value("manifest_version_code").toInteger() == 2024803030 && header.value("sdk_version") == "2.5.14.9" &&
        header.value("git_hash") == "2830775" && header.value("sdk_version_code").toInteger() == 205140990,
        "Android registration app/build/AppLog versions match 48.3.3");
    Check(header.value("openudid") == "abcdef0123456789" && !header.contains("device_id") &&
        QUrlQuery(plain.url).queryItemValue("device_platform") == "android", "Bootstrap uses generated fingerprint without invented server IDs");
    Check(plain.headers.contains({"x-ss-stub", QCryptographicHash::hash(plain.body, QCryptographicHash::Md5).toHex()}), "Registration hashes transmitted bytes");
    const auto wire = prepare_mobile_registration(profile);
    Check(wire.body.startsWith(QByteArray::fromHex("746305100000")) && wire.headers.contains({"x-tt-request-tag", "t=0;n=1"}) &&
        wire.url.host() == "log-va.tiktokv.com", "Default transport is local ttEncrypt and direct TikTok registration");
    Check(prepare_mobile_registration(profile).body != wire.body, "Android encryption uses fresh random seeds");
    for (const auto bad : {QJsonObject{{"device_id", 0}, {"install_id", 42}}, QJsonObject{{"device_id", true}, {"install_id", 42}},
        QJsonObject{{"device_id", "123"}}, QJsonObject{{"device_id", 1.5}, {"install_id", 42}},
        QJsonObject{{"device_id", "oops"}, {"install_id", 42}}}) {
        bool rejected = false;
        try { parse_mobile_registration(bad); } catch (const std::exception&) { rejected = true; }
        Check(rejected, "Zero, partial, non-integer and malformed registration IDs rejected");
    }
    {
        // A new Android device takes the region chosen in settings; registration fails here on purpose.
        TikTokStudioAccountCredentials fresh;
        fresh.mobile = true;
        fresh.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
        fresh.set_preferred_region("FR");
        Check(fresh.priority_region == "fr", "A chosen region is the priority region straight away");
        tiktok_http_fixture = [](const QByteArray&, const QUrl&, const TikTokHttpHeaders&, const QByteArray&) {
            return TikTokHttpFixtureResponse{503, "{}"};
        };
        initialize_tiktok_account(fresh);
        Check(fresh.device_profile.value("fingerprint").toObject().value("region") == "FR",
            "A new Android device takes the chosen region");
        TikTokStudioAccountCredentials invalid;
        invalid.set_preferred_region("France");
        Check(invalid.preferred_region.isEmpty() && invalid.priority_region.isEmpty(), "Invalid regions mean Auto");
        tiktok_http_fixture = nullptr;
    }
    TikTokStudioAccountCredentials account;
    account.mobile = true;
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
    account.device_profile = profile;
    int requests = 0;
    bool fail = true;
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers, const QByteArray& body) {
        ++requests;
        Check(method == "POST" && url.host() == "log-va.tiktokv.com" && url.path() == "/service/2/device_register/", "Android registration uses only the direct bootstrap endpoint");
        Check(headers.contains({"x-ss-stub", QCryptographicHash::hash(body, QCryptographicHash::Md5).toHex()}), "Native request sends the hashed registration bytes");
        for (const auto& [name, value] : headers) {
            Check(name.toLower() != "x-rapidapi-key" && name.toLower() != "cookie", "Bootstrap sends no account credentials");
            Check(name.compare("accept-encoding", Qt::CaseInsensitive) != 0, "Bootstrap leaves response encoding negotiation to libcurl");
        }
        return TikTokHttpFixtureResponse{200, fail ? QByteArray(R"({"status_code":7,"message":"Error","data":{"description":"Android device registration denied"}})") :
            QByteArray(R"({"data":{"device_id_str":"9876543210987654321","install_id_str":"8765432109876543210","device_token":"fixture","ssid":"saved"}})")};
    };
    Check(initialize_tiktok_account(account).contains("Android device registration denied") && !account.has_device(), "Registration preserves the specific rejection without a usable identity");
    const auto local = account.device_profile;
    fail = false;
    Check(initialize_tiktok_account(account).isEmpty() && account.has_device() && requests == 2, "Blank Android IDs register without a RapidAPI key");
    Check(account.device_id == "9876543210987654321" && account.device_profile.value("registration").toObject().value("ssid") == "saved", "Registration retains exact IDs and metadata");
    Check(account.device_profile.value("identifiers") == local.value("identifiers") && account.device_profile.value("fingerprint") == local.value("fingerprint"), "Retry preserves generated local identity");
    const auto saved = account.device_profile;
    Check(initialize_tiktok_account(account).isEmpty() && account.device_profile == saved && requests == 2, "Saved Android IDs are reused without registration");
    account.install_id.clear();
    Check(!initialize_tiktok_account(account).isEmpty() && requests == 2, "Partial manual Android IDs do not silently rotate the installation");
}

// The Android SDK session (get_seed/get_token) runs once per device and OBS session.
bool sdkSessionSeen = false;
// Android activations (app_alert_check) seen by the LIVE fixtures.
int androidActivations = 0;

void SdkSessionStoreFixtures()
{
    QTemporaryDir directory;
    tiktok_set_sdk_session_directory(directory.path());
    Check(tiktok_saved_sdk_session("7000000000000000009").isEmpty(), "A device without a saved SDK session starts empty");
    tiktok_save_sdk_session("7000000000000000009", QJsonObject{{"seed", "s"}, {"seed_status", 7}, {"token", "t"}, {"report_value", "cg=="},
        {"device_state", QJsonObject{{"battery_level", 61}}}});
    tiktok_set_sdk_session_directory(directory.path());   // a restarted plugin reads the saved state
    const auto saved = tiktok_saved_sdk_session("7000000000000000009");
    Check(saved.value("seed") == "s" && saved.value("seed_status") == 7 && saved.value("token") == "t" &&
        saved.value("report_value") == "cg==" && saved.value("saved_at").toDouble() > 0 &&
        saved.value("device_state").toObject().value("battery_level") == 61,
        "The SDK session (seed, token, report value, device state) survives a plugin restart");
    tiktok_set_sdk_session_directory({});
}

void LiveFixtures(bool mobile, bool lostResponse, bool incompleteRoom,
    const QString &topic = "5", const QString &broadcast = "video", const QString &orientation = "1",
    const TikTokLiveSettings& settings = {})
{
    TikTokStudioAccountCredentials account;
    account.mobile = mobile;
    account.device_profile = {{"broadcast_type", broadcast}, {"orientation", orientation}};
    account.rapidapi_key = "fixture-key";
    account.device_id = "7000000000000000001";
    account.install_id = "7000000000000000002";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tdummy\n"
        ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-idc\tc-alisg\n";
    int creates = 0, finishes = 0, prepares = 0;
    QString createSession, finishSession;
    QStringList streamStatuses;
    bool created = false;
    QByteArray signedBody, signedUrl;
    QJsonObject room{{"id_str", "9001"}, {"stream_id_str", "9002"}, {"owner_user_id_str", "9003"},
        {"owner", QJsonObject{{"display_id", "fixture_host"}, {"nickname", "Fixture Host"}}},
        {"stream_url", QJsonObject{{"rtmp_push_url", incompleteRoom ? "bad-url" : "rtmp://ingest.example/live/key?fixture=1"}}}};
    tiktok_http_fixture = [&](const QByteArray &method, const QUrl &url, const TikTokHttpHeaders &headers,
                              const QByteArray &body) -> TikTokHttpFixtureResponse {
        const auto path = url.path();
        if (path == "/service/settings/v3/" || path == "/get_domains/v4/") {
            Check(!QUrlQuery(url).hasQueryItem("webcast_sdk_version"), "Client discovery excludes the LIVE SDK version");
            return {200, path == "/get_domains/v4/" ? "{}" :
                R"({"data":{"settings":{"live_studio_upgrade_windows":{"enable":true,"version":"1.42.4"}}}})"};
        }
        if (path == "/signatures") {
            const auto request = QJsonDocument::fromJson(body).object();
            Check(request.value("aid").toString() == (mobile ? "1233" : "8311"), "signer aid matches selected client");
            if (request.contains("sdk_exchange")) {
                const auto exchange = request.value("sdk_exchange").toObject();
                const auto kind = exchange.value("exchange").toString();
                Check(mobile && exchange.value("device").toObject().value("install_id") == account.install_id &&
                    exchange.value("device").toObject().value("device_id") == account.device_id,
                    "SDK exchanges carry the registered Android device");
                if (exchange.contains("response_base64")) {
                    Check(QByteArray::fromBase64(exchange.value("response_base64").toString().toLatin1()) == "mssdk-response",
                        "The SDK response goes back to the signer unchanged");
                    if (kind == "ri_report") return {200, R"({"success":true,"exchange":"ri_report","report_code":180,"report_value":"cmVwb3J0"})"};
                    return {200, kind == "get_seed" ? R"({"success":true,"exchange":"get_seed","seed":"fixture-seed","seed_status":2})"
                        : R"({"success":true,"exchange":"get_token","token":"fixture-token","token_code":200})"};
                }
                Check(kind != "get_token" || exchange.value("token").toString().isEmpty(), "The first token request has no previous token");
                Check(kind != "ri_report" || (exchange.value("token").toString().isEmpty() &&
                    exchange.value("session").toObject().contains("request_index")), "The first device report precedes the token and carries the session counter");
                Check(kind == "get_seed" || exchange.value("device_state").toObject().value("uses").toInt() > 0,
                    "Exchanges send back the device state the signer returned");
                // Like the signer: the device state comes back moved on.
                QJsonObject deviceState = exchange.value("device_state").toObject();
                deviceState.insert("uses", deviceState.value("uses").toInt() + 1);
                const QJsonObject prepared{{"success", true}, {"body_base64", "AQID"}, {"device_state", deviceState},
                    {"url", kind == "get_seed" ? "https://mssdk-va.tiktokv.com/ms/get_seed?aid=1233" : kind == "ri_report"
                        ? "https://mssdk16-normal-alisg.tiktokv.com/ri/report?aid=1233" : "https://mssdk-va.tiktokv.com/sdi/get_token?aid=1233"},
                    {"headers", QJsonObject{{"content-type", "application/octet-stream"}, {"x-argus", "a"}, {"x-gorgon", "g"},
                        {"x-khronos", "1"}, {"x-ladon", "l"}}}};
                return {200, QJsonDocument(prepared).toJson(QJsonDocument::Compact)};
            }
            if (mobile) {
                const auto state = request.value("sdk_context").toObject().value("sdk_state").toObject();
                if (!state.isEmpty()) {
                    sdkSessionSeen = true;
                    Check(state.value("seed") == "fixture-seed" && state.value("seed_status") == 2 &&
                        state.value("token") == "fixture-token" && state.value("report_value") == "cmVwb3J0" &&
                        state.value("request_index").toInt() > 0 &&
                        state.value("session_start").toDouble() > 0, "Signatures after the SDK exchanges carry the session state");
                }
                Check(request.value("implementation") == "mobile" && request.value("install_id") == account.install_id,
                    "Android signer gets implementation and install ID");
                signedBody = QByteArray::fromBase64(request.value("body_base64").toString().toLatin1());
                signedUrl = request.value("url").toString().toUtf8();
                Check(!signedUrl.isEmpty() && request.value("params").toString().isEmpty() && request.value("headers").isObject(),
                    "Android signer receives the full URL and headers without a second query");
            }
            return {200, R"({"headers":{"x-khronos":"1700000000","x-ladon":"ladon","x-argus":"argus","x-gorgon":"gorgon"}})"};
        }
        if (path == "/ms/get_seed" || path == "/sdi/get_token" || path == "/ri/report") {
            Check(mobile && method == "POST" && body == QByteArray("\x01\x02\x03", 3), "The prepared SDK request is sent as signed");
            return {200, "mssdk-response"};
        }
        if (path == "/service/2/app_alert_check/") {
            ++androidActivations;
            const QUrlQuery query(url);
            const bool tagged = std::any_of(headers.begin(), headers.end(), [](const auto &header) {
                return header.first.compare("x-tt-request-tag", Qt::CaseInsensitive) == 0 && header.second == "t=0;n=1"; });
            Check(mobile && method == "GET" && url.host() == "log-va.tiktokv.com" && tagged &&
                QStringList{"aid", "device_id", "tt_info"} == [&] { QStringList names; for (const auto &item : query.queryItems()) names.append(item.first); return names; }() &&
                query.queryItemValue("device_id") == account.device_id, "Android activation is AppLog's GET with tt_info, after the SDK session");
            return {200, R"({"message":"success"})"};
        }
        Check(url.host().endsWith("tiktokv.com"), "requests only target expected TikTok region");
        Check(QUrlQuery(url).allQueryItemValues("webcast_sdk_version") == QStringList{mobile ? "4740" : "1424"},
            "Region discovery and every signed LIVE lifecycle request use the selected client's SDK version");
        if (path == "/webcast/game/basic/region_check/") return {200, R"({"status_code":0,"data":{"priority_region":"gb"}})"};
        if (path == "/webcast/room/create/") {
            ++creates;
            Check(method == "POST", "create uses POST");
            QUrlQuery query(url), form(QString::fromUtf8(body));
            Check(form.allQueryItemValues("gift_auth") == QStringList{settings.allowGifts ? "1" : "2"} &&
                form.allQueryItemValues("chat_auth") == QStringList{settings.allowComments ? "1" : "2"}, "Gifts/comments use one explicit AuthSwitch field: 1=on, 2=off");
            const bool own = settings.contentDisclosure == "own_brand" || settings.contentDisclosure == "both";
            const bool third = settings.contentDisclosure == "third_party" || settings.contentDisclosure == "both";
            Check(form.queryItemValue("open_commercial_content_toggle") == (own || third ? "true" : "false") &&
                form.queryItemValue("commercial_content_promote_myself") == (own ? "true" : "false") &&
                form.queryItemValue("commercial_content_promote_third_party") == (third ? "true" : "false"), "Disclosure booleans match the original app's four choices");
            Check(third ? form.queryItemValue("ecom_bc_toggle") == "5" : mobile ? form.queryItemValue("ecom_bc_toggle") == (own ? "4" : "3") :
                !form.hasQueryItem("ecom_bc_toggle"), "Ecommerce field follows client-specific off/own/third-party rules");
            Check(form.queryItemValue("title", QUrl::FullyDecoded) == "LIVE + music & café", "title form encoding preserves plus, ampersand and Unicode");
            Check(query.queryItemValue("aid") == (mobile ? "1233" : "8311"), "client query aid");
            Check(query.queryItemValue(mobile ? "iid" : "install_id") == account.install_id, "correct install ID query name");
            Check(form.queryItemValue("hashtag_id") == topic, "Selected topic reaches the room create request");
            if (!mobile || broadcast == "screen_record")
                Check(form.queryItemValue("game_tag_id") == (topic == "5" ? "202" : "0"), "Only Gaming sends its selected game ID");
            if (mobile && broadcast == "screen_record") {
                Check(form.queryItemValue("screen_shot") == "1" && form.queryItemValue("live_room_mode") == "4" &&
                    form.queryItemValue("orientation") == orientation, "Mobile gaming reproduces screen capture mode and selected orientation");
            } else if (mobile) {
                for (const auto field : {"game_tag_id", "orientation", "screen_shot", "live_room_mode"})
                    Check(!form.hasQueryItem(field), "Camera LIVE must omit every screen capture field");
            }
            if (mobile) {
                Check(!form.hasQueryItem("live_studio") && !query.hasQueryItem("live_mode"), "Android camera LIVE excludes desktop fields");
                createSession = form.queryItemValue("go_live_session_id");
                Check(QRegularExpression("^goLiveSession_[0-9a-f-]{36}_\\d{13}_\\d{1,2}$").match(createSession).hasMatch(),
                    "The Android create form carries the app's go-live session ID");
                Check(form.queryItemValue("chat_l_2") == "1" && form.queryItemValue("age_restricted") == "4", "mobile LIVE options");
                Check(body == signedBody && url.toEncoded() == signedUrl, "sign exactly the transmitted mobile URL and body");
                bool gorgon = false;
                for (const auto &[name, value] : headers) if (name == "X-Gorgon" && value == "gorgon") gorgon = true;
                Check(gorgon, "Android signed request includes X-Gorgon");
            } else Check(form.queryItemValue("live_studio") == "1", "desktop mode retained");
            created = true;
            if (lostResponse) return {0, {}, "Response lost after room creation"};
            return {200, Json({{"status_code", 0}, {"data", room}})};
        }
        if (path == "/webcast/room/continue/")
            return {200, Json({{"status_code", 0}, {"data", created ? QJsonObject{{"room", room}} : QJsonObject{}}})};
        if (path == "/webcast/room/ping/anchor/") {
            QUrlQuery form(QString::fromUtf8(body));
            if (form.queryItemValue("status") == "4") { ++finishes; finishSession = form.queryItemValue("go_live_session_id"); }
            if (form.queryItemValue("status") == "1") ++prepares;
            return {200, "{\"status_code\":0}"};
        }
        if (path == "/webcast/room/stream_status/") {
            streamStatuses.append(QUrlQuery(url).queryItemValue("status"));
            return {200, "{\"status_code\":0}"};
        }
        if (path == "/webcast/room/anchor_pre_finish/") return {200, "{\"status_code\":0}"};
        throw std::runtime_error("Unexpected TikTok endpoint");
    };
    Check(initialize_tiktok_account(account).isEmpty(), "existing device identity used");
    QString error;
    auto live = create_tiktok_live(account, "LIVE + music & café", topic, "202", true, &error, false, settings);
    Check(creates == 1, "uncertain create recovers instead of duplicating room");
    Check(live.room_id == "9001" && live.stream_id == "9002", "room IDs retained even for cleanup after bad response");
    Check(live.account.username == "fixture_host", "Use the room owner's TikTok handle for the chat room label");
    if (incompleteRoom) Check(!error.isEmpty(), "bad RTMP URL fails startup");
    // The Android app has no prepare ping; LIVE Studio prepares once.
    else Check(error.isEmpty() && live.key == "key?fixture=1" && prepares == (mobile ? 0 : 1), "create/prepare returns usable RTMP credentials");
    Check(end_tiktok_live(live).isEmpty() && finishes == 1 && live.room_id.isEmpty(), "end sends the finish ping and clears owned room");
    Check(end_tiktok_live(live).isEmpty() && finishes == 1, "end is idempotent");
    if (mobile && !incompleteRoom)
        Check(streamStatuses == QStringList{"3"} && !createSession.isEmpty() && finishSession == createSession,
            "Android ends with stream_status 3, in the go-live session it created");
}

void GameCatalogueFixtures()
{
    const auto payload = QJsonDocument::fromJson(R"({"data":{"game_tag_list":[
        {"id":101,"show_name":"League of Legends"},{"id":"202","show_name":"Fortnite"},
        {"id":"202","show_name":"Duplicate"},{"id":"303"},{"show_name":"No ID"},null]}})").object();
    const auto tags = parse_tiktok_studio_game_tags(payload);
    Check(tags.size() == 2 && tags[0].id == "101" && tags[1].name == "Fortnite", "Game parser preserves IDs/names and ignores malformed and duplicate rows");
    int calls = 0;
    bool fail = false;
    tiktok_http_fixture = [&](const QByteArray &method, const QUrl &url, const TikTokHttpHeaders &, const QByteArray &body) {
        if (url.path() == "/get_domains/v4/")
            return TikTokHttpFixtureResponse{200, R"({"data":{"ttnet_dispatch_actions":[{"param":{"strategy_info":{"webcast-normal.tiktokv.com":"webcast16-normal-c-alisg.tiktokv.com"}}}]}})"};
        ++calls;
        Check(method == "GET" && url.path() == "/webcast/room/hashtag/list/" && body.isEmpty() &&
            url.query() == "webcast_sdk_version=1424",
            "Game catalogue uses unsigned Studio GET with its LIVE SDK version");
        if (!fail) Check(url.host() == (calls == 1 ? "webcast16-normal-c-alisg.tiktokv.com" : "webcast16-normal-no1a.tiktokv.eu"),
            "Game catalogue uses the dispatched host before the regional fallback");
        if (fail || calls == 1) return TikTokHttpFixtureResponse{503, "{}"};
        return TikTokHttpFixtureResponse{200, Json(payload)};
    };
    QString error;
    const QByteArray cookies = ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-idc\tc-alisg\n.tiktok.com\tTRUE\t/\tTRUE\t0\tstore-country-code\tfr\n";
    Check(fetch_tiktok_game_tags(cookies, &error).size() == 2 && error.isEmpty() && calls == 2,
        "Game catalogue falls back after an account-host transport failure");
    fail = true;
    Check(fetch_tiktok_game_tags(cookies, &error).isEmpty() && !error.isEmpty(), "Catalogue errors remain visible");
    const int before = calls;
    std::atomic_bool cancelled{true};
    TikTokRequestCancellation scope(&cancelled);
    Check(fetch_tiktok_game_tags(cookies, &error).isEmpty() && calls == before, "Cancelled game fetch performs no HTTP requests");
}

void DiscordGameProgramFixtures()
{
    const auto payload = QJsonDocument::fromJson(R"([
      {"name":"Fixture: Game","aliases":["The Fixture Game"],"executables":[
        {"name":"bin/fixturegame.exe","os":"win32","is_launcher":false},
        {"name":">javaw.exe","os":"win32","is_launcher":false,"arguments":"fixture.Main"},
        {"name":"bin/fixturegame.exe","os":"win32","is_launcher":false},
        {"name":"fixture-launcher.exe","os":"win32","is_launcher":true},
        {"name":"fixturegame.app","os":"darwin","is_launcher":false},
        {"name":"*.exe","os":"win32","is_launcher":false}]},
      {"name":"No Windows Game","executables":[{"name":"game.app","os":"darwin"}]}])").array();
    const auto games = parse_discord_game_programs(payload);
    const QJsonArray expected{"fixturegame.exe", "javaw.exe"};
    Check(discord_game_programs_for_name(games, "  FIXTURE GAME ") == expected,
        "Discord mapping matches normalized game names and returns unique Windows executable basenames");
    Check(discord_game_programs_for_name(games, "the fixture game") == expected, "Discord aliases match selected game names");
    Check(discord_game_programs_for_name(games, "Fixture").isEmpty() &&
        discord_game_programs_for_name(games, "No Windows Game").isEmpty(), "Unmatched and non-Windows games stay empty");
    int calls = 0;
    bool fail = true;
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers, const QByteArray& body) {
        ++calls;
        Check(method == "GET" && url == QUrl("https://cdn.discordapp.com/detectables/games-v1.json") && body.isEmpty() &&
            headers == TikTokHttpHeaders{{"Accept", "application/json"}}, "Discord mapping uses only a public unsigned request without account cookies or API keys");
        return fail ? TikTokHttpFixtureResponse{503, "{}"} : TikTokHttpFixtureResponse{200, QJsonDocument(payload).toJson()};
    };
    for (const auto& id : {QString(), QStringLiteral("0"), QStringLiteral("not-an-id")})
        Check(lookup_tiktok_tns_game_programs("5", id, "Fixture Game").isEmpty(), "Missing or invalid game selection stays empty");
    Check(lookup_tiktok_tns_game_programs("6", "123", "Fixture Game").isEmpty() && calls == 0,
        "Non-gaming categories never fetch the Discord mapping");
    Check(lookup_tiktok_tns_game_programs("5", "123", "Fixture Game").isEmpty() && calls == 1,
        "Unavailable Discord mapping leaves telemetry empty without failing streaming");
    fail = false;
    Check(lookup_tiktok_tns_game_programs("5", "123", "Fixture Game") == expected && calls == 2,
        "Valid Gaming selection resolves its executable names");
    Check(lookup_tiktok_tns_game_programs("5", "123", "The Fixture Game") == expected && calls == 2,
        "Discord mapping is shared and cached for later sessions");
    std::atomic_bool cancelled{true};
    TikTokRequestCancellation cancel(&cancelled);
    Check(lookup_tiktok_tns_game_programs("5", "123", "Fixture Game").isEmpty() && calls == 2,
        "Cancelled game mapping does not perform network work");
}

void QuotaFixtures()
{
    const qint64 observed = 1800000000;
    const auto relative = ParseRapidApiQuota({{"X-RateLimit-Requests-Limit", "10000"},
        {"x-ratelimit-requests-remaining", "9437"}, {"x-ratelimit-requests-reset", "3600"}}, observed);
    Check(relative.remaining == 9437 && relative.limit == 10000 && relative.reset_epoch_seconds == observed + 3600,
        "Quota headers ignore case and resolve reset countdown from observation time");
    const auto absolute = ParseRapidApiQuota({{"x-quota-limit", "100"}, {"x-quota-used", "90"},
        {"x-quota-reset", "1900000000"}}, observed);
    Check(absolute.remaining == 10 && absolute.reset_epoch_seconds == 1900000000, "Quota aliases, used fallback and absolute reset timestamp");
    Check(!ParseRapidApiQuota({{"x-quota-limit", "99999999999999999999999"}, {"x-quota-remaining", "-4"}}, observed).known(),
        "Malformed and overflowing quota numbers stay unknown");
    QTemporaryDir temp;
    SetRapidApiQuotaDirectory(temp.path());
    HostedSigningServiceConfig service; service.api_key = "quota-fixture-secret";
    int calls = 0;
    TikTokHttpFixtureResponse response{200, R"({"x-khronos":"1","x-ladon":"fixture","x-argus":"fixture","x-gorgon":"fixture"})"};
    response.headers = {{"x-quota-limit", "10000"}, {"x-quota-remaining", "9437"}, {"x-quota-reset", "3600"}};
    tiktok_http_fixture = [&](const QByteArray&, const QUrl&, const TikTokHttpHeaders&, const QByteArray&) { ++calls; return response; };
    TikTokRequestSignatureInput request; request.timestamp_seconds = observed;
    for (bool mobile : {false, true}) {
        request.mobile = mobile;
        Check(RapidApiRequestSigner::fetch(service, request).valid(), "Quota observation retains valid desktop/mobile signatures");
    }
    Check(ReadRapidApiQuota(service).remaining == 9437 && calls == 2, "Request signer updates shared quota without extra HTTP calls");
    response.status = 429; response.body = R"({"message":"quota exhausted"})";
    response.headers["x-quota-remaining"] = "0";
    Check(!RapidApiRequestSigner::fetch(service, request).valid() && ReadRapidApiQuota(service).remaining == 0,
        "Rejected request still updates exhausted quota");
    FrameSignInput frame;
    response.status = 200;
    response.body = R"([{"timestamp":1800000000,"signinfo":"fixture","signvalue":"fixture","signversion":"1.0"}])";
    response.headers["x-quota-remaining"] = "8100";
    Check(FrameSignClient::fetch_batch(service, frame, observed).valid() && ReadRapidApiQuota(service).remaining == 8100,
        "Desktop frame signing refreshes the same subscription meter");
    frame.mobile = true;
    response.body = R"({"signinfo":"fixture","signvalue":"fixture","signversion":"2.0"})";
    response.headers["x-quota-remaining"] = "8000";
    Check(FrameSignClient::fetch_batch(service, frame, observed).valid() && ReadRapidApiQuota(service).remaining == 8000,
        "Android frame signing refreshes the same subscription meter");
    response.status = 429; response.body = R"({"message":"quota exhausted"})"; response.headers["x-quota-remaining"] = "0";
    Check(!FrameSignClient::fetch_batch(service, frame, observed).valid() && ReadRapidApiQuota(service).remaining == 0,
        "Frame signer rejection also reports exhausted quota");
    response.headers.clear(); RapidApiRequestSigner::fetch(service, request);
    Check(ReadRapidApiQuota(service).remaining == 0, "Responses without quota headers preserve the latest observation");
    auto other = service; other.api_key = "another-key";
    Check(!ReadRapidApiQuota(other).known(), "Different API keys cannot show each other's usage");
    other = service; other.base_url = QUrl("https://another-signer.p.rapidapi.com/");
    Check(!ReadRapidApiQuota(other).known(), "Different RapidAPI services have separate meters");
    const int before = calls;
    SetRapidApiQuotaDirectory(temp.path());
    Check(ReadRapidApiQuota(service).remaining == 0 && calls == before, "Persisted quota reloads without any API calls");
    const auto files = QDir(temp.path()).entryList({"*.json"}, QDir::Files);
    Check(files.size() == 1 && !files.front().contains(service.api_key), "Cache filenames do not contain API keys");
    QFile file(temp.filePath(files.front())); Check(file.open(QIODevice::ReadOnly), "Read quota snapshot");
    Check(!file.readAll().contains(service.api_key.toUtf8()), "Quota cache stores no API keys");
    SetRapidApiQuotaDirectory({});
}

void StudioVersionFixtures()
{
    int calls = 0;
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders&, const QByteArray&) {
        ++calls;
        Check(method == "GET" && url.host() == "webcast.tiktokv.com" && url.path() == "/service/settings/v3/", "Studio versions are discovered from TikTok's update API");
        Check(QUrlQuery(url).queryItemValue("from_aid") == "8311", "Version discovery uses the Studio application ID");
        return TikTokHttpFixtureResponse{200, R"({"data":{"settings":{"live_studio_upgrade_windows":{"enable":true,"version":"1.42.4"}}}})"};
    };
    TikTokStudioAccountCredentials account; account.live_studio_version = "1.27.0";
    refresh_tiktok_studio_version(account);
    Check(account.live_studio_version == "1.42.4", "Old saved Studio profiles are upgraded without replacing device IDs");
    account.live_studio_version = "1.42.5";
    refresh_tiktok_studio_version(account);
    Check(calls == 1 && account.live_studio_version == "1.42.5", "Version discovery is cached and preserves a newer saved API version");
}

void ClientVersionsFixtures()
{
    QTemporaryDir directory;
    Check(directory.isValid(), "Client versions fixture has a writable directory");
    tiktok_set_client_versions_directory(directory.path());
    const auto android = complete_mobile_device_profile({{"device_id", "101"}, {"install_id", "102"}});
    Check(tiktok_android_release().value("app_version") == "48.3.3" && android.value("app_version") == "48.3.3" &&
        QString::fromUtf8(mobile_user_agent(android)).startsWith("com.zhiliaoapp.musically/2024803030 (Linux; U; Android ") &&
        QString::fromUtf8(mobile_user_agent(android)).endsWith("; Cronet/TTNetVersion:61c46069 2026-11-11 QuicVersion:11b0c8c6 2026-10-27)"),
        "The built-in release is 48.3.3 with its Cronet user agent");
    const QByteArray response = R"({"success":true,"headers":{"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"},
        "client_versions":{"schema":1,"android":{"app_version":"49.1.2","version_code":"490102",
        "manifest_version_code":"2024901020","update_version_code":"2024901020","ttnet_version":"4.2.250.1-tiktok",
        "cronet_version":"abcdef12_2027-01-01","cronet_user_agent":"Cronet/TTNetVersion:abcdef12 2027-01-01 QuicVersion:12345678 2027-01-01",
        "webcast_sdk_version":"4800","media_sdk_version":"7.40.0.1","header_sdk_version":"v05.03.06-ov-android",
        "applog_git_hash":"1234567","applog_sdk_version":"2.5.15.0","applog_sdk_version_code":205150090}}})";
    Check(RapidApiRequestSigner::parse_response(response, 200).x_gorgon == "g", "Signing responses carrying client versions still parse");
    tiktok_set_client_versions_directory(directory.path());   // a restarted plugin reads the saved release
    auto withHeader = android;
    withHeader["header_sdk"] = QJsonObject{{"sdk_version", "v05.03.05-ov-android"}};
    const auto moved = mobile_profile_defaults(withHeader);
    Check(moved.value("app_version") == "49.1.2" && moved.value("version_code") == "2024901020" &&
        moved.value("ttnet_version") == "4.2.250.1-tiktok" && moved.value("device_id") == "101" && !moved.contains("header_sdk"),
        "Profiles on a published release follow the API's new release without new IDs or old SDK state");
    TikTokStudioAccountCredentials login;
    login.device_profile = moved;
    QUrlQuery query;
    for (const auto& item : mobile_request_params(login, {})) query.addQueryItem(item.first, item.second);
    Check(query.queryItemValue("version_code") == "490102" && query.queryItemValue("manifest_version_code") == "2024901020" &&
        query.queryItemValue("webcast_sdk_version") == "4800" && !query.hasQueryItem("cronet_version"),
        "Request parameters use the published release (webcast requests name no network stack)");
    const auto agent = QString::fromUtf8(mobile_user_agent(moved));
    Check(agent.contains("musically/2024901020 ") && agent.contains("Cronet/TTNetVersion:abcdef12"), "The user agent uses the published release");
    auto registration = complete_mobile_device_profile(moved);
    registration["registration_options"] = QJsonObject{{"encoding", "json"}};
    const auto header = QJsonDocument::fromJson(prepare_mobile_registration(registration, 1700000000000,
        "00000000-0000-0000-0000-000000000001").body).object().value("header").toObject();
    Check(header.value("git_hash") == "1234567" && header.value("sdk_version") == "2.5.15.0" &&
        header.value("sdk_version_code").toInteger() == 205150090 && header.value("version_code").toInt() == 490102,
        "Registration uses the published AppLog SDK");
    Check(tiktok_android_release_value("49.1.2", "media_sdk_version") == "7.40.0.1" &&
        tiktok_applog_version("47.9.3").git_hash == "43cd1bf", "RTMP metadata and older AppLog values resolve per release");
    Check(mobile_profile_defaults({{"app_version", "48.0.0"}, {"version_code", "2024800000"}}).value("app_version") == "48.0.0",
        "Versions a user entered are kept");
    Check(!tiktok_record_client_versions(QJsonObject{{"schema", 1}, {"android", QJsonObject{{"app_version", "49"}}}}) &&
        !tiktok_record_client_versions(QJsonObject{{"schema", 2}, {"android", tiktok_android_release()}}),
        "Malformed published versions are ignored");
    tiktok_set_client_versions_directory({});
    Check(tiktok_android_release().value("app_version") == "48.3.3", "Without saved versions the built-in release applies");
}

void IOSFixtures()
{
    const auto android = complete_mobile_device_profile({{"device_id", "101"}, {"install_id", "102"}, {"app_version", "47.1.4"}});
    Check(android.value("app_version") == "48.3.3" && android.value("device_id") == "101", "Android migration preserves server identity");
    auto ios = complete_mobile_device_profile(switch_mobile_platform(android, "iphone"));
    Check(!ios.contains("device_id") && !ios.value("identifiers").toObject().contains("android_id"), "iOS never inherits an Android identity");
    Check(complete_mobile_device_profile(ios) == ios, "iOS completion preserves stable vendor and installation UUIDs");
    ios["device_id"] = "201"; ios["install_id"] = "202";
    auto ipad = complete_mobile_device_profile(switch_mobile_platform(ios, "ipad"));
    Check(ipad.value("fingerprint").toObject().value("model") == "iPad14,8" && !ipad.contains("device_id"), "iPad has independent installation state");
    const auto restored = switch_mobile_platform(switch_mobile_platform(ios, "android"), "iphone");
    Check(restored.value("device_id") == "201" && restored.value("identifiers") == ios.value("identifiers"), "Switching platforms restores the previous iPhone identity");
    auto plainProfile = ios;
    plainProfile["registration_options"] = QJsonObject{{"encoding", "json"}};
    const auto plain = prepare_mobile_registration(plainProfile);
    const auto header = QJsonDocument::fromJson(plain.body).object().value("header").toObject();
    Check(header.value("os") == "iOS" && header.value("sdk_version") == 272 && header.value("app_version") == "46.5.0", "iOS direct registration uses TTInstall version and SDK");
    Check(header.contains("vendor_id") && !header.contains("idfa") && !header.contains("android_id"), "Registration includes vendor UUID but no fabricated advertising ID");
    Check(QUrlQuery(plain.url).queryItemValue("version_code") == "46.5.0" && QUrlQuery(plain.url).queryItemValue("device_platform") == "iphone", "Registration uses native iOS query spelling");
    const auto encrypted = prepare_mobile_registration(ios, -1, {}, QByteArray(32, 'a'));
    Check(encrypted.body.startsWith(QByteArray::fromHex("746305100000")) && encrypted.url.host() == "log-va.tiktokv.com" && QUrlQuery(encrypted.url).queryItemValue("tt_data") == "a", "iOS ttEncrypt registration stays local and uses TikTok bootstrap directly");
    Check(encrypted.headers.contains({"x-ss-stub", QCryptographicHash::hash(encrypted.body, QCryptographicHash::Md5).toHex()}), "iOS registration hashes the transmitted encrypted bytes");
    TikTokStudioAccountCredentials account;
    account.mobile = true; account.device_profile = ios; account.device_id = "201"; account.install_id = "202"; account.rapidapi_key = "fixture";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
    QUrlQuery query; for (const auto &item : mobile_request_params(account, "tw")) query.addQueryItem(item.first, item.second);
    // TikTok iOS 46.5.0's builder: version_code is the short version, build_number CFBundleVersion; the account's
    // region goes into op_region/account_region/residence/current_region; the LIVE SDK's set only on /webcast/.
    Check(query.queryItemValue("version_code") == "46.5.0" && query.queryItemValue("build_number") == "465010" &&
        !query.hasQueryItem("version_name") && query.queryItemValue("channel") == "App Store" && query.queryItemValue("op_region") == "TW" &&
        query.queryItemValue("account_region") == "TW" && !query.hasQueryItem("priority_region") && query.queryItemValue("os_api") == "18" &&
        query.queryItemValue("uoo") == "1" && !query.hasQueryItem("webcast_sdk_version"), "iOS query uses its builder's version, channel and region");
    QUrlQuery live; for (const auto &item : ios_common_params(account, "tw", true)) live.addQueryItem(item.first, item.second);
    Check(live.allQueryItemValues("webcast_sdk_version") == QStringList{"4560"} && live.queryItemValue("effect_sdk_version") == "22.0.0" &&
        live.hasQueryItem("current_network_quality_info"), "iPhone LIVE uses the SDK build from the iOS bundle");
    Check(ios_query({{"tz_name", "America/New_York"}, {"channel", "App Store"}, {"current_network_quality_info", "{\"a\":1}"}}) ==
        "tz_name=America/New_York&channel=App%20Store&current_network_quality_info=%7B%22a%22%3A1%7D", "The iOS query keeps values raw");
    const auto sdkVersion = [](const QJsonObject& profile) {
        TikTokStudioAccountCredentials login;
        login.device_profile = profile;
        QUrlQuery query;
        const bool ios = profile.value("mobile_platform").toString() == "iphone" || profile.value("mobile_platform").toString() == "ipad";
        for (const auto& item : ios ? ios_common_params(login, {}, true) : mobile_request_params(login, {})) query.addQueryItem(item.first, item.second);
        return query.allQueryItemValues("webcast_sdk_version");
    };
    Check(sdkVersion(ipad) == QStringList{"4560"} && sdkVersion(android) == QStringList{"4740"} &&
        sdkVersion({{"app_version", "48.0.4"}}) == QStringList{"4710"} &&
        sdkVersion({{"app_version", "49.0.1"}}).isEmpty(), "Known builds match their SDK versions, including iPad");
    const QJsonObject sdkOverride{{"webcast_sdk_version", 4991}};
    Check(sdkVersion({{"app_version", "49.0.1"}, {"request_params", sdkOverride}}) == QStringList{"4991"} &&
        sdkVersion({{"mobile_platform", "ipad"}, {"request_params", sdkOverride}}) == QStringList{"4991"},
        "Preserve explicit Android and iOS Webcast SDK overrides");
    Check(!query.hasQueryItem("android_id") && !query.hasQueryItem("manifest_version_code") && !query.hasQueryItem("ttnet_version") &&
        !query.hasQueryItem("ssmix") && !query.hasQueryItem("resolution"), "iOS requests exclude Android transport and fingerprint fields");
    const auto camera = mobile_create_form("Own camera", "6", "0", ios, false, 1700000000000);
    QUrlQuery cameraForm; for (const auto &item : camera) cameraForm.addQueryItem(item.first, item.second);
    Check(cameraForm.queryItemValue("live_type_str") == "video_live" && cameraForm.queryItemValue("live_agreement") == "1" && cameraForm.hasQueryItem("expected_start_time"), "iOS camera uses the native LIVE form");
    ios["broadcast_type"] = "screen_record"; ios["orientation"] = "2";
    QUrlQuery gameForm; for (const auto &item : mobile_create_form("Own game", "5", "9", ios, false, 1700000000000)) gameForm.addQueryItem(item.first, item.second);
    Check(gameForm.queryItemValue("screen_shot") == "1" && gameForm.queryItemValue("orientation") == "2" && gameForm.queryItemValue("live_type_str") == "screen_share" && !gameForm.hasQueryItem("live_room_mode"), "iOS gaming excludes Android screen-record room mode");
    Check(lookup_tiktok_dual_access(account).available == false, "Unverified iOS dual layout remains unavailable");
    HostedSigningServiceConfig service; service.api_key = "fixture";
    TikTokRequestSignatureInput request;
    request.mobile = true; request.mobile_implementation = "ios"; request.sdk_context = mobile_header_context(ios);
    request.install_id = "202"; request.device_id = "201"; request.timestamp_seconds = 1700000000;
    FrameSignInput frame; frame.mobile = true; frame.mobile_implementation = "ios"; frame.sdk_context = mobile_frame_context(ios);
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) {
        const auto payload = QJsonDocument::fromJson(body).object();
        Check(payload.value("implementation") == "ios" && payload.value("sdk_context").toObject().value("sdk_version") == "v05.02.09-ov-iOS", "Header and frame requests select native iOS SDK on hosted API");
        if (url.path() == "/signatures") return TikTokHttpFixtureResponse{200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
        Check(url.path() == "/framesign" && payload.value("sdk_context").toObject().value("metadata_field6") == 1, "iOS frame signing uses its own metadata context");
        return TikTokHttpFixtureResponse{200, R"({"signResult":{"frametype":"2","lid":"1877999593","signinfo":"fixture","signvalue":"fixture","signversion":"2.0"}})"};
    };
    Check(RapidApiRequestSigner::fetch(service, request).valid(), "Native iOS request headers parse successfully");
    Check(FrameSignClient::fetch_batch(service, frame, 1700000000).valid(), "Native iOS frame signatures parse successfully");
    int registrations = 0;
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) {
        ++registrations;
        Check(method == "POST" && url.host() == "log-va.tiktokv.com" && url.path() == "/service/2/device_register/", "Automatic iOS registration calls TikTok directly without a signer request");
        Check(QUrlQuery(url).queryItemValue("device_id") == "0" &&
            !QUrlQuery(url).hasQueryItem("webcast_sdk_version") && body.startsWith(QByteArray::fromHex("746305100000")),
            "iOS bootstrap uses zero server identity and its own registration parameters");
        return TikTokHttpFixtureResponse{200, R"({"device_id_str":"301","install_id_str":"302","device_token":"fixture-token"})"};
    };
    auto registering = account;
    registering.device_id.clear(); registering.install_id.clear(); registering.rapidapi_key.clear();
    Check(initialize_tiktok_account(registering).isEmpty() && registering.device_id == "301" && registrations == 1, "Automatic iOS setup issues and stores device IDs without RapidAPI");
    Check(registering.device_profile.value("registration").toObject().value("device_token") == "fixture-token", "iOS device token is retained for subsequent requests");
    const auto saved = registering.device_profile;
    Check(initialize_tiktok_account(registering).isEmpty() && registering.device_profile == saved && registrations == 1, "Saved iOS installation is reused without registering again");
}

void MobileFrameInputFixtures()
{
    HostedSigningServiceConfig service; service.api_key = "fixture";
    FrameSignInput android; android.mobile = true; android.aid = "1233";
    android.uid = "1"; android.device_id = "2"; android.room_id = "3";
    QJsonObject sent;
    const auto payloadOf = [&] {
        const auto value = sent.value("payload");
        return value.isString() ? QJsonDocument::fromJson(value.toString().toUtf8()).object() : value.toObject();
    };
    bool fail = false;
    int calls = 0;
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) {
        ++calls;
        Check(url.path() == "/framesign" || url.path() == "/framesign/batch", "Frame input tests only call existing signing routes");
        sent = QJsonDocument::fromJson(body).object();
        if (fail) return TikTokHttpFixtureResponse{503, "{}"};
        return TikTokHttpFixtureResponse{200, Json({{"signResult", QJsonObject{
            {"frametype", sent.contains("mode") ? QJsonValue(QString::number(sent.value("mode").toInt())) : payloadOf().value("frametype")}, {"lid", "1877999593"},
            {"signinfo", "fixture"}, {"signvalue", "fixture"}, {"signversion", "2.0"}}}})};
    };
    auto batch = FrameSignClient::fetch_batch(service, android, 1700000000, 300, 1, nullptr, 1700000000123);
    auto payload = payloadOf();
    Check(sent.value("payload").toString() == R"({"aid":"1233","uid":"1","did":"2","roomid":"3","timestamp":"1700000000123","index":"1"})" &&
        sent.value("mode").toInt() == 2, "Android sends its exact LinkedHashMap plaintext with a separate mode");
    Check(batch.valid() && payload.value("timestamp") == "1700000000123" && payload.value("index") == "1",
        "Android signs exact Unix milliseconds and initial SDK index 1");
    Check(batch.first_timestamp() == 1700000000, "Mobile cache slots stay in seconds despite Android's signed millisecond field");
    auto copy = android;
    FrameSignClient::fetch_batch(service, copy, 1700000030, 300, 1, nullptr, 1700000030456);
    payload = payloadOf();
    Check(payload.value("timestamp") == "1700000030456" && payload.value("index") == "2", "Copies of a room's signing input share its request counter");
    fail = true;
    Check(!FrameSignClient::fetch_batch(service, android, 1700000060).valid(), "Signer failures remain errors");
    Check(payloadOf().value("index") == "3", "Failed signing attempts consume their mobile index");
    fail = false;
    FrameSignClient::fetch_batch(service, android, 1700000090);
    Check(payloadOf().value("index") == "4", "Retries cannot reuse a previously submitted index");
    FrameSignInput fresh; fresh.mobile = true;
    FrameSignClient::fetch_batch(service, fresh, 1700000000);
    Check(payloadOf().value("index") == "1", "A new room starts with its own SDK counter");
    FrameSignInput ios; ios.mobile = true; ios.mobile_implementation = "ios";
    const QList<QPair<qint64, QString>> cases{{1700000000123, "1700000000"}, {1700000000789, "1700000001"},
        {1700000000500, "1700000000"}, {1700000001500, "1700000002"}};
    int index = 0;
    for (const auto& [ms, expected] : cases) {
        FrameSignClient::fetch_batch(service, ios, ms / 1000, 300, 1, nullptr, ms);
        payload = payloadOf();
        Check(sent.value("implementation") == "ios" && payload.value("timestamp") == expected &&
            payload.value("index") == QString::number(++index), "iOS retains rounded Unix seconds and increments the signed index");
    }
    for (auto input : {android, ios}) {
        const auto counter = input.signed_index->load();
        input.frame_type = "1";
        const auto startup = FrameSignClient::fetch_batch(service, input, 1700000000, 1, 1, nullptr, 1700000000789);
        const auto payload = payloadOf();
        Check(startup.valid() && startup.signatures.first().frame_type == "1", "Startup requests a separate type-1 signature");
        Check(input.signed_index->load() == counter, "Startup never consumes a periodic signed index");
        Check(input.mobile_implementation == "ios" ? payload.value("index") == "0" : !payload.contains("index"),
            "iOS startup uses index zero; Android startup omits the periodic index");
        if (input.mobile_implementation == "ios") {
            const auto raw = sent.value("payload").toString();
            qsizetype at = 0;
            bool ordered = raw.startsWith("{\"index\":\"0\"") && raw.endsWith(",\"frametype\":\"1\"}");
            for (const auto key : {"\"index\":", "\"uid\":", "\"did\":", "\"roomid\":", "\"aid\":", "\"timestamp\":\"1700000001\"", "\"frametype\":"}) {
                const auto next = raw.indexOf(QLatin1String(key), at);
                ordered = ordered && next >= at;
                at = next + 1;
            }
            Check(ordered, "iOS startup signs the NSMutableDictionary's JSON key order");
        }
    }
    FrameSignInput pc; pc.uid = "1"; pc.device_id = "2"; pc.room_id = "3";
    FrameSignClient::fetch_batch(service, pc, 1700000000, 300, 1, nullptr, 1700000000789);
    Check(sent.value("payload").toString() ==
            R"({"aid":"8311","uid":"1","did":"2","roomid":"3","frametype":"2","timestamp":"1700000000"})" &&
        !sent.contains("implementation"), "Desktop signs LIVE Studio's JSON.stringify key order");
    Check(mobile_frame_context({}).value("captured_rule_1008").toBool() &&
        mobile_frame_context({}).value("metadata_field7").toInt() == 3,
        "Android frame metadata defaults to the live registry's successful rule-1008 collection");
    {
        QJsonObject stale{{"frame_sdk", QJsonObject{{"sdk_version", "v05.03.01-ov-android"}, {"rk_k", 0},
            {"metadata_field6", 270088}, {"metadata_field7", 4}, {"captured_rule_1008", false}}}};
        Check(mobile_frame_context(stale).value("metadata_field7").toInt() == 3,
            "A saved copy of the old fixture default is upgraded to the live registry state");
        QJsonObject previous = mobile_frame_context({});
        Check(previous.value("sdk_version").toString() == "v05.03.05-ov-android", "Android frames use 48.2.4's SDK");
        previous["sdk_version"] = "v05.03.01-ov-android";
        Check(mobile_frame_context({{"frame_sdk", previous}}) == mobile_frame_context({}),
            "A saved copy of the 47.1.4 frame context follows the current SDK");
    }
    Check(pc.signed_index->load() == 1, "Desktop signing does not consume a mobile counter");
    {
        bool legacyServer = false;
        tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) {
            ++calls;
            Check(url.path() == "/framesign/batch", "Android ticks use the batch route");
            sent = QJsonDocument::fromJson(body).object();
            QJsonArray items;
            for (int k = 0; k < sent.value("count").toInt(); ++k) {
                const auto ms = sent.value("start_timestamp_ms").toInteger() + k * sent.value("step_ms").toInteger();
                QJsonObject item{{"timestamp", QString::number(ms / 1000)},
                    {"signResult", QJsonObject{{"frametype", "2"}, {"lid", "1"}, {"signinfo", QString::number(k)},
                        {"signvalue", "v"}, {"signversion", "2.0"}}}};
                if (!legacyServer) {
                    item["timestamp_ms"] = QString::number(ms);
                    item["index"] = QString::number(sent.value("start_index").toInteger() + k);
                }
                items.append(item);
            }
            return TikTokHttpFixtureResponse{200, Json({{"success", true}, {"signatures", items}})};
        };
        FrameSignInput ticks; ticks.mobile = true; ticks.aid = "1233"; ticks.uid = "1"; ticks.device_id = "2"; ticks.room_id = "3";
        const auto pre = FrameSignClient::fetch_mobile_ticks(service, ticks, 1700000000789, 30000, 10, 1);
        Check(sent.value("payload").toString() == R"({"aid":"1233","uid":"1","did":"2","roomid":"3"})" &&
            sent.value("mode").toInt() == 2 && sent.value("start_index").toInt() == 1 && sent.value("count").toInt() == 10,
            "Android tick batches send the ordered template, mode and first index");
        Check(pre.valid() && pre.signatures.size() == 10 && pre.first_timestamp() == 1700000000 &&
            pre.last_timestamp() == 1700000270 && pre.signatures.value(1700000030).sign_info == "1",
            "Ten 30-second Android ticks are cached by their Unix second");
        legacyServer = true;
        const auto old = FrameSignClient::fetch_mobile_ticks(service, ticks, 1700000300789, 30000, 10, 11);
        Check(!old.valid() && old.error.contains("Update the signer"),
            "A signer that ignores tick fields is rejected instead of reusing one index");
        SignedSeiSession tickSei({"1233", "1", "2", "3", true});
        tickSei.merge_signatures(pre.signatures);
        QByteArray out; QString err;
        const auto idr = QByteArray::fromHex("00000001658899");
        Check(tickSei.transform_packet(SignedVideoCodec::H264, idr, 0, 720, 1280, 1700000045000, &out, &err) &&
            out.contains("\"signinfo\":\"1\""), "A pre-signed tick is published only once its time is reached");
        legacyServer = false;
        FrameSignInput iosTicks = ticks; iosTicks.mobile_implementation = "ios";
        const auto iosPre = FrameSignClient::fetch_mobile_ticks(service, iosTicks, 1700000000789, 30000, 10, 1);
        Check(iosPre.valid() && iosPre.signatures.size() == 10 && !sent.contains("mode") &&
            sent.value("implementation") == "ios" && sent.value("payload").toString() ==
                R"({"index":"0","uid":"1","did":"2","roomid":"3","aid":"1233","timestamp":"0","frametype":"2"})",
            "iOS batches its ticks with NSJSONSerialization's key order as template");
    }
    const auto before = calls;
    android.signed_index.reset();
    Check(!FrameSignClient::fetch_batch(service, android, 1700000000).valid() && calls == before, "Invalid mobile counter state fails before a signing request");
}

void SigningFixtures()
{
    HostedSigningServiceConfig service;
    service.api_key = "dummy";
    FrameSignInput input{"1233", "1", "2", "3", "2", 0, true, mobile_frame_context({})};
    bool versionTwo = true;
    tiktok_http_fixture = [&](const QByteArray &, const QUrl &url, const TikTokHttpHeaders &, const QByteArray &body) {
        Check(url.path() == "/framesign", "Android uses single frame signer endpoint");
        const auto request = QJsonDocument::fromJson(body).object();
        Check(request.value("implementation") == "mobile" && request.value("sdk_context").toObject().value("metadata_field6") == 270088,
            "Android frame SDK context is transmitted");
        return TikTokHttpFixtureResponse{200, Json({{"signResult", QJsonObject{{"frametype", "2"}, {"lid", "1877999593"},
            {"signinfo", "info"}, {"signvalue", "value"}, {"signversion", versionTwo ? "2.0" : "1.0"}}}})};
    };
    auto batch = FrameSignClient::fetch_batch(service, input, 1700000000);
    Check(batch.valid() && batch.first_timestamp() == 1700000000, "Android signature parsed at requested timestamp");
    SignedSeiSession sei({"1233", "1", "2", "3", true});
    sei.merge_signatures(batch.signatures);
    QByteArray packet, replacement;
    packet = QByteArray::fromHex("00000001658899");
    QString error;
    Check(sei.transform_packet(SignedVideoCodec::H264, packet, 0, 1080, 1920, 1700000000000, &replacement, &error), "Android packet receives SEI");
    Check(replacement.contains("2.0") && replacement.contains("TTLiveSDK_Android") &&
        !replacement.contains("ttls_live_scene") && !replacement.contains("live_sei_mute_mic") &&
        !replacement.contains("live_sei_game_moment") && !replacement.contains("capture_window"),
        "Android SEI uses version 2 and TTLiveSDK_Android without Studio or desktop-only markers");
    Check(replacement.contains("\"source\":\"TTLiveSDK_Android\",\"ts\":1700000000000}"),
        "Android SEI carries the reserved ts as a jsoncpp number on the first keyframe");
    FrameSignResult newer = batch.signatures.first();
    newer.sign_info = "newer-info";
    sei.merge_signatures({{1700000020, newer}});
    Check(sei.transform_packet(SignedVideoCodec::H264, packet, 1000, 1080, 1920, 1700000021000, &replacement, &error) &&
        replacement.contains("newer-info"), "Android SEI covers the value with the newest signature immediately");
    Check(!sei.transform_packet(SignedVideoCodec::H264, packet, 200000, 1080, 1920, 1700000200000, &replacement, &error),
        "Android SEI stops once no signature from the last two periods is available");
    SignedSeiSession iosSei({"1233", "1", "2", "3", true, true});
    iosSei.merge_signatures(batch.signatures);
    Check(iosSei.transform_packet(SignedVideoCodec::H264, packet, 0, 1080, 1920, 1700000000000, &replacement, &error) &&
        replacement.contains("\"source\":\"TTLiveSDK_IOS\",\"sei_index\":0}"), "iOS SEI appends sei_index last");
    Check(iosSei.transform_packet(SignedVideoCodec::H264, packet, 2000, 1080, 1920, 1700000002000, &replacement, &error) &&
        replacement.contains(",\"ts\":1700000002000,\"sei_index\":1}"), "iOS SEI writes ts with %lld before sei_index");
    versionTwo = false;
    Check(!FrameSignClient::fetch_batch(service, input, 1700000000).valid(), "desktop signature rejected for Android");
    Check(!RapidApiRequestSigner::parse_response("{\"message\":\"rate limit\"}", 429).valid(), "rate limit stops request signing");
    Check(!RapidApiRequestSigner::parse_response("{\"x-khronos\":\"1\"}", 200).valid(), "incomplete signatures rejected");
}

void AccountFixtures()
{
    std::atomic_bool cancelled{false};
    OutputTargetConfig config;
    config.connectionMethod = ConnectionMethod::Streamlabs;
    config.streamlabsAccessToken = "dummy-token";
    long status = 200;
    QByteArray response = R"({"user":{"username":"streamlabs_account"},"application_status":{"status":"approved"},"can_be_live":true})";
    int calls = 0;
    tiktok_http_fixture = [&](const QByteArray &method, const QUrl &url, const TikTokHttpHeaders &headers,
                              const QByteArray &body) {
        ++calls;
        Check(method == "GET" && url == QUrl("https://streamlabs.com/api/v5/slobs/tiktok/info") && body.isEmpty(),
            "Streamlabs account lookup only reads the documented info endpoint");
        Check(headers.contains({"Authorization", "Bearer dummy-token"}), "Token sent in Bearer header");
        return TikTokHttpFixtureResponse{status, response};
    };
    Check(LookupAccountInfo(config, cancelled).username == "streamlabs_account", "Streamlabs reads user.username");
    auto account = LookupAccountInfo(config, cancelled);
    Check(account.applicationStatus == "approved" && account.canGoLive == std::optional<bool>(true), "Status and live access read from the info response");
    response = R"({"user":{"username":"streamlabs_account"},"application_status":{"status":"pending"},"can_be_live":false})";
    account = LookupAccountInfo(config, cancelled);
    Check(account.applicationStatus == "pending" && account.canGoLive == std::optional<bool>(false), "Explicit false live access is preserved");
    response = R"({"user":{"username":"streamlabs_account"}})";
    Check(!LookupAccountInfo(config, cancelled).canGoLive.has_value(), "Missing live-access field remains unknown");
    response = R"({"application_status":{"status":"pending"},"can_be_live":false})";
    account = LookupAccountInfo(config, cancelled);
    Check(!account.errorKey && account.username.isEmpty() && account.applicationStatus == "pending" && account.canGoLive == std::optional<bool>(false),
        "Status and live access can be read independently of username availability");
    for (long code : {401, 403, 429, 500, 302}) {
        status = code;
        const auto result = LookupAccountInfo(config, cancelled);
        Check(result.username.isEmpty() && result.errorKey, "HTTP errors cannot display a stale username");
    }
    status = 200;
    for (const QByteArray &invalid : {QByteArray("not-json"), QByteArray("{}"),
            QByteArray(R"({"success":false,"user":{"username":"wrong"}})")}) {
        response = invalid;
        Check(LookupAccountInfo(config, cancelled).errorKey, "Malformed or unsuccessful account responses rejected");
    }
    const auto before = calls;
    cancelled = true;
    LookupAccountInfo(config, cancelled);
    Check(calls == before, "Cancelled lookup never contacts the service");
    cancelled = false;

    QTemporaryDir temp;
    QFile cookies(temp.filePath("cookies.json"));
    Check(cookies.open(QIODevice::WriteOnly), "create account cookie fixture");
    cookies.write(R"([{"domain":".tiktok.com","name":"sessionid","value":"dummy"},
        {"domain":".tiktok.com","name":"store-idc","value":"c-alisg"}])");
    cookies.close();
    config.connectionMethod = ConnectionMethod::TikTokLiveStudio;
    config.cookieFilePath = cookies.fileName().toStdString();
    config.rapidApiKey = "dummy-key";
    for (bool mobile : {false, true}) {
        config.tiktokClient = mobile ? "mobile" : "pc";
        config.tiktokDeviceProfiles = {{"mobile", {{"device_id", "11"}, {"install_id", "12"}}}};
        bool reject = false;
        int accountReads = 0, registrations = 0;
        tiktok_http_fixture = [&](const QByteArray &method, const QUrl &url, const TikTokHttpHeaders &, const QByteArray &body) {
            if (url.path() == "/get_domains/v4/") return TikTokHttpFixtureResponse{200, "{}"};
            if (url.path() == "/webcast/game/basic/region_check/") return TikTokHttpFixtureResponse{200, R"({"status_code":0,"data":{"priority_region":"gb"}})"};
            if (url.path() == "/service/2/device_register/") {
                ++registrations;
                return TikTokHttpFixtureResponse{200, R"({"device_id_str":"11","install_id_str":"12"})"};
            }
            if (url.path() == "/signatures") {
                Check(method == "POST", "Only the signer accepts POST during account lookup");
                const auto request = QJsonDocument::fromJson(body).object();
                Check(request.value("aid").toString() == (mobile ? "1233" : "8311"), "Account signer uses selected client");
                return TikTokHttpFixtureResponse{200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
            }
            if (url.path() == "/webcast/game/basic/create_info/")
                return TikTokHttpFixtureResponse{200, R"({"status_code":0,"data":{"allow_multi_stream":true}})"};
            if (url.path() == (mobile ? "/webcast/anchor_tool/threshold/check/" : "/webcast/anchor_tool/threshold/check"))
                return TikTokHttpFixtureResponse{200, R"({"status_code":0,"data":{"allowed":true,"dual_canvas_used":false}})"};
            ++accountReads;
            Check(url.path() == "/passport/account/info/v2/" && (mobile ? method == "GET" && body.isEmpty()
                : method == "POST" && url.host() == "www.tiktok.com" && body == "aid=8311&language=en&need_group_app_id=1"),
                "Username lookup never registers a device, starts or ends a room");
            const QUrlQuery query(url);
            Check(query.queryItemValue("aid") == (mobile ? "1233" : "8311"), "Selected client reaches account endpoint");
            if (mobile) Check(query.queryItemValue("iid") == "12" && !query.hasQueryItem("webcast_sdk_version"),
                "Mobile Passport uses the saved Android identity without the Webcast field");
            else Check(query.queryItemValue("device_id") == "0" && query.queryItemValue("install_id") == "0" &&
                !query.hasQueryItem("sign") && !query.hasQueryItem("priority_region") &&
                query.allQueryItemValues("webcast_sdk_version") == QStringList{"1424"},
                "Desktop account lookup sends LIVE Studio's common parameters without registering a device");
            return TikTokHttpFixtureResponse{200, reject ? QByteArray(R"({"data":{"error_code":7,"username":"wrong"}})")
                : QByteArray(R"({"data":{"screen_name":"cookie_account"}})")};
        };
        const auto foundAccount = LookupAccountInfo(config, cancelled);
        Check(foundAccount.username == "cookie_account" && foundAccount.canDualLayout == true && accountReads == 1,
            "Cookie account username supports screen_name fallback for both clients");
        reject = true;
        const auto error = LookupAccountInfo(config, cancelled);
        Check(error.username.isEmpty() && error.errorKey, "Rejected cookie session cannot look like a successful identity check");
        if (mobile) {
            reject = false;
            config.tiktokDeviceProfiles = nlohmann::json::object();
            const auto automatic = LookupAccountInfo(config, cancelled);
            Check(automatic.username == "cookie_account" && automatic.canDualLayout == true && registrations == 1 &&
                automatic.deviceProfile["device_id"] == "11" && automatic.deviceProfile.contains("fingerprint"),
                "Account lookup automatically registers missing Android IDs before checking dual access");
            config.tiktokDeviceProfiles["mobile"] = automatic.deviceProfile;
            Check(LookupAccountInfo(config, cancelled).username == "cookie_account" && registrations == 1,
                "Saved account profile avoids repeated Android registrations");
        }
    }
}

void CategoryFixtures()
{
    std::atomic_bool cancelled{false};
    QString sentQuery;
    long status = 200;
    int calls = 0;
    const QString fullName = "A full category name longer than twenty-five characters";
    tiktok_http_fixture = [&](const QByteArray &method, const QUrl &url, const TikTokHttpHeaders &headers, const QByteArray &body) {
        ++calls;
        Check(method == "GET" && url.host() == "streamlabs.com" && url.path() == "/api/v5/slobs/tiktok/info" && body.isEmpty(), "Category search is a read-only info request");
        Check(headers.contains({"Authorization", "Bearer dummy"}), "Category search uses the selected token");
        sentQuery = QUrlQuery(url).queryItemValue("category", QUrl::FullyDecoded);
        Check(sentQuery.toUcs4().size() <= 25, "HTTP category search is limited to 25 Unicode characters");
        return TikTokHttpFixtureResponse{status, Json({{"categories", QJsonArray{
            QJsonObject{{"full_name", fullName}, {"game_mask_id", "chosen-id"}},
            QJsonObject{{"full_name", "malformed-without-id"}}}}})};
    };
    const auto result = SearchStreamlabsCategories("dummy", fullName, cancelled);
    Check(sentQuery == fullName.left(25), "API receives only the original app's first 25 search characters");
    Check(result.categories.size() == 2 && result.categories[0].name == fullName && result.categories[0].id == "chosen-id",
        "Full category names and IDs survive search truncation; malformed rows are skipped");
    Check(result.categories.last().name == "Other" && result.categories.last().id.isEmpty(), "Other matches the original app");
    const QString unicode = QString::fromUtf8("🎮").repeated(30);
    SearchStreamlabsCategories("dummy", unicode, cancelled);
    Check(sentQuery == QString::fromUtf8("🎮").repeated(25), "Unicode characters are never truncated mid-codepoint or mid-UTF-8 byte");
    SearchStreamlabsCategories("dummy", "Music + games & fun", cancelled);
    Check(sentQuery == "Music + games & fun", "Query punctuation is percent-encoded safely");
    status = 429;
    Check(SearchStreamlabsCategories("dummy", "game", cancelled).errorKey, "Category errors are surfaced, not treated as empty success");
    const auto before = calls;
    SearchStreamlabsCategories("dummy", "", cancelled);
    SearchStreamlabsCategories("dummy", "Other", cancelled);
    cancelled = true;
    SearchStreamlabsCategories("dummy", "game", cancelled);
    Check(calls == before, "Empty, Other, and cancelled searches make no API request");
}

void DualFixtures()
{
    TikTokStudioAccountCredentials account;
    account.rapidapi_key = "fixture"; account.device_id = "11"; account.install_id = "12";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
    QJsonValue multi = true, allowed = true, used = false;
    QJsonValue success = 0, thresholdStatus = 0, settingsStatus = 0, accessStatus = 0;
    bool restrictionsEnabled = true, sourceExempt = false;
    int settingsCalls = 0, accessCalls = 0;
    bool existing = false, created = false, lost = false;
    int creates = 0;
    QJsonObject room{{"id_str", "9001"}, {"stream_id_str", "9002"}, {"owner_user_id_str", "9003"},
        {"stream_url", QJsonObject{{"rtmp_push_url", "rtmp://fixture/live/portrait"}}},
        {"multi_stream_url", QJsonObject{{"rtmp_push_url", "rtmp://fixture/live/landscape"}}}};
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
        const auto path = url.path();
        if (path == "/service/settings/v3/") return {200, R"({"data":{"settings":{"live_studio_upgrade_windows":{"enable":true,"version":"1.42.4"}}}})"};
        if (path == "/get_domains/v4/") return {200, "{}"};
        if (path == "/webcast/game/basic/region_check/") return {200, R"({"status_code":0,"data":{"priority_region":"gb"}})"};
        if (path == "/signatures") return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
        if (path == "/webcast/game/basic/create_info/") {
            Check(QUrlQuery(url).queryItemValue("scene") == "1", "Eligibility uses scene=1");
            return {200, Json({{"status_code", success}, {"data", QJsonObject{{"allow_multi_stream", multi}}}})};
        }
        if (path.startsWith("/webcast/anchor_tool/threshold/check"))
            return {200, Json({{"status_code", thresholdStatus}, {"data", QJsonObject{{"allowed", allowed}, {"dual_canvas_used", used}, {"days_to_reach", 3}}}})};
        if (path == "/webcast/game/studio/setting/") {
            ++settingsCalls;
            return {200, Json({{"status_code", settingsStatus}, {"data", QJsonObject{{"sensitive_restricted_config", QJsonObject{{"enable", restrictionsEnabled}}}}}})};
        }
        if (path == "/webcast/game/basic/list_check/") {
            ++accessCalls;
            Check(method == "POST" && QJsonDocument::fromJson(body).object().value("item_name").toArray() == QJsonArray{"source_access_whitelist"},
                "Source exemption lookup posts the Studio JSON item list");
            return {200, Json({{"status_code", accessStatus}, {"data", QJsonObject{{"in_list", QJsonObject{{"source_access_whitelist", sourceExempt}}}}}})};
        }
        if (path == "/webcast/room/continue/") return {200, Json({{"data", (existing || created) ? QJsonObject{{"room", room}} : QJsonObject{}}})};
        if (path == "/webcast/room/create/") {
            ++creates; created = true;
            const QUrlQuery form(QString::fromUtf8(body));
            Check(form.queryItemValue("multi_stream_scene") == "1" && form.queryItemValue("multi_stream_source") == "1" &&
                form.queryItemValue("live_studio") == "1", "Both native clients explicitly request two feeds");
            if (lost) return {0, {}, "lost create reply"};
            return {200, Json({{"data", room}})};
        }
        if (path == "/webcast/room/ping/anchor/" || path == "/webcast/room/anchor_pre_finish/") return {200, "{\"status_code\":0}"};
        throw std::runtime_error("Unexpected dual fixture endpoint");
    };
    Check(check_tiktok_dual_access(account).isEmpty(), "Eligible dual account accepted");
    success = QJsonValue(QJsonValue::Undefined);
    Check(!lookup_tiktok_dual_access(account).available.has_value(), "Missing response success status cannot unlock dual");
    success = 1;
    Check(!lookup_tiktok_dual_access(account).available.has_value(), "Unsuccessful response cannot unlock dual");
    success = 0;
    allowed = false; Check(lookup_tiktok_dual_access(account).available == false && check_tiktok_dual_access(account).contains("25 minutes") &&
        check_tiktok_dual_access(account).contains("48 hours"), "Locked access explains remaining 25-minute sessions and validation delay like the original app");
    restrictionsEnabled = false;
    const auto previousAccessCalls = accessCalls;
    Check(lookup_tiktok_dual_access(account).available == true, "Studio disabling sensitive restrictions removes the threshold lock");
    Check(accessCalls == previousAccessCalls, "Disabled restrictions need no source exemption request");
    multi = false;
    Check(lookup_tiktok_dual_access(account).available == false, "Disabled restrictions cannot override negative scene permission");
    multi = true; restrictionsEnabled = true; sourceExempt = true;
    Check(lookup_tiktok_dual_access(account).available == true, "Source access exemption removes desktop threshold lock");
    accessStatus = 5;
    Check(lookup_tiktok_dual_access(account).available == false, "Failed exemption response cannot grant access");
    restrictionsEnabled = false; settingsStatus = 5;
    Check(lookup_tiktok_dual_access(account).available == false, "Failed settings response cannot disable the lock");
    settingsStatus = 0; accessStatus = 0; sourceExempt = false;
    account.mobile = true;
    const auto previousSettingsCalls = settingsCalls;
    Check(lookup_tiktok_dual_access(account).available == false, "Android does not inherit desktop settings exemptions");
    Check(settingsCalls == previousSettingsCalls, "Android does not request Studio settings");
    account.mobile = false; restrictionsEnabled = true;
    allowed = QJsonValue(QJsonValue::Null);
    Check(lookup_tiktok_dual_access(account).available == true, "Absent desktop threshold flags default to no added lock");
    account.mobile = true;
    Check(lookup_tiktok_dual_access(account).available == false, "Missing Android threshold flag does not unlock dual");
    account.mobile = false; allowed = false; thresholdStatus = 5;
    Check(lookup_tiktok_dual_access(account).available == true, "Failed desktop threshold lookup adds no restriction");
    account.mobile = true;
    Check(!lookup_tiktok_dual_access(account).available.has_value(), "Failed Android threshold lookup stays unknown");
    account.mobile = false; thresholdStatus = 0;
    used = true; Check(check_tiktok_dual_access(account).isEmpty(), "Prior dual access accepted");
    multi = "false"; Check(!check_tiktok_dual_access(account).isEmpty(), "String false never enables dual access");
    multi = "unknown"; Check(check_tiktok_dual_access(account).contains("verify"), "Malformed eligibility stays unknown");
    multi = true; allowed = true; used = false;
    QString error;
    for (bool mobile : {false, true}) for (bool recover : {false, true}) {
        account.mobile = mobile; account.device_profile = {{"broadcast_type", "video"}};
        created = false; lost = recover; creates = 0;
        const auto live = create_tiktok_live(account, "Dual test", "5", "1", false, &error, true);
        Check(error.isEmpty() && live.key == "portrait" && live.dual_key == "landscape" && live.created_by_us && creates == 1,
            "New/recovered desktop/mobile room maps portrait and landscape and tracks ownership");
    }
    existing = true; created = false; creates = 0; account.mobile = false;
    auto live = create_tiktok_live(account, "Dual test", "5", "1", false, &error, true);
    Check(error.isEmpty() && !live.created_by_us && creates == 0, "Resume does not claim creation ownership");
    room.remove("multi_stream_url");
    live = create_tiktok_live(account, "Dual test", "5", "1", false, &error, true);
    Check(!error.isEmpty() && !live.created_by_us && creates == 0, "Existing single room rejected without recreation or ownership");
    room["multi_stream_url"] = room["stream_url"];
    live = create_tiktok_live(account, "Dual test", "5", "1", false, &error, true);
    Check(!error.isEmpty(), "Identical endpoints cannot start dual outputs");
    account.mobile = true; account.device_profile = {{"broadcast_type", "screen_record"}};
    live = create_tiktok_live(account, "Dual test", "5", "1", false, &error, true);
    Check(error.contains("Camera") && creates == 0, "Mobile screen capture rejects dual");
}

void RoutingAndErrorFixtures()
{
    const auto cookie = [](const char* name, const char* value) { return QByteArray(".tiktok.com\tTRUE\t/\tTRUE\t0\t") + name + '\t' + value + '\n'; };
    TikTokStudioAccountCredentials account;
    account.cookie_jar = cookie("store-idc", "alisg") + cookie("store-country-code", "fr");
    Check(tiktok_host_candidates(account, false, {}) == QStringList{"webcast16-normal-c-alisg.tiktokv.com", "webcast16-normal-no1a.tiktokv.eu"}, "Authenticated Singapore IDC wins over French store/priority region");
    account.cookie_jar = cookie("store-idc", "useast8");
    Check(tiktok_authenticated_host(account, true) == "api16-normal-useast8.tiktokv.us", "US IDC gets US domain suffix");
    account.cookie_jar = cookie("store-idc", "no1a");
    Check(tiktok_authenticated_host(account, false) == "webcast16-normal-no1a.tiktokv.eu", "European IDC gets EU domain suffix");
    account.cookie_jar = cookie("store-country-code", "fr");
    Check(tiktok_host_candidates(account, false, {}).last() == "webcast16-normal-no1a.tiktokv.eu", "Missing IDC retains regional fallback last");
    const auto payload = QJsonDocument::fromJson(R"({"data":{"ttnet_dispatch_actions":[
        {"act_priority":20,"param":{"strategy_info":{"webcast-normal.tiktokv.com":"webcast16-normal-no1a.tiktokv.eu"}}},
        {"act_priority":0,"param":{"strategy_info":{"webcast-normal.tiktokv.com":["webcast19.tiktokv.com"]}}},
        {"act_priority":1,"param":{"strategy_info":{"webcast-normal.tiktokv.com":"webcast.tiktokv.com","webcast.tiktokv.com":"webcast16-normal-alisg.tiktokv.com","webcast16-normal.tiktokv.com":"webcast.tiktokv.com","api.tiktokv.com":"api16-normal-alisg.tiktokv.com","log.tiktokv.com":"log16-normal-alisg.tiktokv.com","malicious.tiktokv.com":"https://outside.example/","cycle1.tiktokv.com":"cycle2.tiktokv.com","cycle2.tiktokv.com":"cycle1.tiktokv.com"}}}
    ]}})").object();
    const auto maps = tiktok_dispatch_maps(payload);
    Check(maps.size() == 2 && tiktok_host_candidates(account, false, maps).front() == "webcast16-normal-c-alisg.tiktokv.com", "Dispatch obeys action priority, ignores candidate arrays, follows chains and normalizes aliases");
    Check(tiktok_resolve_host("malicious.tiktokv.com", maps) == "malicious.tiktokv.com" && tiktok_resolve_host("cycle1.tiktokv.com", maps) == "cycle2.tiktokv.com", "Invalid destinations and cyclic dispatch are bounded");
    Check(tiktok_resolve_host("log.tiktokv.com", maps) == "log16-normal-alisg.tiktokv.com", "Desktop device-registration hosts also follow dispatch");
    const auto desktopKey = tiktok_routing_cache_key(account); account.mobile = true;
    Check(tiktok_routing_cache_key(account) != desktopKey, "Android never reuses desktop routing/region cache");
    const auto mobileRegionKey = tiktok_region_cache_key(account);
    account.device_id = "999"; account.install_id = "998";
    Check(tiktok_region_cache_key(account) == mobileRegionKey, "Region survives automatic device registration for the same login");
    account.mobile = false;
    Check(tiktok_region_cache_key(account) != mobileRegionKey, "Desktop and Android have separate region discovery");
    account.mobile = true; account.cookie_jar += cookie("sessionid", "different-login");
    Check(tiktok_region_cache_key(account) != mobileRegionKey, "A new login never reuses another session's region");

    for (bool mobile : {false, true}) {
        account = {}; account.mobile = mobile; account.rapidapi_key = "routing-key";
        account.device_id = "991"; account.install_id = "992";
        account.device_profile = {{"app_version", "47.1.4"}, {"request_params", QJsonObject{{"priority_region", "us"}}}};
        account.cookie_jar = cookie("sessionid", mobile ? "routing-mobile" : "routing-studio") + cookie("store-country-code", "fr");
        int dispatches = 0, regions = 0, creates = 0, continuations = 0;
        bool rejectAccount = false, rejectDual = false, httpFailure = false, wrongHost = false, rejectSigner = false;
        QString signedUrl;
        tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers, const QByteArray& body) -> TikTokHttpFixtureResponse {
            if (url.path() == "/get_domains/v4/") {
                ++dispatches; const QUrlQuery query(url);
                Check(query.queryItemValue("aid") == (mobile ? "1233" : "8311") && query.queryItemValue("device_platform") == (mobile ? "android" : "win"), "TNC gets client-specific app and platform");
                if (mobile) Check(query.queryItemValue("iid") == "992" && query.queryItemValue("version_code") == "480303", "Android dispatch gets its own install identity and version");
                else Check(query.queryItemValue("tnc_src") == "6" && query.queryItemValue("version_code") == "1.42.4", "Desktop dispatch gets LIVE Studio version");
                return {200, Json(payload)};
            }
            if (url.path() == "/signatures") {
                if (rejectSigner) return {403, R"({"message":"Forbidden","data":{"message":"Subscription has expired for this signer"}})"};
                signedUrl = QJsonDocument::fromJson(body).object().value("url").toString();
                return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
            }
            if (mobile) Check(signedUrl == url.toString(QUrl::FullyEncoded), "Android signs the resolved URL actually sent");
            if (url.path() == "/passport/account/info/v2/") {
                if (wrongHost && (url.host() == "api16-normal-c-alisg.tiktokv.com" || url.host() == "www.tiktok.com"))
                    return {421, R"({"message":"Wrong IDC"})"};
                Check(url.host() == (wrongHost ? "api16-normal-no1a.tiktokv.eu" : mobile ? "api16-normal-c-alisg.tiktokv.com" : "www.tiktok.com"), "Account uses dispatch result and can retry wrong-IDC transport failures");
                return {200, rejectAccount ? QByteArray(R"({"data":{"error_code":7,"description":"Cookie login expired"}})") : QByteArray(R"({"data":{"username":"route_account","region":"gb"}})")};
            }
            if (url.host() != "webcast16-normal-c-alisg.tiktokv.com") {
                Check(httpFailure || url.path() == "/webcast/room/continue/", "Only transport failures or continuation probes allow the regional fallback");
                return {503, R"({"message":"Fallback service unavailable"})"};
            }
            const QUrlQuery query(url);
            if (url.path() == "/webcast/game/basic/region_check/") {
                ++regions;
                Check(query.queryItemValue("priority_region") == (mobile ? "us" : ""), "Region bootstrap uses captured Android priority or blank Studio priority, never store country");
                return {200, R"({"status_code":0,"data":{"priority_region":"fr","store_region":"tn"}})"};
            }
            Check(query.queryItemValue("priority_region") == "fr" && std::any_of(headers.begin(), headers.end(), [](const auto& header) { return header.first.compare("X-TT-Store-Region", Qt::CaseInsensitive) == 0 && header.second == "gb"; }), "Discovered priority and account store region stay separate");
            if (url.path() == "/webcast/room/continue/") { ++continuations; return {200, R"({"status_code":0,"data":{}})"}; }
            if (url.path() == "/webcast/room/create/") {
                ++creates; Check(method == "POST", "Room creation uses POST");
                return httpFailure ? TikTokHttpFixtureResponse{403, R"({"message":"Request failed","data":{"prompts":"Account cannot create LIVE here"}})"}
                    : TikTokHttpFixtureResponse{200, R"({"status_code":4003019,"message":"Request failed","data":{"prompts":"LIVE restricted for this account"}})"};
            }
            if (url.path() == "/webcast/game/basic/create_info/" && rejectDual) return {400, R"({"message":"Bad request","data":{"message":"Dual access denied by account policy"}})"};
            throw std::runtime_error("Unexpected routing fixture endpoint");
        };
        QString error;
        Check(lookup_tiktok_username(account, &error) == "route_account" && error.isEmpty(), "Account lookup discovers routing and region");
        Check(dispatches == 1 && regions == 1, "Domain and region discovery cached for one client/session");
        account.device_id = "993"; // Simulate device setup between the account check and Start.
        auto live = create_tiktok_live(account, "fixture", "6", "0", false, &error);
        Check(error.contains("LIVE restricted for this account") && error.contains("4003019") && creates == 1 && continuations == 1 && live.room_id.isEmpty(), "Exact application rejection reaches native stream startup without another create or room cleanup");
        httpFailure = true;
        live = create_tiktok_live(account, "fixture", "6", "0", false, &error);
        Check(error.contains("Account cannot create LIVE here") && error.contains("403"), "Nested rejection is preserved on HTTP failure as well as HTTP 200");
        rejectDual = true;
        Check(lookup_tiktok_dual_access(account).reason.contains("Dual access denied by account policy"), "Eligibility UI keeps specific API failure");
        rejectAccount = true;
        Check(lookup_tiktok_username(account, &error).isEmpty() && error.contains("Cookie login expired"), "Passport nested error detail stays visible");
        rejectAccount = false; wrongHost = true;
        Check(lookup_tiktok_username(account, &error) == "route_account" && error.isEmpty(), "Wrong account-host transport response retries supported fallback");
        Check(dispatches == 2 && regions == 1, "Device changes refresh dispatch but preserve the same login's region context");
        rejectSigner = true;
        Check(lookup_tiktok_username(account, &error).isEmpty() && error.contains("Subscription has expired for this signer"), "Desktop and Android retain signer rejection instead of missing-signature errors");
    }
    const auto signer = RapidApiRequestSigner::parse_response(R"({"message":"Forbidden","data":{"message":"Subscription has expired for this signer"}})", 403);
    Check(signer.error.contains("Subscription has expired for this signer"), "RapidAPI guidance retains the actual service rejection");
    Check(tiktok_api_message({{"message", "Error"}, {"data", QJsonObject{{"status_msg", "Provider-specific reason"}}}}) == "Provider-specific reason", "Alternative native status-message field supported");
}

void StudioWebcastDnsFixtures()
{
    enum class Scenario { Dispatched, DnsFailure, AmbiguousFailure, PinnedDnsFailure };
    const QString europe = "webcast16-normal-no1a.tiktokv.eu";
    const QString unresolvable = "webcast16-normal-us-eastred.tiktokv.eu";
    const QJsonObject room{{"id_str", "9001"}, {"stream_id_str", "9002"}, {"owner_user_id_str", "9003"},
        {"stream_url", QJsonObject{{"rtmp_push_url", "rtmp://ingest.example/live/key"}}}};
    const QByteArray routingJar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-idc\tus-eastred\n"
        ".tiktok.com\tTRUE\t/\tTRUE\t0\ttt-target-idc\teu-ttp2\n"
        ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-country-code\tfr\n";

    TikTokStudioAccountCredentials usAccount;
    usAccount.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-idc\tuseast5\n";
    Check(tiktok_dispatch_endpoints(usAccount).first() == "https://tnc16-normal-useast8.tiktokv.us/get_domains/v4/",
        "Studio uses the US TNC endpoint for a US IDC");
    usAccount.mobile = true;
    Check(tiktok_dispatch_endpoints(usAccount).first() == "https://tnc0-normal-alisg.tiktokv.com/get_domains/v4/",
        "Mobile keeps its own TNC endpoint order");

    for (const auto scenario : {Scenario::Dispatched, Scenario::DnsFailure, Scenario::AmbiguousFailure,
                                Scenario::PinnedDnsFailure}) {
        TikTokStudioAccountCredentials account;
        account.device_id = "7001";
        account.install_id = "7002";
        account.rapidapi_key = "fixture-key";
        account.region_checked = true;
        account.cookie_jar = routingJar + ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\troute-fixture-" +
            QByteArray::number(static_cast<int>(scenario)) + '\n';
        const bool pinned = scenario == Scenario::PinnedDnsFailure;
        if (pinned) account.live_webcast_host = unresolvable;
        const auto mappedHost = scenario == Scenario::Dispatched || pinned ? europe : unresolvable;
        const QJsonObject routes{{"webcast-normal.tiktokv.com", mappedHost}};
        const QJsonArray actions{QJsonObject{{"param", QJsonObject{{"strategy_info", routes}}}}};
        const auto dispatch = Json({{"data", QJsonObject{{"ttnet_dispatch_actions", actions}}}});
        QStringList createHosts, continueHosts;
        int discoveries = 0;
        tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers,
                                  const QByteArray&) -> TikTokHttpFixtureResponse {
            const auto path = url.path();
            if (path == "/get_domains/v4/") {
                ++discoveries;
                Check(url.host() == "tnc16-normal-no1a.tiktokv.eu" && QUrlQuery(url).queryItemValue("region") == "fr",
                    "Studio starts European TNC discovery for an eastred account");
                Check(headers.contains({"Cookie", "store-country-code=fr; store-idc=us-eastred; tt-target-idc=eu-ttp2"}),
                    "TNC receives routing cookies without login credentials");
                return {200, dispatch};
            }
            if (path == "/signatures") return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
            if (path == "/webcast/room/continue/") {
                continueHosts << url.host();
                if (pinned && url.host() == unresolvable) return {0, {}, {}, {}, {}, CURLE_COULDNT_RESOLVE_HOST};
                if (pinned) return {200, Json({{"data", QJsonObject{{"room", room}}}})};
                return {200, R"({"status_code":0,"data":{}})"};
            }
            if (path == "/webcast/room/create/") {
                Check(method == "POST", "Studio room creation uses POST");
                createHosts << url.host();
                if (url.host() == unresolvable) {
                    const auto error = scenario == Scenario::DnsFailure ? CURLE_COULDNT_RESOLVE_HOST : CURLE_OPERATION_TIMEDOUT;
                    return {0, {}, {}, {}, {}, error};
                }
                return {200, Json({{"data", room}})};
            }
            Check(path == "/webcast/room/ping/anchor/" && url.host() == europe,
                "The heartbeat uses the host that returned the room");
            return {200, R"({"status_code":0})"};
        };
        QString error;
        const auto live = create_tiktok_live(account, "Route fixture", "5", "0", false, &error);
        Check(discoveries == 1, "Studio reuses one dispatch result for the account");
        if (scenario == Scenario::AmbiguousFailure) {
            Check(!error.isEmpty() && live.room_id.isEmpty() && createHosts == QStringList{unresolvable} &&
                continueHosts.count(unresolvable) == 2,
                "A timed-out room creation checks for a resulting room without sending a second POST");
        } else {
            Check(error.isEmpty() && live.room_id == "9001" && live.account.live_webcast_host == europe,
                "Studio retains the Webcast host that returned the room");
            if (pinned) {
                Check(createHosts.isEmpty() && continueHosts == QStringList{unresolvable, europe} && !live.created_by_us,
                    "Resume redispatches a stale pinned host and reuses the room");
            } else {
                const auto expected = scenario == Scenario::DnsFailure ? QStringList{unresolvable, europe} : QStringList{europe};
                Check(createHosts == expected && live.created_by_us, "A create uses TTNet and reattempts only a DNS failure");
            }
        }
    }
    tiktok_http_fixture = {};
}

void StreamlabsErrorFixtures()
{
    const auto response = QJsonDocument::fromJson(R"({"message":"An unexpected error occurred when trying to connect to the server","data":{"message":"user already has a live room in TikTok Platform"}})").object();
    Check(StreamlabsApiError(response) == "user already has a live room in TikTok Platform", "Display TikTok rejection instead of generic Streamlabs wrapper");
    Check(StreamlabsApiError({{"data", QJsonObject{{"message", " Another provider rejection "}}}}) == "Another provider rejection", "Detailed messages do not require an outer message");
    for (auto data : {QJsonValue(QJsonObject{{"message", "  "}}), QJsonValue(QJsonObject{{"message", 42}}), QJsonValue("invalid"), QJsonValue(QJsonValue::Null)})
        Check(StreamlabsApiError({{"message", "Token expired"}, {"data", data}}) == "Token expired", "Missing or malformed details preserve the outer API error");
    Check(StreamlabsApiError({{"message", "  "}, {"data", QJsonObject{}}}) == "Unknown error occurred", "An absent API explanation has a nonempty fallback");
}

// Answers the plugin's real libcurl requests on 127.0.0.1 and keeps their header blocks.
class LoopbackServer final {
public:
#ifdef _WIN32
    using Socket = SOCKET;
    static void Close(Socket socket) { closesocket(socket); }
#else
    using Socket = int;
    static void Close(Socket socket) { close(socket); }
#endif
    explicit LoopbackServer(std::function<QByteArray(const QByteArray&)> answer) : answer_(std::move(answer))
    {
#ifdef _WIN32
        WSADATA data; WSAStartup(MAKEWORD(2, 2), &data);
#endif
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        Check(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener_, 8) == 0 &&
            getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == 0, "Loopback server listens");
        port = ntohs(address.sin_port);
        thread_ = std::thread([this] { Serve(); });
    }
    ~LoopbackServer()
    {
        stop_ = true; thread_.join(); Close(listener_);
#ifdef _WIN32
        WSACleanup();
#endif
    }
    QList<QByteArray> Requests() { std::lock_guard lock(mutex_); return requests_; }
    int port = 0;
private:
    void Serve()
    {
        while (!stop_) {
            fd_set ready; FD_ZERO(&ready); FD_SET(listener_, &ready);
            timeval wait{0, 50000};
            if (select(int(listener_) + 1, &ready, nullptr, nullptr, &wait) <= 0) continue;
            const Socket client = accept(listener_, nullptr, nullptr);
            QByteArray input; char buffer[4096]; qsizetype head = -1, expected = 0;
            while (head < 0 || input.size() < expected) {
                const auto count = recv(client, buffer, sizeof(buffer), 0);
                if (count <= 0) break;
                input.append(buffer, count);
                if (head < 0 && (head = input.indexOf("\r\n\r\n")) >= 0) {
                    const auto length = QRegularExpression("\r\ncontent-length: (\\d+)", QRegularExpression::CaseInsensitiveOption)
                        .match(QString::fromLatin1(input.left(head)));
                    expected = head + 4 + length.captured(1).toInt();
                }
            }
            const QByteArray request = input.left(qMax<qsizetype>(head, 0));
            { std::lock_guard lock(mutex_); requests_.append(request); }
            const QByteArray output = "HTTP/1.1 200 OK\r\nConnection: close\r\n" + answer_(request);
            send(client, output.constData(), int(output.size()), 0);
            Close(client);
        }
    }
    std::function<QByteArray(const QByteArray&)> answer_;
    Socket listener_{};
    std::atomic_bool stop_{false};
    std::mutex mutex_;
    QList<QByteArray> requests_;
    std::thread thread_;
};

void CookieHeaderFixtures()
{
    const QByteArray jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\ta\n#HttpOnly_.tiktokv.com\tTRUE\t/\tTRUE\t0\tttreq\tb\n"
        "log.tiktokv.com\tFALSE\t/\tTRUE\t0\thost-only\tc\n.tiktokv.com\tTRUE\t/passport\tTRUE\t0\tscoped\td\n";
    const QByteArray all = tiktok_session_cookie_header(jar);
    Check(tiktok_additional_cookies(all, jar, QUrl("https://log.tiktokv.com/service/2/")) == "scoped=d; sessionid=a",
        "Only cookies libcurl would not send to the host are added");
    Check(tiktok_additional_cookies(all, jar, QUrl("https://api.tiktokv.com/passport/web/")) == "host-only=c; sessionid=a",
        "Host-only and path-scoped cookies follow libcurl's own rules");
    Check(tiktok_additional_cookies(all, jar, QUrl("https://api.tiktokv.eu/passportal")) == all, "Other TikTok domains still get every session cookie");

    // The real libcurl path: imported login cookies are for .tiktok.com, TikTok then sets its own for .tiktokv.com.
    LoopbackServer server([](const QByteArray& request) -> QByteArray {
        QByteArray body = "{}", cookies;
        if (request.contains("/service/2/desktop/device_register/")) {
            body = R"({"device_id_str":"7100000000000000001","install_id_str":"7100000000000000002"})";
            cookies = "Set-Cookie: ttreq=fresh; Domain=.tiktokv.com; Path=/\r\nSet-Cookie: store-idc=alisg; Domain=.tiktokv.com; Path=/\r\n";
        } else if (request.contains("/service/2/app_alert_check/")) body = R"({"message":"success"})";
        return cookies + "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
    });
    tiktok_http_loopback_port = server.port;
    TikTokStudioAccountCredentials account;
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n.tiktok.com\tTRUE\t/\tTRUE\t0\tstore-idc\told\n";
    const auto error = initialize_tiktok_account(account);
    tiktok_http_loopback_port = 0;
    Check(error.isEmpty() && account.device_id == "7100000000000000001" && account.cookie_jar.contains("sessionid\tfixture") &&
        account.cookie_jar.contains("ttreq\tfresh"), "Desktop registration works through libcurl and keeps both cookie sets");
    int registrations = 0, activations = 0;
    for (const auto& request : server.Requests()) {
        QList<QByteArray> headers;
        for (const auto& line : request.split('\n'))
            if (line.toLower().startsWith("cookie:")) headers.append(line.mid(7).trimmed());
        Check(headers.size() <= 1, "A request never carries two Cookie headers");
        auto cookies = headers.isEmpty() ? QList<QByteArray>{} : headers.first().split(';');
        for (auto& cookie : cookies) cookie = cookie.trimmed();
        std::sort(cookies.begin(), cookies.end());
        if (request.contains("/desktop/device_register/")) {
            ++registrations;
            Check(cookies == QList<QByteArray>{"sessionid=fixture", "store-idc=old"}, "Login cookies reach TikTok's API hosts");
        }
        if (request.contains("/app_alert_check/")) {
            ++activations;
            Check(cookies == QList<QByteArray>{"sessionid=fixture", "store-idc=alisg", "ttreq=fresh"},
                "Each cookie is sent once, with the value TikTok set for the host");
        }
    }
    Check(registrations == 1 && activations == 1, "Registration and activation were both observed on the wire");
}

void StudioWireFixtures()
{
    LoopbackServer server([](const QByteArray&) -> QByteArray {
        return "Content-Type: application/json\r\nContent-Length: 17\r\n\r\n{\"status_code\":0}"; });
    TikTokStudioLive live;
    auto& account = live.account;
    account.live_studio_version = "1.42.4"; account.rapidapi_key = "fixture"; account.region_checked = true;
    account.device_id = "7100000000000000001"; account.install_id = "7100000000000000002";
    account.live_webcast_host = "webcast16-normal-c-alisg.tiktokv.com";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n.tiktok.com\tTRUE\t/\tTRUE\t0\tstore-country-code\ttn\n"
        ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-country-code-src\tuid\n";
    live.room_id = "9001"; live.stream_id = "9002";
    QStringList signedQueries;
    qint64 lastCount = 0;
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
        Check(url.path() == "/signatures", "Only the signer uses the fixture transport");
        const auto request = QJsonDocument::fromJson(body).object();
        signedQueries.append(request.value("params").toString());
        const auto count = request.value("request_count").toInteger();
        Check(request.value("app_version") == "1.42.4" && count > 0 && (!lastCount || count == lastCount + 1),
            "Desktop signatures use the app version and count this run's requests");
        lastCount = count;
        return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
    };
    tiktok_http_loopback_port = server.port;
    const auto ended = end_tiktok_live(live);
    TikTokStudioAccountCredentials chat = account;
    FetchTikTokChat(chat, "9001", {}, {});
    QString error;
    lookup_tiktok_username(account, &error);
    tiktok_http_loopback_port = 0;
    tiktok_http_fixture = {};
    auto requests = server.Requests();
    requests.removeIf([](const QByteArray& request) { return request.contains("/get_domains/"); }); // never signed
    Check(ended.isEmpty() && requests.size() >= 4 && signedQueries.size() == requests.size(), "Each request is signed and sent once");
    for (qsizetype index = 0; index < requests.size(); ++index) {
        QMap<QByteArray, QByteArray> headers;
        const auto lines = requests.at(index).split('\n');
        for (qsizetype line = 1; line < lines.size(); ++line) {
            const auto colon = lines.at(line).indexOf(':');
            headers.insert(lines.at(line).left(colon).trimmed().toLower(), lines.at(line).mid(colon + 1).trimmed());
        }
        const auto target = lines.first().split(' ').value(1);
        const auto path = target.left(target.indexOf('?')), query = target.mid(target.indexOf('?') + 1);
        Check(signedQueries.at(index) == QString::fromLatin1(query), "The signature covers the exact query sent");
        const bool chatRequest = path == "/webcast/im/fetch/", login = headers.value("host") == "www.tiktok.com";
        const bool post = lines.first().startsWith("POST");
        Check(!headers.contains("pragma") && !headers.contains("cache-control") && headers.value("accept-encoding") == "gzip, deflate" &&
            headers.value("user-agent").contains("Electron/39.5.1-rc.16 TTElectron/39.5.1-rc.16") &&
            headers.value("x-tt-store-region") == "tn", "Desktop requests carry LIVE Studio's headers");
        Check(headers.contains("content-type") == (post || chatRequest), "Only requests with a body, and chat, name a content type");
        Check(headers.contains("accept-language") == login && headers.contains("sec-fetch-site") == login, "Only the login check goes through Chromium");
        Check(headers.contains("sdk_aid") != chatRequest && headers.contains("webcast-ntp-t0") != chatRequest, "The chat SDK bypasses the app's HTTP client");
        if (login) {
            Check(post && path == "/passport/account/info/v2/" && !headers.contains("x-ss-dp") && !headers.contains("x-tt-trace-id"), "The login check skips TTNet");
        } else {
            const auto trace = QRegularExpression("^00-(([0-9a-f]{8}10[0-9a-f]{6})[0-9a-f]{16})-([0-9a-f]{16})-01$")
                .match(QString::fromLatin1(headers.value("x-tt-trace-id")));
            Check(headers.value("x-ss-dp") == "8311" && headers.value("x-tt-store-region-src") == "uid" && trace.hasMatch() &&
                trace.captured(1).mid(10, 16) == QString::number(7100000000000000001ULL, 16) && trace.captured(1).endsWith("2077") &&
                trace.captured(2) == trace.captured(3), "TTNet's own headers are present and well formed");
        }
        if (!chatRequest) Check(query.startsWith("aid=8311&app_name=tiktok_live_studio&device_id=7100000000000000001&install_id=7100000000000000002&") &&
            query.contains("&browser_version=5.0+(Windows+NT+10.0%3B+Win64%3B+x64)+AppleWebKit%2F537.36+(KHTML,+like+Gecko)+") &&
            !query.contains("priority_region"), "The query is encoded as axios does and leaves out an unknown region");
    }
}

// An Android request as TikTok 48.2.4's network stack (TTNet) sends it, read through real libcurl.
void AndroidWireFixtures()
{
    {
        auto profile = complete_mobile_device_profile({{"device_id", "7100000000000000003"}, {"install_id", "7100000000000000004"}});
        auto fp = profile.value("fingerprint").toObject();
        fp["resolution"] = "2400x1080"; fp["timezone_name"] = "Asia/Kolkata"; fp["region"] = "GB"; fp["model"] = "Pixel 8";
        profile["fingerprint"] = fp;
        const auto activation = prepare_mobile_activation(profile, QJsonObject{{"boot_time", 1798000000}, {"sim_operator", "23415"}},
            1798000123456, "00000000-0000-4000-8000-000000000001", QByteArray(32, 'a'));
        const auto info = activation.query.value(2).second.toLatin1();
        const auto lines = info.split('\n');
        Check(activation.url == "https://log-va.tiktokv.com/service/2/app_alert_check/" &&
            activation.query.value(0) == qMakePair(QStringLiteral("aid"), QStringLiteral("1233")) &&
            activation.query.value(1) == qMakePair(QStringLiteral("device_id"), QStringLiteral("7100000000000000003")) &&
            activation.query.value(2).first == "tt_info" && info.endsWith('\n') && lines.size() >= 3 && lines.last().isEmpty() &&
            std::all_of(lines.begin(), lines.end() - 2, [](const QByteArray &line) { return line.size() == 76; }) &&
            QByteArray::fromBase64(QByteArray(info).replace('\n', ""), QByteArray::Base64UrlEncoding)
                .startsWith(QByteArray::fromHex("746305100000") + QByteArray(32, 'a')),
            "Android activation packs AppLog's query into Android Base64 tt_info");
    }
    {
        // CurlSession decodes Android responses itself: this libcurl knows no Brotli.
        const QByteArray json = QByteArray("{\"status_code\":0,\"data\":{\"note\":\"") + QByteArray("tiktok live ").repeated(40) + "\"}}";
        bool ok = false;
        Check(tiktok_decode_http_content(QByteArray::fromHex("1b03021814a192836c2e555936986dc5f4201e5ee44504871cb09ec31605180ad704183ca8202d609891610a879b52f4b0e13bd259fd4a6efe23955d"), "br", &ok) == json && ok,
            "A Brotli response body is decoded");
        const QByteArray shortJson("{\"status_code\":0}");
        bool gz = false, zl = false, raw = false, plain = false;
        Check(tiktok_decode_http_content(QByteArray::fromHex("1f8b08000000000002ffab562a2e492c292d8e4fce4f4955b232a80500381c7d9411000000"), "gzip", &gz) == shortJson && gz &&
            tiktok_decode_http_content(QByteArray::fromHex("789cab562a2e492c292d8e4fce4f4955b232a805003b2f0645"), "deflate", &zl) == shortJson && zl &&
            tiktok_decode_http_content(QByteArray::fromHex("ab562a2e492c292d8e4fce4f4955b232a80500"), "deflate", &raw) == shortJson && raw &&
            tiktok_decode_http_content(shortJson, {}, &plain) == shortJson && plain, "gzip, deflate and identity bodies are decoded");
        tiktok_decode_http_content("not brotli", "br", &ok);
        Check(!ok, "An undecodable body is reported, not passed on");
    }
    {
        // LIVE Studio's requests accept gzip, and TikTok sends it; OBS's libcurl has no zlib, so the plugin
        // decodes the reply itself (the game list).
        bool askedGzip = true;
        LoopbackServer gzipped([&askedGzip](const QByteArray& head) -> QByteArray {
            if (head.contains("/hashtag/list/"))
                askedGzip = askedGzip && head.toLower().contains("\naccept-encoding: gzip, deflate\r");
            const QByteArray body = QByteArray::fromHex("1f8b08000000000002ff0dc9310a80300c05d0bbfcb9839b90d563888460435b503b24e25072773b3ede80b9f86b7cf6aca025218b0b68a0c8adec52f86ae6a07da06510562458ed1f3ff3a7b7aa668823e2070b4a43f84b000000");
            return "Content-Type: application/json\r\nContent-Encoding: gzip\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body; });
        tiktok_http_loopback_port = gzipped.port;
        QString gameError;
        const auto games = fetch_tiktok_game_tags({}, &gameError);
        tiktok_http_loopback_port = 0;
        Check(gameError.isEmpty() && games.size() == 1 && games.first().name == "Chess" && askedGzip,
            "A gzip reply to a LIVE Studio request is decoded by the plugin");
    }
    // Every reply is Brotli-encoded, as TikTok may send it to an app that accepts br.
    LoopbackServer server([](const QByteArray&) -> QByteArray {
        const QByteArray body = QByteArray::fromHex("1b03021814a192836c2e555936986dc5f4201e5ee44504871cb09ec31605180ad704183ca8202d609891610a879b52f4b0e13bd259fd4a6efe23955d");
        return "Content-Type: application/json\r\nContent-Encoding: br\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body; });
    TikTokStudioLive live;
    auto& account = live.account;
    account.mobile = true; account.rapidapi_key = "fixture"; account.region_checked = true;
    account.device_id = "7100000000000000003"; account.install_id = "7100000000000000004";
    auto profile = complete_mobile_device_profile({{"device_id", account.device_id}, {"install_id", account.install_id}});
    auto fingerprint = profile.value("fingerprint").toObject();
    fingerprint["model"] = "Pixel 8"; fingerprint["resolution"] = "1080*2400";
    profile["fingerprint"] = fingerprint;
    account.device_profile = profile;
    account.live_webcast_host = "webcast16-normal-c-useast2a.tiktokv.com";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n.tiktok.com\tTRUE\t/\tTRUE\t0\tstore-country-code\ttn\n"
        ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-country-code-src\tuid\n";
    live.room_id = "9001"; live.stream_id = "9002";
    QStringList signedQueries;
    QList<QByteArray> signedBodies;
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
        Check(url.path() == "/signatures", "Only the signer uses the fixture transport");
        const auto request = QJsonDocument::fromJson(body).object();
        if (request.contains("sdk_exchange")) return {400, "{}"};
        signedQueries.append(request.value("url").toString().section('?', 1));
        signedBodies.append(QByteArray::fromBase64(request.value("body_base64").toString().toLatin1()));
        return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
    };
    tiktok_http_loopback_port = server.port;
    tiktok_passport_store_token(account.device_id, "fixture", "wire-token");
    end_tiktok_live(live);
    QString error;
    lookup_tiktok_username(account, &error);
    tiktok_passport_reset();
    tiktok_http_loopback_port = 0;
    tiktok_http_fixture = {};
    auto requests = server.Requests();
    requests.removeIf([](const QByteArray& request) { return request.contains("/get_domains/"); }); // never signed
    Check(requests.size() >= 2 && signedQueries.size() == requests.size(), "Each Android request is signed and sent once");
    const QList<QByteArray> order{"x-bd-kmsv", "x-ss-req-ticket", "x-tt-pba-encode", "tt-ticket-guard-public-key", "sdk-version",
        "tt-ticket-guard-iteration-version", "tt-ticket-guard-client-data", "x-tt-token", "tt-ticket-guard-version",
        "passport-sdk-settings", "passport-sdk-sign", "passport-sdk-version", "oec-cs-si-a", "oec-cs-sdk-version", "oec-vc-sdk-version", "x-vc-bdturing-sdk-version", "x-tt-request-tag",
        "content-type", "x-ss-stub", "x-tt-store-region", "x-tt-store-region-src", "rpc-persist-pyxis-policy-v-tnc", "x-ss-dp",
        "x-tt-trace-id", "user-agent", "accept-encoding", "x-argus", "x-gorgon", "x-khronos", "x-ladon"};
    bool posted = false, passport = false;
    for (qsizetype index = 0; index < requests.size(); ++index) {
        const auto lines = requests.at(index).split('\n');   // the server keeps the head only
        const auto body = signedBodies.at(index);
        QMap<QByteArray, QByteArray> headers;
        QList<QByteArray> names;
        for (qsizetype line = 1; line < lines.size(); ++line) {
            const auto colon = lines.at(line).indexOf(':');
            const auto name = lines.at(line).left(colon).trimmed().toLower();
            headers.insert(name, lines.at(line).mid(colon + 1).trimmed());
            if (order.contains(name)) names.append(name);
        }
        const auto target = lines.first().split(' ').value(1);
        const auto query = target.mid(target.indexOf('?') + 1);
        const bool post = lines.first().startsWith("POST");
        posted = posted || post;
        const bool webcast = target.startsWith("/webcast/");
        Check(headers.value("x-tt-token") == "wire-token", "Android requests carry the held passport token");
        if (target.startsWith("/passport/")) {
            passport = true;
            Check(headers.value("passport-sdk-settings") == "x-tt-token" && headers.contains("tt-ticket-guard-public-key") &&
                headers.contains("tt-ticket-guard-client-data") && !headers.contains("referer"),
                "The account SDK's request asks for a token, signs with the ticket guard and sends no Referer");
        }
        Check(signedQueries.at(index) == QString::fromLatin1(query), "The Android signature covers the exact query sent");
        Check(!headers.contains("accept") && !headers.contains("accept-language") && !headers.contains("sdk_aid") &&
            !headers.contains("webcast-ntp-t0"), "Android requests carry no browser or LIVE Studio headers");
        Check(headers.contains("content-type") == post, "Only an Android request with a body names a content type");
        if (post)
            Check(headers.value("x-ss-stub") == QCryptographicHash::hash(body, QCryptographicHash::Md5).toHex().toUpper(),
                "The body hash is written in capitals, as the app does");
        Check(headers.value("x-bd-kmsv") == "0" && headers.value("x-tt-pba-encode") == "4040" && headers.value("sdk-version") == "2" &&
            headers.value("passport-sdk-version") == "1" && headers.value("oec-cs-si-a") == "2" &&
            headers.value("oec-cs-sdk-version") == "v10.03.08-ov-android_V37" && headers.value("oec-vc-sdk-version") == "3.2.4.i18n" &&
            headers.value("x-vc-bdturing-sdk-version") == "2.4.4.i18n" &&
            headers.value("x-tt-request-tag") == "n=0;nr=011;bg=0;rs=112;s=-1;p=0" &&
            headers.value("rpc-persist-pyxis-policy-v-tnc") == "1" && headers.value("x-ss-dp") == "1233" &&
            headers.value("x-tt-store-region") == "tn" && headers.value("x-tt-store-region-src") == "uid" &&
            headers.value("accept-encoding") == "gzip, deflate, br" && QRegularExpression("^[0-9]{13}$").match(
                QString::fromLatin1(headers.value("x-ss-req-ticket"))).hasMatch(), "Android requests carry TTNet's headers");
        const auto trace = QRegularExpression("^00-(([0-9a-f]{8}10[0-9a-f]{6})[0-9a-f]{16})-([0-9a-f]{16})-01$")
            .match(QString::fromLatin1(headers.value("x-tt-trace-id")));
        Check(trace.hasMatch() && trace.captured(1).mid(10, 16) == QString::number(7100000000000000003ULL, 16) &&
            trace.captured(1).endsWith("04d1") && trace.captured(2) == trace.captured(3), "The Android trace ID carries the app's ID");
        QList<QByteArray> expected;
        for (const auto& name : order) if (names.contains(name)) expected.append(name);
        Check(names == expected, "Android headers follow the app's order");
        Check(query.contains("device_type=Pixel%208") && query.contains("resolution=1080*2400"),
            "The query is encoded as Android's Uri.encode does");
        // TikTok 48.3.3: the request's own parameters, then the common ones in the app's order.
        QStringList queryNames;
        for (const auto &part : query.split('&')) queryNames.append(QString::fromLatin1(part.left(part.indexOf('='))));
        const auto common = QStringList{"device_platform", "os", "ssmix", "_rticket", "channel", "aid", "app_name",
            "version_code", "version_name", "manifest_version_code", "update_version_code", "ab_version", "resolution"};
        qsizetype last = -1;
        bool ordered = true;
        for (const auto &name : common) { const qsizetype found = queryNames.indexOf(name); ordered = ordered && found > last; last = found; }
        Check(ordered && !queryNames.contains("ttnet_version") && !queryNames.contains("android_id") &&
            !queryNames.contains("clientudid") && queryNames.contains("timezone_offset"),
            "Android queries carry 48.3.3's common parameters in its order");
        // The LIVE module's network stack adds its own parameters to webcast requests only.
        Check(webcast ? queryNames.endsWith("current_network_quality_info") && queryNames.contains("webcast_locale")
                      : !queryNames.contains("webcast_locale") && !queryNames.contains("webcast_sdk_version") &&
                        !queryNames.contains("current_network_quality_info"),
            "Only webcast requests carry the LIVE module's parameters");
    }
    Check(posted && passport, "An Android POST and an account-SDK request were observed on the wire");
    {
        // A Gecko package from the CDN: TTNet's headers for a host outside the app's cookie hosts.
        LoopbackServer cdn([](const QByteArray&) -> QByteArray { return "Content-Length: 3\r\n\r\nzip"; });
        tiktok_http_loopback_port = cdn.port;
        QString cdnError;
        const QByteArray data = tiktok_cdn_download(account, "https://lf16-gecko-source.tiktokcdn.com/obj/package.zip", &cdnError);
        tiktok_http_loopback_port = 0;
        Check(data == "zip" && cdnError.isEmpty() && cdn.Requests().size() == 1, "The CDN download returns the package");
        QList<QByteArray> cdnNames;
        QMap<QByteArray, QByteArray> cdnHeaders;
        for (const auto& line : cdn.Requests().first().split('\n').mid(1)) {
            const auto colon = line.indexOf(':');
            if (colon <= 0) continue;
            const auto name = line.left(colon).trimmed().toLower();
            cdnNames.append(name);
            cdnHeaders.insert(name, line.mid(colon + 1).trimmed());
        }
        const QList<QByteArray> cdnOrder{"x-bd-kmsv", "x-tt-pba-encode", "oec-cs-si-a", "oec-cs-sdk-version", "oec-vc-sdk-version",
            "x-vc-bdturing-sdk-version", "x-tt-request-tag", "rpc-persist-pyxis-policy-v-tnc", "x-tt-trace-id", "user-agent", "accept-encoding"};
        QList<QByteArray> seen;
        for (const auto& name : cdnNames) if (cdnOrder.contains(name)) seen.append(name);
        Check(seen == cdnOrder && cdnHeaders.value("x-tt-pba-encode") == "4040" &&
            cdnHeaders.value("x-tt-request-tag") == "n=0;nr=011;bg=0;s=-1;p=0" && !cdnHeaders.contains("cookie") &&
            !cdnHeaders.contains("sdk-version") && !cdnHeaders.contains("x-ss-req-ticket") && !cdnHeaders.contains("accept"),
            "The CDN download carries TTNet's headers for other hosts, in its order");
    }
    {
        // The device-guard sign-up: the API's body, gzipped by TTNet, before the account request, which then
        // carries the issued device token.
        tiktok_passport_reset();
        tiktok_passport_set_signups_enabled(true);
        const QByteArray issued = QJsonDocument(QJsonObject{{"device_token", "1|{\"aid\":1233}"}, {"dtoken_sign", "sig"}})
            .toJson(QJsonDocument::Compact).toBase64();
        LoopbackServer guard([issued](const QByteArray& head) -> QByteArray {
            const QByteArray body = head.startsWith("POST /service/2/dsign/")
                ? "{\"message\":\"success\",\"tt-device-guard-server-data\":\"" + issued + "\"}" : QByteArray("{\"status_code\":0,\"data\":{}}");
            return "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body; });
        const QByteArray dsignJson = "{\"device_id\":\"7100000000000000003\",\"device_properties\":{\"re_time\":\"x\"}}";
        QByteArray signedDsignBody;
        tiktok_http_fixture = [&](const QByteArray&, const QUrl&, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
            const auto request = QJsonDocument::fromJson(body).object();
            if (request.value("sdk_exchange").toObject().value("exchange").toString() == "dsign")
                return {200, QJsonDocument(QJsonObject{{"success", true}, {"exchange", "dsign"}, {"body", QString::fromUtf8(dsignJson)}}).toJson()};
            if (request.contains("sdk_exchange")) return {400, "{}"};
            if (request.value("url").toString().contains("/service/2/dsign/"))
                signedDsignBody = QByteArray::fromBase64(request.value("body_base64").toString().toLatin1());
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
        };
        tiktok_http_loopback_port = guard.port;
        QString guardError;
        lookup_tiktok_username(account, &guardError);
        tiktok_http_loopback_port = 0;
        tiktok_http_fixture = {};
        tiktok_passport_set_signups_enabled(false);
        auto heads = guard.Requests();
        heads.removeIf([](const QByteArray& request) { return request.contains("/get_domains/"); });
        Check(heads.size() >= 2 && heads.at(0).startsWith("POST /service/2/dsign/?from=normal&from_error=normal&device_platform=android") &&
            heads.at(1).contains("/passport/account/info/v2/"), "The sign-up goes out first, then the account request");
        QList<QByteArray> dsignNames;
        QMap<QByteArray, QByteArray> dsignHeaders;
        for (const auto& line : heads.at(0).split('\n').mid(1)) {
            const auto colon = line.indexOf(':');
            if (colon <= 0) continue;
            dsignNames.append(line.left(colon).trimmed().toLower());
            dsignHeaders.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
        }
        const QList<QByteArray> lead{"x-tt-request-tag", "tt-ticket-guard-public-key", "x-bd-kmsv", "x-ss-req-ticket",
            "tt-device-guard-iteration-version", "x-tt-pba-encode", "sdk-version", "passport-sdk-version", "oec-cs-si-a",
            "oec-cs-sdk-version", "oec-vc-sdk-version", "x-vc-bdturing-sdk-version", "content-type", "x-ss-stub", "x-bd-content-encoding"};
        QList<QByteArray> seenLead;
        for (const auto& name : dsignNames) if (lead.contains(name)) seenLead.append(name);
        Check(seenLead == lead && dsignHeaders.value("x-tt-request-tag") == "n=1;nr=011;bg=0;rs=112;t=0;s=-1;p=0" &&
            dsignHeaders.value("content-type") == "application/json; charset=utf-8" && dsignHeaders.value("x-bd-content-encoding") == "gzip" &&
            dsignHeaders.value("x-ss-stub") == QCryptographicHash::hash(dsignJson, QCryptographicHash::Md5).toHex().toUpper() &&
            signedDsignBody == dsignJson && dsignHeaders.value("content-length").toInt() != dsignJson.size(),
            "The sign-up carries the app's headers, signed over the JSON and sent gzipped");
        Check(tiktok_passport_device_token(account.device_id) == qMakePair(QByteArray("1|{\"aid\":1233}"), QByteArray("sig")),
            "The issued device token is kept");
        QByteArray accountGuard;
        for (const auto& line : heads.at(1).split('\n'))
            if (line.toLower().startsWith("tt-device-guard-client-data:")) accountGuard = line.mid(line.indexOf(':') + 1).trimmed();
        Check(QJsonDocument::fromJson(QByteArray::fromBase64(accountGuard)).object().value("device_token").toString() == "1|{\"aid\":1233}",
            "The account request carries the device token");
        tiktok_passport_reset();
    }
    {
        // A due token beat is signed in the same signing call as the request it goes out before.
        tiktok_passport_reset();
        tiktok_passport_set_beats_enabled(true);
        LoopbackServer beatServer([](const QByteArray& head) -> QByteArray {
            const QByteArray body = "{\"status_code\":0,\"data\":{}}";
            const QByteArray token = head.startsWith("GET /passport/token/beat/v2/") ? "X-Tt-Token: beat-token\r\n" : "";
            return "Content-Type: application/json\r\n" + token + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body; });
        int single = 0;
        QStringList batched;
        tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
            const auto request = QJsonDocument::fromJson(body).object();
            if (request.contains("sdk_exchange")) return {400, "{}"};
            if (url.path() == "/signatures/batch") {
                QJsonArray out;
                for (const auto& item : request.value("items").toArray()) {
                    batched.append(QUrl(item.toObject().value("url").toString()).path());
                    out.append(QJsonObject{{"id", item.toObject().value("id")}, {"headers", QJsonObject{{"x-khronos", "1"},
                        {"x-ladon", "l"}, {"x-argus", "a"}, {"x-gorgon", "g"}}}});
                }
                return {200, QJsonDocument(QJsonObject{{"success", true}, {"signatures", out}}).toJson()};
            }
            ++single;
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
        };
        tiktok_http_loopback_port = beatServer.port;
        QString beatError;
        lookup_tiktok_username(account, &beatError);
        tiktok_http_loopback_port = 0;
        tiktok_http_fixture = {};
        tiktok_passport_set_beats_enabled(false);
        auto heads = beatServer.Requests();
        heads.removeIf([](const QByteArray& request) { return request.contains("/get_domains/"); });
        Check(batched == QStringList{"/passport/token/beat/v2/", "/passport/account/info/v2/"} && single == 0,
            "The beat and the request after it cost one signing call");
        Check(heads.size() == 2 && heads.at(0).startsWith("GET /passport/token/beat/v2/") &&
            heads.at(1).contains("/passport/account/info/v2/"), "The beat goes out first, then the request");
        Check(tiktok_passport_token(account.device_id, "fixture") == "beat-token", "The beat's token is kept");
        Check(heads.size() == 2 && heads.at(1).toLower().contains("\nx-tt-token: beat-token"),
            "The request signed with the beat carries the token it brought back");
        tiktok_passport_reset();
    }
}

QList<QByteArray> HeaderNames(const TikTokPassportHeaders& headers)
{
    QList<QByteArray> names;
    for (const auto& header : headers) names << header.first;
    return names;
}

QByteArray HeaderValue(const TikTokPassportHeaders& headers, const QByteArray& name)
{
    for (const auto& header : headers) if (header.first == name) return header.second;
    return {};
}

void PassportTokenFixtures()
{
    tiktok_passport_reset();
    const QString device = QStringLiteral("7100000000000000009");
    Check(tiktok_passport_request_headers(device, "s", "https://example.com/webcast/room/create/", 1).isEmpty() &&
        tiktok_passport_request_headers(device, "s", "https://nottiktokv.com/x/", 1).isEmpty(),
        "TokenFactory serves only the app's cookie hosts");
    for (const char* host : {"api16-normal-useast5.tiktokv.us", "tiktokv.com", "www.tiktok.com", "api.ttapis.com"})
        Check(tiktok_passport_request_headers(device, "s", QStringLiteral("https://%1/webcast/room/ping/anchor/").arg(host), 1) ==
            TikTokPassportHeaders{{"sdk-version", "2"}, {"passport-sdk-version", "1"}}, "Without a token only the SDK versions go out");
    const auto beat = tiktok_passport_request_headers(device, "s", "https://api-va.tiktokv.com/passport/token/beat/v2/", 1);
    Check(HeaderNames(beat) == QList<QByteArray>{"tt-ticket-guard-public-key", "sdk-version", "tt-ticket-guard-iteration-version",
        "tt-ticket-guard-version", "passport-sdk-settings", "passport-sdk-sign", "passport-sdk-version",
        "tt-device-guard-iteration-version", "tt-device-guard-client-data"},
        "Passport paths ask for a token with the ticket-guard key, in TTNet's (Java HashMap's) order");
    Check(HeaderValue(beat, "passport-sdk-settings") == "x-tt-token" && HeaderValue(beat, "passport-sdk-sign") == "x-tt-token" &&
        HeaderValue(beat, "tt-ticket-guard-version") == "3" && HeaderValue(beat, "tt-ticket-guard-iteration-version") == "0",
        "The token request carries the app's values");
    const QByteArray point = QByteArray::fromBase64(HeaderValue(beat, "tt-ticket-guard-public-key"));
    Check(point.size() == 65 && point.at(0) == '\x04' && tiktok_passport_public_key(device) == point.toBase64() &&
        tiktok_passport_public_key(QStringLiteral("7100000000000000010")) != point.toBase64(), "Each device keeps one P-256 key");

    tiktok_passport_store_token(device, "session-a", "token-value");
    Check(tiktok_passport_request_headers(device, "session-a", "https://webcast16-normal-useast5.tiktokv.us/webcast/room/ping/anchor/", 1) ==
        TikTokPassportHeaders{{"sdk-version", "2"}, {"X-Tt-Token", "token-value"}, {"passport-sdk-version", "1"}},
        "A held token goes out between the SDK versions");
    const auto create = tiktok_passport_request_headers(device, "session-a",
        "https://webcast16-normal-useast5.tiktokv.us/webcast/room/create/?a=1", 1766600000);
    Check(HeaderNames(create) == QList<QByteArray>{"tt-ticket-guard-public-key", "sdk-version", "tt-ticket-guard-iteration-version",
        "tt-ticket-guard-client-data", "X-Tt-Token", "tt-ticket-guard-version", "passport-sdk-version"},
        "A guarded path carries the ticket guard's client data");
    const QByteArray raw = QByteArray::fromBase64(HeaderValue(create, "tt-ticket-guard-client-data"));
    Check(!raw.contains('='), "Gson writes the signature's Base64 padding as \\u003d");
    Check(raw.startsWith("{\"req_content\":\"ticket,path,timestamp\",\"req_sign\":\"") &&
        raw.endsWith("\",\"timestamp\":1766600000,\"ts_sign\":\"\"}"), "ClientData is written in Gson's field order");
    const QByteArray der = QByteArray::fromBase64(QJsonDocument::fromJson(raw).object().value("req_sign").toString().toLatin1());
    QByteArray rs;
    Check(der.size() > 8 && der.at(0) == '\x30' && der.at(1) == der.size() - 2 && der.at(2) == '\x02', "req_sign is DER");
    for (qsizetype at = 2; at < der.size();) {
        Check(der.at(at) == '\x02', "req_sign holds two integers");
        const QByteArray value = der.mid(at + 2, der.at(at + 1));
        const QByteArray trimmed = value.size() > 32 ? value.right(32) : value;
        rs += QByteArray(32 - trimmed.size(), '\0') + trimmed;
        at += 2 + der.at(at + 1);
    }
    const QByteArray digest = QCryptographicHash::hash("ticket=token-value&path=/webcast/room/create/&timestamp=1766600000",
        QCryptographicHash::Sha256);
    Check(rs.size() == 64 && uECC_verify(reinterpret_cast<const uint8_t*>(point.constData() + 1), reinterpret_cast<const uint8_t*>(digest.constData()),
        32, reinterpret_cast<const uint8_t*>(rs.constData()), uECC_secp256r1()), "The client data is signed with the device key");
    Check(tiktok_passport_token(device, "session-b").isEmpty() &&
        !tiktok_passport_request_headers(device, "session-b", "https://tiktokv.com/webcast/room/create/", 1).contains({"X-Tt-Token", "token-value"}),
        "A token belongs to its login session");
    tiktok_passport_observe(device, "session-a", "https://evil.example/passport/token/beat/v2/", "bad");
    Check(tiktok_passport_token(device, "session-a") == "token-value", "Tokens from other hosts are ignored");
    tiktok_passport_observe(device, "session-a", "https://api16-normal-useast5.tiktokv.us/passport/token/beat/v2/", "renewed");
    Check(tiktok_passport_token(device, "session-a") == "renewed", "A token the app's hosts send replaces the held one");

    // Device guard: its headers follow TokenFactory's on passport paths; before the sign-up the token is empty.
    {
        const auto guardedBeat = tiktok_passport_request_headers(device, "s", "https://api-va.tiktokv.com/passport/token/beat/v2/", 1);
        const auto names = HeaderNames(guardedBeat);
        Check(names.mid(names.size() - 3) == QList<QByteArray>{"passport-sdk-version", "tt-device-guard-iteration-version",
            "tt-device-guard-client-data"} && names.count("tt-ticket-guard-public-key") == 1, "Device guard follows TokenFactory");
        Check(QJsonDocument::fromJson(QByteArray::fromBase64(HeaderValue(guardedBeat, "tt-device-guard-client-data"))).object()
            .value("device_token").toString().isEmpty(), "Before the sign-up the device token is empty, as the app sends it");
        tiktok_passport_store_device_token(device, "1|{\"aid\":1233,\"did\":\"x\"}", "sig/+=");
        const auto withToken = tiktok_passport_request_headers(device, "s", "https://api-va.tiktokv.com/passport/token/beat/v2/", 1);
        const QByteArray guardRaw = QByteArray::fromBase64(HeaderValue(withToken, "tt-device-guard-client-data"));
        Check(guardRaw.startsWith("{\"device_token\":\"1|{\\\"aid\\\":1233,\\\"did\\\":\\\"x\\\"}\",\"timestamp\":") &&
            guardRaw.contains(",\"req_content\":\"device_token,path,timestamp\",\"dtoken_sign\":\"sig\\/+=\",\"dreq_sign\":\""),
            "The client data is the app's org.json object");
        const QJsonObject guardData = QJsonDocument::fromJson(guardRaw).object();
        const QByteArray guardDer = QByteArray::fromBase64(guardData.value("dreq_sign").toString().toLatin1());
        QByteArray guardRs;
        for (qsizetype at = 2; at + 2 <= guardDer.size();) {
            const QByteArray value = guardDer.mid(at + 2, guardDer.at(at + 1));
            const QByteArray trimmed = value.size() > 32 ? value.right(32) : value;
            guardRs += QByteArray(32 - trimmed.size(), '\0') + trimmed;
            at += 2 + guardDer.at(at + 1);
        }
        const QByteArray guardDigest = QCryptographicHash::hash("device_token=" + guardData.value("device_token").toString().toUtf8() +
            "&path=/passport/token/beat/v2/&timestamp=" + QByteArray::number(guardData.value("timestamp").toInteger()), QCryptographicHash::Sha256);
        Check(guardRs.size() == 64 && uECC_verify(reinterpret_cast<const uint8_t*>(point.constData() + 1),
            reinterpret_cast<const uint8_t*>(guardDigest.constData()), 32, reinterpret_cast<const uint8_t*>(guardRs.constData()),
            uECC_secp256r1()), "The device-guard data is signed with the device key");
        Check(HeaderValue(tiktok_passport_request_headers(device, "s", "https://tiktokv.com/passport/popup/configuration/", 1),
            "tt-device-guard-client-data").isEmpty(), "The app's excluded path carries no device guard");
        tiktok_passport_set_signups_enabled(true);
        Check(!tiktok_passport_dsign_due(device), "A device with a token needs no sign-up");
        tiktok_passport_observe(device, "s", "https://api-va.tiktokv.com/passport/token/beat/v2/", {}, "1003");
        Check(tiktok_passport_device_token(device).first.isEmpty() && tiktok_passport_dsign_due(device) &&
            !tiktok_passport_dsign_due(device), "A retry code drops the device token; the next sign-up waits 300 seconds");
        tiktok_passport_set_signups_enabled(false);
    }

    // The beat: at the start of a run, then not again within 10 minutes; first_beat only until the first.
    QTemporaryDir directory;
    tiktok_set_sdk_session_directory(directory.path());
    tiktok_passport_reset();
    tiktok_passport_set_beats_enabled(true);
    const QString key = QString::fromLatin1(tiktok_passport_public_key(device));
    Check(tiktok_passport_beat_due(device, {}).isEmpty(), "No login, no beat");
    Check(tiktok_passport_beat_due(device, "s") == QList<QPair<QString, QString>>{{"scene", "boot"}, {"first_beat", "true"}} &&
        tiktok_passport_beat_due(device, "s").isEmpty(), "The first beat of a run is the boot beat");
    tiktok_passport_beat_done(device, "s", QJsonObject{{"message", "success"}, {"data", QJsonObject{}}});
    tiktok_passport_store_token(device, "s", "kept");
    tiktok_passport_reset();   // a restarted plugin reads the saved state
    Check(tiktok_passport_beat_due(device, "s") == QList<QPair<QString, QString>>{{"scene", "boot"}, {"first_beat", "false"}} &&
        QString::fromLatin1(tiktok_passport_public_key(device)) == key && tiktok_passport_token(device, "s") == "kept",
        "The key, the token and the first beat are kept between runs");
    QFile saved(QDir(directory.path()).filePath("passport_tokens.json"));
    Check(saved.open(QIODevice::ReadOnly) && !saved.readAll().contains("\"s\""), "The session itself is not stored");
    tiktok_passport_beat_done(device, "s", QJsonObject{{"message", "error"}, {"data", QJsonObject{{"name", "session_expired"}}}});
    Check(tiktok_passport_token(device, "s").isEmpty(), "An expired session drops its token");
    tiktok_passport_set_beats_enabled(false);
    tiktok_set_sdk_session_directory({});
    tiktok_passport_reset();
}

// The raw r||s of a DER ECDSA signature (Base64), for uECC_verify.
QByteArray RawSignature(const QByteArray& base64)
{
    const QByteArray der = QByteArray::fromBase64(base64);
    QByteArray rs;
    for (qsizetype at = 2; at + 2 <= der.size();) {
        const QByteArray value = der.mid(at + 2, der.at(at + 1));
        const QByteArray trimmed = value.size() > 32 ? value.right(32) : value;
        rs += QByteArray(32 - trimmed.size(), '\0') + trimmed;
        at += 2 + der.at(at + 1);
    }
    return rs;
}

bool SignedBy(const QByteArray& point, const QByteArray& content, const QByteArray& signatureBase64)
{
    const QByteArray digest = QCryptographicHash::hash(content, QCryptographicHash::Sha256);
    const QByteArray rs = RawSignature(signatureBase64);
    return point.size() == 65 && rs.size() == 64 && uECC_verify(reinterpret_cast<const uint8_t*>(point.constData() + 1),
        reinterpret_cast<const uint8_t*>(digest.constData()), 32, reinterpret_cast<const uint8_t*>(rs.constData()), uECC_secp256r1());
}

// TikTok iOS 46.5.0 (static analysis of MusicallyCore): its token, ticket-guard and device-guard headers, the
// device-guard sign-up and the beat, on the wire.
void IOSPassportFixtures()
{
    QTemporaryDir directory;
    tiktok_set_sdk_session_directory(directory.path());
    tiktok_passport_reset();
    const QString device = "7100000000000000011";
    const QByteArray point = QByteArray::fromBase64(tiktok_passport_public_key(device));
    for (const auto* url : {"https://api16-normal-c-useast2a.tiktokv.com/webcast/room/ping/anchor/", "https://www.tiktok.com/x/"})
        Check(tiktok_passport_ios_request_headers(device, "s", url, 1) ==
            TikTokPassportHeaders{{"sdk-version", "2"}, {"passport-sdk-version", "5.12.1"}}, "iOS token headers go to its token domains");
    for (const auto* url : {"https://webcast16-normal-useast5.tiktokv.us/webcast/room/ping/anchor/", "http://api-va.tiktokv.com/x/"})
        Check(tiktok_passport_ios_request_headers(device, "s", url, 1).isEmpty(), "Not TikTok iOS's token domains, or not HTTPS");
    tiktok_passport_store_token(device, "s", "held");
    const auto info = tiktok_passport_ios_request_headers(device, "s", "https://api-va.tiktokv.com/passport/account/info/v2/", 1766600000);
    Check(HeaderValue(info, "x-Tt-Token") == "held" && HeaderValue(info, "X-Tt-Token").isEmpty() &&
        HeaderValue(info, "passport-sdk-settings") == "x-tt-token" && HeaderValue(info, "passport-sdk-sign") == "x-tt-token" &&
        HeaderValue(info, "tt-ticket-guard-version") == "3" && HeaderValue(info, "tt-ticket-guard-iteration-version") == "1" &&
        HeaderValue(info, "tt-device-guard-iteration-version") == "1" && HeaderNames(info).count("tt-ticket-guard-public-key") == 1,
        "iOS passport requests carry its token, ticket-guard and device-guard headers");
    const QByteArray raw = QByteArray::fromBase64(HeaderValue(info, "tt-ticket-guard-client-data"));
    Check(raw.startsWith("{\"timestamp\":1766600000,\"req_content\":\"ticket,path,timestamp\",\"req_sign\":\"") &&
        !raw.contains("ts_sign"), "iOS client data has no ts_sign without one");
    Check(SignedBy(point, "ticket=held&path=/passport/account/info/v2/&timestamp=1766600000",
        QJsonDocument::fromJson(raw).object().value("req_sign").toString().toLatin1()), "The iOS ticket is the token the request carries");
    const QByteArray guardRaw = QByteArray::fromBase64(HeaderValue(info, "tt-device-guard-client-data"));
    const QJsonObject guard = QJsonDocument::fromJson(guardRaw).object();
    Check(!guard.contains("device_token") && !guard.contains("dtoken_sign") && guard.contains("dreq_sign") &&
        SignedBy(point, "device_token=&path=/passport/account/info/v2/&timestamp=" + QByteArray::number(guard.value("timestamp").toInteger()),
            guard.value("dreq_sign").toString().toLatin1()), "Without a device token its keys are left out");
    const auto create = tiktok_passport_ios_request_headers(device, "s", "https://x.tiktokv.us/webcast/room/create/", 1);
    Check(HeaderNames(create) == QList<QByteArray>{"tt-ticket-guard-iteration-version", "tt-ticket-guard-version",
        "tt-ticket-guard-public-key", "tt-ticket-guard-client-data"}, "A LIVE path gets the use-ticket headers on any host");
    Check(!HeaderValue(tiktok_passport_ios_request_headers(device, "s", "https://x.tiktokv.us/aweme/v1/aweme/stats/", 1),
        "tt-device-guard-client-data").isEmpty(), "The stats path carries the device guard");
    tiktok_passport_set_beats_enabled(true);
    Check(tiktok_passport_beat_due(device, "s", true) == QList<QPair<QString, QString>>{{"scene", "boot"}, {"first_beat", "1"}},
        "iOS writes first_beat as a number");
    tiktok_passport_set_beats_enabled(false);
    tiktok_passport_store_device_token(device, "t", "sig");
    tiktok_passport_observe(device, "s", "https://api-va.tiktokv.com/passport/x/", {}, "1005", true);
    Check(!tiktok_passport_device_token(device).first.isEmpty(), "1005 is not an iOS retry code");
    tiktok_passport_observe(device, "s", "https://api-va.tiktokv.com/passport/x/", {}, "1202", true);
    Check(tiktok_passport_device_token(device).first.isEmpty(), "An iOS retry code drops the device token");

    // The sign-up request.
    auto profile = complete_mobile_device_profile(QJsonObject{{"mobile_platform", "iphone"}, {"device_id", device},
        {"install_id", "7100000000000000012"}});
    const QJsonObject values = tiktok_passport_ios_device_values(device, "iPhone15,4");
    Check(values.value("generated").toBool() && tiktok_passport_ios_device_values(device, "iPhone15,4") == values,
        "The generated device values are kept per device");
    const auto dsign = prepare_ios_dsign(profile, values);
    const QJsonObject body = QJsonDocument::fromJson(dsign.json).object();
    const auto sha = [](const QByteArray& text) { return QString::fromLatin1(QCryptographicHash::hash(text, QCryptographicHash::Sha256).toHex()); };
    Check(dsign.json.startsWith("{\"device_id\":\"" + device.toUtf8() + "\",\"install_id\":\"7100000000000000012\",\"aid\":1233,"
        "\"app_version\":\"46.5.0\",\"os\":\"iOS\",\"model\":") && body.value("properties_version") == "ios-1.0" &&
        body.value("device_properties").toObject().value("memory_size") == sha(QByteArray::number(values.value("memory_size").toInteger())) &&
        body.value("device_properties").toObject().value("device_model") == sha(body.value("model").toString().toUtf8()) &&
        body.value("device_properties").toObject().size() == 5 && body.contains("clientudid"), "The sign-up body is TTInstall's");
    Check(dsign.query == QList<QPair<QString, QString>>{{"tt_data", "a"}, {"from", "normal"}} &&
        prepare_ios_dsign(profile, values, "zti_server_err", 1202).query.value(2) == QPair<QString, QString>{"from_error", "1202"} &&
        !dsign.body.startsWith("\x1f\x8b"), "The sign-up query and its wrapped body");

    // On the wire: an iOS account lookup signs up, beats (signed with the lookup) and then carries the tokens.
    tiktok_passport_reset();
    tiktok_passport_set_signups_enabled(true);
    tiktok_passport_set_beats_enabled(true);
    const QByteArray issued = QJsonDocument(QJsonObject{{"device_token", "1|{\"did\":\"" + device + "\"}"}, {"dtoken_sign", "sig"}})
        .toJson(QJsonDocument::Compact).toBase64();
    LoopbackServer server([issued, device](const QByteArray& head) -> QByteArray {
        QByteArray extra;
        if (head.startsWith("POST /service/2/dsign/")) extra = "tt-device-guard-server-data: " + issued + "\r\n";
        if (head.startsWith("GET /passport/token/beat/v2/")) extra = "x-Tt-Token: beat-token\r\n";
        QByteArray body = "{\"status_code\":0,\"message\":\"success\",\"data\":{}}";
        if (head.startsWith("POST /service/2/device_register/"))
            body = "{\"device_id_str\":\"" + device.toUtf8() + "\",\"install_id_str\":\"7100000000000000013\"}";   // a new install
        if (head.startsWith("GET /service/2/app_alert_check/")) body = "{\"message\":\"success\",\"data\":{\"is_activated\":1}}";
        return "Content-Type: application/json\r\n" + extra + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body; });
    QStringList implementations;
    int batches = 0;
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
        const auto request = QJsonDocument::fromJson(body).object();
        if (request.contains("sdk_exchange")) return {400, "{}"};
        const QJsonObject ok{{"x-khronos", "1"}, {"x-ladon", "l"}, {"x-argus", "a"}, {"x-gorgon", "g"}};
        if (url.path() == "/signatures/batch") {
            ++batches;
            QJsonArray out;
            for (const auto& item : request.value("items").toArray()) {
                implementations.append(item.toObject().value("implementation").toString());
                out.append(QJsonObject{{"id", item.toObject().value("id")}, {"headers", ok}});
            }
            return {200, QJsonDocument(QJsonObject{{"success", true}, {"signatures", out}}).toJson()};
        }
        implementations.append(request.value("implementation").toString());
        return {200, QJsonDocument(ok).toJson()};
    };
    TikTokStudioAccountCredentials account;
    account.mobile = true; account.rapidapi_key = "fixture"; account.region_checked = true;
    account.device_id = device; account.install_id = "7100000000000000012";
    account.device_profile = profile;
    account.live_webcast_host = "webcast16-normal-c-useast2a.tiktokv.com";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
    tiktok_http_loopback_port = server.port;
    QString error;
    lookup_tiktok_username(account, &error);
    tiktok_http_loopback_port = 0;
    tiktok_http_fixture = {};
    tiktok_passport_set_signups_enabled(false);
    tiktok_passport_set_beats_enabled(false);
    auto heads = server.Requests();
    Check(std::count_if(heads.begin(), heads.end(), [](const QByteArray& request) { return request.contains("/get_domains/"); }) == 1,
        "TNC's answer without dispatch rules is kept: one request for all of the run's host lookups");
    heads.removeIf([](const QByteArray& request) { return request.contains("/get_domains/"); });
    // Each launch: device registration, the sign-up after it, the activation; then the beat and the request.
    Check(heads.size() == 5 && heads.at(0).startsWith("POST /service/2/device_register/") &&
        heads.at(1).startsWith("POST /service/2/dsign/?tt_data=a&from=normal&") &&
        heads.at(2).startsWith("GET /service/2/app_alert_check/?iid=7100000000000000013&channel=App%20Store&app_name=musical_ly&aid=1233&") &&
        heads.at(2).contains("&is_upgrade_user=0&is_activated=0 ") && !heads.at(2).contains("os_api=") &&
        heads.at(3).startsWith("GET /passport/token/beat/v2/") && heads.at(3).contains("first_beat=1") &&
        heads.at(4).contains("/passport/account/info/v2/"), "iOS: launch requests, then the beat, then the request");
    Check(tiktok_passport_ios_activated(device, "46.5.0", "App Store"), "The activation is kept for this version and channel");
    Check(tiktok_passport_ios_install_id(device) == "7100000000000000013" &&
        heads.at(4).contains("&iid=7100000000000000013&"), "The install ID the registration returns is adopted and kept");
    heads.removeAt(2);
    heads.removeAt(0);
    Check(batches == 1 && implementations.size() == 4 && implementations.count("ios") == 4,
        "The iOS beat and the request it goes out before cost one signing call"); 
    Check(tiktok_passport_device_token(device).first == "1|{\"did\":\"" + device.toUtf8() + "\"}" &&
        tiktok_passport_token(device, "fixture") == "beat-token", "The device token and the beat's token are kept");
    const auto headerMap = [](const QByteArray& head) {
        QMap<QByteArray, QByteArray> map;
        for (const auto& line : head.split('\n').mid(1)) {
            const auto colon = line.indexOf(':');
            if (colon > 0) map.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
        }
        return map;
    };
    const auto signup = headerMap(heads.at(0));
    Check(signup.value("content-type") == "application/octet-stream;tt-data=a" && signup.value("aid") == "1233" &&
        signup.value("tt-device-guard-iteration-version") == "1" && signup.value("x-tt-request-tag") == "t=0;n=0",
        "The sign-up carries TTInstall's headers");
    for (const auto& head : heads) {
        const auto map = headerMap(head);
        Check(!map.contains("sdk_aid") && !map.contains("x-ss-dp") && !map.contains("accept") || head.startsWith("POST /service/2/dsign/"),
            "iOS requests carry no Studio or Android headers");
        Check(map.value("user-agent").startsWith("TikTok 46.5.0 rv:465010 (iPhone; iOS ") && map.value("user-agent").endsWith(") Cronet") &&
            QRegularExpression("^00-[0-9a-f]{32}-[0-9a-f]{16}-01$").match(QString::fromLatin1(map.value("x-tt-trace-id"))).hasMatch() &&
            map.value("sdk-version") == "2" && map.value("passport-sdk-version") == "5.12.1", "iOS requests carry TTNet's User-Agent and trace");
    }
    const auto lookup = headerMap(heads.at(2));
    Check(lookup.value("x-tt-token") == "beat-token" && lookup.contains("tt-ticket-guard-client-data") &&
        QJsonDocument::fromJson(QByteArray::fromBase64(lookup.value("tt-device-guard-client-data"))).object()
            .value("device_token").toString().contains(device), "The request after the beat carries both tokens");
    {
        // The LIVE: pings every 15 s with the iOS form and a protobuf reply, stream_status as a POST, one finish.
        const QByteArray reply = QByteArray::fromHex("0a0808002880bcc0e406") + QByteArray::fromHex("12040a020800");   // {1:{1:0,5:now}, 2:{1:{1:0}}}
        LoopbackServer liveServer([reply](const QByteArray&) -> QByteArray {
            return "Content-Type: application/x-protobuf\r\nContent-Length: " + QByteArray::number(reply.size()) + "\r\n\r\n" + reply; });
        QList<QByteArray> bodies;
        tiktok_http_fixture = [&](const QByteArray&, const QUrl&, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
            const auto request = QJsonDocument::fromJson(body).object();
            if (request.contains("sdk_exchange")) return {400, "{}"};
            bodies.append(QByteArray::fromBase64(request.value("body_base64").toString().toLatin1()));
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
        };
        TikTokStudioLive live;
        live.account = account;
        live.room_id = "9001"; live.stream_id = "9002";
        tiktok_http_loopback_port = liveServer.port;
        const QString pingError = ping_tiktok_live(live, 2);
        const QString endError = end_tiktok_live(live);
        tiktok_http_loopback_port = 0;
        tiktok_http_fixture = {};
        auto liveHeads = liveServer.Requests();
        liveHeads.removeIf([](const QByteArray& request) { return request.contains("/get_domains/"); });
        Check(pingError.isEmpty() && endError.isEmpty(), "The iOS ping reads TikTok's protobuf reply");
        Check(liveHeads.size() == 4 && liveHeads.at(0).startsWith("POST /webcast/room/ping/anchor/?") &&
            liveHeads.at(0).toLower().contains("\nresponse-format: protobuf\r") && liveHeads.at(0).contains("effect_sdk_version=22.0.0") &&
            liveHeads.at(1).startsWith("POST /webcast/room/stream_status/?") && liveHeads.at(2).startsWith("POST /webcast/room/ping/anchor/?") &&
            liveHeads.at(3).startsWith("POST /webcast/room/stream_status/?"), "iOS: ping, stream_status 1, one finish ping, stream_status 3");
        Check(bodies.size() == 4 &&
            QRegularExpression("^request_time_ms=1[0-9]{12}(\\.[0-9]+)?&room_id=9001&status=2&stream_id=9002$").match(QString::fromLatin1(bodies.at(0))).hasMatch() &&
            QRegularExpression("^room_id=9001&status=1&stream_id=9002&timestamp=1[0-9]{12}$").match(QString::fromLatin1(bodies.at(1))).hasMatch() &&
            QRegularExpression("^reason_no=1&request_time_ms=[0-9.]+&room_id=9001&status=4&stream_id=9002$").match(QString::fromLatin1(bodies.at(2))).hasMatch() &&
            bodies.at(3).contains("status=3&"), "The iOS LIVE forms are sorted, as the app sends them");
    }
    tiktok_set_sdk_session_directory({});
    tiktok_passport_reset();
}

void DesktopRegistrationFixtures()
{
    for (const bool activated : {true, false}) {
        QStringList paths;
        QString pcUuid, pcSerial;
        tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers, const QByteArray& body) -> TikTokHttpFixtureResponse {
            if (url.path() == "/service/settings/v3/") return {200, R"({"data":{"settings":{"live_studio_upgrade_windows":{"enable":true,"version":"1.42.4"}}}})"};
            if (url.path() == "/get_domains/v4/") return {200, "{}"};
            Check(method == "POST" && url.host() == "log.tiktokv.com", "Desktop registration posts to the log host");
            paths.append(url.path());
            const QString query = url.query(QUrl::FullyEncoded);
            const QUrlQuery items(url);
            const auto version = items.queryItemValue("version_code");
            const bool stubbed = std::any_of(headers.begin(), headers.end(), [&](const auto& header) {
                return header.first == "X-SS-Stub" && header.second == QCryptographicHash::hash(body, QCryptographicHash::Md5).toHex(); });
            Check(stubbed, "Desktop registration requests carry the body hash");
            const QString common = "&aid=8311&app_name=tiktok_live_studio&device_id=0&install_id=0&channel=studio&version_code=" + version +
                "&device_platform=windows&timezone_name=";
            Check(query.contains(common) && query.contains("&browser_version=5.0+(Windows+NT+10.0%3B+Win64%3B+x64)+AppleWebKit%2F537.36+(KHTML,+like+Gecko)+"),
                "The HTTP client's common parameters follow, encoded as axios does");
            if (paths.size() == 1) {
                Check(url.path() == "/service/2/desktop/device_register/", "Registration comes first");
                pcUuid = query.section("&pc_uuid=", 1).section('&', 0, 0);
                pcSerial = query.section("&pc_serial=", 1).section('&', 0, 0);
                Check(QRegularExpression("^[0-9a-f-]{36}(gigabyte%20technology%20co.,%20ltd\\.b[45]50m?%20aorus%20elite(%20v2)?|micro-star%20international%20co.,%20ltd\\.ms-7c(56|91|95))GMT[+-][0-9]{4}([0-9a-f]{2}:){5}[0-9a-f]{2}$").match(pcUuid).hasMatch(),
                    "pc_uuid joins the UUID, maker, model, offset and MAC, with only spaces escaped");
                Check(QRegularExpression("^aid=8311&channel=studio&os=Windows&os_version=10\\.0\\.(19045|22621|22631)&device_type=windows&device_platform=windows&version_code=").match(query).hasMatch() &&
                    QRegularExpression("&pc_serial=0025_38[0-9a-f]{2}_[0-9a-f]{4}_[0-9a-f]{4}\\.&aid=8311&").match(query).hasMatch() && !query.contains("fake"), "Registration sends LIVE Studio's own parameters first");
                return {200, R"({"device_id":7100000000000000001,"device_id_str":"7100000000000000001","install_id":7100000000000000002})"};
            }
            Check(url.path() == "/service/2/app_alert_check/" && body == "{}", "The new installation is activated once");
            Check(query.startsWith("aid=8311&app_name=tiktok_live_studio&channel=studio&device_id=7100000000000000001&iid=7100000000000000002&os=Windows"
                "&device_platform=windows&version_code=" + version + "&pc_uuid=" + pcUuid + "&pc_serial=" + pcSerial + "&aid=8311&"), "Activation names the issued IDs");
            return activated ? TikTokHttpFixtureResponse{200, R"({"message":"success"})"} : TikTokHttpFixtureResponse{0, {}, "offline"};
        };
        TikTokStudioAccountCredentials account;
        account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
        Check(initialize_tiktok_account(account).isEmpty() && account.device_id == "7100000000000000001" &&
            account.install_id == "7100000000000000002" && paths.size() == 2, "Issued desktop IDs are kept whether or not activation succeeds");
        Check(initialize_tiktok_account(account).isEmpty() && paths.size() == 2, "A registered desktop device is not registered again");
    }
    tiktok_http_fixture = {};
}

void LoginFixtures()
{
    TikTokStudioAccountCredentials account;
    account.device_id = "101"; account.install_id = "102"; account.rapidapi_key = "fixture";
    int requests = 0, qrRequests = 0;
    QString secret;
    QString mode = "new";
    const QByteArray goodCookie = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tqr-good-session\n";
    const QByteArray wrongCookie = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tqr-wrong-session\n";
    const QString qrUrl = "https://www.tiktok.com/login?next_url=" + QString::fromUtf8(QUrl::toPercentEncoding("https://www.tiktok.com/confirm?token=fixture"));
    const auto bound = bind_tiktok_qr_client_secret(qrUrl, "TEST1234");
    const QUrl next(QUrlQuery(QUrl(bound)).queryItemValue("next_url", QUrl::FullyDecoded));
    Check(QUrlQuery(next).queryItemValue("client_secret") == "TEST1234" && QUrlQuery(next).queryItemValue("token") == "fixture", "QR binding preserves nested query and injects this login's secret");
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray&) -> TikTokHttpFixtureResponse {
        ++requests;
        if (url.path() == "/get_domains/v4/") return {200, R"({"data":{"ttnet_dispatch_actions":[{"param":{"strategy_info":{"api.tiktokv.com":"api16-normal-c-alisg.tiktokv.com"}}}]}})"};
        if (url.path() == "/signatures") return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
        const QUrlQuery query(url);
        Check(query.queryItemValue("aid") == "8311" && !query.queryItemValue("sign").isEmpty(), "QR uses signed LIVE Studio passport parameters");
        if (url.path() == "/passport/web/get_qrcode/") {
            ++qrRequests;
            if (mode == "rejected") return {200, R"({"data":{"error_code":7,"description":"QR login is unavailable for this account"}})"};
            return {200, Json({{"data", QJsonObject{{"token", "qr-token"}, {"qrcode_index_url", qrUrl}}}})};
        }
        Check(url.path() == "/passport/web/check_qrconnect/" && query.queryItemValue("token") == "qr-token", "QR poll uses the returned token and never starts a LIVE");
        if (mode == "confirmed" || mode == "wrong-secret" || mode == "no-cookies") {
            const bool correct = url.host() == "api16-normal-no1a.tiktokv.eu" && mode != "wrong-secret";
            return {200, Json({{"data", QJsonObject{{"status", "confirmed"}, {"client_secret", correct ? secret : "wrong"}, {"username", "qr_fixture"}}}}), {},
                mode == "no-cookies" && correct ? QByteArray() : correct ? goodCookie : wrongCookie};
        }
        return {200, Json({{"data", QJsonObject{{"status", mode}, {"client_secret", secret}}}})};
    };
    auto login = begin_tiktok_qr_login(account);
    secret = login.client_secret;
    Check(login.error.isEmpty() && secret.size() == 8 && !QImage::fromData(login.png, "PNG").isNull(), "Native QR login returns a locally rendered readable QR image");
    Check(poll_tiktok_qr_login(login).state == TikTokQrState::Waiting, "Unscanned QR stays pending");
    mode = "scanned";
    Check(poll_tiktok_qr_login(login).state == TikTokQrState::Scanned, "Scanned QR waits for phone confirmation");
    mode = "expired";
    Check(poll_tiktok_qr_login(login).state == TikTokQrState::Expired, "Expired QR requires regeneration");
    mode = "wrong-secret";
    auto wrong = poll_tiktok_qr_login(login);
    Check(wrong.state != TikTokQrState::Confirmed && wrong.account.cookie_jar.isEmpty(), "Wrong-secret confirmations never import cookies");
    mode = "no-cookies";
    Check(poll_tiktok_qr_login(login).error.contains("did not return login cookies"), "Other IDC cookies cannot satisfy a cookie-less confirmation");
    mode = "confirmed";
    auto confirmed = poll_tiktok_qr_login(login);
    Check(confirmed.error.isEmpty() && confirmed.state == TikTokQrState::Confirmed && confirmed.host == "api16-normal-no1a.tiktokv.eu" &&
        confirmed.account.cookie_jar.contains("qr-good-session") && !confirmed.account.cookie_jar.contains("qr-wrong-session"), "Only matching confirmed IDC exports its session");
    QTemporaryDir directory;
    QString error;
    const auto file = save_tiktok_login_cookies(confirmed.account.cookie_jar, directory.path(), &error, confirmed.account.username);
    Check(!file.isEmpty() && error.isEmpty() && read_tiktok_cookie_file(file, &error).contains("qr-good-session"), "QR cookies round-trip into normal desktop/mobile inputs");
    Check(QFileInfo(file).fileName() == "cookies_qr_fixture.json", "Cookie export uses the account username and JSON extension");
    QFile exported(file); Check(exported.open(QIODevice::ReadOnly), "Read exported cookie JSON");
    const auto originalBytes = exported.readAll(); exported.close();
    Check(QJsonDocument::fromJson(originalBytes).isArray(), "JSON extension contains a browser-compatible cookie array");
    const auto second = save_tiktok_login_cookies(confirmed.account.cookie_jar, directory.path(), &error, confirmed.account.username);
    Check(second != file && QFile::exists(file) && QFileInfo(second).fileName().startsWith("cookies_qr_fixture_"),
        "Repeated logins add a suffix without overwriting the existing username file");
    Check(exported.open(QIODevice::ReadOnly) && exported.readAll() == originalBytes, "Repeated login preserves original cookie contents"); exported.close();
    const auto unsafeName = save_tiktok_login_cookies(confirmed.account.cookie_jar, directory.path(), &error, "@../outside\\file:name");
    Check(!unsafeName.isEmpty() && QFileInfo(unsafeName).absolutePath() == directory.path() && unsafeName.endsWith(".json"),
        "Account names cannot escape the cookie directory");
    const QByteArray attributes = "#HttpOnly_.tiktok.com\tTRUE\t/live\tTRUE\t1900000000\tsessionid\tquoted-\"cookie\n"
        ".unrelated.example\tTRUE\t/\tTRUE\t0\tprivate\tnot-exported\n";
    const auto attributeFile = save_tiktok_login_cookies(attributes, directory.path(), &error, "@cookie.attributes");
    QFile exportedAttributes(attributeFile); Check(exportedAttributes.open(QIODevice::ReadOnly), "Read cookie attributes JSON");
    const auto cookieArray = QJsonDocument::fromJson(exportedAttributes.readAll()).array();
    const auto cookie = cookieArray.first().toObject();
    Check(cookieArray.size() == 1 && cookie.value("domain") == ".tiktok.com" && cookie.value("path") == "/live" &&
        cookie.value("httpOnly").toBool() && cookie.value("secure").toBool() && cookie.value("expires").toInteger() == 1900000000 &&
        cookie.value("value") == "quoted-\"cookie", "Cookie JSON preserves attributes/escaping and excludes unrelated domains");
    mode = "rejected";
    Check(begin_tiktok_qr_login(account).error.contains("QR login is unavailable for this account"), "QR failures preserve the provider's detailed explanation");
    const int before = requests;
    { std::atomic_bool cancelled{true}; TikTokRequestCancellation scope(&cancelled); poll_tiktok_qr_login(login); }
    Check(before == requests && qrRequests == 2, "Cancellation stops QR polling requests");

    auto writeLog = [&](const QString& name, QByteArray bytes, int seconds) {
        QFile log(directory.filePath(name)); Check(log.open(QIODevice::WriteOnly), "Create local detection fixture");
        log.write(bytes); log.setFileTime(QDateTime::currentDateTime().addSecs(seconds), QFileDevice::FileModificationTime); log.close();
    };
    writeLog("old.log", R"({"apiToken":"1111"})", -120);
    QByteArray latest(1024 * 1024 - 10, 'x'); latest += R"({"apiToken":"2222"}{"apiToken":"aBcD1234"})";
    QByteArray nulRecord;
    for (char c : latest.right(26)) { nulRecord += c; nulRecord += '\0'; }
    writeLog("new.log", latest + nulRecord, -60);
    writeLog("empty.log", "no token here", 0);
    std::atomic_bool cancelled{false};
    Check(FindStreamlabsDesktopToken(directory.path(), cancelled) == "aBcD1234", "Desktop detection uses newest readable log's last token across chunks and NUL bytes");
    cancelled = true;
    Check(FindStreamlabsDesktopToken(directory.path(), cancelled).isEmpty(), "Cancelled detection never fills credentials");
}

void QrRecoveryFixtures()
{
    TikTokStudioAccountCredentials account;
    account.device_id = "401"; account.install_id = "402"; account.rapidapi_key = "fixture";
    int signs = 0, polls = 0, generations = 0, failAfter = 0;
    long signerStatus = 200, pollStatus = 200;
    CURLcode signerCode = CURLE_OK, pollCode = CURLE_OK;
    QString status = "new", secret;
    bool staleRegion = false;
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray&) -> TikTokHttpFixtureResponse {
        if (url.path() == "/get_domains/v4/") return {200, R"({"data":{"ttnet_dispatch_actions":[{"param":{"strategy_info":{"api.tiktokv.com":"api16-normal-c-alisg.tiktokv.com"}}}]}})"};
        if (url.path() == "/signatures") {
            ++signs;
            if (signs > failAfter && signerCode != CURLE_OK) return {0, {}, {}, {}, {}, signerCode};
            if (signs > failAfter && signerStatus != 200) return {signerStatus, R"({"message":"Fixture signer rejection"})"};
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
        }
        if (url.path() == "/passport/web/get_qrcode/") {
            ++generations;
            return {200, R"({"data":{"token":"recovery-token","qrcode_index_url":"https://www.tiktok.com/login?next_url=https%3A%2F%2Fwww.tiktok.com%2Fconfirm"}})"};
        }
        Check(url.path() == "/passport/web/check_qrconnect/", "Recovery only checks the QR login");
        ++polls;
        if (pollCode != CURLE_OK) return {0, {}, {}, {}, {}, pollCode};
        if (pollStatus != 200) return {pollStatus, R"({"message":"Fixture passport rejection"})"};
        const bool stale = staleRegion && url.host() != "api16-normal-no1a.tiktokv.eu";
        return {200, Json({{"data", QJsonObject{{"status", stale ? QString("new") : status}, {"client_secret", stale ? QString("stale-secret") : secret}}}}), {},
            status == "confirmed" ? QByteArray(".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\trecovered-session\n") : QByteArray()};
    };
    auto original = begin_tiktok_qr_login(account);
    secret = original.client_secret;
    Check(original.error.isEmpty(), "Recovery fixture begins with a working QR code");
    for (auto code : {CURLE_OPERATION_TIMEDOUT, CURLE_COULDNT_RESOLVE_HOST, CURLE_COULDNT_CONNECT, CURLE_RECV_ERROR}) {
        signerCode = code; signs = polls = 0;
        auto failed = poll_tiktok_qr_login(original);
        Check(failed.retryable && failed.error.contains("signer could not be reached") && signs == 1 && polls == 0,
            "Temporary signer failure schedules recovery without immediate regional signer retries");
        Check(failed.token == original.token && failed.png == original.png && failed.client_secret == secret,
            "Temporary failure preserves the same QR image, token and secret");
        signerCode = CURLE_OK;
        auto recovered = poll_tiktok_qr_login(failed);
        Check(recovered.error.isEmpty() && !recovered.retryable && recovered.state == TikTokQrState::Waiting,
            "A later successful poll clears the transient error and retry state");
    }
    for (long http : {408, 500, 502, 503, 504, 401, 403, 429}) {
        signerStatus = http; signs = polls = 0;
        auto failed = poll_tiktok_qr_login(original);
        Check(failed.retryable == (http == 408 || http >= 500) && !failed.error.isEmpty() && signs == 1 && polls == 0,
            "Only temporary HTTP errors retry; key, subscription and quota rejections stop");
    }
    Check(RapidApiRequestSigner::parse_response("<html>Bad gateway</html>", 502).transient,
        "HTML gateway errors are classified before JSON parsing");
    signerStatus = 200; signerCode = CURLE_PEER_FAILED_VERIFICATION;
    Check(!poll_tiktok_qr_login(original).retryable, "TLS certificate errors are not treated as a temporary outage");
    signerCode = CURLE_ABORTED_BY_CALLBACK;
    Check(!poll_tiktok_qr_login(original).retryable, "Cancelled signer calls never retry");
    signerCode = CURLE_OPERATION_TIMEDOUT; failAfter = 1; signs = 0;
    auto partial = poll_tiktok_qr_login(original);
    Check(partial.error.isEmpty() && partial.state == TikTokQrState::Waiting && signs == 2,
        "A later regional signer failure cannot discard a valid pending response");
    signerCode = CURLE_OK; failAfter = 0; pollCode = CURLE_OPERATION_TIMEDOUT;
    auto interrupted = poll_tiktok_qr_login(original);
    Check(interrupted.retryable && !interrupted.error.isEmpty(), "Temporary TikTok polling outages can recover too");
    pollCode = CURLE_OK; pollStatus = 503;
    Check(poll_tiktok_qr_login(original).retryable, "TikTok gateway outages retain a retryable login");
    pollStatus = 200; status = "scanned";
    auto scanned = poll_tiktok_qr_login(interrupted);
    Check(scanned.error.isEmpty() && !scanned.retryable && scanned.state == TikTokQrState::Scanned,
        "Scanning during an outage is detected after recovery");
    signerCode = CURLE_OPERATION_TIMEDOUT;
    interrupted = poll_tiktok_qr_login(scanned);
    Check(interrupted.state == TikTokQrState::Scanned, "An outage preserves phone confirmation state");
    signerCode = CURLE_OK; status = "confirmed";
    auto confirmed = poll_tiktok_qr_login(interrupted);
    Check(confirmed.error.isEmpty() && confirmed.state == TikTokQrState::Confirmed &&
        confirmed.account.cookie_jar.contains("recovered-session") && generations == 1,
        "Confirmation after recovery exports cookies without regenerating the QR code");
    status = "expired";
    auto expired = poll_tiktok_qr_login(interrupted);
    Check(expired.error.isEmpty() && !expired.retryable && expired.state == TikTokQrState::Expired,
        "Expiry after an outage is terminal");
    staleRegion = true;
    Check(poll_tiktok_qr_login(original).state == TikTokQrState::Expired,
        "A matching expired response outranks another region's stale new code");
    for (const auto terminal : {QString("refuse"), QString("refused"), QString("error")}) {
        status = terminal;
        const auto result = poll_tiktok_qr_login(original);
        Check(result.error.isEmpty() && result.state == (terminal == "error" ? TikTokQrState::Error : TikTokQrState::Refused),
            "Refused and error states request a replacement rather than polling the old token");
    }
    const int before = signs + polls;
    { std::atomic_bool cancelled{true}; TikTokRequestCancellation scope(&cancelled); poll_tiktok_qr_login(interrupted); }
    Check(signs + polls == before, "Cancellation prevents all recovery requests");
    std::cout << "PASS: QR outage recovery, terminal rejections, regional responses and confirmation\n";
}

void LiveSettingsFixtures()
{
    for (bool mobile : {false, true}) for (bool gifts : {false, true}) for (bool comments : {false, true})
        for (const auto disclosure : {"off", "own_brand", "third_party", "both"})
            LiveFixtures(mobile, false, false, "6", "video", "1", {gifts, comments, disclosure});
    for (bool mobile : {false, true}) for (bool resume : {false, true}) {
        TikTokStudioAccountCredentials account;
        account.mobile = mobile; account.device_id = "101"; account.install_id = "102"; account.rapidapi_key = "fixture";
        account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tstore-idc\tc-alisg\n.tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tsettings-fixture\n";
        const QJsonObject room{{"id_str", "9001"}, {"stream_id_str", "9002"}, {"owner_user_id_str", "9003"},
            {"stream_url", QJsonObject{{"rtmp_push_url", "rtmp://fixture/live/key"}}}, {"room_auth", QJsonObject{{"Gift", "1"}, {"Chat", true}}}};
        int creates = 0, prepares = 0;
        tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&, const QByteArray& body) -> TikTokHttpFixtureResponse {
            const auto path = url.path();
            if (path == "/get_domains/v4/") return {200, "{}"};
            if (path == "/signatures") return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
            if (path == "/webcast/game/basic/region_check/") return {200, R"({"status_code":0,"data":{"priority_region":"gb"}})"};
            if (path == "/webcast/room/continue/") return {200, Json({{"status_code", 0}, {"data", resume ? QJsonObject{{"room", room}} : QJsonObject{}}})};
            if (path == "/webcast/room/create/") { ++creates; return {200, Json({{"status_code", 0}, {"data", room}})}; }
            if (path == "/webcast/room/ping/anchor/") { if (QUrlQuery(QString::fromUtf8(body)).queryItemValue("status") == "1") ++prepares; return {200, "{}"}; }
            throw std::runtime_error("Unexpected LIVE settings fixture endpoint");
        };
        QString error;
        auto live = create_tiktok_live(account, "fixture", "6", "0", false, &error, false, {false, false, "both"});
        if (resume) Check(creates == 0 && prepares == (mobile ? 0 : 1) && error.isEmpty() && !live.created_by_us, "Resuming keeps existing room settings without attempting an update or new room");
        else Check(creates == 1 && prepares == 0 && live.created_by_us && error.contains("gifts and comments"), "Explicit server contradictions fail before preparation while retaining ownership for cleanup");
        creates = 0;
        live = create_tiktok_live(account, "fixture", "6", "0", false, &error, false, {true, true, "invalid"});
        Check(!error.isEmpty() && creates == 0 && live.room_id.isEmpty(), "Invalid disclosure is rejected before creating a room");
    }
}

void LiveStatsFixture()
{
    TikTokStudioAccountCredentials account;
    account.live_webcast_host = "webcast.tiktokv.com";
    account.rapidapi_key = "fixture";
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
    bool wrongRoom = false;
    int reads = 0;
    QString expectedSdk = "1424";
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers,
        const QByteArray& body) -> TikTokHttpFixtureResponse {
        if (url.path() == "/signatures")
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a","x-gorgon":"g"})"};
        ++reads;
        const QUrlQuery query(url);
        Check(method == "GET" && body.isEmpty() && query.queryItemValue("room_id") == "123" &&
            query.allQueryItemValues("webcast_sdk_version") == QStringList{expectedSdk} &&
            headers.contains({"X-Argus", "a"}), "LIVE stats are signed read-only requests scoped to the room");
        if (url.path() == "/webcast/game/studio/realtime_stats/")
            return {200, R"({"status_code":0,"data":{"room_stats":{"room_id":"123","live_watch_cnt":"500","live_comment_cnt":0,"live_like_cnt":42,"room_share_cnt":-1,"live_new_fans_ucnt":2}}})"};
        Check(url.path() == "/webcast/game/studio/trends_stats/", "Use the LIVE Studio trend endpoint");
        return {200, wrongRoom ? R"({"status_code":0,"data":{"room_trends_stats":{"room_id":"456","room_user_count":3}}})"
                               : R"({"status_code":0,"data":{"room_trends_stats":{"room_user_count":3}}})"};
    };
    const auto stats = fetch_tiktok_live_stats(account, "123");
    Check(stats.watching == 3 && stats.views == 500 && stats.comments == 0 && stats.likes == 42 &&
        !stats.shares && stats.newFollowers == 2, "LIVE stats distinguish current viewers, cumulative views and zero");
    wrongRoom = true;
    const auto partial = fetch_tiktok_live_stats(account, "123");
    Check(!partial.watching && partial.views == 500 && reads == 4, "Another room's trend cannot populate the current room");
    account.mobile = true;
    wrongRoom = false;
    for (const auto* platform : {"android", "iphone", "ipad"}) {
        expectedSdk = QString::fromLatin1(platform) == "android" ? "4740" : "4560";
        account.device_profile = {{"mobile_platform", platform}};
        Check(fetch_tiktok_live_stats(account, "123").watching == 3, "Mobile LIVE stats include the platform's SDK version");
    }
    tiktok_http_fixture = {};
}

void ChatFixtures()
{
    const auto bytes = [](int field, const QByteArray& value) {
        return QByteArray(1, char((field << 3) | 2)) + QByteArray(1, char(value.size())) + value;
    };
    const auto common = QByteArray::fromHex("1002187b");
    const auto user = QByteArray::fromHex("0805") + bytes(3, "Viewer One");
    const auto comment = bytes(1, "WebcastChatMessage") +
        bytes(2, bytes(1, common) + bytes(2, user) + bytes(3, "Hello"));
    const auto gift = [&](bool finished) {
        const auto fields = QByteArray::fromHex(finished ? "1009180448035801" : "100918045800");
        return bytes(1, "WebcastGiftMessage") + bytes(2, fields + bytes(7, user) +
            bytes(15, QByteArray::fromHex("5801") + QByteArray::fromHex("820104526f7365")));
    };
    const auto like = bytes(1, "WebcastLikeMessage") +
        bytes(2, bytes(1, common) + QByteArray::fromHex("100f") + bytes(5, user));
    const auto join = bytes(1, "WebcastMemberMessage") +
        bytes(2, bytes(1, common) + bytes(2, user) + QByteArray::fromHex("5001"));
    const auto payload = bytes(1, comment) + bytes(1, QByteArray::fromHex("0aff")) +
        bytes(1, gift(false)) + bytes(1, gift(true)) + bytes(1, like) + bytes(1, join) + bytes(2, "next") + bytes(5, "opaque");
    Check(!DecodeTikTokChatBatch(QByteArray::fromHex("0aff")).valid, "Truncated chat response is rejected");
    const auto decoded = DecodeTikTokChatBatch(payload);
    Check(decoded.valid && decoded.messages.size() == 4 && decoded.cursor == "next" && decoded.internalExt == "opaque",
        "Chat returns cursors and ignores malformed events and incomplete gifts");
    Check(decoded.messages[0].name == "Viewer One" && decoded.messages[0].room == "123" &&
        decoded.messages[0].id == "2" && decoded.messages[0].text == "Hello" &&
        decoded.messages[1].gift && decoded.messages[1].text == "Rose" &&
        decoded.messages[2].like && decoded.messages[2].likeCount == 15 && decoded.messages[2].name == "Viewer One" &&
        decoded.messages[3].join && decoded.messages[3].name == "Viewer One",
        "Chat parses comments, completed gifts, likes, and joins");
    {
        TikTokStudioAccountCredentials catAccount;
        catAccount.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
        catAccount.rapidapi_key = "fixture";
        catAccount.device_id = "5";
        catAccount.install_id = "6";
        catAccount.live_webcast_host = "webcast.tiktokv.com";
        QList<QUrlQuery> sentForms;
        tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders&,
            const QByteArray& body) -> TikTokHttpFixtureResponse {
            if (url.path() == "/signatures")
                return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
            if (url.path() == "/webcast/room/hashtag/set/" && method == "POST") {
                sentForms.push_back(QUrlQuery(QString::fromUtf8(body)));
                return {200, R"({"status_code":0,"data":{}})"};
            }
            return {404, "{}"};
        };
        Check(update_tiktok_live_category(catAccount, "123", "456", "5", "789").isEmpty(),
            "Updating to Gaming category should succeed");
        Check(update_tiktok_live_category(catAccount, "123", "456", "10", "").isEmpty(),
            "Updating to non-gaming category should succeed");
        tiktok_http_fixture = {};
        Check(sentForms.size() == 2 &&
            sentForms[0].queryItemValue("room_id") == "123" &&
            sentForms[0].queryItemValue("anchor_id") == "456" &&
            sentForms[0].queryItemValue("hashtag_id") == "0" &&
            sentForms[0].queryItemValue("game_tag_id") == "789" &&
            sentForms[1].queryItemValue("hashtag_id") == "10" &&
            sentForms[1].queryItemValue("game_tag_id") == "0",
            "Live category update sends LIVE Studio hashtag/set form parameters");
    }
    const auto gzip = QByteArray::fromHex("1f8b08000000000002ff1362c94bad28d1622e494cf7600400ea088aee0d000000");
    const auto packet = QByteArray::fromHex("102a") + bytes(6, "gzip") + bytes(7, "msg") +
        bytes(5, bytes(1, "im_cursor") + bytes(2, "newer")) + bytes(8, gzip);
    const auto push = DecodeTikTokChatPush(packet);
    Check(push.valid && push.cursor == "newer" && push.ack == QByteArray::fromHex("102a3a0361636b4203746167") &&
        TikTokChatHeartbeat() == QByteArray::fromHex("3a026862"), "Chat push decodes gzip and emits the expected ACK and heartbeat");
    Check(!DecodeTikTokChatPush(packet.chopped(3)).valid && DecodeTikTokChatPush(bytes(7, "close")).closed,
        "Chat push rejects truncated packets and handles the close message");

    TikTokStudioAccountCredentials account;
    account.cookie_jar = ".tiktok.com\tTRUE\t/\tTRUE\t0\tsessionid\tfixture\n";
    account.rapidapi_key = "fixture";
    account.device_id = "5";
    account.live_webcast_host = "webcast.tiktokv.com";
    int signs = 0, reads = 0;
    tiktok_http_fixture = [&](const QByteArray& method, const QUrl& url, const TikTokHttpHeaders& headers,
        const QByteArray& body) -> TikTokHttpFixtureResponse {
        if (url.path() == "/signatures") {
            ++signs;
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
        }
        ++reads;
        const QUrlQuery query(url);
        Check(method == "GET" && body.isEmpty() && url.host() == "webcast.tiktokv.com" &&
            url.path() == "/webcast/im/fetch/" && query.queryItemValue("room_id") == "123" &&
            query.queryItemValue("resp_content_type") == "protobuf" && query.queryItemValue("cursor") == "previous" &&
            query.queryItemValue("internal_ext") == "ext" && !query.hasQueryItem("webcast_sdk_version") &&
            headers.contains({"X-Argus", "a"}),
            "Chat fetch sends a signed, read-only request for the selected room and cursor");
        return {200, payload};
    };
    Check(FetchTikTokChat(account, "123", "previous", "ext").messages.size() == 4 && signs == 1 && reads == 1,
        "Signed fetch returns the decoded binary response");
    account.live_webcast_host = "example.com";
    Check(!FetchTikTokChat(account, "123", "previous", "ext").valid && signs == 1 && reads == 1,
        "Chat refuses an untrusted host before signing or sending");
    auto bootstrap = DecodeTikTokChatBatch(bytes(7, bytes(1, "wrss") + bytes(2, "a+=/b")) +
        bytes(10, "wss://webcast-ws.tiktokv.com/webcast/im/ws_proxy/ws_reuse_supplement/"));
    const auto route = MakeTikTokChatRoute(account, "123", bootstrap, "next", "opaque");
    Check(route.url.isValid() && route.url.toEncoded().contains("wrss=a%2B%3D%2Fb") &&
        route.url.query().contains("cursor=next") && !route.url.query().contains("fetch_rule") &&
        QUrlQuery(route.url).allQueryItemValues("webcast_sdk_version") == QStringList{"1.3.0"} &&
        !route.cookies.isEmpty(), "Chat uses only the trusted WebSocket route and preserves encoded tokens and cookies");
    bootstrap.pushServer = "wss://webcast.tiktokv.com.example.com/webcast/im/ws_proxy/ws_reuse_supplement/";
    Check(MakeTikTokChatRoute(account, "123", bootstrap, {}, {}).url.isEmpty(), "Reject lookalike chat hosts");

    account.live_webcast_host = "webcast.tiktokv.com";
    reads = 0;
    int delivered = 0;
    std::atomic_bool stop{false};
    tiktok_http_fixture = [&](const QByteArray&, const QUrl& url, const TikTokHttpHeaders&,
        const QByteArray&) -> TikTokHttpFixtureResponse {
        if (url.path() == "/signatures")
            return {200, R"({"x-khronos":"1","x-ladon":"l","x-argus":"a"})"};
        const QUrlQuery query(url);
        const bool resumed = reads++ == 0;
        Check(query.queryItemValue("cursor") == (resumed ? "previous" : "") &&
            query.queryItemValue("internal_ext") == (resumed ? "ext" : ""),
            "A resume response without a route triggers a fresh bootstrap");
        return {200, payload};
    };
    RunTikTokChat(account, "123", "previous", "ext", stop,
        [&](const auto& batch) { delivered += int(batch.messages.size()); },
        [&](auto status, int) {
            if (status == TikTokChatStatus::Reconnecting && reads >= 2) stop = true;
        });
    Check(reads == 2 && delivered == 8, "Chat delivers batches even when the response has no socket route");
    tiktok_http_fixture = {};
    std::cout << "PASS: room-scoped signed Studio chat fetch and protobuf comments and gifts\n";
}

// TikTok 48.3.3's Android LIVE room socket: sizes and orders from the app's own frames on a real LIVE.
namespace anchor_fixture {
QByteArray Deflate(const QByteArray& message)
{
    z_stream stream{};
    deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
    QByteArray out(int(message.size() + 64), '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(message.data()));
    stream.avail_in = uInt(message.size());
    stream.next_out = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = uInt(out.size());
    deflate(&stream, Z_SYNC_FLUSH);
    out.resize(out.size() - qsizetype(stream.avail_out));
    deflateEnd(&stream);
    out.chop(4);   // 00 00 ff ff
    return out;
}

// One WebSocket client: records the handshake and the client's binary messages, sends scripted frames.
class Server final {
public:
#ifdef _WIN32
    using Socket = SOCKET;
    static void Close(Socket socket) { closesocket(socket); }
#else
    using Socket = int;
    static void Close(Socket socket) { close(socket); }
#endif
    explicit Server(QList<QByteArray> downlink) : downlink_(std::move(downlink))
    {
#ifdef _WIN32
        WSADATA data; WSAStartup(MAKEWORD(2, 2), &data);
#endif
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        Check(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener_, 4) == 0 &&
            getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == 0, "Room socket fixture listens");
        port = ntohs(address.sin_port);
        thread_ = std::thread([this] { Serve(); });
    }
    ~Server()
    {
        stop_ = true; thread_.join(); Close(listener_);
#ifdef _WIN32
        WSACleanup();
#endif
    }
    QByteArray Handshake() { std::lock_guard lock(mutex_); return handshake_; }
    QList<QByteArray> Messages() { std::lock_guard lock(mutex_); return messages_; }
    int Pings() { std::lock_guard lock(mutex_); return pings_; }
    int port = 0;
private:
    bool Readable(Socket socket, long usec)
    {
        fd_set ready; FD_ZERO(&ready); FD_SET(socket, &ready);
        timeval wait{0, usec};
        return select(int(socket) + 1, &ready, nullptr, nullptr, &wait) > 0;
    }
    void SendFrame(Socket client, const QByteArray& message)
    {
        const QByteArray body = Deflate(message);
        QByteArray frame;
        frame.append(char(0xc2));   // FIN, RSV1 (compressed), binary
        if (body.size() < 126) frame.append(char(body.size()));
        else { frame.append(char(126)); frame.append(char(body.size() >> 8)); frame.append(char(body.size())); }
        frame += body;
        send(client, frame.constData(), int(frame.size()), 0);
    }
    void Serve()
    {
        while (!stop_ && !Readable(listener_, 50000)) {}
        if (stop_) return;
        const Socket client = accept(listener_, nullptr, nullptr);
        QByteArray input; char buffer[8192];
        while (!stop_ && !input.contains("\r\n\r\n")) {
            if (!Readable(client, 50000)) continue;
            const int read = recv(client, buffer, sizeof(buffer), 0);
            if (read <= 0) { Close(client); return; }
            input.append(buffer, read);
        }
        const auto end = input.indexOf("\r\n\r\n");
        const QByteArray request = input.left(end);
        input.remove(0, end + 4);
        { std::lock_guard lock(mutex_); handshake_ = request; }
        QByteArray key;
        for (const auto& line : request.split('\n'))
            if (line.toLower().startsWith("sec-websocket-key:")) key = line.mid(line.indexOf(':') + 1).trimmed();
        const auto accept = QCryptographicHash::hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", QCryptographicHash::Sha1).toBase64();
        const QByteArray response = "HTTP/1.1 101 Switching Protocols\r\nHandshake-Msg: OK\r\nHandshake-Options: ping-interval=23\r\n"
            "Handshake-Status: 0\r\nSec-Websocket-Protocol: pbbp2\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\nSec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover\r\n\r\n";
        send(client, response.constData(), int(response.size()), 0);
        for (const auto& message : downlink_) SendFrame(client, message);
        // The client keeps its compression context across messages (no client_no_context_takeover).
        z_stream inflater{};
        inflateInit2(&inflater, -15);
        const auto inflateMessage = [&](QByteArray data, bool* ok) {
            data.append(QByteArray("\x00\x00\xff\xff", 4));
            QByteArray out; char chunk[16384];
            inflater.next_in = reinterpret_cast<Bytef*>(data.data()); inflater.avail_in = uInt(data.size());
            int code = Z_OK;
            while (inflater.avail_in > 0 && code == Z_OK) {
                inflater.next_out = reinterpret_cast<Bytef*>(chunk); inflater.avail_out = sizeof(chunk);
                code = inflate(&inflater, Z_SYNC_FLUSH);
                out.append(chunk, qsizetype(sizeof(chunk) - inflater.avail_out));
            }
            *ok = code == Z_OK || code == Z_BUF_ERROR;
            return out;
        };
        while (!stop_) {
            if (Readable(client, 20000)) {
                const int read = recv(client, buffer, sizeof(buffer), 0);
                if (read <= 0) break;
                input.append(buffer, read);
            }
            while (input.size() >= 2) {
                const auto first = quint8(input[0]);
                qsizetype size = quint8(input[1]) & 0x7f, offset = 2;
                if (size == 126) { if (input.size() < 4) break; size = (quint8(input[2]) << 8) | quint8(input[3]); offset = 4; }
                if (input.size() < offset + 4 + size) break;
                const QByteArray mask = input.mid(offset, 4);
                QByteArray payload = input.mid(offset + 4, size);
                for (qsizetype i = 0; i < payload.size(); ++i) payload[i] = char(payload[i] ^ mask[i % 4]);
                input.remove(0, offset + 4 + size);
                if ((first & 0x0f) == 9) { std::lock_guard lock(mutex_); ++pings_; }
                if ((first & 0x0f) != 2) continue;
                bool ok = true;
                if (first & 0x40) payload = inflateMessage(payload, &ok);
                std::lock_guard lock(mutex_);
                messages_.push_back(ok ? payload : QByteArray("bad"));
            }
        }
        inflateEnd(&inflater);
        Close(client);
    }
    QList<QByteArray> downlink_;
    Socket listener_{};
    std::thread thread_;
    std::atomic_bool stop_{false};
    std::mutex mutex_;
    QByteArray handshake_;
    QList<QByteArray> messages_;
    int pings_ = 0;
};

struct Parsed { quint64 seqid = 0, logid = 0, service = 0; QList<QPair<QByteArray, QByteArray>> headers; QByteArray type, payload; };
Parsed Parse(const QByteArray& frame)
{
    Parsed parsed;
    const auto downlink = tiktok_anchor::DecodeDownlink(frame);
    parsed.seqid = downlink.seqid; parsed.logid = downlink.logid; parsed.service = downlink.service;
    parsed.type = downlink.type; parsed.payload = downlink.payload;
    // Header order matters: walk field 5 entries in order.
    qsizetype offset = 0;
    const auto varint = [&](const QByteArray& data, qsizetype& at) {
        quint64 value = 0; for (int shift = 0; at < data.size(); shift += 7) { const auto b = quint8(data[at++]);
            value |= quint64(b & 127) << shift; if (!(b & 128)) break; } return value; };
    while (offset < frame.size()) {
        const auto tag = varint(frame, offset);
        if ((tag & 7) == 0) { varint(frame, offset); continue; }
        const auto size = qsizetype(varint(frame, offset));
        if ((tag >> 3) == 5) {
            const QByteArray entry = frame.mid(offset, size);
            qsizetype at = 0; QByteArray key, value;
            while (at < entry.size()) { const auto t = varint(entry, at); const auto n = qsizetype(varint(entry, at));
                ((t >> 3) == 1 ? key : value) = entry.mid(at, n); at += n; }
            parsed.headers.push_back({key, value});
        }
        offset += size;
    }
    return parsed;
}
}

void AnchorSocketFixtures()
{
    using namespace tiktok_anchor;
    const QStringList captured = QString(
        "app_language app_type channel device_type language rid resolution update_version_code cdid sys_region uoo "
        "last_install_time timezone_name residence ac effect_sdk_version current_network_quality_info device_id compress "
        "mcc_mnc version_code zstd_dict_version ab_version live_id device_platform region aid room_id _rticket "
        "manifest_version_code current_region iid host_abi locale openudid content_language sid is_pad ac2 os_api identity "
        "webcast_locale dpi carrier_region os os_version timezone_offset carrier_region_v2 webcast_sdk_version app_name "
        "version_name device_brand op_region webcast_language build_number sup_ws_ds_opt ts "
        "aid device_id access_key fpid sdk_version iid pl ne version_code is_background x_update_version x_fsdk_v "
        "ttnet_ignore_offline").split(' ');
    TikTokParams common;
    for (const auto& key : captured) common.push_back({key, "v"});
    common += TikTokParams{{"ssmix", "a"}, {"priority_region", "US"}};
    for (auto& [key, value] : common) {
        if (key == "device_id") value = "7100000000000000009";
        if (key == "update_version_code") value = "2024803030";
    }
    const auto params = SocketParams(common, "7400000000000000001", QString(32, 'f'), "c", "o", "zstd_dict", "250330");
    QStringList keys;
    for (const auto& entry : params) keys << entry.first;
    Check(keys == captured, "The room socket query follows the app's HashMap and frontier order");
    Check(params.at(captured.indexOf("identity")).second == "anchor" &&
        params.at(captured.indexOf("sid")).second == QString(32, 'f') &&
        params.at(captured.size() - 11).second == QCryptographicHash::hash(
            "9e1bd35ec9db7b8d846de66ed140b1ad97100000000000000009f8a69f1719916z", QCryptographicHash::Md5).toHex() &&
        params.back().second == "1", "The room socket carries the anchor identity, session and frontier access key");
    const auto gzipParams = SocketParams(common, "1", "", "", "");
    Check(std::none_of(gzipParams.begin(), gzipParams.end(), [](const auto& e) { return e.first == "zstd_dict_version"; }) &&
        std::any_of(gzipParams.begin(), gzipParams.end(), [](const auto& e) { return e.first == "compress" && e.second == "gzip"; }),
        "The room socket asks for gzip, as the app does before its zstd dictionary downloads");

    const auto headers = HandshakeHeaders("ua", "4740", "4.2.243.68-tiktok", "12345678,23456789", "e", "sessionid=x", "t", 1, -7, "C");
    QStringList names;
    QHash<QByteArray, QByteArray> values;
    for (const auto& header : headers) { names << QString::fromLatin1(header.first); values.insert(header.first, header.second); }
    Check(names == QStringList{"Connection", "Pragma", "Cache-Control", "x-support-ack", "x-tt-abtest", "x-tt-ext-info",
        "fallback_timeout_mills", "sdk-version", "x-bd-kmsv", "x-tt-request-tag", "Upgrade", "Origin", "Sec-WebSocket-Version",
        "rpc-persist-pyxis-policy-v-tnc", "X-SS-DP", "x-tt-trace-id", "Cookie", "User-Agent", "Accept-Encoding", "x-tt-pba-encode",
        "X-Cylons"} && values["x-tt-request-tag"] == "wsr-cnt=1;wsr-nerr=-7;s=-1;p=0" &&
        values["Origin"] == "wss://webcast-ws.tiktokv.com" && values["sdk-version"] == "4740" && values["x-tt-pba-encode"] == "4040" &&
        values["x-tt-ext-info"] == "etag=e;net_type=2;version=4.2.243.68-tiktok" && values["fallback_timeout_mills"] == "1000",
        "The room socket handshake headers follow the app's wire order");
    Check(HandshakeHeaders("ua", "4740", "v", "", "", "", "", 0, 0, "").size() == 16, "TNC headers are left out without a TNC reply");
    const auto withToken = HandshakeHeaders("ua", "4740", "v", "1", "e", "", "", 0, 0, "", "token");
    Check(withToken.at(6) == qMakePair(QByteArray("X-Tt-Token"), QByteArray("token")) && withToken.at(7).first == "fallback_timeout_mills",
        "The handshake carries a held passport token after x-tt-ext-info");
    Check(HandshakeHeaders("ua", "4740", "v", "11111111,22222222,11111111", "e", "", "", 0, 0, "").at(4).second == "11111111,22222222",
        "The A/B-test list goes out without repeated IDs");
    const auto firstNative = AckSeqId(quint64(1) << 63);
    const auto secondNative = AckSeqId(~quint64(0));
    Check(AckSeqId(555) == 555 && secondNative == firstNative + 1 && firstNative < (1u << 31),
        "Acks of logids above 2^63 take TTNet's own counter");

    const quint64 room = 7400000000000000001ull;
    Check(HeartbeatPayload(room, 1).size() == 12 &&
        EncodeFrame(1, 1, 1, 1, {{"nqe_score", "8"}}, "pb", "hb", HeartbeatPayload(room, 1)).size() == 46 &&
        EncodeFrame(1, 1, 1, 1, {{"nqe_score", "8"}, {"exp_score", "97.46"}}, "pb", "hb", HeartbeatPayload(room, 1)).size() == 66,
        "IM heartbeat frames have the app's sizes");
    Check(JavaHashMapOrder({{"exp_score", ""}, {"nqe_score", ""}}).front().first == "nqe_score" &&
        JavaHashMapOrder({{"client_handle_ms", ""}, {"queue_length", ""}}).front().first == "queue_length",
        "Frame headers follow the app's HashMap order");
    const quint64 enter = 7000000000000000001ull;
    Check(EnterRoomPayload(room, enter, "0").size() == 40 &&
        EncodeFrame(enter, enter, 1, 1, {}, "pb", "im_enter_room", EnterRoomPayload(room, enter, "0")).size() == 85,
        "The enter-room frame has the app's size");
    Check(EncodeFrame(700000000000000001ull, 700000000000000001ull, 1, 1, {{"queue_length", "0"}, {"client_handle_ms", "22"}},
        "none", "ack", QByteArray(126, 'e')).size() == 206, "Ack frames have the app's size");
    StatusTelemetry telemetry(1080, 1920, 30, 780, 7);
    auto full = telemetry.Values(1, room, room + 1, 2, 1798100000123);
    full.insert("bit_rate", 97);
    const auto bare = telemetry.Values(0, room, room + 1, 2, 1798100000123);
    Check(StatusPayload(full).size() == 306 && StatusPayload(bare).size() == 231 &&
        EncodeFrame(1, 1798100000123ull, StatusService, 1, {{"livesdk_ws_up_msg_id", QByteArray(36, 'x')},
            {"livesdk_ws_up_client_time_ms", "1798100000123"}}, "pb", "", StatusPayload(full)).size() == 440,
        "Status uplinks have the app's sizes in both report modes");

    QByteArray response;
    const auto field = [&](int number, const QByteArray& value) { response.append(char((number << 3) | 2)); response.append(char(value.size())); response += value; };
    field(2, "cursor"); field(5, "ext"); response.append(char(8 << 3)); response.append(char(15)); response.append(char(9 << 3)); response.append(char(1));
    const auto gz = [](const QByteArray& data) {
        z_stream stream{}; deflateInit2(&stream, 9, Z_DEFLATED, 16 + 15, 8, Z_DEFAULT_STRATEGY);
        QByteArray out(int(data.size() + 64), '\0');
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data())); stream.avail_in = uInt(data.size());
        stream.next_out = reinterpret_cast<Bytef*>(out.data()); stream.avail_out = uInt(out.size());
        deflate(&stream, Z_FINISH); out.resize(out.size() - qsizetype(stream.avail_out)); deflateEnd(&stream); return out; };
    const auto downlink = DecodeDownlink(EncodeFrame(6, 555, 8888, 8, {{"compress_type", "gzip"}}, "pb", "msg", gz(response)));
    Check(downlink.valid && downlink.logid == 555 && downlink.cursor == "cursor" && downlink.internalExt == "ext" &&
        downlink.heartbeatDuration == 15 && downlink.needAck, "Room socket gzip responses decode");

    // A session on a loopback socket, with time running 100x: enter, heartbeats at the server's interval,
    // an ack, and status uplinks, every frame signed (batched ahead) and carrying X-Cylons last.
    QByteArray plainResponse;
    { const auto add = [&](int number, const QByteArray& value) { plainResponse.append(char((number << 3) | 2)); plainResponse.append(char(value.size())); plainResponse += value; };
      add(5, "ext"); plainResponse.append(char(8 << 3)); plainResponse.append(char(15)); plainResponse.append(char(9 << 3)); plainResponse.append(char(1)); }
    anchor_fixture::Server server({EncodeFrame(6, 555, 8888, 8, {{"compress_type", "none"}}, "pb", "msg", plainResponse)});
    TikTokStudioLive live;
    live.room_id = "7400000000000000001"; live.stream_id = "7400000000000000002";
    live.account.mobile = true; live.account.device_id = "7100000000000000009"; live.account.install_id = "7100000000000000010";
    std::atomic_bool stop{false};
    std::mutex signMutex;
    QList<QStringList> batches;
    QList<tiktok_anchor::SignItem> signedItems;
    QList<qint64> uplinks;
    const auto started = std::chrono::steady_clock::now();
    tiktok_anchor::Hooks hooks;
    hooks.nowMs = [&] { return qint64(1798100000000) + 100 * std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count(); };
    hooks.sign = [&](const QList<tiktok_anchor::SignItem>& items, QString*) {
        std::lock_guard lock(signMutex);
        QStringList ids; QHash<QString, QByteArray> result;
        for (const auto& item : items) { ids << item.id; result.insert(item.id, "C" + item.id.toUtf8()); signedItems.push_back(item); }
        batches.push_back(ids);
        return result;
    };
    hooks.uplink = [&](qint64 seq, const QByteArray&, const QString&, qint64) { std::lock_guard lock(signMutex); uplinks.push_back(seq); };
    hooks.socketUrlOverride = QUrl(QStringLiteral("ws://127.0.0.1:%1/webcast/im/ws_proxy/").arg(server.port));
    hooks.tnc = [] { TikTokTncState state; state.etag = "E"; state.abtest = "12345678"; return state; };
    hooks.dictionary = [] { return std::shared_ptr<const TikTokZstdDictionary>(); };
    std::thread runner([&] { tiktok_anchor::RunTikTokAnchorSocket(live, stop, hooks); });
    std::this_thread::sleep_for(std::chrono::milliseconds(720));   // ~72 s of socket time
    stop = true;
    runner.join();
    const auto handshake = server.Handshake();
    QStringList sentNames;
    for (const auto& line : handshake.split('\n').mid(1)) if (line.contains(':')) sentNames << QString::fromLatin1(line.left(line.indexOf(':')));
    QStringList expectedNames{"Host"};
    for (const auto& header : HandshakeHeaders("ua", "4740", "v", "12345678", "E", "", "", 0, 0, "C")) expectedNames << QString::fromLatin1(header.first);
    expectedNames << "Sec-WebSocket-Key" << "Sec-WebSocket-Extensions" << "Sec-WebSocket-Protocol";
    expectedNames.removeAll("Cookie"); expectedNames.removeAll("x-tt-trace-id");
    sentNames.removeAll("Cookie"); sentNames.removeAll("x-tt-trace-id");
    Check(sentNames == expectedNames && handshake.contains("X-Cylons: Chandshake") &&
        handshake.contains("x-tt-request-tag: wsr-cnt=0;wsr-nerr=0;s=-1;p=0") &&
        handshake.contains("Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits") &&
        handshake.contains("identity=anchor") && handshake.contains("Sec-WebSocket-Protocol: pbbp2") &&
        handshake.contains("x-tt-abtest: 12345678") && handshake.contains("x-tt-ext-info: etag=E;net_type=2;version=") &&
        handshake.contains("compress=gzip"), "The room socket handshake has the app's header order and signature");
    Check(server.Pings() >= 2 && server.Pings() <= 4, "The room socket pings at the server's Handshake-Options interval");
    const auto messages = server.Messages();
    QList<anchor_fixture::Parsed> frames;
    for (const auto& message : messages) frames.push_back(anchor_fixture::Parse(message));
    if (frames.size() < 6 || frames[0].type != "im_enter_room" || frames[1].type != "hb") {
        std::cerr << "room socket fixture: handshake " << handshake.size() << " bytes, " << frames.size() << " frames:";
        for (const auto& frame : frames) std::cerr << ' ' << frame.type.constData() << '/' << frame.service;
        std::cerr << '\n';
    }
    Check(frames.size() >= 6 && frames[0].type == "im_enter_room" && frames[1].type == "hb",
        "The room socket enters the room, then heartbeats");
    bool cylonsLast = true; int heartbeats = 0, statuses = 0; bool acked = false;
    QList<quint64> modes;
    for (const auto& frame : frames) {
        cylonsLast &= !frame.headers.isEmpty() && frame.headers.back().first == "X-Cylons";
        if (frame.type == "hb") ++heartbeats;
        if (frame.type == "ack") acked = frame.seqid == 555 && frame.logid == 555 && frame.payload == "ext" &&
            frame.headers.size() == 3 && frame.headers[0].first == "queue_length" && frame.headers[1].first == "client_handle_ms";
        if (frame.service == StatusService) {
            ++statuses;
            Check(frame.headers.size() == 3 && frame.headers[0].first == "livesdk_ws_up_msg_id" &&
                frame.headers[1].first == "livesdk_ws_up_client_time_ms", "Status uplinks carry the app's headers");
        }
    }
    Check(cylonsLast && acked, "Every room socket frame carries X-Cylons last, and room messages are acked");
    for (const auto& frame : frames)
        if (frame.type == "ack") Check(frame.headers[1].second.toInt() < 50, "Ack client_handle_ms is the local handling time");
    Check(heartbeats >= 5 && heartbeats <= 7 && statuses == 2, "Heartbeats follow the server's 15 s interval; status every 30 s");
    {
        std::lock_guard lock(signMutex);
        Check(batches.size() <= 6 && std::any_of(batches.begin(), batches.end(), [](const QStringList& b) {
            return b.filter("hb").size() >= 3 && b.contains("st1") && b.contains("st2"); }),
            "Heartbeats and status uplinks are signed a minute ahead in one request");
        Check(std::all_of(signedItems.begin(), signedItems.end(), [](const auto& item) {
            return item.id == "handshake" ? item.url.contains("identity=anchor") && !item.hasBody
                : item.url == "wss://webcast-ws.tiktokv.com/webcast/im/ws_proxy/" && item.hasBody; }),
            "Frames are signed over their payload with the query-less socket URL");
        Check(uplinks.isEmpty(), "No HTTP status uplink while the socket is up");
    }

    // While the socket cannot connect, status goes over HTTP; the reconnects report the last error.
    std::atomic_bool stopDown{false};
    QList<qint64> downUplinks;
    bool downPayloads = true;
    tiktok_anchor::Hooks down = hooks;
    const auto downStarted = std::chrono::steady_clock::now();
    down.nowMs = [&] { return qint64(1798100000000) + 100 * std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - downStarted).count(); };
    down.uplink = [&](qint64 seq, const QByteArray& payload, const QString& msgId, qint64) {
        std::lock_guard lock(signMutex);
        downPayloads &= !payload.isEmpty() && msgId.size() == 36;
        downUplinks.push_back(seq); };
    down.socketUrlOverride = QUrl(QStringLiteral("ftp://127.0.0.1/unreachable/"));   // fails at once
    std::thread downRunner([&] { tiktok_anchor::RunTikTokAnchorSocket(live, stopDown, down); });
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    stopDown = true;
    downRunner.join();
    {
        std::lock_guard lock(signMutex);
        Check(downPayloads && downUplinks.size() >= 2 && downUplinks[0] == 1 && downUplinks[1] == 2,
            "Status goes to /webcast/room/uplink/ while the room socket is down");
    }
    // The Gecko check body and the dictionary package, then a session decoding a zstd_dict message.
    {
        const QJsonObject profile{{"aid", "1233"}, {"fingerprint", QJsonObject{{"model", "Pixel 8"}, {"os_version", "16"}, {"region", "us"}}}};
        const QByteArray key = tiktok_zstd::AccessKey, channel = tiktok_zstd::Channel;
        Check(tiktok_zstd::CheckBody(profile, "7100000000000000009", "48.3.3", 0) ==
            "{\"common\":{\"aid\":1233,\"app_name\":\"TikTok\",\"app_version\":\"48.3.3\",\"device_id\":\"7100000000000000009\","
            "\"device_model\":\"Pixel 8\",\"device_platform\":\"android\",\"os\":0,\"os_version\":\"16\",\"region\":\"US\","
            "\"sdk_version\":\"1.0.0\"},\"custom\":{\"" + key + "\":{\"business_version\":\"48.3.3\",\"live_resource_opt\":5,"
            "\"enable_deployment_bytecode\":1}},\"deployments\":{\"" + key + "\":{\"group_name\":[],\"target_channels\":[{\"c\":\"" +
            channel + "\"}]}},\"local\":{},\"req_meta\":{\"req_type\":1,\"sync_task_id\":0}}" &&
            tiktok_zstd::CheckBody(profile, "1", "48.3.3", 475584401).contains(",\"local\":{\"" + key + "\":{\"" + channel + "\":{\"l_v\":475584401}}}"),
            "The Gecko check body matches the app's");
        QByteArray model;
        for (int i = 0; i < 400; ++i) model += "{\"common\":{\"room\":\"message " + QByteArray::number(i % 9) + "\"}} ";
        const auto md5 = [](const QByteArray& data) { return QCryptographicHash::hash(data, QCryptographicHash::Md5).toHex(); };
        const QByteArray conf = "{\"zstd_dict_version\":250330,\"zstd_dict_md5\":\"" + md5(model) + "\"}";
        // A stored zip, like Gecko's.
        QByteArray zip, central;
        const auto le = [](QByteArray& out, quint32 value, int bytes) { for (int i = 0; i < bytes; ++i) out.append(char(value >> (8 * i))); };
        int count = 0;
        for (const auto& [name, data] : QList<QPair<QByteArray, QByteArray>>{{channel + "/zstd_dict_model.zstd", model},
                 {channel + "/zstd_dict_model_conf.json", conf}}) {
            const quint32 offset = quint32(zip.size()), crc = quint32(crc32(0, reinterpret_cast<const Bytef*>(data.data()), uInt(data.size())));
            le(zip, 0x04034b50, 4); le(zip, 10, 2); le(zip, 0, 2); le(zip, 0, 2); le(zip, 0, 4); le(zip, crc, 4);
            le(zip, quint32(data.size()), 4); le(zip, quint32(data.size()), 4); le(zip, quint32(name.size()), 2); le(zip, 0, 2);
            zip += name + data;
            le(central, 0x02014b50, 4); le(central, 20, 2); le(central, 10, 2); le(central, 0, 2); le(central, 0, 2); le(central, 0, 4);
            le(central, crc, 4); le(central, quint32(data.size()), 4); le(central, quint32(data.size()), 4); le(central, quint32(name.size()), 2);
            le(central, 0, 2); le(central, 0, 2); le(central, 0, 2); le(central, 0, 2); le(central, 0, 4); le(central, offset, 4);
            central += name; ++count;
        }
        const quint32 centralOffset = quint32(zip.size());
        zip += central;
        le(zip, 0x06054b50, 4); le(zip, 0, 2); le(zip, 0, 2); le(zip, quint32(count), 2); le(zip, quint32(count), 2);
        le(zip, quint32(central.size()), 4); le(zip, centralOffset, 4); le(zip, 0, 2);
        QByteArray packed(qsizetype(ZSTD_compressBound(size_t(zip.size()))), '\0');
        packed.resize(qsizetype(ZSTD_compress(packed.data(), size_t(packed.size()), zip.constData(), size_t(zip.size()), 3)));
        const QJsonObject reply{{"status", 0}, {"data", QJsonObject{{"packages", QJsonArray{QJsonObject{{"access_key", QString(key)},
            {"channel", QString(channel)}, {"package_version", 475584401}, {"is_zstd", 1}, {"content", QJsonObject{{"package", QJsonObject{
            {"obj_path", "/obj/x/y_zstd"}, {"domains", QJsonArray{"cdn.example"}}, {"md5", QString(md5(packed))},
            {"decompress_md5", QString(md5(zip))}}}}}}}}}}};
        QString error;
        const auto package = tiktok_zstd::PackageFromReply(reply, &error);
        QByteArray found, foundMd5; QString version;
        Check(package && package->urls == QStringList{"https://cdn.example/obj/x/y_zstd"} && package->version == 475584401 &&
            tiktok_zstd::Unpack(*package, packed, &found, &version, &foundMd5) && found == model && version == "250330" &&
            !tiktok_zstd::Unpack(*package, packed + "x", &found, &version, &foundMd5) &&
            !tiktok_zstd::PackageFromReply(QJsonObject{{"status", 0}, {"data", QJsonObject{}}}, &error),
            "Gecko dictionary packages are verified and unpacked");
        auto dictionary = std::make_shared<const TikTokZstdDictionary>("250330", model, 475584401);
        QByteArray zstdResponse(512, '\0');
        ZSTD_CCtx* context = ZSTD_createCCtx();
        zstdResponse.resize(qsizetype(ZSTD_compress_usingDict(context, zstdResponse.data(), size_t(zstdResponse.size()),
            plainResponse.constData(), size_t(plainResponse.size()), model.constData(), size_t(model.size()), 3)));
        ZSTD_freeCCtx(context);
        const auto decoded = DecodeDownlink(EncodeFrame(6, 556, 8888, 8, {{"compress_type", "zstd_dict"}}, "pb", "msg", zstdResponse),
            dictionary.get());
        Check(decoded.valid && decoded.internalExt == "ext" && decoded.needAck, "zstd_dict room messages decode with the dictionary");
        anchor_fixture::Server zstdServer({EncodeFrame(6, 556, 8888, 8, {{"compress_type", "zstd_dict"}}, "pb", "msg", zstdResponse)});
        std::atomic_bool stopZstd{false};
        tiktok_anchor::Hooks zstdHooks = hooks;
        zstdHooks.dictionary = [dictionary] { return dictionary; };
        zstdHooks.socketUrlOverride = QUrl(QStringLiteral("ws://127.0.0.1:%1/webcast/im/ws_proxy/").arg(zstdServer.port));
        std::thread zstdRunner([&] { tiktok_anchor::RunTikTokAnchorSocket(live, stopZstd, zstdHooks); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stopZstd = true;
        zstdRunner.join();
        const auto zstdHandshake = zstdServer.Handshake();
        bool zstdAcked = false;
        for (const auto& message : zstdServer.Messages()) {
            const auto frame = anchor_fixture::Parse(message);
            zstdAcked |= frame.type == "ack" && frame.logid == 556 && frame.payload == "ext";
        }
        Check(zstdHandshake.contains("compress=zstd_dict") && zstdHandshake.contains("zstd_dict_version=250330") && zstdAcked,
            "With the dictionary cached the socket asks for zstd_dict and decodes the room's messages");
    }
    std::cout << "PASS: Android LIVE room socket handshake, frames, acks, batched signing, HTTP fallback and zstd dictionary\n";
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().size() == 3 && app.arguments()[1] == "--chat-socket-fixture") {
        const std::atomic_bool stop{false};
        int received = 0;
        const bool opened = TestTikTokChatSocket(QUrl(app.arguments()[2]), stop, [&](TikTokChatBatch batch) {
            if (batch.cursor == "fixture" && !batch.ack.isEmpty()) ++received;
        });
        if (!opened || received != 1) return 1;
        std::cout << "PASS: native WebSocket upgrade and chat frame delivery\n";
        return 0;
    }
    if (app.arguments().size() == 3 && app.arguments()[1] == "--check-cookie-file") {
        QString error;
        const auto jar = read_tiktok_cookie_file(app.arguments()[2], &error);
        if (!error.isEmpty() || TikTokSafetyCookieIdentity(jar).isEmpty()) {
            std::cerr << "FAIL: cookie import did not produce a login session\n"; return 1;
        }
        std::cout << "PASS: cookie file imports with a login session; no network request made\n"; return 0;
    }
    // No test sends the token beat (PassportTokenFixtures switches it on against no network).
    tiktok_passport_set_beats_enabled(false);
    try {
        PassportTokenFixtures();
        CookieAndDeviceFixtures();
        StudioVersionFixtures();
        MobileDeviceFixtures();
        DualFixtures();
        for (bool mobile : {false, true}) {
            LiveFixtures(mobile, false, false);
            LiveFixtures(mobile, true, false);
            LiveFixtures(mobile, false, true);
        }
        IOSFixtures();
        IOSPassportFixtures();
        ClientVersionsFixtures();
        MobileFrameInputFixtures();
        SigningFixtures();
        QuotaFixtures();
        LiveSafetyFixtures();
        SdkSessionStoreFixtures();
        LiveFixtures(false, false, false, "6");
        LiveFixtures(true, false, false, "6");
        LiveFixtures(true, false, false, "5", "screen_record", "1");
        LiveFixtures(true, false, false, "5", "screen_record", "2");
        LiveFixtures(true, false, false, "6", "screen_record", "2");
        Check(sdkSessionSeen, "Android LIVE requests run the SDK session and sign with its state");
        Check(androidActivations == 1, "Android activation runs once per device and run");
        GameCatalogueFixtures();
        DiscordGameProgramFixtures();
        AccountFixtures();
        CategoryFixtures();
        StreamlabsErrorFixtures();
        RoutingAndErrorFixtures();
        StudioWebcastDnsFixtures();
        DesktopRegistrationFixtures();
        CookieHeaderFixtures();
        StudioWireFixtures();
        AndroidWireFixtures();
        LoginFixtures();
        QrRecoveryFixtures();
        LiveSettingsFixtures();
        LiveStatsFixture();
        ChatFixtures();
        AnchorSocketFixtures();
        std::cout << "PASS: cookies, device envelope, desktop/mobile wire formats, create recovery, cleanup, and Android frame signatures\n";
        return 0;
    } catch (const std::exception &e) { std::cerr << "FAIL: " << e.what() << '\n'; return 1; }
}
