#include "mobile_profile.hpp"
#include "client_versions.hpp"
#include "sdk_session_store.hpp"
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QRandomGenerator>
#include <QTimeZone>
#include <stdexcept>

namespace {
QString MobileWebcastSdkVersion(const QJsonObject& profile, bool ios)
{
    const auto override = profile.value("request_params").toObject().value("webcast_sdk_version")
        .toVariant().toString().trimmed();
    if (!override.isEmpty()) return override;
    const auto version = profile.value("app_version").toString();
    // The LIVE SDK has its own version series, independent of the app build.
    if (ios) return version == "46.5.0" ? QStringLiteral("4560") : QString{};
    const auto published = tiktok_android_release_value(version, "webcast_sdk_version");
    if (!published.isEmpty()) return published;
    return version == "48.0.4" ? QStringLiteral("4710") : QString{};
}
}

bool mobile_is_ios(const QJsonObject &profile)
{
    const auto platform = profile.value("mobile_platform").toString("android");
    if (platform != "android" && platform != "iphone" && platform != "ipad")
        throw std::runtime_error("Mobile platform must be Android, iPhone, or iPad.");
    return platform != "android";
}

QJsonObject mobile_profile_defaults(QJsonObject profile)
{
    if (mobile_is_ios(profile)) {
        if (!profile.contains("app_version")) profile["app_version"] = "46.5.0";
        // The App Store build's channel (the analysed IPA, a TestFlight build, says TestFlight_online).
        if (!profile.contains("channel") || profile.value("channel").toString() == "TestFlight_online")
            profile["channel"] = "App Store";
        for (const auto key : {"header_sdk", "frame_sdk"}) {
            auto context = profile.value(key).toObject();
            if (context.value("sdk_version").toString().endsWith("-android") || context.contains("rk_k")) context = {};
            if (!context.contains("sdk_version")) context["sdk_version"] = "v05.02.09-ov-iOS";
            if (QString::fromLatin1(key) == "frame_sdk") {
                if (!context.contains("metadata_identifier")) context["metadata_identifier"] = "";
                if (!context.contains("metadata_field6")) context["metadata_field6"] = 1;
                if (!context.contains("metadata_field7")) context["metadata_field7"] = 4;
            } else if (!context.contains("os_version")) context["os_version"] = profile.value("fingerprint").toObject().value("os_version");
            profile[key] = context;
        }
    } else {
        // Profiles on a release this plugin or the API published follow the API's
        // current release, keeping installation identifiers. Versions a user
        // entered are left alone.
        const auto release = tiktok_android_release();
        const auto earlier = tiktok_earlier_android_releases();
        const auto current = release.value("app_version").toString();
        const auto build = release.value("manifest_version_code").toString();
        bool published = !profile.contains("app_version");
        for (const auto &entry : earlier)
            published = published || entry.value("app_version").toString() == profile.value("app_version").toVariant().toString();
        if (published) {
            profile["app_version"] = current;
            profile["version_code"] = build;
            for (const auto key : {"manifest_version_code", "update_version_code"})
                if (profile.contains(key)) profile[key] = build;
        }
        if (profile.value("app_version").toString() == current) {
            for (const auto key : {"ttnet_version", "cronet_version"}) {
                bool earlierValue = !profile.contains(key);
                for (const auto &entry : earlier)
                    earlierValue = earlierValue || (entry.contains(key) && entry.value(key) == profile.value(key));
                if (earlierValue) profile[key] = release.value(key);
            }
            // Old captured header state cannot be promoted into a new SDK session.
            const auto headerSdk = profile.value("header_sdk").toObject().value("sdk_version").toString();
            // (An earlier release can ship the current SDK: 48.2.4 and 48.3.3 share v05.03.05.)
            for (const auto &entry : earlier)
                if (!headerSdk.isEmpty() && entry.value("header_sdk_version").toString() == headerSdk &&
                    headerSdk != release.value("header_sdk_version").toString())
                    profile.remove("header_sdk");
        }
        if (!profile.contains("version_code")) profile["version_code"] = build;
    }
    return profile;
}

