// The sound receiver (core/audio/receiver.h) against a simulated network on
// a fake clock: the target delay follows the jitter, losses are concealed
// (or repaired from RED), a stall is caught up once, clock drift is followed
// without dropping or inserting anything, and a spurt's start is whole.

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <vector>

#include "audio/receiver.h"
#include "audio/sender.h"
#include "audio/test_signal.h"
#include "audio_test_util.h"

using namespace rdacore::audio;
using namespace audio_test;

namespace {

// A sender and a receiver on one fake clock (the receiver's, in us). The
// sender's sound card runs `ppm` faster; packets take `delay_ms` plus a
// uniform 0..jitter_ms, some are lost or duplicated; the receiver plays
// `read` frames at a time (240: 5 ms).
struct Sim {
  double ppm = 0;
  int delay_ms = 20, jitter_ms = 0;
  double loss = 0, duplicate = 0;
  size_t read = 240;
  uint64_t in_a_row = 0;  // packets lost right after a lost one: no copy is left of the first
  bool lost_last = false;
  int drop_first_of_spurt = -1;  // this spurt's first packet is lost
  uint64_t stall_from = 0, stall_until = 0;  // nothing arrives in between (it all comes at the end)
  std::mt19937 rng{1};
  Receiver rx;
  std::multimap<uint64_t, std::vector<uint8_t>> in_flight;
  uint64_t now = 1'000'000;
  uint64_t send_time = 0;  // when the frame being pushed is complete (receiver clock)
  int64_t sent = 0;  // frames the sender has produced
  std::vector<float> in, out;  // all of it
  std::vector<float> chunk = std::vector<float>(480 * 2);
  Sender tx;
  explicit Sim(int profile = kProfileFull)
      : tx([this](std::span<const uint8_t> b) { Send(b); return true; }, profile) {}

  int last_spurt = -1;
  void Send(std::span<const uint8_t> b) {
    std::uniform_real_distribution<double> u(0, 1);
    if (b.size() > 2 && b[2] != last_spurt) {
      last_spurt = b[2];
      if (b[2] == drop_first_of_spurt) return;
    }
    const bool lost = u(rng) < loss;
    in_a_row += lost && lost_last;
    lost_last = lost;
    if (lost) return;
    const int copies = u(rng) < duplicate ? 2 : 1;
    for (int c = 0; c < copies; ++c) {
      uint64_t at = send_time + static_cast<uint64_t>(delay_ms * 1000 + u(rng) * jitter_ms * 1000);
      if (at >= stall_from && at < stall_until) at = stall_until;
      in_flight.emplace(at, std::vector<uint8_t>(b.begin(), b.end()));
    }
  }

  // Runs `seconds` of receiver time with the sender producing `fn`.
  template <class F>
  void Run(double seconds, F fn) {
    const uint64_t end = now + static_cast<uint64_t>(seconds * 1e6);
    std::vector<float> buf(read * 2);
    const uint64_t begin = now;
    for (uint64_t played = read; now < end; played += read) {
      now = begin + played * 1'000'000 / 48'000;
      // The sender's clock: (1 + ppm) as fast.
      const double sender_us = static_cast<double>(now) * (1 + ppm * 1e-6);
      while (static_cast<double>(sent) * 1e6 / 48000 < sender_us - 1e6) {
        fn(sent, 480, chunk.data());
        in.insert(in.end(), chunk.begin(), chunk.end());
        // A frame goes out once its last sample is there.
        send_time = 1'000'000 + static_cast<uint64_t>(static_cast<double>(sent + 480) * 1e6 / 48000 / (1 + ppm * 1e-6));
        tx.Push(chunk.data(), 480, static_cast<uint64_t>(sent) * 1'000'000 / 48000 + 1);
        sent += 480;
      }
      while (!in_flight.empty() && in_flight.begin()->first <= now) {
        rx.OnPacket(in_flight.begin()->second, in_flight.begin()->first);
        in_flight.erase(in_flight.begin());
      }
      rx.Read(buf.data(), read, now, now);
      out.insert(out.end(), buf.begin(), buf.end());
    }
  }
  void Tone(double seconds) {
    Run(seconds, [](int64_t at, size_t n, float* o) { Sine(at, n, 1000, 0.1, o, 1500); });
  }
};

}  // namespace

