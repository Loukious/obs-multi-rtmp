#pragma once
#include "output-config.h"
#include <obs.h>
#include <QString>
#include <functional>

using PrimaryCanvasCreate = std::function<obs_canvas_t*(const char*, obs_video_info*, int)>;
using PrimaryCanvasRemove = std::function<void(obs_canvas_t*)>;
// Creates persistent frontend canvases for unbound fixed scenes and restores
// their video after OBS reloads them. Followed canvases are validated as-is.
bool PreparePrimaryCanvases(OutputTargetConfig& config, QString* error,
    PrimaryCanvasCreate create = {}, PrimaryCanvasRemove remove = {});
// Retire only plugin-generated canvases superseded by a successful edit.
void RemoveReplacedPrimaryCanvases(const OutputTargetConfig& before, const OutputTargetConfig& after,
    PrimaryCanvasRemove remove = {});
