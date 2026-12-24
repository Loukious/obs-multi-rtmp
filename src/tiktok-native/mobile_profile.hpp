#pragma once
#include "tiktok_studio_account.hpp"
#include "live_settings.hpp"
#include <QDateTime>
#include <QJsonObject>
#include <QList>

using TikTokParams = QList<QPair<QString, QString>>;
TikTokParams mobile_request_params(const TikTokStudioAccountCredentials &account, const QString &country);
TikTokParams mobile_create_form(const QString &title, const QString &topic_id, const QString &game_id,
    const QJsonObject &profile, bool mature, qint64 timestamp_ms, bool dual_layout = false, const TikTokLiveSettings& settings = {});
QJsonObject mobile_frame_context(const QJsonObject &profile);
QByteArray mobile_user_agent(const QJsonObject &profile);
QString ttnet_resolution(const QString &value);
QString android_network_quality(const QString &device_id);
TikTokParams android_param_order(const TikTokParams &params);

bool mobile_is_ios(const QJsonObject &profile);
QJsonObject mobile_profile_defaults(QJsonObject profile);
QJsonObject switch_mobile_platform(QJsonObject profile, const QString &platform);
QJsonObject mobile_header_context(const QJsonObject &profile);