TEST(AudioJitter, TargetFollowsTheJitter) {
  for (int jitter : {0, 5, 20, 40}) {
    Sim s;
    s.jitter_ms = jitter;
    s.rng.seed(static_cast<uint32_t>(jitter + 3));
    s.Tone(2.0);  // the first packets set the target
    const auto settle = s.rx.stats();
    s.Tone(15.0);
    const auto st = s.rx.stats();
    const double expect = std::clamp(jitter + 5.0, 20.0, 60.0);
    std::printf("jitter %2d ms: target %d ms (expected about %.0f), buffer %d ms, underruns %llu, concealed %llu\n",
                jitter, st.target_ms, expect, st.buffer_ms, static_cast<unsigned long long>(st.underruns),
                static_cast<unsigned long long>(st.lost));
    EXPECT_NEAR(st.target_ms, expect, 3.0) << jitter;
    EXPECT_EQ(st.underruns, settle.underruns) << jitter;
    EXPECT_EQ(st.lost, settle.lost) << jitter;
  }
}

// A packet is there when its turn comes, however long the packets are and
// however much the output device takes at once (256 frames is what the player
// asks for; Bluetooth devices take more).
TEST(AudioJitter, NothingIsMissingWhenNothingIsLost) {
  for (int profile : {kProfileFull, kProfileSaver}) {
    for (int jitter : {0, 8, 15, 20}) {
      for (size_t read : {256, 512, 1024}) {
        Sim s(profile);
        s.jitter_ms = jitter;
        s.read = read;
        s.ppm = jitter % 2 ? 200 : -200;
        s.Tone(12);
        const auto settled = s.rx.stats();
        s.Tone(20);
        const auto st = s.rx.stats();
        EXPECT_LE(st.lost - settled.lost, 1u) << profile << " " << jitter << " " << read << ", target " << st.target_ms;
        EXPECT_EQ(st.underruns, settled.underruns) << profile << " " << jitter << " " << read;
      }
    }
  }
}

// ... and so is the copy of one that was lost, which comes with the next.
TEST(AudioJitter, CopiesComeInTimeInBothProfiles) {
  uint64_t losses = 0, heard = 0;
  for (int profile : {kProfileFull, kProfileSaver}) {
    for (int jitter : {0, 8, 20}) {
      for (size_t read : {256, 512}) {
        Sim s(profile);
        s.jitter_ms = jitter;
        s.read = read;
        s.ppm = -200;
        s.tx.SetPath(0.02, 0);  // the host sees the loss
        s.Tone(12);             // the buffer grows by the drift control: slowly
        const auto settled = s.rx.stats();
        s.in_a_row = 0;
        s.loss = 0.02;
        s.Tone(30);
        const auto st = s.rx.stats();
        EXPECT_LE(st.lost - settled.lost, s.in_a_row) << profile << " " << jitter << " " << read << ", target " << st.target_ms;
        EXPECT_LE(st.target_ms, 55) << profile << " " << jitter << " " << read;
        losses += 30 * (profile == kProfileFull ? 100 : 50) / 50;
        heard += st.lost - settled.lost;
      }
    }
  }
  std::printf("copies: of about %llu packets lost, %llu were missing\n", static_cast<unsigned long long>(losses),
              static_cast<unsigned long long>(heard));
}

