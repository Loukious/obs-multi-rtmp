#pragma once

#include <obs.h>

// Following a native canvas borrows its running video mix. It must never
// initialize/reset that mix or switch the canvas's program source.
inline bool ReadFollowCanvasVideo(obs_canvas_t* canvas, obs_video_info& info)
{
    return canvas && !obs_canvas_removed(canvas)
        && !(obs_canvas_get_flags(canvas) & EPHEMERAL)
        && obs_canvas_has_video(canvas) && obs_canvas_get_video(canvas)
        && obs_canvas_get_video_info(canvas, &info)
        && info.base_width && info.base_height && info.output_width && info.output_height;
}

inline const char* FollowCanvasVideoError(obs_canvas_t* canvas, uint32_t width, uint32_t height)
{
    obs_video_info info{};
    if (!ReadFollowCanvasVideo(canvas, info)) return "Dual.Error.CanvasMissing";
    if (info.output_width != width || info.output_height != height) return "Dual.Error.CanvasSize";
    return nullptr;
}
