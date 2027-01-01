// HostSession -> LocalPipe -> ViewerSession with a fake codec, so the frame
// pipeline (tile skip, regions, reassembly, input path) is tested without any
// real encoder.

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

#include "capture/synthetic_capturer.h"
#include "session/host_session.h"
#include "session/viewer_session.h"
#include "transport/local_pipe.h"

using namespace rdacore;

namespace {

// "Encodes" a frame as its raw pixels (first row only, to stay small) inside
// a fake slice NAL; the decoder expands it back.
class FakeEncoder final : public codec::IHevcEncoder {
 public:
  bool fail_next = false;
  bool drop_next = false;  // drop the picture, as VideoToolbox may (no error)
  std::vector<bool> keyframe_requests;
  std::vector<int> min_qp;  // per picture: the floor asked for (0 = the encoder's own)
  std::vector<int> fps;     // per picture: how many a second it was told last (0 = never told)
  size_t pad = 0;           // extra bytes per picture (a real one is kilobytes)
  size_t* pictures = nullptr;  // counts the pictures produced, if set
  int64_t* bitrate = nullptr;  // the last bitrate set, if set
  std::vector<uint8_t>* input = nullptr;  // the last picture's input (BGRA, tightly packed), if set

  std::string name() const override { return "fake"; }
  void SetMinQp(int qp) override { min_qp_now_ = qp; }
  void SetFrameRate(int n) override { fps_now_ = n; }
  const std::string& last_error() const override { return err_; }
  void SetBitrate(int64_t bps) override {
    if (bitrate) *bitrate = bps;
  }
  std::optional<codec::HevcAccessUnit> Encode(const tile::ImageView& img, uint64_t,
                                              bool force_keyframe) override {
    err_.clear();
    if (input) {
      input->resize(static_cast<size_t>(img.width) * img.height * 4);
      for (int y = 0; y < img.height; ++y) {
        std::memcpy(input->data() + static_cast<size_t>(y) * img.width * 4,
                    img.data + static_cast<size_t>(y) * img.stride, static_cast<size_t>(img.width) * 4);
      }
    }
    keyframe_requests.push_back(force_keyframe);
    min_qp.push_back(min_qp_now_);
    fps.push_back(fps_now_);
    if (fail_next) {
      fail_next = false;
      err_ = "simulated encoder failure";
      return std::nullopt;
    }
    if (drop_next) {
      drop_next = false;
      return std::nullopt;
    }
    codec::HevcAccessUnit au;
    au.keyframe = force_keyframe;
    if (force_keyframe) {
      au.parameter_sets = {std::vector<uint8_t>{codec::kNalVps << 1, 1}};
    }
    std::vector<uint8_t> nal = {static_cast<uint8_t>((force_keyframe ? 19 : 1) << 1), 1};
    nal.push_back(static_cast<uint8_t>(img.width & 0xff));
    nal.push_back(static_cast<uint8_t>(img.height & 0xff));
    nal.resize(nal.size() + pad, 0x55);
    if (pictures) ++*pictures;
    codec::AppendLengthPrefixed(nal, au.nal_data);
    return au;
  }

 private:
  std::string err_;
  int min_qp_now_ = 0;
  int fps_now_ = 0;
};

class FakeDecoder final : public codec::IHevcDecoder {
 public:
  bool fail_next = false;
  std::string name() const override { return "fake"; }
  const std::string& last_error() const override { return err_; }
  bool Decode(const std::vector<std::vector<uint8_t>>& ps, const std::vector<uint8_t>& nal_data,
              uint64_t pts, const codec::DecodedFrameFn& on_frame) override {
    if (fail_next) {
      fail_next = false;
      return false;
    }
    if (!ps.empty()) have_ps_ = true;
    if (!have_ps_) return false;  // like a real decoder: no picture before a keyframe
    if (nal_data.size() < 8) return false;
    const int w = nal_data[6], h = nal_data[7];  // (after the NAL's length and its header)
    px_.assign(static_cast<size_t>(w) * h * 4, 0);
    on_frame({px_.data(), w, h, w * 4}, pts);
    return true;
  }

 private:
  bool have_ps_ = false;
  std::vector<uint8_t> px_;
  std::string err_;
};

// Stops both pipe workers before the test's locals they call into go away.
struct PipeStopper {
  std::unique_ptr<transport::LocalPipeEndpoint>& a;
  std::unique_ptr<transport::LocalPipeEndpoint>& b;
  ~PipeStopper() {
    a.reset();
    b.reset();
  }
};

}  // namespace

TEST(Session, FramesFlowAndStaticFramesAreSkipped) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 200, H = 120;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.lossless = false, .refine_frames = 0});
  // Attached only once the handlers are set: the Hello is already waiting
  // in the pipe and would otherwise race the handler.
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());

  std::mutex mu;
  std::condition_variable cv;
  proto::Hello hello;
  std::vector<std::pair<uint64_t, size_t>> got;  // frame id, region count
  viewer.SetHelloHandler([&](const proto::Hello& h) {
    std::lock_guard<std::mutex> lock(mu);
    hello = h;
  });
  viewer.SetFrameHandler([&](const tile::ImageView& img, const std::vector<Rect>& regions,
                             uint64_t id, uint64_t) {
    EXPECT_EQ(img.width, W);
    EXPECT_EQ(img.height, H);
    std::lock_guard<std::mutex> lock(mu);
    got.emplace_back(id, regions.size());
    cv.notify_all();
  });

  viewer.Attach(viewer_end.get());

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  host.OnFrame(f);  // keyframe
  host.OnFrame(f);  // identical -> skipped
  px[(70 * W + 150) * 4] = 99;  // one pixel in tile (2, 1)
  host.OnFrame(f);

  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return got.size() == 2; }));
  EXPECT_EQ(hello.width, static_cast<uint32_t>(W));
  EXPECT_EQ(got[0], (std::pair<uint64_t, size_t>{1, 0}));  // keyframe: whole screen
  EXPECT_EQ(got[1], (std::pair<uint64_t, size_t>{2, 1}));  // one changed region

  const auto hs = host.stats();
  EXPECT_EQ(hs.frames_captured, 3u);
  EXPECT_EQ(hs.frames_skipped, 1u);
  EXPECT_EQ(hs.frames_encoded, 2u);
  EXPECT_EQ(hs.keyframes, 1u);
}

TEST(Session, ADroppedPictureIsCarriedByTheNextOneWithoutAKeyframe) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* raw = enc.get();
  constexpr int W = 200, H = 120;
  session::HostSession host(host_end.get(), std::move(enc), W, H, {.lossless = false, .refine_frames = 0});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::vector<Rect>> got;
  viewer.SetFrameHandler([&](const tile::ImageView&, const std::vector<Rect>& regions, uint64_t, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    got.push_back(regions);
    cv.notify_all();
  });
  viewer.Attach(viewer_end.get());

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  std::string err;
  ASSERT_TRUE(host.OnFrame(f, &err));  // keyframe
  px[(10 * W + 10) * 4] = 99;          // tile (0, 0)
  raw->drop_next = true;
  ASSERT_TRUE(host.OnFrame(f, &err)) << err;  // dropped: not an error
  px[(70 * W + 150) * 4] = 99;                // tile (2, 1)
  ASSERT_TRUE(host.OnFrame(f, &err));
  EXPECT_EQ(raw->keyframe_requests, (std::vector<bool>{true, false, false}));
  EXPECT_EQ(host.stats().keyframes, 1u);
  EXPECT_EQ(host.stats().encoder_drops, 1u);

  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return got.size() == 3; }));
  // The last picture shows both changes: the dropped frame's tile too.
  ASSERT_EQ(got[2].size(), 2u);
  EXPECT_EQ(got[2][0], (Rect{0, 0, 64, 64}));
  EXPECT_EQ(got[2][1], (Rect{128, 64, 64, 56}));
}

TEST(Session, EncoderFailureIsReportedAndForcesKeyframe) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* raw = enc.get();
  constexpr int W = 128, H = 64;
  session::HostSession host(host_end.get(), std::move(enc), W, H, {.lossless = false, .refine_frames = 0});
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  std::string err;
  ASSERT_TRUE(host.OnFrame(f, &err));  // keyframe
  px[0] = 1;
  raw->fail_next = true;
  EXPECT_FALSE(host.OnFrame(f, &err));
  EXPECT_EQ(err, "simulated encoder failure");
  EXPECT_EQ(host.stats().encode_errors, 1u);
  // The failed frame never reached the viewer, so the next one (even with
  // unchanged pixels) must be a full refresh.
  ASSERT_TRUE(host.OnFrame(f, &err));
  EXPECT_EQ(raw->keyframe_requests, (std::vector<bool>{true, false, true}));
  EXPECT_EQ(host.stats().frames_encoded, 2u);
}

TEST(Session, LosslessStaysWithinItsBudgetOnASlowLink) {
  // At 0.4 Mbps, many-colour (but palette-able) content appearing in every
  // frame must not go out losslessly faster than the budget refills: once a
  // frame overdrew, later frames send such tiles as video. (Per frame, it
  // was up to four times the bitrate, in 10-15 kB bursts.)
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 640, H = 384, kFps = 30;
  constexpr int64_t kBitrate = 400'000;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.refine_frames = 0, .progressive = false, .fps = kFps,
                             .bitrate_bps = kBitrate});
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  uint32_t seed = 1;
  auto next = [&] { return (seed = seed * 1103515245u + 12345u) >> 16; };
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});  // keyframe
  const uint64_t after_key = host.stats().lossless_bytes;
  constexpr int kFrames = 60;
  for (int f = 0; f < kFrames; ++f) {
    t += 1'000'000 / kFps;
    // A third of the tiles get new 200-colour content each frame (so none
    // is hot: each changes every third frame).
    for (int ty = 0; ty < H / 64; ++ty) {
      for (int tx = 0; tx < W / 64; ++tx) {
        if ((tx + ty + f) % 3 != 0) continue;
        for (int y = 0; y < 64; ++y) {
          for (int x = 0; x < 64; ++x) {
            uint8_t* p = &px[(static_cast<size_t>(ty * 64 + y) * W + tx * 64 + x) * 4];
            const uint32_t c = next() % 200;
            p[0] = static_cast<uint8_t>(c);
            p[1] = static_cast<uint8_t>(c * 7);
            p[2] = static_cast<uint8_t>(c * 13);
          }
        }
      }
    }
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  const double seconds = static_cast<double>(kFrames) / kFps;
  const double sent = static_cast<double>(host.stats().lossless_bytes - after_key);
  // Half the bitrate, plus what the bucket holds (three frame intervals).
  const double allowed = kBitrate / 8.0 * (0.5 * seconds + 3.0 / kFps);
  EXPECT_LE(sent, allowed * 1.1) << sent << " bytes lossless in " << seconds << " s";
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, TilesTheBudgetSentAsVideoTurnExactOnceStill) {
  // Content beyond the lossless budget goes as video; once the screen is
  // still it must be sent again losslessly (refresh is off by default, and
  // nothing else would). The fake decoder shows black, so any tile left at
  // video quality differs from the screen.
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 640, H = 384, kFps = 30;
  constexpr int64_t kBitrate = 400'000;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.refine_frames = 0, .progressive = false, .fps = kFps,
                             .bitrate_bps = kBitrate});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  std::mutex mu;
  std::condition_variable cv;
  std::vector<uint8_t> shown;
  uint64_t last_id = 0;
  viewer.SetFrameHandler([&](const tile::ImageView& img, const std::vector<Rect>&, uint64_t id,
                             uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    shown.resize(static_cast<size_t>(img.width) * img.height * 4);
    for (int y = 0; y < img.height; ++y) {
      std::memcpy(shown.data() + static_cast<size_t>(y) * img.width * 4,
                  img.data + static_cast<size_t>(y) * img.stride, static_cast<size_t>(img.width) * 4);
    }
    last_id = id;
    cv.notify_all();
  });
  viewer.Attach(viewer_end.get());

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  uint32_t seed = 1;
  auto next = [&] { return (seed = seed * 1103515245u + 12345u) >> 16; };
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});  // keyframe
  for (int f = 0; f < 30; ++f) {
    t += 1'000'000 / kFps;
    for (int ty = 0; ty < H / 64; ++ty) {
      for (int tx = 0; tx < W / 64; ++tx) {
        if ((tx + ty + f) % 3 != 0) continue;
        for (int y = 0; y < 64; ++y) {
          for (int x = 0; x < 64; ++x) {
            uint8_t* p = &px[(static_cast<size_t>(ty * 64 + y) * W + tx * 64 + x) * 4];
            const uint32_t c = next() % 200;
            p[0] = static_cast<uint8_t>(c);
            p[1] = static_cast<uint8_t>(c * 7);
            p[2] = static_cast<uint8_t>(c * 13);
          }
        }
      }
    }
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  // Still for 15 s: the ~60 tiles owed, of noise at ~4.5 kB each, take about
  // 9 s at 80% of 0.4 Mbps.
  for (int f = 0; f < 15 * kFps; ++f) {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_id >= frames; }));
  size_t wrong = 0;
  for (size_t i = 0; i < px.size(); i += 4) {
    if (std::memcmp(&px[i], &shown[i], 3) != 0) ++wrong;
  }
  std::string bad;
  for (int ty = 0; ty < H / 64; ++ty) {
    for (int tx = 0; tx < W / 64; ++tx) {
      size_t n = 0;
      for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
          const size_t i = (static_cast<size_t>(ty * 64 + y) * W + tx * 64 + x) * 4;
          if (std::memcmp(&px[i], &shown[i], 3) != 0) ++n;
        }
      }
      if (n) bad += " (" + std::to_string(tx) + "," + std::to_string(ty) + "):" + std::to_string(n);
    }
  }
  EXPECT_EQ(wrong, 0u) << "pixels still at video quality in tiles" << bad;
  EXPECT_GT(host.stats().lossless_bytes, 0u);
}

TEST(Session, FewColourTilesGoLosslessAndSkipTheEncoder) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 200, H = 120;
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* raw = enc.get();
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.refine_frames = 0, .progressive = false});
  session::ViewerSession viewer(viewer_end.get(), std::make_unique<FakeDecoder>());

  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::vector<Rect>> got;
  std::vector<uint8_t> shown;
  viewer.SetFrameHandler([&](const tile::ImageView& img, const std::vector<Rect>& regions,
                             uint64_t, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    got.push_back(regions);
    shown.assign(img.data, img.data + static_cast<size_t>(img.stride) * img.height);
    cv.notify_all();
  });

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;  // the viewer shows opaque pixels
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  host.OnFrame(f);              // keyframe: video + every tile lossless
  px[(70 * W + 150) * 4] = 99;  // one pixel in tile (2, 1): two colours
  host.OnFrame(f);

  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return got.size() == 2; }));
  EXPECT_TRUE(got[0].empty());
  ASSERT_EQ(got[1].size(), 1u);
  EXPECT_EQ(got[1][0], (Rect{128, 64, 64, 56}));
  // The fake decoder outputs zeros, so every pixel shown came from the
  // lossless layer, which is exact.
  EXPECT_EQ(shown, px);
  EXPECT_EQ(raw->keyframe_requests, (std::vector<bool>{true}));  // no second encode

  const auto hs = host.stats();
  EXPECT_EQ(hs.frames_encoded, 2u);
  EXPECT_EQ(hs.video_frames, 1u);
  EXPECT_EQ(hs.lossless_tiles, 8u + 1u);  // 4x2 tiles, then the changed one
}

TEST(Session, InputReachesHost) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), 64, 64);
  session::ViewerSession viewer(viewer_end.get(), std::make_unique<FakeDecoder>());

  std::mutex mu;
  std::condition_variable cv;
  std::vector<proto::InputEvent> events;
  host.SetInputHandler([&](const proto::InputEvent& e) {
    std::lock_guard<std::mutex> lock(mu);
    events.push_back(e);
    cv.notify_all();
  });
  viewer.SendInput({proto::InputKind::kMouseDown, 10, 20, 0, 0, 1, 0});
  viewer.SendInput({proto::InputKind::kKeyDown, 0, 0, 0, 0, 36, 0});

  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return events.size() == 2; }));
  EXPECT_EQ(events[0].kind, proto::InputKind::kMouseDown);
  EXPECT_EQ(events[0].x, 10);
  EXPECT_EQ(events[1].code, 36u);
}

TEST(Session, TilesToRegionsMergesHorizontalRuns) {
  std::vector<tile::TileChange> changes;
  for (int col : {0, 1, 2, 5}) changes.push_back({col, 0, 1, 0, {col * 64, 0, 64, 64}});
  changes.push_back({0, 1, 1, 0, {0, 64, 64, 64}});
  auto regions = session::TilesToRegions(changes);
  ASSERT_EQ(regions.size(), 3u);
  EXPECT_EQ(regions[0], (Rect{0, 64, 64, 64}));
  EXPECT_EQ(regions[1], (Rect{0, 0, 192, 64}));
  EXPECT_EQ(regions[2], (Rect{320, 0, 64, 64}));
}

TEST(Session, TilesToRegionsMergesRowsOfATileAndColumnsOfTiles) {
  // A tile split into pixel rows (what a dragged window uncovered), and the
  // same columns in the tile below: one rect.
  std::vector<tile::TileChange> changes;
  for (int y = 0; y < 64; ++y) changes.push_back({1, 0, 1, 0, {70, y, 30, 1}});
  changes.push_back({1, 1, 1, 0, {70, 64, 30, 64}});
  auto regions = session::TilesToRegions(changes);
  ASSERT_EQ(regions.size(), 1u);
  EXPECT_EQ(regions[0], (Rect{70, 0, 30, 128}));
}

TEST(Synthetic, IncrementalRenderMatchesFullRender) {
  constexpr int W = 640, H = 360;
  std::vector<uint8_t> inc;
  for (uint64_t i = 0; i < 120; ++i) capture::RenderSyntheticFrame(i, W, H, inc);
  std::vector<uint8_t> full;
  capture::RenderSyntheticFrame(119, W, H, full);
  EXPECT_EQ(inc, full);
}

TEST(Synthetic, AnySizeStaysInsideTheFrame) {
  // Small frames once wrote past the buffer (the page margins and the video
  // area did not fit). Under ASan this checks every pixel written.
  for (auto [w, h] : {std::pair{2, 2}, {16, 16}, {64, 64}, {100, 50}, {50, 300}, {130, 72}}) {
    std::vector<uint8_t> inc;
    for (uint64_t i = 0; i < 40; ++i) {
      for (const Rect& r : capture::RenderSyntheticFrame(i, w, h, inc)) {
        EXPECT_TRUE(r.w > 0 && r.h > 0 && r.x >= 0 && r.y >= 0 && r.right() <= w && r.bottom() <= h)
            << w << "x" << h << " frame " << i;
      }
    }
    std::vector<uint8_t> full;
    capture::RenderSyntheticFrame(39, w, h, full);
    EXPECT_EQ(inc, full) << w << "x" << h;
  }
}

