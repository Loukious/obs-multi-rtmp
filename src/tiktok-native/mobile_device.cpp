#include "mobile_device.hpp"
#include "mobile_profile.hpp"
#include "client_versions.hpp"
#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonDocument>
#include <QLocale>
#include <QMap>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTimeZone>
#include <QUrlQuery>
#include <QUuid>
#include <stdexcept>
#ifdef _WIN32
#include <Windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonCryptor.h>
#else
#include <openssl/evp.h>
#endif

namespace {
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
QJsonObject object(const QJsonObject& parent, const char* name) {
    require(!parent.contains(name) || parent.value(name).isObject(), "Android profile fields must be objects.");
    return parent.value(name).toObject();
}
QByteArray random_bytes(int count) {
    QByteArray result(count, Qt::Uninitialized);
    for (auto& byte : result) byte = char(QRandomGenerator::system()->generate() & 255);
    return result;
}
QString uuid() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
void merge(QJsonObject& to, const QJsonObject& from) {
    for (auto it = from.begin(); it != from.end(); ++it)
        if (!it.value().isNull() && it.value() != QJsonValue(QString())) to[it.key()] = it.value();
}
bool valid_id(const QString& value) {
    return QRegularExpression("^[0-9]+$").match(value).hasMatch() && value.contains(QRegularExpression("[1-9]"));
}
QByteArray aes_cbc(const QByteArray& raw, const QByteArray& key, QByteArray iv) {
    QByteArray result(raw.size() + 16, Qt::Uninitialized);
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_KEY_HANDLE handle = nullptr;
    ULONG length = 0;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0;
    if (ok) ok = BCryptSetProperty(algorithm, BCRYPT_CHAINING_MODE,
        reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)), sizeof(BCRYPT_CHAIN_MODE_CBC), 0) >= 0;
    if (ok) ok = BCryptGenerateSymmetricKey(algorithm, &handle, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(key.constData())), ULONG(key.size()), 0) >= 0;
    if (ok) ok = BCryptEncrypt(handle, reinterpret_cast<PUCHAR>(const_cast<char*>(raw.constData())), ULONG(raw.size()),
        nullptr, reinterpret_cast<PUCHAR>(iv.data()), ULONG(iv.size()), reinterpret_cast<PUCHAR>(result.data()),
        ULONG(result.size()), &length, BCRYPT_BLOCK_PADDING) >= 0;
    if (handle) BCryptDestroyKey(handle);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    require(ok, "Could not encrypt Android registration.");
    result.resize(length);
#elif defined(__APPLE__)
    size_t length = 0;
    require(CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding, key.constData(), key.size(),
        iv.constData(), raw.constData(), raw.size(), result.data(), result.size(), &length) == kCCSuccess,
        "Could not encrypt Android registration.");
    result.resize(length);
#else
    auto context = EVP_CIPHER_CTX_new();
    require(context, "Could not create Android encryption context.");
    int length = 0, tail = 0;
    const bool ok = EVP_EncryptInit_ex(context, EVP_aes_128_cbc(), nullptr,
        reinterpret_cast<const unsigned char*>(key.constData()), reinterpret_cast<const unsigned char*>(iv.constData())) == 1 &&
        EVP_EncryptUpdate(context, reinterpret_cast<unsigned char*>(result.data()), &length,
            reinterpret_cast<const unsigned char*>(raw.constData()), int(raw.size())) == 1 &&
        EVP_EncryptFinal_ex(context, reinterpret_cast<unsigned char*>(result.data()) + length, &tail) == 1;
    EVP_CIPHER_CTX_free(context);
    require(ok, "Could not encrypt Android registration.");
    result.resize(length + tail);
#endif
    return result;
}
QByteArray gzip(const QByteArray& raw) {
    const auto compressed = qCompress(raw, 6);
    require(compressed.size() >= 10, "Could not compress Android registration.");
    QByteArray result = QByteArray::fromHex("1f8b0800000000000000");
    result += compressed.mid(6, compressed.size() - 10);
    quint32 crc = 0xffffffffu;
    for (const auto byte : raw) {
        crc ^= static_cast<unsigned char>(byte);
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    for (auto value : {~crc, quint32(raw.size())})
        for (int i = 0; i < 4; ++i) result += char(value >> (i * 8));
    return result;
}
}

