// The injected events that CoreGraphics has no public call for, read back as
// the application under the pointer would get them, and what the injector
// posts. Nothing reaches the system: the swipe's events go into this
// process's own queue, and CGEventPost is this file's.

#include <gtest/gtest.h>

#import <AppKit/AppKit.h>
#import <IOKit/pwr_mgt/IOPMLib.h>

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "mac/gestures_mac.h"
#include "platform.h"
#include "rdacore/keycodes.h"

namespace {

std::vector<CGEventRef> posted;  // by the library, since a test last cleared it

}  // namespace

// The library is linked into this program, so these take the place of the
// system's for all of it: no test here can type, click or wake a display.
extern "C" {
void CGEventPost(CGEventTapLocation, CGEventRef e) { posted.push_back(CGEventCreateCopy(e)); }
bool CGPreflightPostEventAccess(void) { return true; }
IOReturn IOPMAssertionDeclareUserActivity(CFStringRef, IOPMUserActiveType, IOPMAssertionID*) { return kIOReturnSuccess; }
}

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

// ---- keys the viewer held when the connection went --------------------------

namespace {

constexpr uint32_t kA = 0x04, kC = 0x06, kF5 = 0x3E, kCaps = 0x39;
constexpr uint32_t kLeftCtrl = 0xE0, kLeftShift = 0xE1, kLeftAlt = 0xE2, kLeftMeta = 0xE3, kRightShift = 0xE5;

InputEvent Key(uint32_t code, bool down, uint32_t modifiers = 0) {
  InputEvent ev;
  ev.kind = down ? InputKind::kKeyDown : InputKind::kKeyUp;
  ev.code = code;
  ev.modifiers = modifiers;
  return ev;
}

using Ups = std::vector<std::pair<uint32_t, uint32_t>>;  // key, modifiers

Ups LetGo(HeldKeys& held) {
  Ups ups;
  for (const InputEvent& ev : held.LetGo()) {
    EXPECT_EQ(ev.kind, InputKind::kKeyUp);
    ups.emplace_back(ev.code, ev.modifiers);
  }
  return ups;
}

}  // namespace

TEST(HeldKeys, NothingIsLeftOfKeysTheViewerLetGoOfItself) {
  HeldKeys held;
  held.Note(Key(kLeftMeta, true, kModMeta));
  held.Note(Key(kC, true, kModMeta));
  held.Note(Key(kC, false, kModMeta));
  EXPECT_EQ(held.modifiers(), kModMeta);
  held.Note(Key(kLeftMeta, false, 0));
  held.Note(Key(kF5, false, 0));  // one it never pressed here
  EXPECT_EQ(held.modifiers(), 0u);
  EXPECT_TRUE(held.LetGo().empty());
}

TEST(HeldKeys, OrdinaryKeysGoFirstAndEachUpCarriesTheModifiersStillDown) {
  HeldKeys held;
  held.Note(Key(kLeftMeta, true, kModMeta));
  held.Note(Key(kLeftShift, true, kModMeta | kModShift));
  held.Note(Key(kA, true, kModMeta | kModShift));
  held.Note(Key(kLeftAlt, true, kModMeta | kModShift | kModAlt));
  held.Note(Key(kC, true, kModMeta | kModShift | kModAlt));
  EXPECT_EQ(LetGo(held), (Ups{{kA, kModMeta | kModShift | kModAlt},
                              {kC, kModMeta | kModShift | kModAlt},
                              {kLeftMeta, kModShift | kModAlt},
                              {kLeftShift, kModAlt},
                              {kLeftAlt, 0}}));
  EXPECT_TRUE(held.LetGo().empty());  // once
}

TEST(HeldKeys, AModifierIsDownUntilBothOfItsKeysAreUp) {
  HeldKeys held;
  held.Note(Key(kLeftShift, true, kModShift));
  held.Note(Key(kRightShift, true, kModShift));
  EXPECT_EQ(LetGo(held), (Ups{{kLeftShift, kModShift}, {kRightShift, 0}}));
}

TEST(HeldKeys, AKeyThatRepeatsIsLetGoOfOnce) {
  HeldKeys held;
  for (int i = 0; i < 30; ++i) held.Note(Key(kA, true));
  EXPECT_EQ(LetGo(held), (Ups{{kA, 0}}));
}

