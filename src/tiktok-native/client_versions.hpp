// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

// The TikTok app release the hosted signer signs for. Mobile signing responses
// carry "client_versions"; they are saved in the plugin's config directory and
// replace the built-in release below, so request parameters, user agents,
// registration and RTMP metadata follow the API without a plugin update.
// Profiles still on a release this store published move to the new one;
// versions a user entered are left alone. Header-only so every target that
// signs or builds mobile requests shares one store without extra sources.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSaveFile>
#include <QString>

namespace tiktok_client_versions_detail {

inline QJsonObject builtin_android()
{
	return QJsonObject{
		{"app_version", "48.3.3"},
		{"version_code", "480303"},
		{"manifest_version_code", "2024803030"},
		{"update_version_code", "2024803030"},
		{"ttnet_version", "4.2.243.68-tiktok"},
		{"cronet_version", "61c46069_2026-11-11"},
		{"cronet_user_agent", "Cronet/TTNetVersion:61c46069 2026-11-11 QuicVersion:11b0c8c6 2026-10-27"},
		{"webcast_sdk_version", "4740"},
		{"effect_sdk_version", "22.9.0"},
		{"header_sdk_version", "v05.03.05-ov-android"},
		{"media_sdk_version", "7.33.1.28200"},
		{"applog_git_hash", "2830775"},
		{"applog_sdk_version", "2.5.14.9"},
		{"applog_sdk_version_code", 205140990},
		// Versions the app's network interceptors send on every request.
		{"oec_cs_sdk_version", "v10.03.08-ov-android_V37"},
		{"oec_vc_sdk_version", "3.2.4.i18n"},
		{"bdturing_sdk_version", "2.4.4.i18n"},
	};
}

// Releases earlier plugin builds used as defaults; profiles on them follow the API.
inline QList<QJsonObject> earlier_builtin()
{
	return {
		QJsonObject{{"app_version", "47.1.4"}, {"manifest_version_code", "2024701040"},
			{"ttnet_version", "4.2.243.64-tiktok"}, {"cronet_version", "eeeffe19_2026-08-31"},
			{"header_sdk_version", "v05.03.01-ov-android"}},
		QJsonObject{{"app_version", "47.9.3"}, {"manifest_version_code", "2024709030"},
			{"ttnet_version", "4.2.243.66-tiktok"}, {"cronet_version", "093e42e6_2026-09-28"},
			{"webcast_sdk_version", "4700"}, {"header_sdk_version", "v05.03.04-ov-android"}},
		QJsonObject{{"app_version", "48.2.4"}, {"version_code", "480204"}, {"manifest_version_code", "2024802040"},
			{"update_version_code", "2024802040"}, {"ttnet_version", "4.2.243.68-tiktok"},
			{"cronet_version", "61c46069_2026-11-11"}, {"webcast_sdk_version", "4730"},
			{"effect_sdk_version", "22.8.0"}, {"header_sdk_version", "v05.03.05-ov-android"},
			{"media_sdk_version", "7.33.0.82300"}, {"applog_git_hash", "2830775"},
			{"applog_sdk_version", "2.5.14.9"}, {"applog_sdk_version_code", 205140990},
			{"oec_cs_sdk_version", "v10.03.06-ov-android_V37"}},
	};
}

struct State {
	QMutex mutex;
	bool loaded = false;
	QString directory;
	QJsonObject android;
	QList<QJsonObject> history;
};

inline State &state()
{
	static State instance;
	return instance;
}

// Only well-formed string values (and the AppLog code) are kept from the API.
inline QJsonObject valid_android(const QJsonValue &value)
{
	if (!value.isObject())
		return {};
	const auto input = value.toObject();
	static const QRegularExpression dotted(QStringLiteral("^[0-9]+\\.[0-9]+\\.[0-9]+$"));
	static const QRegularExpression digits(QStringLiteral("^[0-9]+$"));
	if (!dotted.match(input.value("app_version").toString()).hasMatch() ||
	    !digits.match(input.value("manifest_version_code").toString()).hasMatch())
		return {};
	QJsonObject result;
	for (const auto key : {"app_version", "version_code", "manifest_version_code", "update_version_code",
			       "ttnet_version", "cronet_version", "cronet_user_agent", "webcast_sdk_version",
			       "effect_sdk_version", "header_sdk_version", "media_sdk_version", "applog_git_hash",
			       "applog_sdk_version", "oec_cs_sdk_version", "oec_vc_sdk_version", "bdturing_sdk_version"}) {
		const auto item = input.value(key);
		if (item.isString() && item.toString().size() <= 200)
			result[key] = item.toString();
	}
	const auto code = input.value("applog_sdk_version_code");
	if (code.isDouble() && code.toDouble() == double(code.toInteger()) && code.toInteger() > 0 &&
	    code.toInteger() < (qint64(1) << 31))
		result["applog_sdk_version_code"] = code.toInteger();
	return result;
}

inline QJsonObject merged(const QJsonObject &published)
{
	auto result = builtin_android();
	for (auto it = published.begin(); it != published.end(); ++it)
		result[it.key()] = it.value();
	return result;
}

inline QString file_path(const State &s)
{
	return s.directory.isEmpty() ? QString{} : QDir(s.directory).filePath(QStringLiteral("client_versions.json"));
}

// Caller holds the mutex.
inline void load(State &s)
{
	if (s.loaded)
		return;
	s.loaded = true;
	s.android = builtin_android();
	s.history.clear();
	QFile file(file_path(s));
	if (file_path(s).isEmpty() || !file.open(QIODevice::ReadOnly))
		return;
	const auto root = QJsonDocument::fromJson(file.read(64 * 1024)).object();
	const auto android = valid_android(root.value("android"));
	if (!android.isEmpty())
		s.android = merged(android);
	for (const auto &entry : root.value("history").toArray()) {
		const auto valid = valid_android(entry);
		if (!valid.isEmpty())
			s.history.append(valid);
	}
	while (s.history.size() > 10)
		s.history.removeFirst();
}

inline QList<QJsonObject> earlier_locked(State &s)
{
	QList<QJsonObject> known = earlier_builtin();
	const auto current = s.android.value("app_version").toString();
	if (current != builtin_android().value("app_version").toString())
		known.append(builtin_android());
	known.append(s.history);
	QList<QJsonObject> result;
	for (const auto &entry : known)
		if (entry.value("app_version").toString() != current)
			result.append(entry);
	return result;
}

} // namespace tiktok_client_versions_detail

