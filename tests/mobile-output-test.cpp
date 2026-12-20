// SPDX-License-Identifier: GPL-3.0-only
// Offline integration: real libobs capture lifecycle and real FFmpeg FLV muxing.
#include "tiktok-mobile-output.h"
#include <obs.hpp>
#include <obs-module.h>
#include <QApplication>
#include <QTemporaryDir>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QElapsedTimer>
#include <Windows.h>
#include <atomic>
#include <iostream>
#include <stdexcept>

static void Check(bool ok, const char *why) { if (!ok) throw std::runtime_error(why); }

// Keys of the first FLV script tag's onMetaData ECMA array, in wire order.
static QStringList MetadataKeys(const QByteArray &flv)
{
    QStringList keys;
    if (flv.size() < 24 || static_cast<uint8_t>(flv[13]) != 18) return keys;
    const auto u8 = [&](qsizetype i) { return static_cast<uint8_t>(flv[i]); };
    const qsizetype end = 24 + ((u8(14) << 16) | (u8(15) << 8) | u8(16));
    qsizetype p = 24;
    if (end > flv.size() || u8(p) != 2) return {};
    p += 3 + ((u8(p + 1) << 8) | u8(p + 2));
    if (p >= end || u8(p) != 8) return {};
    const auto count = (u8(p + 1) << 24) | (u8(p + 2) << 16) | (u8(p + 3) << 8) | u8(p + 4);
    p += 5;
    while (p + 3 <= end && !(u8(p) == 0 && u8(p + 1) == 0 && u8(p + 2) == 9)) {
        const int len = (u8(p) << 8) | u8(p + 1);
        keys << QString::fromUtf8(flv.mid(p + 2, len));
        p += 2 + len;
        if (p >= end) return {};
        switch (u8(p)) {
        case 0: p += 9; break;
        case 1: p += 2; break;
        case 2: p += 3 + ((u8(p + 1) << 8) | u8(p + 2)); break;
        default: return {};
        }
    }
    return keys.size() == count ? keys : QStringList{};
}
static const char *Name(void *) { return "Offline mobile fixture"; }
static void RegisterCodecs()
{
    obs_encoder_info video{};
    video.id = "mobile_test_h264"; video.type = OBS_ENCODER_VIDEO; video.codec = "h264";
    video.get_name = Name;
    video.create = [](obs_data_t *, obs_encoder_t *) -> void * { return new std::atomic_bool{false}; };
    video.destroy = [](void *data) { delete static_cast<std::atomic_bool *>(data); };
    video.get_video_info = [](void *, video_scale_info *i) { i->format = VIDEO_FORMAT_I420; };
    video.get_extra_data = [](void *state, uint8_t **data, size_t *size) {
        // Match NVENC, which publishes codec headers with its first packet.
        if (!static_cast<std::atomic_bool *>(state)->load()) return false;
        static auto extra = QByteArray::fromHex("0142c00dffe100186742c00ddc1419f9f0110000030001000003003c8f142b8001000468ce0fc8");
        *data = reinterpret_cast<uint8_t *>(extra.data()); *size = extra.size(); return true;
    };
    video.encode = [](void *state, encoder_frame *frame, encoder_packet *packet, bool *received) {
        // Synthetic black 320x180 IDR slices, generated offline with libx264.
        static auto data = QByteArray::fromHex("000000016588843a2628000902c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75e0000000016502888843a2628000902c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9c9d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75e000000016501422210e898a000240b272727272727272727272727272727272727275d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d75d780");
        packet->data = reinterpret_cast<uint8_t *>(data.data()); packet->size = data.size();
        packet->pts = packet->dts = frame->pts; packet->type = OBS_ENCODER_VIDEO;
        static_cast<std::atomic_bool *>(state)->store(true);
        packet->keyframe = true; *received = true; return true;
    };
    obs_register_encoder(&video);
    video.id = "mobile_test_hevc"; video.codec = "hevc";
    video.get_extra_data = [](void *state, uint8_t **data, size_t *size) {
        if (!static_cast<std::atomic_bool *>(state)->load()) return false;
        static auto headers = QByteArray::fromHex(
            "0000000140010c01ffff01600000030090000003000003001e959809"
            "0000000142010101600000030090000003000003001ea020810596566924caf0168080000003008000000f04"
            "000000014401c172b42240");
        *data = reinterpret_cast<uint8_t *>(headers.data()); *size = headers.size(); return true;
    };
    video.encode = [](void *state, encoder_frame *frame, encoder_packet *packet, bool *received) {
        static auto frameData = QByteArray::fromHex("000000012801af0860f929e3ffecb5958ba0");
        packet->data = reinterpret_cast<uint8_t *>(frameData.data()); packet->size = frameData.size();
        packet->pts = packet->dts = frame->pts; packet->type = OBS_ENCODER_VIDEO;
        static_cast<std::atomic_bool *>(state)->store(true);
        packet->keyframe = true; *received = true; return true;
    };
    obs_register_encoder(&video);
    obs_encoder_info audio{};
    audio.id = "mobile_test_aac"; audio.type = OBS_ENCODER_AUDIO; audio.codec = "aac";
    audio.get_name = Name;
    audio.create = [](obs_data_t *, obs_encoder_t *encoder) -> void * { return encoder; };
    audio.destroy = [](void *) {};
    audio.get_frame_size = [](void *) -> size_t { return 1024; };
    audio.get_audio_info = [](void *, audio_convert_info *i) { i->format = AUDIO_FORMAT_FLOAT_PLANAR; };
    audio.get_extra_data = [](void *, uint8_t **data, size_t *size) {
        static uint8_t extra[]{0x11, 0x90, 0x56, 0xe5, 0}; *data = extra; *size = sizeof(extra); return true;
    };
    audio.encode = [](void *, encoder_frame *frame, encoder_packet *packet, bool *received) {
        static auto data = QByteArray::fromHex("de02004c61766336322e32382e31303200422008c11838");
        packet->data = reinterpret_cast<uint8_t *>(data.data()); packet->size = data.size();
        packet->pts = packet->dts = frame->pts; packet->type = OBS_ENCODER_AUDIO;
        *received = true; return true;
    };
    obs_register_encoder(&audio);
    obs_service_info service{}; service.id = "mobile_test_service"; service.get_name = Name;
    service.create = [](obs_data_t *settings, obs_service_t *) -> void * { obs_data_addref(settings); return settings; };
    service.destroy = [](void *data) { obs_data_release(static_cast<obs_data_t *>(data)); };
    service.get_connect_info = [](void *data, uint32_t type) {
        return obs_data_get_string(static_cast<obs_data_t *>(data), type == OBS_SERVICE_CONNECT_INFO_SERVER_URL ? "server" : "key");
    };
    service.get_protocol = [](void *) { return "RTMP"; };
    obs_register_service(&service);
}

