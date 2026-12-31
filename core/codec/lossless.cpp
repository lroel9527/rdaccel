#include "codec/lossless.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "codec/context_tiles.h"
#include "proto/wire.h"

namespace rdacore::codec {
namespace {

// Text tiles are small, so a stronger level costs little time and finds more
// of the repeats in the history.
constexpr int kDeflateLevel = 6;
constexpr uint32_t kEmpty = 0xffffffffu;  // never a real colour: alpha is masked off

inline uint32_t Rgb(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v & 0x00ffffffu;  // little-endian BGRA -> 0x00RRGGBB
}

// Bits per index for a palette size. Packing is not just about size: with one
// byte per index, a 3-colour tile has only 27 distinct 3-byte strings, so the
// deflate hash chains get so long that matches from earlier frames are never
// reached. Packed bytes look far more varied.
int IndexBits(size_t colors) {
  if (colors <= 2) return 1;
  if (colors <= 4) return 2;
  if (colors <= 16) return 4;
  return 8;
}

// Rows start on a byte boundary so identical rows pack to identical bytes.
size_t PackedSize(const Rect& r, int bits) {
  return static_cast<size_t>((r.w * bits + 7) / 8) * r.h;
}

void PackIndices(const PaletteTile& t, int bits, proto::ByteWriter& w) {
  const uint8_t* idx = t.indices.data();
  for (int32_t y = 0; y < t.rect.h; ++y) {
    uint32_t acc = 0;
    int n = 0;
    for (int32_t x = 0; x < t.rect.w; ++x) {
      acc = (acc << bits) | *idx++;
      n += bits;
      if (n == 8) {
        w.u8(static_cast<uint8_t>(acc));
        acc = 0;
        n = 0;
      }
    }
    if (n > 0) w.u8(static_cast<uint8_t>(acc << (8 - n)));
  }
}

bool UnpackIndices(std::span<const uint8_t> in, int bits, size_t max_index, PaletteTile& t) {
  t.indices.resize(static_cast<size_t>(t.rect.w) * t.rect.h);
  const uint32_t mask = (1u << bits) - 1;
  const uint8_t* p = in.data();
  uint8_t* out = t.indices.data();
  for (int32_t y = 0; y < t.rect.h; ++y) {
    int n = 0;
    uint8_t cur = 0;
    for (int32_t x = 0; x < t.rect.w; ++x) {
      if (n == 0) {
        cur = *p++;
        n = 8;
      }
      n -= bits;
      const uint8_t v = static_cast<uint8_t>((cur >> n) & mask);
      if (v > max_index) return false;
      *out++ = v;
    }
  }
  return true;
}

}  // namespace

bool ExtractPalette(const ImageView& img, const Rect& r, int max_colors, PaletteTile& out) {
  max_colors = std::clamp(max_colors, 1, 256);
  // Open-addressing table, 4x the colour budget so probes stay short.
  constexpr int kSlots = 1024;
  std::array<uint32_t, kSlots> keys;
  std::array<uint32_t, kSlots> counts;
  std::array<uint8_t, kSlots> first_index;
  keys.fill(kEmpty);
  std::vector<uint32_t> colors;
  colors.reserve(static_cast<size_t>(max_colors));
  out.rect = r;
  out.indices.resize(static_cast<size_t>(r.w) * r.h);

  uint32_t last = kEmpty;
  int last_slot = 0;
  size_t i = 0;
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const uint8_t* p = img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(r.x) * 4;
    for (int32_t x = 0; x < r.w; ++x, p += 4, ++i) {
      const uint32_t c = Rgb(p);
      int slot = last_slot;
      if (c != last) {
        slot = static_cast<int>((c * 0x9e3779b1u) >> 22);  // top 10 bits
        while (keys[slot] != kEmpty && keys[slot] != c) slot = (slot + 1) & (kSlots - 1);
        if (keys[slot] == kEmpty) {
          if (static_cast<int>(colors.size()) == max_colors) return false;
          keys[slot] = c;
          counts[slot] = 0;
          first_index[slot] = static_cast<uint8_t>(colors.size());
          colors.push_back(c);
        }
        last = c;
        last_slot = slot;
      }
      ++counts[slot];
      out.indices[i] = first_index[slot];
    }
  }

