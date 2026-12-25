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

// TikTok iOS 46.5.0's common parameters (AWENetworkCommonParamUtilites, then on LIVE requests the LIVE SDK's
// set), in the order the app adds them (its NSDictionaries fix no URL order). region: the account's region, for
// op_region, account_region, residence and current_region. No IDFA (tracking not authorised: uoo 1).
TikTokParams ios_common_params(const TikTokStudioAccountCredentials &account, const QString &region, bool webcast);
// A query as the iOS app writes it: values raw, only characters a URL cannot hold escaped (NSURL's
// URLQueryAllowedCharacterSet); current_network_quality_info URL-encoded beforehand.
QByteArray ios_query(const TikTokParams &params);
// Parameters callers carry from the desktop or Android clients that TikTok iOS's builders never add.
bool ios_foreign_param(const QString &name);
// The iOS TNC request's query (tt_app_info GetCommonParameters order; regions lowercased), then the Cronet and
// TTNet versions.
TikTokParams ios_tnc_params(const TikTokStudioAccountCredentials &account);
inline constexpr auto TikTokIosTncEndpoint = "https://tnc-boot.tiktokv.com/get_domains/v4/";

bool mobile_is_ios(const QJsonObject &profile);
QJsonObject mobile_profile_defaults(QJsonObject profile);
QJsonObject switch_mobile_platform(QJsonObject profile, const QString &platform);
QJsonObject mobile_header_context(const QJsonObject &profile);
