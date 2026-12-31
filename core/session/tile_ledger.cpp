#include "session/tile_ledger.h"

#include <algorithm>
#include <cstring>

namespace rdacore::session {

void TileLedger::Resize(int32_t width, int32_t height, int32_t cols, int32_t rows) {
  width_ = width;
  height_ = height;
  cols_ = cols;
  tiles_.assign(static_cast<size_t>(cols) * rows, TileState{});
  owed_count_ = 0;
  refining_ = 0;
  cursor = 0;
  px_.assign(static_cast<size_t>(width) * height, kPxVideo);
  cell_cols_ = (width + kCellSize - 1) / kCellSize;
  cells_.assign(static_cast<size_t>(cell_cols_) * ((height + kCellSize - 1) / kCellSize), Cell{});
  old_tiles_ = blank_tiles_ = poor_tiles_ = 0;
  polish_owed_ = areas_open_ = false;
  left_areas_.clear();
  carried_.clear();
}

void TileLedger::StartKeyframe() {
  for (TileState& t : tiles_) {
    t.owed = false;
    t.moving = t.restless = false;
    t.unflattened = false;
    t.old = t.blank = false;
    t.in_area = false;
  }
  owed_count_ = 0;
  old_tiles_ = blank_tiles_ = poor_tiles_ = 0;
  cursor = 0;
  areas_open_ = false;
  left_areas_.clear();
  carried_.clear();
}

void TileLedger::ForgetAll() {
  for (TileState& t : tiles_) {
    t.refine = 0;
    t.quality = kRough;
  }
  refining_ = 0;
  std::fill(px_.begin(), px_.end(), kPxVideo);
}

void TileLedger::Owe(size_t idx) {
  if (tiles_[idx].owed) return;
  tiles_[idx].owed = true;
  ++owed_count_;
}

void TileLedger::Settle(size_t idx) {
  if (!tiles_[idx].owed) return;
  tiles_[idx].owed = false;
  --owed_count_;
}

void TileLedger::SetRefine(size_t idx, uint8_t pictures) {
  TileState& t = tiles_[idx];
  refining_ += (pictures > 0) - (t.refine > 0);
  t.refine = pictures;
  if (pictures > 0) t.polish = kUnpolished;
}

bool TileLedger::Refined(size_t idx) {
  TileState& t = tiles_[idx];
  if (t.refine == 0 || --t.refine > 0) return false;
  --refining_;
  return true;
}

std::vector<size_t> TileLedger::TilesOf(const Rect& r) const {
  std::vector<size_t> out;
  const auto rows = static_cast<int32_t>(tiles_.size() / std::max(1, cols_));
  for (int32_t row = r.y / kTileSize; row * kTileSize < r.bottom() && row < rows; ++row) {
    for (int32_t col = r.x / kTileSize; col * kTileSize < r.right() && col < cols_; ++col) {
      out.push_back(static_cast<size_t>(row) * cols_ + col);
    }
  }
  return out;
}

void TileLedger::SetAreas(std::span<const tile::VideoRegion> areas) {
  areas_open_ = !areas.empty();
  for (TileState& t : tiles_) t.in_area = false;
  for (const auto& a : areas) {
    for (size_t idx : TilesOf(a.rect)) tiles_[idx].in_area = true;
  }
}

void TileLedger::LeaveArea(const Rect& area) {
  const std::vector<size_t> tiles = TilesOf(area);
  left_areas_.insert(left_areas_.end(), tiles.begin(), tiles.end());
}

void TileLedger::EnterArea(size_t idx, uint64_t frame_no, uint64_t now_us) {
  TileState& t = tiles_[idx];
  t.quality = kRough;
  t.born = frame_no;
  t.born_us = now_us;
  t.moving = t.restless = false;
}

void TileLedger::Touch(size_t idx, uint16_t cells, uint64_t now_us) {
  VisitCells(cells_, idx, [&](int k, Cell& c) {
    if (cells >> k & 1) c.since_us = now_us;
  });
}

void TileLedger::NewContent(const Rect& r) {
  for (int32_t y = r.y / kCellSize * kCellSize; y < r.bottom(); y += kCellSize) {
    for (int32_t x = r.x / kCellSize * kCellSize; x < r.right(); x += kCellSize) {
      cell(x, y).retakes = cell(x, y).measured = 0;
    }
  }
}

uint16_t TileLedger::OwedCells(size_t idx) const {
  uint16_t owed = 0;
  VisitCells(cells_, idx, [&](int k, const Cell& c) {
    if (c.state >= kPxCoarse) owed |= static_cast<uint16_t>(1u << k);
  });
  return owed;
}

uint16_t TileLedger::DueCells(size_t idx, uint64_t frame_no, uint64_t now_us) const {
  const TileState& t = tiles_[idx];
  uint16_t due = 0;
  if (!t.owed || t.in_area || (t.restless && frame_no - t.born < kRefreshDelay)) return due;
  VisitCells(cells_, idx, [&](int k, const Cell& c) {
    if (c.state < kPxCoarse) return;
    // (What changes in this very frame is coded for that.)
    const uint64_t stood = now_us - std::min(now_us, c.since_us);
    if (t.moving && c.state != kPxBlank ? stood >= kMotionRestUs : stood > 0) due |= static_cast<uint16_t>(1u << k);
  });
  return due;
}

void TileLedger::Look() {
  // A row of cells folded into one row of pixels first, which is what makes
  // this cheap: the worst state and any flag of the sixteen pixels above each
  // other. (Local sizes and pointers: read from the ledger inside the loop,
  // they keep the compiler from doing sixteen pixels at a time.)
  const int32_t w = width_, h = height_;
  row_.resize(static_cast<size_t>(w) * 2);
  uint8_t* const __restrict worst = row_.data();
  uint8_t* const __restrict any = row_.data() + w;
  for (int32_t y0 = 0; y0 < h; y0 += kCellSize) {
    std::fill(row_.begin(), row_.end(), uint8_t{0});
    for (int32_t y = y0; y < std::min(h, y0 + kCellSize); ++y) {
      const uint8_t* const __restrict p = PixelRow(y);
      for (int32_t x = 0; x < w; ++x) {
        worst[x] = std::max<uint8_t>(worst[x], p[x] & static_cast<uint8_t>(~kPxOld));
        any[x] |= p[x];
      }
    }
    Cell* c = &cell(0, y0);
    for (int32_t x0 = 0; x0 < w; x0 += kCellSize, ++c) {
      uint8_t state = 0, flags = 0;
      for (int32_t x = x0; x < std::min(w, x0 + kCellSize); ++x) {
        state = std::max(state, worst[x]);
        flags |= any[x];
      }
      c->state = state;
      c->old = (flags & kPxOld) != 0;
    }
  }
  owed_count_ = old_tiles_ = blank_tiles_ = poor_tiles_ = 0;
  for (size_t idx = 0; idx < tiles_.size(); ++idx) {
    TileState& t = tiles_[idx];
    uint8_t state = kPxExact;
    bool poor = false;
    t.old = t.blank = false;
    VisitCells(cells_, idx, [&](int, const Cell& c) {
      state = std::max(state, c.state);
      t.old |= c.old;
      t.blank |= c.state == kPxBlank;
      poor |= c.state == kPxPoor;
    });
    // (An open video area shows its tiles itself.)
    t.old &= !t.in_area;
    t.owed = state >= kPxCoarse && !t.in_area;
    t.quality = state == kPxExact ? kExact : state >= kPxCoarse || t.old ? kRough : kRefined;
    owed_count_ += t.owed;
    old_tiles_ += t.old;
    blank_tiles_ += t.blank;
    poor_tiles_ += poor && !t.in_area;
  }
}

void TileLedger::Replace(const Rect& r, uint8_t from, uint8_t to) {
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    uint8_t* p = PixelRow(y) + r.x;
    for (int32_t x = 0; x < r.w; ++x) p[x] = p[x] == from ? to : p[x];
  }
}