  // Sort by frequency (ties by value) so the same content gets the same
  // indices in every tile, which is what lets deflate match across tiles.
  std::vector<uint8_t> order(colors.size());
  for (size_t k = 0; k < order.size(); ++k) order[k] = static_cast<uint8_t>(k);
  auto count_of = [&](uint8_t k) {
    int slot = static_cast<int>((colors[k] * 0x9e3779b1u) >> 22);
    while (keys[slot] != colors[k]) slot = (slot + 1) & (kSlots - 1);
    return counts[slot];
  };
  std::vector<uint32_t> freq(colors.size());
  for (size_t k = 0; k < colors.size(); ++k) freq[k] = count_of(static_cast<uint8_t>(k));
  std::sort(order.begin(), order.end(), [&](uint8_t a, uint8_t b) {
    return freq[a] != freq[b] ? freq[a] > freq[b] : colors[a] < colors[b];
  });
  std::array<uint8_t, 256> remap{};
  out.colors.resize(colors.size());
  for (size_t k = 0; k < order.size(); ++k) {
    remap[order[k]] = static_cast<uint8_t>(k);
    out.colors[k] = colors[order[k]];
  }
  for (auto& idx : out.indices) idx = remap[idx];
  return true;
}

bool ExtractReducedPalette(const ImageView& img, const Rect& r, int max_colors, int exact_colors,
                           int max_source_colors, PaletteTile& out, bool* reduced, bool faithful,
                           int smooth_levels) {
  if (reduced) *reduced = false;
  max_colors = std::clamp(max_colors, 2, 256);
  exact_colors = std::clamp(exact_colors, 1, 256);
  if (ExtractPalette(img, r, max_colors, out)) return true;
  constexpr int kMaxSource = 4096;
  max_source_colors = std::clamp(max_source_colors, exact_colors, kMaxSource);

  // Every distinct colour with its pixel count, and each pixel's colour.
  constexpr int kSlots = kMaxSource * 4;
  std::vector<uint32_t> keys(kSlots, kEmpty);
  std::vector<uint16_t> slot_color(kSlots);
  std::vector<uint32_t> colors, counts;
  std::vector<uint16_t> px(static_cast<size_t>(r.w) * r.h);
  uint32_t last = kEmpty;
  uint16_t last_color = 0;
  size_t i = 0;
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const uint8_t* p = img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(r.x) * 4;
    for (int32_t x = 0; x < r.w; ++x, p += 4, ++i) {
      const uint32_t c = Rgb(p);
      if (c != last) {
        int slot = static_cast<int>((c * 0x9e3779b1u) >> 18);  // top 14 bits
        while (keys[slot] != kEmpty && keys[slot] != c) slot = (slot + 1) & (kSlots - 1);
        if (keys[slot] == kEmpty) {
          if (static_cast<int>(colors.size()) == max_source_colors) return false;
          keys[slot] = c;
          slot_color[slot] = static_cast<uint16_t>(colors.size());
          colors.push_back(c);
          counts.push_back(0);
        }
        last = c;
        last_color = slot_color[slot];
      }
      ++counts[last_color];
      px[i] = last_color;
    }
  }
  const size_t n = colors.size();
  auto dist2 = [&](size_t a, size_t b) {
    const uint32_t ca = colors[a], cb = colors[b];
    const int d0 = static_cast<int>(ca & 255) - static_cast<int>(cb & 255);
    const int d1 = static_cast<int>((ca >> 8) & 255) - static_cast<int>((cb >> 8) & 255);
    const int d2 = static_cast<int>((ca >> 16) & 255) - static_cast<int>((cb >> 16) & 255);
    return static_cast<uint32_t>(d0 * d0 + d1 * d1 + d2 * d2);
  };
  // Pick the colours to keep: the most frequent first, then again and again
  // the one that is furthest from those kept, weighted by how many pixels
  // have it (the square root: a rare colour far away, such as the core of
  // thin text, still counts). The ramp between background and text ends up
  // covered evenly.
  size_t first = 0;
  for (size_t k = 1; k < n; ++k) {
    if (counts[k] > counts[first] || (counts[k] == counts[first] && colors[k] < colors[first])) first = k;
  }
  std::vector<uint32_t> nearest_d(n);
  std::vector<uint16_t> nearest(n, 0);
  std::vector<float> weight(n);
  for (size_t k = 0; k < n; ++k) {
    nearest_d[k] = dist2(k, first);
    weight[k] = std::sqrt(static_cast<float>(counts[k]));
  }
  std::vector<size_t> kept{first};
  // Faithful: where the picture is smooth, a merged colour shows. A wallpaper
  // gradient or a translucent panel reduced to 64 colours came out in
  // bands, with a seam at every tile (each tile picks its own colours);
  // next to an edge (text against its background) the same error is not
  // seen. So per colour, the pixels that have no strongly different
  // neighbour: those must keep their colour, or very nearly.
  std::vector<uint32_t> smooth;
  if (faithful) {
    smooth.assign(n, 0);
    constexpr int kEdge = 20;  // levels, in any channel
    auto differs = [&](uint16_t a, uint16_t b) {
      if (a == b) return false;
      const uint32_t ca = colors[a], cb = colors[b];
      return std::abs(static_cast<int>(ca & 255) - static_cast<int>(cb & 255)) > kEdge ||
             std::abs(static_cast<int>((ca >> 8) & 255) - static_cast<int>((cb >> 8) & 255)) > kEdge ||
             std::abs(static_cast<int>((ca >> 16) & 255) - static_cast<int>((cb >> 16) & 255)) > kEdge;
    };
    for (int32_t y = 0; y < r.h; ++y) {
      const uint16_t* row = px.data() + static_cast<size_t>(y) * r.w;
      for (int32_t x = 0; x < r.w; ++x) {
        const uint16_t v = row[x];
        const bool edge = (x > 0 && differs(v, row[x - 1])) || (x + 1 < r.w && differs(v, row[x + 1])) ||
                          (y > 0 && differs(v, row[x - r.w])) || (y + 1 < r.h && differs(v, row[x + r.w]));
        if (!edge) ++smooth[v];
      }
    }
  }
  auto smooth_kept = [&] {
    if (!faithful) return true;
    const auto seen = static_cast<uint32_t>(3 * smooth_levels * smooth_levels);  // squared distance
    uint64_t off = 0;
    for (size_t k = 0; k < n; ++k) {
      if (nearest_d[k] > seen) off += smooth[k];
    }
    return off * 200 <= static_cast<uint64_t>(r.w) * r.h;  // half a percent of the tile
  };
  // Whether what is kept so far stays close to the picture. A photo's tile
  // has most of its pixels far from any of 16 colours; a gradient under
  // text has them a few levels off.
  auto close_enough = [&] {
    constexpr uint32_t kFar = 24 * 24;     // a visible step
    constexpr double kMaxMeanSquare = 40;  // about 6 levels RMS
    uint64_t far = 0, sum = 0;
    for (size_t k = 0; k < n; ++k) {
      sum += static_cast<uint64_t>(nearest_d[k]) * counts[k];
      if (nearest_d[k] > kFar) far += counts[k];
    }
    const auto total = static_cast<uint64_t>(r.w) * r.h;
    return far * 50 <= total && static_cast<double>(sum) <= kMaxMeanSquare * static_cast<double>(total);
  };
  // Whether every 16 x 16 cell of the tile, on its own, stays within
  // `bound` (mean squared RGB distance a pixel). The tile's mean can be fine
  // while its errors sit in the cells with text: the shades of anti-aliasing
  // are what is merged.
  auto cells_close = [&](double bound) {
    for (int32_t cy = 0; cy < r.h; cy += 16) {
      for (int32_t cx = 0; cx < r.w; cx += 16) {
        const int32_t h = std::min(16, r.h - cy), w = std::min(16, r.w - cx);
        uint64_t sum = 0;
        for (int32_t y = cy; y < cy + h; ++y) {
          const uint16_t* row = px.data() + static_cast<size_t>(y) * r.w;
          for (int32_t x = cx; x < cx + w; ++x) sum += nearest_d[row[x]];
        }
        if (static_cast<double>(sum) > bound * static_cast<double>(w * h)) return false;
      }
    }
    return true;
  };
  const bool plainly_text = static_cast<int>(n) <= exact_colors;
  const bool gated = faithful || !plainly_text;
  constexpr double kCell40Db = 3.0 * 255 * 255 / 1e4;  // 19.5: a cell at 40 dB PSNR
  bool enough = false;
  int limit = max_colors;
  const int last_limit = faithful ? std::min(64, max_colors * 4) : max_colors;
  for (;;) {
    while (static_cast<int>(kept.size()) < limit) {
      size_t best = n;
      float best_score = 0;
      for (size_t k = 0; k < n; ++k) {
        const float score = static_cast<float>(nearest_d[k]) * weight[k];
        if (score > best_score) {
          best_score = score;
          best = k;
        }
      }
      if (best == n) break;  // every colour is kept already
      const auto id = static_cast<uint16_t>(kept.size());
      kept.push_back(best);
      for (size_t k = 0; k < n; ++k) {
        const uint32_t d = dist2(k, best);
        if (d < nearest_d[k]) {
          nearest_d[k] = d;
          nearest[k] = id;
        }
      }
      // A background that may be a few levels off needs one or two colours,
      // not a dozen shades of it, whose noise is what would cost the bytes.
      if (faithful && smooth_levels > 1 && close_enough() && smooth_kept() && cells_close(kCell40Db)) {
        enough = true;
        break;
      }
    }
    if (enough) break;
    if (!gated || (close_enough() && smooth_kept())) break;
    if (limit >= last_limit) {
      // Not with any number of colours tried: not a tile to reduce. (With
      // up to `exact_colors` it still fits the lossless layer as it is;
      // whether that is worth it is the caller's to say.)
      return false;
    }
    limit = std::min(last_limit, limit * 2);
  }
  // Faithful: the same number of colours, chosen better where a cell with
  // text is off by more than 40 dB would show (the decision above, whether
  // to reduce and to how many, stays the greedy pick's: so does the cost).
  // Each kept colour but the background and the one furthest from it (the
  // core of the strokes, which must keep its contrast) moves to the member
  // of its group that is closest to the group as a whole, weighted by
  // pixels; a few rounds. A colour that a cell shown exactly uses stays, so
  // that cell stays exact. Where that would show on the smooth parts or
  // leave the tile less close, the greedy pick stays.
  constexpr int kRounds = 3;
  constexpr size_t kCandidates = 32;  // per group, its most frequent colours
  if (faithful && kept.size() > 2 && !cells_close(kCell40Db)) {
    const auto kept0 = kept;
    const auto nearest0 = nearest;
    const auto nearest_d0 = nearest_d;
    std::vector<uint8_t> fixed(kept.size(), 0);
    fixed[0] = 1;  // `first`, the background
    size_t extreme = 1;
    for (size_t j = 1; j < kept.size(); ++j) {
      if (dist2(kept[j], first) > dist2(kept[extreme], first)) extreme = j;
    }
    fixed[extreme] = 1;
    for (int32_t cy = 0; cy < r.h; cy += 16) {
      for (int32_t cx = 0; cx < r.w; cx += 16) {
        const int32_t h = std::min(16, r.h - cy), w = std::min(16, r.w - cx);
        bool exact = true;
        for (int32_t y = cy; y < cy + h && exact; ++y) {
          const uint16_t* row = px.data() + static_cast<size_t>(y) * r.w;
          for (int32_t x = cx; x < cx + w && exact; ++x) exact = nearest_d[row[x]] == 0;
        }
        if (!exact) continue;
        for (int32_t y = cy; y < cy + h; ++y) {
          const uint16_t* row = px.data() + static_cast<size_t>(y) * r.w;
          for (int32_t x = cx; x < cx + w; ++x) fixed[nearest[row[x]]] = 1;
        }
      }
    }
    std::vector<std::vector<uint16_t>> members(kept.size());
    std::vector<uint16_t> cand;
    for (int round = 0; round < kRounds; ++round) {
      for (auto& m : members) m.clear();
      for (size_t k = 0; k < n; ++k) members[nearest[k]].push_back(static_cast<uint16_t>(k));
      bool moved = false;
      for (size_t j = 0; j < kept.size(); ++j) {
        const auto& m = members[j];
        if (fixed[j] || m.size() < 2) continue;
        cand = m;
        if (cand.size() > kCandidates) {
          std::partial_sort(cand.begin(), cand.begin() + kCandidates, cand.end(),
                            [&](uint16_t a, uint16_t b) { return counts[a] > counts[b]; });
          cand.resize(kCandidates);
        }
        uint64_t best = UINT64_MAX;
        size_t best_c = kept[j];
        for (const uint16_t c : cand) {
          uint64_t e = 0;
          for (const uint16_t k : m) e += static_cast<uint64_t>(dist2(k, c)) * counts[k];
          if (e < best) {
            best = e;
            best_c = c;
          }
        }
        if (best_c != kept[j]) {
          kept[j] = best_c;
          moved = true;
        }
      }
      if (!moved) break;
      for (size_t k = 0; k < n; ++k) {
        nearest_d[k] = UINT32_MAX;
        for (size_t j = 0; j < kept.size(); ++j) {
          const uint32_t d = dist2(k, kept[j]);
          if (d < nearest_d[k]) {
            nearest_d[k] = d;
            nearest[k] = static_cast<uint16_t>(j);
          }
        }
      }
    }
    if (!(close_enough() && smooth_kept())) {
      kept = kept0;
      nearest = nearest0;
      nearest_d = nearest_d0;
    }
  }
  // Most frequent first (ties by value), as ExtractPalette does.
  std::vector<uint32_t> kept_count(kept.size(), 0);
  for (size_t k = 0; k < n; ++k) kept_count[nearest[k]] += counts[k];
  std::vector<uint16_t> order(kept.size());
  for (size_t k = 0; k < order.size(); ++k) order[k] = static_cast<uint16_t>(k);
  std::sort(order.begin(), order.end(), [&](uint16_t a, uint16_t b) {
    return kept_count[a] != kept_count[b] ? kept_count[a] > kept_count[b] : colors[kept[a]] < colors[kept[b]];
  });
  std::vector<uint8_t> rank(kept.size());
  out.rect = r;
  out.colors.resize(kept.size());
  for (size_t k = 0; k < order.size(); ++k) {
    rank[order[k]] = static_cast<uint8_t>(k);
    out.colors[k] = colors[kept[order[k]]];
  }
  out.indices.resize(px.size());
  for (size_t k = 0; k < px.size(); ++k) out.indices[k] = rank[nearest[px[k]]];
  if (reduced) *reduced = true;
  return true;
}