// The copies cost depth only while they come: a spurt's first packets have
// them always, and that is no loss.
TEST(AudioJitter, TheBufferIsAsBeforeWhereNothingIsLost) {
  Sim s;
  s.jitter_ms = 3;
  s.read = 256;
  for (int i = 0; i < 6; ++i) {
    s.Tone(1.0);
    s.Run(0.6, [](int64_t, size_t n, float* o) { std::fill_n(o, n * 2, 0.0f); });  // a new spurt each time
  }
  EXPECT_EQ(s.rx.stats().target_ms, 20);
  s.tx.SetPath(0.02, 0);
  s.Tone(5);
  EXPECT_GT(s.rx.stats().target_ms, 22);
  s.tx.SetPath(0, 0);
  s.Tone(45);  // the copies stop 30 s after the loss
  EXPECT_EQ(s.rx.stats().target_ms, 20);
}

TEST(AudioJitter, LossIsConcealedAndRedRepairsIt) {
  {
    Sim s;
    s.loss = 0.01;
    s.jitter_ms = 5;
    s.Tone(20);
    const auto st = s.rx.stats();
    std::printf("1%% loss: %llu frames concealed, %llu underruns\n", static_cast<unsigned long long>(st.lost),
                static_cast<unsigned long long>(st.underruns));
    EXPECT_GT(st.lost, 5u);
    EXPECT_EQ(st.underruns, 0u);
  }
  {
    Sim s;
    s.loss = 0.01;
    s.jitter_ms = 5;
    s.tx.SetPath(0.01, 0);  // the host sees the loss: RED on every packet
    s.Tone(20);
    const auto st = s.rx.stats();
    std::printf("1%% loss with RED: %llu frames concealed\n", static_cast<unsigned long long>(st.lost));
    EXPECT_EQ(st.lost, 0u);
    EXPECT_EQ(st.underruns, 0u);
  }
}

TEST(AudioJitter, ReorderedAndDuplicatedPacketsAreSortedOut) {
  Sim s;
  s.jitter_ms = 30;  // reorders often (10 ms apart)
  s.duplicate = 0.1;
  s.Tone(15);
  const auto st = s.rx.stats();
  EXPECT_EQ(st.underruns, 0u);
  EXPECT_EQ(st.lost, 0u);
  EXPECT_GT(st.packets, 1500u);
}

TEST(AudioJitter, AStallIsCaughtUpOnceWithACrossfade) {
  Sim s;
  s.jitter_ms = 5;
  s.Tone(5);
  s.stall_from = s.now;
  s.stall_until = s.now + 300'000;
  s.Tone(20);
  const auto st = s.rx.stats();
  std::printf("after a 300 ms stall: %llu catch-up, %llu underrun, buffer %d ms, target %d ms\n",
              static_cast<unsigned long long>(st.catchups), static_cast<unsigned long long>(st.underruns), st.buffer_ms,
              st.target_ms);
  EXPECT_EQ(st.catchups, 1u);
  EXPECT_LE(st.underruns, 1u);  // the stall itself ran it dry
  EXPECT_LT(st.buffer_ms, st.target_ms + 15);
}

TEST(AudioJitter, ClockDriftIsFollowedWithoutDroppingOrRepeating) {
  for (double ppm : {200.0, -200.0}) {
    Sim s;
    s.ppm = ppm;
    s.jitter_ms = 2;
    s.Tone(60);  // settles
    double worst = 0, sum = 0;
    int n = 0;
    // 9 more minutes, the level averaged over each second.
    for (int sec = 0; sec < 540; ++sec) {
      double level = 0;
      for (int i = 0; i < 10; ++i) {
        s.Tone(0.1);
        level += s.rx.stats().buffer_ms;
      }
      level /= 10;
      worst = std::max(worst, std::abs(level - s.rx.stats().target_ms));
      sum += s.rx.stats().drift_ppm;
      ++n;
    }
    const auto st = s.rx.stats();
    std::printf("%+.0f ppm: drift control at %.0f ppm on average, level off target by at most %.1f ms\n", ppm,
                sum / n, worst);
    EXPECT_LT(worst, 5.0) << ppm;
    EXPECT_EQ(st.underruns, 0u) << ppm;
    EXPECT_EQ(st.catchups, 0u) << ppm;
    EXPECT_EQ(st.lost, 0u) << ppm;
    EXPECT_NEAR(sum / n, ppm, 60) << ppm;
  }
}

