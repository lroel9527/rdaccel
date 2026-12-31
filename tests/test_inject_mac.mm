// The injected events that CoreGraphics has no public call for, read back as
// the application under the pointer would get them. Nothing is posted.

#include <gtest/gtest.h>

#import <AppKit/AppKit.h>

#include <initializer_list>

#include "mac/gestures_mac.h"

namespace rdacore::platform {
namespace {

InputEvent Pinch(uint32_t phase, int32_t delta) {
  InputEvent ev;
  ev.kind = InputKind::kMagnify;
  ev.code = phase;
  ev.delta_y = delta;
  return ev;
}

NSEvent* AsAppKitSeesIt(const InputEvent& ev) {
  CGEventRef e = CreatePinchEvent(ev);
  if (!e) return nil;
  NSEvent* n = [NSEvent eventWithCGEvent:e];
  CFRelease(e);
  return n;
}

}  // namespace

TEST(InjectMac, APinchIsAMagnifyEventToAnApplication) {
  @autoreleasepool {
    const struct {
      uint32_t phase;
      NSEventPhase seen;
    } phases[] = {{kGestureBegan, NSEventPhaseBegan},
                  {kGestureChanged, NSEventPhaseChanged},
                  {kGestureEnded, NSEventPhaseEnded},
                  {kGestureCancelled, NSEventPhaseCancelled}};
    for (const auto& p : phases) {
      NSEvent* n = AsAppKitSeesIt(Pinch(p.phase, 0));
      ASSERT_NE(n, nil);
      ASSERT_EQ(n.type, NSEventTypeMagnify);
      EXPECT_EQ(n.phase, p.seen);
      EXPECT_EQ(n.magnification, 0.0);
    }
    for (int32_t delta : {1, 1250, -1250, kMagnifyOne}) {
      NSEvent* n = AsAppKitSeesIt(Pinch(kGestureChanged, delta));
      ASSERT_EQ(n.type, NSEventTypeMagnify);
      EXPECT_NEAR(n.magnification, static_cast<double>(delta) / kMagnifyOne, 1e-7);
    }
  }
}

TEST(InjectMac, APinchCarriesTheModifiers) {
  @autoreleasepool {
    InputEvent ev = Pinch(kGestureChanged, 100);
    ev.modifiers = kModMeta | kModAlt;
    NSEvent* n = AsAppKitSeesIt(ev);
    const NSEventModifierFlags all = NSEventModifierFlagCommand | NSEventModifierFlagOption | NSEventModifierFlagShift |
                                     NSEventModifierFlagControl;
    EXPECT_EQ(n.modifierFlags & all, NSEventModifierFlagCommand | NSEventModifierFlagOption);
  }
}

}  // namespace rdacore::platform
