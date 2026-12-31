// Encoders and decoders that stop working: macOS runs them in other
// processes, which can die, and their sessions can go bad. Each is replaced,
// for as long as it takes, and the picture goes on. With fakes that fail
// until they are replaced; the screen is compared pixel by pixel.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "capture/capturer.h"
#include "log/log.h"
#include "rdacore/host.h"
#include "session/host_session.h"
#include "session/link.h"
#include "session/viewer_session.h"
#include "transport/local_pipe.h"

using namespace rdacore;

namespace {

// ---- a codec that loses nothing -------------------------------------------
// A picture holds its input as it is, the stream it belongs to and its number
// there. As with a real one it cannot be decoded without the pictures before
// it, back to a keyframe of the same encoder: a decoder that is given one
// that refers to a lost picture fails.

constexpr int kForever = 1 << 30;

struct Plan {
  int good = kForever;  // pictures it makes (or decodes) before it breaks for good; < 0: it cannot be made
  std::vector<int> drops = {};   // calls it answers with no picture and no error, as VideoToolbox may
  std::vector<int> faults = {};  // calls that fail, though it works on afterwards
  bool mute = false;             // a decoder: broken, it reports no error, and nothing comes out
};

// The process the decoders run in. When it dies every decoder made so far
// fails for good, with keyframes too, as VideoToolbox's do; new ones work.
struct Service {
  std::atomic<int> life{0};
  void Die() { ++life; }
};

class ExactEncoder final : public codec::IHevcEncoder {
 public:
  explicit ExactEncoder(Plan plan) : plan_(std::move(plan)) {
    static std::atomic<uint32_t> streams{0};
    stream_ = ++streams;
  }
  std::string name() const override { return "exact"; }
  void SetBitrate(int64_t) override {}
  const std::string& last_error() const override { return err_; }
  std::optional<codec::HevcAccessUnit> Encode(const tile::ImageView& img, uint64_t, bool key) override {
    err_.clear();
    const int call = calls_++;
    if (made_ >= plan_.good || Has(plan_.faults, call)) {
      err_ = "simulated encoder failure";
      return std::nullopt;
    }
    if (Has(plan_.drops, call)) return std::nullopt;
    if (key) number_ = 0;
    ++made_;
    codec::HevcAccessUnit au;
    au.keyframe = key;
    if (key) au.parameter_sets = {{codec::kNalVps << 1, 1}};
    std::vector<uint8_t> nal = {static_cast<uint8_t>((key ? codec::kNalIdrWRadl : 1) << 1), 1};
    const uint32_t head[4] = {stream_, number_++, static_cast<uint32_t>(img.width), static_cast<uint32_t>(img.height)};
    nal.resize(2 + sizeof head + static_cast<size_t>(img.width) * img.height * 4);
    std::memcpy(nal.data() + 2, head, sizeof head);
    for (int y = 0; y < img.height; ++y) {
      std::memcpy(nal.data() + 2 + sizeof head + static_cast<size_t>(y) * img.width * 4,
                  img.data + static_cast<size_t>(y) * img.stride, static_cast<size_t>(img.width) * 4);
    }
    codec::AppendLengthPrefixed(nal, au.nal_data);
    return au;
  }

 private:
  static bool Has(const std::vector<int>& v, int n) { return std::find(v.begin(), v.end(), n) != v.end(); }
  Plan plan_;
  uint32_t stream_ = 0, number_ = 0;
  int calls_ = 0, made_ = 0;
  std::string err_;
};

class ExactDecoder final : public codec::IHevcDecoder {
 public:
  explicit ExactDecoder(Plan plan = {}, Service* service = nullptr)
      : plan_(std::move(plan)), service_(service), life_(service ? service->life.load() : 0) {}
  std::string name() const override { return "exact"; }
  const std::string& last_error() const override { return err_; }
  bool Decode(const std::vector<std::vector<uint8_t>>& ps, const std::vector<uint8_t>& nal, uint64_t pts,
              const codec::DecodedFrameFn& on_frame) override {
    err_.clear();
    if (decoded_ >= plan_.good || (service_ && service_->life != life_)) {
      return plan_.mute || Fail("simulated decoder failure");
    }
    uint32_t head[4];
    if (nal.size() < 6 + sizeof head) return Fail("cut off");
    std::memcpy(head, nal.data() + 6, sizeof head);
    if (!ps.empty()) {
      stream_ = head[0];
      next_ = 0;
    }
    if (stream_ != head[0] || next_ != head[1]) return Fail("a picture it refers to is missing");
    ++next_;
    ++decoded_;
    const auto w = static_cast<int32_t>(head[2]), h = static_cast<int32_t>(head[3]);
    on_frame({nal.data() + 6 + sizeof head, w, h, w * 4}, pts);
    return true;
  }