QJsonObject switch_mobile_platform(QJsonObject profile, const QString &platform)
{
    mobile_is_ios(QJsonObject{{"mobile_platform", platform}});
    const auto current = profile.value("mobile_platform").toString("android");
    if (current == platform) return mobile_profile_defaults(profile);
    auto profiles = profile.take("platform_profiles").toObject();
    profiles[current] = profile;
    auto next = profiles.take(platform).toObject();
    next["mobile_platform"] = platform;
    next["platform_profiles"] = profiles;
    return mobile_profile_defaults(next);
}

QJsonObject mobile_header_context(const QJsonObject &profile)
{
    return mobile_profile_defaults(profile).value("header_sdk").toObject();
}

TikTokParams mobile_request_params(const TikTokStudioAccountCredentials &account, const QString &country)
{
    QMap<QString, QString> values;
    const auto profile = mobile_profile_defaults(account.device_profile);
    const bool ios = mobile_is_ios(profile);
    const auto webcastSdk = MobileWebcastSdkVersion(profile, ios);
    if (ios) return ios_common_params(account, country, false);   // the LIVE SDK's set: see signed_request
    // TikTok 48.3.3's common webcast parameters, in the order the app appends them (after a request's
    // own ones, see android_param_order). It sends no cdid, openudid, android_id, clientudid,
    // ttnet_version or cronet_version on these requests.
    const auto fingerprint = profile.value("fingerprint").toObject();
    const auto release = tiktok_android_release();
    const QString version = profile.value("app_version").toString(release.value("app_version").toString());
    int code = 0;
    for (const auto &part : version.split('.')) code = code * 100 + part.toInt();
    const QString manifest = profile.value("manifest_version_code").toString(
        profile.value("version_code").toString(release.value("manifest_version_code").toString()));
    const QString region = fingerprint.value("region").toString().toUpper();
    const QString sim = tiktok_saved_sdk_session(account.device_id).value("device_state").toObject().value("sim_operator").toString();
    const auto now = QDateTime::currentDateTimeUtc();
    const QTimeZone zone(fingerprint.value("timezone_name").toString().toUtf8());
    const auto installMs = profile.value("apk_first_install_time").toVariant().toLongLong();
    const QList<QPair<QString, QString>> common{
        {"device_platform", "android"}, {"os", "android"}, {"ssmix", "a"},
        {"_rticket", QString::number(now.toMSecsSinceEpoch())}, {"channel", "googleplay"}, {"aid", "1233"},
        {"app_name", "musical_ly"}, {"version_code", QString::number(code)}, {"version_name", version},
        {"manifest_version_code", manifest},
        {"update_version_code", profile.value("update_version_code").toString(manifest)}, {"ab_version", version},
        {"resolution", ttnet_resolution(fingerprint.value("resolution").toVariant().toString())},
        {"dpi", fingerprint.value("dpi").toVariant().toString()}, {"device_type", fingerprint.value("model").toString()},
        {"device_brand", fingerprint.value("brand").toString()}, {"language", "en"},
        {"os_api", fingerprint.value("os_api").toVariant().toString()},
        {"os_version", fingerprint.value("os_version").toVariant().toString()}, {"ac", "wifi"}, {"is_pad", "0"},
        {"current_region", region}, {"app_type", "normal"}, {"sys_region", region},
        {"last_install_time", installMs > 0 ? QString::number(installMs / 1000) : QString()}, {"mcc_mnc", sim},
        {"timezone_name", fingerprint.value("timezone_name").toString()}, {"carrier_region_v2", sim.left(3)},
        {"residence", region}, {"app_language", "en"}, {"carrier_region", sim.isEmpty() ? QString() : region},
        {"timezone_offset", QString::number(zone.isValid() ? zone.offsetFromUtc(now) : fingerprint.value("tz_offset").toVariant().toInt())},
        {"host_abi", fingerprint.value("cpu_abi").toString("arm64-v8a")}, {"locale", "en"}, {"content_language", "en,"},
        {"ac2", "wifi5g"}, {"uoo", "0"}, {"op_region", region}, {"build_number", version}, {"region", region},
        {"ts", QString::number(now.toSecsSinceEpoch())}, {"iid", account.install_id}, {"device_id", account.device_id},
        {"webcast_sdk_version", webcastSdk}, {"webcast_language", "en"},
        {"webcast_locale", region.isEmpty() ? QStringLiteral("en") : "en_" + region},
        {"effect_sdk_version", release.value("effect_sdk_version").toString()},
        {"current_network_quality_info", android_network_quality(account.device_id)}};
    TikTokParams result;
    for (const auto &[name, value] : common)
        if (!value.isEmpty()) result.append({name, value});
    // Saved capture extras, and the region the user chose, keep their place or follow the common ones.
    const auto put = [&](const QString &name, const QString &value) {
        for (auto &entry : result) if (entry.first == name) { entry.second = value; return; }
        result.append({name, value});
    };
    const auto extras = profile.value("request_params").toObject();
    for (auto it = extras.begin(); it != extras.end(); ++it)
        if (!QStringList{"install_id", "live_studio", "live_mode", "browser_name", "browser_version", "browser_platform",
                "browser_language", "screen_width", "screen_height", "multi_stream_scene", "multi_stream_source",
                "webcast_sdk_version", "priority_region"}.contains(it.key()))
            put(it.key(), it.value().toVariant().toString());
    if (!country.isEmpty()) put("priority_region", country);
    return result;
}

