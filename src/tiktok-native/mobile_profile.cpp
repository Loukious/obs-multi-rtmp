#include "mobile_profile.hpp"
#include "client_versions.hpp"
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
            for (const auto &entry : earlier)
                if (!headerSdk.isEmpty() && entry.value("header_sdk_version").toString() == headerSdk) profile.remove("header_sdk");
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
    if (values.contains("resolution"))
        values["resolution"] = ttnet_resolution(values.value("resolution"));   // the app sends width*height
    for (const auto key : {"install_id", "live_studio", "live_mode", "browser_name", "browser_version",
        "browser_platform", "browser_language", "screen_width", "screen_height", "multi_stream_scene", "multi_stream_source"})
        values.remove(key);
    const auto release = tiktok_android_release();
    const QString version = profile.value("app_version").toString(release.value("app_version").toString());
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
    values["manifest_version_code"] = profile.value("manifest_version_code").toString(
        profile.value("version_code").toString(release.value("manifest_version_code").toString()));
    values["update_version_code"] = profile.value("update_version_code").toString(values["manifest_version_code"]);
    values["ttnet_version"] = profile.value("ttnet_version").toString(release.value("ttnet_version").toString());
    values["cronet_version"] = profile.value("cronet_version").toString(release.value("cronet_version").toString());
    values["ac"] = "wifi";
    values["is_pad"] = "0";
    values["app_type"] = "normal";
    values["ssmix"] = "a";
    values["abi"] = fingerprint.value("cpu_abi").toString("arm64-v8a");
    values["locale"] = "en";
    const QString regionVal = values.value("region", QStringLiteral("US"));
    if (!values.contains("sys_region")) values["sys_region"] = regionVal;
    if (!values.contains("carrier_region")) values["carrier_region"] = regionVal;
    if (!values.contains("op_region")) values["op_region"] = regionVal;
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
        int rv = 0;
        for (const auto &part : version.split('.')) rv = rv * 100 + part.toInt();
        return QStringLiteral("TikTok %1 rv:%2 (%3; iOS %4; en_US) Cronet")
            .arg(version).arg(rv).arg(device, osVersion).toUtf8();
    }
    auto build = normalized.value("manifest_version_code").toVariant().toString();
    if (build.isEmpty()) build = normalized.value("version_code").toVariant().toString();
    if (build.isEmpty()) build = tiktok_android_release().value("manifest_version_code").toString();
    return tiktok_cronet_user_agent(build, fp.value("os_version").toString("14"), fp.value("model").toString("Pixel 8"),
        fp.value("build_id").toString()).toUtf8();
}
