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
// AppLog's activation (app_alert_check) as TikTok 48.2.4 sends it at each start: aid and device_id in
// the query, and AppLog's whole query gzipped and ttEncrypted as tt_info. deviceState is the device's
// saved security-SDK state, for the boot time and SIM it reports.
struct MobileActivationRequest {
    QString url;
    QList<QPair<QString, QString>> query;
};
MobileActivationRequest prepare_mobile_activation(const QJsonObject& profile, const QJsonObject& deviceState,
    qint64 nowMs = -1, QString requestId = {}, const QByteArray& seed = {});
