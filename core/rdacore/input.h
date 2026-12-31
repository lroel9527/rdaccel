#pragma once

#include <cstdint>

namespace rdacore {

enum class InputKind : uint8_t {
  kMouseMove = 1,
  kMouseDown = 2,
  kMouseUp = 3,
  kScroll = 4,
  kKeyDown = 5,
  kKeyUp = 6,
  // Typed text, one Unicode scalar value in `code` (no surrogates). For
  // text the viewer's keyboard layout produced, or an IME; the host types
  // it as-is, whatever its own layout.
  kText = 7,
  // A pinch on the viewer's trackpad: `delta_y` is how much the scale grows
  // with this event, in 1/kMagnifyOne (negative: shrinks), `code` one of
  // kGesture*, x and y where the pointer is.
  kMagnify = 8,
  // Two fingers moving on a trackpad, or a mouse as precise: delta_x and
  // delta_y in points (signs as kScroll), `code` from ScrollCode: where in
  // the movement it is, or in the momentum it goes on with. kScroll is for
  // wheels, which turn in notches.
  kPreciseScroll = 9,
  // A double tap with two fingers: zoom to what is under the pointer, or back.
  kSmartMagnify = 10,
  // Two fingers turning: `delta_y` in 1/kRotateOne degree, counterclockwise,
  // `code` as kMagnify.
  kRotate = 11,
};

// Where in a gesture an event is: began, any number of changed, then ended
// or cancelled.
inline constexpr uint32_t kGestureBegan = 1;
inline constexpr uint32_t kGestureChanged = 2;
inline constexpr uint32_t kGestureEnded = 3;
inline constexpr uint32_t kGestureCancelled = 4;
inline constexpr uint32_t kGestureMayBegin = 5;  // kPreciseScroll: fingers rest, nothing moves yet
// kPreciseScroll's `code`: the phase of the fingers and of the momentum
// (began, changed, ended), 0 = none. A mouse has neither.
inline constexpr uint32_t ScrollCode(uint32_t phase, uint32_t momentum) { return phase | momentum << 8; }
inline constexpr uint32_t ScrollPhase(uint32_t code) { return code & 0xff; }
inline constexpr uint32_t ScrollMomentum(uint32_t code) { return code >> 8; }
inline constexpr int32_t kRotateOne = 1000;  // one degree
inline constexpr int32_t kMagnifyOne = 100000;  // the scale grows by its own size: twice as large

inline constexpr uint32_t kButtonLeft = 1;
inline constexpr uint32_t kButtonRight = 2;
inline constexpr uint32_t kButtonMiddle = 3;
inline constexpr uint32_t kButtonBack = 4;
inline constexpr uint32_t kButtonForward = 5;

inline constexpr uint32_t kModShift = 1u << 0;
inline constexpr uint32_t kModCtrl = 1u << 1;
inline constexpr uint32_t kModAlt = 1u << 2;   // Option on macOS
inline constexpr uint32_t kModMeta = 1u << 3;  // Command on macOS, Windows/Super key
inline constexpr uint32_t kModCaps = 1u << 4;  // Caps Lock is on

// A viewer-side input event, sent to the host. The library only carries
// these; injecting them into the host OS is up to the application for now.
struct InputEvent {
  InputKind kind = InputKind::kMouseMove;
  int32_t x = 0;  // host physical pixels (mouse events)
  int32_t y = 0;
  // Scroll; delta_y also the change of a pinch or a rotation. Mouse buttons:
  // delta_x is which click in a row this is, by the viewer's count (2: the
  // second of a double click); 0 = it does not say.
  int32_t delta_x = 0;
  int32_t delta_y = 0;
  // Mouse events: a button (kButton*). Key events: a USB HID usage from the
  // keyboard page 0x07 (0x04 = A, 0x28 = Enter, 0xE0 = left Control, ...),
  // the same on every OS; see keycodes.h to convert from and to native codes.
  // Text events: a Unicode scalar value (1..0x10FFFF, not 0xD800..0xDFFF).
  uint32_t code = 0;
  uint32_t modifiers = 0;  // kMod* bits held during the event
  friend bool operator==(const InputEvent&, const InputEvent&) = default;
};

// A Unicode scalar value: what kText carries.
inline constexpr bool IsUnicodeScalar(uint32_t c) {
  return c >= 1 && c <= 0x10FFFF && (c < 0xD800 || c > 0xDFFF);
}

// Whether an event of this kind may carry `code`.
inline constexpr bool IsGestureCode(InputKind kind, uint32_t c) {
  switch (kind) {
    case InputKind::kMagnify:
    case InputKind::kRotate: return c >= kGestureBegan && c <= kGestureCancelled;
    case InputKind::kPreciseScroll: return ScrollPhase(c) <= kGestureMayBegin && ScrollMomentum(c) <= kGestureEnded;
    default: return true;
  }
}

}  // namespace rdacore
