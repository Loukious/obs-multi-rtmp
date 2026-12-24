// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#include "zstd_dict.hpp"

#include "client_versions.hpp"
#include "live_client.hpp"
#include "sdk_session_store.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>

#include <zlib.h>
#include <zstd.h>

#include <array>
#include <mutex>

namespace {
constexpr qsizetype MaxPackageBytes = 4 * 1024 * 1024;

QByteArray Md5(const QByteArray& data) { return QCryptographicHash::hash(data, QCryptographicHash::Md5).toHex(); }

QByteArray JsonString(const QString& value)
{
    auto text = QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
    return text.mid(1, text.size() - 2);
}

quint32 Le(const QByteArray& data, qsizetype at, int bytes)
{
    quint32 value = 0;
    for (int i = bytes - 1; i >= 0; --i) value = (value << 8) | quint8(data[at + i]);
    return value;
}

// One entry of a zip archive (stored or deflated), found through the central directory.
bool ZipEntry(const QByteArray& zip, const QByteArray& name, QByteArray* out)
{
    qsizetype end = -1;
    for (qsizetype i = zip.size() - 22; i >= 0 && i >= zip.size() - 22 - 65535; --i)
        if (Le(zip, i, 4) == 0x06054b50) { end = i; break; }
    if (end < 0) return false;
    const quint32 count = Le(zip, end + 10, 2);
    qsizetype at = Le(zip, end + 16, 4);
    for (quint32 n = 0; n < count; ++n) {
        if (at + 46 > zip.size() || Le(zip, at, 4) != 0x02014b50) return false;
        const quint32 method = Le(zip, at + 10, 2), packed = Le(zip, at + 20, 4), size = Le(zip, at + 24, 4);
        const quint32 nameLength = Le(zip, at + 28, 2), extra = Le(zip, at + 30, 2), comment = Le(zip, at + 32, 2);
        const qsizetype local = Le(zip, at + 42, 4);
        if (at + 46 + nameLength > zip.size()) return false;
        if (zip.mid(at + 46, nameLength) == name) {
            if (local + 30 > zip.size() || Le(zip, local, 4) != 0x04034b50 || size > MaxPackageBytes) return false;
            const qsizetype data = local + 30 + Le(zip, local + 26, 2) + Le(zip, local + 28, 2);
            if (data + qsizetype(packed) > zip.size()) return false;
            const QByteArray stored = zip.mid(data, packed);
            if (method == 0) { *out = stored; return quint32(stored.size()) == size; }
            if (method != 8) return false;
            QByteArray inflated(qsizetype(size), '\0');
            z_stream stream{};
            if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) return false;
            stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(stored.data()));
            stream.avail_in = uInt(stored.size());
            stream.next_out = reinterpret_cast<Bytef*>(inflated.data());
            stream.avail_out = uInt(inflated.size());
            const int code = inflate(&stream, Z_FINISH);
            inflateEnd(&stream);
            if (code != Z_STREAM_END || stream.avail_out) return false;
            *out = inflated;
            return true;
        }
        at += 46 + nameLength + extra + comment;
    }
    return false;
}

QString Directory()
{
    const auto base = tiktok_sdk_session_directory();
    return base.isEmpty() ? QString() : QDir(base).filePath(QStringLiteral("gecko/") + tiktok_zstd::Channel);
}

std::shared_ptr<const TikTokZstdDictionary> LoadCached()
{
    const auto directory = Directory();
    if (directory.isEmpty()) return {};
    QFile metaFile(QDir(directory).filePath("meta.json")), modelFile(QDir(directory).filePath("zstd_dict_model.zstd"));
    if (!metaFile.open(QIODevice::ReadOnly) || !modelFile.open(QIODevice::ReadOnly)) return {};
    const auto meta = QJsonDocument::fromJson(metaFile.read(64 * 1024)).object();
    const auto model = modelFile.read(MaxPackageBytes);
    if (Md5(model) != meta.value("zstd_dict_md5").toString().toLatin1()) return {};
    auto found = std::make_shared<TikTokZstdDictionary>(meta.value("zstd_dict_version").toVariant().toString(), model,
        meta.value("package_version").toVariant().toLongLong());
    return found->valid() ? found : nullptr;
}

std::mutex dictionaryMutex;
bool dictionaryChecked = false;
std::shared_ptr<const TikTokZstdDictionary> dictionaryLoaded;
}

