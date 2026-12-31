#pragma once

// Text mode: a small thing that changes all the time (a spinner, a label that
// shimmers while something is worked on, a progress bar) is shown a few times
// a second instead of with every frame the screen draws of it. It says one
// thing, "still busy", and says it as well at 8 pictures a second; at 30 to
// 60 such a label was 35% of the traffic of a minute of daily use.
//
// It is held back before the session sees it: Filter() gives the session the
// screen with those cells (16 x 16) as they were, so everything behind it
// works as on a screen that changes less often. What counts as such a cell
// is what it did, not what it looks like: it has changed for kActiveMs
// without a longer pause, kRate times a second or more, while hardly
// anything else on the screen changes. So a key's letter, a menu that opens,
// a scroll or a dragged window are never held back, and neither is anything
// while the user scrolls or drags (`hands_on`). All held cells are let
// through together, so a label never shows halves of two of its pictures; and
// once a cell stops changing, what it shows last goes through with the next
// frame (work_pending() asks for one).

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "capture/capturer.h"

namespace rdacore::session {

class SteadyHold {
 public:
  // At most `fps` pictures a second of what keeps changing; 0 = no holding.
  explicit SteadyHold(int fps) : period_ms_(fps > 0 ? 1000 / static_cast<uint32_t>(fps) : 0) {}

  // `in` as the session is to see it: `in` itself, or a frame of its own
  // (valid until the next call) in which cells are held back. `shown`: the
  // frame the session was given last (BGRA, rows of width * 4 bytes), which
  // it is to be `in` or that frame once more when this returns.
  const capture::CapturedFrame& Filter(const capture::CapturedFrame& in, const std::vector<uint8_t>& shown,
                                       bool hands_on);

  // Nothing is held back any more: the session is about to take the screen
  // afresh (a keyframe), or is no longer in text mode.
  void Reset();

  // Some cell shows older content than the screen has.
  bool holding() const { return !held_.empty(); }
  // Puts what is held back into `px` (the frame the session was given last):
  // the screen as it is.
  void Restore(std::vector<uint8_t>& px) const;

 private:
  static constexpr int32_t kCell = 16;
  static constexpr float kRate = 10;             // changes a second, a running average over one
  static constexpr uint32_t kActiveMs = 2'000;   // ... for at least this long
  static constexpr uint32_t kPauseMs = 1'500;    // a longer pause starts that over
  static constexpr uint32_t kRestMs = 90;        // unchanged this long, it has stopped (the host's idle
                                                 // loop gives the last frame again after 100)
  static constexpr double kMaxShare = 0.03;      // of the screen's cells that may change in the frame

  struct Cell {
    float rate = 0;
    uint32_t last_ms = 0;   // when it last changed
    uint32_t since_ms = 0;  // when it began to (kPauseMs)
    uint32_t looked = 0;    // the frame it was last compared in
  };

  Rect CellRect(size_t k) const;
  bool Steady(const Cell& c, uint32_t now) const { return c.rate >= kRate && now - c.since_ms >= kActiveMs; }
  // The cells of `in` that differ from the screen before it, in changed_;
  // false once they are more than kMaxShare.
  bool FindChanges(const capture::CapturedFrame& in, const std::vector<uint8_t>& shown);
  // `in` as it is, and what is held back shown again with it.
  const capture::CapturedFrame& PassAll(const capture::CapturedFrame& in);

  uint32_t period_ms_;
  int32_t w_ = 0, h_ = 0, cols_ = 0;
  std::vector<Cell> cells_;
  uint32_t frame_ = 0;
  std::vector<size_t> changed_;
  // What the screen has where the session was given something older: the
  // cell's pixels, rows of kCell * 4 bytes.
  std::unordered_map<size_t, std::vector<uint8_t>> held_;
  uint32_t last_pass_ms_ = 0;  // when held cells were last let through
  // The frame given instead: its pixels are kept up with `shown` while
  // in_step_, so that only the cells that changed have to be copied.
  std::vector<uint8_t> px_;
  bool in_step_ = false;
  capture::CapturedFrame out_{};
};

}  // namespace rdacore::session
