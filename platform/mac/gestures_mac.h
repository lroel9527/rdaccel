#pragma once

// A trackpad's gestures, a mouse's clicks and the keys as macOS events
// (inject_mac.mm).

#import <CoreGraphics/CoreGraphics.h>

#include <chrono>
#include <cstdint>
#include <vector>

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
// A kKeyDown or kKeyUp; null also for a key macOS does not have.
CGEventRef CreateKeyEvent(const InputEvent& ev);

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

// The keys the viewer holds down, to let go of them when it is cut off.
// Nothing else would: its next connection knows nothing of them, and here
// they would count as down until somebody presses them again.
class HeldKeys {
 public:
  // A kKeyDown or kKeyUp that is posted (repeated ones count once).
  void Note(const InputEvent& ev);
  // The modifiers (kMod*) that are down now, and Caps Lock if it is on.
  uint32_t modifiers() const;
  // The kKeyUp of every key still down, in the order to post them: the
  // modifiers last, or an ordinary key would be let go of as another
  // shortcut than it was pressed as. Each carries the modifiers still down
  // once it is up, as from a keyboard. Nothing is held afterwards.
  std::vector<InputEvent> LetGo();

 private:
  std::vector<uint32_t> down_;  // USB HID usages, as pressed
  uint32_t caps_ = 0;           // kModCaps while it is on
};

}  // namespace rdacore::platform