void PaintPalette(const PaletteTile& t, uint8_t* bgra, int32_t stride) {
  std::array<uint32_t, 256> px{};
  for (size_t k = 0; k < t.colors.size(); ++k) px[k] = t.colors[k] | 0xff000000u;
  size_t i = 0;
  for (int32_t y = 0; y < t.rect.h; ++y) {
    uint8_t* row = bgra + static_cast<size_t>(t.rect.y + y) * stride + static_cast<size_t>(t.rect.x) * 4;
    for (int32_t x = 0; x < t.rect.w; ++x, ++i) std::memcpy(row + x * 4, &px[t.indices[i]], 4);
  }
}

// ---------------------------------------------------------------------------

struct LosslessEncoder::Impl {
  z_stream zs{};
  std::unique_ptr<ContextTileModel> model;  // created with the first context tile
};

LosslessEncoder::LosslessEncoder() : impl_(std::make_unique<Impl>()) {
  deflateInit(&impl_->zs, kDeflateLevel);
}

LosslessEncoder::~LosslessEncoder() { deflateEnd(&impl_->zs); }

namespace {

// Rects are written relative to the previous one, which keeps the numbers
// small and repetitive for deflate.
void PutRectDelta(proto::ByteWriter& w, const Rect& r, Rect& prev) {
  w.svarint(r.x - prev.x);
  w.svarint(r.y - prev.y);
  w.varint(static_cast<uint64_t>(r.w));
  w.varint(static_cast<uint64_t>(r.h));
  prev = r;
}

bool GetRectDelta(proto::ByteReader& r, Rect& out, Rect& prev, int32_t width, int32_t height) {
  int32_t dx = 0, dy = 0;
  uint32_t w = 0, h = 0;
  if (!(r.svarint32(dx) && r.svarint32(dy) && r.varint32(w) && r.varint32(h))) return false;
  const int64_t x = static_cast<int64_t>(prev.x) + dx, y = static_cast<int64_t>(prev.y) + dy;
  if (x < 0 || y < 0 || w == 0 || h == 0 || x + w > width || y + h > height) {
    return false;
  }
  out = {static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(w),
         static_cast<int32_t>(h)};
  prev = out;
  return true;
}

}  // namespace

