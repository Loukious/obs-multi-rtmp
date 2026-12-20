#pragma once

#include <QList>
#include <QString>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

struct ChatOverlaySettings {
    bool enabled = true;
    int port = 18765;
    int fontSize = 15;
    bool showIcons = true;
    bool showTimestamps = false;
    int fadeSeconds = 0;
    int bgOpacity = 45;
    bool showGifts = true;
    bool showLikes = true;
    bool showFloatingHearts = true;
    bool showJoins = true;

    bool operator==(const ChatOverlaySettings& o) const
    {
        return enabled == o.enabled && port == o.port && fontSize == o.fontSize &&
            showIcons == o.showIcons && showTimestamps == o.showTimestamps &&
            fadeSeconds == o.fadeSeconds && bgOpacity == o.bgOpacity &&
            showGifts == o.showGifts && showLikes == o.showLikes &&
            showFloatingHearts == o.showFloatingHearts && showJoins == o.showJoins;
    }
};

struct ChatSoundSettings {
    bool enabled = false;
    int volume = 50;
    int toneHz = 1; // 1=Messenger, 2=Apple, 3=Samsung, 4=Android, 5=Bubble, 0=Custom WAV
    QString customWavPath;
    int cooldownSeconds = 1;

    bool operator==(const ChatSoundSettings& o) const
    {
        return enabled == o.enabled && volume == o.volume && toneHz == o.toneHz &&
            customWavPath == o.customWavPath && cooldownSeconds == o.cooldownSeconds;
    }
};

struct ChatOverlayMessage {
    QString id;
    QString platform; // "tiktok", "twitch", "kick"
    QString roomLabel;
    QString name;
    QString color;
    QString text;
    qint64 timestamp = 0;
    bool gift = false;
    bool like = false;
    bool join = false;
    quint64 count = 0;
};

void PlayChatBeep(const ChatSoundSettings& settings);
QString ResolveChatUsernameColor(const QString& username, const QString& explicitColor);

class ChatOverlayServer {
public:
    ChatOverlayServer();
    ~ChatOverlayServer();

    bool Start(const ChatOverlaySettings& settings);
    void Stop();
    bool Running() const { return running_.load(); }
    int ActualPort() const { return actualPort_.load(); }
    QString Url() const;

    void UpdateSettings(const ChatOverlaySettings& settings);
    void PushMessage(const ChatOverlayMessage& message);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic_bool running_{false};
    std::atomic_int actualPort_{0};
};
