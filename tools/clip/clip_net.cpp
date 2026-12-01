// rdaccel_clipnet: a clip played in real time through the public Host and
// Viewer over a simulated network path, so the transport's bandwidth
// estimate, the adaptive bitrate and the frames skipped for congestion act as
// they do live (rdaccel_clip eval feeds HostSession directly at a fixed
// bitrate and sees none of that).
//
//   rdaccel_clipnet CLIP [--text=1] [--fps=60] [--bitrate=8000000] [--min-bitrate=300000]
//                   [--bandwidth=0] [--delay=2] [--jitter=0] [--loss=0] [--queue-ms=200]
//                   [--tail=6] [--verbose=1] [--dump=PREFIX]
//
// Frames go in at their recorded times with their dirty rects, as
// ScreenCaptureKit delivers them; while none comes, the last one is given
// again every 100 ms, as the Host's idle loop does for screen capture. After
// the clip the last frame stays --tail seconds; then the viewer's picture is
// compared with the screen in 16 x 16 cells.

#include <rdaccel/rdaccel.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "args.h"
#include "clip.h"

using rdaccel::examples::Args;

namespace {

double CellDb(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int W, int x0, int y0, int w, int h) {
  double se = 0;
  for (int y = y0; y < y0 + h; ++y) {
    for (int x = x0; x < x0 + w; ++x) {
      const size_t i = (static_cast<size_t>(y) * W + x) * 4;
      for (int c = 0; c < 3; ++c) {
        const int d = a[i + c] - b[i + c];
        se += d * d;
      }
    }
  }
  const double mse = se / (w * h * 3.0);
  return mse == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

void WritePpm(const std::string& path, const std::vector<uint8_t>& px, int W, int H) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  std::fprintf(f, "P6\n%d %d\n255\n", W, H);
  std::vector<uint8_t> row(static_cast<size_t>(W) * 3);
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      const uint8_t* p = px.data() + (static_cast<size_t>(y) * W + x) * 4;
      row[x * 3] = p[2];
      row[x * 3 + 1] = p[1];
      row[x * 3 + 2] = p[0];
    }
    std::fwrite(row.data(), 1, row.size(), f);
  }
  std::fclose(f);
}

}  // namespace