TikTokParams ios_common_params(const TikTokStudioAccountCredentials &account, const QString &region, bool webcast)
{
    const auto profile = mobile_profile_defaults(account.device_profile);
    const auto fp = profile.value("fingerprint").toObject(), ids = profile.value("identifiers").toObject();
    const QString version = profile.value("app_version").toString("46.5.0");
    const QString language = fp.value("language").toString("en");
    const QString account_region = region.toUpper();
    const QString zone_name = fp.value("timezone_name").toString("Etc/UTC");
    const QTimeZone zone(zone_name.toUtf8());
    int width = 0;
    for (const auto &part : fp.value("resolution").toString().split('*'))
        if (part.toInt() > 0 && (width == 0 || part.toInt() < width)) width = part.toInt();
    QString channel = profile.value("channel").toString("App Store");
    if (channel == QLatin1String("TestFlight_online")) channel = QStringLiteral("App Store");
    TikTokParams p{{"channel", channel}, {"app_name", "musical_ly"}, {"aid", "1233"}, {"version_code", version}};
    if (version == QLatin1String("46.5.0")) p.append(qMakePair(QStringLiteral("build_number"), QStringLiteral("465010")));   // CFBundleVersion
    p += TikTokParams{{"device_platform", profile.value("mobile_platform").toString()},
        {"os_version", fp.value("os_version").toString("18.0")}, {"device_type", fp.value("model").toString()},
        {"os_api", "18"}, {"screen_width", width > 0 ? QString::number(width) : QString()}, {"app_version", version},
        {"mcc_mnc", fp.value("mcc_mnc").toString()}, {"language", language},
        {"sys_region", fp.value("region").toString("US").toUpper()}};
    if (!fp.value("carrier_region").toString().isEmpty()) p.append({"carrier_region", fp.value("carrier_region").toString().toUpper()});
    if (!account_region.isEmpty()) p.append({"op_region", account_region});
    p.append(qMakePair(QStringLiteral("ac"), QStringLiteral("wifi")));
    if (!account.install_id.isEmpty()) p.append({"iid", account.install_id});
    p += TikTokParams{{"device_id", account.device_id}, {"cdid", ids.value("cdid").toString()}, {"app_language", language},
        {"locale", language}, {"tz_name", zone_name},
        {"tz_offset", QString::number(zone.isValid() ? zone.offsetFromUtc(QDateTime::currentDateTimeUtc()) : fp.value("tz_offset").toInt())},
        {"account_region", account_region}, {"residence", account_region}, {"current_region", account_region}, {"uoo", "1"},
        {"content_language", ""}};
    if (!profile.value("disable_idfv").toBool() && !ids.value("vendor_id").toString().isEmpty())
        p.append({"idfv", ids.value("vendor_id").toString()});
    if (webcast) {
        const QString sdk = MobileWebcastSdkVersion(profile, true);
        if (!sdk.isEmpty()) p.append({"webcast_sdk_version", sdk});
        p += TikTokParams{{"pass-route", "0"}, {"pass-region", "0"}, {"effect_sdk_version", "22.0.0"},
            {"webcast_language", language}, {"webcast_locale", language},
            {"current_network_quality_info", android_network_quality(account.device_id)}};
    }
    return p;
}