bool TileLedger::Has(const Rect& r, uint8_t q) const {
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    if (std::memchr(PixelRow(y) + r.x, q, static_cast<size_t>(r.w))) return true;
  }
  return false;
}

std::vector<Rect> TileLedger::Worse(const Rect& r, uint8_t from) const {
  std::vector<Rect> out;
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const uint8_t* p = PixelRow(y);
    for (int32_t x = r.x; x < r.right(); ++x) {
      if (p[x] < from) continue;
      const int32_t x0 = x;
      while (x < r.right() && p[x] >= from) ++x;
      const auto above = std::find_if(out.begin(), out.end(), [&](const Rect& o) {
        return o.x == x0 && o.right() == x && o.bottom() == y;
      });
      if (above != out.end()) {
        ++above->h;
      } else {
        out.push_back({x0, y, x - x0, 1});
      }
    }
  }
  return out;
}

void TileLedger::LookForPolish(bool on) {
  polish_owed_ = false;
  if (!on) return;
  for (TileState& t : tiles_) {
    if (t.polish == 0) continue;
    if (t.quality == kExact) {
      t.polish = 0;
      continue;
    }
    if (t.in_area) continue;
    polish_owed_ = true;
    return;
  }
}

void TileLedger::SetPixels(const Rect& r, uint8_t q) {
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    std::memset(px_.data() + static_cast<size_t>(y) * width_ + r.x, q, static_cast<size_t>(r.w));
  }
}