 private:
  bool Fail(const char* why) {
    err_ = why;
    return false;
  }
  Plan plan_;
  Service* service_;
  int life_;
  uint32_t stream_ = 0, next_ = 0;
  int decoded_ = 0;
  std::string err_;
};

// Makes encoders by plan, one after the other (the last plan goes on), and
// remembers when each was asked for.
class Encoders {
 public:
  explicit Encoders(std::deque<Plan> plans) : plans_(std::move(plans)) {}
  std::function<std::unique_ptr<codec::IHevcEncoder>(const codec::EncoderConfig&, std::string*)> Factory() {
    return [this](const codec::EncoderConfig&, std::string* error) -> std::unique_ptr<codec::IHevcEncoder> {
      std::lock_guard<std::mutex> lock(mu_);
      asked_us_.push_back(capture::MonotonicMicros());
      Plan plan = plans_.front();
      if (plans_.size() > 1) plans_.pop_front();
      if (plan.good >= 0) return std::make_unique<ExactEncoder>(std::move(plan));
      if (error) *error = "simulated: no encoder";
      return nullptr;
    };
  }
  std::vector<uint64_t> asked_us() {
    std::lock_guard<std::mutex> lock(mu_);
    return asked_us_;
  }
  size_t asked() { return asked_us().size(); }

 private:
  std::mutex mu_;
  std::deque<Plan> plans_;
  std::vector<uint64_t> asked_us_;
};

// ---- what the tests look at -------------------------------------------------

bool WaitUntil(const std::function<bool()>& done, int ms = 5000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < end) {
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return done();
}

// The library's log while it lives.
class LogLines {
 public:
  LogLines() {
    log::SetSink([](void* self, int, const char* m) { static_cast<LogLines*>(self)->Add(m); }, this, log::Level::kInfo);
  }
  ~LogLines() { log::SetSink(nullptr, nullptr, log::Level::kInfo); }
  size_t Count(const std::string& part) {
    std::lock_guard<std::mutex> lock(mu_);
    size_t n = 0;
    for (const auto& l : lines_) n += l.find(part) != std::string::npos;
    return n;
  }
  std::string All() {
    std::lock_guard<std::mutex> lock(mu_);
    std::string out;
    for (const auto& l : lines_) out += "\n  " + l;
    return out;
  }

 private:
  void Add(const char* m) {
    std::lock_guard<std::mutex> lock(mu_);
    lines_.push_back(m);
  }
  std::mutex mu_;
  std::vector<std::string> lines_;
};

// A screen whose every pixel is new with every Change (too many colours for
// the lossless layer).
struct Screen {
  int w, h;
  std::vector<uint8_t> px;
  uint32_t seed = 1;
  Screen(int width, int height) : w(width), h(height), px(static_cast<size_t>(width) * height * 4, 60) { Change(); }
  void Change() { Change({0, 0, w, h}); }
  void Change(const Rect& r) {
    for (int y = r.y; y < r.bottom(); ++y) {
      for (int x = r.x; x < r.right(); ++x) {
        seed = seed * 1664525u + 1013904223u;
        std::memcpy(&px[(static_cast<size_t>(y) * w + x) * 4], &seed, 3);
      }
    }
  }
  ImageView view() const { return {px.data(), w, h, w * 4}; }
};

// What a viewer shows.
class Shown {
 public:
  void Attach(session::ViewerSession& viewer) {
    viewer.SetFrameHandler([this](const ImageView& img, const std::vector<Rect>&, uint64_t, uint64_t) {
      std::lock_guard<std::mutex> lock(mu_);
      w_ = img.width;
      px_.assign(img.data, img.data + static_cast<size_t>(img.stride) * img.height);
    });
  }
  bool Is(const Screen& s, int ms = 5000) {
    return WaitUntil(
        [&] {
          std::lock_guard<std::mutex> lock(mu_);
          if (w_ != s.w || px_.size() != s.px.size()) return false;
          for (size_t i = 0; i < px_.size(); i += 4) {
            if (std::memcmp(&px_[i], &s.px[i], 3) != 0) return false;
          }
          return true;
        },
        ms);
  }