QJsonObject complete_mobile_device_profile(QJsonObject profile) {
    if (mobile_is_ios(profile)) {
        profile = mobile_profile_defaults(profile);
        profile["identity_platform"] = "ios";
        if (!profile.contains("aid")) profile["aid"] = "1233";
        auto ids = object(profile, "identifiers");
        for (const auto key : {"cdid", "vendor_id"}) {
            if (ids.value(key).toString().isEmpty()) ids[key] = uuid().toUpper();
            require(!QUuid(ids.value(key).toString()).isNull(), "Invalid iOS installation UUID.");
        }
        auto saved = object(profile, "fingerprint");
        const bool ipad = profile.value("mobile_platform").toString() == "ipad";
        QJsonObject fp{{"model", ipad ? "iPad14,8" : "iPhone15,4"}, {"model_display_name", ipad ? "iPad Air 11-inch (M2)" : "iPhone 15"},
            {"os_version", "18.0"}, {"resolution", ipad ? "1640*2360" : "1179*2556"}, {"language", "en"}, {"region", "US"},
            {"timezone_name", "Etc/UTC"}, {"tz_offset", 0}, {"access", "wifi"}};
        merge(fp, saved); profile["fingerprint"] = fp; profile["identifiers"] = ids;
        auto context = profile.value("header_sdk").toObject();
        if (context.value("os_version").toString().isEmpty()) context["os_version"] = fp.value("os_version");
        profile["header_sdk"] = context;
        return profile;
    }
    profile = mobile_profile_defaults(profile);
    // Each model's current release (December 2026), from Google's OTA metadata, Samsung's
    // November firmware (S911BXXSAGZK4) and OnePlus's OxygenOS 17 OTA.
    const QList<QJsonObject> presets{
        {{"model", "Pixel 8"}, {"brand", "google"}, {"manufacturer", "Google"}, {"os_version", "17"}, {"os_api", "37"}, {"build_id", "CP4A.261205.008.B2"}, {"resolution", "2400x1080"}, {"dpi", "420"}},
        {{"model", "Pixel 7"}, {"brand", "google"}, {"manufacturer", "Google"}, {"os_version", "17"}, {"os_api", "37"}, {"build_id", "CP4A.261205.008.B2"}, {"resolution", "2400x1080"}, {"dpi", "420"}},
        {{"model", "SM-S911B"}, {"brand", "samsung"}, {"manufacturer", "samsung"}, {"os_version", "17"}, {"os_api", "37"}, {"build_id", "CP2A.260605.016"}, {"resolution", "2340x1080"}, {"dpi", "420"}},
        {{"model", "CPH2583"}, {"brand", "OnePlus"}, {"manufacturer", "OnePlus"}, {"os_version", "17"}, {"os_api", "37"}, {"build_id", "CP2A.260605.016"}, {"resolution", "3168x1440"}, {"dpi", "560"}}
    };
    auto saved = object(profile, "fingerprint");
    // Devices created from the earlier presets (that OS, no build ID) take the update on their
    // next start, as the phone would; imported or edited OS values stay.
    static const QHash<QString, QStringList> earlierPresetOs{{"Pixel 8", {"14", "34"}}, {"Pixel 7", {"13", "33"}},
        {"SM-S911B", {"13", "33"}}, {"CPH2583", {"14", "34"}}};
    const auto earlier = earlierPresetOs.value(saved.value("model").toString());
    if (!earlier.isEmpty() && saved.value("build_id").toString().isEmpty() &&
        saved.value("os_version").toVariant().toString() == earlier.at(0) &&
        saved.value("os_api").toVariant().toString() == earlier.at(1))
        for (const auto key : {"os_version", "os_api", "build_id"}) saved.remove(key);
    auto fingerprint = presets.at(QRandomGenerator::system()->bounded(presets.size()));
    for (const auto& preset : presets) if (preset.value("model") == saved.value("model")) fingerprint = preset;
    const int tzOffset = QDateTime::currentDateTime().offsetFromUtc();
    const QString tzName = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    const QString localeCountry = QLocale::system().name().section(QLatin1Char('_'), 1, 1).toUpper();
    const QString region = localeCountry.size() == 2 ? localeCountry : QStringLiteral("US");
    const QJsonObject systemZone{
        {"timezone", QString::number(tzOffset / 3600)},
        {"timezone_name", tzName.isEmpty() ? QStringLiteral("Etc/UTC") : tzName},
        {"tz_offset", tzOffset},
        {"region", region},
    };
    merge(fingerprint, systemZone);
    fingerprint["cpu_abi"] = "arm64-v8a"; fingerprint["language"] = "en";
    merge(fingerprint, saved);
    auto ids = object(profile, "identifiers");
    if (ids.value("android_id").toString().isEmpty()) ids["android_id"] = QString::fromLatin1(random_bytes(8).toHex());
    if (ids.value("openudid").toString().isEmpty()) ids["openudid"] = ids.value("android_id");
    for (const auto key : {"clientudid", "cdid"}) if (ids.value(key).toString().isEmpty()) ids[key] = uuid();
    profile["identifiers"] = ids; profile["fingerprint"] = fingerprint;
    if (!profile.contains("aid")) profile["aid"] = "1233";
    if (!profile.contains("apk_first_install_time")) profile["apk_first_install_time"] = QDateTime::currentMSecsSinceEpoch();
    return profile;
}