void TileLedger::TakenFromVideo(const Rect& r) {
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    uint8_t* p = px_.data() + static_cast<size_t>(y) * width_ + r.x;
    for (int32_t x = 0; x < r.w; ++x) p[x] = p[x] == kPxExact ? kPxVideo : p[x] & static_cast<uint8_t>(~kPxOld);
  }
}

void TileLedger::MarkOld(const Rect& r) {
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    uint8_t* p = PixelRow(y) + r.x;
    for (int32_t x = 0; x < r.w; ++x) p[x] = p[x] == kPxExact || p[x] == kPxCoarse ? p[x] : p[x] | kPxOld;
  }
}

void TileLedger::LookAgain(const Rect& r) {
  for (const uint8_t q : {kPxPolished, kPxLimit, kPxPoor}) Replace(r, q, kPxVideo);
}

uint8_t TileLedger::WorstPixel(const Rect& r) const {
  uint8_t worst = kPxExact;
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const uint8_t* p = px_.data() + static_cast<size_t>(y) * width_ + r.x;
    worst = std::max(worst, *std::max_element(p, p + r.w));
  }
  return worst;
}

void TileLedger::ApplyMoves(std::span<const tile::Move> moves, uint64_t now_us) {
  tile::ApplyMovesToPlane(moves, px_.data(), width_, height_, px_scratch_);
  for (const auto& m : moves) {
    for (int32_t y = m.dst.y / kCellSize * kCellSize; y < m.dst.bottom(); y += kCellSize) {
      for (int32_t x = m.dst.x / kCellSize * kCellSize; x < m.dst.right(); x += kCellSize) {
        cell(x, y).since_us = now_us;
      }
    }
  }
}

void TileLedger::SavePixels(const Rect& tile, uint8_t* out) const {
  for (int32_t y = 0; y < tile.h; ++y) {
    std::memcpy(out + static_cast<size_t>(y) * kTileSize, px_.data() + static_cast<size_t>(tile.y + y) * width_ + tile.x,
                static_cast<size_t>(tile.w));
  }
}

void TileLedger::RestorePixels(const Rect& tile, const Rect& r, const uint8_t* saved) {
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    std::memcpy(px_.data() + static_cast<size_t>(y) * width_ + r.x,
                saved + static_cast<size_t>(y - tile.y) * kTileSize + (r.x - tile.x), static_cast<size_t>(r.w));
  }
}

}  // namespace rdacore::session
