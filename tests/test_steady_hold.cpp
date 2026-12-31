// Tests of rdacore::session::SteadyHold (core/session/steady_hold.h): what
// keeps changing is held back, what stops comes through, and nothing else is
// touched.

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "session/steady_hold.h"

using namespace rdacore;

namespace {

constexpr int W = 640, H = 480;

// A screen drawn in code, given to the hold frame by frame as the session
// would, which keeps what it was given (`shown`).
struct Rig {
  session::SteadyHold hold{8};
  std::vector<uint8_t> px = std::vector<uint8_t>(static_cast<size_t>(W) * H * 4, 240);
  std::vector<uint8_t> shown = px;
  uint64_t t = 5'000'000;
  bool hands_on = false;
  int passed = 0;  // frames in which the label's cell came through anew

  void Fill(const Rect& r, uint8_t v) {
    for (int y = r.y; y < r.bottom(); ++y) std::memset(&px[(static_cast<size_t>(y) * W + r.x) * 4], v, static_cast<size_t>(r.w) * 4);
  }
  static bool Same(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, const Rect& r) {
    for (int y = r.y; y < r.bottom(); ++y) {
      const size_t i = (static_cast<size_t>(y) * W + r.x) * 4;
      if (std::memcmp(&a[i], &b[i], static_cast<size_t>(r.w) * 4) != 0) return false;
    }
    return true;
  }
  // The screen as it is now, `ms` after the last frame, with its dirty rects.
  void Frame(int ms, std::vector<Rect> dirty) {
    t += static_cast<uint64_t>(ms) * 1000;
    const std::vector<uint8_t> before = shown;
    const capture::CapturedFrame in{{px.data(), W, H, W * 4}, std::move(dirty), t};
    const auto& out = hold.Filter(in, shown, hands_on);
    ASSERT_EQ(out.bgra.width, W);
    ASSERT_EQ(out.capture_time_us, t);
    // The session compares only the dirty rects, and takes what changed there.
    std::vector<uint8_t> next = shown;
    auto take = [&](const Rect& r) {
      for (int y = std::max(0, r.y); y < std::min(H, r.bottom()); ++y) {
        std::memcpy(&next[(static_cast<size_t>(y) * W + r.x) * 4],
                    out.bgra.data + static_cast<size_t>(y) * out.bgra.stride + static_cast<size_t>(r.x) * 4, static_cast<size_t>(r.w) * 4);
      }
    };
    if (out.dirty.empty()) take({0, 0, W, H});
    for (const Rect& d : out.dirty) take(d);
    // What it was given is all there is to it: no difference outside them.
    for (int y = 0; y < H; ++y) {
      ASSERT_EQ(std::memcmp(&next[static_cast<size_t>(y) * W * 4], out.bgra.data + static_cast<size_t>(y) * out.bgra.stride, W * 4), 0)
          << "row " << y << " changed outside the dirty rects";
    }
    shown = std::move(next);
    // The screen as it is can always be had back.
    std::vector<uint8_t> real = shown;
    hold.Restore(real);
    ASSERT_EQ(real, px);
    passed += !Same(before, shown, kLabel);
  }
  static constexpr Rect kLabel{96, 64, 48, 16};
  // The label changes in every frame for `ms`, at about 30 a second.
  void Shimmer(int ms) {
    for (int at = 0; at < ms; at += 33) {
      Fill(kLabel, static_cast<uint8_t>(40 + (step_ += 7) % 150));
      Frame(33, {kLabel});
    }
  }

 private:
  int step_ = 0;
};

}  // namespace

TEST(SteadyHold, WhatKeepsChangingComesThroughEightTimesASecond) {
  Rig rig;
  rig.Shimmer(1900);
  EXPECT_EQ(rig.passed, 1900 / 33 + 1);  // at first with every frame: it may be anything
  EXPECT_FALSE(rig.hold.holding());
  rig.Shimmer(600);  // (known by now for what it is)
  rig.passed = 0;
  rig.Shimmer(5000);
  EXPECT_GE(rig.passed, 5 * 7);
  EXPECT_LE(rig.passed, 5 * 8 + 1);
}

TEST(SteadyHold, WhatItShowsLastComesThroughOnceItStops) {
  Rig rig;
  rig.Shimmer(4000);
  // Stop in the middle of a wait.
  while (!rig.hold.holding()) rig.Shimmer(33);
  EXPECT_FALSE(Rig::Same(rig.shown, rig.px, Rig::kLabel));
  // The host's idle loop gives the screen again after 100 ms.
  rig.Frame(100, {});
  EXPECT_TRUE(Rig::Same(rig.shown, rig.px, Rig::kLabel));
  EXPECT_FALSE(rig.hold.holding());
}

TEST(SteadyHold, OtherChangesComeThroughAtOnceBesideIt) {
  Rig rig;
  rig.Shimmer(3000);
  const Rect line{200, 300, 200, 16};
  for (int k = 0; k < 12; ++k) {  // a letter every 100 ms, the label shimmering on
    const Rect letter{line.x + k * 10, line.y, 8, 14};
    rig.Fill(letter, 20);
    rig.Fill(Rig::kLabel, static_cast<uint8_t>(60 + k * 9));
    rig.Frame(33, {Rig::kLabel, letter});
    EXPECT_TRUE(Rig::Same(rig.shown, rig.px, line)) << "letter " << k;
    rig.Shimmer(66);
  }
}

TEST(SteadyHold, TypingACaretAndAClockAreNotHeld) {
  Rig rig;
  for (int k = 0; k < 60; ++k) {  // seven keys a second in one place, longer than anyone types there
    rig.Fill(Rig::kLabel, static_cast<uint8_t>(k % 2 ? 30 : 220));
    rig.Frame(140, {Rig::kLabel});
    ASSERT_TRUE(Rig::Same(rig.shown, rig.px, Rig::kLabel)) << "key " << k;
  }
  EXPECT_FALSE(rig.hold.holding());
}

TEST(SteadyHold, NothingIsHeldWhileTheUserScrollsOrDragsOrMuchChanges) {
  Rig rig;
  rig.Shimmer(4000);
  while (!rig.hold.holding()) rig.Shimmer(33);
  // The user takes hold of something: what waited comes through too, though
  // it is not among what this frame says is dirty.
  rig.hands_on = true;
  rig.Frame(33, {{0, 400, 16, 16}});
  EXPECT_TRUE(Rig::Same(rig.shown, rig.px, Rig::kLabel));
  rig.passed = 0;
  rig.Shimmer(990);
  EXPECT_EQ(rig.passed, 30);
  rig.hands_on = false;
  rig.Shimmer(3000);
  while (!rig.hold.holding()) rig.Shimmer(33);
  // A page opens.
  rig.Fill({0, 100, W, 300}, 90);
  rig.Frame(33, {{0, 100, W, 300}});
  EXPECT_FALSE(rig.hold.holding());
  EXPECT_EQ(rig.shown, rig.px);
  // Whatever was where it was starts over.
  rig.passed = 0;
  rig.Shimmer(990);
  EXPECT_EQ(rig.passed, 30);
}

TEST(SteadyHold, ZeroPicturesASecondMeansNoHolding) {
  session::SteadyHold off(0);
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 1), shown = px;
  for (uint64_t k = 0; k < 200; ++k) {
    px[0] = static_cast<uint8_t>(k);
    const capture::CapturedFrame in{{px.data(), W, H, W * 4}, {{0, 0, 16, 16}}, 1'000'000 + k * 16'000};
    EXPECT_EQ(&off.Filter(in, shown, false), &in);
  }
  EXPECT_FALSE(off.holding());
}