std::vector<uint8_t> LosslessEncoder::Encode(const RegionOps& ops, bool reset, std::vector<uint8_t>* context) {
  if (reset) {
    deflateReset(&impl_->zs);
    if (impl_->model) impl_->model->Reset();
  }
  proto::ByteWriter w;
  Rect prev;
  w.varint(ops.stores.size());
  for (const auto& st : ops.stores) {
    w.varint(st.slot);
    PutRectDelta(w, st.rect, prev);
  }
  w.varint(ops.moves.size());
  for (const auto& m : ops.moves) {
    PutRectDelta(w, m.dst, prev);
    w.svarint(m.dx);
    w.svarint(m.dy);
  }
  w.varint(ops.loads.size());
  for (const auto& ld : ops.loads) {
    w.varint(ld.slot);
    PutRectDelta(w, ld.rect, prev);
    w.varint(ld.sx);
    w.varint(ld.sy);
  }
  w.varint(ops.tiles.size());
  for (const auto& t : ops.tiles) {
    PutRectDelta(w, t.rect, prev);
    w.u8(static_cast<uint8_t>(t.colors.size() - 1));
    for (uint32_t c : t.colors) {
      w.u8(static_cast<uint8_t>(c));
      w.u8(static_cast<uint8_t>(c >> 8));
      w.u8(static_cast<uint8_t>(c >> 16));
    }
    if (t.colors.size() > 1) PackIndices(t, IndexBits(t.colors.size()), w);
  }
  if (!ops.context_tiles.empty() && context) {
    // Rects and palettes here (deflate knows a palette it has seen), the
    // indices in the context block.
    std::vector<PaletteTile> ordered = ops.context_tiles;
    w.varint(ordered.size());
    for (auto& t : ordered) {
      OrderForContextModel(t);
      PutRectDelta(w, t.rect, prev);
      w.u8(static_cast<uint8_t>(t.colors.size() - 1));
      for (uint32_t c : t.colors) {
        w.u8(static_cast<uint8_t>(c));
        w.u8(static_cast<uint8_t>(c >> 8));
        w.u8(static_cast<uint8_t>(c >> 16));
      }
    }
    if (!impl_->model) impl_->model = std::make_unique<ContextTileModel>();
    impl_->model->Encode(ordered, *context);
  }
  const auto& raw = w.data();

  z_stream& zs = impl_->zs;
  std::vector<uint8_t> out(deflateBound(&zs, raw.size()) + 16);
  zs.next_in = const_cast<Bytef*>(raw.data());
  zs.avail_in = static_cast<uInt>(raw.size());
  size_t produced = 0;
  for (;;) {
    zs.next_out = out.data() + produced;
    zs.avail_out = static_cast<uInt>(out.size() - produced);
    deflate(&zs, Z_SYNC_FLUSH);
    produced = out.size() - zs.avail_out;
    if (zs.avail_out != 0) break;
    out.resize(out.size() * 2);
  }
  out.resize(produced);
  return out;
}