TEST(Session, BusyAreaGetsItsOwnStreamAndASharpPictureWhenItStops) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 320, H = 256;  // 5x4 tiles
  session::HostOptions opts;
  opts.refine_frames = 0;
  std::vector<std::pair<int, int>> region_sizes;
  opts.region_encoder_factory = [&](const codec::EncoderConfig& c, std::string*) {
    region_sizes.emplace_back(c.width, c.height);
    return std::make_unique<FakeEncoder>();
  };
  opts.region_params.window = 4;
  opts.region_params.min_busy = 2;
  opts.region_params.confirm = 1;
  opts.region_params.linger = 3;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
  session::ViewerSession viewer(viewer_end.get(), std::make_unique<FakeDecoder>());
  viewer.SetDecoderFactory([] { return std::make_unique<FakeDecoder>(); });

  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::vector<Rect>> got;
  viewer.SetFrameHandler([&](const tile::ImageView&, const std::vector<Rect>& regions, uint64_t,
                             uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    got.push_back(regions);
    cv.notify_all();
  });

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  ASSERT_TRUE(host.OnFrame(f));  // keyframe
  // Noise in tiles (1..3, 1..2): too many colours for the lossless layer.
  uint32_t seed = 1;
  auto play = [&] {
    for (int y = 64; y < 192; ++y) {
      for (int x = 64; x < 256; ++x) {
        seed = seed * 1664525u + 1013904223u;
        std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);
      }
    }
  };
  int frames = 1;
  while (host.stats().regions_opened == 0 && frames < 10) {
    play();
    ASSERT_TRUE(host.OnFrame(f));
    ++frames;
  }
  // The area is found at the end of the second busy frame; the frame that
  // counts it as opened already sends its first picture.
  for (int i = 0; i < 3; ++i, ++frames) {
    play();
    ASSERT_TRUE(host.OnFrame(f));
  }
  auto st = host.stats();
  EXPECT_EQ(st.regions_opened, 1u);
  EXPECT_EQ(st.region_pictures, 4u);
  ASSERT_EQ(region_sizes.size(), 1u);
  EXPECT_EQ(region_sizes[0], (std::pair<int, int>{192, 128}));
  const uint64_t main_frames = st.video_frames;
  // An open area is work to do: the Host keeps re-submitting the last frame
  // while the screen stands still, or the area never closed and a paused
  // video stayed at its quality.
  EXPECT_TRUE(host.work_pending());
  // Still: the area closes after `linger` quiet frames, and its tiles are
  // then sent once more through the full-screen encoder.
  for (int i = 0; i < 4; ++i, ++frames) ASSERT_TRUE(host.OnFrame(f));
  st = host.stats();
  EXPECT_EQ(st.regions_closed, 1u);
  EXPECT_EQ(st.video_frames, main_frames + 1);

  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  const size_t sent = static_cast<size_t>(st.frames_encoded);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return got.size() == sent; }));
  EXPECT_EQ(viewer.stats().decode_errors, 0u);
  // An area picture covers the whole area.
  bool area_seen = false;
  for (const auto& g : got) {
    for (const Rect& r : g) area_seen |= r == Rect{64, 64, 192, 128};
  }
  EXPECT_TRUE(area_seen);
  // The final, sharp, picture covers the area's six tiles (merged per row).
  EXPECT_EQ(got.back(), (std::vector<Rect>{{64, 64, 192, 128}}));
}

TEST(Session, ADroppedAreaPictureDoesNotForceAnAreaKeyframe) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 320, H = 256;
  session::HostOptions opts;
  opts.refine_frames = 0;
  FakeEncoder* area = nullptr;
  opts.region_encoder_factory = [&](const codec::EncoderConfig&, std::string*) {
    auto e = std::make_unique<FakeEncoder>();
    area = e.get();
    return e;
  };
  opts.region_params.window = 4;
  opts.region_params.min_busy = 2;
  opts.region_params.confirm = 1;
  opts.region_params.linger = 3;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  ASSERT_TRUE(host.OnFrame(f));
  uint32_t seed = 1;
  auto play = [&] {
    for (int y = 64; y < 192; ++y) {
      for (int x = 64; x < 256; ++x) {
        seed = seed * 1664525u + 1013904223u;
        std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);
      }
    }
  };
  for (int i = 0; i < 10 && !area; ++i) {
    play();
    ASSERT_TRUE(host.OnFrame(f));
  }
  ASSERT_NE(area, nullptr);
  play();
  ASSERT_TRUE(host.OnFrame(f));
  area->drop_next = true;  // VideoToolbox may drop at low rates
  play();
  ASSERT_TRUE(host.OnFrame(f));
  play();
  ASSERT_TRUE(host.OnFrame(f));
  // Only the area's first picture is a keyframe: a keyframe after each drop
  // made VideoToolbox drop more.
  ASSERT_GE(area->keyframe_requests.size(), 3u);
  EXPECT_TRUE(area->keyframe_requests.front());
  for (size_t i = 1; i < area->keyframe_requests.size(); ++i) EXPECT_FALSE(area->keyframe_requests[i]) << i;
  EXPECT_EQ(host.stats().encoder_drops, 1u);
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, ViewerAsksForAKeyframeAfterADecodeError) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 128, H = 64;
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* encoder = enc.get();
  auto dec = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = dec.get();
  session::HostSession host(host_end.get(), std::move(enc), W, H, {.lossless = false, .refine_frames = 0});
  session::ViewerSession viewer(viewer_end.get(), std::move(dec));
  std::mutex mu;
  std::condition_variable cv;
  int shown = 0;
  viewer.SetFrameHandler([&](const tile::ImageView&, const std::vector<Rect>&, uint64_t, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    ++shown;
    cv.notify_all();
  });
  PipeStopper stop{host_end, viewer_end};
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  host.OnFrame(f);
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return shown == 1; }));
  }
  decoder->fail_next = true;
  px[0] = 1;
  host.OnFrame(f);
  // The request travels back on the control channel.
  for (int i = 0; i < 500 && host.stats().keyframe_requests == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(host.stats().keyframe_requests, 1u);
  EXPECT_EQ(viewer.stats().keyframe_requests, 1u);
  px[0] = 2;
  host.OnFrame(f);
  ASSERT_EQ(encoder->keyframe_requests.size(), 3u);
  EXPECT_FALSE(encoder->keyframe_requests[1]);
  EXPECT_TRUE(encoder->keyframe_requests[2]);
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return shown == 2; }));
}

// A still screen: what stays video is taken from more pictures, coded with
// the lower QP floor, and then nothing more is sent. A change starts over,
// at the ordinary floor while it moves.
TEST(Session, StillScreenPolishesVideoTilesAtAFinerQuality) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 200, H = 120;  // 4 x 2 tiles
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* raw = enc.get();
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.lossless = false, .refine_frames = 2, .still_refine_frames = 5, .still_min_qp = 12,
                             .progressive = false});
  session::ViewerSession viewer(viewer_end.get(), std::make_unique<FakeDecoder>());
  std::mutex mu;
  std::vector<size_t> regions_per_frame;
  viewer.SetFrameHandler([&](const tile::ImageView&, const std::vector<Rect>& regions, uint64_t, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    regions_per_frame.push_back(regions.size());
  });
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  auto run_until_skipped = [&] {
    const uint64_t skipped = host.stats().frames_skipped;
    for (int n = 0; host.stats().frames_skipped == skipped && n < 100; ++n) host.OnFrame(f);
  };
  // The keyframe, its 2 refinements, then (after the wait that makes sure
  // the tiles are static) 5 pictures at the finer floor.
  run_until_skipped();
  EXPECT_FALSE(host.work_pending());
  ASSERT_EQ(raw->min_qp.size(), 1u + 2u + 5u);
  EXPECT_EQ(raw->min_qp.front(), 0);  // the keyframe: the encoder's own floor
  EXPECT_EQ(std::count(raw->min_qp.begin(), raw->min_qp.end(), 12), 5 + 2);  // refinements of a still screen too
  for (size_t i = 3; i < raw->min_qp.size(); ++i) EXPECT_EQ(raw->min_qp[i], 12) << i;
  host.OnFrame(f);
  EXPECT_EQ(raw->min_qp.size(), 8u);  // nothing more

  // One tile changes: it is refined and polished again, the others are not.
  px[(70 * W + 150) * 4] = 99;  // tile (2, 1)
  run_until_skipped();
  EXPECT_EQ(raw->min_qp.size(), 8u + 1u + 2u + 5u);
  EXPECT_FALSE(host.work_pending());

  PipeStopper stop{host_end, viewer_end};
  for (int i = 0; i < 500; ++i) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (regions_per_frame.size() >= 16) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::lock_guard<std::mutex> lock(mu);
  ASSERT_GE(regions_per_frame.size(), 16u);
  // The last pictures (the second polish) carry only the tile that changed.
  for (size_t i = regions_per_frame.size() - 5; i < regions_per_frame.size(); ++i) {
    EXPECT_EQ(regions_per_frame[i], 1u) << i;
  }
}

TEST(Session, ProgressiveKeyframeSendsVideoFirstAndLosslessAfter) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 200, H = 120;  // 4 x 2 tiles
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* raw = enc.get();
  // A budget of about 3 lossless tiles per frame.
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.refine_frames = 0, .fps = 10, .bitrate_bps = 10 * 8 * 1500 * 3 * 2});
  session::ViewerSession viewer(viewer_end.get(), std::make_unique<FakeDecoder>());
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::vector<uint8_t>> shown;
  viewer.SetFrameHandler([&](const tile::ImageView& img, const std::vector<Rect>&, uint64_t, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    shown.emplace_back(img.data, img.data + static_cast<size_t>(img.stride) * img.height);
    cv.notify_all();
  });
  // Two-colour stripes (text-like, lossless), except the first tile: noise
  // with too many colours, which stays video.
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4);
  uint32_t seed = 1;
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      uint8_t* p = px.data() + (static_cast<size_t>(y) * W + x) * 4;
      seed = seed * 1664525u + 1013904223u;
      const uint8_t v = x < 64 && y < 64 ? static_cast<uint8_t>(seed >> 24) : (y % 4 < 2 ? 30 : 220);
      p[0] = p[1] = v;
      p[2] = static_cast<uint8_t>(x < 64 && y < 64 ? seed >> 16 : v);
      p[3] = 255;
    }
  }
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, 0};
  // The screen never changes; frames keep coming until all tiles are exact.
  int frames = 0;
  while (frames < 10) {
    host.OnFrame(f);
    ++frames;
    if (host.stats().progressive_tiles == 7) break;
  }
  EXPECT_EQ(host.stats().progressive_tiles, 7u);
  EXPECT_GE(frames, 3);  // spread over frames, not all at once
  // Only the keyframe went through the encoder so far ...
  ASSERT_EQ(raw->keyframe_requests.size(), 1u);
  EXPECT_TRUE(raw->keyframe_requests[0]);
  // ... then the video tile gets a fresh intra picture of its own ...
  host.OnFrame(f);
  ++frames;
  ASSERT_EQ(raw->keyframe_requests.size(), 2u);
  EXPECT_TRUE(raw->keyframe_requests[1]);
  host.OnFrame(f);  // ... and nothing is owed any more: skipped
  EXPECT_EQ(host.stats().frames_skipped, 1u);

  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return static_cast<int>(shown.size()) == frames; }));
  // The keyframe is video only (the fake decoder shows zeros) ...
  EXPECT_NE(shown.front(), px);
  // ... and the lossless tiles make the text exact.
  const auto& last = shown.back();
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      if (x < 64 && y < 64) continue;
      const size_t o = (static_cast<size_t>(y) * W + x) * 4;
      ASSERT_EQ(std::memcmp(&last[o], &px[o], 3), 0) << x << "," << y;
    }
  }
}

// What a change leaves owed (tiles over the lossless budget, a picture the
// encoder dropped) shows up in work_pending(), and re-submitting the last
// frame pays it off: the Host does that while screen capture sends no
// frames for a static screen.
TEST(Session, WorkLeftOwedIsPaidOffByResubmittingTheLastFrame) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 320, H = 192;
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* encp = enc.get();
  session::HostOptions o;
  o.bitrate_bps = 200'000;
  session::HostSession host(host_end.get(), std::move(enc), W, H, o);
  PipeStopper stop{host_end, viewer_end};

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 0xe0);
  uint64_t t = 1'000'000;
  capture::CapturedFrame f{{px.data(), W, H, W * 4}, {}, t};
  host.OnFrame(f);  // keyframe
  for (int i = 0; i < 100 && host.work_pending(); ++i) {
    f.capture_time_us = t += 100'000;
    host.OnFrame(f);
  }
  ASSERT_FALSE(host.work_pending());

  // Two-colour detail over the whole screen: far over one frame's lossless
  // budget at 200 kbps.
  uint32_t seed = 7;
  for (size_t i = 0; i < px.size(); i += 4) {
    seed = seed * 1103515245u + 12345u;
    if ((seed >> 16) % 3 == 0) px[i] = px[i + 1] = px[i + 2] = 0x20;
  }
  f.capture_time_us = t += 33'000;
  host.OnFrame(f);
  EXPECT_TRUE(host.work_pending());
  int resubmits = 0;
  while (host.work_pending() && resubmits < 200) {
    std::vector<uint8_t> last = host.last_frame();
    capture::CapturedFrame r{{last.data(), W, H, W * 4}, {}, t += 100'000};
    host.OnFrame(r);
    ++resubmits;
  }
  EXPECT_FALSE(host.work_pending()) << resubmits << " re-submits";
  EXPECT_GT(resubmits, 0);

  // A dropped picture's video tiles are owed too.
  px[(10 * W + 10) * 4] ^= 0x55;
  px[(100 * W + 200) * 4] ^= 0x55;
  encp->drop_next = true;
  f.capture_time_us = t += 33'000;
  host.OnFrame(f);
  if (host.stats().encoder_drops > 0) {
    EXPECT_TRUE(host.work_pending());
    std::vector<uint8_t> last = host.last_frame();
    capture::CapturedFrame r{{last.data(), W, H, W * 4}, {}, t += 100'000};
    for (int i = 0; i < 100 && host.work_pending(); ++i) {
      r.capture_time_us = t += 100'000;
      host.OnFrame(r);
    }
    EXPECT_FALSE(host.work_pending());
  }
}

// ---- text mode ------------------------------------------------------------

namespace {

// What the viewer shows, copied on every frame.
struct Shown {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<uint8_t> px;
  uint64_t last_id = 0;
  // Tiles that showed content and then turned into one plain colour again
  // (every tile of the test's screen has text, so that is a placeholder
  // coming back), counted over all frames.
  bool watch_placeholders = false;
  size_t placeholders_back = 0;
  std::string where;
  std::vector<uint8_t> had_content;
  void Attach(session::ViewerSession& viewer) {
    viewer.SetFrameHandler([this](const tile::ImageView& img, const std::vector<Rect>&, uint64_t id, uint64_t) {
      std::lock_guard<std::mutex> lock(mu);
      px.resize(static_cast<size_t>(img.width) * img.height * 4);
      for (int y = 0; y < img.height; ++y) {
        std::memcpy(px.data() + static_cast<size_t>(y) * img.width * 4,
                    img.data + static_cast<size_t>(y) * img.stride, static_cast<size_t>(img.width) * 4);
      }
      if (watch_placeholders) {
        const int cols = (img.width + 63) / 64, rows = (img.height + 63) / 64;
        had_content.resize(static_cast<size_t>(cols) * rows, 0);
        for (int ty = 0; ty < rows; ++ty) {
          for (int tx = 0; tx < cols; ++tx) {
            const uint8_t* first = &px[(static_cast<size_t>(ty) * 64 * img.width + tx * 64) * 4];
            bool plain = true;
            for (int y = ty * 64; y < std::min(img.height, ty * 64 + 64) && plain; ++y) {
              for (int x = tx * 64; x < std::min(img.width, tx * 64 + 64) && plain; ++x) {
                plain = std::memcmp(&px[(static_cast<size_t>(y) * img.width + x) * 4], first, 3) == 0;
              }
            }
            uint8_t& had = had_content[static_cast<size_t>(ty) * cols + tx];
            // (All black is the fake decoder's video picture: content on
            // its way, not a placeholder.)
            if (plain && had && (first[0] | first[1] | first[2]) != 0) {
              ++placeholders_back;
              where += " frame " + std::to_string(id) + " tile (" + std::to_string(tx) + "," + std::to_string(ty) + ")";
            }
            had = !plain;
          }
        }
      }
      last_id = id;
      cv.notify_all();
    });
  }
  // Tiles whose pixels differ from `want` once frame `id` has been shown.
  std::string Differences(const std::vector<uint8_t>& want, int w, int h, uint64_t id) {
    std::unique_lock<std::mutex> lock(mu);
    if (!cv.wait_for(lock, std::chrono::seconds(10), [&] { return last_id >= id; })) return " (frames missing)";
    std::string bad;
    for (int ty = 0; ty * 64 < h; ++ty) {
      for (int tx = 0; tx * 64 < w; ++tx) {
        size_t n = 0;
        for (int y = ty * 64; y < std::min(h, ty * 64 + 64); ++y) {
          for (int x = tx * 64; x < std::min(w, tx * 64 + 64); ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            if (std::memcmp(&want[i], &px[i], 3) != 0) ++n;
          }
        }
        if (n) bad += " (" + std::to_string(tx) + "," + std::to_string(ty) + "):" + std::to_string(n);
      }
    }
    return bad;
  }
  // Pixels that are neither `want` nor black (the fake decoder's video)
  // once frame `id` has been shown: content from an earlier screen.
  size_t Stale(const std::vector<uint8_t>& want, int w, int h, uint64_t id) {
    std::unique_lock<std::mutex> lock(mu);
    if (!cv.wait_for(lock, std::chrono::seconds(10), [&] { return last_id >= id; })) return SIZE_MAX;
    size_t n = 0;
    for (size_t i = 0; i < static_cast<size_t>(w) * h * 4; i += 4) {
      n += std::memcmp(&want[i], &px[i], 3) != 0 && (px[i] | px[i + 1] | px[i + 2]) != 0;
    }
    return n;
  }
};

// "Text": pixels of `colors` colours of one hue family, irregular enough
// that deflate finds little.
void FillText(std::vector<uint8_t>& px, int w, const Rect& r, uint32_t& seed, int colors) {
  for (int y = r.y; y < r.bottom(); ++y) {
    for (int x = r.x; x < r.right(); ++x) {
      seed = seed * 1103515245u + 12345u;
      const uint32_t c = (seed >> 16) % static_cast<uint32_t>(colors);
      uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = static_cast<uint8_t>(250 - c * 17);
      p[1] = static_cast<uint8_t>(250 - c * 16);
      p[2] = static_cast<uint8_t>(245 - c * 15);
      p[3] = 255;
    }
  }
}

}  // namespace

TEST(Session, TextModeKeepsTextWithinTheBitrateAndEndsUpExact) {
  // Text beyond the budget goes as video first, as without text mode (a
  // tile left as it was among new ones looks worse than a soft one), and
  // follows losslessly, within the bitrate. Twelve colours a tile, so the
  // reduced palette is exact.
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 640, H = 384, kFps = 30;
  constexpr int64_t kBitrate = 400'000;
  size_t pictures = 0;
  auto enc = std::make_unique<FakeEncoder>();
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .fps = kFps, .bitrate_bps = kBitrate});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());

  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  uint32_t seed = 1;
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});  // keyframe: a plain screen
  const uint64_t after_key = host.stats().lossless_bytes;
  constexpr int kFrames = 60;
  for (int f = 0; f < kFrames; ++f) {
    t += 1'000'000 / kFps;
    for (int ty = 0; ty < H / 64; ++ty) {
      for (int tx = 0; tx < W / 64; ++tx) {
        if ((tx + ty + f) % 3 == 0) FillText(px, W, {tx * 64, ty * 64, 64, 64}, seed, 12);
      }
    }
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  const double seconds = static_cast<double>(kFrames) / kFps;
  const double sent = static_cast<double>(host.stats().lossless_bytes - after_key);
  // The bitrate, what the bucket holds (300 ms), and one tile a frame.
  EXPECT_LE(sent, kBitrate / 8.0 * (seconds + 0.3) * 1.25) << sent << " bytes in " << seconds << " s";
  EXPECT_TRUE(host.work_pending());
  // Still: the 60 tiles (2 kB each, twice where they had a quick pass first)
  // take a few seconds.
  for (int f = 0; f < 20 * kFps && host.work_pending(); ++f) {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_FALSE(host.work_pending());
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(px, W, H, frames), "");
}