TEST(HeldKeys, WhatTheViewerSaysOfModifiersItNeverPressedDoesNotStay) {
  // Command was down before the window had the keyboard: the viewer says so
  // with the key, but no Command went down here, and none may stay behind.
  HeldKeys held;
  held.Note(Key(kC, true, kModMeta));
  EXPECT_EQ(LetGo(held), (Ups{{kC, 0}}));
}

TEST(HeldKeys, CapsLockStaysAsItIs) {
  HeldKeys held;
  held.Note(Key(kCaps, true, kModCaps));
  held.Note(Key(kCaps, false, kModCaps));
  held.Note(Key(kLeftCtrl, true, kModCtrl | kModCaps));
  held.Note(Key(kA, true, kModCtrl | kModCaps));
  EXPECT_EQ(LetGo(held), (Ups{{kA, kModCtrl | kModCaps}, {kLeftCtrl, kModCaps}}));
}

TEST(InjectMac, KeysLetGoAreWhatAKeyboardSends) {
  HeldKeys held;
  held.Note(Key(kLeftMeta, true, kModMeta));
  held.Note(Key(kC, true, kModMeta));
  const auto ups = held.LetGo();
  ASSERT_EQ(ups.size(), 2u);
  const struct {
    CGEventType type;
    uint32_t key;
    CGEventFlags flags;
  } want[] = {{kCGEventKeyUp, kC, kCGEventFlagMaskCommand}, {kCGEventFlagsChanged, kLeftMeta, 0}};
  for (size_t i = 0; i < ups.size(); ++i) {
    CGEventRef e = CreateKeyEvent(ups[i]);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(CGEventGetType(e), want[i].type) << i;
    EXPECT_EQ(static_cast<uint32_t>(CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode)), HidToMacKeyCode(want[i].key)) << i;
    EXPECT_EQ(CGEventGetFlags(e) & (kCGEventFlagMaskCommand | kCGEventFlagMaskShift | kCGEventFlagMaskControl |
                                    kCGEventFlagMaskAlternate),
              want[i].flags)
        << i;
    CFRelease(e);
  }
  EXPECT_EQ(CreateKeyEvent(Key(0x46, true)), nullptr);  // Print Screen: no such key on a Mac
}

TEST(InjectMac, WhatTheViewerHeldIsLetGoOfWhenTheInjectorGoes) {
  std::string err;
  auto injector = CreateInputInjector({}, &err);
  if (!injector) GTEST_SKIP() << err;  // no display
  auto clear = [] {
    for (CGEventRef e : posted) CFRelease(e);
    posted.clear();
  };
  // Nothing goes on unless events really end up here: the first is one that
  // would do no harm (F20 let go of).
  clear();
  ASSERT_TRUE(injector->Inject(Key(0x6F, false), &err)) << err;
  ASSERT_EQ(posted.size(), 1u);
  // An Option drag, a key held with it, and one let go of again.
  InputEvent press;
  press.kind = InputKind::kMouseDown;
  press.code = kButtonLeft;
  press.modifiers = kModAlt;
  for (const InputEvent& ev : {Key(kLeftAlt, true, kModAlt), press, Key(kF5, true, kModAlt), Key(kA, true, kModAlt),
                               Key(kA, false, kModAlt)}) {
    ASSERT_TRUE(injector->Inject(ev, &err)) << err;
  }
  clear();
  injector.reset();  // cut off
  const struct {
    CGEventType type;
    uint32_t key;
    CGEventFlags flags;
  } want[] = {{kCGEventLeftMouseUp, 0, kCGEventFlagMaskAlternate},  // still a copy, not a move
              {kCGEventKeyUp, kF5, kCGEventFlagMaskAlternate},
              {kCGEventFlagsChanged, kLeftAlt, 0}};
  ASSERT_EQ(posted.size(), std::size(want));
  for (size_t i = 0; i < std::size(want); ++i) {
    EXPECT_EQ(CGEventGetType(posted[i]), want[i].type) << i;
    if (want[i].key) {
      EXPECT_EQ(static_cast<uint32_t>(CGEventGetIntegerValueField(posted[i], kCGKeyboardEventKeycode)),
                HidToMacKeyCode(want[i].key)) << i;
    }
    EXPECT_EQ(CGEventGetFlags(posted[i]) & (kCGEventFlagMaskCommand | kCGEventFlagMaskShift | kCGEventFlagMaskControl |
                                            kCGEventFlagMaskAlternate),
              want[i].flags)
        << i;
  }
  clear();
}

}  // namespace rdacore::platform
