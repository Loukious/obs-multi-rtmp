#include "mobile_profile.hpp"
#include <QMap>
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
    if (version == "47.9.3") return "4700";
    if (version == "48.0.4") return "4710";
    return {};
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
        if (!profile.contains("channel")) profile["channel"] = "TestFlight_online";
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
        const QList<QPair<QString, QPair<QString, QString>>> upgrades{
            {"app_version", {"47.1.4", "47.9.3"}}, {"version_code", {"2024701040", "2024709030"}},
            {"ttnet_version", {"4.2.243.64-tiktok", "4.2.243.66-tiktok"}},
            {"cronet_version", {"eeeffe19_2026-08-31", "093e42e6_2026-09-28"}}};
        for (const auto &[key, versions] : upgrades)
            if (!profile.contains(key) || profile.value(key).toVariant().toString() == versions.first) profile[key] = versions.second;
        for (const auto key : {"manifest_version_code", "update_version_code"})
            if (profile.value(key).toVariant().toString() == "2024701040") profile[key] = "2024709030";
        if (profile.value("header_sdk").toObject().value("sdk_version").toString() == "v05.03.01-ov-android") profile.remove("header_sdk");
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
    if (ios) {
        const auto version = profile.value("app_version").toString();
        int code = 0;
        for (const auto &part : version.split('.')) code = code * 100 + part.toInt();
        const auto fp = profile.value("fingerprint").toObject(), ids = profile.value("identifiers").toObject();
        values = {{"aid", "1233"}, {"app_name", "musical_ly"}, {"channel", profile.value("channel").toString()},
            {"device_platform", profile.value("mobile_platform").toString()}, {"version_name", version}, {"version_code", QString::number(code)},
            {"device_id", account.device_id}, {"iid", account.install_id}, {"language", "en"}, {"app_language", "en"}, {"webcast_language", "en"}};
        for (const auto key : {"os_version", "timezone_name"}) if (fp.contains(key)) values[key] = fp.value(key).toString();
        if (!profile.value("disable_idfv").toBool() && ids.contains("vendor_id")) values["vid"] = ids.value("vendor_id").toString();
        const auto token = profile.value("registration").toObject().value("device_token").toString();
        if (!token.isEmpty()) values["device_token"] = token;
        if (!country.isEmpty()) values["priority_region"] = country;
        if (!webcastSdk.isEmpty()) values["webcast_sdk_version"] = webcastSdk;
        TikTokParams result;
        for (auto it = values.begin(); it != values.end(); ++it) result.append({it.key(), it.value()});
        return result;
    }
    const auto extras = profile.value("request_params").toObject();
    for (auto it = extras.begin(); it != extras.end(); ++it)
        values[it.key()] = it.value().toVariant().toString();
    const auto fingerprint = profile.value("fingerprint").toObject();
    const auto identifiers = profile.value("identifiers").toObject();
    const QList<QPair<QString, QString>> names{{"model", "device_type"}, {"brand", "device_brand"},
        {"os_version", "os_version"}, {"os_api", "os_api"}, {"resolution", "resolution"},
        {"dpi", "dpi"}, {"timezone_name", "timezone_name"}, {"region", "region"},
        {"android_id", "android_id"}, {"clientudid", "clientudid"}};
    for (const auto &[source, dest] : names) {
        auto value = fingerprint.value(source).toVariant().toString();
        if (value.isEmpty()) value = identifiers.value(source).toVariant().toString();
        if (!value.isEmpty()) values[dest] = value;
    }
    for (const auto key : {"install_id", "live_studio", "live_mode", "browser_name", "browser_version",
        "browser_platform", "browser_language", "screen_width", "screen_height", "multi_stream_scene", "multi_stream_source"})
        values.remove(key);
    const QString version = profile.value("app_version").toString("47.9.3");
    int code = 0;
    for (const auto &part : version.split('.')) code = code * 100 + part.toInt();
    values["aid"] = "1233";
    values["device_id"] = account.device_id;
    values["iid"] = account.install_id;
    values["device_platform"] = "android";
    values["app_name"] = "musical_ly";
    values["channel"] = "googleplay";
    values["version_name"] = version;
    values["version_code"] = QString::number(code);
    values["manifest_version_code"] = profile.value("manifest_version_code").toString(profile.value("version_code").toString("2024709030"));
    values["update_version_code"] = profile.value("update_version_code").toString(values["manifest_version_code"]);
    values["ttnet_version"] = profile.value("ttnet_version").toString("4.2.243.66-tiktok");
    values["cronet_version"] = profile.value("cronet_version").toString("093e42e6_2026-09-28");
    values.remove("webcast_sdk_version");
    if (!webcastSdk.isEmpty()) values["webcast_sdk_version"] = webcastSdk;
    values["language"] = values["app_language"] = values["webcast_language"] = "en";
    if (!country.isEmpty()) values["priority_region"] = country;
    else values.remove("priority_region");
    TikTokParams result;
    for (auto it = values.begin(); it != values.end(); ++it) result.append({it.key(), it.value()});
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
    return saved.isEmpty() ? QJsonObject{{"sdk_version", "v05.03.01-ov-android"}, {"rk_k", 0},
        {"metadata_field6", 270088}, {"metadata_field7", 4}, {"captured_rule_1008", false}} : saved;
}

QByteArray mobile_user_agent(const QJsonObject &profile)
{
    const auto normalized = mobile_profile_defaults(profile);
    const auto platform = normalized.value("mobile_platform").toString("android");
    const auto name = platform == "ipad" ? "iPad" : platform == "iphone" ? "iPhone" : "Android";
    return normalized.value("user_agent").toString("TikTok/" + normalized.value("app_version").toString() + " (" + name + ")").toUtf8();
}
