#pragma once
#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QUrl>

// Native Android and iOS TTInstall profiles and the shared ttEncrypt codec.
// Registration goes directly to TikTok, without the signing service.
QJsonObject complete_mobile_device_profile(QJsonObject profile);
QByteArray encrypt_mobile_registration(const QByteArray& raw, QByteArray seed = {});
struct MobileRegistrationRequest {
    QUrl url;
    QList<QPair<QByteArray, QByteArray>> headers;
    QByteArray body;
};
MobileRegistrationRequest prepare_mobile_registration(const QJsonObject& profile,
    qint64 timestampMs = -1, QString requestId = {}, const QByteArray& seed = {});
QJsonObject parse_mobile_registration(const QJsonObject& response);
// iOS 46.5.0's device-guard sign-up (TTInstallDeviceZTIManager, POST /service/2/dsign/): its own query (tt_data, from,
// from_error), the serializer's headers and the body: TTInstall's JSON gzipped and wrapped as tt_data=a, as device
// registration is. device_properties are SHA-256 hashes of the root snapshot name, hw.machine, NSFileSystemSize,
// physicalMemory and the screen's "W*H" pixels; values holds the generated ones (tiktok_passport_ios_device_values).
struct IosDsignRequest {
    QList<QPair<QString, QString>> query;
    QList<QPair<QByteArray, QByteArray>> headers;
    QByteArray json, body;
};
// TTInstall's app_alert_check query (TTInstallUtil commonURLParameters, then is_activated): its dictionary's order is
// not established, so the keys keep the order it adds them in; values escaped with URLPathAllowedCharacterSet.
QByteArray ios_activation_query(const QJsonObject& profile, bool activated);
IosDsignRequest prepare_ios_dsign(const QJsonObject& profile, const QJsonObject& values, const QString& scene = QStringLiteral("normal"),
    int fromError = -1, const QByteArray& seed = {});
// AppLog's activation (app_alert_check) as TikTok 48.2.4 sends it at each start: aid and device_id in
// the query, and AppLog's whole query gzipped and ttEncrypted as tt_info. deviceState is the device's
// saved security-SDK state, for the boot time and SIM it reports.
struct MobileActivationRequest {
    QString url;
    QList<QPair<QString, QString>> query;
};
MobileActivationRequest prepare_mobile_activation(const QJsonObject& profile, const QJsonObject& deviceState,
    qint64 nowMs = -1, QString requestId = {}, const QByteArray& seed = {});