TEST(Session, TextModeContextTilesArriveExactAndSmaller) {
  // The same screenful of "text" with and without context tiles (the
  // viewer decodes both): what arrives is the same, in fewer bytes.
  constexpr int W = 512, H = 384, kFps = 30;
  uint64_t bytes[2] = {0, 0};
  for (int with = 0; with < 2; ++with) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                              {.text_mode = true, .context_tiles = with == 1, .fps = kFps, .bitrate_bps = 2'000'000});
    session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
    Shown shown;
    shown.Attach(viewer);
    viewer.Attach(viewer_end.get());
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    // Strokes on a background, with softer pixels along their edges.
    uint32_t seed = 9;
    auto rnd = [&](uint32_t n) { return ((seed = seed * 1103515245u + 12345u) >> 16) % n; };
    for (int k = 0; k < 2500; ++k) {
      const int x = 2 + static_cast<int>(rnd(W - 12)), y = 2 + static_cast<int>(rnd(H - 12));
      const int len = 2 + static_cast<int>(rnd(8));
      const bool across = rnd(2) == 0;
      for (int i = -1; i <= len; ++i) {
        for (int side = -1; side <= 1; ++side) {
          const int px_x = across ? x + i : x + side, px_y = across ? y + side : y + i;
          const bool edge = side != 0 || i < 0 || i == len;
          uint8_t* p = &px[(static_cast<size_t>(px_y) * W + px_x) * 4];
          const uint8_t v = edge ? static_cast<uint8_t>(std::min<int>(p[0], 120 + 20 * static_cast<int>(rnd(5)))) : 30;
          p[0] = p[1] = p[2] = v;
        }
      }
    }
    uint64_t t = 1'000'000;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    for (int f = 0; f < 30 * kFps && host.work_pending(); ++f) {
      t += 1'000'000 / kFps;
      host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    }
    EXPECT_FALSE(host.work_pending());
    bytes[with] = host.stats().lossless_bytes;
    const uint64_t frames = host.stats().frames_encoded;
    PipeStopper stop{host_end, viewer_end};
    EXPECT_EQ(shown.Differences(px, W, H, frames), "") << (with ? "context tiles" : "deflate");
  }
  EXPECT_LT(bytes[1] * 10, bytes[0] * 8) << bytes[1] << " bytes with context tiles, " << bytes[0] << " without";
}

TEST(Session, TextModeEndsUpExactAfterScrollingAndEditing) {
  // Scrolls (copies of what the viewer shows), cached tiles and partial
  // updates all assume the viewer has the previous frame, which in text
  // mode it may not (stale tiles). Whatever the order of events, a still
  // screen must end up exactly right.
  constexpr int W = 512, H = 448, kFps = 30;
  for (uint32_t run = 1; run <= 6; ++run) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    // Odd runs with context tiles, even ones with deflate.
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                              {.text_mode = true, .context_tiles = run % 2 == 1, .fps = kFps,
                               .bitrate_bps = 60'000 * run});
    session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
    Shown shown;
    shown.Attach(viewer);
    viewer.Attach(viewer_end.get());
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
    uint32_t seed = run * 7919;
    auto rnd = [&](uint32_t n) { return ((seed = seed * 1103515245u + 12345u) >> 16) % n; };
    // Lines of "text" 16 pixels high with gaps, as a page has.
    auto line = [&](int y) {
      uint32_t s = seed;
      FillText(px, W, {32, y, W - 64 - static_cast<int>(rnd(200)), 10}, s, 6);
      seed = s;
    };
    for (int y = 16; y + 16 <= H; y += 16) line(y);
    uint64_t t = 1'000'000;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    for (int f = 0; f < 150; ++f) {
      t += 1'000'000 / kFps;
      const uint32_t what = rnd(10);
      if (what < 5) {
        // Scroll up by one or more lines; new lines come in at the bottom.
        const int dy = 16 * (1 + static_cast<int>(rnd(4)));
        std::memmove(px.data(), px.data() + static_cast<size_t>(dy) * W * 4, static_cast<size_t>(H - dy) * W * 4);
        std::fill(px.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(H - dy) * W * 4), px.end(), 250);
        for (int y = H - dy; y + 16 <= H; y += 16) line(y);
      } else if (what < 8) {
        // Typing: a few characters somewhere.
        uint32_t s = seed;
        FillText(px, W, {static_cast<int>(rnd(W - 40)), 16 * static_cast<int>(rnd(H / 16)), 24, 10}, s, 6);
        seed = s;
      } else if (what == 8) {
        // A window appears: a block of other text.
        const Rect r{64 * static_cast<int>(rnd(4)), 64 * static_cast<int>(rnd(3)), 200, 180};
        uint32_t s = seed;
        FillText(px, W, r, s, 9);
        seed = s;
      }  // else: nothing changes
      host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    }
    for (int f = 0; f < 120 * kFps && host.work_pending(); ++f) {
      t += 1'000'000 / kFps;
      host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    }
    EXPECT_FALSE(host.work_pending()) << "run " << run;
    const uint64_t frames = host.stats().frames_encoded;
    PipeStopper stop{host_end, viewer_end};
    EXPECT_EQ(shown.Differences(px, W, H, frames), "") << "run " << run;
  }
}

TEST(Session, TextModeLeavesNoPlaceholderBehindWhenTilesChangeBeforeTheirTurn) {
  // After a keyframe the viewer shows text tiles as their background colour
  // until each one's turn comes. On a slow link that takes a while, and
  // meanwhile carets blink, a clock ticks, rows get highlighted: tiles
  // change in part, come back to what they were, scroll. None of that may
  // treat the placeholder as content the viewer has (blocks of plain colour
  // stayed on screen, marked as done).
  constexpr int W = 640, H = 512, kFps = 30;
  for (int variant = 0; variant < 4; ++variant) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                              {.text_mode = true, .context_tiles = variant % 2 == 1, .fps = kFps,
                               .bitrate_bps = 40'000});
    session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
    Shown shown;
    shown.watch_placeholders = true;
    shown.Attach(viewer);
    viewer.Attach(viewer_end.get());
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
    uint32_t seed = 77 + static_cast<uint32_t>(variant);
    for (int y = 8; y + 12 <= H; y += 16) FillText(px, W, {8, y, W - 16, 10}, seed, 6);
    const std::vector<uint8_t> page = px;
    auto set = [&](const Rect& r, bool on) {
      for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
          uint8_t* p = &px[(static_cast<size_t>(y) * W + x) * 4];
          if (on) {
            p[0] = p[1] = p[2] = 20;
          } else {
            std::memcpy(p, &page[(static_cast<size_t>(y) * W + x) * 4], 4);
          }
        }
      }
    };
    uint64_t t = 1'000'000;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    // At 40 kbps the page takes many seconds; all of this happens meanwhile.
    for (int f = 0; f < 240; ++f) {
      t += 1'000'000 / kFps;
      // Carets in tiles all over the screen, on for 15 frames, off for 15.
      if (f % 15 == 0) {
        const bool on = (f / 15) % 2 == 1;  // first at frame 15: the tiles have been still a while
        for (int k = 0; k < 6; ++k) set({40 + k * 97, 30 + k * 80, 2, 14}, on);
        // A highlighted row that moves down (variants 2 and 3: with a scroll).
        if (variant >= 2 && f % 60 == 0) {
          std::memmove(px.data(), px.data() + static_cast<size_t>(32) * W * 4, static_cast<size_t>(H - 32) * W * 4);
        }
      }
      host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    }
    for (int f = 0; f < 300 * kFps && host.work_pending(); ++f) {
      t += 1'000'000 / kFps;
      host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    }
    EXPECT_FALSE(host.work_pending()) << "variant " << variant;
    const uint64_t frames = host.stats().frames_encoded;
    PipeStopper stop{host_end, viewer_end};
    EXPECT_EQ(shown.Differences(px, W, H, frames), "") << "variant " << variant;
    EXPECT_EQ(shown.placeholders_back, 0u) << "variant " << variant << ":" << shown.where;
  }
}

TEST(Session, TextModeSendsTheWholeScreenAtOnceWhenThePathTakesIt) {
  // Saving traffic is not sending slowly: at a bitrate that covers a
  // screenful of text in half a second, the keyframe carries all of it. No
  // placeholders, nothing owed afterwards. A window dragged across the
  // screen right away arrives by copies; the text it uncovers beside itself
  // goes to the encoder while it moves (nothing of a moving tile is sent
  // losslessly) and is exact once the window stops, with no placeholder at
  // any time.
  constexpr int W = 640, H = 512, kFps = 30;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  size_t pictures = 0;
  auto enc = std::make_unique<FakeEncoder>();
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 4'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.watch_placeholders = true;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  uint32_t seed = 3;
  for (int y = 8; y + 12 <= H; y += 16) FillText(px, W, {8, y, W - 16, 10}, seed, 6);
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  EXPECT_FALSE(host.work_pending()) << "text was left for later";
  EXPECT_EQ(shown.Differences(px, W, H, 1), "");
  const std::vector<uint8_t> page = px;
  for (int f = 1; f <= 40; ++f) {
    t += 1'000'000 / kFps;
    px = page;
    // A block of the page ("a window") moving 5 pixels a frame.
    for (int y = 0; y < 160; ++y) {
      std::memcpy(&px[(static_cast<size_t>(100 + f * 3 + y) * W + 40 + f * 5) * 4],
                  &page[(static_cast<size_t>(200 + y) * W + 300) * 4], 200 * 4);
    }
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_GT(host.stats().moved_tiles, 0u);
  // It stops: the Host's idle re-submits, 100 ms apart.
  for (int f = 0; f < 20 && host.work_pending(); ++f) {
    t += 100'000;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_FALSE(host.work_pending());
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(px, W, H, frames), "");
  EXPECT_EQ(shown.placeholders_back, 0u) << shown.where;
}

TEST(Session, TextModeKeepsUpWithTextThatChangesEverywhereAndEndsUpExact) {
  // Smooth scrolling re-renders the text at every offset: no tile matches a
  // copy, every tile changes in every frame. Sent losslessly that is far
  // too much, and sent twice a second rows of older text stood on screen.
  // While the video bucket holds its burst the tiles go through the video
  // encoder, a picture a frame; once the page stops, the text is exact.
  constexpr int W = 640, H = 384, kFps = 30;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  size_t pictures = 0;
  auto enc = std::make_unique<FakeEncoder>();
  enc->pad = 3000;
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 4'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  uint32_t seed = 11;
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  constexpr int kMoving = 75;  // 2.5 s
  for (int f = 0; f < kMoving; ++f) {
    t += 1'000'000 / kFps;
    FillText(px, W, {0, 0, W, H}, seed, 6);  // all of it, new every frame
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  // After the first half second (until then it is not known to be an
  // animation), a picture for nearly every frame.
  EXPECT_GE(pictures, static_cast<size_t>(kMoving - kFps / 2 - 10)) << pictures << " pictures in " << kMoving << " frames";
  for (int f = 0; f < 60 * kFps && host.work_pending(); ++f) {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_FALSE(host.work_pending());
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(px, W, H, frames), "");
}

TEST(Session, TextModeCodesMotionAsWithoutIt) {
  // A photo-like area that changes every frame, 20 kB pictures on a 20 Mbps
  // path, with the video following the bandwidth (text_video_bps 0; the
  // default fixed rate is TextModeCodesVideoAtAFixedBitrateWhateverThe
  // Bandwidth): a picture every frame, as without text mode. What it leaves is
  // not refined or polished: the tiles that kept changing went to the encoder
  // without a look at their cells, so once they have been still for
  // kRefreshDelay (6) frames they have their turn (split by cells, where there
  // were text), all four in the same frame (they stopped together and the path
  // takes them at once): one picture, then nothing.
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 320, H = 192, kFps = 30;
  size_t pictures = 0;
  int64_t bitrate = 0;
  auto enc = std::make_unique<FakeEncoder>();
  enc->pad = 20'000;
  enc->pictures = &pictures;
  enc->bitrate = &bitrate;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .text_video_bps = 0, .fps = kFps, .bitrate_bps = 20'000'000});
  host.SetBitrate(20'000'000);
  EXPECT_EQ(bitrate, 20'000'000);
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  uint32_t seed = 5;
  constexpr int kFrames = 3 * kFps;
  const size_t first = pictures;
  for (int f = 0; f < kFrames; ++f) {
    t += 1'000'000 / kFps;
    for (int y = 0; y < 128; ++y) {
      for (int x = 0; x < 128; ++x) {
        seed = seed * 1103515245u + 12345u;
        std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);  // noise: no palette
      }
    }
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_EQ(pictures - first, static_cast<size_t>(kFrames));
  const size_t before = pictures;
  // Something is owed (a screen capture that sends no frames while the
  // screen is still relies on this to have the last one submitted again).
  EXPECT_TRUE(host.work_pending());
  auto still = [&] {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  };
  for (int f = 0; f < 10; ++f) still();
  EXPECT_EQ(pictures, before + 1);
  EXPECT_FALSE(host.work_pending());
  for (int f = 0; f < 10 * kFps; ++f) still();
  EXPECT_EQ(pictures, before + 1);
  EXPECT_FALSE(host.work_pending());
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, LeavingTextModeRefreshesTheWholePicture) {
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 128, H = 128;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, {.text_mode = true});
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  host.OnFrame({{px.data(), W, H, W * 4}, {}, 1'000'000});
  EXPECT_FALSE(host.keyframe_pending());
  host.SetTextMode(true);  // no change
  EXPECT_FALSE(host.keyframe_pending());
  host.SetTextMode(false);
  EXPECT_FALSE(host.text_mode());
  EXPECT_TRUE(host.keyframe_pending());
  host.OnFrame({{px.data(), W, H, W * 4}, {}, 1'033'000});
  host.SetTextMode(true);  // reduced colours need no refresh
  EXPECT_FALSE(host.keyframe_pending());
  PipeStopper stop{host_end, viewer_end};
}

// ---- what a copy and the encoder's picture may bring into a tile -----------

namespace {

void FillNoise(std::vector<uint8_t>& px, int w, const Rect& r, uint32_t& seed) {
  for (int y = r.y; y < r.bottom(); ++y) {
    for (int x = r.x; x < r.right(); ++x) {
      seed = seed * 1103515245u + 12345u;
      uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
      std::memcpy(p, &seed, 3);  // no palette: video
      p[3] = 255;
    }
  }
}

}  // namespace

TEST(Session, AScrollDoesNotCopyVideoQualityIntoATileThatDidNotChange) {
  // A page of photo-like content (video quality at the viewer; the fake
  // decoder shows it black) with a blank block in it, scrolled by 7 pixels.
  // The blank tile looks the same before and after, and matches the scroll
  // too: made part of the move, its last 7 rows were copied from the tile
  // below, as the viewer has it, and stayed like that, since the tile had
  // not changed and counted as exact.
  for (const bool text : {false, true}) {
    constexpr int W = 512, H = 384, kFps = 30;
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                              {.text_mode = text, .fps = kFps, .bitrate_bps = 20'000'000});
    session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
    Shown shown;
    shown.Attach(viewer);
    viewer.Attach(viewer_end.get());
    std::vector<uint8_t> page(static_cast<size_t>(W) * (H + 7) * 4);
    uint32_t seed = 3;
    FillNoise(page, W, {0, 0, W, H + 7}, seed);
    // Blank: the tile at (2,2) and the 7 rows that scroll into it.
    for (int y = 128; y < 192 + 7; ++y) {
      for (int x = 128; x < 192; ++x) {
        const uint8_t white[4] = {255, 255, 255, 255};
        std::memcpy(&page[(static_cast<size_t>(y) * W + x) * 4], white, 4);
      }
    }
    uint64_t t = 1'000'000;
    auto settle = [&](const uint8_t* px) {
      for (int f = 0; f < 60 * kFps && (f < 10 || host.work_pending()); ++f) {
        t += 1'000'000 / kFps;
        host.OnFrame({{px, W, H, W * 4}, {}, t});
      }
    };
    host.OnFrame({{page.data(), W, H, W * 4}, {}, t});
    settle(page.data());
    const uint8_t* scrolled = page.data() + static_cast<size_t>(7) * W * 4;
    t += 1'000'000 / kFps;
    host.OnFrame({{scrolled, W, H, W * 4}, {}, t});
    EXPECT_GT(host.stats().moved_tiles, 0u);
    settle(scrolled);
    const uint64_t frames = host.stats().frames_encoded;
    PipeStopper stop{host_end, viewer_end};
    const std::vector<uint8_t> want(scrolled, scrolled + static_cast<size_t>(W) * H * 4);
    const std::string bad = shown.Differences(want, W, H, frames);
    EXPECT_EQ(bad.find(" (2,2):"), std::string::npos) << "text mode " << text << ":" << bad;
  }
}

TEST(Session, TheEncoderSeesTheScreenJustOutsideWhatTheViewerTakesFromAPicture) {
  // Text on the left (lossless: one plain colour in the encoder's picture),
  // a photo on the right. When the photo changes, the two columns of text
  // pixels next to it are the screen's in the encoder's input, so that the
  // photo's outermost pixels get their colour from what is really beside
  // them; further away the text stays flattened.
  constexpr int W = 256, H = 128, kFps = 30;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  std::vector<uint8_t> input;
  auto enc = std::make_unique<FakeEncoder>();
  enc->input = &input;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .fps = kFps, .bitrate_bps = 20'000'000});
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 255);
  uint32_t seed = 9;
  FillText(px, W, {0, 0, 128, H}, seed, 3);
  FillNoise(px, W, {128, 0, 128, H}, seed);
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  for (int f = 0; f < 60 * kFps && host.work_pending(); ++f) {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  FillNoise(px, W, {128, 0, 64, 64}, seed);  // the photo's top left tile
  t += 1'000'000 / kFps;
  input.clear();
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  ASSERT_EQ(input.size(), px.size());
  size_t beside = 0, further = 0;
  for (int y = 0; y < 64; ++y) {
    for (int x = 120; x < 128; ++x) {
      const size_t i = (static_cast<size_t>(y) * W + x) * 4;
      (x >= 126 ? beside : further) += std::memcmp(&input[i], &px[i], 3) != 0;
    }
  }
  EXPECT_EQ(beside, 0u);
  EXPECT_GT(further, 64u);  // still one colour there
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, TextModeGivesTheEncoderTheScreenNextToAPhotoInTheKeyframeToo) {
  // As above, in the keyframe: text mode codes the photo once, so the
  // keyframe's picture is where its outermost pixels get their colour for
  // good. They took on some of the flattened text's one colour (rdaccel
  // 3.4.0 and before: SurroundVideoRects skips keyframes).
  constexpr int W = 256, H = 128, kFps = 30;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  std::vector<uint8_t> input;
  auto enc = std::make_unique<FakeEncoder>();
  enc->input = &input;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .fps = kFps, .bitrate_bps = 20'000'000});
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 255);
  uint32_t seed = 9;
  FillText(px, W, {0, 0, 128, H}, seed, 3);
  FillNoise(px, W, {128, 0, 128, H}, seed);
  host.OnFrame({{px.data(), W, H, W * 4}, {}, 1'000'000});
  ASSERT_EQ(input.size(), px.size());
  EXPECT_GT(host.stats().lossless_tiles, 0u);
  size_t beside = 0, further = 0;
  for (int y = 0; y < H; ++y) {
    for (int x = 120; x < 128; ++x) {
      const size_t i = (static_cast<size_t>(y) * W + x) * 4;
      (x >= 126 ? beside : further) += std::memcmp(&input[i], &px[i], 3) != 0;
    }
  }
  EXPECT_EQ(beside, 0u);
  EXPECT_GT(further, 128u);  // still one colour there
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, OwedTextGoesOutAFewTilesAFrameOnASlowPath) {
  // A screenful of dense text that went as video while it moved, on a
  // 0.4 Mbps path where frames come 200 ms apart (the transport skips the
  // ones in between). Each frame may bring a tenth of a second's worth of
  // the text that is owed, counted at what the tiles really come to: a
  // frame is on its way for as long as its bytes take. (They were picked by
  // the average cost of a tile and by up to six frame intervals: 8 kB and
  // more in a frame, 15 with what the bucket held.)
  constexpr int W = 640, H = 384, kFps = 30;
  constexpr int64_t kBitrate = 400'000;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = kBitrate});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  uint32_t seed = 21;
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  for (int f = 0; f < 30; ++f) {  // motion: all of it new in every frame
    t += 1'000'000 / kFps;
    FillText(px, W, {0, 0, W, H}, seed, 6);
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  uint64_t before = host.stats().lossless_bytes;
  uint64_t most = 0;
  int frames = 0;
  for (; frames < 600 && host.work_pending(); ++frames) {
    t += 200'000;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
    const uint64_t now = host.stats().lossless_bytes;
    most = std::max(most, now - before);
    before = now;
  }
  EXPECT_FALSE(host.work_pending());
  // A tenth of a second is 5 kB; the last tile of a frame may go over.
  EXPECT_LE(most, 7000u) << "in " << frames << " frames";
  const uint64_t encoded = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(px, W, H, encoded), "");
}

