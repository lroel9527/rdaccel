#pragma once

// A trackpad's gestures and a mouse's clicks as macOS events (inject_mac.mm).

#import <CoreGraphics/CoreGraphics.h>

#include <chrono>
#include <cstdint>

#include "rdacore/input.h"

namespace rdacore::platform {

// The events below come without a place: the caller sets it, and releases
// them. Null when the system gives no event.

// A kMagnify, kSmartMagnify or kRotate.
CGEventRef CreateGestureEvent(const InputEvent& ev);
// A kPreciseScroll: the scrolling itself, and the gesture that does it (null
// for momentum and for a mouse, which has none). A trackpad gives both, the
// gesture first; without it macOS follows no swipe between pages.
CGEventRef CreateScrollEvent(const InputEvent& ev);
CGEventRef CreateScrollGestureEvent(const InputEvent& ev);

// Which click in a row a button press is, for the click state macOS tells
// double and triple clicks by.
class ClickCounter {
 public:
  using Clock = std::chrono::steady_clock;
  // `told`: the viewer's own count, which holds whatever the network did to
  // the time between the clicks; 0 = it does not say (a viewer before 3.9),
  // and they are counted as they arrive.
  int64_t Press(int button, CGPoint at, int32_t told, Clock::time_point now);
  int64_t count() const { return count_; }

 private:
  int64_t count_ = 1;
  int button_ = -1;
  Clock::time_point when_{};
  CGPoint where_ = CGPointZero;
};

}  // namespace rdacore::platform
