// SPDX-License-Identifier: GPL-3.0-only
// Encoded TikTok RTMP transport for mobile startup metadata and desktop HEVC.
#include "tiktok-mobile-output.h"

#include <obs-module.h>
#include <obs.hpp>
#include <obs-avc.h>
#include <obs-hevc.h>
#include <QObject>
#include <QMetaObject>
#include <media-io/audio-io.h>
#include <media-io/video-io.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intfloat.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mem.h>
}

#include <atomic>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>
#include <climits>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <functional>
#include <new>
#include <string>
#include <thread>

#ifdef TIKTOK_RTMP_TESTING
std::atomic<int> TikTokRtmpTestSendDelayMs{0};
#endif

namespace {
constexpr size_t MaxQueuedBytes = 32 * 1024 * 1024;
// Like OBS's RTMP output, a slow uplink costs frames rather than the connection:
// once this much video is waiting, video is dropped until the next keyframe.
constexpr int64_t DropThresholdUs = 2000000;
// The connection is only abandoned when no data at all is accepted for this long.
constexpr int64_t StallTimeoutMs = 20000;
constexpr int64_t ConnectTimeoutMs = 10000;
constexpr int SendChunkSize = 16 * 1024;
using Clock = std::chrono::steady_clock;

struct Packet {
    std::vector<uint8_t> data;
    int64_t pts, dts;
    AVRational timebase;
    bool video, keyframe;
    int64_t dtsUs;
};

struct AmfProp {
    enum class Type { Number, Boolean, String } type;
    std::string key;
    double numValue = 0.0;
    bool boolValue = false;
    std::string strValue;