QByteArray ios_query(const TikTokParams &params)
{
    QByteArray query;
    for (const auto &[name, value] : params) {
        if (!query.isEmpty()) query += '&';
        query += name.toUtf8() + '=' + (name == QLatin1String("current_network_quality_info")
            ? QUrl::toPercentEncoding(value) : QUrl::toPercentEncoding(value, "!$'()*+,;:@/?"));
    }
    return query;
}

bool ios_foreign_param(const QString &name)
{
    static const QStringList foreign{"version_name", "manifest_version_code", "update_version_code", "ttnet_version",
        "cronet_version", "android_id", "clientudid", "device_brand", "resolution", "dpi", "live_mode", "install_id",
        "live_studio", "multi_stream_scene", "multi_stream_source", "priority_region", "timezone_name", "vid",
        "device_token", "webcast_sdk_version", "os", "ssmix", "_rticket", "ts", "host_abi", "region", "js_sdk_version",
        "timezone_offset", "ab_version", "webcast_locale", "webcast_language", "current_network_quality_info",
        "effect_sdk_version", "pass-route", "pass-region", "screen_height", "browser_language", "browser_platform",
        "browser_name", "browser_version"};
    return foreign.contains(name);
}

TikTokParams ios_tnc_params(const TikTokStudioAccountCredentials &account)
{
    const auto common = ios_common_params(account, {}, false);
    const auto value = [&](const QString &key) {
        for (const auto &[name, item] : common) if (name == key) return item;
        return QString{};
    };
    TikTokParams p;
    for (const auto key : {"aid", "device_id", "device_platform", "version_code", "channel", "region", "sys_region",
             "carrier_region", "update_version_code", "user_id", "ac", "device_type", "app_name", "os_version"}) {
        const QString item = value(QString::fromLatin1(key));
        if (item.isEmpty()) continue;
        const bool lower = QByteArray(key).contains("region");
        p.append({QString::fromLatin1(key), lower ? item.toLower() : item});
    }
    p += TikTokParams{{"cronet_version", "3a9f3ddf_2026-06-25"}, {"ttnet_version", "4.2.243.24-tiktok"}};
    return p;
}

// current_network_quality_info: TTNet's estimate of the network, good home Wi-Fi, steady within a run.
QString android_network_quality(const QString &device_id)
{
    static QMutex mutex;
    static QHash<QString, QString> values;
    QMutexLocker lock(&mutex);
    auto &value = values[device_id];
    if (value.isEmpty()) {
        auto *random = QRandomGenerator::global();
        const int rtt = random->bounded(18, 46);
        value = QStringLiteral("{\"tcp_rtt\":%1,\"quic_rtt\":%1,\"http_rtt\":%2,\"downstream_throughput_kbps\":%3,"
            "\"quic_send_loss_rate\":-1,\"quic_receive_loss_rate\":-1,\"net_effective_connection_type\":8,"
            "\"video_download_speed\":%4}").arg(rtt).arg(rtt + random->bounded(0, 4))
            .arg(random->bounded(9000, 24001)).arg(random->bounded(2500, 7501));
    }
    return value;
}