TEST(AudioJitter, ASpurtStartsWhole) {
  for (int profile : {kProfileFull, kProfileSaver}) {
    Sim s(profile);
    s.jitter_ms = 10;
    // Silence, then sound that starts in the middle of a frame (tones that
    // do not repeat, so the alignment below is unambiguous).
    const int64_t onset = 3 * 48000 + 4321;
    s.Run(4.0, [&](int64_t at, size_t n, float* o) {
      Multitone(at, n, 0.4, o);
      for (size_t i = 0; i < n; ++i) {
        if (at + static_cast<int64_t>(i) < onset) o[2 * i] = o[2 * i + 1] = 0;
      }
    });
    // Align output to input around the onset.
    const auto x = Channel(s.in, 0, onset, 2400);
    const size_t out_frames = s.out.size() / 2;
    // The output runs behind the input by the path and the buffer: find
    // where the onset came out.
    size_t first_out = 0;
    for (size_t i = 0; i < out_frames; ++i) {
      if (std::abs(s.out[2 * i]) > 1e-3) {
        first_out = i;
        break;
      }
    }
    ASSERT_GT(first_out, 0u);
    const size_t from = first_out > 2000 ? first_out - 2000 : 0;
    const auto y = Channel(s.out, 0, from, 2400 + 4000);
    const int lag = BestLag(x, y, 4000);
    double xy = 0, xx = 0, yy = 0;
    for (size_t i = 0; i < x.size(); ++i) {
      xy += x[i] * y[i + lag];
      xx += x[i] * x[i];
      yy += y[i + lag] * y[i + lag];
    }
    const double corr = xy / std::sqrt(xx * yy);
    // And the delay from capture to output is what the path and buffer make.
    const double delay_ms = (static_cast<double>(from + lag) - static_cast<double>(onset)) / 48.0;
    std::printf("profile %d: correlation from the first audible sample %.3f, delay %.0f ms, target %d ms\n", profile,
                corr, delay_ms, s.rx.stats().target_ms);
    EXPECT_GT(corr, 0.9) << profile;
    // Nothing before the onset came out (no early noise from the lead-in).
    double before = 0;
    for (size_t i = 0; i + 200 < from + lag; ++i) before = std::max(before, static_cast<double>(std::abs(s.out[2 * i])));
    EXPECT_LT(before, 1e-3) << profile;
  }
}

namespace {

// Pictures shown every 33 ms that took `video_ms` from capture to screen;
// the host's clock is the sender's (1 s behind the fake receiver clock).
template <class F>
void RunWithPictures(Sim& s, double seconds, int video_ms, F sound) {
  const int steps = static_cast<int>(seconds * 10);
  for (int i = 0; i < steps; ++i) {
    s.Run(0.1, sound);
    for (int k = 0; k < 3; ++k) {
      const uint64_t shown = s.now - static_cast<uint64_t>(k) * 33'000;
      s.rx.NoteFrameShown(shown - 1'000'000 - static_cast<uint64_t>(video_ms) * 1000, shown);
    }
  }
}

auto ToneFn() {
  return [](int64_t at, size_t n, float* o) { Sine(at, n, 1000, 0.1, o, 1500); };
}

}  // namespace

