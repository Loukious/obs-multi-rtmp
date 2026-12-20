#pragma once

#include "tiktok-native/live_client.hpp"

void RegisterTikTokStatsDock();
void AddTikTokStatsRoom(const QString& room, const QString& targetName, const TikTokStudioAccountCredentials& account,
    const QString& anchorId = {}, const QString& topicId = {}, const QString& gameId = {}, const QString& gameName = {});
void RemoveTikTokStatsRoom(const QString& room);
void StopTikTokStatsDock();

#ifdef TIKTOK_NATIVE_TESTING
class QWidget;
QWidget* MakeTikTokStatsDockForTest(decltype(&fetch_tiktok_live_stats) fetch);
#endif
