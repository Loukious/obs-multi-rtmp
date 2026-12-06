#pragma once

#include "tiktok-native/tiktok_studio_account.hpp"

void RegisterTikTokChatDock();
void AddTikTokChatRoom(const QString& id, const QString& name, const TikTokStudioAccountCredentials& account);
void RemoveTikTokChatRoom(const QString& id);
void StopTikTokChatDock();

#ifdef TIKTOK_NATIVE_TESTING
#include "tiktok-native/live_chat.hpp"
class QWidget;
QWidget* MakeTikTokChatDockForTest(decltype(&RunTikTokChat) run);
#endif
