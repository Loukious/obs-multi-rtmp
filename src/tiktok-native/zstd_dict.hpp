// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include "tiktok_studio_account.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>

// The LIVE IM zstd dictionary, fetched through Gecko as TikTok 48.3.3 does. The app's LIVE SDK asks for
// compress=zstd_dict once its Gecko resource live_im_push_compress_zstd_dict is on the device, and for
// gzip until then. Gecko's v7 package check names a zstd-compressed zip on TikTok's CDN holding
// zstd_dict_model.zstd and zstd_dict_model_conf.json; the download is kept in the plugin's config
// directory with its package version, which later checks report as the local version.
class TikTokZstdDictionary {
public:
    TikTokZstdDictionary(QString version, QByteArray data, qint64 packageVersion);
    ~TikTokZstdDictionary();
    TikTokZstdDictionary(const TikTokZstdDictionary&) = delete;
    TikTokZstdDictionary& operator=(const TikTokZstdDictionary&) = delete;
    [[nodiscard]] bool valid() const { return ddict_ != nullptr; }
    [[nodiscard]] const QString& version() const { return version_; }
    [[nodiscard]] qint64 packageVersion() const { return packageVersion_; }
    // Empty with *ok false when the payload cannot be decoded within maxOutput bytes.
    QByteArray Decompress(const QByteArray& payload, qsizetype maxOutput, bool* ok) const;
private:
    QString version_;
    QByteArray data_;
    qint64 packageVersion_ = 0;
    void* ddict_ = nullptr;
};

struct TikTokGeckoPackage {
    qint64 version = 0;
    QStringList urls;
    QByteArray md5, decompressMd5;
    bool zstd = false;
};

namespace tiktok_zstd {
inline constexpr char AccessKey[] = "365b20e8f6c343df1eff65214a0e3e74";
inline constexpr char Channel[] = "live_im_push_compress_zstd_dict";
QByteArray CheckBody(const QJsonObject& profile, const QString& deviceId, const QString& appVersion, qint64 localVersion);
// The dictionary package from a Gecko v7 reply; nullopt when the local version is current. *error on failure.
std::optional<TikTokGeckoPackage> PackageFromReply(const QJsonObject& reply, QString* error);
// Verify a download and return the dictionary and its version.
bool Unpack(const TikTokGeckoPackage& package, const QByteArray& data, QByteArray* model, QString* version, QByteArray* md5);
QByteArray Decompress(const QByteArray& data, qsizetype maxOutput, bool* ok);   // a plain zstd frame
}

// The cached dictionary after one Gecko check per OBS session (never fails: null means ask for gzip).
std::shared_ptr<const TikTokZstdDictionary> tiktok_zstd_dictionary(TikTokStudioAccountCredentials account);
