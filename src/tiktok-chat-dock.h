#pragma once

#include "tiktok-native/tiktok_studio_account.hpp"

void RegisterTikTokChatDock();
void AddTikTokChatRoom(const QString& id, const QString& name, const TikTokStudioAccountCredentials& account);
void RemoveTikTokChatRoom(const QString& id);
void StopTikTokChatDock();
bool AddChatOverlayToCurrentScene(bool alertsOnly = false);
void SendTestChatReactions();
void OpenChatOverlaySettings();

#ifdef TIKTOK_NATIVE_TESTING
#include "platform-chat.h"
#include "tiktok-native/live_chat.hpp"
class QWidget;
QWidget* MakeTikTokChatDockForTest(decltype(&RunTikTokChat) run);
QWidget* MakeMultiPlatformChatDockForTest(decltype(&RunTikTokChat) runTikTok,
    ExternalChatRunner runExternal, const QString& configPath);
#endif
