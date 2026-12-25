// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>

// TikTok 48.3.3's passport token (X-Tt-Token) and ticket-guard headers on Android requests.
//
// The app's TokenFactory adds sdk-version 2, passport-sdk-version 1 and the X-Tt-Token it holds to every
// request for its cookie hosts (tiktok.com, tiktokv.com, ...). On /passport/ paths it also asks for a token
// (passport-sdk-settings/-sign: x-tt-token) and presents its ticket-guard key, an ECDSA P-256 key made once
// per install. On guarded paths, once it holds a token, it signs "ticket=<token>&path=<path>&timestamp=<s>"
// with that key (tt-ticket-guard-client-data). The ts_sign in that data is issued only at a login inside the
// app, so it stays empty here, as the app sends it without one.
//
// The token comes from the token beat (GET /passport/token/beat/v2/), which the app sends at start
// (scene=boot) and every 10 minutes (scene=polling) for any logged-in account, and from any response that
// carries X-Tt-Token. It belongs to the login session: another sessionid drops it.
//
// Device guard (bdinstall's BDDeviceTokenInterceptor): once per install the app signs up for a device token
// (POST /service/2/dsign/, its body from the signing API) and then sends it on every /passport/ request,
// signed with the same key: tt-device-guard-iteration-version 1 and tt-device-guard-client-data. When TikTok
// answers with one of the app's retry codes in tt-device-guard-result, the token is dropped and a new one
// requested after 300 seconds, as the app does.
//
// State per device: passport_tokens.json in the plugin's config directory, next to sdk_sessions.json
// (memory only until OBS names that directory). It holds the ticket-guard private key, the token, a short
// hash of the session it belongs to, whether the device's first beat happened, and the device token with
// the public key it was issued for.

using TikTokPassportHeaders = QList<QPair<QByteArray, QByteArray>>;

inline constexpr auto TikTokBeatHost = "api-va.tiktokv.com";
inline constexpr auto TikTokBeatPath = "/passport/token/beat/v2/";
inline constexpr auto TikTokDsignPath = "/service/2/dsign/";

// A host the app's TokenFactory serves: one of its cookie hosts or a subdomain of one.
bool tiktok_passport_shared_host(const QString& host);
// A path the app's ticket guard signs once it holds a token (its token_guard_config, version 11).
bool tiktok_passport_guarded(const QString& path);

// Base64 of the device key's 65-byte uncompressed point (tt-ticket-guard-public-key).
QByteArray tiktok_passport_public_key(const QString& deviceId);
// tt-ticket-guard-client-data for one request, signed with the device key.
QByteArray tiktok_passport_client_data(const QString& deviceId, const QByteArray& ticket, const QByteArray& path,
    qint64 timestampSeconds);

QByteArray tiktok_passport_token(const QString& deviceId, const QByteArray& sessionId);
void tiktok_passport_store_token(const QString& deviceId, const QByteArray& sessionId, const QByteArray& token);

// TokenFactory's headers for one request, in TTNet's order (its HashMap's); empty for other hosts.
TikTokPassportHeaders tiktok_passport_request_headers(const QString& deviceId, const QByteArray& sessionId,
    const QString& url, qint64 timestampSeconds);
// Keeps an X-Tt-Token a response from one of the app's hosts carries; a device-guard retry code
// (tt-device-guard-result) drops the device token.
void tiktok_passport_observe(const QString& deviceId, const QByteArray& sessionId, const QString& url,
    const QByteArray& token, const QByteArray& deviceGuardResult = {}, bool ios = false);

