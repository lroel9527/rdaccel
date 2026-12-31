#include "session/steady_hold.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rdacore::session {
namespace {

// Rows of `r` from one BGRA picture to another, each given by its first
// pixel's address and its stride.
void CopyRows(const uint8_t* from, size_t from_stride, uint8_t* to, size_t to_stride, const Rect& r) {
  for (int32_t y = 0; y < r.h; ++y) {
    std::memcpy(to + static_cast<size_t>(y) * to_stride, from + static_cast<size_t>(y) * from_stride,
                static_cast<size_t>(r.w) * 4);
  }
}

bool SameRows(const uint8_t* a, size_t a_stride, const uint8_t* b, size_t b_stride, const Rect& r) {
  for (int32_t y = 0; y < r.h; ++y) {
    if (std::memcmp(a + static_cast<size_t>(y) * a_stride, b + static_cast<size_t>(y) * b_stride,
                    static_cast<size_t>(r.w) * 4) != 0) {
      return false;
    }
  }
  return true;
}

}  // namespace

Rect SteadyHold::CellRect(size_t k) const {
  const auto x = static_cast<int32_t>(k % static_cast<size_t>(cols_)) * kCell;
  const auto y = static_cast<int32_t>(k / static_cast<size_t>(cols_)) * kCell;
  return {x, y, std::min(kCell, w_ - x), std::min(kCell, h_ - y)};
}

void SteadyHold::Reset() {
  std::fill(cells_.begin(), cells_.end(), Cell{});
  held_.clear();
  in_step_ = false;
}

void SteadyHold::Restore(std::vector<uint8_t>& px) const {
  for (const auto& [k, pixels] : held_) {
    const Rect r = CellRect(k);
    CopyRows(pixels.data(), kCell * 4, px.data() + (static_cast<size_t>(r.y) * w_ + r.x) * 4,
             static_cast<size_t>(w_) * 4, r);
  }
}

bool SteadyHold::FindChanges(const capture::CapturedFrame& in, const std::vector<uint8_t>& shown) {
  changed_.clear();
  ++frame_;
  const auto most = static_cast<size_t>(kMaxShare * static_cast<double>(cells_.size()));
  auto look = [&](const Rect& area) {
    const int32_t x0 = std::max(0, area.x) / kCell, y0 = std::max(0, area.y) / kCell;
    const int32_t x1 = (std::min(w_, area.right()) + kCell - 1) / kCell, y1 = (std::min(h_, area.bottom()) + kCell - 1) / kCell;
    for (int32_t cy = y0; cy < y1; ++cy) {
      for (int32_t cx = x0; cx < x1; ++cx) {
        const size_t k = static_cast<size_t>(cy) * cols_ + cx;
        if (cells_[k].looked == frame_) continue;
        cells_[k].looked = frame_;
        const Rect r = CellRect(k);
        const uint8_t* now = in.bgra.data + static_cast<size_t>(r.y) * in.bgra.stride + static_cast<size_t>(r.x) * 4;
        const auto held = held_.find(k);
        const bool same =
            held != held_.end()
                ? SameRows(now, static_cast<size_t>(in.bgra.stride), held->second.data(), kCell * 4, r)
                : SameRows(now, static_cast<size_t>(in.bgra.stride),
                           shown.data() + (static_cast<size_t>(r.y) * w_ + r.x) * 4, static_cast<size_t>(w_) * 4, r);
        if (same) continue;
        changed_.push_back(k);
        if (changed_.size() > most) return false;
      }
    }
    return true;
  };
  if (in.dirty.empty()) return look({0, 0, w_, h_});
  for (const Rect& d : in.dirty) {
    if (!d.empty() && !look(d)) return false;
  }
  return true;
}

