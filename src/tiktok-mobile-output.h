// SPDX-License-Identifier: GPL-3.0-only
#pragma once

inline constexpr const char *TikTokMobileOutputId = "tiktok_mobile_rtmp_output";
inline constexpr const char *TikTokDesktopHevcOutputId = "tiktok_desktop_hevc_rtmp_output";
inline constexpr const char *TikTokStartupMetadataSetting = "tiktok_startup_sign_result";
inline constexpr const char *TikTokMetadataPlatformSetting = "tiktok_meta_platform";
inline constexpr const char *TikTokMetadataModelSetting = "tiktok_meta_model";
inline constexpr const char *TikTokMetadataOsVersionSetting = "tiktok_meta_os_version";
// Media SDK version for onMetaData; empty uses the built-in Lyrax/MusicallyCore version.
inline constexpr const char *TikTokMetadataSdkVersionSetting = "tiktok_meta_sdk_version";

void RegisterTikTokRtmpOutputs();

#ifdef TIKTOK_RTMP_TESTING
#include <atomic>
// Test builds only: delay every network send chunk to simulate a slow uplink.
extern std::atomic<int> TikTokRtmpTestSendDelayMs;
#endif
