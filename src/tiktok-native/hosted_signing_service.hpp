// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include <QString>
#include <QUrl>

// Connection details for the hosted or custom signer. Request signing and
// encoded-frame signing share this transport dependency, but neither subsystem
// depends on the other's payload types or media code.
struct HostedSigningServiceConfig {
	static constexpr auto default_url = "https://tiktok-live-studio-api-signer1.p.rapidapi.com/";

	QUrl base_url = QUrl(QString::fromLatin1(default_url));
	QString api_key;
	QString api_key_header;

	[[nodiscard]] static bool valid_header_name(const QString &name)
	{
		const QString trimmed = name.trimmed();
		if (trimmed.isEmpty())
			return true;
		if (trimmed.size() > 128)
			return false;
		for (const QChar ch : trimmed) {
			const ushort c = ch.unicode();
			const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
			const bool digit = (c >= '0' && c <= '9');
			const bool special = c == '-' || c == '_' || c == '.' || c == '!' || c == '#' ||
				c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' ||
				c == '^' || c == '`' || c == '|' || c == '~';
			if (!alpha && !digit && !special)
				return false;
		}
		return true;
	}

	[[nodiscard]] QByteArray effective_api_key_header() const
	{
		const QString trimmed = api_key_header.trimmed();
		return trimmed.isEmpty() ? QByteArrayLiteral("X-RapidAPI-Key") : trimmed.toLatin1();
	}

	[[nodiscard]] static bool is_rapidapi_host(const QString &host)
	{
		const QString normalized = host.trimmed().toLower();
		return normalized == QStringLiteral("rapidapi.com") ||
			normalized.endsWith(QStringLiteral(".rapidapi.com"));
	}

	[[nodiscard]] static bool is_loopback_host(const QString &host)
	{
		const QString normalized = host.trimmed().toLower();
		return normalized == QStringLiteral("localhost") ||
			normalized == QStringLiteral("127.0.0.1") ||
			normalized == QStringLiteral("::1");
	}

	[[nodiscard]] static QUrl resolve_url(const QString &raw)
	{
		const QString trimmed = raw.trimmed();
		return trimmed.isEmpty() ? QUrl(QString::fromLatin1(default_url)) : QUrl(trimmed);
	}

	[[nodiscard]] bool url_valid() const
	{
		if (!base_url.isValid())
			return false;
		const QString scheme = base_url.scheme().toLower();
		const QString host = base_url.host().trimmed().toLower();
		if (host.isEmpty())
			return false;
		const bool scheme_ok = scheme == QStringLiteral("https") ||
			(scheme == QStringLiteral("http") && is_loopback_host(host));
		if (!scheme_ok)
			return false;
		if (!base_url.userInfo().isEmpty() || !base_url.query().isEmpty() ||
			!base_url.fragment().isEmpty())
			return false;
		if (is_rapidapi_host(host) && base_url.port(-1) != -1 && base_url.port(-1) != 443)
			return false;
		return true;
	}

	[[nodiscard]] bool valid() const
	{
		if (!url_valid() || !valid_header_name(api_key_header))
			return false;
		if (api_key.size() > 4096 || api_key.contains(QLatin1Char('\r')) ||
			api_key.contains(QLatin1Char('\n')))
			return false;
		if (is_rapidapi_host(base_url.host()) && api_key.trimmed().isEmpty())
			return false;
		return true;
	}
};
