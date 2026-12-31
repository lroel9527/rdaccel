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

#include <algorithm>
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

inline int32_t Luminance(const uint8_t* p) { return (77 * p[2] + 150 * p[1] + 29 * p[0]) >> 8; }

// `strokes`, if given, is set to whether strokes really meet the background:
// at least 12 pairs of neighbours of which one is background and the other
// well away from it, and no fewer than of those with a shade close to the
// background in between. The slopes of a picture have the shades.
inline TextKind KindOfText(const ImageView& img, const Rect& r, bool* strokes = nullptr) {
  if (strokes) *strokes = false;
  int32_t hist[256] = {};
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const uint8_t* p = img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(r.x) * 4;
    for (int32_t x = 0; x < r.w; ++x, p += 4) ++hist[Luminance(p)];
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
  if (strokes) {
    // 0 background, 1 close to it, 2 well away from it.
    auto look = [&](int32_t x, int32_t y) {
      const int32_t v = Luminance(img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(x) * 4);
      return v >= lo && v <= hi ? 0 : v <= lo - kTextContrast || v >= hi + kTextContrast ? 2 : 1;
    };
    int32_t met = 0, sloped = 0;
    auto pair = [&](int a, int b) {
      if ((a == 0) == (b == 0)) return;
      ++(a + b == 2 ? met : sloped);
    };
    for (int32_t y = r.y; y < r.bottom(); ++y) {
      for (int32_t x = r.x; x < r.right(); ++x) {
        const int here = look(x, y);
        if (x + 1 < r.right()) pair(here, look(x + 1, y));
        if (y + 1 < r.bottom()) pair(here, look(x, y + 1));
      }
    }
    *strokes = met >= 12 && met >= sloped;
  }
  for (int32_t v = lo; v <= hi; ++v) {
    if (hist[v] >= need) return TextKind::kFlat;
  }
  return TextKind::kSoft;
}

inline bool LooksLikeText(const ImageView& img, const Rect& r) { return KindOfText(img, r) != TextKind::kNone; }

// Whether a tile (64 x 64) is part of an interface: at least two of its cells
// are text beyond doubt, or at least four are of one luminance. A cell alone
// does not tell: the soft curves of a wallpaper or a film give one in five the
// look of strokes on a soft background, but next to none of their tiles two
// that are text, while 75 to 100% of the soft cells of menu bars and toolbars
// lie in tiles that have them (six real screens; a wallpaper, a film).
inline bool LooksLikeInterface(const ImageView& img, const Rect& tile) {
  constexpr int32_t kCell = 16;
  int32_t text = 0, plain = 0;
  for (int32_t y = tile.y; y < tile.bottom(); y += kCell) {
    for (int32_t x = tile.x; x < tile.right(); x += kCell) {
      const Rect cell{x, y, std::min(kCell, tile.right() - x), std::min(kCell, tile.bottom() - y)};
      const int32_t first = Luminance(img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(x) * 4);
      bool one = true;
      for (int32_t row = cell.y; row < cell.bottom() && one; ++row) {
        const uint8_t* p = img.data + static_cast<size_t>(row) * img.stride + static_cast<size_t>(cell.x) * 4;
        for (int32_t k = 0; k < cell.w && one; ++k, p += 4) one = Luminance(p) == first;
      }
      if (one) {
        ++plain;
        continue;
      }
      bool strokes = false;
      const TextKind kind = KindOfText(img, cell, &strokes);
      text += kind == TextKind::kFlat || (kind == TextKind::kSoft && strokes);
    }
  }
  return text >= 2 || plain >= 4;
}

}  // namespace rdacore::tile
