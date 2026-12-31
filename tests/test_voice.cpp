// The viewer's voice (3.11): the system's codec, the sender, the receiver
// with that codec on a fake clock, and which of the microphone's two inputs
// is heard. Computed signals only: no device is opened, nothing is played or
// recorded.

#include <gtest/gtest.h>
#include <opus.h>

#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <vector>

#include "audio/microphone.h"
#include "audio/receiver.h"
#include "audio/sender.h"
#include "audio/voice_sender.h"
#include "audio_test_util.h"

using namespace rdacore::audio;

namespace {

using Bytes = std::vector<uint8_t>;

// Something like a voice: a buzz of harmonics whose loudness goes up and down
// four times a second, over the noise of a quiet room.
float VoiceAt(int64_t n) {
  const double t = static_cast<double>(n) / 48000;
  const double loud = 0.12 * std::pow(std::max(0.0, std::sin(2 * M_PI * 2 * t)), 2);
  double v = 0;
  for (int h = 1; h <= 12; ++h) v += std::sin(2 * M_PI * 140 * h * t + h) / h;
  return static_cast<float>(loud * v + 0.0008 * std::sin(n * 12.9898) * std::sin(n * 78.233));
}
std::vector<float> Voice(int64_t from, size_t n) {
  std::vector<float> v(n);
  for (size_t i = 0; i < n; ++i) v[i] = VoiceAt(from + static_cast<int64_t>(i));
  return v;
}
double RmsDb(const float* p, size_t n, size_t stride = 1) {
  double s = 0;
  for (size_t i = 0; i < n; ++i) s += static_cast<double>(p[i * stride]) * p[i * stride];
  return 10 * std::log10(s / static_cast<double>(n) + 1e-20);
}

std::unique_ptr<VoiceEncoder> Encoder() {
  std::string why;
  auto e = CreateVoiceEncoder(&why);
  EXPECT_TRUE(e) << why;
  return e;
}
std::unique_ptr<FrameDecoder> Decoder() {
  std::string why;
  auto d = CreateVoiceDecoder(&why);
  EXPECT_TRUE(d) << why;
  return d;
}

// Everything a sender sends.
struct Sent {
  std::vector<Bytes> packets;
  VoiceSender tx{[this](std::span<const uint8_t> b) { packets.emplace_back(b.begin(), b.end()); return true; }, Encoder()};
  void Push(const std::vector<float>& mono, uint64_t t) { tx.Push(mono.data(), mono.size(), t); }
  Packet At(size_t i) const { return *ParsePacket(packets.at(i)); }
};

}  // namespace

