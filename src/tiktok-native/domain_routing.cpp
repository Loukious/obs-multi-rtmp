#include "domain_routing.hpp"
#include "tiktok_studio_session.hpp"
#include "client_versions.hpp"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QRegularExpression>
#include <algorithm>

QByteArray tiktok_cookie_value(const QByteArray& jar, const QByteArray& name)
{
    for (const auto& raw : jar.split('\n')) {
        const auto line = raw.trimmed();
        if (line.startsWith('#') && !line.startsWith("#HttpOnly_")) continue;
        const auto fields = line.split('\t');
        if (fields.size() >= 7 && fields[5] == name) return fields[6];
    }
    return {};
}
QString tiktok_country_code(const QString& value)
{
    const auto country = value.trimmed().toLower();
    if (country.size() != 2) return {};
    for (auto c : country) if (c < 'a' || c > 'z') return {};
    return country;
}
namespace {
const QStringList webcast_seeds{"webcast-normal.tiktokv.com", "webcast.tiktokv.com", "webcast16-normal.tiktokv.com"};
const QString webcast_bootstrap = QStringLiteral("webcast-boot.tiktokv.com");

QString cookie(const TikTokStudioAccountCredentials& account, const char* name) { return QString::fromUtf8(tiktok_cookie_value(account.cookie_jar, name)).trimmed().toLower(); }
bool european(const TikTokStudioAccountCredentials& account) {
    static const QStringList countries = QStringLiteral("at be bg ch cy cz de dk ee es fi fr gb gr hr hu ie is it li lt lu lv mt nl no pl pt ro se si sk").split(' ');
    return cookie(account, "tt-target-idc").startsWith("eu") || countries.contains(cookie(account, "store-country-code"));
}
QString studio_dispatch_region(const TikTokStudioAccountCredentials& account)
{
    const auto idc = cookie(account, "store-idc");
    if (idc == "alisg" || idc == "c-alisg") return {};
    if (idc == "us-eastred" || idc == "useastred" || idc.startsWith("no")) return "eu";
    if (idc.startsWith("useast")) return "us";
    if (european(account)) return "eu";
    if (idc.isEmpty() && (cookie(account, "tt-target-idc").startsWith("useast") ||
                          cookie(account, "store-country-code") == "us")) return "us";
    return {};
}
QString canonical_host(QString host) {
    host = host.trimmed().toLower();
    static const QRegularExpression hostname(QStringLiteral("^[a-z0-9]+(?:[a-z0-9.-]*[a-z0-9])?$"));
    if (!hostname.match(host).hasMatch() || !is_tiktok_session_host(host)) return {};
    for (const QString& prefix : {QStringLiteral("webcast16-normal-"), QStringLiteral("api16-normal-"), QStringLiteral("webcast16-ws-")})
        if (host.startsWith(prefix + "alisg.")) return prefix + "c-alisg.tiktokv.com";
    return host;
}
QString region_host(const TikTokStudioAccountCredentials& account) {
    const auto region = account.mobile ? QString{} : studio_dispatch_region(account);
    if (region == "eu" || (region.isEmpty() && european(account))) return "webcast16-normal-no1a.tiktokv.eu";
    if (region == "us" || cookie(account, "store-country-code") == "us" || cookie(account, "tt-target-idc").startsWith("useast")) return "webcast16-normal-useast5.tiktokv.us";
    return {};
}
QString resolve(QString host, const TikTokDispatchMaps& maps) {
    host = canonical_host(host);
    QStringList visited{host};
    for (int hop = 0; hop < 8; ++hop) {
        QString next;
        for (const auto& map : maps) if (map.contains(host)) { next = map.value(host); break; }
        if (next.isEmpty() || visited.contains(next)) break;
        visited.push_back(next); host = next;
    }
    return host;
}
}
QString tiktok_authenticated_host(const TikTokStudioAccountCredentials& account, bool api)
{
    auto segment = cookie(account, "store-idc");
    if (segment.isEmpty()) return {};
    if (segment == "alisg") segment = "c-alisg";
    static const QRegularExpression idc(QStringLiteral("^[a-z0-9]+(?:-[a-z0-9]+)*$"));
    if (!idc.match(segment).hasMatch()) return {};
    const QString suffix = segment == "c-alisg" ? "tiktokv.com" : segment.startsWith("useast") ? "tiktokv.us" :
        segment.startsWith("no") || european(account) ? "tiktokv.eu" : "tiktokv.com";
    return canonical_host((api ? "api16-normal-" : "webcast16-normal-") + segment + '.' + suffix);
}
QString tiktok_resolve_host(const QString& host, const TikTokDispatchMaps& maps) { return resolve(host, maps); }
TikTokDispatchMaps tiktok_dispatch_maps(const QJsonObject& response)
{
    QList<QJsonObject> actions;
    for (auto value : response.value("data").toObject().value("ttnet_dispatch_actions").toArray())
        if (value.isObject()) actions.push_back(value.toObject());
    std::stable_sort(actions.begin(), actions.end(), [](const auto& a, const auto& b) { return a.value("act_priority").toVariant().toInt() < b.value("act_priority").toVariant().toInt(); });
    TikTokDispatchMaps result;
    for (const auto& action : actions) {
        QMap<QString, QString> map;
        const auto strategy = action.value("param").toObject().value("strategy_info").toObject();
        for (auto it = strategy.begin(); it != strategy.end(); ++it) {
            if (!it.value().isString()) continue; // Load-balancing candidate arrays are not final IDC rewrites.
            const auto source = canonical_host(it.key()), target = canonical_host(it.value().toString());
            if (!source.isEmpty() && !target.isEmpty()) map.insert(source, target);
        }
        if (!map.isEmpty()) result.push_back(map);
    }
    return result;
}
QStringList tiktok_host_candidates(const TikTokStudioAccountCredentials& account, bool api, const TikTokDispatchMaps& maps,
                                   bool include_dns_fallbacks)
{
    QStringList result;
    const auto authenticated = tiktok_authenticated_host(account, api);
    if (api) {
        result << authenticated;
        if (authenticated.isEmpty()) result << resolve("api.tiktokv.com", maps);
        for (const char* host : {"api16-normal-c-alisg.tiktokv.com", "api16-normal-no1a.tiktokv.eu", "api16-normal-useast8.tiktokv.us", "api16-normal-useast5.tiktokv.us"}) result << resolve(host, maps);
    } else if (account.mobile) {
        result << authenticated;
        if (authenticated.isEmpty() || include_dns_fallbacks)
            for (const auto& seed : webcast_seeds) result << resolve(seed, maps);
        result << region_host(account);
    } else {
        for (const auto& seed : webcast_seeds) {
            const auto host = resolve(seed, maps);
            if (host == seed || !host.startsWith("webcast")) continue;
            result << host;
            if (!include_dns_fallbacks) break;
        }
        if (result.isEmpty()) {
            const auto idc = cookie(account, "store-idc");
            static const QStringList known_idcs{"alisg", "c-alisg", "no1a", "useast5", "useast8"};
            if (known_idcs.contains(idc)) result << authenticated;
        }
        result << region_host(account);
        result.removeAll(QString{});
        if (result.isEmpty()) result << webcast_bootstrap;
    }
    if (!api && include_dns_fallbacks) result << webcast_bootstrap << webcast_seeds;
    result.removeAll(QString()); result.removeDuplicates(); return result;
}
QStringList tiktok_dispatch_endpoints(const TikTokStudioAccountCredentials& account)
{
    QStringList endpoints;
    // TikTok iOS's TTNet asks its own TNC host (AWEAppURLConfiguration firstHostForTTNetwork).
    if (account.mobile && mobile_is_ios(account.device_profile)) return {QString::fromLatin1(TikTokIosTncEndpoint)};
    const auto region = account.mobile ? QString{} : studio_dispatch_region(account);
    if (region == "eu") {
        endpoints << "https://tnc16-normal-no1a.tiktokv.eu/get_domains/v4/"
                  << "https://tnc16-normal-useastred.tiktokv.eu/get_domains/v4/";
    } else if (region == "us") {
        endpoints << "https://tnc16-normal-useast8.tiktokv.us/get_domains/v4/"
                  << "https://tnc16-normal-useast5.tiktokv.us/get_domains/v4/";
    }
    endpoints << "https://tnc0-normal-alisg.tiktokv.com/get_domains/v4/"
              << "https://tnc16-platform-useast1a.tiktokv.com/get_domains/v4/"
              << "https://tnc16-platform-alisg.tiktokv.com/get_domains/v4/";
    return endpoints;
}
QByteArray tiktok_dispatch_cookie_header(const TikTokStudioAccountCredentials& account)
{
    if (account.mobile) return {};
    QByteArray routing_jar;
    for (const auto& line : account.cookie_jar.split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() < 7) continue;
        const auto& name = fields[5];
        if (name == "store-idc" || name == "tt-target-idc" || name == "store-country-code")
            routing_jar += line + '\n';
    }
    return tiktok_session_cookie_header(routing_jar);
}
TikTokParams tiktok_dispatch_params(const TikTokStudioAccountCredentials& account)
{
    TikTokParams params;
    if (account.mobile && mobile_is_ios(account.device_profile)) return ios_tnc_params(account);   // the app's own query
    if (account.mobile) {
        for (const auto& entry : mobile_request_params(account, {}))
            if (QStringList{"aid", "device_id", "iid", "device_platform", "version_code", "version_name", "ttnet_version", "cronet_version"}.contains(entry.first)) params.push_back(entry);
        if (!mobile_is_ios(account.device_profile)) {
            // TTNet's own config request names its network stack (webcast requests do not).
            const auto release = tiktok_android_release();
            const auto profile = mobile_profile_defaults(account.device_profile);
            for (const auto key : {"ttnet_version", "cronet_version"})
                params.push_back({QString::fromLatin1(key), profile.value(key).toString(release.value(key).toString())});
        }
    } else params = {{"aid", "8311"}, {"ttwebview_version", "1130022001"}, {"device_platform", "win"}, {"tnc_src", "6"}, {"version_code", account.live_studio_version}};
    auto device = tiktok_cookie_value(account.cookie_jar, "device_id");
    if (device.isEmpty()) device = tiktok_cookie_value(account.cookie_jar, "ttwid");
    if (!device.isEmpty() && (!account.mobile || account.device_id.isEmpty())) {
        params.removeIf([](const auto& entry) { return entry.first == "device_id"; });
        params.push_back({"device_id", QString::fromUtf8(device)});
    }
    const auto region = cookie(account, "store-country-code");
    if (!region.isEmpty()) params.push_back({"region", region});
    return params;
}
QByteArray tiktok_routing_cache_key(const TikTokStudioAccountCredentials& account)
{
    const bool ios = account.mobile && mobile_is_ios(account.device_profile);
    QByteArray identity = account.mobile ? (ios ? "ios" : "mobile") : "studio";
    // An iOS registration can issue a new install ID mid-run; TNC's answer does not depend on it.
    identity += '\0' + account.device_id.toUtf8() + '\0' + (ios ? QByteArray() : account.install_id.toUtf8());
    identity += '\0' + (account.mobile ? account.device_profile.value("app_version").toString().toUtf8() : account.live_studio_version.toUtf8());
    for (const char* name : {"sessionid", "sessionid_ss", "sid_guard", "sid_tt", "uid_tt", "uid_tt_ss", "store-idc", "store-country-code", "tt-target-idc"}) identity += '\0' + tiktok_cookie_value(account.cookie_jar, name);
    return QCryptographicHash::hash(identity, QCryptographicHash::Sha256);
}
QByteArray tiktok_region_cache_key(const TikTokStudioAccountCredentials& account)
{
    // Account checks can precede device registration. The same login/client
    // must keep its discovered region when the new device IDs are assigned.
    QByteArray identity = account.mobile ? (mobile_is_ios(account.device_profile) ? "ios" : "mobile") : "studio";
    for (const char* name : {"sessionid", "sessionid_ss", "sid_guard", "sid_tt", "uid_tt", "uid_tt_ss"})
        identity += '\0' + tiktok_cookie_value(account.cookie_jar, name);
    return QCryptographicHash::hash(identity, QCryptographicHash::Sha256);
}
