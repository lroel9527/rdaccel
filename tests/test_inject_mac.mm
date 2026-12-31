// The injected events that CoreGraphics has no public call for, read back as
// the application under the pointer would get them. Nothing is posted: the
// swipe's events go into this process's own queue.

#include <gtest/gtest.h>

#import <AppKit/AppKit.h>

#include <initializer_list>

#include "mac/gestures_mac.h"

namespace rdacore::platform {
namespace {

InputEvent Gesture(InputKind kind, uint32_t code, int32_t delta_y = 0, int32_t delta_x = 0) {
  InputEvent ev;
  ev.kind = kind;
  ev.code = code;
  ev.delta_x = delta_x;
  ev.delta_y = delta_y;
  return ev;
}

NSEvent* Seen(CGEventRef e) {
  if (!e) return nil;
  NSEvent* n = [NSEvent eventWithCGEvent:e];
  CFRelease(e);
  return n;
}

const struct {
  uint32_t phase;
  NSEventPhase seen;
} kPhases[] = {{kGestureBegan, NSEventPhaseBegan},
               {kGestureChanged, NSEventPhaseChanged},
               {kGestureEnded, NSEventPhaseEnded},
               {kGestureCancelled, NSEventPhaseCancelled}};

constexpr NSEventModifierFlags kFour = NSEventModifierFlagCommand | NSEventModifierFlagOption |
                                       NSEventModifierFlagShift | NSEventModifierFlagControl;

}  // namespace

TEST(InjectMac, APinchIsAMagnifyEventToAnApplication) {
  @autoreleasepool {
    for (const auto& p : kPhases) {
      NSEvent* n = Seen(CreateGestureEvent(Gesture(InputKind::kMagnify, p.phase)));
      ASSERT_NE(n, nil);
      ASSERT_EQ(n.type, NSEventTypeMagnify);
      EXPECT_EQ(n.phase, p.seen);
      EXPECT_EQ(n.magnification, 0.0);
    }
    for (int32_t delta : {1, 1250, -1250, kMagnifyOne}) {
      NSEvent* n = Seen(CreateGestureEvent(Gesture(InputKind::kMagnify, kGestureChanged, delta)));
      ASSERT_EQ(n.type, NSEventTypeMagnify);
      EXPECT_NEAR(n.magnification, static_cast<double>(delta) / kMagnifyOne, 1e-7);
    }
  }
}

TEST(InjectMac, TurningAndTheDoubleTapAreTheirOwnEvents) {
  @autoreleasepool {
    for (const auto& p : kPhases) {
      NSEvent* n = Seen(CreateGestureEvent(Gesture(InputKind::kRotate, p.phase, -3500)));
      ASSERT_EQ(n.type, NSEventTypeRotate);
      EXPECT_EQ(n.phase, p.seen);
      EXPECT_NEAR(n.rotation, -3.5, 1e-5);
    }
    NSEvent* n = Seen(CreateGestureEvent(Gesture(InputKind::kSmartMagnify, 0)));
    ASSERT_NE(n, nil);
    EXPECT_EQ(n.type, NSEventTypeSmartMagnify);
  }
}

TEST(InjectMac, GesturesCarryTheModifiers) {
  @autoreleasepool {
    for (InputKind kind : {InputKind::kMagnify, InputKind::kRotate, InputKind::kSmartMagnify}) {
      InputEvent ev = Gesture(kind, kGestureChanged, 100);
      ev.modifiers = kModMeta | kModAlt;
      EXPECT_EQ(Seen(CreateGestureEvent(ev)).modifierFlags & kFour,
                NSEventModifierFlagCommand | NSEventModifierFlagOption);
    }
    InputEvent ev = Gesture(InputKind::kPreciseScroll, ScrollCode(kGestureChanged, 0), 5);
    ev.modifiers = kModShift;
    EXPECT_EQ(Seen(CreateScrollEvent(ev)).modifierFlags & kFour, NSEventModifierFlagShift);
  }
}

TEST(InjectMac, AScrollIsAsPreciseAsTheTrackpads) {
  @autoreleasepool {
    for (const auto& p : kPhases) {
      const InputEvent ev = Gesture(InputKind::kPreciseScroll, ScrollCode(p.phase, 0), -7, 3);
      NSEvent* n = Seen(CreateScrollEvent(ev));
      ASSERT_EQ(n.type, NSEventTypeScrollWheel);
      EXPECT_TRUE(n.hasPreciseScrollingDeltas);
      EXPECT_EQ(n.phase, p.seen);
      EXPECT_EQ(n.momentumPhase, NSEventPhaseNone);
      EXPECT_EQ(n.scrollingDeltaY, -7);
      EXPECT_EQ(n.scrollingDeltaX, -3);  // AppKit: positive left; ours: right
      EXPECT_NE(Seen(CreateScrollGestureEvent(ev)), nil);
    }
    NSEvent* rest = Seen(CreateScrollEvent(Gesture(InputKind::kPreciseScroll, ScrollCode(kGestureMayBegin, 0))));
    EXPECT_EQ(rest.phase, NSEventPhaseMayBegin);
    // The momentum after it, which has no gesture; nor has a mouse.
    const struct {
      uint32_t momentum;
      NSEventPhase seen;
    } after[] = {{kGestureBegan, NSEventPhaseBegan},
                 {kGestureChanged, NSEventPhaseChanged},
                 {kGestureEnded, NSEventPhaseEnded},
                 {0, NSEventPhaseNone}};
    for (const auto& a : after) {
      const InputEvent ev = Gesture(InputKind::kPreciseScroll, ScrollCode(0, a.momentum), 40);
      NSEvent* n = Seen(CreateScrollEvent(ev));
      EXPECT_TRUE(n.hasPreciseScrollingDeltas);
      EXPECT_EQ(n.phase, NSEventPhaseNone);
      EXPECT_EQ(n.momentumPhase, a.seen);
      EXPECT_EQ(n.scrollingDeltaY, 40);
      EXPECT_EQ(CreateScrollGestureEvent(ev), nullptr);
    }
  }
}

// Safari and others go back a page when two fingers swipe sideways. macOS
// follows the swipe only with the gesture beside the scrolling.
TEST(InjectMac, ASwipeBetweenPagesIsFollowed) {
  @autoreleasepool {
    if (!NSEvent.isSwipeTrackingFromScrollEventsEnabled) GTEST_SKIP() << "swiping between pages is off on this Mac";
    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
    [NSApp finishLaunching];
    auto queue = [](const InputEvent& ev) {
      if (NSEvent* g = Seen(CreateScrollGestureEvent(ev))) [NSApp postEvent:g atStart:NO];
      if (NSEvent* s = Seen(CreateScrollEvent(ev))) [NSApp postEvent:s atStart:NO];
    };
    auto run = [](double seconds) {
      NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                      untilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]
                                         inMode:NSDefaultRunLoopMode
                                        dequeue:YES];
      if (e) [NSApp sendEvent:e];
    };
    __block double furthest = 0;
    __block bool complete = false;
    const InputEvent moved = Gesture(InputKind::kPreciseScroll, ScrollCode(kGestureChanged, 0), 0, -20);
    [Seen(CreateScrollEvent(moved)) trackSwipeEventWithOptions:NSEventSwipeTrackingLockDirection
                                      dampenAmountThresholdMin:-1
                                                           max:1
                                                  usingHandler:^(CGFloat amount, NSEventPhase, BOOL done, BOOL*) {
                                                    furthest = std::max(furthest, std::abs(amount));
                                                    complete = done;
                                                  }];
    for (int i = 0; i < 25; ++i) {
      queue(moved);
      run(0.016);
    }
    queue(Gesture(InputKind::kPreciseScroll, ScrollCode(kGestureEnded, 0)));
    for (int i = 0; i < 150 && !complete; ++i) run(0.016);
    EXPECT_TRUE(complete);
    EXPECT_GT(furthest, 0.9);
  }
}