TEST(VoiceCodec, EveryFrameIsAPacketAndComesBack) {
  auto e = Encoder();
  auto d = Decoder();
  int err = 0;
  OpusDecoder* lib = opus_decoder_create(48000, 1, &err);
  std::vector<float> in = Voice(0, 100 * kVoiceFrame), out, other;
  size_t bytes = 0;
  for (int i = 0; i < 100; ++i) {
    Bytes b(kMaxOpusFrame);
    b.resize(e->Encode(&in[static_cast<size_t>(i) * kVoiceFrame], b));
    ASSERT_GT(b.size(), 0u) << i;
    bytes += b.size();
    EXPECT_EQ(d->Samples(b), kVoiceFrame);
    std::vector<float> pcm(2 * kVoiceFrame);
    ASSERT_EQ(d->Decode(b, pcm.data(), kVoiceFrame), kVoiceFrame) << i;
    for (int k = 0; k < kVoiceFrame; ++k) {
      EXPECT_EQ(pcm[2 * k], pcm[2 * k + 1]);
      out.push_back(pcm[2 * k]);
    }
    std::vector<float> p(kVoiceFrame);  // the other side may be another program's
    EXPECT_EQ(opus_decode_float(lib, b.data(), static_cast<opus_int32>(b.size()), p.data(), kVoiceFrame, 0), kVoiceFrame);
  }
  opus_decoder_destroy(lib);
  const std::vector<double> x(in.begin() + 9600, in.begin() + 57600), y(out.begin() + 9600, out.end());
  const int lag = audio_test::BestLag(x, y, 1200);
  std::printf("voice codec: %.1f kbps, %.1f ms, level %+.2f dB\n", static_cast<double>(bytes) * 8 / 2000, lag / 48.0,
              RmsDb(out.data() + 9600, 48000) - RmsDb(in.data() + 9600, 48000));
  EXPECT_LT(lag, 480);  // 10 ms
  EXPECT_NEAR(RmsDb(out.data() + 9600, 48000), RmsDb(in.data() + 9600, 48000), 1.0);
  EXPECT_LT(bytes * 8 / 2, 40'000u);
}

TEST(VoiceCodec, TakesNothingElse) {
  auto d = Decoder();
  int err = 0;
  std::vector<float> in(2880 * 2, 0.1f), pcm(5760 * 2);
  for (const auto& [channels, frames, taken] : std::vector<std::tuple<int, int, bool>>{{1, 960, true}, {1, 480, false}, {1, 2880, false}, {2, 960, false}}) {
    for (int app : {OPUS_APPLICATION_VOIP, OPUS_APPLICATION_RESTRICTED_LOWDELAY}) {
      OpusEncoder* e = opus_encoder_create(48000, channels, app, &err);
      opus_encoder_ctl(e, OPUS_SET_FORCE_CHANNELS(channels));
      opus_encoder_ctl(e, OPUS_SET_BITRATE(64000));
      Bytes b(1500);
      b.resize(static_cast<size_t>(opus_encode_float(e, in.data(), frames, b.data(), 1500)));
      EXPECT_EQ(d->Samples(b), taken ? kVoiceFrame : 0) << channels << " " << frames << " " << app;
      EXPECT_EQ(d->Decode(b, pcm.data(), 5760) > 0, taken);
      opus_encoder_destroy(e);
    }
  }
  std::mt19937 g(4);
  for (int i = 0; i < 3000; ++i) {  // anything at all: no crash, never more than a frame
    Bytes b(1 + g() % 400);
    for (auto& v : b) v = static_cast<uint8_t>(g());
    if (i % 2) b[0] = static_cast<uint8_t>((g() % 32) << 3);
    EXPECT_LE(d->Decode(b, pcm.data(), 5760), kVoiceFrame);
    if (i % 7 == 0) EXPECT_EQ(d->Conceal(pcm.data(), 240), 240);
  }
  EXPECT_EQ(d->Samples({}), 0);
}

TEST(VoiceCodec, WhatIsMissingFadesAway) {
  auto e = Encoder();
  auto d = Decoder();
  std::vector<float> pcm(2 * kVoiceFrame);
  EXPECT_EQ(d->Conceal(pcm.data(), kVoiceFrame), kVoiceFrame);  // nothing came yet: silence
  EXPECT_EQ(RmsDb(pcm.data(), pcm.size()), -200);
  std::vector<float> tone(kVoiceFrame);
  for (int i = 0; i < 20; ++i) {
    for (int k = 0; k < kVoiceFrame; ++k) tone[static_cast<size_t>(k)] = 0.2f * static_cast<float>(std::sin((i * kVoiceFrame + k) * 2 * M_PI * 300 / 48000));
    Bytes b(kMaxOpusFrame);
    b.resize(e->Encode(tone.data(), b));
    d->Decode(b, pcm.data(), kVoiceFrame);
  }
  double last = RmsDb(pcm.data(), pcm.size());
  for (int i = 0; i < 5; ++i) {
    d->Conceal(pcm.data(), kVoiceFrame);
    const double now = RmsDb(pcm.data(), pcm.size());
    EXPECT_LT(now, last - 3) << i;
    EXPECT_GT(now, last - 12) << i;
    last = now;
  }
}

TEST(VoiceSender, SendsAQuietRoomButNotSilence) {
  Sent s;
  std::vector<float> room(kVoiceFrame), nothing(kVoiceFrame, 0.0f);
  for (size_t i = 0; i < room.size(); ++i) room[i] = 0.0005f * static_cast<float>(std::sin(static_cast<double>(i) * 1.7));  // -69 dBFS
  uint64_t t = 1'000'000;
  auto push = [&](const std::vector<float>& v, int n) {
    for (int i = 0; i < n; ++i, t += 20'000) s.Push(v, t);
  };
  push(nothing, 50);
  EXPECT_EQ(s.packets.size(), 0u);
  push(room, 100);
  EXPECT_EQ(s.packets.size(), 100u);  // cut off nothing that may be a word
  push(nothing, 50);
  EXPECT_EQ(s.packets.size(), 110u);  // 200 ms, then nothing any more
  EXPECT_TRUE(s.At(109).end());
  EXPECT_FALSE(s.At(108).end());
  push(room, 3);
  ASSERT_EQ(s.packets.size(), 113u);
  EXPECT_EQ(s.At(110).spurt, s.At(109).spurt + 1);
  // Positions follow the time of capture through the silence.
  EXPECT_EQ(s.At(110).ts - s.At(0).ts, 150u * kVoiceFrame);
  EXPECT_EQ(s.tx.stats().packets, 113u);
  EXPECT_EQ(s.tx.stats().frames_gated, 50u + 40u);
}

TEST(VoiceSender, AClosedMicrophoneEndsItAndAGapIsOne) {
  Sent s;
  uint64_t t = 5'000'000;
  s.Push(Voice(0, 2400), t);  // two and a half frames, in odd pieces
  s.Push(Voice(2400, 100), t + 50'000);
  EXPECT_EQ(s.packets.size(), 2u);
  s.tx.End();
  ASSERT_EQ(s.packets.size(), 3u);  // the half goes too
  EXPECT_TRUE(s.At(2).end());
  EXPECT_EQ(s.At(2).ts, s.At(1).ts + kVoiceFrame);
  s.tx.End();  // closed already
  EXPECT_EQ(s.packets.size(), 3u);
  // Opened again two seconds after it was opened first.
  s.Push(Voice(0, kVoiceFrame), t + 2'000'000);
  ASSERT_EQ(s.packets.size(), 4u);
  EXPECT_EQ(s.At(3).spurt, s.At(2).spurt + 1);
  EXPECT_EQ(s.At(3).ts - s.At(0).ts, 96'000u);
  // Nothing for 300 ms, as when the device is opened anew: ended by itself.
  s.Push(Voice(kVoiceFrame, kVoiceFrame), t + 2'320'000);
  ASSERT_EQ(s.packets.size(), 6u);
  EXPECT_TRUE(s.At(4).end());
  EXPECT_EQ(s.At(5).ts - s.At(0).ts, 2'320'000u * 48 / 1000);
  // Times that jitter a little are no gap, and the positions stay even.
  s.Push(Voice(0, kVoiceFrame), t + 2'340'900);
  s.Push(Voice(0, kVoiceFrame), t + 2'359'500);
  EXPECT_EQ(s.At(7).ts - s.At(5).ts, 2u * kVoiceFrame);
  EXPECT_EQ(s.At(7).spurt, s.At(5).spurt);
}

TEST(VoiceSender, CopiesWhileThePathLosesAndFewerBitsWhenAsked) {
  Sent s;
  uint64_t t = 1'000'000;
  auto run = [&](int frames) {
    const size_t from = s.packets.size();
    size_t n = 0;
    for (int i = 0; i < frames; ++i, t += 20'000) s.Push(Voice(static_cast<int64_t>(t) * 48 / 1000, kVoiceFrame), t);
    for (size_t i = from; i < s.packets.size(); ++i) n += s.At(i).main.size();
    return static_cast<double>(n) * 8 / (frames * 20.0);  // kbps
  };
  const double full = run(200);
  EXPECT_TRUE(s.At(199).red.empty());
  s.tx.SetLoss(0.02);
  run(2);
  const Packet before = s.At(200), p = s.At(201);
  EXPECT_EQ(Bytes(p.red.begin(), p.red.end()), Bytes(before.main.begin(), before.main.end()));
  s.tx.SetLoss(0);
  run(31 * 50);
  EXPECT_TRUE(s.At(s.packets.size() - 1).red.empty());  // off again after 30 s
  s.tx.SetBitrate(24'000);
  const double less = run(200);
  std::printf("voice: %.1f kbps, data saver %.1f kbps\n", full, less);
  EXPECT_LT(less, full * 0.85);
}

// ---- the receiver with the system's decoder, on a fake clock -------------------

namespace {

struct Line {
  int delay_ms = 20, jitter_ms = 0;
  double loss = 0, ppm = 0;
  bool lost_last = false;
  uint64_t in_a_row = 0;  // packets lost right after a lost one: no copy repairs the first of the two
  std::mt19937 rng{1};
  Receiver rx{Decoder()};
  std::multimap<uint64_t, Bytes> in_flight;
  uint64_t now = 1'000'000, send_time = 0;
  int64_t sent = 0;
  std::vector<float> in, out;
  VoiceSender tx{[this](std::span<const uint8_t> b) {
                   std::uniform_real_distribution<double> u(0, 1);
                   const bool lost = u(rng) < loss;
                   in_a_row += lost && lost_last;
                   lost_last = lost;
                   if (!lost) in_flight.emplace(send_time + static_cast<uint64_t>(delay_ms * 1000 + u(rng) * jitter_ms * 1000), Bytes(b.begin(), b.end()));
                   return true;
                 },
                 Encoder()};
  // Real time for `seconds`: the microphone gives 10 ms at a time (or
  // nothing: closed), the driver's end takes 10 ms at a time.
  void Run(double seconds, bool open = true) {
    std::vector<float> both(480 * 2);
    for (const uint64_t end = now + static_cast<uint64_t>(seconds * 1e6); now < end;) {
      now += 10'000;
      const double theirs = static_cast<double>(now - 1'000'000) * (1 + ppm * 1e-6);
      while ((static_cast<double>(sent) + 480) * 1e6 / 48000 <= theirs) {
        const auto chunk = Voice(sent, 480);
        send_time = now;
        if (open) tx.Push(chunk.data(), 480, 1'000'000 + static_cast<uint64_t>(sent) * 1'000'000 / 48000);
        in.insert(in.end(), chunk.begin(), chunk.end());
        sent += 480;
      }
      while (!in_flight.empty() && in_flight.begin()->first <= now) {
        rx.OnPacket(in_flight.begin()->second, in_flight.begin()->first);
        in_flight.erase(in_flight.begin());
      }
      rx.Read(both.data(), 480, now, now);
      for (int i = 0; i < 480; ++i) out.push_back(both[2 * i]);
    }
  }
};

}  // namespace

TEST(Voice, ComesThroughOnTimeAndWhole) {
  Line l;
  l.jitter_ms = 8;
  l.Run(6);
  const auto st = l.rx.stats();
  const std::vector<double> x(l.in.begin() + 96'000, l.in.begin() + 144'000), y(l.out.begin() + 96'000, l.out.end());
  const int lag = audio_test::BestLag(x, y, 9'600);
  std::printf("voice: %.0f ms after it was said (20 ms of it the network), buffer %d ms, level %+.2f dB\n", lag / 48.0, st.buffer_ms,
              RmsDb(l.out.data() + 96'000 + lag, 96'000) - RmsDb(l.in.data() + 96'000, 96'000));
  EXPECT_LT(lag / 48, 110);
  EXPECT_NEAR(RmsDb(l.out.data() + 96'000 + lag, 96'000), RmsDb(l.in.data() + 96'000, 96'000), 1.0);
  EXPECT_EQ(st.underruns, 0u);
  EXPECT_EQ(st.lost, 0u);
}

TEST(Voice, LossIsFilledInAndCopiesRepairIt) {
  Line l;
  l.loss = 0.03;
  l.Run(10);
  EXPECT_GT(l.rx.stats().lost, 3u);
  EXPECT_EQ(l.rx.stats().underruns, 0u);
  Line r;
  r.tx.SetLoss(0.03);
  r.Run(12);  // the buffer grows for the copies, by the drift control
  const uint64_t before = r.rx.stats().lost;
  r.loss = 0.03;
  r.Run(10);
  EXPECT_LE(r.rx.stats().lost - before, r.in_a_row);
  std::printf("voice, 3%% lost: %llu frames filled in without copies, %llu with them (%llu lost two in a row)\n",
              static_cast<unsigned long long>(l.rx.stats().lost), static_cast<unsigned long long>(r.rx.stats().lost - before),
              static_cast<unsigned long long>(r.in_a_row));
}

TEST(Voice, TwoClocksThatDriftStayTogether) {
  for (double ppm : {-200.0, 200.0}) {
    Line l;
    l.ppm = ppm;
    l.Run(60);
    const auto st = l.rx.stats();
    EXPECT_EQ(st.underruns, 0u) << ppm;
    EXPECT_EQ(st.catchups, 0u) << ppm;
    EXPECT_NEAR(st.buffer_ms, st.target_ms, 12) << ppm;
  }
}

TEST(Voice, OpenedAndClosedAsSomebodyRecords) {
  Line l;
  for (int i = 0; i < 3; ++i) {
    l.Run(1.5);
    l.tx.End();
    const size_t from = l.out.size();
    l.Run(2, /*open=*/false);
    // What was under way comes out, then there is silence.
    const size_t quiet = from + 48 * 200;
    EXPECT_EQ(RmsDb(l.out.data() + quiet, l.out.size() - quiet), -200) << i;
  }
  EXPECT_EQ(l.rx.stats().underruns, 0u);  // each end was one
  EXPECT_EQ(l.rx.stats().lost, 0u);
}

TEST(Voice, AnotherViewerStartsFromNothing) {
  Receiver rx{Decoder()};
  std::vector<float> both(480 * 2);
  uint64_t now = 1'000'000;
  auto viewer = [&](double from_s) {
    // Its positions start where it says: the one before was far on.
    std::vector<Bytes> sent;
    VoiceSender tx([&](std::span<const uint8_t> b) { sent.emplace_back(b.begin(), b.end()); return true; }, Encoder());
    const auto first = Voice(0, 1);
    tx.Push(first.data(), 1, 1);  // position 0
    tx.End();
    sent.clear();
    double heard = 0;
    for (int i = 0; i < 50; ++i) {
      const auto v = Voice(i * kVoiceFrame, kVoiceFrame);
      tx.Push(v.data(), v.size(), static_cast<uint64_t>(from_s * 1e6) + static_cast<uint64_t>(i) * 20'000);
      for (auto& b : sent) rx.OnPacket(b, now);
      sent.clear();
      for (int k = 0; k < 2; ++k, now += 10'000) heard += static_cast<double>(rx.Read(both.data(), 480, now, now));
    }
    return heard / 48000;
  };
  EXPECT_GT(viewer(500), 0.9);
  for (int k = 0; k < 40; ++k, now += 10'000) rx.Read(both.data(), 480, now, now);  // what was under way
  EXPECT_EQ(viewer(1), 0.0);  // taken for sound that is long over
  rx.Restart();
  EXPECT_GT(viewer(1), 0.9);
}

// ---- which input is heard ---------------------------------------------------------

namespace {

struct Mixed {
  std::vector<std::pair<uint64_t, float>> heard;  // the time and value of every sample that went out
  MicrophoneMix mix{[this](const float* p, size_t n, uint64_t t) {
                      for (size_t i = 0; i < n; ++i) heard.emplace_back(t + i * 1'000'000 / 48000, p[i]);
                    },
                    1'000'000};
  void Give(MicrophoneMix::From from, float value, uint64_t t, size_t n = 480) {
    const std::vector<float> v(n, value);
    mix.Give(from, v.data(), n, t);
  }
};
constexpr auto kPlain = MicrophoneMix::From::kPlain, kProcessed = MicrophoneMix::From::kProcessed;

}  // namespace

TEST(MicrophoneMix, ThePlainInputIsHeardUntilTheOtherHasSound) {
  Mixed m;
  uint64_t t = 1'200'000;
  for (int i = 0; i < 100; ++i, t += 10'000) m.Give(kPlain, 0.1f, t);
  EXPECT_FALSE(m.mix.status().cancels_echo);
  EXPECT_EQ(m.mix.status().start_ms, 210);
  for (int i = 0; i < 10; ++i, t += 10'000) {  // on its way: silence so far
    m.Give(kProcessed, 0.0f, t - 25'000);
    m.Give(kPlain, 0.1f, t);
  }
  EXPECT_FALSE(m.mix.processed());
  // Its sound is 25 ms older than what was heard last: not twice.
  for (int i = 0; i < 100; ++i, t += 10'000) {
    m.Give(kProcessed, 0.2f, t - 25'000);
    m.Give(kPlain, 0.1f, t);
  }
  EXPECT_TRUE(m.mix.processed());
  EXPECT_EQ(m.mix.status().cancel_start_ms, 1'285);
  size_t plain = 0, processed = 0;
  for (size_t i = 0; i < m.heard.size(); ++i) {
    if (i > 0) {
      EXPECT_NEAR(static_cast<double>(m.heard[i].first - m.heard[i - 1].first), 20.8, 21.0) << i;
      EXPECT_GE(m.heard[i].second, m.heard[i - 1].second);  // over once, and it stays there
    }
    (m.heard[i].second == 0.1f ? plain : processed) += 1;
  }
  EXPECT_EQ(plain, 110u * 480);
  EXPECT_NEAR(static_cast<double>(processed), 97.5 * 480, 2);
}

TEST(MicrophoneMix, TimesThatAreNotExactCostNoSample) {
  Mixed m;
  for (int i = 0; i < 200; ++i) m.Give(kPlain, 0.1f, 2'000'000 + static_cast<uint64_t>(i) * 10'000 + (i % 3) * 300, 480);
  EXPECT_EQ(m.heard.size(), 200u * 480);
}

TEST(MicrophoneMix, DeafIsSilenceWhileSomebodySpeaks) {
  Mixed quiet;
  uint64_t t = 2'000'000;
  for (int i = 0; i < 2'000; ++i, t += 10'000) {  // 20 s in a quiet room: no fault of it
    quiet.Give(kProcessed, 0.0f, t);
    quiet.Give(kPlain, 0.0005f, t);  // -66 dBFS
  }
  EXPECT_FALSE(quiet.mix.processing_is_deaf());
  Mixed loud;
  for (int i = 0; i < 290; ++i) loud.Give(kPlain, 0.05f, t + static_cast<uint64_t>(i) * 10'000);  // before it gives anything at all
  EXPECT_FALSE(loud.mix.processing_is_deaf());
  for (int i = 0; i < 310; ++i, t += 10'000) {
    loud.Give(kProcessed, 0.0f, t);
    loud.Give(kPlain, 0.05f, t);
  }
  EXPECT_TRUE(loud.mix.processing_is_deaf());
  EXPECT_EQ(loud.heard.size(), 600u * 480);  // heard all the time
  loud.mix.StartOver();
  EXPECT_FALSE(loud.mix.processing_is_deaf());
}

TEST(MicrophoneMix, LevelsOfTheStartAndAfter) {
  Mixed m;
  uint64_t t = 1'500'000;
  m.Give(kPlain, 0, t - 100'000);  // nothing yet: a device on its way gives zeros
  EXPECT_EQ(m.mix.status().start_ms, -1);
  for (int i = 0; i < 500; ++i, t += 10'000) m.Give(kPlain, 0.01f, t);
  for (int i = 0; i < 500; ++i, t += 10'000) m.Give(kPlain, 0.1f, t);
  EXPECT_NEAR(m.mix.status().first_level_db, -40, 0.3);
  EXPECT_EQ(m.mix.status().start_ms, 510);
  EXPECT_NEAR(m.mix.status().level_db, -20, 0.3);
}
