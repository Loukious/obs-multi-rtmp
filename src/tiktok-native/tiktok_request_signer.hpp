// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include "hosted_signing_service.hpp"
#include "tiktok_studio_account.hpp"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QJsonObject>

struct TikTokRequestSignatureInput {
	bool mobile = false;
	QString mobile_implementation = QStringLiteral("mobile");
	QString url, install_id;
	QJsonObject headers, sdk_context;
	// Security-SDK exchange (get_seed/get_token) handled by the signer through /signatures.
	QJsonObject sdk_exchange;
	QByteArray body;
	qint64 timestamp_seconds = 0;
	QString aid = QStringLiteral("8311");
	QString device_id;
	// Desktop: the SDK signs with the installed release, whatever the query says.
	QString app_version;
	QByteArray encoded_query;
	QByteArray body_stub;
};

struct TikTokRequestSignatureHeaders {
	QByteArray x_khronos;
	QByteArray x_ladon;
	QByteArray x_argus;
	QByteArray x_gorgon;
	RapidApiQuota quota;
	// The complete signer response, for SDK exchanges.
	QJsonObject response;
	QString error;
	bool transient = false;

	[[nodiscard]] bool valid() const
	{
		return !x_khronos.isEmpty() && !x_ladon.isEmpty() && !x_argus.isEmpty() && error.isEmpty();
	}
};

// X-Cylons for Android websocket handshakes and uplink frames, by item ID.
struct TikTokWebSocketSignatureItem {
	QString id, url;
	qint64 timestamp_seconds = 0;
	QByteArray body;
	bool has_body = false;    // frames: the payload; the handshake has none
};
struct TikTokWebSocketSignatures {
	QHash<QString, QByteArray> cylons;
	RapidApiQuota quota;
	QString error;
	bool transient = false;
};

class RapidApiRequestSigner final {
public:
	static TikTokRequestSignatureHeaders fetch(const HostedSigningServiceConfig &service,
		const TikTokRequestSignatureInput &input);
	// Several mobile requests in one /signatures/batch call (one API request); results in input order. On a
	// failure every result carries the error.
	static QList<TikTokRequestSignatureHeaders> fetch_many(const HostedSigningServiceConfig &service,
		const QList<TikTokRequestSignatureInput> &inputs);
	// /signatures/batch with independent items, each signed once at its own timestamp.
	static TikTokWebSocketSignatures fetch_websocket(const HostedSigningServiceConfig &service,
		const QList<TikTokWebSocketSignatureItem> &items);
	static TikTokWebSocketSignatures parse_websocket_response(const QByteArray &body, long http_status,
		const QList<TikTokWebSocketSignatureItem> &items);
	static TikTokRequestSignatureHeaders parse_response(const QByteArray &body, long http_status);
};