namespace {

// A page of text lines with a tile-aligned photo in it (tiles (5..6, 2..3)),
// taller than the screen so that it can scroll.
std::vector<uint8_t> PageWithAPhoto(int w, int page_h) {
  std::vector<uint8_t> page(static_cast<size_t>(w) * page_h * 4, 250);
  uint32_t seed = 11;
  for (int y = 4; y + 12 <= page_h; y += 16) FillText(page, w, {8, y, w - 16, 10}, seed, 6);
  FillNoise(page, w, {320, 128, 128, 128}, seed);
  return page;
}

}  // namespace

TEST(Session, TextModeSendsTheRowsAScrollUncoversAtTheQuickPass) {
  // A page of text scrolling a line a frame: copies bring what was there,
  // and the line each frame uncovers is new. Up to 3.5.2 that line went out
  // exactly, and tiles still scrolling were sent again on their owed turn;
  // 3.6.0 and 3.6.1 sent it as video, where at data saver's fixed rate the
  // encoder took most of it from what its last picture had there (the page
  // a few rows off). Now it goes losslessly at the quick pass's 4 colours,
  // with no picture, and the tiles that hold it are sent exactly once they
  // have rested: with the first re-submit of the still screen, 100 ms after
  // the last change.
  constexpr int W = 512, H = 448, kFps = 30, kStep = 16, kSteps = 20;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  size_t pictures = 0;
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> page(static_cast<size_t>(W) * (H + kStep * kSteps) * 4, 250);
  uint32_t seed = 23;
  for (int y = 4; y + 12 <= H + kStep * kSteps; y += 16) FillText(page, W, {8, y, W - 16, 10}, seed, 6);
  uint64_t t = 1'000'000;
  auto show = [&](int offset, uint64_t dt) {
    t += dt;
    host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
  };
  show(0, 0);
  EXPECT_FALSE(host.work_pending());
  const Rect new_line{8, H - kStep, W - 16, kStep};  // what each step uncovers
  EXPECT_EQ(host.ShownQuality(new_line), 0);
  // The first step, after half a second of a still screen, is not yet known
  // to be motion: exact, as any change.
  show(kStep, 500'000);
  EXPECT_EQ(host.ShownQuality(new_line), 0);
  const auto first = host.stats();
  const size_t pictures_first = pictures;
  for (int i = 2; i <= kSteps; ++i) {
    const auto before = host.stats();
    show(i * kStep, 1'000'000 / kFps);
    EXPECT_EQ(host.ShownQuality(new_line), 2) << "step " << i;  // not exact yet
    EXPECT_GT(host.stats().lossless_tiles, before.lossless_tiles) << "step " << i;
  }
  const auto moved = host.stats();
  EXPECT_GT(moved.moved_tiles, first.moved_tiles);
  EXPECT_EQ(pictures, pictures_first);                          // no picture
  EXPECT_EQ(moved.progressive_tiles, first.progressive_tiles);  // and no turn of an owed tile
  EXPECT_TRUE(host.work_pending());
  // It stops. One re-submit, and the text is exact.
  show(kStep * kSteps, 100'000);
  EXPECT_EQ(host.ShownQuality({0, 0, W, H}), 0);
  EXPECT_FALSE(host.work_pending());
  EXPECT_GT(host.stats().progressive_tiles, moved.progressive_tiles);
  EXPECT_EQ(pictures, pictures_first);
  std::vector<uint8_t> want(page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps) * W * 4),
                            page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps + H) * W * 4));
  for (size_t i = 3; i < want.size(); i += 4) want[i] = 255;
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(want, W, H, frames), "");
}

TEST(Session, TextModeSendsNarrowPiecesOfTheRowsAScrollUncoversLikeTheRest) {
  // Short words with gaps between them, moving by more than 16 pixels a
  // frame, as a trackpad scrolls a page: the gaps match anything, so what is
  // left to code of the rows a step uncovers are pieces taller than wide. Up
  // to 3.8 those went as video, and the smeared words went up the page with
  // the copies until it stood still.
  constexpr int W = 512, H = 448, kFps = 60, kStep = 24, kSteps = 20;
  for (const int direction : {1, -1}) {
    SCOPED_TRACE(direction > 0 ? "down the page" : "back up");
    FakeEncoder* enc = new FakeEncoder();
    size_t pictures = 0;
    enc->pictures = &pictures;
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    session::HostSession host(host_end.get(), std::unique_ptr<FakeEncoder>(enc), W, H,
                              {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
    std::vector<uint8_t> page(static_cast<size_t>(W) * (H + kStep * kSteps) * 4, 250);
    uint32_t seed = 23;
    for (int y = 4; y + 12 <= H + kStep * kSteps; y += 13) {
      for (int x = 8; x + 12 <= W; x += 40) FillText(page, W, {x, y, 12, 10}, seed, 6);
    }
    uint64_t t = 1'000'000;
    auto show = [&](int step, uint64_t dt) {
      t += dt;
      const int offset = (direction > 0 ? step : kSteps - step) * kStep;
      host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
    };
    show(0, 0);
    show(1, 500'000);
    const size_t before = pictures;
    for (int i = 2; i <= kSteps; ++i) show(i, 1'000'000 / kFps);
    EXPECT_EQ(pictures, before);
    EXPECT_GT(host.stats().moved_tiles, 0u);
    show(kSteps, 100'000);
    EXPECT_EQ(host.ShownQuality({0, 0, W, H}), 0);  // at rest: exact
    EXPECT_EQ(pictures, before);
    PipeStopper stop{host_end, viewer_end};
  }
}

TEST(Session, TextModeSendsTheTilesAFastScrollUncoversAtTheQuickPass) {
  // A page of text scrolling two and a half tiles a frame: what each frame
  // uncovers is whole tiles, which no copy touches. Up to 3.6.3 only the
  // rows left over in a tile that moved went at the quick pass; whole tiles
  // went to the encoder, 60 of them a frame in a real fast scroll, which at
  // data saver's fixed rate came out as blocks (and dropped pictures) that
  // the next copies carried along. They go like the rows: losslessly at the
  // quick pass's colours, with no picture, exact once the page has rested.
  constexpr int W = 512, H = 448, kFps = 30, kStep = 160, kSteps = 12;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  size_t pictures = 0;
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> page(static_cast<size_t>(W) * (H + kStep * kSteps) * 4, 250);
  uint32_t seed = 29;
  for (int y = 4; y + 12 <= H + kStep * kSteps; y += 16) FillText(page, W, {8, y, W - 16, 10}, seed, 6);
  uint64_t t = 1'000'000;
  auto show = [&](int offset, uint64_t dt) {
    t += dt;
    host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
  };
  show(0, 0);
  show(kStep, 500'000);  // not yet known to be motion: exact
  const auto first = host.stats();
  const size_t pictures_first = pictures;
  const Rect uncovered{0, H - 128, W, 128};  // the two rows of tiles no copy reaches
  for (int i = 2; i <= kSteps; ++i) {
    show(i * kStep, 1'000'000 / kFps);
    EXPECT_EQ(host.ShownQuality(uncovered), 2) << "step " << i;  // not exact yet
  }
  EXPECT_GT(host.stats().moved_tiles, first.moved_tiles);
  EXPECT_EQ(pictures, pictures_first);  // nothing went to the encoder
  EXPECT_TRUE(host.work_pending());
  show(kStep * kSteps, 100'000);  // it stops: exact
  EXPECT_EQ(host.ShownQuality({0, 0, W, H}), 0);
  EXPECT_EQ(pictures, pictures_first);
  std::vector<uint8_t> want(page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps) * W * 4),
                            page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps + H) * W * 4));
  for (size_t i = 3; i < want.size(); i += 4) want[i] = 255;
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(want, W, H, frames), "");
}

TEST(Session, TextModeDoesNotCarryRowsOfADroppedPictureAlongAScroll) {
  // While a page scrolls, the rows each step uncovers come only in that
  // frame's picture, and copies carry them on after. When the encoder drops
  // that picture (VideoToolbox does at low rates: at 500 kbps most of a real
  // scroll's pictures), the viewer still has what was there before, and the
  // next copies carried it up the page; owed, it waited until the scroll
  // stopped. A tile a move fills from such a tile goes whole with the next
  // picture: nothing from an earlier position of the page is shown.
  constexpr int W = 192, H = 240, kFps = 30, kStep = 40, kSteps = 8;  // (the fake codec's pictures are under 256)
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  FakeEncoder* raw = enc.get();
  // (Without the quick pass, as for rows it refuses, a picture in a page:
  // with it nothing of this page reaches the encoder.)
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .text_motion_coarse = 0, .context_tiles = true, .fps = kFps,
                             .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> page(static_cast<size_t>(W) * (H + kStep * kSteps) * 4, 250);
  uint32_t seed = 41;
  for (int y = 4; y + 12 <= H + kStep * kSteps; y += 16) FillText(page, W, {8, y, W - 16, 10}, seed, 6);
  for (size_t i = 3; i < page.size(); i += 4) page[i] = 255;
  uint64_t t = 1'000'000;
  auto show = [&](int offset, uint64_t dt) {
    t += dt;
    host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
  };
  auto want = [&](int offset) {
    return std::vector<uint8_t>(page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(offset) * W * 4),
                                page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(offset + H) * W * 4));
  };
  show(0, 0);
  for (int i = 1; i <= kSteps; ++i) {
    // The first step is exact (not yet motion); the rows the second
    // uncovers never arrive, and the viewer still has the first's there.
    if (i == 2) raw->drop_next = true;
    show(i * kStep, i == 1 ? 500'000 : 1'000'000 / kFps);
    if (i > 2) EXPECT_EQ(shown.Stale(want(i * kStep), W, H, host.stats().frames_encoded), 0u) << "step " << i;
  }
  EXPECT_EQ(host.stats().encoder_drops, 1u);
  EXPECT_GT(host.stats().moved_tiles, 0u);  // the scroll went by copies
  show(kStep * kSteps, 100'000);  // it stops: exact
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(want(kStep * kSteps), W, H, frames), "");
}

TEST(Session, TextModeSendsAgainOnlyWhatADroppedPictureLeftBehind) {
  // A page of text with a photo in it scrolls. The photo's rows go as video,
  // and the encoder drops one of those pictures. The whole page moves by one
  // copy, and that copy also takes from the photo's tiles: up to 3.8 every
  // tile it filled was then coded again, all of the page's text as video,
  // which went up the page smeared until the scroll stopped. Only what comes
  // out of the photo's tiles is sent again: two tiles of the 56.
  constexpr int W = 512, H = 448, kFps = 60, kStep = 24, kSteps = 24;
  for (const int direction : {1, -1}) {
    SCOPED_TRACE(direction > 0 ? "down the page" : "back up");
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    FakeEncoder* enc = new FakeEncoder();
    int most = 0;  // rects coded in one frame
    session::HostOptions options{.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000};
    options.trace = [&](const session::FrameTrace& trace) { most = std::max(most, trace.video_rects + trace.lossless_rects); };
    session::HostSession host(host_end.get(), std::unique_ptr<FakeEncoder>(enc), W, H, options);
    session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
    Shown shown;
    shown.Attach(viewer);
    viewer.Attach(viewer_end.get());
    constexpr int kPageH = H + kStep * kSteps;
    std::vector<uint8_t> page(static_cast<size_t>(W) * kPageH * 4, 250);
    uint32_t seed = 29;
    for (int y = 4; y + 12 <= kPageH; y += 16) FillText(page, W, {8, y, W - 16, 10}, seed, 6);
    FillNoise(page, W, {192, 64, 64, kPageH - 128}, seed);  // the photo: a column, so every step uncovers some of it
    for (size_t i = 3; i < page.size(); i += 4) page[i] = 255;
    uint64_t t = 1'000'000;
    auto show = [&](int step, uint64_t dt) {
      t += dt;
      const int offset = (direction > 0 ? step : kSteps - step) * kStep;
      host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
    };
    show(0, 0);
    for (int k = 0; k < 20 && host.work_pending(); ++k) show(0, 100'000);
    most = 0;
    for (int i = 1; i <= 8; ++i) show(i, 1'000'000 / kFps);
    constexpr int kFew = 28;  // the rows a step uncovers, over one or two rows of tiles; all of the page is 56
    EXPECT_GT(most, 0);
    EXPECT_LT(most, kFew);
    enc->drop_next = true;
    show(9, 1'000'000 / kFps);
    ASSERT_EQ(host.stats().encoder_drops, 1u);
    most = 0;
    for (int i = 10; i <= kSteps; ++i) {
      show(i, 1'000'000 / kFps);
      EXPECT_LT(most, kFew) << "step " << i;
      most = 0;
    }
    EXPECT_GT(host.stats().moved_tiles, 0u);
    for (int k = 0; k < 20 && host.work_pending(); ++k) show(kSteps, 100'000);
    EXPECT_FALSE(host.work_pending());
    EXPECT_EQ(host.ShownQuality({0, 0, 192, H}), 0);  // the text is exact at rest
    const size_t offset = static_cast<size_t>((direction > 0 ? kSteps : 0) * kStep) * W * 4;
    const std::vector<uint8_t> want(page.begin() + static_cast<ptrdiff_t>(offset),
                                    page.begin() + static_cast<ptrdiff_t>(offset + static_cast<size_t>(W) * H * 4));
    const uint64_t frames = host.stats().frames_encoded;
    PipeStopper stop{host_end, viewer_end};
    EXPECT_EQ(shown.Stale(want, W, H, frames), 0u);  // nothing from an earlier position
  }
}

TEST(Session, TextModeSendsWhatMovedOnlyOnceItHasRested) {
  // Text that renders again in every frame (no copies) goes to the encoder
  // and is owed. Its turn waits until the tile has stood for 100 ms: frames
  // that come sooner (something else on the screen changes, here a caret a
  // long way off) used to bring it at once, and while a page scrolls that
  // is text paid for and replaced a frame later (a third of the lossless
  // bytes of a real scroll at 8 Mbps). The caret itself is exact in every
  // frame: it is not part of the motion.
  constexpr int W = 640, H = 384, kFps = 30;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  uint32_t seed = 31;
  uint64_t t = 1'000'000;
  auto frame = [&](uint64_t dt) {
    t += dt;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  };
  frame(0);
  const Rect pane{0, 0, 384, 256};      // 6 x 4 tiles of text
  const Rect caret{600, 340, 2, 14};    // in the last tile
  for (int f = 0; f < 10; ++f) {
    FillText(px, W, pane, seed, 6);
    frame(1'000'000 / kFps);
  }
  EXPECT_EQ(host.ShownQuality(pane), 2);
  const auto moved = host.stats();
  // The pane stands; the caret blinks 33 and 66 ms later.
  for (int f = 0; f < 2; ++f) {
    for (int y = caret.y; y < caret.bottom(); ++y) {
      for (int x = caret.x; x < caret.right(); ++x) std::memset(&px[(static_cast<size_t>(y) * W + x) * 4], f == 0 ? 20 : 250, 3);
    }
    frame(1'000'000 / kFps);
    EXPECT_EQ(host.ShownQuality(Rect{576, 320, 64, 64}), 0) << "caret frame " << f;
    EXPECT_EQ(host.stats().progressive_tiles, moved.progressive_tiles) << "caret frame " << f;
    EXPECT_EQ(host.ShownQuality(pane), 2) << "caret frame " << f;
  }
  EXPECT_TRUE(host.work_pending());
  // 100 ms after the pane's last change.
  frame(34'000);
  EXPECT_EQ(host.stats().progressive_tiles, moved.progressive_tiles + 24);
  EXPECT_EQ(host.ShownQuality(pane), 0);
  EXPECT_FALSE(host.work_pending());
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(px, W, H, frames), "");
}

TEST(Session, TextModeCodesVideoAtAFixedBitrateWhateverTheBandwidth) {
  // Data saver: the encoder gets text_video_bps (1 Mbps) however fast the
  // path, and less only when the bandwidth is lower. Normal mode, and text
  // mode with 0, follow the bandwidth; switching modes switches the rate.
  constexpr int W = 256, H = 256;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  int64_t bitrate = 0;
  auto enc = std::make_unique<FakeEncoder>();
  enc->bitrate = &bitrate;
  session::HostSession host(host_end.get(), std::move(enc), W, H, {.text_mode = true, .bitrate_bps = 20'000'000});
  EXPECT_EQ(bitrate, 1'000'000);
  host.SetBitrate(8'000'000);
  EXPECT_EQ(bitrate, 1'000'000);
  host.SetBitrate(300'000);
  EXPECT_EQ(bitrate, 300'000);  // the estimate still caps it
  host.SetBitrate(8'000'000);
  host.SetTextMode(false);
  EXPECT_EQ(bitrate, 8'000'000);
  host.SetTextMode(true);
  EXPECT_EQ(bitrate, 1'000'000);
  PipeStopper stop{host_end, viewer_end};

  auto [host_end2, viewer_end2] = transport::MakeLocalPipe();
  int64_t bitrate2 = 0;
  auto enc2 = std::make_unique<FakeEncoder>();
  enc2->bitrate = &bitrate2;
  session::HostSession follows(host_end2.get(), std::move(enc2), W, H,
                               {.text_mode = true, .text_video_bps = 0, .bitrate_bps = 20'000'000});
  EXPECT_EQ(bitrate2, 20'000'000);
  PipeStopper stop2{host_end2, viewer_end2};
}

TEST(Session, TextModeGivesTheVideoOfARetinaDesktopMoreBitrate) {
  // text_video_bps is for a 1408 x 880 desktop. The same desktop at 2x has
  // four times the pixels: with as many bits the encoder dropped pictures
  // while a page scrolled, and blocks of an earlier scroll position stood in
  // it. More by the power 0.75 of the pixels, at most half the bandwidth, and
  // never less than a 1x desktop gets there.
  auto rate_of = [](int w, int h, int64_t bandwidth) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    int64_t bitrate = 0;
    auto enc = std::make_unique<FakeEncoder>();
    enc->bitrate = &bitrate;
    session::HostSession host(host_end.get(), std::move(enc), w, h, {.text_mode = true, .bitrate_bps = bandwidth});
    PipeStopper stop{host_end, viewer_end};
    return static_cast<double>(bitrate) / 1e6;
  };
  EXPECT_EQ(rate_of(1408, 880, 8'000'000), 1.0);
  EXPECT_EQ(rate_of(1218, 728, 8'000'000), 1.0);  // a smaller one needs as much
  EXPECT_NEAR(rate_of(2816, 1760, 20'000'000), 2.83, 0.01);
  EXPECT_NEAR(rate_of(2816, 1760, 8'000'000), 2.83, 0.01);
  EXPECT_EQ(rate_of(2816, 1760, 4'000'000), 2.0);  // text has the other half
  EXPECT_EQ(rate_of(2816, 1760, 1'500'000), 1.0);
  EXPECT_EQ(rate_of(2816, 1760, 300'000), 0.3);
}

TEST(Session, TextModeGivesAVideoAreaTheWholeVideoBitrate) {
  // Data saver: an area's encoder gets text_video_bps like the full-screen
  // one, not its share by size (here 6 of 20 tiles: 0.6 of the bitrate
  // without text mode). At a quarter of 1 Mbps the area a real scroll opens
  // over a toolbar dropped pictures and showed the page a few rows off.
  for (const bool text : {false, true}) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    constexpr int W = 320, H = 256;
    session::HostOptions opts;
    opts.text_mode = text;
    opts.refine_frames = 0;
    opts.bitrate_bps = 20'000'000;
    int64_t at_open = 0, now = 0;
    opts.region_encoder_factory = [&](const codec::EncoderConfig& c, std::string*) {
      at_open = c.bitrate_bps;
      auto e = std::make_unique<FakeEncoder>();
      e->bitrate = &now;
      return e;
    };
    opts.region_params.window = 4;
    opts.region_params.min_busy = 2;
    opts.region_params.confirm = 1;
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
    uint64_t t = 1'000'000;
    ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    uint32_t seed = 1;
    for (int i = 0; i < 10; ++i) {
      for (int y = 64; y < 192; ++y) {
        for (int x = 64; x < 256; ++x) {
          seed = seed * 1664525u + 1013904223u;
          std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);
        }
      }
      t += 16'667;
      ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    }
    ASSERT_EQ(host.stats().regions_opened, 1u) << "text " << text;
    EXPECT_EQ(at_open, text ? 1'000'000 : 12'000'000);
    host.SetBitrate(300'000);  // the estimate still caps it
    EXPECT_EQ(now, text ? 300'000 : 180'000);
    host.SetBitrate(8'000'000);
    EXPECT_EQ(now, text ? 1'000'000 : 4'800'000);
    PipeStopper stop{host_end, viewer_end};
  }
}

TEST(Session, TextModeGivesALargeVideoAreaMoreBitrate) {
  // ... by the area's own pixels, as it is a picture of its own: a film in a
  // small window of a Retina desktop costs what it costs on any other.
  for (const bool large : {false, true}) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    constexpr int W = 2816, H = 1760;
    session::HostOptions opts;
    opts.text_mode = true;
    opts.bitrate_bps = 20'000'000;
    int64_t at_open = 0;
    int32_t pixels = 0;
    opts.region_encoder_factory = [&](const codec::EncoderConfig& c, std::string*) {
      at_open = c.bitrate_bps;
      pixels = c.width * c.height;
      return std::make_unique<FakeEncoder>();
    };
    opts.region_params.window = 4;
    opts.region_params.min_busy = 2;
    opts.region_params.confirm = 1;
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
    uint64_t t = 1'000'000;
    ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    const int w = large ? 2560 : 640, h = large ? 1536 : 384;
    uint32_t seed = 1;
    for (int i = 0; i < 6; ++i) {
      for (int y = 64; y < 64 + h; ++y) {
        for (int x = 64; x < 64 + w; ++x) {
          seed = seed * 1664525u + 1013904223u;
          std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);
        }
      }
      t += 16'667;
      ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    }
    ASSERT_EQ(host.stats().regions_opened, 1u) << "large " << large;
    const double more = large ? std::pow(pixels / (1408.0 * 880), 0.75) : 1;
    EXPECT_NEAR(static_cast<double>(at_open) / 1e6, more, 0.01) << pixels;
    if (large) EXPECT_GT(more, 2);
    PipeStopper stop{host_end, viewer_end};
  }
}

TEST(Session, TextModeCopiesNothingOutOfAVideoArea) {
  // A film (or a translucent toolbar over a scrolling page) has an area of
  // its own, in whole tiles, so the area also holds the top rows of the
  // page under it. Scrolling down, each row of the page first shows in the
  // area and then leaves it; a copy would take it from the area's picture
  // (the fake decoder's black; with a real one video quality, and a picture
  // behind when the encoder drops one) and the next copies carry it down the
  // page. The rows that leave the area are coded like the rows a scroll
  // uncovers: below the area the viewer shows the page, in every frame.
  constexpr int W = 240, H = 240, kFps = 30, kStep = 8, kSteps = 10, kFilm = 100, kArea = 128;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  session::HostOptions opts{.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000};
  opts.region_encoder_factory = [](const codec::EncoderConfig&, std::string*) { return std::make_unique<FakeEncoder>(); };
  opts.region_params.window = 4;
  opts.region_params.min_busy = 2;
  opts.region_params.confirm = 1;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  viewer.SetDecoderFactory([] { return std::make_unique<FakeDecoder>(); });
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  const int page_rows = H - kFilm + kStep * kSteps;
  std::vector<uint8_t> page(static_cast<size_t>(W) * page_rows * 4, 250);
  uint32_t seed = 41, noise = 1;
  for (int y = 2; y + 10 <= page_rows; y += 12) FillText(page, W, {8, y, W - 16, 8}, seed, 4);
  for (size_t i = 3; i < page.size(); i += 4) page[i] = 255;
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 255);
  uint64_t t = 1'000'000;
  // The film plays in every frame; the page under it shows from `offset`.
  auto show = [&](int offset, uint64_t dt) {
    for (int y = 0; y < kFilm; ++y) {
      for (int x = 0; x < W; ++x) {
        noise = noise * 1664525u + 1013904223u;
        std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &noise, 3);
      }
    }
    std::memcpy(&px[static_cast<size_t>(kFilm) * W * 4], &page[static_cast<size_t>(offset) * W * 4],
                static_cast<size_t>(H - kFilm) * W * 4);
    t += dt;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  };
  // Pixels below the area that are not the screen's.
  auto wrong_below = [&] {
    const uint64_t id = host.stats().frames_encoded;
    std::unique_lock<std::mutex> lock(shown.mu);
    if (!shown.cv.wait_for(lock, std::chrono::seconds(10), [&] { return shown.last_id >= id; })) return SIZE_MAX;
    size_t n = 0;
    for (size_t i = static_cast<size_t>(kArea) * W * 4; i < static_cast<size_t>(W) * H * 4; i += 4) {
      n += std::memcmp(&px[i], &shown.px[i], 3) != 0;
    }
    return n;
  };
  show(kStep * kSteps, 0);
  for (int i = 0; i < 6; ++i) show(kStep * kSteps, 1'000'000 / kFps);
  ASSERT_EQ(host.stats().regions_opened, 1u);
  ASSERT_EQ(wrong_below(), 0u);
  const uint64_t moved_before = host.stats().moved_tiles;
  for (int i = 1; i <= kSteps; ++i) {
    show(kStep * (kSteps - i), 1'000'000 / kFps);  // the page moves down
    EXPECT_EQ(wrong_below(), 0u) << "step " << i;
  }
  EXPECT_GT(host.stats().moved_tiles, moved_before);  // the scroll went by copies
  EXPECT_EQ(host.stats().regions_opened, 1u);
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, TextModeDoesNotSendThePageAgainAfterAScrollPastAPhoto) {
  // A scroll is one copy of the page, and it was as good as the worst tile
  // under it: with one photo (video quality) on the page, every tile counted
  // as copied from video, and once the scroll stopped all the text went out
  // again, which the viewer showed exactly already, and the photo was coded,
  // refined and polished a second time. Per pixel, the text is exact and the
  // photo, polished before the scroll, is as good as it gets. Only the rows
  // the scroll brought in came at the quick pass's colours (lossless, not
  // exact): the tiles they ended in, the bottom row, are sent again.
  constexpr int W = 512, H = 448, kFps = 30, kStep = 3, kSteps = 20;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  size_t pictures = 0;
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  const auto page = PageWithAPhoto(W, H + kStep * kSteps);
  uint64_t t = 1'000'000;
  auto show = [&](int offset) {
    t += 1'000'000 / kFps;
    host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
  };
  auto settle = [&](int offset) {
    for (int f = 0; f < 60 * kFps && (f < 10 || host.work_pending()); ++f) show(offset);
  };
  show(0);
  settle(0);  // the photo has had its polish
  const auto before = host.stats();
  const size_t pictures_before = pictures;
  for (int i = 1; i <= kSteps; ++i) show(i * kStep);
  const auto moved = host.stats();
  const size_t pictures_moved = pictures;
  EXPECT_GT(moved.moved_tiles, before.moved_tiles);
  EXPECT_EQ(pictures_moved, pictures_before);  // the new rows: the quick pass, no picture
  EXPECT_EQ(moved.progressive_tiles, before.progressive_tiles);  // no turns while it moves
  settle(kStep * kSteps);
  const auto after = host.stats();
  // Once it stops, the bottom row of tiles (60 new rows of pixels ended
  // there) and no picture: the rest of the text and the photo are not sent
  // again.
  EXPECT_EQ(after.progressive_tiles, before.progressive_tiles + W / 64);
  EXPECT_EQ(after.lossless_tiles, moved.lossless_tiles + W / 64);
  EXPECT_EQ(pictures, pictures_moved);
  // The viewer shows the text exactly and the photo as it had it (black:
  // at this width the fake decoder paints nothing), 60 pixels further up.
  std::vector<uint8_t> want(page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps) * W * 4),
                            page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps + H) * W * 4));
  for (int y = 128 - kStep * kSteps; y < 256 - kStep * kSteps; ++y) {
    std::memset(&want[(static_cast<size_t>(y) * W + 320) * 4], 0, 128 * 4);
  }
  for (size_t i = 3; i < want.size(); i += 4) want[i] = 255;
  const uint64_t frames = after.frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(want, W, H, frames), "");
}