// A request's own parameters first, then the common ones in the order TikTok 48.3.3 appends them.
TikTokParams android_param_order(const TikTokParams &params)
{
    static const QStringList order{"device_platform", "os", "ssmix", "_rticket", "channel", "aid", "app_name",
        "version_code", "version_name", "manifest_version_code", "update_version_code", "ab_version", "resolution", "dpi",
        "device_type", "device_brand", "language", "os_api", "os_version", "ac", "is_pad", "current_region", "app_type",
        "sys_region", "last_install_time", "mcc_mnc", "timezone_name", "carrier_region_v2", "residence", "app_language",
        "carrier_region", "timezone_offset", "host_abi", "locale", "content_language", "ac2", "uoo", "op_region",
        "build_number", "region", "ts", "iid", "device_id", "webcast_sdk_version", "webcast_language", "webcast_locale",
        "effect_sdk_version", "current_network_quality_info"};
    // Only requests carrying the common set (AppLog's activation builds its own short query).
    if (std::none_of(params.begin(), params.end(), [](const auto &entry) { return entry.first == "device_platform"; }))
        return params;
    TikTokParams result;
    for (const auto &entry : params) if (!order.contains(entry.first)) result.append(entry);
    for (const auto &name : order)
        for (const auto &entry : params) if (entry.first == name) { result.append(entry); break; }
    return result;
}

TikTokParams mobile_create_form(const QString &title, const QString &topic_id, const QString &game_id,
    const QJsonObject &profile, bool mature, qint64 timestamp_ms, bool dual_layout, const TikTokLiveSettings& settings)
{
    const bool ios = mobile_is_ios(profile);
    if (ios && dual_layout) throw std::runtime_error("iOS supports single-canvas LIVE only.");
    if (ios && profile.value("broadcast_type").toString("video") == "screen_record" &&
        profile.value("orientation").toVariant().toString() != "1" && profile.value("orientation").toVariant().toString() != "2")
        throw std::runtime_error("iOS gaming orientation must be portrait or landscape.");
    TikTokParams form{{"title", title.trimmed().isEmpty() ? "LIVE" : title.trimmed()}, {"cover_uri", ""},
        {"hashtag_id", topic_id}, {"gen_replay", "true"},
        {"age_restricted", mature ? "4" : "0"}, {"live_agreement", "0"}, {"game", ""}, {"tags", ""},
        {"has_commerce_goods", "false"}, {"deco_list", ""}, {"hold_living_room", "1"},
        {"create_source", "0"}, {"chat_l_2", "1"},
        {"timestamp", QString::number(timestamp_ms)}};
    if (!ios) {
        if (profile.value("broadcast_type").toString("video") == "video") {
            form.append(QPair<QString, QString>{"probe_recommend_resolution", "0"});
            form.append(QPair<QString, QString>{"is_user_select", "0"});
        }
        const TikTokParams androidCommon{
            {"optout_gift_gallery", "false"}, {"chat_sub_only_auth", "2"},
            {"transaction_history", "0"}, {"shopping_ranking", "0"}, {"friend_rank_switch", "0"},
            {"live_sub_only", "0"}, {"disable_preview_sub_only", "0"},
            {"star_comment_switch", "false"}, {"grant_group", "0"}, {"grant_level", "0"},
            {"star_comment_qualification", "false"}, {"live_sub_only_use_music", "0"},
            {"allow_preview_duration_exp", "0"}, {"live_sub_only_tier", "0"}, {"live_sub_only_month", "0"},
            {"event_id", "0"}, {"mobile_binded", "0"}, {"mobile_validated", "0"},
            {"screenshot_cover_status", "0"}, {"spam_comments", "1"},
            {"community_flagged_chat_auth", "2"}, {"community_flagged_chat_review_auth", "2"},
            {"enigma_whisper", "2"}, {"caption", "0"}, {"group_chat_id", "0"},
            {"enable_http_dns", "0"}, {"mute_duration", "0"}, {"comment_tray_switch", "1"},
            {"account_level_age_restricted", "0"}, {"multi_guest_group_chat_auto_approve", "0"},
            {"is_gps_enabled", "false"}, {"enable_stream_translation", "false"},
            {"ai_beauty_usage_state", "0"}, {"ai_beauty_agree_state", "0"},
        };
        form += androidCommon;
    }
    if (profile.value("broadcast_type").toString("video") == "screen_record") {
        form.append(QPair<QString, QString>{"screen_shot", "1"});
        if (!ios) form.append(QPair<QString, QString>{"live_room_mode", "4"});
        form.append({"orientation", profile.value("orientation").toVariant().toString()});
        form.append({"game_tag_id", topic_id == "5" && !game_id.isEmpty() ? game_id : QStringLiteral("0")});
    }
    if (dual_layout && profile.value("broadcast_type").toString("video") == "video") {
        form.append(QPair<QString, QString>{"live_studio", "1"});
        form.append(QPair<QString, QString>{"multi_stream_scene", "1"});
        form.append(QPair<QString, QString>{"multi_stream_source", "1"});
    }
    if (ios) {
        for (auto &entry : form) {
            if (entry.first == "live_agreement") entry.second = "1";
            if (entry.first == "timestamp") entry.second = QString::number(double(timestamp_ms), 'f', 6);
        }
        form.append(QPair<QString, QString>{"live_type_str", profile.value("broadcast_type").toString("video") == "screen_record" ? "screen_share" : "video_live"});
        form.append(QPair<QString, QString>{"expected_start_time", QString::number(timestamp_ms)});
    }
    form += tiktok_live_settings_fields(settings, true);
    return form;
}