QByteArray encrypt_mobile_registration(const QByteArray& raw, QByteArray seed) {
    require(!raw.isEmpty() && raw.size() <= 256 * 1024, "Android encryption input must be 1..256 KiB.");
    if (seed.isEmpty()) seed = random_bytes(32);
    require(seed.size() == 32, "Android encryption seed must be 32 bytes.");
    const auto hash = [](const QByteArray& data) { return QCryptographicHash::hash(data, QCryptographicHash::Sha512); };
    const auto material = hash(hash(seed) + QByteArray::fromHex(
        "4dd4c2e6b83162090e52b3c7a6733ba41cb2462b829ab58a196b39db57177524f"
        "49baf7f08e8d68d26a72e37c1a95a2f1f05a51892aef2949732b62a38aadd58"));
    return QByteArray::fromHex("746305100000") + seed + aes_cbc(hash(raw) + raw, material.left(16), material.mid(16, 16));
}

MobileRegistrationRequest prepare_mobile_registration(const QJsonObject& profile, qint64 timestampMs, QString requestId, const QByteArray& seed) {
    if (mobile_is_ios(profile)) {
        const auto local = complete_mobile_device_profile(profile);
        const auto fp = object(local, "fingerprint"), ids = object(local, "identifiers");
        const auto version = local.value("app_version").toString();
        require(QRegularExpression("^[0-9]+\\.[0-9]+\\.[0-9]+$").match(version).hasMatch(), "Invalid iOS app version.");
        require(local.value("aid").toVariant().toString() == "1233", "iOS registration requires aid 1233.");
        for (const auto key : {"model", "os_version", "resolution", "language", "timezone_name", "region"})
            require(!fp.value(key).toString().trimmed().isEmpty(), "Incomplete iOS hardware profile.");
        const auto offset = fp.value("tz_offset");
        require(offset.isDouble() && offset.toDouble() == offset.toInt() && offset.toInt() >= -50400 && offset.toInt() <= 50400, "Invalid iOS timezone offset.");
        const auto channel = local.value("channel").toString();
        QJsonObject header{{"aid", 1233}, {"app_name", "musical_ly"}, {"package", "com.zhiliaoapp.musically"},
            {"channel", channel}, {"app_version", version}, {"sdk_version", 272}, {"os", "iOS"},
            {"os_version", fp.value("os_version")}, {"device_model", fp.value("model")}, {"model_display_name", fp.value("model_display_name")},
            {"display_name", "TikTok"}, {"resolution", fp.value("resolution")}, {"language", fp.value("language")}, {"access", fp.value("access")},
            {"region", fp.value("region")}, {"app_region", fp.value("region")}, {"app_language", fp.value("language")},
            {"timezone", offset.toInt() / 3600}, {"tz_name", fp.value("timezone_name")}, {"tz_offset", offset},
            {"cdid", ids.value("cdid")}, {"user_agent", QString::fromUtf8(mobile_user_agent(local))}, {"is_jailbroken", false}, {"is_upgrade_user", false}};
        if (!local.value("disable_idfv").toBool()) header["vendor_id"] = ids.value("vendor_id");
        if (local.contains("disable_idfa") && !local.value("disable_idfa").toBool() && ids.contains("idfa")) {
            require(!QUuid(ids.value("idfa").toString()).isNull(), "Invalid iOS advertising UUID.");
            header["idfa"] = ids.value("idfa"); header["auth_status"] = 3;
        }
        for (const auto name : {"device_id", "install_id"}) {
            const auto id = local.value(name).toVariant().toString();
            if (!id.isEmpty() && id != "0") { require(valid_id(id), "Invalid iOS registration ID."); header[name] = id; }
        }
        const auto token = object(local, "registration").value("device_token").toString();
        if (!token.isEmpty()) header["device_token"] = token;
        for (const auto key : {"carrier", "carrier_region", "mcc_mnc"}) if (fp.contains(key)) header[key] = fp.value(key);
        const auto options = object(local, "registration_options");
        const auto host = options.value("host").toString("log-va.tiktokv.com");
        const auto encoding = options.value("encoding").toString("ttencrypt");
        require(host == "log-va.tiktokv.com" || host == "api.tiktokv.com", "Unsupported iOS registration host.");
        require(encoding == "json" || encoding == "ttencrypt", "Unsupported iOS registration encoding.");
        QMap<QString, QString> query{{"aid", "1233"}, {"device_id", local.value("device_id").toString().isEmpty() ? QStringLiteral("0") : local.value("device_id").toString()}, {"is_activated", "0"},
            {"device_platform", local.value("mobile_platform").toString()}, {"channel", channel}, {"app_name", "musical_ly"},
            {"version_code", version}, {"os_version", fp.value("os_version").toString()}};
        if (header.contains("vendor_id")) query["vid"] = ids.value("vendor_id").toString();
        if (header.contains("install_id")) query["iid"] = header.value("install_id").toString();
        const auto raw = QJsonDocument(QJsonObject{{"header", header}, {"magic_tag", "ss_app_log"}}).toJson(QJsonDocument::Compact);
        require(raw.size() <= 32768, "iOS registration payload exceeds 32 KiB.");
        MobileRegistrationRequest request;
        request.headers = {{"content-type", "application/json; encoding=utf-8"}, {"accept", "application/json"}, {"connection", "keep-alive"}};
        request.body = raw;
        if (encoding == "ttencrypt") {
            request.body = encrypt_mobile_registration(gzip(raw), seed);
            query["tt_data"] = "a"; request.headers[0].second = "application/octet-stream;tt-data=a";
            request.headers.append({"x-ss-stub", QCryptographicHash::hash(request.body, QCryptographicHash::Md5).toHex()});
        }
        QUrlQuery params; for (auto it = query.begin(); it != query.end(); ++it) params.addQueryItem(it.key(), it.value());
        request.url = QUrl("https://" + host + "/service/2/device_register/"); request.url.setQuery(params);
        return request;
    }
    const auto ids = object(profile, "identifiers"), fp = object(profile, "fingerprint");
    require(profile.value("aid").toVariant().toString() == "1233", "Android registration requires aid 1233.");
    require(QRegularExpression("^[0-9a-fA-F]{16}$").match(ids.value("android_id").toString()).hasMatch(), "Invalid Android ID.");
    for (const auto name : {"clientudid", "cdid"}) require(!QUuid(ids.value(name).toString()).isNull(), "Invalid Android installation UUID.");
    for (const auto name : {"model", "brand", "os_version", "os_api"}) require(!fp.value(name).toVariant().toString().trimmed().isEmpty(), "Incomplete Android hardware profile.");
    bool validApi = false;
    const int osApi = fp.value("os_api").toVariant().toString().toInt(&validApi);
    require(validApi && osApi >= 1 && osApi <= 100, "Invalid Android API level.");
    const auto release = tiktok_android_release();
    const auto version = profile.value("app_version").toString(release.value("app_version").toString());
    require(QRegularExpression("^[0-9]+\\.[0-9]+\\.[0-9]+$").match(version).hasMatch(), "Invalid Android app version.");
    qint64 versionCode = 0;
    for (const auto& part : version.split('.')) { require(part.size() <= 3, "Invalid Android app version."); versionCode = versionCode * 100 + part.toInt(); }
    bool validBuild = true;
    const auto build = profile.contains("version_code") ? profile.value("version_code").toVariant().toString().toLongLong(&validBuild)
        : release.value("manifest_version_code").toString().toLongLong();
    const auto applog = tiktok_applog_version(version);
    require(validBuild && build > 0, "Invalid Android build code.");
    if (timestampMs < 0) timestampMs = QDateTime::currentMSecsSinceEpoch();
    if (requestId.isEmpty()) requestId = uuid();
    require(!QUuid(requestId).isNull(), "Invalid Android registration request ID.");
    QJsonObject header{{"aid", 1233}, {"app_name", "musical_ly"}, {"package", "com.zhiliaoapp.musically"},
        {"channel", "googleplay"}, {"not_request_sender", 1}, {"app_version", version}, {"version_code", versionCode},
        {"update_version_code", build}, {"manifest_version_code", build}, {"device_platform", "android"},
        {"os", "Android"}, {"os_version", fp.value("os_version")}, {"os_api", osApi},
        {"device_model", fp.value("model")}, {"device_brand", fp.value("brand")},
        {"openudid", ids.value("openudid")}, {"clientudid", ids.value("clientudid")}, {"cdid", ids.value("cdid")},
        {"git_hash", applog.git_hash}, {"sdk_version_code", applog.sdk_version_code}, {"sdk_target_version", 30}, {"sdk_version", applog.sdk_version},
        {"sdk_flavor", "i18nInner"}, {"guest_mode", 0}, {"is_system_app", 0}, {"req_id", requestId},
        {"apk_first_install_time", profile.value("apk_first_install_time")}};
    for (const auto name : {"device_id", "install_id"}) {
        const auto value = profile.value(name).toVariant().toString();
        if (!value.isEmpty()) { require(valid_id(value), "Invalid Android device or install ID."); header[name] = value; }
    }
    const QList<QPair<QString, QString>> fields{{"manufacturer", "device_manufacturer"}, {"cpu_abi", "cpu_abi"},
        {"resolution", "resolution"}, {"dpi", "density_dpi"}, {"language", "language"}, {"timezone", "timezone"},
        {"tz_offset", "tz_offset"}, {"rom", "rom"}, {"rom_version", "rom_version"}};
    for (const auto& [from, to] : fields) if (fp.contains(from)) header[to] = fp.value(from);
    const auto registration = object(profile, "registration");
    if (registration.contains("ssid")) header["ssid"] = registration.value("ssid");
    QMap<QString, QString> query{{"aid", "1233"}, {"app_version", version}, {"req_id", requestId},
        {"device_platform", "android"}, {"version_code", QString::number(versionCode)}};
    if (header.contains("device_id")) query["device_id"] = header.value("device_id").toString();
    const auto options = object(profile, "registration_options");
    const auto extraHeader = object(options, "header"), extraQuery = object(options, "query");
    for (auto it = extraHeader.begin(); it != extraHeader.end(); ++it) {
        require(!header.contains(it.key()) || header.value(it.key()) == it.value(), "Android registration header conflicts with profile.");
        header[it.key()] = it.value();
    }
    for (auto it = extraQuery.begin(); it != extraQuery.end(); ++it) {
        const auto value = it.value().toVariant().toString();
        require((!query.contains(it.key()) || query.value(it.key()) == value) && it.key() != "tt_data" && it.key() != "tt_info", "Android registration query conflicts with profile.");
        query[it.key()] = value;
    }
    const auto host = options.value("host").toString("log-va.tiktokv.com"), encoding = options.value("encoding").toString("ttencrypt");
    require(QStringList{"log-va.tiktokv.com", "api.tiktokv.com", "aggr32-normal.tiktokv.com", "api-boot.tiktokv.com"}.contains(host), "Unsupported Android registration host.");
    require(QStringList{"ttencrypt", "gzip", "json-gzip", "json"}.contains(encoding), "Unsupported Android registration encoding.");
    const auto raw = QJsonDocument(QJsonObject{{"header", header}, {"magic_tag", "ss_app_log"}, {"_gen_time", timestampMs}}).toJson(QJsonDocument::Compact);
    require(raw.size() <= 32768, "Android registration payload exceeds 32 KiB.");
    MobileRegistrationRequest request;
    request.body = encoding == "json" ? raw : encoding == "ttencrypt" ? encrypt_mobile_registration(gzip(raw), seed) : gzip(raw);
    // CurlSession advertises only the response encodings supported by its libcurl build.
    request.headers = {{"content-type", "application/json; charset=utf-8"},
        {"accept", "application/json"}, {"x-tt-request-tag", header.contains("device_id") && header.contains("install_id") ? "t=0;n=0" : "t=0;n=1"},
        {"x-ss-stub", QCryptographicHash::hash(encoding == "json-gzip" ? raw : request.body, QCryptographicHash::Md5).toHex()}};
    if (encoding == "gzip") { query["tt_data"] = "a"; request.headers[0].second = "application/octet-stream;tt-data=a"; }
    if (encoding == "json-gzip") request.headers.append(QPair<QByteArray, QByteArray>{"x-bd-content-encoding", "gzip"});
    if (encoding == "json" || encoding == "json-gzip") request.headers.append({"x-ss-req-ticket", QByteArray::number(timestampMs)});
    QUrlQuery params;
    for (auto it = query.begin(); it != query.end(); ++it) params.addQueryItem(it.key(), it.value());
    request.url = QUrl("https://" + host + "/service/2/device_register/"); request.url.setQuery(params);
    return request;
}

