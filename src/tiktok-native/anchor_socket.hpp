// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include "live_client.hpp"
#include "mobile_profile.hpp"
#include "zstd_dict.hpp"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <QUrl>

#include <atomic>
#include <functional>
#include <memory>

// TikTok 48.3.3's LIVE room socket for an Android anchor (LiveHostNetwork.registerWsChannel, the room
// message client and LiveHostWsManager), checked against the app's frames on a real LIVE. It carries the
// room IM protocol (enter room, IM heartbeats, acks) and the anchor's status every 30 s; while it is down
// the status goes to /webcast/room/uplink/. The handshake and every uplink frame carry X-Cylons from the
// signing API: the handshake signs its URL, a frame its payload (appended as the frame's last header).
namespace tiktok_anchor {

using HeaderList = QList<QPair<QByteArray, QByteArray>>;

inline constexpr quint32 ImService = 1;
inline constexpr quint32 StatusService = 134217839;
inline constexpr int StatusIntervalSeconds = 30;
inline constexpr int MinHeartbeatSeconds = 10;
inline constexpr char SocketHost[] = "webcast-ws.tiktokv.com";
inline constexpr char SocketPath[] = "/webcast/im/ws_proxy/";

QString AccessKey(const QString& deviceId);
quint64 AckSeqId(quint64 logid);
TikTokParams JavaHashMapOrder(const TikTokParams& fields);
QByteArray AndroidQuery(const TikTokParams& params);
// The socket's query in the app's order: one HashMap of common parameters (with cdid and openudid, without
// ssmix) plus room_id, rid, aid, identity, live_id, sup_ws_ds_opt, sid and the compression, then the
// frontier parameters. The app asks for zstd_dict only once its dictionary has downloaded; gzip until then.
TikTokParams SocketParams(const TikTokParams& common, const QString& roomId, const QString& sessionId,
    const QString& cdid, const QString& openudid, const QString& compress = QStringLiteral("gzip"),
    const QString& zstdDictVersion = {});
// The app's handshake headers in order (Host first, and Sec-WebSocket-Key/-Extensions/-Protocol last, are added on send).
HeaderList HandshakeHeaders(const QByteArray& userAgent, const QByteArray& sdkVersion, const QByteArray& ttnetVersion,
    const QByteArray& abtest, const QByteArray& etag, const QByteArray& cookie, const QByteArray& traceId, int reconnects,
    int lastError, const QByteArray& cylons, const QByteArray& ttToken = {});

QByteArray EncodeFrame(quint64 seqid, quint64 logid, quint32 service, quint32 method, const HeaderList& headers,
    const QByteArray& encoding, const QByteArray& type, const QByteArray& payload);
QByteArray HeartbeatPayload(quint64 roomId, quint64 seq);
QByteArray EnterRoomPayload(quint64 roomId, quint64 enterId, const QByteArray& cursor);

// UpdateStatusReqMessage values by field name; numbers default to 0, strings to omitted.
using StatusValues = QHash<QString, QVariant>;
QByteArray StatusPayload(const StatusValues& values);

// Plausible push statistics for the full (report_mode 1) status messages; bare ones carry only the IDs,
// status and time.
class StatusTelemetry {
public:
    StatusTelemetry(int width = 1080, int height = 1920, int fps = 30, int bitrateKbps = 2500, quint32 seed = 0);
    StatusValues Values(int reportMode, quint64 roomId, quint64 streamId, int status, qint64 requestTimeMs);
private:
    double Uniform(double low, double high);
    quint32 state_;
    int width_, height_, fps_, bitrate_;
    double thermal_, battery_, pss_, memory_, volume_, effect_;
};

struct Downlink {
    quint64 seqid = 0, logid = 0;
    quint32 service = 0;
    QByteArray type;
    QHash<QByteArray, QByteArray> headers;
    QByteArray payload, cursor, internalExt;
    quint64 heartbeatDuration = 0;
    bool needAck = false;
    bool valid = false;
};
Downlink DecodeDownlink(const QByteArray& frame, const TikTokZstdDictionary* dictionary = nullptr);

struct SignItem {
    QString id;
    QString url;
    qint64 timestamp = 0;
    QByteArray body;
    bool hasBody = false;
};
// Returns X-Cylons by item ID; empty on failure (with error set).
using Signer = std::function<QHash<QString, QByteArray>(const QList<SignItem>&, QString* error)>;
using Uplink = std::function<void(qint64 seq, const QByteArray& payload, const QString& msgId, qint64 requestMs)>;

struct Hooks {
    Signer sign;
    Uplink uplink;
    std::function<int()> status;            // 2 living, 3 paused
    QUrl socketUrlOverride;                 // tests: a loopback ws:// URL
    std::function<qint64()> nowMs;          // tests: a fake clock
    std::function<TikTokTncState()> tnc;    // tests: TNC's reply
    std::function<std::shared_ptr<const TikTokZstdDictionary>()> dictionary;   // tests: the Gecko dictionary
};

// Runs until stop: connect, converse, reconnect with backoff; status keeps going over HTTP while down.
void RunTikTokAnchorSocket(const TikTokStudioLive& live, const std::atomic_bool& stop, Hooks hooks = {});

// WebSocket with Chromium's permessage-deflate offer (tests: also inflate/deflate round trips).
QByteArray InflateMessage(const QByteArray& compressed, bool* ok);

} // namespace tiktok_anchor
