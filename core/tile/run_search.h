#pragma once

// Finding runs of 64 pixels of one picture in another: where the rows that
// scroll and window-move detection (tile/motion.h) asks about were in the
// previous frame.
//
// A run can have been at any of the 1.2 million places of a 1408 x 880
// picture (five million at twice the size). Up to 3.9 every one of them was
// hashed as soon as a few tiles changed, whether or not anything had moved:
// 1.5 ms (6.5 ms) a frame. But most places can be ruled out many at a time,
// and what is left to look at is still every place a run can be at:
//
//   * Take the 64 pixels from some place on, and of these the last 7 that
//     are not all alike. A run that begins at this place, or at any of the
//     next up to 57, lies over those 7 and has the same ones. A table of
//     every 7 pixels the runs have says how far from its start a run has
//     them; most often none does, and the search goes on 58 pixels further.
//   * Where some run does, each place left is compared by one bit for every
//     pixel, made once and shifted from place to place. Sheets of figures,
//     squared paper and dithered pictures need this: there many runs share
//     the same few pixels.
//   * What passes that as well is hashed whole and looked up.

#include <cstdint>
#include <span>
#include <vector>

#include "rdacore/geometry.h"
#include "rdacore/image.h"

namespace rdacore::tile {

inline constexpr int32_t kRunLength = 64;

// A run needs some detail to be looked for: at least this many of its pixels
// differ from the one to their left. The search leaps over plainer places.
inline constexpr int kRunMinChanges = 6;

// The row of `r` (kRunLength pixels wide) with the most detail, the first if
// several have as much; -1 if none has enough to be looked for.
int32_t MostDetailedRow(const ImageView& img, const Rect& r);

struct RunPlace {
  uint32_t run = 0;  // which one
  int32_t x = 0;     // where in the picture it begins
  int32_t y = 0;
};

// Every place at which `img` has one of `runs` (each kRunLength pixels, with
// at least kRunMinChanges changes; alpha is ignored). A run that is in more
// than `limit` places is left out.
std::vector<RunPlace> FindRuns(const ImageView& img, std::span<const uint8_t* const> runs, size_t limit);

}  // namespace rdacore::tile