TEST(Session, TextModeCodesAgainWhatScrolledBeforeItWasPolished) {
  // The other side of the same rule: video that never had its polish (here
  // the scroll starts right after the first picture) may be text that went
  // as video, or a photo at first-pass quality. Tiles that hold any of it
  // are owed once the scroll stops, as they always were.
  constexpr int W = 512, H = 448, kFps = 30, kStep = 3, kSteps = 20;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  size_t pictures = 0;
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  const auto page = PageWithAPhoto(W, H + kStep * kSteps);
  uint64_t t = 1'000'000;
  auto show = [&](int offset) {
    t += 1'000'000 / kFps;
    host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
  };
  show(0);
  for (int i = 1; i <= kSteps; ++i) show(i * kStep);
  const size_t pictures_moving = pictures;
  const auto moved = host.stats();
  for (int f = 0; f < 60 * kFps && (f < 10 || host.work_pending()); ++f) show(kStep * kSteps);
  EXPECT_FALSE(host.work_pending());
  EXPECT_GT(pictures, pictures_moving);
  // Only the tiles the photo is in now (rows 1 to 3 of columns 5 and 6) and
  // the bottom row, where the rows the scroll brought in ended (they came
  // as video, like everything of a moving tile): the text around the photo
  // was exact all along. The photo's tiles are split by cells
  // (split_cells), so the lines of text inside them, above and below the
  // photo, go out losslessly again (they came from video): lossless_tiles
  // counts rects, one run of cells per row of cells, at most 4 per re-coded
  // tile. A tile of text alone is never sent again.
  const auto after = host.stats();
  const uint64_t recoded = after.progressive_tiles - moved.progressive_tiles;
  EXPECT_GE(recoded, 1u + W / 64);
  EXPECT_LE(recoded, 6u + W / 64);
  EXPECT_GT(after.lossless_tiles, moved.lossless_tiles);
  EXPECT_LE(after.lossless_tiles - moved.lossless_tiles, 4 * recoded);
  // (The fake decoder paints nothing at this width: the photo stays black,
  // but for its last rows, 192 to 195, where they share a cell with text.)
  const std::vector<uint8_t> want(page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps) * W * 4),
                                  page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(kStep * kSteps + H) * W * 4));
  const uint64_t frames = after.frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(shown.mu);
  ASSERT_TRUE(shown.cv.wait_for(lock, std::chrono::seconds(10), [&] { return shown.last_id >= frames; }));
  for (int cy = 0; cy < H; cy += 16) {
    for (int cx = 0; cx < W; cx += 16) {
      const bool photo = cx >= 320 && cx < 448 && cy + 16 > 128 - kStep * kSteps && cy < 192;
      if (photo) continue;
      // Text on the page's own background: its pixels. Beside the photo, in
      // colours of its own: within 40 dB.
      const bool beside = cx >= 320 && cx < 448 && cy == 192;
      int64_t sum = 0;
      for (int y = cy + (beside ? 4 : 0); y < cy + 16; ++y) {
        for (int x = cx; x < cx + 16; ++x) {
          const size_t i = (static_cast<size_t>(y) * W + x) * 4;
          for (int c = 0; c < 3; ++c) sum += (want[i + c] - shown.px[i + c]) * (want[i + c] - shown.px[i + c]);
        }
      }
      EXPECT_LE(sum, beside ? 256 * 20 : 0) << "cell " << cx << "," << cy;
    }
  }
}

namespace {

// Pixels of tile (tx, ty) that differ between two tightly packed BGRA images.
size_t TileDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int w, int tx, int ty) {
  size_t n = 0;
  for (int y = 0; y < 64; ++y) {
    for (int x = 0; x < 64; ++x) {
      const size_t i = (static_cast<size_t>(ty * 64 + y) * w + tx * 64 + x) * 4;
      n += std::memcmp(&a[i], &b[i], 3) != 0;
    }
  }
  return n;
}

}  // namespace

TEST(Session, PaletteContentThatKeptChangingTurnsExactOnceStill) {
  // Twenty colours changing in every frame go as video (a hot tile takes
  // four colours at most). Once it stops it is palette content like any
  // other: owed losslessly, instead of staying at what the encoder made of it.
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 256, H = 128, kFps = 30;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.refine_frames = 2, .still_refine_frames = 3, .progressive = false, .fps = kFps,
                             .bitrate_bps = 4'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  std::mutex mu;
  std::condition_variable cv;
  std::vector<uint8_t> shown;
  uint64_t last_id = 0;
  viewer.SetFrameHandler([&](const tile::ImageView& img, const std::vector<Rect>&, uint64_t id, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    shown.assign(img.data, img.data + static_cast<size_t>(img.width) * img.height * 4);
    last_id = id;
    cv.notify_all();
  });
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  uint64_t t = 1'000'000;
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  for (int f = 0; f < 12; ++f) {
    for (int y = 0; y < 64; ++y) {
      for (int x = 0; x < 64; ++x) {
        const uint8_t v = static_cast<uint8_t>(((x / 3 + y / 5 + f) % 20) * 12);
        std::memset(&px[(static_cast<size_t>(64 + y) * W + 128 + x) * 4], v, 3);  // tile (2, 1)
      }
    }
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  for (int f = 0; f < 3 * kFps && (f < 10 || host.work_pending()); ++f) {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_FALSE(host.work_pending());
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_id >= frames; }));
  EXPECT_EQ(TileDiff(px, shown, W, 2, 1), 0u);
}

TEST(Session, TextModeDragsAWindowWithoutSendingItInCrumbs) {
  // A window of text dragged over a busy background, 7 pixels a frame
  // diagonally, then still. The tiles along its edges keep changing and get
  // part of their pixels from copies; text mode sent what was left of each
  // in dozens of crumbs, each with a palette of its own, and a drag cost
  // more than without text mode. Afterwards the window must be exact.
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  constexpr int W = 640, H = 448, kFps = 30, WW = 260, WH = 180;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.refine_frames = 2, .still_refine_frames = 3, .progressive = false, .text_mode = true,
                             .context_tiles = true, .context_tiles_64 = true, .fps = kFps, .bitrate_bps = 8'000'000,
                             // Keyframe requests from the viewer would land at times the threads decide.
                             .own_receiver = false});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  std::mutex mu;
  std::condition_variable cv;
  std::vector<uint8_t> shown;
  uint64_t last_id = 0;
  viewer.SetFrameHandler([&](const tile::ImageView& img, const std::vector<Rect>&, uint64_t id, uint64_t) {
    std::lock_guard<std::mutex> lock(mu);
    shown.assign(img.data, img.data + static_cast<size_t>(img.width) * img.height * 4);
    last_id = id;
    cv.notify_all();
  });
  viewer.Attach(viewer_end.get());
  // Background: a gradient with icons of a few colours dotted over it.
  std::vector<uint8_t> bg(static_cast<size_t>(W) * H * 4, 255);
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      uint8_t* p = &bg[(static_cast<size_t>(y) * W + x) * 4];
      const bool icon = (x % 50) < 18 && (y % 46) < 18;
      p[0] = static_cast<uint8_t>(icon ? 40 + (x / 50 % 5) * 40 : 120 + x / 8);
      p[1] = static_cast<uint8_t>(icon ? 200 - (y / 46 % 4) * 40 : 90 + y / 6);
      p[2] = static_cast<uint8_t>(icon ? 220 : 150 + (x + y) / 16);
    }
  }
  std::vector<uint8_t> px(bg.size());
  auto render = [&](int wx, int wy) {
    px = bg;
    // A soft shadow, as macOS draws under a window: the background darkened
    // by a fraction that falls off over 20 pixels, so what it covers is new
    // in every frame and cannot be copied.
    constexpr int kShadow = 20;
    for (int y = std::max(0, wy - kShadow); y < std::min(H, wy + WH + kShadow); ++y) {
      for (int x = std::max(0, wx - kShadow); x < std::min(W, wx + WW + kShadow); ++x) {
        const int dx = x < wx ? wx - x : x >= wx + WW ? x - (wx + WW) + 1 : 0;
        const int dy = y < wy ? wy - y : y >= wy + WH ? y - (wy + WH) + 1 : 0;
        const int d = std::max(dx, dy);
        if (d == 0) continue;
        uint8_t* p = &px[(static_cast<size_t>(y) * W + x) * 4];
        const int keep = 160 + 95 * d / kShadow;  // of 255
        for (int ch = 0; ch < 3; ++ch) p[ch] = static_cast<uint8_t>(p[ch] * keep / 255);
      }
    }
    for (int y = 0; y < WH; ++y) {
      for (int x = 0; x < WW; ++x) {
        uint8_t* p = &px[(static_cast<size_t>(wy + y) * W + wx + x) * 4];
        const bool title = y < 22;
        uint32_t hsh = static_cast<uint32_t>(x / 3) * 0x9E3779B1u ^ static_cast<uint32_t>(y / 14) * 0x85EBCA77u;
        hsh ^= hsh >> 15;
        hsh *= 0x2C1B3C6Du;
        hsh ^= hsh >> 12;
        const bool stroke = !title && y % 14 >= 4 && y % 14 <= 9 && hsh % 3 == 0;
        const uint8_t v = title ? 225 : stroke ? 30 : 250;
        p[0] = p[1] = p[2] = v;
      }
    }
  };
  uint64_t t = 1'000'000;
  int wx = 20, wy = 20;
  render(wx, wy);
  host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  for (int f = 0; f < 12; ++f) {  // still, so it starts out exact
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  const auto before = host.stats();
  constexpr int kDragFrames = 30;
  for (int f = 0; f < kDragFrames; ++f) {
    wx += 7;
    wy += 5;
    render(wx, wy);
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  const auto during = host.stats();
  for (int f = 0; f < 3 * kFps && (f < 10 || host.work_pending()); ++f) {
    t += 1'000'000 / kFps;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  EXPECT_FALSE(host.work_pending());
  // About 25 tiles change per frame. Sent in crumbs it was 3048 rects and
  // 225 kB for these 30 frames; now 522 and 104 kB.
  const uint64_t rects = during.lossless_tiles - before.lossless_tiles;
  EXPECT_LT(rects, static_cast<uint64_t>(kDragFrames) * 40) << "lossless rects while dragging";
  EXPECT_LT(during.lossless_bytes - before.lossless_bytes, 160'000u);
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_id >= frames; }));
  // The tiles wholly inside the window are text and must be exact. (Those
  // on its edge have the shadow and the gradient in them: the encoder's, and
  // the fake decoder shows them black.)
  size_t wrong = 0, checked = 0;
  const int x0 = (wx + 63) / 64 * 64, x1 = (wx + WW) / 64 * 64;
  const int y0 = (wy + 63) / 64 * 64, y1 = (wy + WH) / 64 * 64;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const size_t i = (static_cast<size_t>(y) * W + x) * 4;
      wrong += std::memcmp(&px[i], &shown[i], 3) != 0;
      ++checked;
    }
  }
  EXPECT_GT(checked, 64u * 64u * 4);
  EXPECT_EQ(wrong, 0u) << "pixels of the window not exact once it stopped";
}


// ---- text mode: tiles split by cells, video coded once --------------------