 private:
  std::mutex mu_;
  int w_ = 0;
  std::vector<uint8_t> px_;
};

// A viewer with the fake decoder at the far end of a Host's transport.
class TestViewer {
 public:
  explicit TestViewer(std::unique_ptr<Transport> t) : transport_(std::move(t)) {
    session_.SetDecoderFactory([] { return std::make_unique<ExactDecoder>(); });
    shown_.Attach(session_);
    session_.Attach(transport_.get(), /*own_receiver=*/false);
    session::Link::Handlers h;
    h.on_raw = [this](Channel ch, std::span<const uint8_t> b) { session_.OnReceive(ch, b); };
    link_ = std::make_unique<session::Link>(session::Link::Role::kViewer, transport_.get(), session::LinkOptions{},
                                            std::move(h));
    transport_->SetReceiver([this](Channel ch, std::span<const uint8_t> b) { link_->OnReceive(ch, b); });
    link_->Start();
  }
  ~TestViewer() {
    link_->Shutdown();
    session_.Stop();
    transport_.reset();
  }
  bool Connected() {
    return WaitUntil([&] { return link_->state() == ConnectionState::kConnected; });
  }
  bool Shows(const Screen& s) { return shown_.Is(s); }
  ViewerStats stats() const { return session_.stats(); }

 private:
  Shown shown_;
  session::ViewerSession session_{nullptr, std::make_unique<ExactDecoder>()};
  std::unique_ptr<session::Link> link_;
  std::unique_ptr<Transport> transport_;
};

// A host session and a viewer session over a pipe.
struct Pair {
  static constexpr Rect kArea{64, 64, 192, 128};
  std::unique_ptr<transport::LocalPipeEndpoint> host_end, viewer_end;
  Service service;                // the viewer's decoders run in it
  std::deque<Plan> new_decoders;  // what the viewer's factory makes, one after the other; then good ones
  std::atomic<int> made{0};
  std::unique_ptr<session::HostSession> host;
  std::unique_ptr<session::ViewerSession> viewer;
  Shown shown;
  Screen screen{320, 256};
  uint64_t t = 1'000'000;

  static session::HostOptions VideoOnly() {
    session::HostOptions o;
    o.lossless = false;
    o.detect_moves = false;
    o.refine_frames = 0;
    // An area opens in its third busy frame.
    o.region_params.window = 4;
    o.region_params.min_busy = 2;
    o.region_params.confirm = 1;
    return o;
  }
  explicit Pair(const session::HostOptions& o, Plan first = {}) {
    auto [a, b] = transport::MakeLocalPipe();
    host_end = std::move(a);
    viewer_end = std::move(b);
    host = std::make_unique<session::HostSession>(host_end.get(), std::make_unique<ExactEncoder>(Plan{}), screen.w,
                                                  screen.h, o);
    viewer = std::make_unique<session::ViewerSession>(nullptr, std::make_unique<ExactDecoder>(std::move(first), &service));
    viewer->SetDecoderFactory([this]() -> std::unique_ptr<codec::IHevcDecoder> {
      ++made;
      Plan plan;
      if (!new_decoders.empty()) {
        plan = new_decoders.front();
        new_decoders.pop_front();
      }
      if (plan.good < 0) return nullptr;
      return std::make_unique<ExactDecoder>(std::move(plan), &service);
    });
    shown.Attach(*viewer);
    viewer->Attach(viewer_end.get());
  }
  ~Pair() {
    host_end.reset();
    viewer_end.reset();
    viewer->Stop();
  }
  // The screen as it is now, `ms` later.
  void Frame(int ms = 16) {
    t += static_cast<uint64_t>(ms) * 1000;
    host->OnFrame({screen.view(), {}, t});
  }
  void Play(int frames, int ms = 16) {
    for (int i = 0; i < frames; ++i) {
      screen.Change(kArea);
      Frame(ms);
    }
  }
  bool Shows(int ms = 5000) { return shown.Is(screen, ms); }
  bool Asked(uint64_t times) {
    return WaitUntil([&] { return host->stats().keyframe_requests >= times; });
  }
  // As Host's idle thread does while the screen stands still: sends a
  // refresh that was asked for. Until the viewer shows the screen.
  bool ShowsWhileStill(int ms) {
    return WaitUntil(
        [&] {
          if (host->keyframe_pending()) Frame();
          return Shows(0);
        },
        ms);
  }
};

// A door viewers come through one after the other: the host's end of a pipe,
// which NextPeer replaces with that of the next pipe.
class Door final : public Transport {
 public:
  using Pipes = std::deque<std::unique_ptr<Transport>>;
  explicit Door(std::shared_ptr<Pipes> pipes) : pipes_(std::move(pipes)), pipe_(std::move(pipes_->front())) {
    pipes_->pop_front();
  }
  bool Send(Channel ch, std::span<const uint8_t> b) override { return pipe_->Send(ch, b); }
  void SetReceiver(ReceiveFn fn) override { pipe_->SetReceiver(std::move(fn)); }
  void Close() override { pipe_->Close(); }
  std::unique_ptr<Transport> NextPeer(std::string* error) override {
    if (!pipes_->empty()) return std::make_unique<Door>(pipes_);
    if (error) *error = "nobody else";
    return nullptr;
  }