static void CheckDesktopOutput(QApplication &app, bool hevc, const QString &outDir = {})
{
    QTemporaryDir temp;
    Check(temp.isValid(), "Temporary folder failed");
    const QString dir = outDir.isEmpty() ? temp.path() : outDir;
    const QString fileName = hevc ? QStringLiteral("desktop-hevc.flv") : QStringLiteral("desktop-h264.flv");
    OBSDataAutoRelease settings = obs_data_create();
    obs_data_set_string(settings, "server", dir.toUtf8().constData());
    obs_data_set_string(settings, "key", fileName.toUtf8().constData());
    OBSServiceAutoRelease service = obs_service_create("mobile_test_service", "desktop test", settings, nullptr);
    OBSEncoder video = obs_video_encoder_create(hevc ? "mobile_test_hevc" : "mobile_test_h264", "desktop video", nullptr, nullptr);
    OBSEncoder audio = obs_audio_encoder_create("mobile_test_aac", "desktop audio", nullptr, 0, nullptr);
    obs_encoder_set_video(video, obs_get_video());
    obs_encoder_set_audio(audio, obs_get_audio());
    OBSOutputAutoRelease output = obs_output_create(TikTokDesktopHevcOutputId, hevc ? "desktop HEVC test" : "desktop H264 test", nullptr, nullptr);
    Check(bool(output), "Create the desktop output");
    obs_output_set_video_encoder(output, video);
    obs_output_set_audio_encoder(output, audio, 0);
    obs_output_set_service(output, service);
    obs_output_set_reconnect_settings(output, 0, 0);
    Check(obs_output_start(output), "Desktop output should start without mobile startup metadata");
    QElapsedTimer timer;
    timer.start();
    while (obs_output_get_total_bytes(output) < 160 && timer.elapsed() < 5000) {
        app.processEvents();
        QThread::msleep(10);
    }
    Check(obs_output_get_total_bytes(output) >= 160, "Desktop output did not mux media");
    obs_output_stop(output);
    while (obs_output_active(output) && timer.elapsed() < 7000) {
        app.processEvents();
        QThread::msleep(10);
    }
    Check(!obs_output_active(output), "Desktop output did not stop");
    QFile file(dir + '/' + fileName);
    Check(file.open(QIODevice::ReadOnly), "Desktop FLV fixture not written");
    const auto bytes = file.readAll();
    Check(bytes.startsWith("FLV"), "Invalid desktop FLV output");
    bool sawSequenceHeader = false, sawVideoFrame = false;
    const uint8_t expectedCodecId = hevc ? 12 : 7;
    for (qsizetype pos = 13; pos + 15 <= bytes.size();) {
        const auto at = [&](qsizetype offset) { return static_cast<uint8_t>(bytes[pos + offset]); };
        const int size = (at(1) << 16) | (at(2) << 8) | at(3);
        Check(pos + 15 + size <= bytes.size(), "Incomplete desktop FLV tag");
        if (at(0) == 9) {
            Check(size > 5 && (at(11) & 0x8f) == expectedCodecId, "Expected matching desktop video codec ID");
            sawSequenceHeader |= at(12) == 0 && at(16) == 1;
            sawVideoFrame |= at(12) == 1;
        }
        const uint32_t previousTagSize = (uint32_t(at(11 + size)) << 24) |
            (uint32_t(at(12 + size)) << 16) | (uint32_t(at(13 + size)) << 8) | at(14 + size);
        Check(previousTagSize == static_cast<uint32_t>(11 + size), "Invalid desktop FLV previous tag size");
        pos += 15 + size;
    }
    Check(sawSequenceHeader && sawVideoFrame, "Missing desktop video configuration or media");
    Check(!bytes.contains("signResult"), "Desktop FLV should have no mobile startup metadata");
    Check(!bytes.contains("Lavf") && !bytes.contains("filesize") && !bytes.contains("os_version"),
        "Desktop FLV should carry no FFmpeg-only or 1.40.2-only metadata");
    Check(MetadataKeys(bytes) == QStringList{"duration", "fileSize", "width", "height", "framerate", "videodatarate",
        "interval", "videocodecid", "platform", "audiodatarate", "audiosamplerate", "stereo", "min_bitrate",
        "max_bitrate", "default_bitrate", "is_hardware_encode", "audiosamplesize", "audiocodecid", "audiochannels",
        "sdk_version", "model", "Encoder"}, "Desktop onMetaData matches MediaSDK 1.41.2 field order");
}