int main(int argc, char** argv) {
  const Args args(argc, argv);
  if (args.positional().empty()) {
    std::fprintf(stderr, "usage: rdaccel_clipnet CLIP [--text=1] [--bandwidth=BPS] [--delay=MS] ...\n");
    return 1;
  }
  rdaccel::clip::ClipReader clip(args.positional().c_str());
  if (!clip.ok() || !clip.Next()) {
    std::fprintf(stderr, "cannot read %s\n", args.positional().c_str());
    return 1;
  }
  const int W = clip.width(), H = clip.height();

  rdaccel::NetworkConditions down;
  down.bandwidth_bps = args.num("bandwidth", 0);
  down.delay_ms = static_cast<int32_t>(args.num("delay", 2));
  down.jitter_ms = static_cast<int32_t>(args.num("jitter", 0));
  down.loss = args.real("loss", 0);
  down.queue_ms = static_cast<int32_t>(args.num("queue-ms", 200));
  rdaccel::NetworkConditions up = down;
  up.bandwidth_bps = 0;
  up.seed = 2;
  auto [host_end, viewer_end] = rdaccel::CreateSimulatedNetwork(down, up, true);

  std::mutex mu;
  std::vector<uint8_t> shown;
  uint64_t frames_shown = 0;
  rdaccel::ViewerHandlers handlers;
  handlers.on_frame = [&](const rdaccel::ImageView& img, std::span<const rdaccel::Rect>, const rdaccel::FrameInfo&) {
    std::lock_guard<std::mutex> lock(mu);
    shown.resize(static_cast<size_t>(img.width) * img.height * 4);
    for (int y = 0; y < img.height; ++y) {
      std::memcpy(shown.data() + static_cast<size_t>(y) * img.width * 4, img.data + static_cast<size_t>(y) * img.stride,
                  static_cast<size_t>(img.width) * 4);
    }
    ++frames_shown;
  };
  std::string err;
  auto viewer = rdaccel::Viewer::Create(std::move(viewer_end), std::move(handlers), rdaccel::ViewerOptions{}, &err);
  if (!viewer) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  rdaccel::HostConfig cfg;
  cfg.fps = static_cast<int32_t>(args.num("fps", 60));
  cfg.bitrate_bps = args.num("bitrate", 8'000'000);
  cfg.min_bitrate_bps = args.num("min-bitrate", cfg.min_bitrate_bps);
  cfg.adaptive_bitrate = args.num("abr", 1) != 0;
  cfg.text_mode = args.num("text", 1) != 0;
  rdaccel::Host host(std::move(host_end), cfg);

  const bool verbose = args.num("verbose", 0) != 0;
  std::vector<uint8_t> screen = clip.frame();
  const uint64_t clip_t0 = clip.time_us();
  const uint64_t t0 = rdaccel::NowMicros();
  uint64_t last_submit = 0, next_report = t0;
  auto submit = [&](const std::vector<rdacore::Rect>* dirty) {
    std::vector<rdaccel::Rect> d;
    if (dirty) {
      for (const auto& r : *dirty) d.push_back({r.x, r.y, r.w, r.h});
    }
    const uint64_t now = rdaccel::NowMicros();
    host.SubmitFrame({screen.data(), W, H, W * 4}, now, d, nullptr);
    last_submit = now;
  };
  auto report = [&](uint64_t now) {
    if (!verbose || now < next_report) return;
    next_report += 1'000'000;
    const auto st = host.stats();
    std::printf("t=%5.1fs target %6.0f kbps, estimate %6.0f kbps, rtt %4.1f ms, sent %8.0f kB, skipped %llu\n",
                (now - t0) / 1e6, st.target_bitrate_bps / 1e3, st.bandwidth_estimate_bps / 1e3, st.rtt_us / 1e3,
                st.bytes_sent / 1e3, static_cast<unsigned long long>(st.frames_dropped_congestion));
  };
  // Pauses: once the screen has stood still --pause seconds, the viewer's
  // picture is compared with it (what a smear left would still be there).
  const auto pause_us = static_cast<uint64_t>(args.real("pause", 2.5) * 1e6);
  uint64_t last_change = rdaccel::NowMicros();
  bool pause_measured = false;
  int pauses = 0, bad_pauses = 0, worst_pause_cells = 0;
  // Cells: a cell of the screen unchanged for --pause seconds that the viewer
  // still shows more than 20 dB off is stale (what a smear would leave).
  const int CW = (W + 15) / 16, CH = (H + 15) / 16;
  std::vector<uint64_t> cell_changed(static_cast<size_t>(CW) * CH, rdaccel::NowMicros());
  std::vector<uint8_t> cell_checked(cell_changed.size(), 0);
  uint64_t next_cell_check = 0;
  int stale_cells = 0, stale_events = 0;
  double stale_worst = 99;
  auto note_changes = [&](const std::vector<uint8_t>& before, const std::vector<uint8_t>& after, uint64_t now) {
    for (int cy = 0; cy < CH; ++cy) {
      for (int cx = 0; cx < CW; ++cx) {
        const int x0 = cx * 16, w = std::min(16, W - x0);
        bool diff = false;
        for (int y = cy * 16; y < std::min(H, cy * 16 + 16) && !diff; ++y) {
          const size_t i = (static_cast<size_t>(y) * W + x0) * 4;
          diff = std::memcmp(before.data() + i, after.data() + i, static_cast<size_t>(w) * 4) != 0;
        }
        if (diff) {
          cell_changed[static_cast<size_t>(cy) * CW + cx] = now;
          cell_checked[static_cast<size_t>(cy) * CW + cx] = 0;
        }
      }
    }
  };
  auto check_cells = [&](uint64_t now) {
    if (now < next_cell_check) return;
    next_cell_check = now + 250'000;
    std::lock_guard<std::mutex> lock(mu);
    if (shown.size() != screen.size()) return;
    int found = 0;
    double worst = 99;
    int wx = 0, wy = 0;
    for (int cy = 0; cy < CH; ++cy) {
      for (int cx = 0; cx < CW; ++cx) {
        const size_t k = static_cast<size_t>(cy) * CW + cx;
        if (cell_checked[k] || now - cell_changed[k] < pause_us) continue;
        cell_checked[k] = 1;
        const double db = CellDb(shown, screen, W, cx * 16, cy * 16, std::min(16, W - cx * 16), std::min(16, H - cy * 16));
        if (db < 20) {
          ++found;
          if (db < worst) {
            worst = db;
            wx = cx * 16;
            wy = cy * 16;
          }
        }
      }
    }
    if (found) {
      ++stale_events;
      stale_cells += found;
      stale_worst = std::min(stale_worst, worst);
      if (stale_events <= 15)
        std::printf("  stale at %5.1fs: %d cells unchanged for %.1f s shown below 20 dB, worst %.1f dB at %d,%d\n",
                    (now - t0) / 1e6, found, pause_us / 1e6, worst, wx, wy);
      const std::string dump = args.str("dump", "");
      if (!dump.empty() && stale_events <= 3) {
        WritePpm(dump + "-stale" + std::to_string(stale_events) + "-screen.ppm", screen, W, H);
        WritePpm(dump + "-stale" + std::to_string(stale_events) + "-viewer.ppm", shown, W, H);
      }
    }
  };
  auto measure_pause = [&](uint64_t now) {
    if (pause_measured || now - last_change < pause_us) return;
    pause_measured = true;
    std::lock_guard<std::mutex> lock(mu);
    if (shown.size() != screen.size()) return;
    ++pauses;
    int bad = 0;
    double worst = 99;
    int wx = 0, wy = 0;
    for (int y = 0; y < H; y += 16) {
      for (int x = 0; x < W; x += 16) {
        const double db = CellDb(shown, screen, W, x, y, std::min(16, W - x), std::min(16, H - y));
        bad += db < 20;
        if (db < worst) {
          worst = db;
          wx = x;
          wy = y;
        }
      }
    }
    if (bad) {
      ++bad_pauses;
      worst_pause_cells = std::max(worst_pause_cells, bad);
      std::printf("  pause at %5.1fs: %d cells below 20 dB, worst %.1f dB at %d,%d\n", (now - t0) / 1e6, bad, worst,
                  wx, wy);
      const std::string dump = args.str("dump", "");
      if (!dump.empty() && bad_pauses <= 3) {
        WritePpm(dump + "-pause" + std::to_string(bad_pauses) + "-screen.ppm", screen, W, H);
        WritePpm(dump + "-pause" + std::to_string(bad_pauses) + "-viewer.ppm", shown, W, H);
      }
    }
  };
  // Idle: the last frame again every 100 ms (Host::Impl::IdleLoop).
  auto wait_until = [&](uint64_t due) {
    for (;;) {
      const uint64_t now = rdaccel::NowMicros();
      report(now);
      measure_pause(now);
      check_cells(now);
      if (now >= due) return;
      const uint64_t idle_at = last_submit + 100'000;
      if (idle_at <= now) {
        submit(nullptr);
        continue;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(std::min({due, idle_at, now + 25'000}) - now));
    }
  };
  submit(nullptr);
  int64_t frames = 1;
  while (clip.Next()) {
    if (clip.width() != W || clip.height() != H) break;
    wait_until(t0 + (clip.time_us() - clip_t0));
    {
      std::lock_guard<std::mutex> lock(mu);
      if (clip.frame() != screen) {
        last_change = rdaccel::NowMicros();
        note_changes(screen, clip.frame(), last_change);
        pause_measured = false;
      }
      screen = clip.frame();
    }
    submit(&clip.dirty());
    ++frames;
  }
  const double tail = args.real("tail", 6);
  wait_until(rdaccel::NowMicros() + static_cast<uint64_t>(tail * 1e6));
  const auto st = host.stats();

  std::lock_guard<std::mutex> lock(mu);
  if (shown.size() != screen.size()) {
    std::printf("nothing shown\n");
    return 1;
  }
  int below20 = 0, below25 = 0, below30 = 0, cells = 0;
  double worst = 99;
  int wx = 0, wy = 0;
  for (int y = 0; y < H; y += 16) {
    for (int x = 0; x < W; x += 16) {
      const double db = CellDb(shown, screen, W, x, y, std::min(16, W - x), std::min(16, H - y));
      ++cells;
      below20 += db < 20;
      below25 += db < 25;
      below30 += db < 30;
      if (db < worst) {
        worst = db;
        wx = x;
        wy = y;
      }
      if (db < 20 && verbose) std::printf("  cell %4d,%4d %5.1f dB\n", x, y, db);
    }
  }
  std::printf("%s: %lld frames, link %.1f Mbps %d ms %.1f%% loss | sent %.0f kB, skipped %llu, keyframes %llu, "
              "estimate at the end %.0f kbps, target %.0f kbps | %.1f s after the clip: cells below 20 dB %d, "
              "below 25 %d, below 30 %d of %d, worst %.1f dB at %d,%d\n",
              args.positional().c_str(), static_cast<long long>(frames), down.bandwidth_bps / 1e6, down.delay_ms,
              down.loss * 100, st.bytes_sent / 1e3, static_cast<unsigned long long>(st.frames_dropped_congestion),
              static_cast<unsigned long long>(st.keyframes), st.bandwidth_estimate_bps / 1e3,
              st.target_bitrate_bps / 1e3, tail, below20, below25, below30, cells, worst, wx, wy);
  std::printf("  stale cells (unchanged %.1f s, below 20 dB): %d in %d checks, worst %.1f dB\n", pause_us / 1e6,
              stale_cells, stale_events, stale_worst);
  std::printf("  pauses of %.1f s: %d, %d with cells below 20 dB (at most %d)\n", pause_us / 1e6, pauses, bad_pauses,
              worst_pause_cells);
  const std::string dump = args.str("dump", "");
  if (!dump.empty()) {
    WritePpm(dump + "-screen.ppm", screen, W, H);
    WritePpm(dump + "-viewer.ppm", shown, W, H);
  }
  return 0;
}