 private:
  std::shared_ptr<Pipes> pipes_;
  std::unique_ptr<Transport> pipe_;
};

// Everything through the full-screen encoder, a picture for every change.
HostConfig VideoOnly(Encoders& encoders) {
  HostConfig c;
  c.lossless = false;
  c.detect_moves = false;
  c.refine_frames = 0;
  c.video_regions = false;
  c.keep_serving = false;
  c.encoder_factory = encoders.Factory();
  return c;
}

}  // namespace

// ---- the host's encoder ------------------------------------------------------

TEST(HostRecovery, AnEncoderThatStopsWorkingIsReplacedAndThePictureGoesOn) {
  LogLines log;
  Encoders encoders({{.good = 6}, {}});
  auto [host_end, viewer_end] = CreateLocalPipe();
  Host host(std::move(host_end), VideoOnly(encoders));
  TestViewer viewer(std::move(viewer_end));
  ASSERT_TRUE(viewer.Connected());
  Screen screen(256, 128);
  int refused = 0;
  for (int i = 0; i < 20; ++i) {
    screen.Change();
    refused += !host.SubmitFrame(screen.view(), capture::MonotonicMicros());
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
  }
  EXPECT_TRUE(viewer.Shows(screen)) << log.All();
  // Two pictures failed, then came the new encoder. The viewer had nothing to
  // ask for: what it got it could decode. (A failed one may have been the
  // idle thread's.)
  EXPECT_LE(refused, 2);
  EXPECT_EQ(encoders.asked(), 2u);
  EXPECT_EQ(host.stats().encode_errors, 2u);
  EXPECT_EQ(host.stats().resolution_changes, 0u);
  EXPECT_EQ(viewer.stats().decode_errors, 0u);
  EXPECT_EQ(viewer.stats().keyframe_requests, 0u);
  EXPECT_EQ(log.Count("the video encoder stopped working"), 1u) << log.All();
  EXPECT_EQ(log.Count("the video encoder works again"), 1u) << log.All();
}

TEST(HostRecovery, AStillScreenIsShownToo) {
  // The last change before the screen stands still is the one that fails:
  // no frame comes after it.
  Encoders encoders({{.good = 3}, {}});
  auto [host_end, viewer_end] = CreateLocalPipe();
  Host host(std::move(host_end), VideoOnly(encoders));
  TestViewer viewer(std::move(viewer_end));
  ASSERT_TRUE(viewer.Connected());
  Screen screen(256, 128);
  for (int i = 0; i < 100 && host.stats().encode_errors == 0; ++i) {
    screen.Change();
    host.SubmitFrame(screen.view(), capture::MonotonicMicros());
  }
  EXPECT_TRUE(viewer.Shows(screen));
  EXPECT_EQ(host.stats().encode_errors, 2u);
  EXPECT_EQ(encoders.asked(), 2u);
}

TEST(HostRecovery, WhenNoEncoderCanBeMadeItIsTriedOnceASecondUntilOneCan) {
  LogLines log;
  Encoders encoders({{.good = -1}, {.good = -1}, {}});
  auto [host_end, viewer_end] = CreateLocalPipe();
  Host host(std::move(host_end), VideoOnly(encoders));
  std::atomic<int> reported{0};
  host.SetErrorHandler([&](const std::string&) { ++reported; });
  TestViewer viewer(std::move(viewer_end));
  ASSERT_TRUE(viewer.Connected());
  Screen screen(256, 128);
  std::string err;
  // Frames that come meanwhile are refused, and the newest is kept: it is
  // shown though no other comes.
  for (int i = 0; i < 20; ++i) {
    screen.Change();
    EXPECT_FALSE(host.SubmitFrame(screen.view(), capture::MonotonicMicros(), {}, &err));
    EXPECT_NE(err.find("simulated: no encoder"), std::string::npos) << err;
  }
  EXPECT_TRUE(viewer.Shows(screen)) << log.All();
  const auto asked = encoders.asked_us();
  ASSERT_EQ(asked.size(), 3u);
  for (size_t i = 1; i < asked.size(); ++i) EXPECT_GE(asked[i] - asked[i - 1], 1'000'000u) << i;
  EXPECT_EQ(reported, 1);  // the application hears of it once, not with every try
  EXPECT_EQ(log.Count("the video encoder works again"), 1u) << log.All();
  // And from then on as ever.
  screen.Change();
  EXPECT_TRUE(host.SubmitFrame(screen.view(), capture::MonotonicMicros(), {}, &err)) << err;
  EXPECT_TRUE(viewer.Shows(screen));
}