    static AmfProp Number(std::string k, double v) { return {Type::Number, std::move(k), v, false, {}}; }
    static AmfProp Boolean(std::string k, bool v) { return {Type::Boolean, std::move(k), 0.0, v, {}}; }
    static AmfProp String(std::string k, std::string v) { return {Type::String, std::move(k), 0.0, false, std::move(v)}; }
};

static bool IsHardwareVideoEncoder(obs_encoder_t *encoder)
{
    const char *id = encoder ? obs_encoder_get_id(encoder) : nullptr;
    if (!id) return false;
    std::string lower(id);
    for (char &c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return lower.find("nvenc") != std::string::npos || lower.find("qsv") != std::string::npos ||
        lower.find("amf") != std::string::npos || lower.find("amd") != std::string::npos ||
        lower.find("vaapi") != std::string::npos || lower.find("vt_") != std::string::npos ||
        lower.find("videotoolbox") != std::string::npos || lower.find("apple") != std::string::npos;
}

// FLV filter: replaces FFmpeg's onMetaData with the complete AMF0 object written by
// TikTok LIVE Studio's MediaSDK (desktop) or Lyrax (mobile), and rewrites Enhanced FLV
// HEVC packets to legacy codec ID 12 when needed.
struct TikTokFlvFilter {
    AVIOContext *network = nullptr;
    // Called whenever a chunk has been accepted by the network.
    std::function<void()> progress;
    bool rewriteHevc = false;
    std::vector<AmfProp> metadataProps;
    std::vector<uint8_t> buffer;
    bool sentHeader = false;

    int Send(const uint8_t *data, int size)
    {
        // Chunked so a slow but moving uplink keeps extending the stall timer.
        for (int offset = 0; offset < size && network->error >= 0; offset += SendChunkSize) {
#ifdef TIKTOK_RTMP_TESTING
            if (const int delay = TikTokRtmpTestSendDelayMs.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
#endif
            avio_write(network, data + offset, std::min(SendChunkSize, size - offset));
            avio_flush(network);
            if (network->error >= 0 && progress) progress();
        }
        return network->error;
    }

    int Tag(uint8_t *header, int size)
    {
        constexpr int tagHeaderSize = 11;
        auto *data = header + tagHeaderSize;
        const auto type = header[0] & 31;
        if (type == 18) {
            if (rewriteHevc) {
                constexpr uint8_t property[]{0, 12, 'v', 'i', 'd', 'e', 'o', 'c', 'o', 'd', 'e', 'c', 'i', 'd', 0};
                auto *match = std::search(data, data + size, std::begin(property), std::end(property));
                if (data + size - match >= static_cast<ptrdiff_t>(sizeof(property) + sizeof(uint64_t)))
                    AV_WB64(match + sizeof(property), av_double2int(12.0));
            }
            constexpr uint8_t metaName[]{2, 0, 10, 'o', 'n', 'M', 'e', 't', 'a', 'D', 'a', 't', 'a'};
            if (!metadataProps.empty() && size >= static_cast<int>(sizeof(metaName)) &&
                memcmp(data, metaName, sizeof(metaName)) == 0) {
                // Replace FFmpeg's onMetaData with the SDK's own field order and types.
                std::vector<uint8_t> encoded(std::begin(metaName), std::end(metaName));
                encoded.push_back(8);
                encoded.insert(encoded.end(), 4, 0);
                uint32_t count = 0;
                for (const auto &prop : metadataProps) {
                    if (prop.key.empty() || prop.key.size() > 0xffff) continue;
                    encoded.push_back(static_cast<uint8_t>(prop.key.size() >> 8));
                    encoded.push_back(static_cast<uint8_t>(prop.key.size() & 0xff));
                    encoded.insert(encoded.end(), prop.key.begin(), prop.key.end());
                    if (prop.type == AmfProp::Type::Number) {
                        encoded.push_back(0);
                        uint8_t buf[8];
                        AV_WB64(buf, av_double2int(prop.numValue));
                        encoded.insert(encoded.end(), std::begin(buf), std::end(buf));
                    } else if (prop.type == AmfProp::Type::Boolean) {
                        encoded.push_back(1);
                        encoded.push_back(prop.boolValue ? 1 : 0);
                    } else {
                        const size_t slen = std::min<size_t>(prop.strValue.size(), 0xffff);
                        encoded.push_back(2);
                        encoded.push_back(static_cast<uint8_t>(slen >> 8));
                        encoded.push_back(static_cast<uint8_t>(slen & 0xff));
                        encoded.insert(encoded.end(), prop.strValue.begin(), prop.strValue.begin() + slen);
                    }
                    ++count;
                }
                encoded.insert(encoded.end(), {0, 0, 9});
                AV_WB32(encoded.data() + sizeof(metaName) + 1, count);
                if (encoded.size() > 0xffffff) return AVERROR_INVALIDDATA;
                const int newSize = static_cast<int>(encoded.size());
                std::vector<uint8_t> tag(header, header + tagHeaderSize);
                AV_WB24(tag.data() + 1, newSize);
                tag.insert(tag.end(), encoded.begin(), encoded.end());
                uint8_t tail[4];
                AV_WB32(tail, static_cast<uint32_t>(tagHeaderSize + newSize));
                tag.insert(tag.end(), std::begin(tail), std::end(tail));
                return Send(tag.data(), static_cast<int>(tag.size()));
            }
        } else if (rewriteHevc && type == 9 && size >= 5 && (data[0] & 0x80) && memcmp(data + 1, "hvc1", 4) == 0) {
            const uint8_t packetType = data[0] & 15;
            const uint8_t frameAndCodec = (((data[0] >> 4) & 7) << 4) | 12;
            switch (packetType) {
            case 4: return 0; // Enhanced video metadata has no legacy equivalent.
            case 0:
            case 2:
            case 3: {
                data[0] = frameAndCodec;
                data[1] = packetType == 3 ? 1 : packetType;
                memset(data + 2, 0, 3);
                break;
            }
            case 1: {
                if (size < 8) return AVERROR_INVALIDDATA;
                memmove(data + 2, data + 5, size - 5);
                data[0] = frameAndCodec;
                data[1] = 1;
                size -= 3;
                AV_WB24(header + 1, size);
                AV_WB32(data + size, size + tagHeaderSize);
                break;
            }
            default: return AVERROR_INVALIDDATA;
            }
        }
        return Send(header, tagHeaderSize + size + 4);
    }

    // avio_alloc_context passes uint8_t* on FFmpeg 6 and const uint8_t* on newer releases.
    template<typename Byte>
    static int Write(void *opaque, Byte *data, int size)
    {
        auto &s = *static_cast<TikTokFlvFilter *>(opaque);
        try {
            s.buffer.insert(s.buffer.end(), data, data + size);
        } catch (const std::bad_alloc &) {
            return AVERROR(ENOMEM);
        }
        size_t sent = 0;
        if (!s.sentHeader) {
            // FFmpeg's FLV muxer emits the nine-byte file header and four-byte previous tag size.
            if (s.buffer.size() < 13) return size;
            if (memcmp(s.buffer.data(), "FLV", 3) != 0 || AV_RB32(s.buffer.data() + 5) != 9)
                return AVERROR_INVALIDDATA;
            if (const int status = s.Send(s.buffer.data(), 13); status < 0) return status;
            s.sentHeader = true;
            sent = 13;
        }
        while (s.buffer.size() - sent >= 15) {
            auto *header = s.buffer.data() + sent;
            const int payload = AV_RB24(header + 1);
            const auto tagSize = static_cast<size_t>(15 + payload);
            if (tagSize > s.buffer.size() - sent) break;
            if (const int status = s.Tag(header, payload); status < 0) return status;
            sent += tagSize;
        }
        if (sent) s.buffer.erase(s.buffer.begin(), s.buffer.begin() + sent);
        return size;
    }
};

struct TikTokRtmpOutput {
    obs_output_t *output;
    const bool desktopHevc;
    std::thread worker;
    QObject notifications;
    std::mutex workerMutex;
    uint64_t generation = 0;
    std::mutex packetMutex;
    std::condition_variable wake;
    std::deque<Packet> queue;
    size_t queuedBytes = 0;
    bool gotVideo = false;
    std::atomic_bool stop{false}, failed{false}, stalled{false}, overflowed{false};
    std::atomic<int64_t> ioDeadline{0};
    // Congestion handling (guarded by packetMutex) and OBS's dropped-frame counter.
    bool dropping = false;
    int episodeDrops = 0;
    std::atomic<int> droppedFrames{0};
    std::atomic<uint64_t> totalBytes{0};
    int64_t baseDtsUs = 0;

    TikTokRtmpOutput(obs_output_t *value, bool desktopHevc) : output(value), desktopHevc(desktopHevc) {}
    ~TikTokRtmpOutput() { CancelWorker(); }

    void CancelWorker()
    {
        {
            std::lock_guard lock(packetMutex);
            stop = true;
        }
        wake.notify_all();
        if (worker.joinable()) worker.join();
    }

    static int Interrupt(void *opaque)
    {
        auto &s = *static_cast<TikTokRtmpOutput *>(opaque);
        const auto deadline = s.ioDeadline.load();
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
        if (deadline && now >= deadline) s.stalled = true;
        return s.stop || s.failed || s.stalled;
    }

    // Abort network I/O that makes no progress for this long; data accepted by the
    // network pushes the deadline out again (see TikTokFlvFilter::progress).
    void Deadline(int64_t ms = StallTimeoutMs)
    {
        ioDeadline = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count() + ms;
    }

    bool AddStream(AVFormatContext *format, obs_encoder_t *encoder, bool video)
    {
        const auto *codec = encoder ? obs_encoder_get_codec(encoder) : nullptr;
        AVCodecID id = AV_CODEC_ID_NONE;
        if (codec && video && strcmp(codec, "h264") == 0) id = AV_CODEC_ID_H264;
        if (codec && video && strcmp(codec, "hevc") == 0) id = AV_CODEC_ID_HEVC;
        if (codec && !video && strcmp(codec, "aac") == 0) id = AV_CODEC_ID_AAC;
        if (id == AV_CODEC_ID_NONE) return false;
        auto *stream = avformat_new_stream(format, nullptr);
        if (!stream) return false;
        stream->time_base = {1, 1000};
        stream->codecpar->codec_type = video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
        stream->codecpar->codec_id = id;
        {
            OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
            const auto bitrate = obs_data_get_int(settings, "bitrate");
            if (bitrate > 0) stream->codecpar->bit_rate = bitrate * 1000;
        }
        if (video) {
            stream->codecpar->width = static_cast<int>(obs_encoder_get_width(encoder));
            stream->codecpar->height = static_cast<int>(obs_encoder_get_height(encoder));
            const video_output_info *info = video_output_get_info(obs_encoder_video(encoder));
            if (info) {
                const AVRational canvasRate{static_cast<int>(info->fps_num), static_cast<int>(info->fps_den)};
                const int divisor = std::max(1, static_cast<int>(obs_encoder_get_frame_rate_divisor(encoder)));
                stream->avg_frame_rate = av_div_q(canvasRate, {divisor, 1});
            }
        } else {
            stream->codecpar->sample_rate = static_cast<int>(obs_encoder_get_sample_rate(encoder));
            av_channel_layout_default(&stream->codecpar->ch_layout,
                static_cast<int>(audio_output_get_channels(obs_encoder_audio(encoder))));
        }
        uint8_t *extra = nullptr;
        size_t size = 0;
        if (!obs_encoder_get_extra_data(encoder, &extra, &size) || !extra || !size || size > INT_MAX) return false;
        uint8_t *normalized = nullptr;
        if (id == AV_CODEC_ID_H264) {
            size = obs_parse_avc_header(&normalized, extra, size);
            if (!normalized || !size) { bfree(normalized); return false; }
            extra = normalized;
        }
        stream->codecpar->extradata = static_cast<uint8_t *>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!stream->codecpar->extradata) { bfree(normalized); return false; }
        memcpy(stream->codecpar->extradata, extra, size);
        stream->codecpar->extradata_size = static_cast<int>(size);
        bfree(normalized);
        return true;
    }

    struct DeviceMetadata {
        std::string platform;
        std::string model;
        std::string osVersion;
        std::string sdkVersion;
    };

    void Run(std::string url, std::string startup, DeviceMetadata deviceMeta, uint64_t runGeneration)
    {
        AVFormatContext *format = nullptr;
        TikTokFlvFilter flvFilter;
        bool capturing = false, header = false;
        auto *videoEnc = obs_output_get_video_encoder(output);
        auto *audioEnc = obs_output_get_audio_encoder(output, 0);
        const char *videoCodec = videoEnc ? obs_encoder_get_codec(videoEnc) : nullptr;
        const bool useLegacyHevc = desktopHevc && videoCodec && strcmp(videoCodec, "hevc") == 0;
        flvFilter.rewriteHevc = useLegacyHevc;
        int64_t videoBitrate = 0;
        int64_t keyintSec = 2;
        if (videoEnc) {
            OBSDataAutoRelease vSettings = obs_encoder_get_settings(videoEnc);
            videoBitrate = obs_data_get_int(vSettings, "bitrate");
            const auto ki = obs_data_get_int(vSettings, "keyint_sec");
            if (ki > 0) keyintSec = ki;
        }
        double fps = 30.0;
        if (videoEnc) {
            const video_output_info *info = video_output_get_info(obs_encoder_video(videoEnc));
            if (info && info->fps_den > 0) {
                const int divisor = std::max(1, static_cast<int>(obs_encoder_get_frame_rate_divisor(videoEnc)));
                fps = static_cast<double>(info->fps_num) / (static_cast<double>(info->fps_den) * divisor);
            }
        }
        const double intervalFrames = static_cast<double>(keyintSec) * std::round(fps);
        const double bitrateKbps = static_cast<double>(std::max<int64_t>(0, videoBitrate));
        int64_t audioBitrate = 0;
        double sampleRate = 48000.0;
        bool stereoAudio = true;
        if (audioEnc) {
            OBSDataAutoRelease aSettings = obs_encoder_get_settings(audioEnc);
            audioBitrate = std::max<int64_t>(0, obs_data_get_int(aSettings, "bitrate"));
            if (const auto rate = obs_encoder_get_sample_rate(audioEnc)) sampleRate = static_cast<double>(rate);
            stereoAudio = audio_output_get_channels(obs_encoder_audio(audioEnc)) == 2;
        }
        const bool hevc = videoCodec && strcmp(videoCodec, "hevc") == 0;
        int width = 0, height = 0;
        if (videoEnc) {
            width = static_cast<int>(obs_encoder_get_width(videoEnc));
            height = static_cast<int>(obs_encoder_get_height(videoEnc));
        }
        if (desktopHevc) {
            // MediaSDK 1.41.2 FlvMetaDataBuilder (mediasdk.dll 0x1802668a0): every value is an
            // integer from its stream config, the three bitrate fields share the target kbps,
            // audio fields are fixed, and the object ends at "Encoder" (no os_version/custom map).
            flvFilter.metadataProps = {
                AmfProp::Number("duration", 0.0),
                AmfProp::Number("fileSize", 0.0),
                AmfProp::Number("width", width),
                AmfProp::Number("height", height),
                AmfProp::Number("framerate", std::round(fps)),
                AmfProp::Number("videodatarate", bitrateKbps),
                AmfProp::Number("interval", intervalFrames),
                AmfProp::Number("videocodecid", hevc ? 12.0 : 7.0),
                AmfProp::String("platform", "windows"),
                AmfProp::Number("audiodatarate", static_cast<double>(audioBitrate)),
                AmfProp::Number("audiosamplerate", 48000.0),
                AmfProp::Boolean("stereo", true),
                AmfProp::Number("min_bitrate", bitrateKbps),
                AmfProp::Number("max_bitrate", bitrateKbps),
                AmfProp::Number("default_bitrate", bitrateKbps),
                AmfProp::Boolean("is_hardware_encode", IsHardwareVideoEncoder(videoEnc)),
                AmfProp::Number("audiosamplesize", 16.0),
                AmfProp::Number("audiocodecid", 10.0),
                AmfProp::Number("audiochannels", 2.0),
                AmfProp::String("sdk_version", "7.33.0.95900"), // LIVE Studio 1.42.4 mediasdk.dll
                AmfProp::String("model", "64-bit"),
                AmfProp::String("Encoder", "bytedmediasdk"),
            };
        } else {
            // Lyrax FLV writer (liblyrax.so 0x61af00): fixed media fields with data rates in
            // bps/1024 and no filesize/encoder, followed by the publisher's metadata members.
            const auto startMs = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            flvFilter.metadataProps = {
                AmfProp::Number("duration", 0.0),
                AmfProp::Number("width", width),
                AmfProp::Number("height", height),
                AmfProp::Number("framerate", fps),
                AmfProp::Number("videodatarate", bitrateKbps * 1000.0 / 1024.0),
                AmfProp::Number("interval", intervalFrames),
                AmfProp::Number("videocodecid", hevc ? 12.0 : 7.0),
                AmfProp::Number("audiodatarate", static_cast<double>(audioBitrate) * 1000.0 / 1024.0),
                AmfProp::Number("audiosamplerate", sampleRate),
                AmfProp::Boolean("stereo", stereoAudio),
                AmfProp::Number("audiosamplesize", 16.0),
                AmfProp::Number("audiocodecid", 10.0),
                // Lyrax collects these in a jsoncpp object, whose members iterate in key order.
                AmfProp::Number("default_bitrate", bitrateKbps),
                AmfProp::Number("is_hardware_encode", 1.0),
                AmfProp::Number("max_bitrate", bitrateKbps),
                AmfProp::Number("min_bitrate", bitrateKbps),
                AmfProp::String("model", deviceMeta.model.empty() ? "Pixel 8" : deviceMeta.model),
                AmfProp::String("os_version", deviceMeta.osVersion.empty() ? "14" : deviceMeta.osVersion),
                AmfProp::String("platform", deviceMeta.platform.empty() ? "android" : deviceMeta.platform),
                AmfProp::String("push_protocol", "rtmp"),
                // The release's Lyrax (Android) / MusicallyCore 46.5.0 (iOS) metadata builders.
                AmfProp::String("sdk_version", !deviceMeta.sdkVersion.empty() ? deviceMeta.sdkVersion
                    : deviceMeta.platform == "ios" ? "7.24.0.84300" : "7.33.0.82300"),
                AmfProp::String("signResult", startup),
                AmfProp::Number("start_time", startMs),
            };
        }
        const char *failure = "Could not initialize the TikTok FLV muxer.";
        int status = avformat_alloc_output_context2(&format, nullptr, "flv", url.c_str());
        if (status >= 0 && format) {
            format->interrupt_callback = {Interrupt, this};
            format->flags |= AVFMT_FLAG_FLUSH_PACKETS | AVFMT_FLAG_BITEXACT;
            if (status >= 0) {
                failure = "Could not open the TikTok RTMP connection.";
                Deadline(ConnectTimeoutMs);
                AVDictionary *options = nullptr;
                status = av_dict_set(&options, "rw_timeout", "5000000", 0);
                if (status >= 0 && url.rfind("rtmps://", 0) == 0)
                    status = av_dict_set(&options, "tls_verify", "1", 0);
                if (status >= 0 && desktopHevc)
                    status = av_dict_set(&options, "tcp_nodelay", "1", 0);
                if (status >= 0)
                    status = avio_open2(&flvFilter.network, url.c_str(),
                        AVIO_FLAG_WRITE, &format->interrupt_callback, &options);
                av_dict_free(&options);
                if (status >= 0) {
                    flvFilter.progress = [this] { if (ioDeadline.load()) Deadline(); };
                    constexpr int bufferSize = 32 * 1024;
                    auto *buffer = static_cast<uint8_t *>(av_malloc(bufferSize));
                    if (buffer) format->pb = avio_alloc_context(buffer, bufferSize, 1, &flvFilter, nullptr, TikTokFlvFilter::Write, nullptr);
                    if (!format->pb) { av_free(buffer); status = AVERROR(ENOMEM); }
                    format->flags |= AVFMT_FLAG_CUSTOM_IO;
                }
            }
            if (status >= 0 && !stop) {
                failure = "Could not start TikTok RTMP capture.";
                ioDeadline = 0;
                capturing = obs_output_begin_data_capture(output, 0);
                if (!capturing) status = AVERROR(EINVAL);
            }
            while (capturing && status >= 0 && !stop && !failed) {
                Packet packet;
                {
                    std::unique_lock lock(packetMutex);
                    wake.wait(lock, [this] { return stop || failed || !queue.empty(); });
                    if (stop || failed) break;
                    packet = std::move(queue.front()); queue.pop_front(); queuedBytes -= packet.data.size();
                }
                if (!header) {
                    // Like OBS RTMP, read codec headers when the first packet
                    // arrives. NVENC publishes them on its first encoded frame.
                    failure = "Could not read the TikTok RTMP encoder headers.";
                    if (!AddStream(format, obs_output_get_video_encoder(output), true) ||
                        !AddStream(format, obs_output_get_audio_encoder(output, 0), false)) {
                        status = AVERROR(EINVAL);
                        break;
                    }
                    failure = "Could not write TikTok RTMP metadata and codec headers.";
                    Deadline();
                    status = avformat_write_header(format, nullptr);
                    if (status < 0) break;
                    header = true;
                    if (useLegacyHevc)
                        blog(LOG_INFO, "[obs-multi-rtmp] '%s' started TikTok RTMP (HEVC, legacy framing).", obs_output_get_name(output));
                }
                failure = "Could not write a TikTok RTMP media packet.";
                auto *avpacket = av_packet_alloc();
                if (!avpacket) { status = AVERROR(ENOMEM); break; }
                encoder_packet source{}, normalized{};
                source.data = packet.data.data(); source.size = packet.data.size();
                source.keyframe = packet.keyframe;
                bool ownsNormalized = false;
                if (packet.video && format->streams[0]->codecpar->codec_id == AV_CODEC_ID_H264) {
                    obs_parse_avc_packet(&normalized, &source); ownsNormalized = true;
                } else if (packet.video && format->streams[0]->codecpar->extradata[0] == 1) {
                    obs_parse_hevc_packet(&normalized, &source); ownsNormalized = true;
                } else {
                    // FFmpeg converts Annex-B HEVC configuration and packets together.
                    normalized = source;
                }
                status = normalized.size > 0 && normalized.size <= INT_MAX
                    ? av_new_packet(avpacket, static_cast<int>(normalized.size)) : AVERROR(EINVAL);
                if (status >= 0) {
                    memcpy(avpacket->data, normalized.data, normalized.size);
                    avpacket->stream_index = packet.video ? 0 : 1;
                    const auto target = format->streams[avpacket->stream_index]->time_base;
                    const auto origin = av_rescale_q(baseDtsUs, {1, 1000000}, target);
                    avpacket->pts = av_rescale_q(packet.pts, packet.timebase, target) - origin;
                    avpacket->dts = av_rescale_q(packet.dts, packet.timebase, target) - origin;
                    if (normalized.keyframe) avpacket->flags |= AV_PKT_FLAG_KEY;
                    Deadline();
                    // libobs already interleaves encoded A/V by DTS before
                    // this output callback; do not queue it a second time.
                    status = av_write_frame(format, avpacket);
                    ioDeadline = 0;
                    if (status >= 0) totalBytes += packet.data.size();
                }
                if (ownsNormalized) obs_encoder_packet_release(&normalized);
                av_packet_free(&avpacket);
            }
        }
        if (status >= 0 && failed) failure = "TikTok RTMP stopped receiving valid encoder packets.";
        if (stalled) failure = "The TikTok RTMP connection stalled: no data was accepted for 20 seconds.";
        else if (overflowed) failure = "The TikTok RTMP send backlog exceeded 32 MB.";
        size_t backlogBytes = 0;
        double backlogSeconds = 0;
        {
            std::lock_guard lock(packetMutex);
            backlogBytes = queuedBytes;
            if (queue.size() > 1) backlogSeconds = (queue.back().dtsUs - queue.front().dtsUs) / 1e6;
        }
        if (status < 0 || !capturing) failed = true;
        if (format) {
            if (header && !stop && !failed && status >= 0) { Deadline(ConnectTimeoutMs); av_write_trailer(format); }
            if (format->pb) {
                av_freep(&format->pb->buffer);
                avio_context_free(&format->pb);
            }
            flvFilter.progress = nullptr;
            if (flvFilter.network) { stalled = false; Deadline(ConnectTimeoutMs); avio_closep(&flvFilter.network); }
            avformat_free_context(format);
        }
        if (stop) return;
        // Do not log URLs, stream keys, or signed metadata.
        blog(LOG_WARNING, "[obs-multi-rtmp] %s (status %d, backlog %.1f s / %zu KB, %d frames dropped)",
            failure, status, backlogSeconds, backlogBytes / 1024, droppedFrames.load());
        obs_output_set_last_error(output, failure);
        // Finish the worker before asking OBS to reconnect. Its reconnect thread
        // can call Start synchronously; signalling from the worker would let
        // that thread join this worker while this worker waits for OBS.
        QMetaObject::invokeMethod(&notifications, [this, runGeneration, weak = OBSGetWeakRef(output)] {
            const auto activeOutput = OBSGetStrongRef(weak);
            if (!activeOutput) return;
            {
                std::lock_guard lock(workerMutex);
                if (stop || generation != runGeneration) return;
                if (worker.joinable()) worker.join();
            }
            obs_output_signal_stop(activeOutput, stop ? OBS_OUTPUT_SUCCESS : OBS_OUTPUT_DISCONNECTED);
        }, Qt::QueuedConnection);
    }

    bool Start()
    {
        std::lock_guard lock(workerMutex);
        if (worker.joinable()) worker.join();
        if (!obs_output_can_begin_data_capture(output, 0) || !obs_output_initialize_encoders(output, 0)) return false;
        auto *service = obs_output_get_service(output);
        const char *server = service ? obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL) : nullptr;
        const char *key = service ? obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_STREAM_KEY) : nullptr;
        auto *settings = obs_output_get_settings(output);
        std::string startup = obs_data_get_string(settings, TikTokStartupMetadataSetting);
        DeviceMetadata deviceMeta{
            obs_data_get_string(settings, TikTokMetadataPlatformSetting),
            obs_data_get_string(settings, TikTokMetadataModelSetting),
            obs_data_get_string(settings, TikTokMetadataOsVersionSetting),
            obs_data_get_string(settings, TikTokMetadataSdkVersionSetting),
        };
        obs_data_release(settings);
        if (!server || !*server || !key || !*key || (!desktopHevc && startup.empty())) return false;
        std::string url = server;
        if (url.back() != '/') url += '/';
        url += key;
        { std::lock_guard lock(packetMutex); queue.clear(); queuedBytes = 0; gotVideo = false; }
        stop = false; failed = false; stalled = false; overflowed = false; totalBytes = 0; ioDeadline = 0;
        { std::lock_guard lock(packetMutex); dropping = false; episodeDrops = 0; }
        worker = std::thread([this, url = std::move(url), startup = std::move(startup), deviceMeta = std::move(deviceMeta), runGeneration = ++generation] {
            Run(url, startup, deviceMeta, runGeneration);
        });
        return true;
    }