namespace {

// Lines of dark strokes on a light plain background, 16 pixels apart: text
// as tile::LooksLikeText sees it (one value dominates, strokes stand out),
// two colours.
void FillStrokes(std::vector<uint8_t>& px, int w, const Rect& r, uint32_t& seed) {
  for (int y = r.y; y < r.bottom(); ++y) {
    for (int x = r.x; x < r.right(); ++x) {
      seed = seed * 1103515245u + 12345u;
      const int row = (y - r.y) % 16;
      const bool stroke = row >= 4 && row < 12 && (seed >> 16) % 3 == 0;
      uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = p[1] = p[2] = stroke ? 30 : 245;
      p[3] = 255;
    }
  }
}

// Tile (tx, ty): a photo (noise) in its left half, text in its right half.
// The halves are 16 x 16 cells apart, so the tile as a whole fits no
// palette and its cells are either text or photo.
void TextBesidePhoto(std::vector<uint8_t>& px, int w, int tx, int ty, uint32_t& seed) {
  FillNoise(px, w, {tx * 64, ty * 64, 32, 64}, seed);
  FillStrokes(px, w, {tx * 64 + 32, ty * 64, 32, 64}, seed);
}
Rect TextHalf(int tx, int ty) { return {tx * 64 + 32, ty * 64, 32, 64}; }
Rect PhotoHalf(int tx, int ty) { return {tx * 64, ty * 64, 32, 64}; }

// The pictures as the host's mirror (HostOptions::mirror_decoder_factory)
// decodes them: the fake encoder's input mixed with grey, picture by picture
// as the test says: 100% of the input is the screen as it was given, 0% is
// "starved" (every pixel grey, far from any screen).
struct MirrorLink {
  const std::vector<uint8_t>* input = nullptr;  // the encoder's last picture
  int w = 0, h = 0;
  std::deque<int> percent;  // per picture to come; once empty, 0 if always_starved, else 100
  bool always_starved = false;
  size_t decoded = 0;
};

class MirrorDecoder final : public codec::IHevcDecoder {
 public:
  explicit MirrorDecoder(MirrorLink* link) : link_(link) {}
  std::string name() const override { return "mirror"; }
  const std::string& last_error() const override { return err_; }
  bool Decode(const std::vector<std::vector<uint8_t>>&, const std::vector<uint8_t>&, uint64_t pts,
              const codec::DecodedFrameFn& on_frame) override {
    ++link_->decoded;
    int percent = link_->always_starved ? 0 : 100;
    if (!link_->percent.empty()) {
      percent = link_->percent.front();
      link_->percent.pop_front();
    }
    px_ = *link_->input;
    for (size_t i = 0; i < px_.size(); i += 4) {
      for (int c = 0; c < 3; ++c) px_[i + c] = static_cast<uint8_t>(128 + (px_[i + c] - 128) * percent / 100);
    }
    on_frame({px_.data(), link_->w, link_->h, link_->w * 4}, pts);
    return true;
  }

 private:
  MirrorLink* link_;
  std::vector<uint8_t> px_;
  std::string err_;
};

// Pixels of `r` that differ between `want` and what the viewer shows once
// frame `id` has been shown (SIZE_MAX: it was not).
size_t ShownDiff(Shown& shown, const std::vector<uint8_t>& want, int w, const Rect& r, uint64_t id) {
  std::unique_lock<std::mutex> lock(shown.mu);
  if (!shown.cv.wait_for(lock, std::chrono::seconds(10), [&] { return shown.last_id >= id; })) return SIZE_MAX;
  size_t n = 0;
  for (int y = r.y; y < r.bottom(); ++y) {
    for (int x = r.x; x < r.right(); ++x) {
      const size_t i = (static_cast<size_t>(y) * w + x) * 4;
      n += std::memcmp(&want[i], &shown.px[i], 3) != 0;
    }
  }
  return n;
}

// A host and a viewer over a local pipe, a plain screen W x H sent as the
// keyframe (and, with `end_keyframe`, the progressive keyframe over), and
// the fake encoder's pictures counted. W = 256: the fake
// decoder paints nothing, so what the viewer takes from a picture stays as
// it was (black after the keyframe) and differs from the screen.
struct TextRig {
  static constexpr int W = 256, H = 128, kFps = 30;
  std::unique_ptr<transport::LocalPipeEndpoint> host_end, viewer_end;
  size_t pictures = 0;
  std::vector<uint8_t> input;  // the encoder's last picture (BGRA)
  FakeEncoder* encoder = nullptr;  // the host's
  std::unique_ptr<session::HostSession> host;
  std::unique_ptr<session::ViewerSession> viewer;
  Shown shown;
  std::vector<uint8_t> px = std::vector<uint8_t>(static_cast<size_t>(W) * H * 4, 245);
  uint64_t t = 1'000'000;
  // `mirror`: the host decodes its pictures through it (else not at all).
  explicit TextRig(session::HostOptions o, bool end_keyframe = true, MirrorLink* mirror = nullptr) {
    auto [a, b] = transport::MakeLocalPipe();
    host_end = std::move(a);
    viewer_end = std::move(b);
    auto enc = std::make_unique<FakeEncoder>();
    enc->pictures = &pictures;
    enc->input = &input;
    encoder = enc.get();
    o.fps = kFps;
    o.bitrate_bps = 20'000'000;
    if (mirror) {
      mirror->input = &input;
      mirror->w = W;
      mirror->h = H;
      o.mirror_decoder_factory = [mirror] { return std::make_unique<MirrorDecoder>(mirror); };
    }
    host = std::make_unique<session::HostSession>(host_end.get(), std::move(enc), W, H, o);
    viewer = std::make_unique<session::ViewerSession>(nullptr, std::make_unique<FakeDecoder>());
    shown.Attach(*viewer);
    viewer->Attach(viewer_end.get());
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    host->OnFrame({{px.data(), W, H, W * 4}, {}, t});
    if (end_keyframe) {
      // A tile of other plain colour and back: frames that are not skipped
      // end the progressive keyframe with everything exact (see
      // TextModeGivesAPhotoThatIsTheFirstChangeAfterTheKeyframeOnePictureToo).
      std::vector<uint8_t> plain = px;
      for (int y = 64; y < 128; ++y) std::memset(&px[(static_cast<size_t>(y) * W + 192) * 4], 200, 64 * 4);
      Frame();
      px = plain;
      Frame();
    }
  }
  ~TextRig() {
    host_end.reset();
    viewer_end.reset();
    // Frames still queued go to `shown`'s handler: the decode worker must be
    // done before `shown` (declared after `viewer`) goes.
    viewer->Stop();
  }
  void Frame() {
    t += 1'000'000 / kFps;
    host->OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  // At least `min` frames, then until nothing is pending.
  void Settle(int min = 10) {
    for (int f = 0; f < 60 * kFps && (f < min || host->work_pending()); ++f) Frame();
  }
  size_t Diff(const Rect& r) { return ShownDiff(shown, px, W, r, host->stats().frames_encoded); }
};

}  // namespace

TEST(Session, TextModeSendsTextBesideAPhotoExactlyAndThePhotoOnce) {
  // Text beside a photo in the same tile (a caption, a file list next to a
  // thumbnail): the tile as a whole fits no palette. Looked at by cells, its
  // text goes out losslessly and the photo through the encoder, once: the
  // tile is not refined or polished afterwards. Without the split the text
  // comes from the encoder too.
  for (const bool split : {true, false}) {
    TextRig rig({.text_mode = true, .split_cells = split ? 16 : 0});
    rig.Settle();
    const size_t after_key = rig.pictures;
    const auto before = rig.host->stats();
    uint32_t seed = 41;
    TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
    TextBesidePhoto(rig.px, TextRig::W, 2, 1, seed);
    rig.Frame();
    rig.Settle();
    const uint64_t lossless = rig.host->stats().lossless_tiles - before.lossless_tiles;
    if (split) {
      EXPECT_EQ(lossless, 8u);  // per tile a run of two text cells in each of its 4 rows of cells
      EXPECT_EQ(rig.pictures, after_key + 1);
      EXPECT_FALSE(rig.host->work_pending());
      const size_t settled = rig.pictures;
      for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
      EXPECT_EQ(rig.pictures, settled);
      EXPECT_FALSE(rig.host->work_pending());
      EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
      EXPECT_EQ(rig.Diff(TextHalf(2, 1)), 0u);
    } else {
      EXPECT_EQ(lossless, 0u);
      EXPECT_EQ(rig.pictures, after_key + 1);
      EXPECT_FALSE(rig.host->work_pending());
      EXPECT_GT(rig.Diff(TextHalf(1, 0)), 0u);  // the text is the encoder's
      EXPECT_GT(rig.Diff(TextHalf(2, 1)), 0u);
    }
  }
}

TEST(Session, TextModeGivesTheEncoderTheScreenNextToThePhotoInsideASplitTile) {
  // Text between two photos in one tile (an icon, its label, the next
  // icon): the encoder gets one rect around the photo cells, so the text
  // cells lie inside the rect the viewer takes from the picture (it paints
  // them over it), where SurroundVideoRects does not go. The two columns of
  // text next to each photo are the screen's in the encoder's input all the
  // same; further away the text stays flattened.
  TextRig rig({.text_mode = true});
  rig.Settle();
  uint32_t seed = 41;
  FillNoise(rig.px, TextRig::W, {64, 0, 16, 64}, seed);
  FillStrokes(rig.px, TextRig::W, {80, 0, 32, 64}, seed);
  FillNoise(rig.px, TextRig::W, {112, 0, 16, 64}, seed);
  const auto before = rig.host->stats();
  rig.input.clear();
  rig.Frame();
  ASSERT_EQ(rig.input.size(), rig.px.size());
  EXPECT_EQ(rig.host->stats().lossless_tiles - before.lossless_tiles, 4u);  // the text, in this picture
  size_t beside = 0, further = 0;
  for (int y = 0; y < 64; ++y) {
    for (int x = 80; x < 112; ++x) {
      const size_t i = (static_cast<size_t>(y) * TextRig::W + x) * 4;
      (x < 82 || x >= 110 ? beside : further) += std::memcmp(&rig.input[i], &rig.px[i], 3) != 0;
    }
  }
  EXPECT_EQ(beside, 0u);
  EXPECT_GT(further, 64u);  // still one colour there
}

TEST(Session, TextModeSplitChangesNothingForTextAloneOrAPhotoAlone) {
  // Tiles that are text alone fit a palette as a whole and tiles that are a
  // photo alone have no cell to split out: as without the split, the same
  // lossless rects and the same pictures.
  struct Run {
    uint64_t lossless = 0, lossless_bytes = 0;
    size_t pictures = 0;
  };
  auto run = [](const session::HostOptions& o, bool photo) {
    TextRig rig(o);
    rig.Settle();
    const auto before = rig.host->stats();
    const size_t after_key = rig.pictures;
    uint32_t seed = 43;
    if (photo) {
      FillNoise(rig.px, TextRig::W, {0, 0, 128, 128}, seed);
    } else {
      FillStrokes(rig.px, TextRig::W, {0, 0, TextRig::W, TextRig::H}, seed);
    }
    rig.Frame();
    rig.Settle();
    for (int f = 0; f < 3 * TextRig::kFps; ++f) rig.Frame();
    EXPECT_FALSE(rig.host->work_pending());
    if (!photo) EXPECT_EQ(rig.Diff({0, 0, TextRig::W, TextRig::H}), 0u);
    const auto after = rig.host->stats();
    return Run{after.lossless_tiles - before.lossless_tiles, after.lossless_bytes - before.lossless_bytes,
               rig.pictures - after_key};
  };
  for (const bool photo : {false, true}) {
    const Run now = run({.text_mode = true}, photo);
    const Run unsplit = run({.text_mode = true, .split_cells = 0}, photo);
    const char* what = photo ? "photo" : "text";
    EXPECT_EQ(now.lossless, unsplit.lossless) << what;
    EXPECT_EQ(now.lossless_bytes, unsplit.lossless_bytes) << what;
    EXPECT_EQ(now.pictures, unsplit.pictures) << what;
    if (photo) {
      EXPECT_EQ(now.lossless, 0u);
      EXPECT_EQ(now.pictures, 1u);
    } else {
      EXPECT_EQ(now.lossless, 8u);  // each tile whole
      EXPECT_EQ(now.pictures, 0u);
    }
  }
}

TEST(Session, TextModeSendsOnlyTheCellsThatChange) {
  // A letter at a time in a page of text: one or two of a tile's sixteen
  // cells are new, and the rest is on the viewer as it is.
  uint64_t bytes[2] = {}, rects[2] = {};
  for (const bool cells : {false, true}) {
    TextRig rig({.text_mode = true, .missing_cells = cells});
    uint32_t seed = 5;
    FillStrokes(rig.px, TextRig::W, {0, 0, TextRig::W, TextRig::H}, seed);
    rig.Frame();
    rig.Settle();
    EXPECT_EQ(rig.Diff({0, 0, TextRig::W, TextRig::H}), 0u);
    const auto before = rig.host->stats();
    const size_t pictures = rig.pictures;
    for (int k = 0; k < 12; ++k) {
      FillStrokes(rig.px, TextRig::W, {16 * (k % 4) + 64, 32, 16, 16}, seed);
      rig.Frame();
      EXPECT_EQ(rig.Diff({0, 0, TextRig::W, TextRig::H}), 0u) << "letter " << k;
      for (int f = 0; f < 4; ++f) rig.Frame();
    }
    const auto after = rig.host->stats();
    bytes[cells] = after.lossless_bytes - before.lossless_bytes;
    rects[cells] = after.lossless_tiles - before.lossless_tiles;
    EXPECT_EQ(rig.pictures, pictures);
    rig.Settle();
    EXPECT_FALSE(rig.host->work_pending());
  }
  EXPECT_EQ(rects[1], 12u);
  EXPECT_LT(bytes[1] * 3, bytes[0] * 2);  // (some of the whole tile comes from the tile cache)
}

TEST(Session, TextModeKeepsTextExactBesideSomethingThatKeepsMoving) {
  // An icon that turns in one cell of a tile of text: up to 3.6.5 the tile
  // went to the encoder whole for as long as it did, and the text beside the
  // icon was soft until it stopped.
  TextRig rig({.text_mode = true});
  uint32_t seed = 71;
  FillStrokes(rig.px, TextRig::W, {64, 0, 64, 64}, seed);
  const Rect icon{64, 16, 16, 16};
  FillNoise(rig.px, TextRig::W, icon, seed);
  rig.Frame();
  rig.Settle();
  const auto text_off = [&] { return rig.Diff({80, 0, 48, 64}) + rig.Diff({64, 32, 16, 32}); };
  EXPECT_EQ(text_off(), 0u);
  const auto before = rig.host->stats();
  for (int f = 0; f < 30; ++f) {
    FillNoise(rig.px, TextRig::W, icon, seed);
    rig.Frame();
    ASSERT_EQ(text_off(), 0u) << "frame " << f;
  }
  // The text was not sent again for it either.
  EXPECT_EQ(rig.host->stats().lossless_tiles, before.lossless_tiles);
  rig.Settle();
  EXPECT_EQ(rig.host->stats().lossless_tiles, before.lossless_tiles);
  EXPECT_FALSE(rig.host->work_pending());
}

TEST(Session, TextModeLeavesASoftPictureToTheEncoder) {
  // A film that pauses, a wallpaper: soft slopes, of which many a cell would
  // fit a few colours a level or three off. Sent that way a paused film took
  // half a megabyte; as video it takes one picture.
  TextRig rig({.text_mode = true});
  uint32_t seed = 3;
  for (int y = 0; y < TextRig::H; ++y) {
    for (int x = 0; x < TextRig::W; ++x) {
      uint8_t* p = &rig.px[(static_cast<size_t>(y) * TextRig::W + x) * 4];
      seed = seed * 1103515245u + 12345u;  // with a film's grain
      const double slope = 40 * std::sin((x + 2 * y) / 41.0) + 30 * std::sin((3 * x - y) / 67.0);
      p[0] = static_cast<uint8_t>(110 + slope + (seed >> 16) % 4);
      p[1] = static_cast<uint8_t>(130 + slope / 2 + x / 9.0 + (seed >> 20) % 4);
      p[2] = static_cast<uint8_t>(150 - slope / 2 + y / 7.0 + (seed >> 24) % 4);
    }
  }
  const auto before = rig.host->stats();
  rig.Frame();
  rig.Settle();
  const auto after = rig.host->stats();
  EXPECT_EQ(rig.host->ShownQuality({0, 0, TextRig::W, TextRig::H}), 1);  // finished video
  EXPECT_LE(after.lossless_tiles - before.lossless_tiles, 8u);
}

TEST(Session, TextModeShowsASpinnerAFewTimesASecondAndItsLastPicture) {
  // A spinner drawn 30 times a second in a page of text: sent with every
  // frame while it is new, eight times a second once it has gone on for a
  // while. When it stops, a frame is asked for, and brings what it shows.
  uint64_t bytes[2] = {};
  for (const bool limit : {false, true}) {
    TextRig rig({.text_mode = true, .text_steady_fps = limit ? 8 : 0});
    uint32_t seed = 5;
    FillStrokes(rig.px, TextRig::W, {0, 0, TextRig::W, TextRig::H}, seed);
    rig.Frame();
    rig.Settle();
    const Rect spinner{64, 32, 16, 16};  // (one of the 128 cells: under the share that may change)
    const auto turn = [&](int frames) {
      for (int f = 0; f < frames; ++f) {
        FillStrokes(rig.px, TextRig::W, spinner, seed);
        rig.Frame();
      }
    };
    turn(3 * TextRig::kFps);
    const auto before = rig.host->stats();
    turn(4 * TextRig::kFps);
    bytes[limit] = rig.host->stats().lossless_bytes - before.lossless_bytes;
    if (limit) {
      while (rig.Diff(spinner) == 0) turn(1);
      EXPECT_TRUE(rig.host->work_pending());
      // As the Host's idle loop: the session's last frame once more, which
      // is the screen as it is, not as the viewer was given it.
      const std::vector<uint8_t> last = rig.host->last_frame();
      EXPECT_EQ(last, rig.px);
      rig.t += 100'000;
      rig.host->OnFrame({{last.data(), TextRig::W, TextRig::H, TextRig::W * 4}, {}, rig.t});
    }
    EXPECT_EQ(rig.Diff({0, 0, TextRig::W, TextRig::H}), 0u);
    rig.Settle();
    EXPECT_FALSE(rig.host->work_pending());
  }
  EXPECT_LT(bytes[1] * 3, bytes[0]);
}

TEST(Session, TextModeSendsTextOnASoftBackgroundLosslessly) {
  // A bar that lets what is behind it shine through: no two columns of its
  // background are quite the same, and strokes on it. As video (up to 3.6.5)
  // it stayed soft beside sharp text.
  TextRig rig({.text_mode = true});
  uint32_t seed = 13;
  const Rect bar{0, 0, TextRig::W, 24};
  for (int y = bar.y; y < bar.bottom(); ++y) {
    for (int x = bar.x; x < bar.right(); ++x) {
      seed = seed * 1103515245u + 12345u;
      uint8_t* p = &rig.px[(static_cast<size_t>(y) * TextRig::W + x) * 4];
      const bool stroke = y >= 6 && y < 16 && x % 5 == 0;
      p[0] = static_cast<uint8_t>(stroke ? 20 : 160 + x % 64 / 4 + (seed >> 16) % 4);
      p[1] = static_cast<uint8_t>(stroke ? 20 : 226 + y / 5 + (seed >> 20) % 4);
      p[2] = static_cast<uint8_t>(stroke ? 20 : 236 + (seed >> 24) % 11);
    }
  }
  const size_t pictures = rig.pictures;
  rig.Frame();
  rig.Settle();
  EXPECT_EQ(rig.pictures, pictures);  // nothing for the encoder
  EXPECT_EQ(rig.host->ShownQuality(bar), 0);
  std::lock_guard<std::mutex> lock(rig.shown.mu);
  int worst_background = 0, worst_stroke = 0;
  for (int y = bar.y; y < bar.bottom(); ++y) {
    for (int x = bar.x; x < bar.right(); ++x) {
      const size_t i = (static_cast<size_t>(y) * TextRig::W + x) * 4;
      for (int c = 0; c < 3; ++c) {
        int& worst = rig.px[i] == 20 ? worst_stroke : worst_background;
        worst = std::max(worst, std::abs(rig.px[i + c] - rig.shown.px[i + c]));
      }
    }
  }
  EXPECT_LE(worst_stroke, 3);
  EXPECT_LE(worst_background, 8);  // 3 levels a channel, but for half a percent of the pixels
}

TEST(Session, TextModeSplitsATileThatKeptChangingOnceItStops) {
  // Typing next to a picture: the tile changes in every frame, goes to the
  // encoder whole while it does (split_hot) and stays rough. Once it stops
  // it is owed, coded again by cells, and its text is exact; then nothing
  // more is sent.
  // (missing_cells off: with it, and with less of the tile changing, the text
  // goes out losslessly at once, see the tests below.)
  TextRig rig({.text_mode = true, .missing_cells = false});
  rig.Settle();
  uint32_t seed = 47;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.Frame();
  rig.Settle();
  EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
  for (int f = 0; f < 20; ++f) {
    FillStrokes(rig.px, TextRig::W, TextHalf(1, 0), seed);  // new text every frame
    rig.Frame();
  }
  // The last of it came from the encoder, and the tile is owed (a screen
  // capture that sends no frames while the screen is still relies on this
  // to have the last one submitted again).
  EXPECT_GT(rig.Diff(TextHalf(1, 0)), 0u);
  EXPECT_TRUE(rig.host->work_pending());
  const size_t typed = rig.pictures;
  const auto stopped = rig.host->stats();
  rig.Settle();
  EXPECT_FALSE(rig.host->work_pending());
  EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
  EXPECT_EQ(rig.pictures, typed + 1);  // the photo half, once more
  EXPECT_EQ(rig.host->stats().lossless_tiles - stopped.lossless_tiles, 4u);  // a run of text cells per row of cells
  const size_t settled = rig.pictures;
  for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
  EXPECT_EQ(rig.pictures, settled);
  EXPECT_FALSE(rig.host->work_pending());
}

namespace {

// A photo appears on a plain screen and stays: one picture, and none after it.
// `end_keyframe` false: the photo is the first change after the keyframe of
// a still screen.
void ExpectOnePictureForAStillPhoto(bool end_keyframe) {
  TextRig rig({.text_mode = true}, end_keyframe);
  rig.Settle();
  const size_t after_key = rig.pictures;
  uint32_t seed = 53;
  FillNoise(rig.px, TextRig::W, {0, 0, 128, 128}, seed);
  rig.Frame();
  EXPECT_EQ(rig.pictures, after_key + 1);
  EXPECT_FALSE(rig.host->work_pending());
  for (int f = 0; f < 20 * TextRig::kFps; ++f) rig.Frame();
  EXPECT_FALSE(rig.host->work_pending());
  EXPECT_EQ(rig.pictures, after_key + 1);
}

}  // namespace

TEST(Session, TextModeGivesAStillPhotoOnePictureAndNoPolish) {
  // Text mode codes what is not text once: a photo that appears gets one
  // picture and none after it, however long the screen stays still.
  ExpectOnePictureForAStillPhoto(/*end_keyframe=*/true);
}

TEST(Session, TextModeGivesAPhotoThatIsTheFirstChangeAfterTheKeyframeOnePictureToo) {
  // Up to 3.5.0 a photo that was the first change after the keyframe of a
  // still screen ended the progressive keyframe, and a picture followed that
  // took what was not exact from the encoder once more, the photo too: two.
  ExpectOnePictureForAStillPhoto(/*end_keyframe=*/false);
}

TEST(Session, TextModeLeavesTextBesideAPhotoExactWhenAKeyframeEnds) {
  // Text beside a photo in one tile, in a keyframe, and the photo changes
  // again in the next frame: still changing, the tile goes to the encoder
  // whole, its text too, and stays rough, to be coded by cells once it
  // stops. That frame ended the progressive keyframe, and up to 3.5.0 the
  // next frame that was not skipped took every tile that was not exact from
  // the encoder once more (the "sharpen" picture), which in text mode starts
  // no refinement, and counted them refined: this tile was never coded by
  // cells again, its text left at video quality. (In the typing clip at
  // 8 Mbps the tiles were ones their owed turn had just split, text exact:
  // they came back whole from that picture, and text exact or sharp fell
  // from 99.6 to 97.0% until the end.) Text mode without refinement ends a
  // progressive keyframe without that picture: the tile is coded by cells
  // once still and its text is exact, in the host's account too. (The fake
  // decoder paints nothing here, so the viewer's pixels cannot show it.)
  TextRig rig({.text_mode = true});
  rig.Settle();
  uint32_t seed = 59;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.host->RequestKeyframe();
  rig.Frame();
  FillNoise(rig.px, TextRig::W, PhotoHalf(1, 0), seed);
  rig.Frame();
  rig.Settle();
  EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
  const size_t settled = rig.pictures;
  // Something else changes (a plain tile, sent losslessly): a frame that is
  // not skipped, which the sharpen picture went out with.
  for (int y = 64; y < 128; ++y) std::memset(&rig.px[(static_cast<size_t>(y) * TextRig::W + 192) * 4], 200, 64 * 4);
  rig.Frame();
  rig.Settle();
  for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
  EXPECT_EQ(rig.pictures, settled);
  EXPECT_FALSE(rig.host->work_pending());
  EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
  EXPECT_EQ(rig.host->ShownQuality(TextHalf(1, 0)), 0);
}

TEST(Session, TextModeDoesNotSendThePageAgainAfterTwoScrollsPastAPhoto) {
  // As TextModeDoesNotSendThePageAgainAfterAScrollPastAPhoto, scrolled twice
  // with a pause between: the photo is marked finished video when it is
  // coded, and that holds for copies of copies. Neither scroll leaves
  // anything owed, and neither costs a picture.
  constexpr int W = 512, H = 448, kFps = 30, kStep = 3, kSteps = 20;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto enc = std::make_unique<FakeEncoder>();
  size_t pictures = 0;
  enc->pictures = &pictures;
  session::HostSession host(host_end.get(), std::move(enc), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  const auto page = PageWithAPhoto(W, H + 2 * kStep * kSteps);
  uint64_t t = 1'000'000;
  auto show = [&](int offset) {
    t += 1'000'000 / kFps;
    host.OnFrame({{page.data() + static_cast<size_t>(offset) * W * 4, W, H, W * 4}, {}, t});
  };
  auto settle = [&](int offset) {
    for (int f = 0; f < 60 * kFps && (f < 10 || host.work_pending()); ++f) show(offset);
  };
  show(0);
  settle(0);
  int offset = 0;
  for (int scroll = 1; scroll <= 2; ++scroll) {
    const auto before = host.stats();
    for (int i = 1; i <= kSteps; ++i) show(offset += kStep);
    const auto moved = host.stats();
    const size_t pictures_moved = pictures;
    EXPECT_GT(moved.moved_tiles, before.moved_tiles) << "scroll " << scroll;
    settle(offset);
    const auto after = host.stats();
    EXPECT_FALSE(host.work_pending()) << "scroll " << scroll;
    // The bottom row of tiles, where the rows this scroll brought in ended
    // (as video while it moved), and no picture once it has stopped.
    EXPECT_EQ(moved.progressive_tiles, before.progressive_tiles) << "scroll " << scroll;
    EXPECT_EQ(after.progressive_tiles, before.progressive_tiles + W / 64) << "scroll " << scroll;
    EXPECT_EQ(after.lossless_tiles, moved.lossless_tiles + W / 64) << "scroll " << scroll;
    EXPECT_EQ(pictures, pictures_moved) << "scroll " << scroll;
  }
  // The text exact, the photo as the viewer had it (black), 120 pixels up.
  std::vector<uint8_t> want(page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(offset) * W * 4),
                            page.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(offset + H) * W * 4));
  for (int y = 128 - offset; y < 256 - offset; ++y) std::memset(&want[(static_cast<size_t>(y) * W + 320) * 4], 0, 128 * 4);
  for (size_t i = 3; i < want.size(); i += 4) want[i] = 255;
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(want, W, H, frames), "");
}