TEST(HostRecovery, EncodersThatBreakAtOnceAreReplacedAtMostOnceASecond) {
  LogLines log;
  Encoders encoders({{.good = 2}, {.good = 0}, {.good = 0}, {}});
  auto [host_end, viewer_end] = CreateLocalPipe();
  Host host(std::move(host_end), VideoOnly(encoders));
  TestViewer viewer(std::move(viewer_end));
  ASSERT_TRUE(viewer.Connected());
  Screen screen(128, 64);
  for (int i = 0; i < 1000 && log.Count("the video encoder works again") == 0; ++i) {
    screen.Change();
    host.SubmitFrame(screen.view(), capture::MonotonicMicros());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(viewer.Shows(screen)) << log.All();
  const auto asked = encoders.asked_us();
  ASSERT_EQ(asked.size(), 4u);
  for (size_t i = 2; i < asked.size(); ++i) EXPECT_GE(asked[i] - asked[i - 1], 1'000'000u) << i;
  // Each was asked for two pictures and no more: nothing goes to an encoder
  // that is known to be broken.
  EXPECT_EQ(host.stats().encode_errors, 6u);
  // One event, however many encoders it took.
  EXPECT_EQ(log.Count("the video encoder stopped working"), 1u) << log.All();
  EXPECT_EQ(log.Count("the video encoder works again"), 1u) << log.All();
  EXPECT_LE(log.Count("encode failed"), 1u) << log.All();
}

TEST(HostRecovery, ANewSizeWaitsForAnEncoderToo) {
  // No encoder at the moment the desktop is resized: the frame kept
  // meanwhile is one of the new size.
  Encoders encoders({{}, {.good = -1}, {}});
  auto [host_end, viewer_end] = CreateLocalPipe();
  Host host(std::move(host_end), VideoOnly(encoders));
  TestViewer viewer(std::move(viewer_end));
  ASSERT_TRUE(viewer.Connected());
  Screen before(128, 64), after(320, 192);
  ASSERT_TRUE(host.SubmitFrame(before.view(), capture::MonotonicMicros()));
  ASSERT_TRUE(viewer.Shows(before));
  EXPECT_FALSE(host.SubmitFrame(after.view(), capture::MonotonicMicros()));
  EXPECT_TRUE(viewer.Shows(after));
  EXPECT_EQ(host.stats().resolution_changes, 1u);
  EXPECT_EQ(viewer.stats().decode_errors, 0u);
  // A size that changes while the encoder is well is not held up.
  const uint64_t t0 = capture::MonotonicMicros();
  EXPECT_TRUE(host.SubmitFrame(before.view(), capture::MonotonicMicros()));
  EXPECT_TRUE(host.SubmitFrame(after.view(), capture::MonotonicMicros()));
  EXPECT_LT(capture::MonotonicMicros() - t0, 500'000u);
  EXPECT_TRUE(viewer.Shows(after));
}

TEST(HostRecovery, TheNextViewerIsShownTheFrameThatWaitsForAnEncoder) {
  Encoders encoders({{.good = -1}, {}});
  auto [host_a, viewer_a] = CreateLocalPipe();
  auto [host_b, viewer_b] = CreateLocalPipe();
  auto pipes = std::make_shared<Door::Pipes>();
  pipes->push_back(std::move(host_a));
  pipes->push_back(std::move(host_b));
  HostConfig config = VideoOnly(encoders);
  config.keep_serving = true;
  Host host(std::make_unique<Door>(pipes), config);
  Screen screen(256, 128);
  {
    TestViewer first(std::move(viewer_a));
    ASSERT_TRUE(first.Connected());
    EXPECT_FALSE(host.SubmitFrame(screen.view(), capture::MonotonicMicros()));
  }  // leaves before there is an encoder, and no other frame comes
  TestViewer second(std::move(viewer_b));
  ASSERT_TRUE(second.Connected());
  EXPECT_TRUE(second.Shows(screen));
  EXPECT_EQ(encoders.asked(), 2u);
}

TEST(HostRecovery, ADroppedPictureOrASingleFailureKeepsTheEncoder) {
  LogLines log;
  Encoders encoders({{.drops = {3, 4, 5, 6, 7, 8, 14, 15}, .faults = {11}}});
  auto [host_end, viewer_end] = CreateLocalPipe();
  Host host(std::move(host_end), VideoOnly(encoders));
  TestViewer viewer(std::move(viewer_end));
  ASSERT_TRUE(viewer.Connected());
  Screen screen(128, 64);
  for (int i = 0; i < 30; ++i) {
    screen.Change();
    host.SubmitFrame(screen.view(), capture::MonotonicMicros());
  }
  EXPECT_TRUE(viewer.Shows(screen)) << log.All();
  EXPECT_EQ(encoders.asked(), 1u);
  EXPECT_EQ(host.stats().encode_errors, 1u);
  EXPECT_GE(host.stats().encoder_drops, 6u);
  EXPECT_EQ(log.Count("the video encoder"), 0u) << log.All();
}

// ---- a video area's encoder ----------------------------------------------------

TEST(AreaRecovery, AVideoAreaComesBackAWhileAfterItsEncoderFailed) {
  for (const Plan& first : {Plan{.good = 4}, Plan{.good = -1}}) {  // it breaks; it cannot be made
    SCOPED_TRACE(first.good);
    LogLines log;
    Encoders areas({first, {}});
    session::HostOptions o = Pair::VideoOnly();
    o.region_encoder_factory = areas.Factory();
    Pair p(o);
    p.Frame();
    int failed_at = -1, back_at = -1;  // frames, ten a second
    for (int i = 0; i < 100; ++i) {
      const auto before = p.host->stats();
      p.Play(1, 100);
      if (failed_at < 0 && log.Count("a video area's encoder failed") > 0) failed_at = i;
      if (failed_at >= 0 && back_at < 0 && p.host->stats().region_pictures > before.region_pictures) back_at = i;
    }
    ASSERT_GE(failed_at, 0) << log.All();
    // Its place is on the screen all the while, and a few seconds later it
    // has a stream of its own again.
    ASSERT_GT(back_at, failed_at) << log.All();
    EXPECT_GE(back_at - failed_at, 50);
    EXPECT_LE(back_at - failed_at, 60);
    EXPECT_EQ(areas.asked(), 2u);
    EXPECT_TRUE(p.Shows());
    EXPECT_EQ(p.viewer->stats().decode_errors, 0u);
    EXPECT_EQ(p.host->stats().encode_errors, 0u);
    EXPECT_EQ(log.Count("a video area's encoder failed"), 1u) << log.All();
    EXPECT_EQ(log.Count("video areas have streams of their own again"), 1u) << log.All();
  }
}

TEST(AreaRecovery, NothingOfTheAreaIsMissingWhenTheScreenStopsAtTheFailure) {
  Encoders areas({{.good = 4}, {}});
  session::HostOptions o = Pair::VideoOnly();
  o.region_encoder_factory = areas.Factory();
  Pair p(o);
  p.Frame();
  LogLines log;
  for (int i = 0; i < 20 && log.Count("a video area's encoder failed") == 0; ++i) p.Play(1);
  ASSERT_EQ(log.Count("a video area's encoder failed"), 1u);
  // The picture the area lacked goes with the next frame, which a host's idle
  // loop sends though nothing changed.
  EXPECT_TRUE(p.host->work_pending());
  p.Frame();
  EXPECT_TRUE(p.Shows());
}

TEST(AreaRecovery, AreaEncodersThatKeepFailingAreTriedNowAndThenAndLoggedOnce) {
  LogLines log;
  Encoders areas({{.good = 0}});
  session::HostOptions o = Pair::VideoOnly();
  o.region_encoder_factory = areas.Factory();
  Pair p(o);
  p.Frame();
  p.Play(600, 100);  // a minute
  EXPECT_GE(areas.asked(), 8u);
  EXPECT_LE(areas.asked(), 12u);
  EXPECT_TRUE(p.Shows());
  EXPECT_EQ(p.viewer->stats().decode_errors, 0u);
  EXPECT_EQ(log.Count("a video area"), 1u) << log.All();
}

// ---- the viewer's decoder ------------------------------------------------------

TEST(ViewerRecovery, ADecoderThatDiedIsReplacedAndOneRefreshIsAskedFor) {
  LogLines log;
  Pair p(Pair::VideoOnly());
  p.Frame();
  p.Play(3);
  ASSERT_TRUE(p.Shows());
  p.service.Die();
  p.Play(1);
  ASSERT_TRUE(p.Asked(1));
  p.Play(1);
  EXPECT_TRUE(p.Shows()) << log.All();
  p.Play(30);
  EXPECT_TRUE(p.Shows());
  EXPECT_EQ(p.made, 1);
  EXPECT_EQ(p.viewer->stats().keyframe_requests, 1u);
  EXPECT_EQ(p.viewer->stats().decode_errors, 1u);
  EXPECT_EQ(p.host->stats().keyframes, 2u);
  EXPECT_EQ(log.Count("could not be decoded"), 1u) << log.All();
  EXPECT_EQ(log.Count("whole again"), 1u) << log.All();
}

TEST(ViewerRecovery, ADecoderThatDiedUnnoticedIsReplacedAtTheNextKeyframe) {
  // Nothing was decoded since it died, and the next picture is a keyframe
  // the host sends for a reason of its own: a new decoder can start with it,
  // no other need be asked for.
  Pair p(Pair::VideoOnly());
  p.Frame();
  p.Play(3);
  ASSERT_TRUE(p.Shows());
  p.service.Die();
  p.host->RequestKeyframe();
  p.Play(1);
  EXPECT_TRUE(p.Shows());
  EXPECT_EQ(p.viewer->stats().keyframe_requests, 0u);
  EXPECT_EQ(p.viewer->stats().decode_errors, 0u);
}

TEST(ViewerRecovery, AVideoAreaAndTheScreenDieTogetherAndComeBackWithOneRefresh) {
  Encoders areas({{}});
  session::HostOptions o = Pair::VideoOnly();
  o.region_encoder_factory = areas.Factory();
  Pair p(o);
  p.Frame();
  p.Play(10);
  ASSERT_GT(p.host->stats().region_pictures, 0u);
  ASSERT_TRUE(p.Shows());
  // Only the area changes: its decoder is the one that is seen to fail.
  p.service.Die();
  p.Play(1);
  ASSERT_TRUE(p.Asked(1));
  p.Play(1);
  EXPECT_TRUE(p.Shows());
  p.Play(10);
  EXPECT_TRUE(p.Shows());
  EXPECT_EQ(p.viewer->stats().keyframe_requests, 1u);
}

TEST(ViewerRecovery, OnAStillScreenTheRefreshIsAskedForUntilOneCanBeDecoded) {
  // The first new decoder cannot be made, the second fails too; nothing
  // changes on the screen, so no frame comes to fail and ask again.
  LogLines log;
  Pair p(Pair::VideoOnly());
  p.new_decoders = {{.good = -1}, {.good = 0}, {}};
  p.Frame();
  p.Play(3);
  ASSERT_TRUE(p.Shows());
  p.service.Die();
  p.Play(1);
  const uint64_t t0 = capture::MonotonicMicros();
  EXPECT_TRUE(p.ShowsWhileStill(10'000)) << log.All();
  // A whole screen for each: a second apart, on a path that may be metered.
  EXPECT_GE(capture::MonotonicMicros() - t0, 2'000'000u);
  EXPECT_EQ(p.viewer->stats().keyframe_requests, 3u);
  EXPECT_EQ(p.made, 3);
  EXPECT_EQ(log.Count("could not be decoded"), 1u) << log.All();
}

TEST(ViewerRecovery, WhatIsStaleIsAskedForWhileOnlyTextChanges) {
  // The refresh could not be decoded, and from then on only text changes,
  // which needs no decoder: those frames are fine, the screen is not.
  session::HostOptions o = Pair::VideoOnly();
  o.lossless = true;
  o.progressive = false;
  Pair p(o);
  p.new_decoders = {{.good = 0}, {}};
  p.Frame();
  p.Play(3);
  ASSERT_TRUE(p.Shows());
  p.service.Die();
  p.Play(1);
  EXPECT_TRUE(WaitUntil(
      [&] {
        // A tile of two colours, changing all the time.
        for (int y = 0; y < 32; ++y) {
          std::memset(&p.screen.px[static_cast<size_t>(y) * p.screen.w * 4], p.host->stats().frames_captured % 200, 32 * 4);
        }
        p.Frame();
        return p.Shows(10);
      },
      10'000));
  EXPECT_EQ(p.viewer->stats().keyframe_requests, 2u);
}

TEST(ViewerRecovery, ADecoderThatGivesNothingAndNoErrorIsReplacedToo) {
  Pair p(Pair::VideoOnly(), {.good = 3, .mute = true});
  p.Frame();
  p.Play(2);
  ASSERT_TRUE(p.Shows());
  p.Play(1);
  ASSERT_TRUE(p.Asked(1));
  p.Play(1);
  EXPECT_TRUE(p.Shows());
  EXPECT_EQ(p.made, 1);
}

// ---- the host's mirror of its own pictures (text mode) --------------------------

namespace {

// Decodes the host's pictures as Pair's viewer does, and makes them poor on
// demand: all grey, far from any screen.
class MirrorDecoder final : public codec::IHevcDecoder {
 public:
  MirrorDecoder(Plan plan, Service* service, const std::atomic<bool>* poor) : exact_(std::move(plan), service), poor_(poor) {}
  std::string name() const override { return "mirror"; }
  const std::string& last_error() const override { return exact_.last_error(); }
  bool Decode(const std::vector<std::vector<uint8_t>>& ps, const std::vector<uint8_t>& nal, uint64_t pts,
              const codec::DecodedFrameFn& on_frame) override {
    return exact_.Decode(ps, nal, pts, [&](const ImageView& img, uint64_t t) {
      if (!*poor_) return on_frame(img, t);
      const std::vector<uint8_t> grey(static_cast<size_t>(img.stride) * img.height, 128);
      on_frame({grey.data(), img.width, img.height, img.stride}, t);
    });
  }

 private:
  ExactDecoder exact_;
  const std::atomic<bool>* poor_;
};

struct MirrorRig {
  static constexpr Rect kPhoto{64, 64, 64, 64};
  Service service;
  std::atomic<bool> poor{false};
  int made = 0, broken = 0;  // decoders made; of the next ones, how many never work
  Pair pair;

  MirrorRig() : pair(Options(this)) {
    pair.Frame();
    Settle();
  }
  static session::HostOptions Options(MirrorRig* rig) {
    session::HostOptions o;
    o.text_mode = true;
    o.bitrate_bps = 20'000'000;
    o.mirror_decoder_factory = [rig] {
      ++rig->made;
      const Plan plan = rig->broken > 0 ? Plan{.good = 0} : Plan{};
      rig->broken -= rig->broken > 0;
      return std::make_unique<MirrorDecoder>(plan, &rig->service, &rig->poor);
    };
    return o;
  }
  void Settle() {
    for (int i = 0; i < 300 && (i < 10 || pair.host->work_pending()); ++i) pair.Frame(33);
  }
  // A photo whose picture comes out as told; how the viewer has it then, by
  // the host's account (HostSession::ShownQuality: 1 finished, 2 not).
  int Photo(bool comes_out_poor) {
    poor = comes_out_poor;
    pair.screen.Change(kPhoto);
    pair.Frame(33);
    poor = false;
    return pair.host->ShownQuality(kPhoto);
  }
};

}  // namespace

TEST(MirrorRecovery, AHostWhoseOwnDecoderDiedMeasuresItsVideoAgain) {
  // What the host sends as video counts as finished only where its own
  // decoder shows it close to the screen. With the decoder gone nothing is
  // measured, and every picture would count as finished whatever it is like.
  LogLines log;
  MirrorRig rig;
  ASSERT_EQ(rig.Photo(true), 2);
  rig.Settle();  // taken again, now good
  ASSERT_EQ(rig.pair.host->ShownQuality(MirrorRig::kPhoto), 1);
  const auto before = rig.pair.host->stats();
  rig.service.Die();
  rig.Photo(false);
  EXPECT_TRUE(rig.pair.host->keyframe_pending());  // it can only start over at one
  rig.Settle();
  EXPECT_EQ(rig.Photo(true), 2);
  rig.Settle();
  EXPECT_EQ(rig.pair.host->ShownQuality(MirrorRig::kPhoto), 1);
  EXPECT_EQ(rig.pair.host->stats().keyframes, before.keyframes + 1);
  EXPECT_EQ(rig.made, 2);
  EXPECT_EQ(log.Count("cannot decode its own pictures"), 1u) << log.All();
  EXPECT_EQ(log.Count("checks the video it sends again"), 1u) << log.All();
  EXPECT_TRUE(rig.pair.Shows());
}

TEST(MirrorRecovery, OneThatDiedUnnoticedIsReplacedAtTheNextKeyframe) {
  // The first picture after the decoder died is the refresh a viewer asked
  // for (its decoder may run in the same process).
  MirrorRig rig;
  const auto before = rig.pair.host->stats();
  rig.service.Die();
  rig.pair.host->RequestKeyframe();
  rig.Settle();
  EXPECT_EQ(rig.Photo(true), 2);
  EXPECT_EQ(rig.pair.host->stats().keyframes, before.keyframes + 1);
}

TEST(MirrorRecovery, DecodersThatKeepFailingDoNotKeepRefreshingTheScreen) {
  LogLines log;
  MirrorRig rig;
  const auto before = rig.pair.host->stats();
  rig.service.Die();
  rig.broken = 1'000'000;
  for (int i = 0; i < 20; ++i) {
    rig.Photo(false);
    rig.Settle();
  }
  EXPECT_EQ(rig.pair.host->stats().keyframes, before.keyframes + 1);
  EXPECT_EQ(log.Count("cannot decode its own pictures"), 1u) << log.All();
  EXPECT_TRUE(rig.pair.Shows());
  // The next refresh, whoever asks for it, tries again.
  rig.broken = 0;
  rig.pair.host->RequestKeyframe();
  rig.Settle();
  EXPECT_EQ(rig.Photo(true), 2);
}
