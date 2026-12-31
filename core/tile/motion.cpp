#include "tile/motion.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "tile/run_search.h"

namespace rdacore::tile {
namespace {

static_assert(kTileSize == kRunLength);  // a probe is a row of a tile
constexpr size_t kMaxHitsPerProbe = 16;  // more = repetitive content, no signal

inline const uint8_t* At(const ImageView& img, int32_t x, int32_t y) {
  return img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(x) * 4;
}

struct Vector {
  int32_t dx = 0, dy = 0;
  friend auto operator<=>(const Vector&, const Vector&) = default;
};

bool SameRect(const ImageView& a, const Rect& ra, const ImageView& b, int32_t bx, int32_t by) {
  const size_t row = static_cast<size_t>(ra.w) * 4;
  for (int32_t y = 0; y < ra.h; ++y) {
    if (std::memcmp(At(a, ra.x, ra.y + y), At(b, bx, by + y), row) != 0) return false;
  }
  return true;
}

// Merges disjoint rects into fewer ones: horizontal runs first, then runs
// with the same columns stacked on top of each other.
std::vector<Rect> MergeRects(std::vector<Rect> rects) {
  std::sort(rects.begin(), rects.end(),
            [](const Rect& a, const Rect& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
  std::vector<Rect> runs;
  for (const Rect& r : rects) {
    if (!runs.empty() && runs.back().y == r.y && runs.back().h == r.h &&
        runs.back().right() == r.x) {
      runs.back().w += r.w;
    } else {
      runs.push_back(r);
    }
  }
  std::sort(runs.begin(), runs.end(), [](const Rect& a, const Rect& b) {
    return a.x != b.x ? a.x < b.x : a.w != b.w ? a.w < b.w : a.y < b.y;
  });
  std::vector<Rect> out;
  for (const Rect& r : runs) {
    if (!out.empty() && out.back().x == r.x && out.back().w == r.w && out.back().bottom() == r.y) {
      out.back().h += r.h;
    } else {
      out.push_back(r);
    }
  }
  return out;
}

// Which of `rows` rows of `bytes` bytes are the same at `a` and at `b`: bit y
// for row y.
uint64_t SameRows(const uint8_t* a, int32_t a_stride, const uint8_t* b, int32_t b_stride, int32_t rows, size_t bytes) {
  uint64_t same = 0;
  for (int32_t y = 0; y < rows; ++y, a += a_stride, b += b_stride) {
    // (Of a size known here, memcmp is two comparisons and no call.)
    const bool eq = bytes == 16 ? std::memcmp(a, b, 16) == 0 : std::memcmp(a, b, bytes) == 0;
    same |= static_cast<uint64_t>(eq) << y;
  }
  return same;
}

// Of the runs of rows in `rows` (bit y: row y) those right below a row of
// `from`, which has none in common with `rows`: a carry clears a run from its
// first row to its last.
uint64_t RunsBelow(uint64_t rows, uint64_t from) { return rows & ~(rows + (from << 1 & rows)); }
// ... those right above one.
uint64_t RunsAbove(uint64_t rows, uint64_t from) {
  return __builtin_bitreverse64(RunsBelow(__builtin_bitreverse64(rows), __builtin_bitreverse64(from)));
}

}  // namespace

std::vector<Move> DetectMoves(const ImageView& prev, const ImageView& cur,
                              std::span<const TileChange> changes, std::vector<bool>& moved,
                              std::vector<std::vector<Rect>>& residual,
                              const MotionOptions& opts) {
  moved.assign(changes.size(), false);
  residual.assign(changes.size(), {});
  if (changes.size() < opts.min_changed_tiles || prev.width != cur.width ||
      prev.height != cur.height || cur.width < kTileSize) {
    return {};
  }

  // 1. Probes: where they are in the current frame.
  std::vector<std::pair<int32_t, int32_t>> probes;
  std::vector<const uint8_t*> rows;
  for (const TileChange& c : changes) {
    if (c.rect.w != kTileSize) continue;
    const int32_t y = MostDetailedRow(cur, c.rect);
    if (y < 0) continue;
    probes.emplace_back(c.rect.x, y);
    rows.push_back(At(cur, c.rect.x, y));
  }
  if (probes.size() < 2) return {};

  // 2. Where they were in the previous frame: each place is a vote.
  std::vector<Vector> votes;
  for (const RunPlace& p : FindRuns(prev, rows, kMaxHitsPerProbe)) {
    const auto [x, y] = probes[p.run];
    if (p.x != x || p.y != y) votes.push_back({x - p.x, y - p.y});  // (else not a move)
  }
  std::sort(votes.begin(), votes.end());
  std::vector<std::pair<size_t, Vector>> ranked;
  for (auto it = votes.begin(); it != votes.end();) {
    const auto next = std::find_if(it, votes.end(), [&](const Vector& v) { return v != *it; });
    if (next - it >= 2) ranked.emplace_back(next - it, *it);
    it = next;
  }
  std::sort(ranked.begin(), ranked.end(), std::greater<>());
  if (ranked.size() > static_cast<size_t>(opts.max_vectors)) ranked.resize(opts.max_vectors);

  // 3. Exact verification per tile.
  // Pieces of the screen each vector explains; merged into moves at the end.
  std::vector<std::vector<Rect>> pieces(ranked.size());
  for (size_t k = 0; k < ranked.size(); ++k) {
    const auto [dx, dy] = ranked[k].second;
    for (size_t i = 0; i < changes.size(); ++i) {
      if (moved[i]) continue;
      const Rect& r = changes[i].rect;
      const int32_t sx = r.x - dx, sy = r.y - dy;
      if (sx < 0 || sy < 0 || sx + r.w > prev.width || sy + r.h > prev.height) continue;
      if (!SameRect(cur, r, prev, sx, sy)) continue;
      moved[i] = true;
      pieces[k].push_back(r);
    }
  }

  // 4. Split the remaining tiles into 4-pixel-wide strips and classify each
  // strip row, for the strongest vector only. Strips (rather than whole rows)
  // also catch the left and right edges of a dragged window; narrow ones keep
  // what is left to code at the edge itself.
  if (!ranked.empty()) {
    const auto [dx, dy] = ranked.front().second;
    constexpr int32_t kStrip = 4;
    std::vector<Rect>& partial = pieces.front();
    for (size_t i = 0; i < changes.size(); ++i) {
      if (moved[i]) continue;
      const Rect& r = changes[i].rect;
      const int32_t strips = (r.w + kStrip - 1) / kStrip;
      // The rows of the tile that would have come from inside the picture.
      const int32_t y0 = std::clamp(dy - r.y, 0, r.h), y1 = std::clamp(prev.height + dy - r.y, y0, r.h);
      const uint64_t all = ~0ull >> (kTileSize - r.h);
      uint64_t came[kTileSize / kStrip], fresh[kTileSize / kStrip];  // per strip: rows that moved, that are new
      int n_moved = 0, n_new = 0;
      for (int32_t s = 0; s < strips && n_new * 2 <= strips * r.h; ++s) {
        const int32_t x = r.x + s * kStrip, sx = x - dx;
        const int32_t sw = std::min(kStrip, r.right() - x);
        const size_t bytes = static_cast<size_t>(sw) * 4;
        const uint64_t stayed = SameRows(At(cur, x, r.y), cur.stride, At(prev, x, r.y), prev.stride, r.h, bytes);
        uint64_t shifted = 0;
        if (sx >= 0 && sx + sw <= prev.width && y0 < y1) {
          shifted = SameRows(At(cur, x, r.y + y0), cur.stride, At(prev, sx, r.y + y0 - dy), prev.stride, y1 - y0, bytes)
                    << y0;
        }
        // Rows that match both ways (blank rows) join the run next to them,
        // so a static header stays static and a moving page stays one move:
        // the one above, or the one below if that is new (or there is none).
        const uint64_t both = shifted & stayed, only_shifted = shifted & ~stayed;
        const uint64_t open = both & ~RunsBelow(both, shifted ^ stayed);
        came[s] = only_shifted | RunsBelow(both, only_shifted) | RunsAbove(open, only_shifted);
        fresh[s] = all & ~(shifted | stayed);
        n_moved += std::popcount(came[s]);
        n_new += std::popcount(fresh[s]);
      }
      if (n_moved == 0 || n_new * 2 > strips * r.h) continue;  // not worth splitting
      moved[i] = true;
      // The runs of rows as rects; a strip with the same rows as the one
      // before it widens that one's.
      auto add = [&](const uint64_t* rows_of, std::vector<Rect>& out) {
        size_t before = out.size();
        for (int32_t s = 0; s < strips; ++s) {
          const int32_t x = r.x + s * kStrip, sw = std::min(kStrip, r.right() - x);
          if (s > 0 && rows_of[s] == rows_of[s - 1]) {
            for (size_t k = before; k < out.size(); ++k) out[k].w += sw;
            continue;
          }
          before = out.size();
          for (uint64_t left = rows_of[s]; left != 0; left &= left + (left & (0 - left))) {
            const int y = std::countr_zero(left);
            out.push_back({x, r.y + y, sw, std::countr_one(left >> y)});
          }
        }
      };
      add(came, partial);
      std::vector<Rect> res;
      add(fresh, res);
      // Join strips that ended up with some of the same rows.
      std::sort(res.begin(), res.end(), [](const Rect& a, const Rect& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
      });
      for (const Rect& run : res) {
        auto& out = residual[i];
        if (!out.empty() && out.back().y == run.y && out.back().h == run.h &&
            out.back().right() == run.x) {
          out.back().w += run.w;
        } else {
          out.push_back(run);
        }
      }
    }

    // Unchanged tiles inside the moving area (blank page, flat window body)
    // also match the shifted picture. Copying them changes nothing where the
    // source is shown exactly (see MotionOptions::may_copy_unchanged), and
    // it lets the pieces around them join into a few large moves.
    if (!partial.empty()) {
      Rect box = partial.front();
      for (const Rect& r : partial) {
        const int32_t x1 = std::max(box.right(), r.right()), y1 = std::max(box.bottom(), r.bottom());
        box.x = std::min(box.x, r.x);
        box.y = std::min(box.y, r.y);
        box.w = x1 - box.x;
        box.h = y1 - box.y;
      }
      std::vector<uint8_t> is_changed(static_cast<size_t>((cur.width + kTileSize - 1) / kTileSize) *
                                      ((cur.height + kTileSize - 1) / kTileSize));
      const int32_t cols = (cur.width + kTileSize - 1) / kTileSize;
      for (const auto& c : changes) is_changed[static_cast<size_t>(c.row) * cols + c.col] = 1;
      for (int32_t row = box.y / kTileSize; row <= (box.bottom() - 1) / kTileSize; ++row) {
        for (int32_t col = box.x / kTileSize; col <= (box.right() - 1) / kTileSize; ++col) {
          if (is_changed[static_cast<size_t>(row) * cols + col]) continue;
          Rect r{col * kTileSize, row * kTileSize, kTileSize, kTileSize};
          r.w = std::min(r.w, cur.width - r.x);
          r.h = std::min(r.h, cur.height - r.y);
          const int32_t sx = r.x - dx, sy = r.y - dy;
          if (sx < 0 || sy < 0 || sx + r.w > prev.width || sy + r.h > prev.height) continue;
          if (opts.may_copy_unchanged && !opts.may_copy_unchanged({sx, sy, r.w, r.h})) continue;
          if (SameRect(cur, r, prev, sx, sy)) partial.push_back(r);
        }
      }
    }
  }

  std::vector<Move> moves;
  for (size_t k = 0; k < ranked.size(); ++k) {
    const auto [dx, dy] = ranked[k].second;
    for (const Rect& r : MergeRects(std::move(pieces[k]))) moves.push_back({r, dx, dy});
  }
  return moves;
}

namespace {

void ApplyMovesTo(std::span<const Move> moves, uint8_t* px, size_t bytes_per_pixel, int32_t width,
                  int32_t height, std::vector<uint8_t>& scratch) {
  if (moves.empty()) return;
  const size_t stride = static_cast<size_t>(width) * bytes_per_pixel;
  scratch.assign(px, px + stride * height);
  for (const Move& m : moves) {
    const Rect s = m.src();
    // Callers validate moves; this only guards memory.
    if (s.x < 0 || s.y < 0 || s.right() > width || s.bottom() > height || m.dst.x < 0 ||
        m.dst.y < 0 || m.dst.right() > width || m.dst.bottom() > height || m.dst.empty()) {
      continue;
    }
    for (int32_t y = 0; y < m.dst.h; ++y) {
      std::memcpy(px + (m.dst.y + y) * stride + static_cast<size_t>(m.dst.x) * bytes_per_pixel,
                  scratch.data() + (s.y + y) * stride + static_cast<size_t>(s.x) * bytes_per_pixel,
                  static_cast<size_t>(m.dst.w) * bytes_per_pixel);
    }
  }
}

}  // namespace

void ApplyMoves(std::span<const Move> moves, uint8_t* bgra, int32_t width, int32_t height,
                std::vector<uint8_t>& scratch) {
  ApplyMovesTo(moves, bgra, 4, width, height, scratch);
}

void ApplyMovesToPlane(std::span<const Move> moves, uint8_t* plane, int32_t width, int32_t height,
                       std::vector<uint8_t>& scratch) {
  ApplyMovesTo(moves, plane, 1, width, height, scratch);
}

}  // namespace rdacore::tile