TEST(AudioJitter, SoundAheadOfThePictureIsDelayedToMatch) {
  Sim s;
  s.jitter_ms = 2;
  s.Tone(2);
  const auto before = s.rx.stats();
  // The sound plays ~45 ms after capture (20 ms path, ~25 ms buffer); the
  // picture shows 120 ms after: the sound is ~75 ms ahead.
  RunWithPictures(s, 2.5, 120, ToneFn());
  std::printf("sound vs picture: %d ms at first\n", s.rx.stats().av_offset_ms);
  EXPECT_LT(s.rx.stats().av_offset_ms, -50);
  RunWithPictures(s, 30, 120, ToneFn());
  const auto st = s.rx.stats();
  std::printf("after 30 s: target %d ms (was %d), sound vs picture %d ms\n", st.target_ms, before.target_ms,
              st.av_offset_ms);
  EXPECT_GT(st.target_ms, before.target_ms + 50);
  EXPECT_LE(st.target_ms, before.target_ms + 120 + 5);
  EXPECT_GT(st.av_offset_ms, -25);  // no longer clearly ahead
  EXPECT_EQ(st.underruns, 0u);
  EXPECT_EQ(st.catchups, 0u);
  // The picture catches up (30 ms): the extra delay goes again, 10 ms a second.
  RunWithPictures(s, 15, 30, ToneFn());
  EXPECT_LT(s.rx.stats().target_ms, before.target_ms + 5);
}

TEST(AudioJitter, AtMost120msMoreAndNothingForAStillScreen) {
  Sim s;
  s.jitter_ms = 2;
  s.Tone(2);
  const int base = s.rx.stats().target_ms;
  // Far ahead (the picture 600 ms late): at most 120 ms more.
  RunWithPictures(s, 40, 600, ToneFn());
  EXPECT_LE(s.rx.stats().target_ms, base + 120 + 1);
  EXPECT_GE(s.rx.stats().target_ms, base + 100);
  // No pictures for a while (a still screen): nothing to align to, the
  // extra delay stays (it only shrinks once the sound is not ahead).
  Sim t;
  t.jitter_ms = 2;
  t.Tone(2);
  const int t_base = t.rx.stats().target_ms;
  t.Tone(10);
  EXPECT_EQ(t.rx.stats().target_ms, t_base);
}

namespace {

// Quiet noise (peak 0.003), `silence_ms` of exact zeros, quiet noise again.
// Returns the largest 5 ms RMS of the output after the silence against the
// input's RMS, and its peak against that of the first part (what the codec
// itself makes of this signal), both in dB.
struct Onset {
  double rms_db, peak_db;
};
Onset QuietOnset(int profile, int silence_ms, bool lose_first, uint32_t seed) {
  Sim s(profile);
  s.jitter_ms = 0;
  if (lose_first) s.drop_first_of_spurt = 2;
  const int64_t gap_from = 48'000, gap_to = gap_from + silence_ms * 48;
  auto fn = [&](int64_t at, size_t n, float* o) {
    Noise(static_cast<uint32_t>(at) * 7 + seed, n, 0.003, o);
    for (size_t i = 0; i < n; ++i) {
      const int64_t k = at + static_cast<int64_t>(i);
      if (k >= gap_from && k < gap_to) o[2 * i] = o[2 * i + 1] = 0;
    }
  };
  s.Run(3.0, fn);
  const double in_rms = 0.003 / std::sqrt(3.0);
  // The output runs ~45 ms behind the input; the second part comes out
  // after gap_to plus that. Look from gap_to on, in 5 ms windows.
  double first_peak = 0, peak = 0, worst_rms = 0;
  const size_t frames = s.out.size() / 2;
  for (size_t i = 24'000; i < 48'000 && i < frames; ++i) first_peak = std::max(first_peak, static_cast<double>(std::abs(s.out[2 * i])));
  for (size_t w = static_cast<size_t>(gap_to); w + 240 < frames && w < static_cast<size_t>(gap_to) + 48'000; w += 240) {
    double e = 0;
    for (size_t i = w; i < w + 240; ++i) {
      e += s.out[2 * i] * s.out[2 * i] + s.out[2 * i + 1] * s.out[2 * i + 1];
      peak = std::max(peak, static_cast<double>(std::max(std::abs(s.out[2 * i]), std::abs(s.out[2 * i + 1]))));
    }
    worst_rms = std::max(worst_rms, std::sqrt(e / 480));
  }
  return {20 * std::log10(worst_rms / in_rms), 20 * std::log10(peak / first_peak)};
}

}  // namespace

