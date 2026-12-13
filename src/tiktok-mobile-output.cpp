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
#include <vector>
#include <climits>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <thread>

namespace {
constexpr size_t MaxQueuedBytes = 32 * 1024 * 1024;
using Clock = std::chrono::steady_clock;

struct Packet {
    std::vector<uint8_t> data;
    int64_t pts, dts;
    AVRational timebase;
    bool video, keyframe;
};

// The legacy HEVC framing uses an AVC-style FLV video header with codec ID 12.
struct LegacyHevcFlv {
    AVIOContext *network = nullptr;
    std::vector<uint8_t> buffer;
    bool sentHeader = false;

    int Send(const uint8_t *data, int size)
    {
        avio_write(network, data, size);
        avio_flush(network);
        return network->error;
    }

    int Tag(uint8_t *header, int size)
    {
        constexpr int tagHeaderSize = 11;
        auto *data = header + tagHeaderSize;
        const auto type = header[0] & 31;
        if (type == 18) {
            constexpr uint8_t property[]{0, 12, 'v', 'i', 'd', 'e', 'o', 'c', 'o', 'd', 'e', 'c', 'i', 'd', 0};
            auto *match = std::search(data, data + size, std::begin(property), std::end(property));
            if (data + size - match >= static_cast<ptrdiff_t>(sizeof(property) + sizeof(uint64_t)))
                AV_WB64(match + sizeof(property), av_double2int(12.0));
        } else if (type == 9 && size >= 5 && (data[0] & 0x80) && memcmp(data + 1, "hvc1", 4) == 0) {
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
        auto &s = *static_cast<LegacyHevcFlv *>(opaque);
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
    std::atomic_bool stop{false}, failed{false};
    std::atomic<int64_t> ioDeadline{0};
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
        return s.stop || s.failed || (deadline && now >= deadline);
    }

    void Deadline()
    {
        ioDeadline = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count() + 10000;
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
        if (desktopHevc) {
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
                stream->avg_frame_rate = desktopHevc
                    ? av_div_q(canvasRate, {static_cast<int>(obs_encoder_get_frame_rate_divisor(encoder)), 1})
                    : canvasRate;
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

    void Run(std::string url, std::string startup, uint64_t runGeneration)
    {
        AVFormatContext *format = nullptr;
        LegacyHevcFlv legacy;
        bool capturing = false, header = false;
        const char *failure = "Could not initialize the TikTok FLV muxer.";
        int status = avformat_alloc_output_context2(&format, nullptr, "flv", url.c_str());
        if (status >= 0 && format) {
            format->interrupt_callback = {Interrupt, this};
            format->flags |= AVFMT_FLAG_FLUSH_PACKETS;
            if (!desktopHevc)
                status = av_dict_set(&format->metadata, "signResult", startup.c_str(), 0);
            if (status >= 0) {
                failure = "Could not open the TikTok RTMP connection.";
                Deadline();
                AVDictionary *options = nullptr;
                status = av_dict_set(&options, "rw_timeout", "5000000", 0);
                if (status >= 0 && url.rfind("rtmps://", 0) == 0)
                    status = av_dict_set(&options, "tls_verify", "1", 0);
                if (status >= 0 && desktopHevc)
                    status = av_dict_set(&options, "tcp_nodelay", "1", 0);
                if (status >= 0)
                    status = avio_open2(desktopHevc ? &legacy.network : &format->pb, url.c_str(),
                        AVIO_FLAG_WRITE, &format->interrupt_callback, &options);
                av_dict_free(&options);
                if (status >= 0 && desktopHevc) {
                    constexpr int bufferSize = 32 * 1024;
                    auto *buffer = static_cast<uint8_t *>(av_malloc(bufferSize));
                    if (buffer) format->pb = avio_alloc_context(buffer, bufferSize, 1, &legacy, nullptr, LegacyHevcFlv::Write, nullptr);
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
                    if (desktopHevc)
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
        if (status < 0 || !capturing) failed = true;
        if (format) {
            if (header && !stop && !failed && status >= 0) { Deadline(); av_write_trailer(format); }
            if (desktopHevc) {
                if (format->pb) {
                    av_freep(&format->pb->buffer);
                    avio_context_free(&format->pb);
                }
                if (legacy.network) { Deadline(); avio_closep(&legacy.network); }
            } else if (format->pb) { Deadline(); avio_closep(&format->pb); }
            avformat_free_context(format);
        }
        if (stop) return;
        // Do not log URLs, stream keys, or signed metadata.
        blog(LOG_WARNING, "[obs-multi-rtmp] %s (status %d)", failure, status);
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
        obs_data_release(settings);
        if (!server || !*server || !key || !*key || (!desktopHevc && startup.empty())) return false;
        std::string url = server;
        if (url.back() != '/') url += '/';
        url += key;
        { std::lock_guard lock(packetMutex); queue.clear(); queuedBytes = 0; gotVideo = false; }
        stop = false; failed = false; totalBytes = 0; ioDeadline = 0;
        worker = std::thread([this, url = std::move(url), startup = std::move(startup), runGeneration = ++generation] {
            Run(url, startup, runGeneration);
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
        if (packet->timebase_den <= 0 || packet->size > INT_MAX ||
            packet->size > MaxQueuedBytes - queuedBytes) { failed = true; wake.notify_all(); return; }
        if (packet->dts_usec < baseDtsUs) return;
        // OBS timestamps already count numerator ticks, and audio packets can
        // have a zero timebase numerator. Match OBS's own FLV muxer.
        queue.push_back({{packet->data, packet->data + packet->size}, packet->pts, packet->dts,
            {1, packet->timebase_den}, video, packet->keyframe});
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
