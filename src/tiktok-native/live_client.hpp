// SPDX-License-Identifier: GPL-3.0-only
// Adapted from TikTok Live OBS; see data/licenses/tiktok-live-obs.txt.
#pragma once
#include <optional>
#include "tiktok_studio_account.hpp"
#include "domain_routing.hpp"
#include "tiktok_studio_game_tags.hpp"
#include "../tiktok-live-settings.h"
#include <QJsonArray>
#include <QJsonObject>

struct TikTokStudioLive {
    TikTokStudioAccountCredentials account;
    QString room_id, stream_id, owner_user_id, server, key, dual_server, dual_key;
    bool created_by_us = false;
};

// Blocking operations: callers run these on a worker, never the encoder thread.
void refresh_tiktok_studio_version(TikTokStudioAccountCredentials &account);
QString initialize_tiktok_account(TikTokStudioAccountCredentials &account);
TikTokStudioLive create_tiktok_live(TikTokStudioAccountCredentials account,
    const QString &title, const QString &topic_id, const QString &game_id, bool mature, QString *error,
    bool dual_layout = false, const TikTokLiveSettings& settings = {});
// Empty string means the account is eligible; otherwise a user-facing reason.
QString check_tiktok_dual_access(TikTokStudioAccountCredentials account);
struct TikTokDualAccess {
    std::optional<bool> available;
    QString reason;
};
TikTokDualAccess lookup_tiktok_dual_access(TikTokStudioAccountCredentials account);
QVector<TikTokStudioGameTag> fetch_tiktok_game_tags(const QByteArray &cookie_jar, QString *error);
QString update_tiktok_live_category(TikTokStudioAccountCredentials account, const QString &room_id,
    const QString &anchor_id, const QString &topic_id, const QString &game_id);
QString ping_tiktok_live(TikTokStudioLive &live, int status);
// TNC's reply for this account's Android client: its host maps, config etag and A/B-test list.
struct TikTokTncState { QByteArray etag, abtest; TikTokDispatchMaps maps; };
TikTokTncState tiktok_tnc_state(const TikTokStudioAccountCredentials &account);
QString tiktok_tnc_host(const TikTokStudioAccountCredentials &account, const QString &host);
QJsonObject tiktok_gecko_check(TikTokStudioAccountCredentials &account, const QByteArray &body, QString *error);
QByteArray tiktok_cdn_download(const TikTokStudioAccountCredentials &account, const QString &url, QString *error);
// The Android app's HTTP fallback for room-socket messages (the anchor status) while the socket is down.
QString send_tiktok_room_uplink(TikTokStudioLive &live, qint64 seq_id, quint32 service, const QByteArray &payload,
    const QString &msg_id, qint64 request_time_ms);
QString end_tiktok_live(TikTokStudioLive &live);
// A response body in the content encoding the server named (gzip, deflate or br); *ok is false
// when it cannot be decoded within the response limit.
QByteArray tiktok_decode_http_content(const QByteArray &body, const QByteArray &encoding, bool *ok);
struct TikTokLiveStats {
    std::optional<quint64> watching, views, comments, likes, shares, newFollowers;
};
TikTokLiveStats fetch_tiktok_live_stats(TikTokStudioAccountCredentials account, const QString& room);
struct TikTokTnsIntervals {
    int collectMs = 500;
    int reportMs = 30000;
};
TikTokTnsIntervals fetch_tiktok_tns_intervals(TikTokStudioLive& live);
bool report_tiktok_tns(TikTokStudioLive& live, const QJsonArray& details);
QJsonArray lookup_tiktok_tns_game_programs(const QString& topic_id, const QString& game_id, const QString& game_name);
QByteArray read_tiktok_cookie_file(const QString &path, QString *error);
QString lookup_tiktok_username(TikTokStudioAccountCredentials account, QString *error);
// Safety requests share the existing signer, cookies and regional host routing.
// POST sends JSON once only; a timeout never causes a second appeal submission.
QJsonObject tiktok_safety_request(TikTokStudioAccountCredentials& account, const QString& endpoint,
    const QJsonObject& fields, bool post, QString* error);
QJsonObject lookup_tiktok_account_identity(TikTokStudioAccountCredentials& account, QString* error);
