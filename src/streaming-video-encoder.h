#pragma once

#include "canvas-source.h"
#include "output-config.h"
#include <obs.hpp>
#include <array>
#include <cstring>
#include <string_view>
#include <vector>

inline constexpr std::string_view StreamingVideoEncoderPrefix = "obs-streaming:";

inline bool IsStreamingVideoEncoder(std::string_view id)
{
    return id.rfind(StreamingVideoEncoderPrefix, 0) == 0;
}

inline std::string AutomaticStreamingVideoEncoderId(std::string_view canvasId)
{
    return std::string(StreamingVideoEncoderPrefix) + std::string(canvasId) + ":auto";
}

inline bool ReusesStreamingVideo(const DualLayoutConfig& config)
{
    return IsStreamingVideoEncoder(config.portrait.encoderId) || IsStreamingVideoEncoder(config.landscape.encoderId);
}

inline bool SupportsStreamingVideoCodec(std::string_view codecs, std::string_view codec)
{
    while (!codecs.empty()) {
        const auto separator = codecs.find(';');
        if (codecs.substr(0, separator) == codec) return true;
        if (separator == std::string_view::npos) break;
        codecs.remove_prefix(separator + 1);
    }
    return false;
}

struct StreamingVideoEncoder {
    OBSEncoder encoder;
    size_t track;
    const char* codec;
    uint32_t width, height, fpsDivisor;
    std::string id;
};

struct StreamingVideoEncoderCanvases {
    struct Track {
        OBSWeakEncoder encoder;
        OBSWeakCanvas canvas;
    };
    OBSWeakOutput output;
    std::array<Track, MAX_OUTPUT_VIDEO_ENCODERS> tracks;
};

inline StreamingVideoEncoderCanvases streamingVideoEncoderCanvases;

inline void CaptureStreamingVideoEncoderCanvases(obs_output_t* output)
{
    auto& captured = streamingVideoEncoderCanvases;
    captured = {};
    if (!output || obs_output_active(output) || !(obs_output_get_flags(output) & OBS_OUTPUT_MULTI_TRACK_VIDEO)) return;
    captured.output = OBSGetWeakRef(output);
    for (size_t track = 0; track < captured.tracks.size(); ++track) {
        auto* encoder = obs_output_get_video_encoder2(output, track);
        auto* video = encoder ? obs_encoder_parent_video(encoder) : nullptr;
        if (!video) continue;
        OBSWeakCanvas canvas;
        auto match = std::pair{video, &canvas};
        obs_enum_canvases([](void* param, obs_canvas_t* candidate) {
            auto& [video, match] = *static_cast<std::pair<video_t*, OBSWeakCanvas*>*>(param);
            if (obs_canvas_get_video(candidate) != video) return true;
            *match = OBSGetWeakRef(candidate);
            return false;
        }, &match);
        if (canvas) captured.tracks[track] = {OBSGetWeakRef(encoder), std::move(canvas)};
    }
}

inline std::vector<StreamingVideoEncoder> ReadStreamingVideoEncoders(obs_output_t* output, obs_canvas_t* canvas,
    const char* singleOutputCodecs = nullptr)
{
    std::vector<StreamingVideoEncoder> result;
    obs_video_info info{};
    if (!output || !obs_output_active(output) || !ReadFollowCanvasVideo(canvas, info)) return result;

    auto* video = obs_canvas_get_video(canvas);
    const auto& captured = streamingVideoEncoderCanvases;
    const bool sameOutput = captured.output && obs_weak_output_references_output(captured.output, output);
    for (size_t track = 0; track < MAX_OUTPUT_VIDEO_ENCODERS; ++track) {
        OBSEncoder encoder = obs_output_get_video_encoder2(output, track);
        if (!encoder || !obs_encoder_active(encoder)) continue;
        if (obs_encoder_parent_video(encoder) != video) {
            // GPU scaling can change the encoder's video pointer at startup.
            const auto& binding = captured.tracks[track];
            if (!sameOutput || !binding.encoder || !obs_weak_encoder_references_encoder(binding.encoder, encoder) ||
                OBSGetStrongRef(binding.canvas).Get() != canvas) continue;
        }
        const auto* codec = obs_encoder_get_codec(encoder);
        if (!codec || (singleOutputCodecs ? !SupportsStreamingVideoCodec(singleOutputCodecs, codec)
                                       : (strcmp(codec, "h264") && strcmp(codec, "hevc")))) continue;
        const auto width = obs_encoder_get_width(encoder), height = obs_encoder_get_height(encoder);
        if (!width || !height) continue;
        if (!singleOutputCodecs && (width < 64 || width > 4096 || width % 2 || height < 64 || height > 4096 || height % 2 ||
            width == height || (width > height) != (info.output_width > info.output_height))) continue;
        const auto divisor = obs_encoder_get_frame_rate_divisor(encoder);
        if (!divisor) continue;
        // OBS recreates and can reorder renditions at stream start. Check the
        // canvas, slot and format again before using a saved selection.
        const auto id = std::string(StreamingVideoEncoderPrefix) + obs_canvas_get_uuid(canvas) + ":" +
            std::to_string(track) + ":" + codec + ":" + std::to_string(width) + "x" + std::to_string(height) +
            ":" + std::to_string(divisor);
        result.push_back({encoder, track, codec, width, height, divisor, id});
    }
    return result;
}

inline OBSEncoder ResolveStreamingVideoEncoder(obs_output_t* output, obs_canvas_t* canvas, std::string_view id,
    const char* singleOutputCodecs = nullptr)
{
    if (!canvas) return {};
    const bool automatic = id == AutomaticStreamingVideoEncoderId(obs_canvas_get_uuid(canvas));
    for (const auto& track : ReadStreamingVideoEncoders(output, canvas, singleOutputCodecs))
        if (automatic || track.id == id) return track.encoder;
    return {};
}