// Where the published release is saved (the plugin's config directory).
inline void tiktok_set_client_versions_directory(const QString &directory)
{
	auto &s = tiktok_client_versions_detail::state();
	QMutexLocker lock(&s.mutex);
	s.directory = directory;
	s.loaded = false;
}

// The current Android release: the API's latest, else the built-in one.
inline QJsonObject tiktok_android_release()
{
	auto &s = tiktok_client_versions_detail::state();
	QMutexLocker lock(&s.mutex);
	tiktok_client_versions_detail::load(s);
	return s.android;
}

// Releases published before the current one.
inline QList<QJsonObject> tiktok_earlier_android_releases()
{
	auto &s = tiktok_client_versions_detail::state();
	QMutexLocker lock(&s.mutex);
	tiktok_client_versions_detail::load(s);
	return tiktok_client_versions_detail::earlier_locked(s);
}

// Adopt "client_versions" from a signing response; true when it changed.
inline bool tiktok_record_client_versions(const QJsonValue &value)
{
	using namespace tiktok_client_versions_detail;
	if (!value.isObject() || value.toObject().value("schema").toInt() != 1)
		return false;
	const auto android = valid_android(value.toObject().value("android"));
	if (android.isEmpty())
		return false;
	auto &s = state();
	QMutexLocker lock(&s.mutex);
	load(s);
	const auto next = merged(android);
	if (next == s.android)
		return false;
	if (s.android.value("app_version") != next.value("app_version")) {
		s.history.append(s.android);
		while (s.history.size() > 10)
			s.history.removeFirst();
	}
	s.android = next;
	const auto path = file_path(s);
	if (!path.isEmpty()) {
		QDir().mkpath(s.directory);
		QJsonArray history;
		for (const auto &entry : s.history)
			history.append(entry);
		QSaveFile file(path);
		if (file.open(QIODevice::WriteOnly)) {
			file.write(QJsonDocument(QJsonObject{{"schema", 1}, {"android", next}, {"history", history}})
					   .toJson(QJsonDocument::Indented));
			file.commit();   // Still used for this session if saving fails.
		}
	}
	return true;
}

// A field of the release matching an app version (current or earlier), else empty.
inline QString tiktok_android_release_value(const QString &appVersion, const char *key)
{
	QList<QJsonObject> releases{tiktok_android_release()};
	releases.append(tiktok_earlier_android_releases());
	for (const auto &release : releases)
		if (release.value("app_version").toString() == appVersion && release.contains(key))
			return release.value(key).toVariant().toString();
	return {};
}

struct TikTokAppLogVersion {
	QString git_hash;
	QString sdk_version;
	qint64 sdk_version_code = 0;
};

// The AppLog SDK in that app build (older builds share the 47.x values).
inline TikTokAppLogVersion tiktok_applog_version(const QString &appVersion)
{
	const auto hash = tiktok_android_release_value(appVersion, "applog_git_hash");
	if (!hash.isEmpty())
		return {hash, tiktok_android_release_value(appVersion, "applog_sdk_version"),
			tiktok_android_release_value(appVersion, "applog_sdk_version_code").toLongLong()};
	return {QStringLiteral("43cd1bf"), QStringLiteral("2.5.14.6"), 205140690};
}

// The app's Cronet user agent, as TTNet sends it.
inline QString tiktok_cronet_user_agent(const QString &manifestVersionCode, const QString &osVersion,
					const QString &model, const QString &buildId = {})
{
	return QStringLiteral("com.zhiliaoapp.musically/%1 (Linux; U; Android %2; en; %3; Build/%4; %5)")
		.arg(manifestVersionCode, osVersion, model,
		     buildId.isEmpty() ? QStringLiteral("UP1A.231005.007") : buildId,
		     tiktok_android_release().value("cronet_user_agent").toString());
}
