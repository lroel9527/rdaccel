// Encodes synthetic frames with the HEVC encoder and decodes them with the
// decoder (VideoToolbox).

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "capture/synthetic_capturer.h"
#include "log/log.h"
#include "platform.h"
#include "proto/messages.h"
#include "rdacore/host.h"
#include "rdacore/transport.h"
#include "session/link.h"
#include "session/viewer_session.h"

using namespace rdacore;

namespace {

double Psnr(const tile::ImageView& a, const std::vector<uint8_t>& b) {
  double se = 0;
  for (int32_t y = 0; y < a.height; ++y) {
    const uint8_t* pa = a.data + static_cast<size_t>(y) * a.stride;
    const uint8_t* pb = b.data() + static_cast<size_t>(y) * a.width * 4;
    for (int32_t x = 0; x < a.width * 4; ++x) {
      if ((x & 3) == 3) continue;
      const double d = static_cast<double>(pa[x]) - pb[x];
      se += d * d;
    }
  }
  const double mse = se / (static_cast<double>(a.width) * a.height * 3);
  return mse == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

}  // namespace

// Encodes and decodes 30 synthetic frames with the platform's encoder and
// decoder; `used` gets the encoder's name.
void RoundTrip(std::string& used) {
  constexpr int W = 640, H = 360, kFrames = 30;
  codec::EncoderConfig cfg{W, H, 30, 4'000'000};
  const size_t ps_count = 3;  // VPS, SPS, PPS
  std::string err;
  auto enc = platform::CreateVideoEncoder(cfg, &err);
  ASSERT_TRUE(enc) << err;
  used = enc->name();
  auto dec = platform::CreateVideoDecoder(&err);
  ASSERT_TRUE(dec) << err;

  std::vector<uint8_t> px;
  int decoded = 0;
  double min_psnr = 1e9;
  for (int i = 0; i < kFrames; ++i) {
    capture::RenderSyntheticFrame(static_cast<uint64_t>(i), W, H, px);
    auto au = enc->Encode({px.data(), W, H, W * 4}, static_cast<uint64_t>(i) * 33'333, i == 0);
    ASSERT_TRUE(au) << "frame " << i << ": " << enc->last_error();
    if (i == 0) {
      EXPECT_TRUE(au->keyframe);
      EXPECT_EQ(au->parameter_sets.size(), ps_count) << "expected VPS, SPS, PPS";
      EXPECT_EQ(codec::HevcNalTypeOf(au->parameter_sets[0]), codec::kNalVps);
    } else {
      EXPECT_FALSE(au->keyframe) << "unexpected keyframe at " << i;
    }
    ASSERT_TRUE(dec->Decode(au->parameter_sets, au->nal_data, 0,
                            [&](const tile::ImageView& img, uint64_t) {
                              ASSERT_EQ(img.width, W);
                              ASSERT_EQ(img.height, H);
                              min_psnr = std::min(min_psnr, Psnr(img, px));
                              ++decoded;
                            }))
        << dec->last_error();
  }
  EXPECT_EQ(decoded, kFrames) << "low-latency decode should emit one picture per input";
  EXPECT_GT(min_psnr, 30.0);

  // A forced keyframe mid-stream carries parameter sets again.
  capture::RenderSyntheticFrame(kFrames, W, H, px);
  auto key = enc->Encode({px.data(), W, H, W * 4}, kFrames * 33'333ull, true);
  ASSERT_TRUE(key);
  EXPECT_TRUE(key->keyframe);
  EXPECT_EQ(key->parameter_sets.size(), ps_count);
}

TEST(PlatformCodec, EncodeDecodeRoundTrip) {
  std::string used;
  RoundTrip(used);
}

// Trying an encoder out takes as long as a session and a picture, on the way
// of the frame that opens a video area. Once the best kind is known to work in
// this process it is taken without that.
TEST(PlatformCodec, AnEncoderOfAKindThatWorkedIsNotTriedOutAgain) {
  static std::atomic<int> tried;
  log::SetSink([](void*, int, const char* m) { tried += std::strstr(m, "video encoder: trying") != nullptr; }, nullptr,
               log::Level::kDebug);
  std::string name;
  auto open = [&](int32_t w, int32_t h, int32_t fps) {
    tried = 0;
    std::string err;
    auto enc = platform::CreateVideoEncoder({w, h, fps, 1'000'000}, &err);
    EXPECT_TRUE(enc) << err;
    if (!enc) return -1;
    name = enc->name();
    // The first picture of the real stream comes out, whatever was tried.
    std::vector<uint8_t> px;
    capture::RenderSyntheticFrame(0, w, h, px);
    EXPECT_TRUE(enc->Encode({px.data(), w, h, w * 4}, 0, true)) << w << "x" << h << ": " << enc->last_error();
    return tried.load();
  };
  open(640, 360, 60);  // (perhaps the first here, perhaps not)
  if (name.find("low-latency") != std::string::npos) {
    EXPECT_EQ(open(576, 128, 60), 0);
    EXPECT_EQ(open(1408, 880, 60), 0);
    // Strips longer than 8:1 are always tried out: the low-latency encoder
    // fails some of them, at the first picture. That goes for them alone.
    EXPECT_GT(open(1408, 128, 30), 0);
    EXPECT_GT(open(2112, 128, 60), 0);
    EXPECT_EQ(open(640, 360, 60), 0);
    EXPECT_NE(name.find("low-latency"), std::string::npos) << name;
  }
  log::SetSink(nullptr, nullptr, log::Level::kInfo);
}

// The low-latency encoder shares its bitrate out over the rate it is told.
// Told 60 on a screen that draws ten pictures a second, it drops the ones
// after the keyframe (macOS 27.3: 4 of these 10), and what they were to show
// stays away as long.
TEST(PlatformCodec, ToldTheRealRateTheEncoderDropsNoPictureAfterAKeyframe) {
  constexpr int W = 1408, H = 880;
  std::string err;
  auto enc = platform::CreateVideoEncoder({W, H, 60, 1'000'000, 24}, &err);
  ASSERT_TRUE(enc) << err;
  if (enc->name().find("low-latency") == std::string::npos) GTEST_SKIP() << enc->name();
  std::vector<uint8_t> px;
  for (int i = 0; i <= 10; ++i) {
    capture::RenderSyntheticFrame(static_cast<uint64_t>(i), W, H, px);
    enc->SetFrameRate(15);
    const auto au = enc->Encode({px.data(), W, H, W * 4}, 1'000'000 + static_cast<uint64_t>(i) * 100'000, i == 0);
    EXPECT_TRUE(au) << "picture " << i << " dropped " << enc->last_error();
    if (au) EXPECT_EQ(au->keyframe, i == 0) << "picture " << i;
  }
}

TEST(PlatformCursor, ReadsTheSystemCursor) {
  std::string err;
  auto src = platform::CreateCursorSource(0, &err);
  if (!src) GTEST_SKIP() << "no cursor source: " << err;  // e.g. no X display
  capture::CursorSample s;
  bool any_image = false;
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(src->Poll(s));
    EXPECT_GT(s.screen_width, 0);
    EXPECT_GT(s.screen_height, 0);
    if (s.image_changed) {
      any_image = true;
      EXPECT_GT(s.image.width, 0);
      EXPECT_LE(s.image.width, 256);
      EXPECT_EQ(s.image.bgra.size(), static_cast<size_t>(s.image.width) * s.image.height * 4);
      EXPECT_GE(s.image.hotspot_x, 0);
      EXPECT_LT(s.image.hotspot_x, s.image.width);
    }
  }
  std::printf("cursor at %.0f,%.0f on %.0fx%.0f, image %s\n", s.x, s.y, s.screen_width,
              s.screen_height, any_image ? "read" : "not available");
}

// The pointer for a viewer on a HiDPI screen, also of a screen that is not.
TEST(PlatformCursor, ReadsTheSystemCursorFinerWhenAsked) {
  std::string err;
  auto src = platform::CreateCursorSource(0, &err);
  if (!src) GTEST_SKIP() << "no cursor source: " << err;
  auto read = [&](capture::CursorSample& s) {
    for (int i = 0; i < 8; ++i) {
      if (src->Poll(s) && s.image_changed) return true;
    }
    return false;
  };
  capture::CursorSample plain, fine;
  if (!read(plain)) GTEST_SKIP() << "no cursor image here";
  if (plain.image_scale != 1) GTEST_SKIP() << "the display is HiDPI: its images are fine already";
  src->SetMinImageScale(2);
  ASSERT_TRUE(read(fine));  // at once, though the pointer is the same
  EXPECT_EQ(fine.image_scale, 2);
  EXPECT_NEAR(fine.image.width, plain.image.width * 2, 2);
  EXPECT_NEAR(fine.image.height, plain.image.height * 2, 2);
  EXPECT_NEAR(fine.image.hotspot_x, plain.image.hotspot_x * 2, 2);
}

TEST(PlatformDisplays, ListsThePrimaryDisplayFirst) {
  std::vector<capture::DisplayInfo> d;
  std::string err;
  if (!platform::ListDisplays(d, &err)) GTEST_SKIP() << err;
  ASSERT_FALSE(d.empty());
  EXPECT_TRUE(d[0].primary);
  for (size_t i = 0; i < d.size(); ++i) {
    EXPECT_EQ(d[i].index, static_cast<int32_t>(i));
    EXPECT_GT(d[i].width, 0);
    EXPECT_GT(d[i].height, 0);
    if (i > 0) {
      EXPECT_FALSE(d[i].primary);
    }
  }
}

// A viewer newer than its host: the host says in its Welcome what it takes,
// and what it lacks is not sent (a host before 0.4 broke off at a kind of
// input it did not know).
TEST(Viewer, SendsAnOlderHostOnlyWhatItTakes) {
  auto [host_end, viewer_end] = CreateLocalPipe();
  std::mutex mu;
  std::vector<proto::InputEvent> got;
  proto::StreamParser parser;
  host_end->SetReceiver([&](Channel ch, std::span<const uint8_t> bytes) {
    if (ch != Channel::kInput) return;
    std::lock_guard<std::mutex> lock(mu);
    parser.Append(bytes);
    while (auto m = parser.Next()) {
      if (auto* in = std::get_if<proto::InputEvent>(&*m)) got.push_back(*in);
    }
  });
  std::string err;
  auto viewer = Viewer::Create(std::move(viewer_end), {}, &err);
  ASSERT_TRUE(viewer) << err;
  proto::Welcome w;
  w.caps = proto::kCapsAll & ~(proto::kCapMagnify | proto::kCapTrackpad);  // what a 3.7 host sends
  host_end->Send(Channel::kControl, proto::Encode(w));
  for (int i = 0; i < 1000 && viewer->state() != ConnectionState::kConnected; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(viewer->state(), ConnectionState::kConnected);
  InputEvent pinch{InputKind::kMagnify, 1, 2, 0, 1000, kGestureChanged, 0};
  EXPECT_FALSE(viewer->SendInput(pinch, &err));
  EXPECT_NE(err.find("older version"), std::string::npos) << err;
  for (InputKind kind : {InputKind::kPreciseScroll, InputKind::kSmartMagnify, InputKind::kRotate}) {
    err.clear();
    EXPECT_FALSE(viewer->SendInput({kind, 1, 2, 0, 9, kGestureChanged, 0}, &err));
    EXPECT_NE(err.find("older version"), std::string::npos) << err;
  }
  const InputEvent scroll{InputKind::kScroll, 1, 2, 0, 3, 0, 0};
  EXPECT_TRUE(viewer->SendInput(scroll, &err)) << err;
  for (int i = 0; i < 1000; ++i) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!got.empty()) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  {
    std::lock_guard<std::mutex> lock(mu);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0], scroll);
  }
  viewer.reset();
  host_end.reset();
}