// ---------------------------------------------------------------------------

struct LosslessDecoder::Impl {
  z_stream zs{};
  bool broken = false;
  std::unique_ptr<ContextTileModel> model;
};

LosslessDecoder::LosslessDecoder() : impl_(std::make_unique<Impl>()) { inflateInit(&impl_->zs); }

LosslessDecoder::~LosslessDecoder() { inflateEnd(&impl_->zs); }

bool LosslessDecoder::Decode(std::span<const uint8_t> data, bool reset, int32_t width,
                             int32_t height, uint32_t slots, RegionOps& ops, std::string* error,
                             std::span<const uint8_t> context) {
  auto fail = [&](const char* why) {
    impl_->broken = true;
    if (error) *error = why;
    return false;
  };
  z_stream& zs = impl_->zs;
  if (reset) {
    inflateReset(&zs);
    impl_->broken = false;
    if (impl_->model) impl_->model->Reset();
  }
  if (impl_->broken) return fail("lossless stream needs a reset after an earlier error");

  // A frame never holds more than every pixel once plus small headers; this
  // bounds memory against a hostile stream.
  const size_t limit = static_cast<size_t>(width) * height * 2 + 4096;
  std::vector<uint8_t> raw(std::min<size_t>(limit, std::max<size_t>(data.size() * 8, 4096)));
  zs.next_in = const_cast<Bytef*>(data.data());
  zs.avail_in = static_cast<uInt>(data.size());
  size_t produced = 0;
  for (;;) {
    zs.next_out = raw.data() + produced;
    zs.avail_out = static_cast<uInt>(raw.size() - produced);
    const int st = inflate(&zs, Z_SYNC_FLUSH);
    produced = raw.size() - zs.avail_out;
    if (st != Z_OK && st != Z_BUF_ERROR) return fail("corrupt lossless data");
    if (zs.avail_in == 0 && zs.avail_out != 0) break;
    if (raw.size() >= limit) return fail("lossless frame too large");
    raw.resize(std::min(limit, raw.size() * 2));
  }

  proto::ByteReader r(std::span<const uint8_t>(raw.data(), produced));
  const uint64_t max_count = static_cast<uint64_t>(width) * height;
  Rect prev;
  uint64_t n = 0;
  auto get_slot_op = [&](SlotOp& op, bool with_offset) {
    if (!(r.varint32(op.slot) && op.slot < slots && GetRectDelta(r, op.rect, prev, width, height) &&
          op.rect.w <= kTileSize && op.rect.h <= kTileSize)) {
      return false;
    }
    if (!with_offset) return true;
    return r.varint32(op.sx) && r.varint32(op.sy) && op.sx + op.rect.w <= static_cast<uint32_t>(kTileSize) &&
           op.sy + op.rect.h <= static_cast<uint32_t>(kTileSize);
  };
  if (!r.varint(n) || n > max_count) return fail("bad store count");
  ops.stores.resize(static_cast<size_t>(n));
  for (auto& st : ops.stores) {
    if (!get_slot_op(st, false)) return fail("bad cache store");
  }
  if (!r.varint(n) || n > max_count) return fail("bad move count");
  ops.moves.resize(static_cast<size_t>(n));
  for (auto& m : ops.moves) {
    if (!(GetRectDelta(r, m.dst, prev, width, height) && r.svarint32(m.dx) && r.svarint32(m.dy))) {
      return fail("bad move");
    }
    const int64_t sx = static_cast<int64_t>(m.dst.x) - m.dx, sy = static_cast<int64_t>(m.dst.y) - m.dy;
    if (sx < 0 || sy < 0 || sx + m.dst.w > width || sy + m.dst.h > height) {
      return fail("move source outside the screen");
    }
  }
  if (!r.varint(n) || n > max_count) return fail("bad load count");
  ops.loads.resize(static_cast<size_t>(n));
  for (auto& ld : ops.loads) {
    if (!get_slot_op(ld, true)) return fail("bad cache load");
  }
  if (!r.varint(n) || n > max_count) return fail("bad tile count");
  auto& tiles = ops.tiles;
  tiles.resize(static_cast<size_t>(n));
  for (auto& t : tiles) {
    uint8_t nc = 0;
    if (!(GetRectDelta(r, t.rect, prev, width, height) && r.u8(nc))) {
      return fail("bad tile header");
    }
    t.colors.resize(static_cast<size_t>(nc) + 1);
    for (auto& c : t.colors) {
      uint8_t b = 0, g = 0, rr = 0;
      if (!(r.u8(b) && r.u8(g) && r.u8(rr))) return fail("truncated palette");
      c = b | (g << 8) | (static_cast<uint32_t>(rr) << 16);
    }
    const size_t npx = static_cast<size_t>(t.rect.w) * t.rect.h;
    if (t.colors.size() == 1) {
      t.indices.assign(npx, 0);
      continue;
    }
    const int bits = IndexBits(t.colors.size());
    std::span<const uint8_t> packed;
    if (!r.bytes(PackedSize(t.rect, bits), packed)) return fail("truncated indices");
    if (!UnpackIndices(packed, bits, nc, t)) return fail("palette index out of range");
  }
  if (!r.at_end()) {
    // Context tiles (codec/context_tiles.h): rects and palettes here, the
    // indices in `context`.
    if (!r.varint(n) || n == 0 || n > max_count) return fail("bad context tile count");
    const size_t first = tiles.size();
    tiles.resize(first + static_cast<size_t>(n));
    uint64_t pixels = 0;
    for (size_t k = first; k < tiles.size(); ++k) {
      PaletteTile& t = tiles[k];
      uint8_t nc = 0;
      if (!(GetRectDelta(r, t.rect, prev, width, height) && r.u8(nc)) || nc < 1 || nc >= kContextTileMaxColors) {
        return fail("bad context tile header");
      }
      t.colors.resize(static_cast<size_t>(nc) + 1);
      for (auto& c : t.colors) {
        uint8_t b = 0, g = 0, rr = 0;
        if (!(r.u8(b) && r.u8(g) && r.u8(rr))) return fail("truncated palette");
        c = b | (g << 8) | (static_cast<uint32_t>(rr) << 16);
      }
      pixels += static_cast<uint64_t>(t.rect.w) * t.rect.h;
    }
    // As for the deflate part: a frame holds every pixel at most twice.
    if (pixels > max_count * 2) return fail("context tiles too large");
    if (!r.at_end()) return fail("trailing lossless data");
    if (!impl_->model) impl_->model = std::make_unique<ContextTileModel>();
    if (!impl_->model->Decode(context, std::span<PaletteTile>(tiles).subspan(first))) {
      return fail("corrupt context tile data");
    }
  }
  return true;
}

}  // namespace rdacore::codec