    void Stop()
    {
        {
            std::lock_guard lock(workerMutex);
            CancelWorker();
        }
        // libobs can wait for this signal while releasing the output on the GUI thread.
        obs_output_signal_stop(output, OBS_OUTPUT_SUCCESS);
    }

    void Push(encoder_packet *packet)
    {
        std::lock_guard lock(packetMutex);
        if (stop || failed) return;
        if (!packet) { failed = true; wake.notify_all(); return; }
        if (packet->track_idx || !packet->data || !packet->size) return;
        const bool video = packet->type == OBS_ENCODER_VIDEO;
        if (!gotVideo) {
            if (!video || !packet->keyframe) return;
            gotVideo = true; baseDtsUs = packet->dts_usec;
        }
        if (packet->timebase_den <= 0 || packet->size > INT_MAX) { failed = true; wake.notify_all(); return; }
        if (packet->size > MaxQueuedBytes - queuedBytes) { overflowed = true; failed = true; wake.notify_all(); return; }
        if (packet->dts_usec < baseDtsUs) return;
        if (video) {
            // A slow uplink drops video until the next keyframe, as OBS's RTMP output does;
            // audio keeps flowing. Dropping resumes only on a keyframe so the decoder never
            // receives a frame whose references were dropped.
            const int64_t backlogUs = queue.empty() ? 0 : packet->dts_usec - queue.front().dtsUs;
            if (!dropping && backlogUs > DropThresholdUs) {
                dropping = true;
                episodeDrops = 0;
                blog(LOG_WARNING, "[obs-multi-rtmp] '%s' TikTok uplink congested (%.1f s queued): dropping video until it recovers.",
                    obs_output_get_name(output), backlogUs / 1e6);
            }
            if (dropping) {
                if (!packet->keyframe || backlogUs > DropThresholdUs) {
                    ++episodeDrops;
                    ++droppedFrames;
                    return;
                }
                dropping = false;
                blog(LOG_INFO, "[obs-multi-rtmp] '%s' TikTok uplink recovered after %d dropped video frames.",
                    obs_output_get_name(output), episodeDrops);
            }
        }
        // OBS timestamps already count numerator ticks, and audio packets can
        // have a zero timebase numerator. Match OBS's own FLV muxer.
        queue.push_back({{packet->data, packet->data + packet->size}, packet->pts, packet->dts,
            {1, packet->timebase_den}, video, packet->keyframe, packet->dts_usec});
        queuedBytes += packet->size;
        wake.notify_one();
    }
};
}