// A slow uplink drops video until it recovers instead of disconnecting, like OBS's RTMP output.
static void CheckSlowUplink(QApplication &app)
{
    QTemporaryDir temp;
    Check(temp.isValid(), "Temporary folder failed");
    OBSDataAutoRelease settings = obs_data_create();
    obs_data_set_string(settings, "server", temp.path().toUtf8().constData());
    obs_data_set_string(settings, "key", "slow-uplink.flv");
    OBSServiceAutoRelease service = obs_service_create("mobile_test_service", "slow uplink", settings, nullptr);
    OBSEncoder video = obs_video_encoder_create("mobile_test_h264", "slow video", nullptr, nullptr);
    OBSEncoder audio = obs_audio_encoder_create("mobile_test_aac", "slow audio", nullptr, 0, nullptr);
    obs_encoder_set_video(video, obs_get_video());
    obs_encoder_set_audio(audio, obs_get_audio());
    OBSOutputAutoRelease output = obs_output_create(TikTokDesktopHevcOutputId, "slow uplink test", nullptr, nullptr);
    obs_output_set_video_encoder(output, video);
    obs_output_set_audio_encoder(output, audio, 0);
    obs_output_set_service(output, service);
    obs_output_set_reconnect_settings(output, 0, 0);
    const auto pump = [&](int ms, const auto &done) {
        QElapsedTimer timer; timer.start();
        while (!done() && timer.elapsed() < ms) { app.processEvents(); QThread::msleep(10); }
        return done();
    };
    Check(obs_output_start(output), "Slow-uplink output should start");
    Check(pump(5000, [&] { return obs_output_get_total_bytes(output) >= 160; }), "Slow-uplink output did not start muxing");
    // About 20 sends per second cannot keep up with 30 fps video plus 47 audio packets per second.
    TikTokRtmpTestSendDelayMs = 50;
    Check(pump(15000, [&] { return obs_output_get_frames_dropped(output) > 0; }),
        "A congested uplink should drop video frames");
    Check(obs_output_active(output), "A congested uplink must not disconnect while data still flows");
    TikTokRtmpTestSendDelayMs = 0;
    const auto recovered = [&] {
        const int before = obs_output_get_frames_dropped(output);
        pump(1500, [] { return false; });
        return obs_output_get_frames_dropped(output) == before;
    };
    Check(pump(15000, recovered), "Video should resume once the uplink recovers");
    const auto bytes = obs_output_get_total_bytes(output);
    Check(pump(3000, [&] { return obs_output_get_total_bytes(output) > bytes; }) && obs_output_active(output),
        "The same connection keeps streaming after recovery");
    obs_output_stop(output);
    Check(pump(7000, [&] { return !obs_output_active(output); }), "Slow-uplink output did not stop");
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    try {
        Check(argc > 1, "OBS data directory required");
#pragma warning(suppress: 4996)
        obs_add_data_path((QByteArray(argv[1]) + '/').constData());
        Check(obs_startup("en-US", nullptr, nullptr), "OBS startup failed");
        wchar_t modulePath[32768]{};
        GetModuleFileNameW(GetModuleHandleW(L"obs.dll"), modulePath, 32768);
        const auto graphics = (QFileInfo(QString::fromWCharArray(modulePath)).absolutePath() + "/libobs-d3d11.dll").toUtf8();
        obs_video_info video{}; video.graphics_module = graphics.constData(); video.fps_num = 30000; video.fps_den = 1001;
        video.base_width = video.output_width = 320; video.base_height = video.output_height = 180;
        video.output_format = VIDEO_FORMAT_NV12; video.colorspace = VIDEO_CS_709; video.range = VIDEO_RANGE_PARTIAL;
        video.gpu_conversion = true; video.scale_type = OBS_SCALE_BICUBIC;
        Check(obs_reset_video(&video) == OBS_VIDEO_SUCCESS, "Video initialization failed");
        obs_audio_info audio{48000, SPEAKERS_STEREO}; Check(obs_reset_audio(&audio), "Audio initialization failed");
        RegisterCodecs(); RegisterTikTokRtmpOutputs();
        {
            QTemporaryDir temp; Check(temp.isValid(), "Temporary folder failed");
            OBSDataAutoRelease settings = obs_data_create();
            const QByteArray startup = R"({"frametype":"1","lid":"1","signinfo":"fixture","signvalue":"fixture","signversion":"2.0"})";
            obs_data_set_string(settings, TikTokStartupMetadataSetting, startup.constData());
            obs_data_set_string(settings, TikTokMetadataPlatformSetting, "android");
            obs_data_set_string(settings, TikTokMetadataModelSetting, "SM-S911B");
            obs_data_set_string(settings, TikTokMetadataOsVersionSetting, "13");
            OBSDataAutoRelease serviceSettings = obs_data_create();
            obs_data_set_string(serviceSettings, "server", argc > 2 ? argv[2] : temp.path().toUtf8().constData());
            obs_data_set_string(serviceSettings, "key", "mobile.flv");
            OBSServiceAutoRelease service = obs_service_create("mobile_test_service", "test", serviceSettings, nullptr);
            OBSEncoder v = obs_video_encoder_create("mobile_test_h264", "video", nullptr, nullptr);
            OBSEncoder a = obs_audio_encoder_create("mobile_test_aac", "audio", nullptr, 0, nullptr);
            obs_encoder_set_video(v, obs_get_video()); obs_encoder_set_audio(a, obs_get_audio());
            std::atomic_bool stopped{false};
            const auto makeOutput = [&] {
                OBSOutputAutoRelease output = obs_output_create(TikTokMobileOutputId, "mobile test", settings, nullptr);
                Check(bool(output), "Create the mobile output");
                obs_output_set_video_encoder(output, v);
                obs_output_set_audio_encoder(output, a, 0);
                obs_output_set_service(output, service);
                obs_output_set_reconnect_settings(output, 0, 0);
                signal_handler_connect(obs_output_get_signal_handler(output), "stop", [](void *p, calldata_t *) {
                    *static_cast<std::atomic_bool *>(p) = true;
                }, &stopped);
                return output;
            };
            auto output = makeOutput();
            // Restart the same output, then release active outputs directly from the GUI thread.
            for (int attempt = 0; attempt < (argc > 2 ? 1 : 4); ++attempt) {
                stopped = false;
                Check(obs_output_start(output), "Mobile output did not start");
                QElapsedTimer timer; timer.start();
                while (obs_output_get_total_bytes(output) < 4096 && !stopped && timer.elapsed() < 5000) {
                    app.processEvents(); QThread::msleep(10);
                }
                Check(!stopped && obs_output_get_total_bytes(output) >= 4096, "Mobile output did not mux video packets");
                if (attempt >= 2) {
                    Check(obs_output_active(output), "Expected an active mobile output before GUI teardown");
                    if (attempt == 3) obs_output_force_stop(output);
                    output = nullptr;
                    Check(stopped, "Releasing the output must complete the stop without processing GUI events");
                    if (attempt == 2) output = makeOutput();
                    continue;
                }
                if (argc > 2) { QThread::msleep(1200); app.processEvents(); }
                obs_output_stop(output);
                while (!stopped && timer.elapsed() < 7000) { app.processEvents(); QThread::msleep(10); }
                Check(stopped, "Mobile output did not stop promptly");
                if (argc > 2) continue;  // caller checks metadata captured by the local RTMP receiver
                QFile file(temp.filePath("mobile.flv")); Check(file.open(QIODevice::ReadOnly), "FLV fixture not written");
                const auto bytes = file.readAll();
                Check(bytes.startsWith("FLV"), "Invalid FLV output");
                Check(bytes.size() > 24 && static_cast<uint8_t>(bytes[13]) == 18, "Missing FLV script metadata tag");
                const auto scriptSize = (static_cast<uint8_t>(bytes[14]) << 16) |
                    (static_cast<uint8_t>(bytes[15]) << 8) | static_cast<uint8_t>(bytes[16]);
                const auto metadata = bytes.mid(24, scriptSize);
                Check(metadata.contains("onMetaData") && metadata.contains("signResult") && metadata.contains(startup),
                    "Type-1 signature missing from real muxer metadata");
                Check(metadata.contains("platform") && metadata.contains("android") &&
                    metadata.contains("model") && metadata.contains("SM-S911B") &&
                    metadata.contains("os_version") && metadata.contains("sdk_version") &&
                    metadata.contains("start_time") && metadata.contains("push_protocol") &&
                    metadata.contains("is_hardware_encode") && metadata.contains("default_bitrate") &&
                    metadata.contains("min_bitrate") && metadata.contains("max_bitrate") &&
                    metadata.contains("interval") && !metadata.contains("Lavf") && !metadata.contains("bytedmediasdk"),
                    "Mobile FLV metadata missing Lyrax device/stream fields or contains forbidden encoder tags");
                Check(MetadataKeys(bytes) == QStringList{"duration", "width", "height", "framerate", "videodatarate",
                    "interval", "videocodecid", "audiodatarate", "audiosamplerate", "stereo", "audiosamplesize",
                    "audiocodecid", "default_bitrate", "is_hardware_encode", "max_bitrate", "min_bitrate", "model",
                    "os_version", "platform", "push_protocol", "sdk_version", "signResult", "start_time"},
                    "Mobile onMetaData matches the Lyrax writer order without filesize");
                bool sawAudio = false;
                int previousVideoMs = -1, videoFrames = 0;
                for (qsizetype pos = 13; pos + 15 <= bytes.size();) {
                    const auto size = (static_cast<uint8_t>(bytes[pos + 1]) << 16) |
                        (static_cast<uint8_t>(bytes[pos + 2]) << 8) | static_cast<uint8_t>(bytes[pos + 3]);
                    if (pos + 15 + size > bytes.size()) break;
                    if (size > 1 && bytes[pos + 12] == 1) {
                        const auto tag = static_cast<uint8_t>(bytes[pos]);
                        sawAudio |= tag == 8;
                        if (tag == 9) {
                            const auto ms = (static_cast<uint8_t>(bytes[pos + 4]) << 16) |
                                (static_cast<uint8_t>(bytes[pos + 5]) << 8) | static_cast<uint8_t>(bytes[pos + 6]);
                            if (previousVideoMs >= 0) {
                                const auto delta = ms - previousVideoMs;
                                Check(delta == 33 || delta == 34, "Video timestamps must follow the OBS fractional frame rate");
                            }
                            previousVideoMs = ms;
                            ++videoFrames;
                        }
                    }
                    pos += 15 + size;
                }
                Check(videoFrames >= 2 && sawAudio, "Muxer must emit both video and silent AAC packets");
            }
        }
        const QString outDir = argc > 2 ? QString::fromLocal8Bit(argv[2]) : QString();
        CheckDesktopOutput(app, false, outDir);
        CheckDesktopOutput(app, true, outDir);
        CheckSlowUplink(app);
        obs_shutdown();
        std::cout << "Mobile output metadata, media packets, stop and restart passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
