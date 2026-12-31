#pragma once

// Does a small rect of the screen look like text (or UI detail of the same
// kind: thin lines, glyph-like marks)? One background dominates it without
// filling it, and something stands out from that: strokes on a background. A
// photo or a texture has no dominating background; a plain area or a slow
// gradient has nothing standing out; an edge between two plain areas has two
// backgrounds.
//
// The background may spread over a few neighbouring luminance values: a
// menu bar, a toolbar or an address bar lets what is behind it shine through,
// and no single value holds a third of a cell of it. Up to 3.6.5 one had to,
// and their text stayed at video quality on an otherwise sharp screen: 56 to
// 85% of the blurred cells with detail left at the end of six real clips.
//
// Every pixel is looked at (a one-pixel line counts). Meant for rects of
// about 16 x 16 pixels.

#include <cstdint>

#include "tile/tile_diff.h"

namespace rdacore::tile {

inline constexpr int32_t kTextContrast = 16;  // luminance levels between a stroke and its background, at least

inline constexpr int32_t kTextSpread = 7;     // ... neighbouring values a background may take

enum class TextKind {
  kNone,
  kFlat,  // on a background of which one value alone holds a third of the rect
  kSoft,  // on one that is spread over neighbouring values
};

inline TextKind KindOfText(const ImageView& img, const Rect& r) {
  int32_t hist[256] = {};
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const uint8_t* p = img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(r.x) * 4;
    for (int32_t x = 0; x < r.w; ++x, p += 4) ++hist[(77 * p[2] + 150 * p[1] + 29 * p[0]) >> 8];
  }
  const int32_t n = r.w * r.h, need = (n + 2) / 3;
  // held[v]: the pixels of v .. v + kTextSpread - 1.
  int32_t held[256 - kTextSpread + 1];
  constexpr int32_t kWindows = 256 - kTextSpread + 1;
  int32_t sum = 0;
  for (int32_t v = 0; v < kTextSpread; ++v) sum += hist[v];
  held[0] = sum;
  for (int32_t v = 1; v < kWindows; ++v) held[v] = sum += hist[v + kTextSpread - 1] - hist[v - 1];
  int32_t at = 0;
  for (int32_t v = 1; v < kWindows; ++v) at = held[v] > held[at] ? v : at;
  if (held[at] < need) return TextKind::kNone;
  // Another background: one with none of its values in the first.
  for (int32_t v = 0; v < kWindows; ++v) {
    if ((v + kTextSpread <= at || v >= at + kTextSpread) && held[v] >= need) return TextKind::kNone;
  }
  // The values the background really takes, and what is well away from them.
  int32_t lo = at, hi = at + kTextSpread - 1;
  while (hist[lo] == 0) ++lo;
  while (hist[hi] == 0) --hi;
  int32_t apart = 0;
  for (int32_t v = 0; v < 256; ++v) {
    if (v <= lo - kTextContrast || v >= hi + kTextContrast) apart += hist[v];
  }
  if (apart < 2) return TextKind::kNone;
  for (int32_t v = lo; v <= hi; ++v) {
    if (hist[v] >= need) return TextKind::kFlat;
  }
  return TextKind::kSoft;
}

inline bool LooksLikeText(const ImageView& img, const Rect& r) { return KindOfText(img, r) != TextKind::kNone; }

}  // namespace rdacore::tile