QJsonObject parse_mobile_registration(const QJsonObject& response) {
    const auto data = response.contains("data") ? object(response, "data") : response;
    QJsonObject result;
    for (const auto name : {QStringLiteral("device_id"), QStringLiteral("install_id")}) {
        auto value = data.value(name + "_str");
        if (value.isUndefined() || value.isNull() || value == QJsonValue(QString())) value = data.value(name);
        require(!value.isDouble() || value == QJsonValue(value.toInteger(-1)), "Mobile registration returned a non-integer ID.");
        const QString id = value.isString() ? value.toString().trimmed() : value.isDouble() ? QString::number(value.toInteger(-1)) : QString();
        require(valid_id(id), "TikTok did not issue valid Android device/install IDs. Refresh to retry, or enter valid IDs manually.");
        result[name] = id;
    }
    QJsonObject registration;
    for (const auto name : {"device_token", "ssid", "cd", "new_user"}) if (data.contains(name)) registration[name] = data.value(name);
    result["registration"] = registration;
    return result;
}

QByteArray ios_activation_query(const QJsonObject& profile, bool activated) {
    const auto local = complete_mobile_device_profile(profile);
    const auto fp = local.value("fingerprint").toObject(), ids = local.value("identifiers").toObject();
    QList<QPair<QString, QString>> fields;
    if (!local.value("install_id").toString().isEmpty()) fields.append({"iid", local.value("install_id").toString()});
    QString channel = local.value("channel").toString("App Store");
    if (channel == QLatin1String("TestFlight_online")) channel = QStringLiteral("App Store");
    fields += QList<QPair<QString, QString>>{{"channel", channel}, {"app_name", "musical_ly"}, {"aid", "1233"},
        {"version_code", local.value("app_version").toString("46.5.0")}, {"device_platform", local.value("mobile_platform").toString()},
        {"os_version", fp.value("os_version").toString()}};
    if (!local.value("disable_idfv").toBool() && !ids.value("vendor_id").toString().isEmpty())
        fields.append({"vid", ids.value("vendor_id").toString()});
    if (!local.value("device_id").toString().isEmpty()) fields.append({"device_id", local.value("device_id").toString()});
    const int offset = fp.value("tz_offset").toInt();
    fields += QList<QPair<QString, QString>>{{"device_token", local.value("registration").toObject().value("device_token").toString()},
        {"mcc_mnc", fp.value("mcc_mnc").toString()}, {"ac", "wifi"}, {"timezone", QString::number(offset / 3600)},
        {"is_upgrade_user", "0"}};
    QByteArray query;
    for (const auto& [name, value] : fields) {
        if (!query.isEmpty()) query += '&';
        query += name.toUtf8() + '=' + QUrl::toPercentEncoding(value, "!$&'()*+,;=:@/");
    }
    return query + "&is_activated=" + (activated ? "1" : "0");
}

