// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include "hosted_signing_service.hpp"
#include "tiktok_studio_account.hpp"

#include <QMap>
#include <QString>
#include <QJsonObject>

#include <atomic>
#include <memory>

struct FrameSignInput {
	QString aid = QStringLiteral("8311");
	QString uid;
	QString device_id;
	QString room_id;
	QString frame_type = QStringLiteral("2");
	qint64 timestamp_seconds = 0;
	bool mobile = false;
	QJsonObject sdk_context;
	QString mobile_implementation = QStringLiteral("mobile");
    // Per-room SDK request index, independent of the outer video SEI index.
    // Copies share the counter so concurrent/retried requests cannot reuse it.
    std::shared_ptr<std::atomic<qint64>> signed_index = std::make_shared<std::atomic<qint64>>(1);
};

struct FrameSignResult {
	QString frame_type;
	QString license_id;
	QString sign_info;
	QString sign_value;
	QString sign_version;

	[[nodiscard]] bool valid() const;
	[[nodiscard]] QByteArray compact_json() const;
};

struct FrameSignBatch {
	QMap<qint64, FrameSignResult> signatures;
	RapidApiQuota quota;
	QString error;

	[[nodiscard]] bool valid() const { return !signatures.isEmpty() && error.isEmpty(); }
	[[nodiscard]] qint64 first_timestamp() const { return signatures.isEmpty() ? 0 : signatures.firstKey(); }
	[[nodiscard]] qint64 last_timestamp() const { return signatures.isEmpty() ? 0 : signatures.lastKey(); }
};

// HTTPS client for the external signing service. It intentionally contains no
// frame-signing algorithm or fallback; blank/rejected signatures fail closed.
class FrameSignClient final {
public:
	static FrameSignBatch fetch_batch(const HostedSigningServiceConfig &service, const FrameSignInput &input,
		qint64 start_timestamp_seconds, int duration_seconds = 300, int step_seconds = 1,
		const std::atomic_bool *cancelled = nullptr, qint64 signing_timestamp_ms = -1);
	static FrameSignBatch parse_batch_response(const QByteArray &body, long http_status,
		const FrameSignInput &input);
	// Mobile periodic signatures pre-signed for upcoming 30 s ticks in one request.
	// Slot k signs timestamp first_tick_ms + k * step_ms with index first_index + k.
	// Results are keyed by the tick's Unix second.
	static FrameSignBatch fetch_mobile_ticks(const HostedSigningServiceConfig &service, const FrameSignInput &input,
		qint64 first_tick_ms, qint64 step_ms, int count, qint64 first_index,
		const std::atomic_bool *cancelled = nullptr);
	// Android FrameSignHelper's LinkedHashMap plaintext: aid, uid, did, roomid,
	// timestamp and (periodic only) index. The mode is not part of the JSON.
	static QByteArray android_payload(const FrameSignInput &input, qint64 timestamp_ms, qint64 index = -1);
	// iOS signInfoWithType:index: plaintext in NSJSONSerialization's hash-table key order.
	static QByteArray ios_payload(const FrameSignInput &input, qint64 timestamp_seconds, qint64 index);
};