QJsonObject mobile_frame_context(const QJsonObject &profile)
{
    const auto saved = mobile_profile_defaults(profile).value("frame_sdk").toObject();
    // The live app's registry holds the "*" rule 229 (version 1008), which matches
    // /live/ms/framesign: collection succeeds (field 7 = 3) with one evidence record.
    // field 7 = 4 with no evidence is only the empty-registry fixture state.
    // Profiles saved by older builds (or the GUI) carry that fixture default, or the 47.1.4
    // version, verbatim; neither was a user choice, so both are upgraded like an empty context.
    const QJsonObject current{{"sdk_version", "v05.03.05-ov-android"}, {"rk_k", 0},
        {"metadata_field6", 270088}, {"metadata_field7", 3}, {"captured_rule_1008", true}};
    QJsonObject previous = current;
    previous["sdk_version"] = "v05.03.01-ov-android";
    QJsonObject fixtureDefault = previous;
    fixtureDefault["metadata_field7"] = 4;
    fixtureDefault["captured_rule_1008"] = false;
    return saved.isEmpty() || saved == previous || saved == fixtureDefault ? current : saved;
}

// The screen size as the app's request parameters carry it: width*height (profile "2400x1080" -> "1080*2400").
QString ttnet_resolution(const QString &value)
{
    const auto split = value.indexOf('x');
    return split < 0 ? value : value.mid(split + 1) + '*' + value.left(split);
}

QByteArray mobile_user_agent(const QJsonObject &profile)
{
    const auto normalized = mobile_profile_defaults(profile);
    const auto explicitUa = normalized.value("user_agent").toString().trimmed();
    if (!explicitUa.isEmpty()) return explicitUa.toUtf8();
    const auto fp = normalized.value("fingerprint").toObject();
    const auto version = normalized.value("app_version").toString();
    if (mobile_is_ios(normalized)) {
        const auto platform = normalized.value("mobile_platform").toString("iphone");
        const auto device = platform == "ipad" ? QStringLiteral("iPad") : QStringLiteral("iPhone");
        const auto osVersion = fp.value("os_version").toString("17.6.1");
        // TTNetworkManagerChromium's defaultUserAgentString: rv: is CFBundleVersion (465010 for 46.5.0), then
        // UIDevice's model, iOS version and the locale identifier.
        const QString build = version == QLatin1String("46.5.0") ? QStringLiteral("465010") : QString{};
        const QString shown = build.isEmpty() || build == version ? version : version + QStringLiteral(" rv:") + build;
        const QString locale = fp.value("language").toString("en") + QLatin1Char('_') + fp.value("region").toString("US");
        return QStringLiteral("TikTok %1 (%2; iOS %3; %4) Cronet").arg(shown, device, osVersion, locale).toUtf8();
    }
    auto build = normalized.value("manifest_version_code").toVariant().toString();
    if (build.isEmpty()) build = normalized.value("version_code").toVariant().toString();
    if (build.isEmpty()) build = tiktok_android_release().value("manifest_version_code").toString();
    return tiktok_cronet_user_agent(build, fp.value("os_version").toString("14"), fp.value("model").toString("Pixel 8"),
        fp.value("build_id").toString()).toUtf8();
}