TEST(ClickCounter, TheViewersCountHoldsWhateverTheNetworkDid) {
  using namespace std::chrono_literals;
  ClickCounter c;
  const CGPoint at = CGPointMake(100, 100);
  auto now = ClickCounter::Clock::now();
  EXPECT_EQ(c.Press(0, at, 1, now), 1);
  EXPECT_EQ(c.Press(0, at, 2, now + 900ms), 2);  // held up on the way: still a double click
  EXPECT_EQ(c.Press(0, at, 1, now + 901ms), 1);  // two clicks that arrive together: two clicks
  EXPECT_EQ(c.Press(0, at, 3, now + 902ms), 3);
  EXPECT_EQ(c.count(), 3);  // what the button's release says too
}

TEST(ClickCounter, CountsForAViewerThatDoesNotSay) {
  using namespace std::chrono_literals;
  ClickCounter c;
  auto now = ClickCounter::Clock::now();
  const CGPoint at = CGPointMake(100, 100);
  EXPECT_EQ(c.Press(0, at, 0, now), 1);
  EXPECT_EQ(c.Press(0, at, 0, now + 300ms), 2);
  EXPECT_EQ(c.Press(0, at, 0, now + 600ms), 3);
  EXPECT_EQ(c.Press(0, at, 0, now + 1200ms), 1);                      // too late
  EXPECT_EQ(c.Press(1, at, 0, now + 1300ms), 1);                      // another button
  EXPECT_EQ(c.Press(1, CGPointMake(110, 100), 0, now + 1400ms), 1);  // elsewhere
}

}  // namespace rdacore::platform
