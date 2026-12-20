#pragma once

#include "chat-overlay-server.h"
#include "tiktok-native/live_chat.hpp"
#include <QList>
#include <QString>
#include <atomic>
#include <functional>
#include <optional>

enum class ChatPlatform {
    TikTok,
    Twitch,
    Kick,
};

struct ExternalChatChannel {
    ChatPlatform platform = ChatPlatform::Twitch;
    QString username;

    QString Id() const;
    QString Label() const;
    bool operator==(const ExternalChatChannel& other) const
    {
        return platform == other.platform && username == other.username;
    }
};

QString ChatPlatformKey(ChatPlatform platform);
QString ChatPlatformDisplayName(ChatPlatform platform);
std::optional<ChatPlatform> ParseChatPlatformKey(const QString& key);
QString NormalizeChatUsername(ChatPlatform platform, const QString& input);

struct ChatDockConfig {
    QList<ExternalChatChannel> channels;
    ChatOverlaySettings overlay;
    ChatSoundSettings sound;
};

ChatDockConfig LoadChatDockConfig(const QString& path);
bool SaveChatDockConfig(const QString& path, const ChatDockConfig& config);

QList<ExternalChatChannel> LoadExternalChatChannels(const QString& path);
bool SaveExternalChatChannels(const QString& path, const QList<ExternalChatChannel>& channels);

std::optional<TikTokChatMessage> ParseTwitchIrcLine(const QString& line, const QString& roomId);
QList<TikTokChatMessage> ParseKickRealtimeFrame(const QByteArray& frame, const QString& roomId);

using ExternalChatRunner = void (*)(ChatPlatform platform, const QString& username, const QString& roomId,
    const std::atomic_bool& stop, const std::function<void(TikTokChatBatch)>& deliver,
    const std::function<void(TikTokChatStatus, int)>& status);

void RunExternalPlatformChat(ChatPlatform platform, const QString& username, const QString& roomId,
    const std::atomic_bool& stop, const std::function<void(TikTokChatBatch)>& deliver,
    const std::function<void(TikTokChatStatus, int)>& status);