IosDsignRequest prepare_ios_dsign(const QJsonObject& profile, const QJsonObject& values, const QString& scene, int fromError,
    const QByteArray& seed) {
    const auto local = complete_mobile_device_profile(profile);
    const auto fp = local.value("fingerprint").toObject(), ids = local.value("identifiers").toObject();
    const auto sha = [](const QByteArray& text) { return QCryptographicHash::hash(text, QCryptographicHash::Sha256).toHex(); };
    // NSJSONSerialization's text ('/' as '\/'); the keys keep the order the app's dictionary literal lists them in.
    const auto str = [](const QString& value) {
        QByteArray out = "\"";
        for (const char c : value.toUtf8()) {
            if (c == '"' || c == '\\') out += '\\';
            if (c == '/') out += '\\';
            out += c;
        }
        return out + "\"";
    };
    const QString model = fp.value("model").toString();
    QByteArray json = "{\"device_id\":" + str(local.value("device_id").toString()) + ",\"install_id\":" +
        str(local.value("install_id").toString()) + ",\"aid\":1233,\"app_version\":" + str(local.value("app_version").toString()) +
        ",\"os\":\"iOS\",\"model\":" + str(model) + ",\"properties_version\":\"ios-1.0\",\"device_properties\":{" +
        "\"disk_mount_id\":\"" + sha(values.value("snapshot").toString().toUtf8()) + "\",\"device_model\":\"" + sha(model.toUtf8()) +
        "\",\"disk_size\":\"" + sha(QByteArray::number(values.value("disk_size").toInteger())) + "\",\"memory_size\":\"" +
        sha(QByteArray::number(values.value("memory_size").toInteger())) + "\",\"resolution\":\"" +
        sha(fp.value("resolution").toString().toUtf8()) + "\"}";
    if (!local.value("disable_idfv").toBool() && !ids.value("vendor_id").toString().isEmpty())
        json += ",\"clientudid\":" + str(ids.value("vendor_id").toString());
    json += "}";
    IosDsignRequest request;
    request.json = json;
    request.body = encrypt_mobile_registration(gzip(json), seed);
    request.query = {{"tt_data", "a"}, {"from", scene}};
    if (fromError >= 0) request.query.append({"from_error", QString::number(fromError)});
    request.headers = {{"Content-Type", "application/octet-stream;tt-data=a"}, {"Accept", "application/json"},
        {"Connection", "keep-alive"}, {"aid", "1233"}, {"x-tt-request-tag", "t=0;n=0"}};
    return request;
}