const capture::CapturedFrame& SteadyHold::PassAll(const capture::CapturedFrame& in) {
  in_step_ = false;
  if (held_.empty()) return in;
  // The session compares only what is dirty, and these changed frames ago.
  out_ = in;
  if (!in.dirty.empty()) {
    for (const auto& [k, pixels] : held_) out_.dirty.push_back(CellRect(k));
  }
  held_.clear();
  return out_;
}

const capture::CapturedFrame& SteadyHold::Filter(const capture::CapturedFrame& in, const std::vector<uint8_t>& shown,
                                                 bool hands_on) {
  if (period_ms_ == 0) return in;
  if (in.bgra.width != w_ || in.bgra.height != h_) {
    w_ = in.bgra.width;
    h_ = in.bgra.height;
    cols_ = (w_ + kCell - 1) / kCell;
    cells_.assign(static_cast<size_t>(cols_) * ((h_ + kCell - 1) / kCell), Cell{});
    held_.clear();
    in_step_ = false;
  }
  const auto now = static_cast<uint32_t>(in.capture_time_us / 1000);
  if (!FindChanges(in, shown)) {
    // Much of the screen changes: a scroll, a window, a page. Whatever was
    // where, it is something else now.
    std::fill(cells_.begin(), cells_.end(), Cell{});
    return PassAll(in);
  }
  for (size_t k : changed_) {
    Cell& c = cells_[k];
    const uint32_t gap = now - c.last_ms;
    if (c.rate == 0 || gap > kPauseMs) {
      c.rate = 0;
      c.since_ms = now;
    }
    c.rate = c.rate * std::exp(-static_cast<float>(gap) / 1000.0f) + 1;
    c.last_ms = now;
  }
  if (hands_on) return PassAll(in);

  const bool steady = std::any_of(changed_.begin(), changed_.end(), [&](size_t k) { return Steady(cells_[k], now); });
  // (While something keeps changing, the frame of its own stays in step: a
  // full copy of the screen for each time it is held would cost more.)
  if (held_.empty() && !steady && !(in_step_ && now - last_pass_ms_ < 1'000)) {
    in_step_ = false;
    return in;
  }
  const bool pass = now - last_pass_ms_ >= period_ms_;
  if (!in_step_) {
    px_ = shown;
    in_step_ = true;
  }
  out_.bgra = {px_.data(), w_, h_, w_ * 4};
  out_.capture_time_us = in.capture_time_us;
  out_.dirty.clear();
  auto show = [&](size_t k, const uint8_t* from, size_t stride) {
    const Rect r = CellRect(k);
    CopyRows(from, stride, px_.data() + (static_cast<size_t>(r.y) * w_ + r.x) * 4, static_cast<size_t>(w_) * 4, r);
    out_.dirty.push_back(r);
  };
  bool passed = false;  // something that keeps changing went through
  for (size_t k : changed_) {
    const Rect r = CellRect(k);
    const uint8_t* from = in.bgra.data + static_cast<size_t>(r.y) * in.bgra.stride + static_cast<size_t>(r.x) * 4;
    if (!pass && Steady(cells_[k], now)) {
      auto& pixels = held_[k];
      pixels.resize(static_cast<size_t>(kCell) * kCell * 4);
      CopyRows(from, static_cast<size_t>(in.bgra.stride), pixels.data(), kCell * 4, r);
      continue;
    }
    passed |= Steady(cells_[k], now);
    show(k, from, static_cast<size_t>(in.bgra.stride));
    held_.erase(k);
  }
  for (auto it = held_.begin(); it != held_.end();) {
    // (Those that changed now were held just above.)
    if (!pass && now - cells_[it->first].last_ms < kRestMs) {
      ++it;
      continue;
    }
    passed |= pass;
    show(it->first, it->second.data(), kCell * 4);
    it = held_.erase(it);
  }
  if (passed && pass) last_pass_ms_ = now;
  // (An empty list would have the session compare everything.)
  if (out_.dirty.empty()) out_.dirty.push_back({});
  return out_;
}

}  // namespace rdacore::session
