// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#pragma once

#include <QJsonObject>
#include <QJsonArray>
#include <QHash>
#include <QString>
#include <QVector>

struct TikTokStudioGameTag {
	QString id;
	QString name;
};

[[nodiscard]] QVector<TikTokStudioGameTag> parse_tiktok_studio_game_tags(
	const QJsonObject &payload);

// Discord's public games-v1.json CDN feed; keys are normalized game names/aliases.
using DiscordGamePrograms = QHash<QString, QJsonArray>;
[[nodiscard]] DiscordGamePrograms parse_discord_game_programs(const QJsonArray& applications);
[[nodiscard]] QJsonArray discord_game_programs_for_name(const DiscordGamePrograms& games, const QString& name);