namespace {
// Android's Base64.encode(data, URL_SAFE): padded, with a newline after every 76 characters and at the end.
QByteArray android_base64(const QByteArray& data) {
    const auto text = data.toBase64(QByteArray::Base64UrlEncoding);
    QByteArray result;
    for (qsizetype at = 0; at < text.size(); at += 76) result += text.mid(at, 76) + '\n';
    return result;
}

// TimeZone.getRawOffset() in hours as a Java float prints it (standard time, so no daylight saving).
QString raw_offset_hours(const QJsonObject& fp) {
    const QTimeZone zone(fp.value("timezone_name").toString().toUtf8());
    double hours = zone.isValid() ? zone.standardTimeOffset(QDateTime::currentDateTimeUtc()) / 3600.0
        : fp.value("timezone").toVariant().toDouble();
    hours = qBound(-12.0, hours, 12.0);
    QString text = QString::number(hours, 'g', 7);
    if (!text.contains('.')) text += ".0";
    return text;
}
}

MobileActivationRequest prepare_mobile_activation(const QJsonObject& profile, const QJsonObject& deviceState, qint64 nowMs,
    QString requestId, const QByteArray& seed) {
    const auto ids = object(profile, "identifiers"), fp = object(profile, "fingerprint");
    const auto release = tiktok_android_release();
    const auto version = profile.value("app_version").toString(release.value("app_version").toString());
    require(QRegularExpression("^[0-9]+\\.[0-9]+\\.[0-9]+$").match(version).hasMatch(), "Invalid Android app version.");
    qint64 versionCode = 0;
    for (const auto& part : version.split('.')) versionCode = versionCode * 100 + part.toInt();
    const auto build = profile.contains("version_code") ? profile.value("version_code").toVariant().toString()
        : release.value("manifest_version_code").toString();
    const auto manifest = profile.contains("manifest_version_code") ? profile.value("manifest_version_code").toVariant().toString() : build;
    const auto update = profile.contains("update_version_code") ? profile.value("update_version_code").toVariant().toString() : build;
    const auto aid = profile.value("aid").toVariant().toString().isEmpty() ? QStringLiteral("1233") : profile.value("aid").toVariant().toString();
    const auto deviceId = profile.value("device_id").toVariant().toString();
    if (nowMs < 0) nowMs = QDateTime::currentMSecsSinceEpoch();
    if (requestId.isEmpty()) requestId = uuid();
    const auto value = [](const QJsonObject& from, const char* name) { return from.value(name).toVariant().toString(); };
    // AppLog's common parameters, then what the activation adds.
    QList<QPair<QString, QString>> inner{{"device_platform", "android"}, {"os", "android"}, {"ssmix", "a"},
        {"_rticket", QString::number(nowMs)}, {"cdid", value(ids, "cdid")}, {"channel", "googleplay"}, {"aid", aid},
        {"app_name", "musical_ly"}, {"version_code", QString::number(versionCode)}, {"version_name", version},
        {"manifest_version_code", manifest}, {"update_version_code", update},
        {"resolution", ttnet_resolution(value(fp, "resolution"))}, {"dpi", value(fp, "dpi")},
        {"device_type", value(fp, "model")}, {"device_brand", value(fp, "brand")},
        {"language", value(fp, "language").isEmpty() ? QStringLiteral("en") : value(fp, "language")},
        {"os_api", value(fp, "os_api")}, {"os_version", value(fp, "os_version").left(10)}, {"ac", "wifi"},
        {"iid", value(profile, "install_id")}, {"device_id", deviceId}, {"openudid", value(ids, "openudid")},
        {"req_id", requestId}, {"timezone", raw_offset_hours(fp)},
        {"package", "com.zhiliaoapp.musically"}, {"real_package_name", "com.zhiliaoapp.musically"}};
    if (!value(deviceState, "sim_operator").isEmpty())
        inner += QList<QPair<QString, QString>>{{"mcc_mnc", value(deviceState, "sim_operator")}, {"sim_region", value(fp, "region").toLower()}};
    if (const auto boot = deviceState.value("boot_time").toVariant().toLongLong(); boot > 0)
        // currentTimeMillis() - elapsedRealtime(): the boot time, give or take the call's few milliseconds.
        inner.append({"custom_bt", QString::number(boot * 1000 + QRandomGenerator::global()->bounded(10))});
    // Uri.getQuery(): the query decoded, so the encrypted text has plain values.
    QByteArray text;
    for (const auto& [name, item] : inner)
        if (!item.isEmpty()) text += (text.isEmpty() ? "" : "&") + name.toUtf8() + '=' + item.toUtf8();
    const auto host = object(profile, "registration_options").value("host").toString("log-va.tiktokv.com");
    return {QStringLiteral("https://") + host + "/service/2/app_alert_check/",
        {{"aid", aid}, {"device_id", deviceId}, {"tt_info", QString::fromLatin1(android_base64(encrypt_mobile_registration(gzip(text), seed)))}}};
}