TEST(Session, TextModeLoadsTextBesideAPhotoFromTheCacheAsFinished) {
  // A tile of text beside a photo, covered for a while (a menu, another
  // window) and uncovered: the viewer paints it from its tile cache. Split
  // and coded once, it was finished, and the slot remembers pixel by pixel
  // what of it was text and what video: the load is all it needs, nothing
  // is owed or sent again for it.
  TextRig rig({.text_mode = true});
  rig.Settle();
  uint32_t seed = 59;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  const std::vector<uint8_t> screen = rig.px;
  rig.Frame();
  rig.Settle(20);  // stable: stored when it is covered
  ASSERT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
  for (int y = 0; y < 64; ++y) {
    for (int x = 64; x < 128; ++x) std::memset(&rig.px[(static_cast<size_t>(y) * TextRig::W + x) * 4], 120, 3);
  }
  rig.Frame();
  rig.Settle(20);
  const auto covered = rig.host->stats();
  const size_t pictures = rig.pictures;
  rig.px = screen;
  rig.Frame();
  EXPECT_EQ(rig.host->stats().cached_tiles, covered.cached_tiles + 1);
  EXPECT_FALSE(rig.host->work_pending());
  for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
  const auto after = rig.host->stats();
  EXPECT_FALSE(rig.host->work_pending());
  EXPECT_EQ(after.lossless_tiles, covered.lossless_tiles);
  EXPECT_EQ(after.progressive_tiles, covered.progressive_tiles);
  EXPECT_EQ(rig.pictures, pictures);
  EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);
}

TEST(Session, TextModeClosesAStillAreaSooner) {
  // A full-screen transition or a paused video leaves an area whose text
  // stays at the area's quality until it closes. Once the screen stands
  // still only the Host's re-submits come, every 100 ms:
  // without text mode the area closes after linger_us (250 ms), the third
  // of them; text mode closes it after text_linger_us (100 ms), the first,
  // and the next frame brings its sharp picture.
  for (const bool text : {false, true}) {
    auto [host_end, viewer_end] = transport::MakeLocalPipe();
    constexpr int W = 320, H = 256;
    session::HostOptions opts;
    opts.text_mode = text;
    opts.refine_frames = 0;
    opts.region_encoder_factory = [](const codec::EncoderConfig&, std::string*) {
      return std::make_unique<FakeEncoder>();
    };
    opts.region_params.window = 4;
    opts.region_params.min_busy = 2;
    opts.region_params.confirm = 1;
    opts.region_params.linger = 100;  // frames: never, here
    session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
    uint64_t t = 1'000'000;
    ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    uint32_t seed = 1;
    for (int i = 0; i < 10; ++i) {
      for (int y = 64; y < 192; ++y) {
        for (int x = 64; x < 256; ++x) {
          seed = seed * 1664525u + 1013904223u;
          std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);
        }
      }
      t += 16'667;
      ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    }
    ASSERT_EQ(host.stats().regions_opened, 1u) << "text " << text;
    int ticks = 0;
    while (host.stats().regions_closed == 0 && ticks < 10) {
      t += 100'000;
      ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
      ++ticks;
    }
    EXPECT_EQ(ticks, text ? 1 : 3);
    EXPECT_TRUE(host.work_pending()) << "text " << text;  // the sharp picture
    PipeStopper stop{host_end, viewer_end};
  }
}

TEST(Session, TextModeOffStillRefinesAndPolishesTextBesideAPhoto) {
  // Without text mode the same tile is what it always was: video (no
  // palette fits it as a whole), refined and polished.
  TextRig rig({});
  rig.Settle();
  const size_t after_key = rig.pictures;
  uint32_t seed = 61;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.Frame();
  EXPECT_EQ(rig.pictures, after_key + 1);
  EXPECT_TRUE(rig.host->work_pending());
  int frames = 0;
  for (; frames < 60 * TextRig::kFps && rig.host->work_pending(); ++frames) rig.Frame();
  EXPECT_FALSE(rig.host->work_pending());
  EXPECT_EQ(rig.pictures, after_key + 1 + 8 + 60);  // the defaults: refine_frames, still_refine_frames
  const size_t settled = rig.pictures;
  for (int f = 0; f < 3 * TextRig::kFps; ++f) rig.Frame();
  EXPECT_EQ(rig.pictures, settled);
}

TEST(Session, TextModeTakesPoorVideoAgainUntilItIsCloseToTheScreen) {
  // A photo's one picture comes out far from the screen (a busy picture at a
  // modest bitrate: blocks of plain colour beside sharp text). Measured on
  // the host's own decode of the picture, its cells are poor, not finished:
  // once the screen is still they are taken again from the next picture,
  // and only they: the text beside them, which the viewer has exactly, is
  // neither sent nor taken again. Close to the screen then, they are
  // finished, and nothing more is sent.
  MirrorLink link;
  TextRig rig({.text_mode = true}, true, &link);
  rig.Settle();
  const size_t after_key = rig.pictures;
  uint32_t seed = 61;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  link.percent = {0};
  rig.Frame();
  EXPECT_EQ(rig.pictures, after_key + 1);
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);  // poor
  EXPECT_EQ(rig.host->ShownQuality(TextHalf(1, 0)), 0);
  EXPECT_TRUE(rig.host->work_pending());
  // A source's idle loop has nothing to send for it until the encoder has
  // rested: a frame sent sooner would do nothing but count as a frame.
  EXPECT_FALSE(rig.host->work_pending(rig.t + 100'000));
  EXPECT_TRUE(rig.host->work_pending(rig.t + 500'000));
  const auto first = rig.host->stats();
  rig.Settle();
  EXPECT_EQ(rig.pictures, after_key + 2);  // one retake
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 1);  // finished
  EXPECT_EQ(rig.host->stats().lossless_tiles, first.lossless_tiles);  // no text sent again
  EXPECT_EQ(rig.Diff(TextHalf(1, 0)), 0u);  // ... nor taken from the picture (the fake decoder's is black)
  EXPECT_FALSE(rig.host->work_pending());
  const size_t settled = rig.pictures;
  for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
  EXPECT_EQ(rig.pictures, settled);
}

TEST(Session, TextModeLeavesVideoAsItIsWhenARetakeBringsItNoCloser) {
  // A cell a retake brings no closer to the screen is as good as the
  // encoder makes it there (colour at half resolution along sharp colour
  // edges): it is left as it is after that one retake, and nothing more is
  // sent. It is still poor, and the account says so: not finished video.
  MirrorLink link;
  link.always_starved = true;
  TextRig rig({.text_mode = true}, true, &link);
  rig.Settle();
  const size_t after_key = rig.pictures;
  uint32_t seed = 63;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.Frame();
  rig.Settle();
  EXPECT_EQ(rig.pictures, after_key + 1 + 1);
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);
  EXPECT_EQ(rig.host->AccountOf({64, 0, 16, 16}).worst, session::kPxLimit);
  EXPECT_FALSE(rig.host->work_pending());
  const size_t settled = rig.pictures;
  for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
  EXPECT_EQ(rig.pictures, settled);
}

TEST(Session, TextModeTakesVideoAgainAtMostTextVideoRetakesTimes) {
  // Each retake brings the cell closer (the encoder refines it) but never
  // close enough: it is taken text_video_retakes times, then left as it is.
  MirrorLink link;
  link.percent = {0, 50, 75, 90, 95};  // ~11, 17, 23, 31, 37 dB: closer every time
  TextRig rig({.text_mode = true, .text_video_retakes = 2}, true, &link);
  rig.Settle();
  link.percent = {0, 50, 75, 90, 95};  // (the keyframe's pictures had their own)
  const size_t after_key = rig.pictures;
  uint32_t seed = 64;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.Frame();
  rig.Settle();
  EXPECT_EQ(rig.pictures, after_key + 1 + 2);
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);  // poor, and left so
  EXPECT_EQ(rig.host->AccountOf({64, 0, 16, 16}).worst, session::kPxLimit);
  EXPECT_FALSE(rig.host->work_pending());
}

TEST(Session, TextModeTakesPoorVideoAgainWhileRetakesBringItAnyCloser) {
  // After a busy stretch the encoder refines a still cell a little with
  // each picture: a retake codes a source that did not change, and gets
  // what the rate control has to spare. Up to 3.6.4 a retake that gained
  // less than 1 dB ended it, and the cell counted as finished where it
  // was: after a real fast scroll, cells of a photo at 16 dB that four more
  // retakes brought to 23-30 dB. A cell is taken again while retakes change
  // it at all.
  MirrorLink link;
  TextRig rig({.text_mode = true}, true, &link);
  rig.Settle();
  link.percent = {0, 5, 10, 15, 100};  // ~11 dB, then 0.45 dB closer with each retake, then the screen
  const size_t after_key = rig.pictures;
  uint32_t seed = 65;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.Frame();
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);
  rig.Settle();
  EXPECT_EQ(rig.pictures, after_key + 1 + 4);
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 1);  // finished: measured close to the screen
  EXPECT_EQ(rig.host->AccountOf({64, 0, 16, 16}).worst, session::kPxPolished);
  EXPECT_FALSE(rig.host->work_pending());
}

TEST(Session, TextModeTakesPoorVideoAgainOnlyOnceTheEncoderHasRested) {
  // Right after a busy picture the encoder's rate control is still paying
  // for it, and a retake comes out as poor as the picture was. Poor cells
  // wait until no full-screen picture has been coded for half a second.
  MirrorLink link;
  TextRig rig({.text_mode = true}, true, &link);
  rig.Settle();
  const size_t after_key = rig.pictures;
  uint32_t seed = 66;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  link.percent = {0};
  rig.Frame();
  // Something else keeps the encoder busy (a photo changing elsewhere) for
  // longer than the tile needs to stand still.
  for (int f = 0; f < 30; ++f) {
    FillNoise(rig.px, TextRig::W, {192, 64, 64, 64}, seed);
    rig.Frame();
  }
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);  // still poor: not taken again yet
  const size_t busy = rig.pictures;
  // Then still: half a second later, the retake.
  for (int f = 0; f < 10; ++f) rig.Frame();
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);
  rig.Settle();
  EXPECT_GE(busy, after_key + 2);
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 1);
  EXPECT_FALSE(rig.host->work_pending());
}

TEST(Session, TextModeFinishesVideoCloseToTheScreenAtOnce) {
  // A picture that comes out close to the screen is all the video gets, as
  // without the mirror: finished at once, no picture after it.
  for (const bool mirrored : {true, false}) {
    MirrorLink link;
    TextRig rig({.text_mode = true}, true, mirrored ? &link : nullptr);
    rig.Settle();
    const size_t after_key = rig.pictures;
    uint32_t seed = 65;
    TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
    rig.Frame();
    EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 1) << mirrored;
    EXPECT_FALSE(rig.host->work_pending()) << mirrored;
    for (int f = 0; f < 10 * TextRig::kFps; ++f) rig.Frame();
    EXPECT_EQ(rig.pictures, after_key + 1) << mirrored;
    EXPECT_EQ(link.decoded > 0, mirrored);
  }
}

TEST(Session, TextModeWithoutTheMirrorFinishesEvenAPoorPicture) {
  // No mirror (or text_video_min_db 0): nothing measures the pictures, and
  // the one picture is finished whatever it is like, as before 3.5.
  for (const int min_db : {30, 0}) {
    MirrorLink link;
    link.always_starved = true;
    session::HostOptions o{.text_mode = true};
    o.text_video_min_db = min_db;
    TextRig rig(o, true, min_db > 0 ? nullptr : &link);
    rig.Settle();
    const size_t after_key = rig.pictures;
    uint32_t seed = 67;
    TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
    rig.Frame();
    rig.Settle();
    EXPECT_EQ(rig.pictures, after_key + 1) << min_db;
    EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 1) << min_db;
    EXPECT_EQ(link.decoded, 0u) << min_db;
  }
}