// The device token issued for this device's current key, as {device_token, dtoken_sign} (empty if none).
QPair<QByteArray, QByteArray> tiktok_passport_device_token(const QString& deviceId);
void tiktok_passport_store_device_token(const QString& deviceId, const QByteArray& token, const QByteArray& sign);
// True when the device has no device token (or force: iOS signs up again after each registration) and no
// sign-up was tried in the last 300 seconds; marks it tried.
bool tiktok_passport_dsign_due(const QString& deviceId, bool force = false);
bool tiktok_passport_signups_enabled();
// The install ID TikTok issued at this iOS device's latest registration (empty before one); the app adopts it.
QString tiktok_passport_ios_install_id(const QString& deviceId);
void tiktok_passport_set_ios_install_id(const QString& deviceId, const QString& installId);
// TTInstall's isDeviceActivated (iOS): the server said so for this version and channel.
bool tiktok_passport_ios_activated(const QString& deviceId, const QString& version, const QString& channel);
void tiktok_passport_set_ios_activated(const QString& deviceId, const QString& version, const QString& channel, bool activated);
// tt-device-guard-client-data for one request (org.json text, Base64), signed with the device key.
QByteArray tiktok_passport_device_client_data(const QString& deviceId, const QByteArray& path, qint64 timestampSeconds);
// Android's org.json string escaping ('"', '\\', '/', control characters).
QByteArray tiktok_org_json_string(const QByteArray& value);

// The beat's own query (scene, first_beat) when one is due, else empty. Marks it sent.
QList<QPair<QString, QString>> tiktok_passport_beat_due(const QString& deviceId, const QByteArray& sessionId, bool ios = false);
// After a beat: the device's first beat is over; an expired session drops its token.
void tiktok_passport_beat_done(const QString& deviceId, const QByteArray& sessionId, const QJsonObject& reply);

// iOS (TikTok 46.5.0, MusicallyCore; static analysis): the same token, beat and keys with the iOS SDKs' values.
// TTAccountSessionXTTToken adds x-Tt-Token (that case), sdk-version 2 and passport-sdk-version 5.12.1 to HTTPS
// requests for its needTokenDomins (.tiktok.com, .byteoversea.com, .tiktokv.com, ...). TTAccountTicketGuard adds,
// on /passport/, passport-sdk-settings/-sign: x-tt-token and the get-ticket headers (version 3, iteration-version
// 1, public key), and on its token-guard paths (default config version 5) the use-ticket headers. Its ticket is
// the x-Tt-Token the request carries and, without a ts_sign, that key is left out; the JSON is
// NSJSONSerialization's ('/' as '\/'). TTInstall's device guard (on by default) signs up with an encrypted
// POST /service/2/dsign/ and sends tt-device-guard-client-data (dreq_sign) on /passport/ and
// /aweme/v1/aweme/stats/. The beat's first_beat is an NSNumber BOOL: 1 or 0.
inline constexpr auto TikTokIosPassportSdkVersion = "5.12.1";
// An HTTPS URL whose host TikTok iOS sends its x-Tt-Token to.
bool tiktok_passport_ios_token_host(const QString& url);
// A path the iOS ticket guard's default token_guard_config covers (its prefixes and LIVE paths).
bool tiktok_passport_ios_guarded(const QString& path);
QByteArray tiktok_passport_ios_client_data(const QString& deviceId, const QByteArray& ticket, const QByteArray& path,
    qint64 timestampSeconds);
QByteArray tiktok_passport_ios_device_client_data(const QString& deviceId, const QByteArray& path, qint64 timestampSeconds);
// The iOS SDKs' headers for one request, in the order they add them (their wire order is not established).
TikTokPassportHeaders tiktok_passport_ios_request_headers(const QString& deviceId, const QByteArray& sessionId,
    const QString& url, qint64 timestampSeconds);
// Per-device values for the device guard's hashed properties that no profile holds (root snapshot name, disk and
// memory sizes): GENERATED once per device and kept; only their SHA-256 leaves. {generated, snapshot, disk_size,
// memory_size}.
QJsonObject tiktok_passport_ios_device_values(const QString& deviceId, const QString& model);

// Tests: switch the beat or the device-guard sign-up on or off (test builds keep both off), and forget
// this run's state.
void tiktok_passport_set_beats_enabled(bool enabled);
void tiktok_passport_set_signups_enabled(bool enabled);
void tiktok_passport_reset();
