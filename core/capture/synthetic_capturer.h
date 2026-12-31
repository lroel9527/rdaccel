#pragma once

// Deterministic synthetic "desktop" used where no real screen exists (CI,
// the headless cloud box) and for repeatable bitrate comparisons.
//
// Each frame shows: a light window background, lines of glyph-like text that
// grow by one character per frame (typing), and a small animated rectangle
// that changes every frame (a video playing in a window).

#include <vector>

#include "capture/capturer.h"

namespace rdacore::capture {

// Renders frame `index` into `bgra` (resized to w*h*4). Also returns the
// rectangles that differ from frame index-1 (everything for index 0).
std::vector<Rect> RenderSyntheticFrame(uint64_t index, int32_t w, int32_t h,
                                       std::vector<uint8_t>& bgra);
// The same into a caller-owned w * h * 4 buffer. `full` = render from scratch
// (otherwise `bgra` must hold frame index - 1).
std::vector<Rect> RenderSyntheticFrame(uint64_t index, int32_t w, int32_t h, uint8_t* bgra,
                                       bool full);

}  // namespace rdacore::capture