TEST(Session, NormalModeDoesNotDecodeItsPictures) {
  // Normal mode refines and polishes its video; the mirror is text mode's.
  MirrorLink link;
  TextRig rig({.text_mode = false}, true, &link);
  rig.Settle();
  uint32_t seed = 69;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  rig.Frame();
  rig.Settle();
  EXPECT_GT(rig.pictures, 0u);
  EXPECT_EQ(link.decoded, 0u);
}

TEST(Session, TurningTextModeOnStartsTheMirrorAtAKeyframe) {
  // The mirror has to have decoded every picture since a keyframe; it skips
  // normal mode's, so turning text mode on brings a keyframe.
  MirrorLink link;
  TextRig rig({.text_mode = false}, true, &link);
  rig.Settle();
  const auto before = rig.host->stats();
  rig.host->SetTextMode(true);
  EXPECT_TRUE(rig.host->keyframe_pending());
  rig.Frame();
  EXPECT_EQ(rig.host->stats().keyframes, before.keyframes + 1);
  EXPECT_GT(link.decoded, 0u);
  // Off and on again with no picture in between: still in step, no keyframe.
  rig.Settle();
  rig.host->SetTextMode(false);
  rig.host->SetTextMode(true);
  EXPECT_TRUE(rig.host->keyframe_pending());  // (off asked for one: exact colours again)
}

TEST(Session, TextModeTakesPoorVideoAgainWhenItComesBackFromTheCache) {
  // Poor video covered before its retake (a menu over it) goes into the
  // tile cache as poor; uncovered, it comes back as poor and is taken again
  // where it is.
  MirrorLink link;
  TextRig rig({.text_mode = true}, true, &link);
  rig.Settle();
  uint32_t seed = 71;
  TextBesidePhoto(rig.px, TextRig::W, 1, 0, seed);
  const std::vector<uint8_t> screen = rig.px;
  link.percent = {0};
  rig.Frame();
  // Something else keeps changing (a spinner), so the screen is not still
  // and no retake comes; the photo's tile stands still long enough to be
  // stored when it is covered.
  for (int f = 0; f < 12; ++f) {
    for (int y = 64; y < 128; ++y) std::memset(&rig.px[(static_cast<size_t>(y) * TextRig::W + 192) * 4], 100 + 7 * f, 64 * 4);
    rig.Frame();
  }
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);
  const std::vector<uint8_t> spun = rig.px;
  for (int y = 0; y < 64; ++y) {
    for (int x = 64; x < 128; ++x) std::memset(&rig.px[(static_cast<size_t>(y) * TextRig::W + x) * 4], 120, 3);
  }
  rig.Frame();
  rig.Settle(20);
  const auto covered = rig.host->stats();
  const size_t pictures = rig.pictures;
  rig.px = spun;
  rig.Frame();
  EXPECT_EQ(rig.host->stats().cached_tiles, covered.cached_tiles + 1);
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 2);  // poor, as it was stored
  EXPECT_TRUE(rig.host->work_pending());
  rig.Settle();
  EXPECT_EQ(rig.pictures, pictures + 1);  // the retake
  EXPECT_EQ(rig.host->ShownQuality(PhotoHalf(1, 0)), 1);
  EXPECT_EQ(rig.host->stats().lossless_tiles, covered.lossless_tiles);
  EXPECT_FALSE(rig.host->work_pending());
}

// "Blurry while it moves, clear once it stops": what stands still is exact
// (or measured) soon after it stopped, whatever else goes on around it.

TEST(Session, TextModeSendsOnlyTheVideoOfADroppedPictureAgain) {
  // A tile of text with two cells of a photo in opposite corners goes by
  // cells: the text losslessly, the rect around the photo cells (the whole
  // tile) from the picture, where the text is flattened. The encoder drops
  // that picture. Up to 3.4 the rect was listed with the next one, which
  // painted the flattened tile over the text the viewer had just received (a
  // menu bar item stayed a block of its background colour until it next
  // changed), and up to 3.9 the tile was sent again with its text. The
  // viewer has the text: only the photo's cells go with the next picture.
  TextRig rig({.text_mode = true});
  rig.Settle();
  uint32_t seed = 71;
  const Rect tile{64, 0, 64, 64};
  FillStrokes(rig.px, TextRig::W, tile, seed);
  FillNoise(rig.px, TextRig::W, {64, 0, 16, 16}, seed);
  FillNoise(rig.px, TextRig::W, {112, 48, 16, 16}, seed);
  const Rect text{80, 0, 48, 48};  // cells of text inside the rect around the photo cells
  const size_t before = rig.pictures;
  rig.encoder->drop_next = true;
  rig.Frame();
  EXPECT_EQ(rig.pictures, before);  // dropped
  EXPECT_EQ(rig.Diff(text), 0u);    // the text came with the frame
  EXPECT_EQ(rig.host->ShownQuality(text), 0);
  EXPECT_EQ(rig.host->ShownQuality(tile), 2);  // the photo's cells did not
  EXPECT_TRUE(rig.host->work_pending());
  const uint64_t lossless = rig.host->stats().lossless_tiles;
  rig.Settle();
  EXPECT_EQ(rig.pictures, before + 1);
  EXPECT_EQ(rig.host->stats().lossless_tiles, lossless);  // no text again
  EXPECT_EQ(rig.Diff(text), 0u);
  EXPECT_EQ(rig.host->ShownQuality(text), 0);
  EXPECT_EQ(rig.host->ShownQuality(tile), 1);  // the photo cells: finished video
  EXPECT_FALSE(rig.host->work_pending());
}

namespace {

// Twelve tiles in a row or two of a 512 x 192 screen, each with a strip at its
// left that is new in every frame (`strip` false: it stands) and text in the
// rest of it.
struct BusyStrips {
  static constexpr int W = 512, H = 192, kFps = 30;
  std::unique_ptr<transport::LocalPipeEndpoint> host_end, viewer_end;
  FakeEncoder* encoder = new FakeEncoder();
  std::unique_ptr<session::HostSession> host;
  std::vector<uint8_t> px = std::vector<uint8_t>(static_cast<size_t>(W) * H * 4, 245);
  uint64_t t = 1'000'000;
  uint32_t seed = 83;
  BusyStrips() {
    auto [a, b] = transport::MakeLocalPipe();
    host_end = std::move(a);
    viewer_end = std::move(b);
    host = std::make_unique<session::HostSession>(
        host_end.get(), std::unique_ptr<FakeEncoder>(encoder), W, H,
        session::HostOptions{.text_mode = true, .fps = kFps, .bitrate_bps = 20'000'000});
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    host->OnFrame({{px.data(), W, H, W * 4}, {}, t});
    for (int f = 0; f < 10; ++f) Frame(false, false);
  }
  ~BusyStrips() {
    host_end.reset();
    viewer_end.reset();
  }
  static Rect Text(int k) { return {k % 6 * 64 + 16, k / 6 * 64, 48, 64}; }
  void Frame(bool strip, bool text) {
    for (int k = 0; k < 12; ++k) {
      if (strip) FillNoise(px, W, {k % 6 * 64, k / 6 * 64, 16, 64}, seed);
      if (text) FillStrokes(px, W, Text(k), seed);
    }
    t += 1'000'000 / kFps;
    host->OnFrame({{px.data(), W, H, W * 4}, {}, t});
  }
  int WorstText() const {
    int worst = 0;
    for (int k = 0; k < 12; ++k) worst = std::max(worst, host->ShownQuality(Text(k)));
    return worst;
  }
};

}  // namespace

TEST(Session, TextModeMakesTextThatRestsExactBesideWhatGoesOnMoving) {
  // Text moves with everything around it and goes as video. It comes to rest,
  // while a strip in each of its tiles goes on. Up to 3.9 what a tile was owed
  // waited until all of it had rested, and the text stayed soft beside the
  // strip for as long as that moved.
  BusyStrips rig;
  for (int f = 0; f < 4; ++f) rig.Frame(true, true);
  EXPECT_EQ(rig.WorstText(), 2);  // in motion: video
  int frames = 0;
  while (rig.WorstText() != 0 && frames < 30) {
    rig.Frame(true, false);
    ++frames;
  }
  EXPECT_LE(frames, 6);  // 100 ms of rest, then its turn
  const uint64_t lossless = rig.host->stats().lossless_tiles;
  for (int f = 0; f < 10; ++f) rig.Frame(true, false);
  EXPECT_EQ(rig.WorstText(), 0);
  EXPECT_EQ(rig.host->stats().lossless_tiles, lossless);  // and it is sent once
}

TEST(Session, TextModeDoesNotLetTextWaitForPicturesTheEncoderDrops) {
  // Text in motion went as video, and the encoder drops that picture and all
  // that follow, as VideoToolbox does for a while after a keyframe on a slow
  // path. What the viewer lacks waits for the next picture (kPxOld), but text
  // must not: it has its turn once it has rested, as if the picture had come.
  BusyStrips rig;
  for (int f = 0; f < 4; ++f) {
    rig.encoder->drop_next = true;
    rig.Frame(false, true);
  }
  EXPECT_EQ(rig.WorstText(), 2);
  for (int f = 0; f < 5; ++f) {
    rig.encoder->drop_next = true;
    rig.Frame(false, false);
  }
  EXPECT_EQ(rig.WorstText(), 0);
}

TEST(Session, TextModeLeavesNothingUnfinishedWithoutWorkForIt) {
  // Tiles of text and photo cells change now and then while the encoder drops
  // a third of its pictures. Whatever came of it, work is pending until every
  // cell is final. (The rule itself, whatever path a cell took.)
  TextRig rig({.text_mode = true});
  rig.Settle();
  uint32_t seed = 97;
  auto dice = [&](uint32_t n) { return (seed = seed * 1103515245u + 12345u) >> 16 & 0x7fff ? (seed >> 16) % n : 0u; };
  for (int round = 0; round < 40; ++round) {
    for (uint32_t k = 0; k < 1 + dice(6); ++k) {
      const Rect cell{static_cast<int32_t>(dice(16)) * 16, static_cast<int32_t>(dice(8)) * 16, 16, 16};
      dice(2) ? FillStrokes(rig.px, TextRig::W, cell, seed) : FillNoise(rig.px, TextRig::W, cell, seed);
    }
    rig.encoder->drop_next = dice(3) == 0;
    rig.Frame();
    if (dice(4) != 0) continue;
    rig.encoder->drop_next = false;
    rig.Settle(1);
    ASSERT_FALSE(rig.host->work_pending());
    for (int y = 0; y < TextRig::H; y += 16) {
      for (int x = 0; x < TextRig::W; x += 16) {
        ASSERT_LE(rig.host->ShownQuality({x, y, 16, 16}), 1) << "round " << round << ", cell " << x << "," << y;
      }
    }
  }
}

namespace {

// A page that scrolls behind a box that stays put (a chat's input box, a
// toolbar): the screen is the page from row `offset` on, with `box` painted
// over it at `at`.
struct PageBehindABox {
  int w, h;
  std::vector<uint8_t> page, box, screen;
  Rect at;
  PageBehindABox(int width, int height, int page_h, const Rect& box_at, uint32_t seed)
      : w(width), h(height), page(static_cast<size_t>(width) * page_h * 4, 250),
        box(static_cast<size_t>(box_at.w) * box_at.h * 4, 250), screen(static_cast<size_t>(width) * height * 4), at(box_at) {
    for (int y = 4; y + 12 <= page_h; y += 16) FillText(page, w, {8, y, w - 16, 10}, seed, 6);
    NewBox(seed);
  }
  void NewBox(uint32_t& seed) { FillText(box, at.w, {0, 0, at.w, at.h}, seed, 6); }
  const std::vector<uint8_t>& At(int offset) {
    std::memcpy(screen.data(), page.data() + static_cast<size_t>(offset) * w * 4, screen.size());
    for (int y = 0; y < at.h; ++y) {
      std::memcpy(&screen[(static_cast<size_t>(at.y + y) * w + at.x) * 4], &box[static_cast<size_t>(y) * at.w * 4],
                  static_cast<size_t>(at.w) * 4);
    }
    for (size_t i = 3; i < screen.size(); i += 4) screen[i] = 255;
    return screen;
  }
};

}  // namespace

TEST(Session, TextModeStillOwesATileThatMovedWhatStayedPutInIt) {
  // A box of text fills the lower half of a row of tiles; the page behind
  // it fills the rest of the screen. The box renders again in every frame
  // for a moment (motion: its tiles go as video and are owed), then stands,
  // and the page starts to scroll, a tile and a half a frame. The upper
  // halves of the box's tiles now arrive by copies from tiles that are
  // exact, and nothing in them is left to code: they used to count as exact,
  // as good as what the copies brought, and what they were owed was dropped.
  // The box stayed video for good (in a real chat window, the text of the
  // input box until it next changed). A tile that moved is judged by the
  // pixels it holds, always.
  constexpr int W = 640, H = 448, kFps = 30, kStep = 96, kSteps = 3;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  const Rect box{0, 224, W, 32};  // the lower half of the tiles of row 3
  uint32_t seed = 41;
  PageBehindABox scene(W, H, H + kStep * kSteps, box, seed);
  uint64_t t = 1'000'000;
  auto show = [&](int step, uint64_t dt) {
    t += dt;
    host.OnFrame({{scene.At(step * kStep).data(), W, H, W * 4}, {}, t});
  };
  show(0, 0);
  for (int k = 0; k < 20 && host.work_pending(); ++k) show(0, 100'000);
  ASSERT_EQ(host.ShownQuality({0, 0, W, H}), 0);
  for (int f = 0; f < 6; ++f) {
    scene.NewBox(seed);
    show(0, 1'000'000 / kFps);
  }
  ASSERT_EQ(host.ShownQuality(box), 2);  // in motion: video, owed
  for (int i = 1; i <= kSteps; ++i) {
    show(i, 1'000'000 / kFps);
    EXPECT_TRUE(host.work_pending()) << "step " << i;
  }
  // It stops: the idle loop's re-submits until nothing is pending.
  for (int k = 0; k < 20 && host.work_pending(); ++k) show(kSteps, 100'000);
  EXPECT_EQ(host.ShownQuality(box), 0);
  EXPECT_EQ(host.ShownQuality({0, 0, W, H}), 0);
  const std::vector<uint8_t> want = scene.At(kSteps * kStep);
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(want, W, H, frames), "");
}

TEST(Session, TextModeLeavesWhatStandsStillInATileThatMovesAsTheViewerHasIt) {
  // A box of text fills the lower half of a row of tiles and stands; the
  // upper half of those tiles renders again in every frame (a page moving
  // behind the box in a way no copy explains). The tiles are motion and go
  // to the encoder, and used to go whole: the box, which the viewer had
  // exactly, turned to video in every frame and was exact again only once
  // the whole tile had rested (in a real fast scroll of a chat, the input
  // box after 8 to 10 s). Only the cells that changed are coded.
  constexpr int W = 640, H = 448, kFps = 30;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H,
                            {.text_mode = true, .context_tiles = true, .fps = kFps, .bitrate_bps = 20'000'000});
  session::ViewerSession viewer(nullptr, std::make_unique<FakeDecoder>());
  Shown shown;
  shown.Attach(viewer);
  viewer.Attach(viewer_end.get());
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 250);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  const Rect box{0, 224, W, 32}, above{0, 192, W, 32};  // the two halves of the tiles of row 3
  uint32_t seed = 43;
  FillText(px, W, box, seed, 6);
  uint64_t t = 1'000'000;
  auto frame = [&](uint64_t dt) {
    t += dt;
    host.OnFrame({{px.data(), W, H, W * 4}, {}, t});
  };
  frame(0);
  for (int k = 0; k < 20 && host.work_pending(); ++k) frame(100'000);
  ASSERT_EQ(host.ShownQuality(box), 0);
  for (int f = 0; f < 10; ++f) {
    FillText(px, W, above, seed, 6);
    frame(1'000'000 / kFps);
    EXPECT_EQ(host.ShownQuality(box), 0) << "frame " << f;
  }
  EXPECT_EQ(host.ShownQuality(above), 2);  // in motion: video, owed
  for (int k = 0; k < 20 && host.work_pending(); ++k) frame(100'000);
  EXPECT_EQ(host.ShownQuality({0, 0, W, H}), 0);
  const uint64_t frames = host.stats().frames_encoded;
  PipeStopper stop{host_end, viewer_end};
  EXPECT_EQ(shown.Differences(px, W, H, frames), "");
}

TEST(Session, TextModeTellsTheEncoderHowManyPicturesReallyCome) {
  // VideoToolbox shares the bitrate out over the rate it is told. Up to
  // 3.10.0 that was 60 whatever came, and on a screen that draws a few
  // pictures a second the ones after a large one were dropped. The screen
  // here is noise: every frame makes a picture.
  constexpr int W = 200, H = 120;
  uint32_t seed = 1;
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4);
  uint64_t t = 1'000'000;
  auto play = [&](session::HostSession& host, int frames, uint64_t every_us) {
    for (int i = 0; i < frames; ++i, t += every_us) {
      for (size_t k = 0; k < px.size(); k += 4) {
        seed = seed * 1664525u + 1013904223u;
        std::memcpy(&px[k], &seed, 3);
      }
      ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
    }
  };
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  auto made = std::make_unique<FakeEncoder>();
  const FakeEncoder& enc = *made;
  session::HostSession host(host_end.get(), std::move(made), W, H, {.text_mode = true, .fps = 60});
  play(host, 1, 200'000);
  ASSERT_EQ(enc.fps.size(), 1u);
  EXPECT_EQ(enc.fps.back(), 15);  // never less
  play(host, 10, 200'000);
  EXPECT_EQ(enc.fps.back(), 15);
  play(host, 25, 40'000);
  EXPECT_NEAR(enc.fps.back(), 25, 1);
  play(host, 70, 16'667);
  EXPECT_EQ(enc.fps.back(), 60);  // never more than the screen may have
  play(host, 10, 200'000);
  EXPECT_EQ(enc.fps.back(), 15);
  // Normal mode has the bandwidth's bitrate and keeps the full rate.
  host.SetTextMode(false);
  play(host, 5, 200'000);
  EXPECT_EQ(enc.fps.back(), 60);
  host.SetTextMode(true);
  play(host, 1, 200'000);
  EXPECT_EQ(enc.fps.back(), 15);
  PipeStopper stop{host_end, viewer_end};
}

TEST(Session, TextModeTellsAVideoAreasEncoderItsOwnRate) {
  // A film of 30 pictures a second on a screen that otherwise stands still.
  constexpr int W = 320, H = 256;
  auto [host_end, viewer_end] = transport::MakeLocalPipe();
  FakeEncoder* area = nullptr;
  session::HostOptions opts;
  opts.text_mode = true;
  opts.fps = 60;
  opts.region_encoder_factory = [&](const codec::EncoderConfig&, std::string*) {
    auto e = std::make_unique<FakeEncoder>();
    area = e.get();
    return e;
  };
  opts.region_params.window = 4;
  opts.region_params.min_busy = 2;
  opts.region_params.confirm = 1;
  opts.region_params.linger = 3;
  session::HostSession host(host_end.get(), std::make_unique<FakeEncoder>(), W, H, opts);
  std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 50);
  uint32_t seed = 1;
  uint64_t t = 1'000'000;
  for (int i = 0; i < 60; ++i, t += 33'333) {
    for (int y = 64; y < 192; ++y) {
      for (int x = 64; x < 256; ++x) {
        seed = seed * 1664525u + 1013904223u;
        std::memcpy(&px[(static_cast<size_t>(y) * W + x) * 4], &seed, 3);
      }
    }
    ASSERT_TRUE(host.OnFrame({{px.data(), W, H, W * 4}, {}, t}));
  }
  ASSERT_NE(area, nullptr);
  ASSERT_GT(area->fps.size(), 31u);
  EXPECT_EQ(area->fps.front(), 15);
  EXPECT_NEAR(area->fps.back(), 30, 1);
  PipeStopper stop{host_end, viewer_end};
}