void RegisterTikTokRtmpOutputs()
{
    avformat_network_init();
    obs_output_info info{};
    info.id = TikTokMobileOutputId;
    info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE;
    info.get_name = [](void *) { return "TikTok mobile RTMP"; };
    info.create = [](obs_data_t *, obs_output_t *output) -> void * { return new TikTokRtmpOutput(output, false); };
    info.destroy = [](void *data) { delete static_cast<TikTokRtmpOutput *>(data); };
    info.start = [](void *data) { return static_cast<TikTokRtmpOutput *>(data)->Start(); };
    info.stop = [](void *data, uint64_t) { static_cast<TikTokRtmpOutput *>(data)->Stop(); };
    info.encoded_packet = [](void *data, encoder_packet *packet) { static_cast<TikTokRtmpOutput *>(data)->Push(packet); };
    info.get_total_bytes = [](void *data) { return static_cast<TikTokRtmpOutput *>(data)->totalBytes.load(); };
    info.get_dropped_frames = [](void *data) { return static_cast<TikTokRtmpOutput *>(data)->droppedFrames.load(); };
    info.encoded_video_codecs = "h264;hevc";
    info.encoded_audio_codecs = "aac";
    info.protocols = "RTMP;RTMPS";
    obs_register_output(&info);

    info.id = TikTokDesktopHevcOutputId;
    info.get_name = [](void *) { return "TikTok desktop RTMP (HEVC)"; };
    info.create = [](obs_data_t *, obs_output_t *output) -> void * { return new TikTokRtmpOutput(output, true); };
    info.encoded_video_codecs = "hevc";
    obs_register_output(&info);
}
