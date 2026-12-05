// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 TikTok Live OBS Contributors

#include "tiktok_studio_game_tags.hpp"

#include <QJsonArray>
#include <QSet>
#include <QStringList>
#include <algorithm>

QVector<TikTokStudioGameTag> parse_tiktok_studio_game_tags(const QJsonObject &payload)
{
	const QJsonArray items = payload.value(QStringLiteral("data")).toObject()
		.value(QStringLiteral("game_tag_list")).toArray();
	QVector<TikTokStudioGameTag> result;
	result.reserve(items.size());
	QSet<QString> seen_ids;
	for (const QJsonValue &value : items) {
		const QJsonObject item = value.toObject();
		const QString id = item.value(QStringLiteral("id")).toVariant().toString().trimmed();
		const QString name = item.value(QStringLiteral("show_name")).toString().trimmed();
		if (id.isEmpty() || name.isEmpty() || seen_ids.contains(id))
			continue;
		seen_ids.insert(id);
		result.push_back({id, name});
	}
	return result;
}

namespace {
QString DetectableGameName(const QString& name)
{
    QString key;
    for (const auto ch : name.normalized(QString::NormalizationForm_KC).toCaseFolded())
        if (ch.isLetterOrNumber()) key += ch;
    return key;
}
}

DiscordGamePrograms parse_discord_game_programs(const QJsonArray& applications)
{
    DiscordGamePrograms result;
    for (const auto& value : applications) {
        if (!value.isObject()) continue;
        const auto app = value.toObject();
        QStringList executables;
        for (const auto& item : app.value("executables").toArray()) {
            const auto exe = item.toObject();
            if (exe.value("os") != "win32" || exe.value("is_launcher").toBool()) continue;
            auto name = exe.value("name").toString().replace('\\', '/').section('/', -1).trimmed().toLower();
            // Discord prefixes some argument-qualified executables with '>'.
            while (name.startsWith('>')) name.remove(0, 1);
            if (name.size() <= 4 || !name.endsWith(".exe")) continue;
            if (std::any_of(name.begin(), name.end(), [](QChar ch) { return QStringLiteral("<>:\"/\\|?*").contains(ch); })) continue;
            if (!executables.contains(name)) executables.append(name);
        }
        if (executables.isEmpty()) continue;
        executables.sort();
        auto names = app.value("aliases").toArray();
        names.prepend(app.value("name"));
        for (const auto& name : names) {
            const auto key = DetectableGameName(name.toString());
            if (key.isEmpty()) continue;
            auto& mapped = result[key];
            for (const auto& exe : executables)
                if (!mapped.contains(exe)) mapped.append(exe);
        }
    }
    return result;
}

QJsonArray discord_game_programs_for_name(const DiscordGamePrograms& games, const QString& name)
{
    return games.value(DetectableGameName(name));
}