TikTokZstdDictionary::TikTokZstdDictionary(QString version, QByteArray data, qint64 packageVersion)
    : version_(std::move(version)), data_(std::move(data)), packageVersion_(packageVersion)
{
    ddict_ = ZSTD_createDDict(data_.constData(), size_t(data_.size()));
}

TikTokZstdDictionary::~TikTokZstdDictionary()
{
    if (ddict_) ZSTD_freeDDict(static_cast<ZSTD_DDict*>(ddict_));
}

QByteArray TikTokZstdDictionary::Decompress(const QByteArray& payload, qsizetype maxOutput, bool* ok) const
{
    *ok = false;
    if (!ddict_) return {};
    ZSTD_DCtx* context = ZSTD_createDCtx();
    if (!context) return {};
    ZSTD_DCtx_refDDict(context, static_cast<const ZSTD_DDict*>(ddict_));
    QByteArray out;
    std::array<char, 16384> buffer;
    ZSTD_inBuffer input{payload.constData(), size_t(payload.size()), 0};
    size_t code = 1;
    while (input.pos < input.size || code != 0) {
        ZSTD_outBuffer output{buffer.data(), buffer.size(), 0};
        code = ZSTD_decompressStream(context, &output, &input);
        if (ZSTD_isError(code)) break;
        out.append(buffer.data(), qsizetype(output.pos));
        if (out.size() > maxOutput) { code = 1; break; }
        if (!output.pos && input.pos == input.size) break;
    }
    ZSTD_freeDCtx(context);
    *ok = code == 0;
    return *ok ? out : QByteArray();
}

namespace tiktok_zstd {
QByteArray CheckBody(const QJsonObject& profile, const QString& deviceId, const QString& appVersion, qint64 localVersion)
{
    // CheckRequestBodyV7Model in the app's key order (Gson writes fields as declared, maps as inserted).
    const auto fingerprint = profile.value("fingerprint").toObject();
    const auto aid = profile.value("aid").toVariant().toString();
    const QByteArray version = JsonString(appVersion);
    QByteArray body = "{\"common\":{\"aid\":" + (aid.isEmpty() ? QByteArray("1233") : aid.toLatin1()) +
        ",\"app_name\":\"TikTok\",\"app_version\":" + version + ",\"device_id\":" + JsonString(deviceId) +
        ",\"device_model\":" + JsonString(fingerprint.value("model").toString()) +
        ",\"device_platform\":\"android\",\"os\":0,\"os_version\":" + JsonString(fingerprint.value("os_version").toVariant().toString()) +
        ",\"region\":" + JsonString(fingerprint.value("region").toString().toUpper()) + ",\"sdk_version\":\"1.0.0\"}";
    body += QByteArray(",\"custom\":{\"") + AccessKey + "\":{\"business_version\":" + version +
        ",\"live_resource_opt\":5,\"enable_deployment_bytecode\":1}}";
    body += QByteArray(",\"deployments\":{\"") + AccessKey + "\":{\"group_name\":[],\"target_channels\":[{\"c\":\"" + Channel + "\"}]}}";
    body += localVersion > 0 ? QByteArray(",\"local\":{\"") + AccessKey + "\":{\"" + Channel + "\":{\"l_v\":" +
        QByteArray::number(localVersion) + "}}}" : QByteArray(",\"local\":{}");
    return body + ",\"req_meta\":{\"req_type\":1,\"sync_task_id\":0}}";
}

std::optional<TikTokGeckoPackage> PackageFromReply(const QJsonObject& reply, QString* error)
{
    if (reply.value("status").toInt(-1) != 0) { if (error) *error = QStringLiteral("Gecko check failed"); return std::nullopt; }
    for (const auto& value : reply.value("data").toObject().value("packages").toArray()) {
        const auto package = value.toObject();
        if (package.value("access_key").toString() != AccessKey || package.value("channel").toString() != Channel) continue;
        const auto content = package.value("content").toObject().value("package").toObject();
        TikTokGeckoPackage result;
        result.version = package.value("package_version").toVariant().toLongLong();
        for (const auto& url : content.value("url_list").toArray()) result.urls << url.toString();
        if (result.urls.isEmpty())
            for (const auto& domain : content.value("domains").toArray())
                result.urls << QStringLiteral("https://%1%2").arg(domain.toString(), content.value("obj_path").toString());
        result.md5 = content.value("md5").toString().toLatin1();
        result.decompressMd5 = content.value("decompress_md5").toString().toLatin1();
        result.zstd = package.value("is_zstd").toInt() != 0;
        return result;
    }
    return std::nullopt;
}

QByteArray Decompress(const QByteArray& data, qsizetype maxOutput, bool* ok)
{
    *ok = false;
    ZSTD_DCtx* context = ZSTD_createDCtx();
    if (!context) return {};
    QByteArray out;
    std::array<char, 16384> buffer;
    ZSTD_inBuffer input{data.constData(), size_t(data.size()), 0};
    size_t code = 1;
    while (input.pos < input.size || code != 0) {
        ZSTD_outBuffer output{buffer.data(), buffer.size(), 0};
        code = ZSTD_decompressStream(context, &output, &input);
        if (ZSTD_isError(code)) break;
        out.append(buffer.data(), qsizetype(output.pos));
        if (out.size() > maxOutput) { code = 1; break; }
        if (!output.pos && input.pos == input.size) break;
    }
    ZSTD_freeDCtx(context);
    *ok = code == 0;
    return *ok ? out : QByteArray();
}

bool Unpack(const TikTokGeckoPackage& package, const QByteArray& data, QByteArray* model, QString* version, QByteArray* md5)
{
    if (Md5(data) != package.md5) return false;
    QByteArray archive = data;
    if (package.zstd) {
        bool ok = false;
        archive = Decompress(data, MaxPackageBytes, &ok);
        if (!ok || (!package.decompressMd5.isEmpty() && Md5(archive) != package.decompressMd5)) return false;
    }
    QByteArray conf;
    const QByteArray prefix = QByteArray(Channel) + '/';
    if (!ZipEntry(archive, prefix + "zstd_dict_model_conf.json", &conf) || !ZipEntry(archive, prefix + "zstd_dict_model.zstd", model))
        return false;
    const auto config = QJsonDocument::fromJson(conf).object();
    *md5 = config.value("zstd_dict_md5").toString().toLatin1();
    *version = config.value("zstd_dict_version").toVariant().toString();
    return !version->isEmpty() && Md5(*model) == *md5;
}
}

