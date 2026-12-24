// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

// The Android security SDK's state per device (seed and its status, token, the
// device-report value behind Argus field 32, and device_state: the memory,
// storage, battery, boot time, home network and install values the SDK
// reports), kept between OBS sessions the way the app keeps it in its own
// storage. Saved as sdk_sessions.json in the plugin's config directory, next
// to client_versions.json. device_state can be edited by hand while OBS is
// closed; the signer rejects impossible values, and its reported_root_state
// only shows what the device report says (edits to it are ignored).

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QString>

namespace tiktok_sdk_session_detail {

struct State {
	QMutex mutex;
	QString directory;
	QJsonObject devices;
	bool loaded = false;
};

inline State &state()
{
	static State s;
	return s;
}

inline QString file_path(const State &s)
{
	return s.directory.isEmpty() ? QString{} : QDir(s.directory).filePath(QStringLiteral("sdk_sessions.json"));
}

// Caller holds the mutex.
inline void load(State &s)
{
	if (s.loaded)
		return;
	s.loaded = true;
	s.devices = {};
	QFile file(file_path(s));
	if (file_path(s).isEmpty() || !file.open(QIODevice::ReadOnly))
		return;
	s.devices = QJsonDocument::fromJson(file.read(1024 * 1024)).object().value("devices").toObject();
}

} // namespace tiktok_sdk_session_detail

inline void tiktok_set_sdk_session_directory(const QString &directory)
{
	auto &s = tiktok_sdk_session_detail::state();
	QMutexLocker lock(&s.mutex);
	s.directory = directory;
	s.loaded = false;
}

// The plugin's config directory (empty until OBS loads the module).
inline QString tiktok_sdk_session_directory()
{
	auto &s = tiktok_sdk_session_detail::state();
	QMutexLocker lock(&s.mutex);
	return s.directory;
}

// {seed, seed_status, token, report_value, device_state, saved_at} or empty.
inline QJsonObject tiktok_saved_sdk_session(const QString &device_id)
{
	auto &s = tiktok_sdk_session_detail::state();
	QMutexLocker lock(&s.mutex);
	tiktok_sdk_session_detail::load(s);
	return s.devices.value(device_id).toObject();
}

inline void tiktok_save_sdk_session(const QString &device_id, QJsonObject session)
{
	auto &s = tiktok_sdk_session_detail::state();
	QMutexLocker lock(&s.mutex);
	tiktok_sdk_session_detail::load(s);
	session.insert("saved_at", QDateTime::currentSecsSinceEpoch());
	s.devices.insert(device_id, session);
	const auto path = tiktok_sdk_session_detail::file_path(s);
	if (path.isEmpty())
		return;   // Still used for this session.
	QDir().mkpath(s.directory);
	QSaveFile file(path);
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(QJsonObject{{"schema", 1}, {"devices", s.devices}}).toJson());
		file.commit();
	}
}
