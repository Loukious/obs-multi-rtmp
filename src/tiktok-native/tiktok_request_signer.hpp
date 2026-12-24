// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include "hosted_signing_service.hpp"
#include "tiktok_studio_account.hpp"

#include <QByteArray>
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

class RapidApiRequestSigner final {
public:
	static TikTokRequestSignatureHeaders fetch(const HostedSigningServiceConfig &service,
		const TikTokRequestSignatureInput &input);
	static TikTokRequestSignatureHeaders parse_response(const QByteArray &body, long http_status);
};