std::shared_ptr<const TikTokZstdDictionary> tiktok_zstd_dictionary(TikTokStudioAccountCredentials account)
{
    std::lock_guard lock(dictionaryMutex);
    if (!dictionaryLoaded) dictionaryLoaded = LoadCached();
    if (dictionaryChecked) return dictionaryLoaded;
    dictionaryChecked = true;
    const auto directory = Directory();
    if (directory.isEmpty()) return dictionaryLoaded;
    QString error;
    const auto appVersion = tiktok_android_release().value("app_version").toString();
    const auto reply = tiktok_gecko_check(account, tiktok_zstd::CheckBody(account.device_profile, account.device_id, appVersion,
        dictionaryLoaded ? dictionaryLoaded->packageVersion() : 0), &error);
    const auto package = error.isEmpty() ? tiktok_zstd::PackageFromReply(reply, &error) : std::nullopt;
    if (!package || (dictionaryLoaded && package->version == dictionaryLoaded->packageVersion())) return dictionaryLoaded;
    for (const auto& url : package->urls) {
        const auto data = tiktok_cdn_download(account, url, &error);
        QByteArray model, md5;
        QString version;
        if (data.isEmpty() || data.size() > MaxPackageBytes || !tiktok_zstd::Unpack(*package, data, &model, &version, &md5)) continue;
        QDir().mkpath(directory);
        QSaveFile modelFile(QDir(directory).filePath("zstd_dict_model.zstd")), metaFile(QDir(directory).filePath("meta.json"));
        if (!modelFile.open(QIODevice::WriteOnly) || modelFile.write(model) != model.size() || !modelFile.commit()) break;
        const QJsonObject meta{{"zstd_dict_version", version}, {"zstd_dict_md5", QString::fromLatin1(md5)},
            {"package_version", package->version}};
        if (!metaFile.open(QIODevice::WriteOnly) || metaFile.write(QJsonDocument(meta).toJson()) < 0 || !metaFile.commit()) break;
        dictionaryLoaded = LoadCached();
        break;
    }
    return dictionaryLoaded;
}