TEST(AudioJitter, AQuietOnsetWithoutItsLeadInIsNoBurst) {
  // The lead-in never reaches the decoder: sound back on the frame right
  // after END (a silence of exactly the 200 ms tail: the lead-in is the END
  // frame, played already), or the new spurt's first packet lost. The first
  // frames must not come out louder than the sound is.
  for (int profile : {kProfileFull, kProfileSaver}) {
    for (auto [ms, lose] : {std::pair{200, false}, std::pair{1000, true}, std::pair{300, false}}) {
      // What the first frames come out as depends on their content: a few.
      double worst_rms = -100, worst_peak = -100;
      for (uint32_t seed : {1u, 2u, 3u, 4u}) {
        const Onset o = QuietOnset(profile, ms, lose, seed);
        worst_rms = std::max(worst_rms, o.rms_db);
        worst_peak = std::max(worst_peak, o.peak_db);
      }
      std::printf("profile %d, %d ms of silence%s: loudest 5 ms %+.1f dB against the input, peak %+.1f dB against the "
                  "steady output\n",
                  profile, ms, lose ? ", first packet lost" : "", worst_rms, worst_peak);
      EXPECT_LT(worst_rms, 3.0) << profile << " " << ms;
      EXPECT_LT(worst_peak, 3.0) << profile << " " << ms;
    }
  }
}

TEST(AudioJitter, APauseInTheMiddleOfASoundEndsItCleanly) {
  // The sender pauses mid-spurt (the viewer cannot hear it): its last packet
  // says END, so the receiver plays out and goes idle: no concealment, no
  // underrun, no wider target.
  Sim s;
  s.jitter_ms = 2;
  s.Tone(3);
  const auto before = s.rx.stats();
  s.tx.SetPaused(true);
  s.Tone(2);
  s.tx.SetPaused(false);
  s.Tone(2);
  const auto st = s.rx.stats();
  EXPECT_EQ(st.underruns, before.underruns);
  EXPECT_EQ(st.lost, before.lost);
  EXPECT_EQ(st.target_ms, before.target_ms);
}

TEST(AudioJitter, ALargeReadIsWhole) {
  // One read of 24,000 frames (500 ms, more than the resampler buffers at
  // once) with a second of sound waiting: all of it is sound, no frame is
  // skipped.
  std::vector<std::vector<uint8_t>> packets;
  Sender s([&](std::span<const uint8_t> b) {
    packets.emplace_back(b.begin(), b.end());
    return true;
  }, kProfileSaver);
  std::vector<float> in(960 * 2);
  for (int k = 0; k < 50; ++k) {  // 1 s of a 1 kHz tone in 20 ms frames
    Sine(k * 960, 960, 1000, 0.1, in.data(), 1500);
    s.Push(in.data(), 960, 1'000'000 + static_cast<uint64_t>(k) * 20'000);
  }
  ASSERT_EQ(packets.size(), 50u);
  Receiver rx;
  const uint64_t now = 2'000'000;
  for (const auto& p : packets) rx.OnPacket(p, now);
  std::vector<float> out(24'000 * 2);
  EXPECT_EQ(rx.Read(out.data(), 24'000, now, now), 24'000u);
  size_t zeros = 0, longest = 0;
  for (size_t i = 200; i < 24'000; ++i) {  // past the resampler's first few
    zeros = out[2 * i] == 0.0f ? zeros + 1 : 0;
    longest = std::max(longest, zeros);
  }
  EXPECT_LT(longest, 3u);
  EXPECT_EQ(rx.stats().lost, 0u);
}
