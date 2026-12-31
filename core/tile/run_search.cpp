#include "tile/run_search.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

namespace rdacore::tile {
namespace {

// Four pixels (compiles to NEON and SSE2 alike).
using Px4 = uint32_t __attribute__((ext_vector_type(4)));
using Int4 = int32_t __attribute__((ext_vector_type(4)));

inline Px4 Load4(const uint8_t* p) {
  Px4 v;
  std::memcpy(&v, p, sizeof v);
  return v;
}

// Two pixels, alpha cleared.
inline uint64_t Load2(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return v & 0x00ffffff00ffffffull;
}

inline const uint8_t* At(const ImageView& img, int32_t x, int32_t y) {
  return img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(x) * 4;
}

// One bit for each of the 16 pixels at `p`: whether it differs from the one
// to its left (`before`: the four pixels that begin one to the left of p).
// kPattern: that, turned over for half of all colours. In a film or in noise
// every pixel differs from the next, and the changes alone are all ones.
template <bool kPattern>
inline uint64_t Bits16(const uint8_t* p, Px4 before) {
  const Px4 bit = {1, 2, 4, 8};
  auto mark = [&](Px4 px, Px4 left, int shift) {
    Px4 on = (Px4)(((px ^ left) & 0x00ffffffu) != 0);
    // (The multiplier ends in a zero byte, so alpha falls out of the product.)
    if constexpr (kPattern) on ^= (Px4)((Int4)(px * 0x3779b100u) < 0);
    return on & (bit << shift);
  };
  // (Written out: the packages are built for size, and loops of vectors stay
  // loops there, at half the speed.)
  return __builtin_reduce_or(mark(Load4(p), before, 0) | mark(Load4(p + 16), Load4(p + 12), 4) |
                             mark(Load4(p + 32), Load4(p + 28), 8) | mark(Load4(p + 48), Load4(p + 44), 12));
}

// ... and of the 64 at `p`: bit i for pixel i. Bit 0 is never set, as the
// pixel to the left is not part of the run.
template <bool kPattern>
inline uint64_t Bits64(const uint8_t* p) {
  return (Bits16<kPattern>(p, Load4(p).xxyz) | Bits16<kPattern>(p + 64, Load4(p + 60)) << 16 |
          Bits16<kPattern>(p + 128, Load4(p + 124)) << 32 | Bits16<kPattern>(p + 192, Load4(p + 188)) << 48) &
         ~1ull;
}

inline uint64_t ChangesOf(const uint8_t* p) { return Bits64<false>(p); }
inline uint64_t PatternOf(const uint8_t* p) { return Bits64<true>(p); }

// Whether the 64 pixels at `p` are all like those of `colour`.
inline bool AllLike(const uint8_t* p, Px4 colour) {
  auto differ = [&](const uint8_t* q) {
    return (Load4(q) ^ colour) | (Load4(q + 16) ^ colour) | (Load4(q + 32) ^ colour) | (Load4(q + 48) ^ colour);
  };
  return (__builtin_reduce_or(differ(p) | differ(p + 64) | differ(p + 128) | differ(p + 192)) & 0x00ffffffu) == 0;
}

constexpr uint64_t kMix = 0x9e3779b97f4a7c15ull;

uint64_t HashRun(const uint8_t* p) {
  uint64_t h = 0;
  for (int i = 0; i < kRunLength * 4; i += 32) {
    h = (h ^ h >> 29) * 0xbf58476d1ce4e5b9ull;
    h += Load2(p + i) * kMix + Load2(p + i + 8) * 0xc2b2ae3d27d4eb4full +
         Load2(p + i + 16) * 0x165667b19e3779f9ull + Load2(p + i + 24) * 0xd6e8feb86659fd93ull;
  }
  return h ^ h >> 32;
}

// The seven pixels looked up at a time.
constexpr int32_t kKey = 7;
// The last pixel in a window that differs from the one to its left has at
// least kRunMinChanges - 1 others before it, so the kKey that end with it lie
// in the window (see Search::Next).
static_assert(kKey <= kRunMinChanges + 1);

struct Key {
  explicit Key(const uint8_t* p) : a(Load2(p)), b(Load2(p + 8)), c(Load2(p + 16)), d(Load2(p + 20)) {}
  bool AllAlike() const { return ((a ^ b) | (b ^ c) | (c ^ d) | (a ^ std::rotl(a, 32))) == 0; }
  uint64_t Hash() const {
    return a * kMix + b * 0xc2b2ae3d27d4eb4full + c * 0x165667b19e3779f9ull + d * 0xd6e8feb86659fd93ull;
  }
  uint64_t a, b, c, d;  // two pixels each, the sixth twice
};

// Numbers by 64-bit keys other than 0, for a known number of keys.
class Table {
 public:
  explicit Table(size_t keys) : bits_(std::bit_width(keys * 4)), slots_(size_t{1} << bits_) {}
  uint32_t& operator[](uint64_t key) {
    Slot& s = slots_[Find(key)];
    s.key = key;
    return s.number;
  }
  // 0 for a key that was never given one.
  uint32_t Get(uint64_t key) const { return slots_[Find(key)].number; }

 private:
  struct Slot {
    uint64_t key = 0;
    uint32_t number = 0;
  };
  size_t Find(uint64_t key) const {
    size_t i = key * kMix >> (64 - bits_);
    while (slots_[i].key != key && slots_[i].key != 0) i = (i + 1) & (slots_.size() - 1);
    return i;
  }
  int bits_;
  std::vector<Slot> slots_;
};

class Search {
 public:
  Search(std::span<const uint8_t* const> runs, size_t limit);
  void Row(const uint8_t* row, int32_t width, int32_t y);
  std::vector<RunPlace> Found() const;

 private:
  static constexpr uint32_t kNone = ~0u;
  struct Run {
    uint64_t pattern = 0;
    size_t found = 0;
    uint32_t next_equal = kNone;
  };
  struct Window {
    int32_t x;    // where it begins
    int32_t end;  // the last pixel of the key to look up; 0: no window left in the row
  };

  static uint64_t FilterBits(uint64_t hash) { return 1ull << (hash >> 32 & 63) | 1ull << (hash >> 38 & 63); }
  static Window Next(const uint8_t* row, int32_t last, int32_t x);
  void LookCloser(const uint8_t* row, int32_t last, int32_t y, Window w, uint64_t hash);

  const size_t limit_;
  std::vector<Run> runs_;
  // The keys the runs have: a filter of two bits each, which nearly always
  // says no, and how far from the start of a run they end (bit i: i pixels).
  int filter_shift_ = 0, ends_shift_ = 0;
  std::vector<uint64_t> filter_, ends_;
  Table patterns_;  // how many runs with this pattern are still looked for
  Table by_hash_;   // the first run with this hash, + 1
  std::vector<RunPlace> found_;
};

Search::Search(std::span<const uint8_t* const> runs, size_t limit)
    : limit_(limit), runs_(runs.size()), patterns_(runs.size()), by_hash_(runs.size()) {
  const size_t keys = runs.size() * (kRunLength - kKey + 1);
  const int filter_bits = std::clamp(static_cast<int>(std::bit_width(keys * 16)), 14, 20);
  const int ends_bits = std::clamp(static_cast<int>(std::bit_width(keys)), 10, 16);
  filter_shift_ = 64 - (filter_bits - 6);
  ends_shift_ = 64 - ends_bits;
  filter_.resize(size_t{1} << (filter_bits - 6));
  ends_.resize(size_t{1} << ends_bits);
  for (uint32_t i = 0; i < runs.size(); ++i) {
    // Equal runs are looked for once.
    uint32_t& first = by_hash_[HashRun(runs[i]) | 1];
    if (first != 0) {
      runs_[i].next_equal = std::exchange(runs_[first - 1].next_equal, i);
      continue;
    }
    first = i + 1;
    runs_[i].pattern = PatternOf(runs[i]) | 1;
    ++patterns_[runs_[i].pattern];
    // Bit e: pixels e - 6 .. e are not all alike.
    uint64_t ends = ChangesOf(runs[i]);
    ends |= ends << 1;
    ends |= ends << 2;
    ends |= ends << 2;
    for (ends &= ~0ull << (kKey - 1); ends != 0; ends &= ends - 1) {
      const int e = std::countr_zero(ends);
      const uint64_t hash = Key(runs[i] + (e - (kKey - 1)) * 4).Hash();
      filter_[hash >> filter_shift_] |= FilterBits(hash);
      ends_[hash >> ends_shift_] |= 1ull << e;
    }
  }
}

// A window is the kRunLength pixels from x on: a place where a run may be.
void Search::Row(const uint8_t* row, int32_t width, int32_t y) {
  const int32_t last = width - kRunLength;
  for (int32_t x = 0; x <= last;) {
    Window w{x, x + kRunLength - 1};
    Key key(row + static_cast<size_t>(w.end - (kKey - 1)) * 4);
    if (key.AllAlike()) {
      w = Next(row, last, x);
      if (w.end == 0) return;
      key = Key(row + static_cast<size_t>(w.end - (kKey - 1)) * 4);
    }
    // Every window from w.x to the one that begins with the key holds it.
    const uint64_t hash = key.Hash(), bits = FilterBits(hash);
    if ((filter_[hash >> filter_shift_] & bits) == bits) [[unlikely]] LookCloser(row, last, y, w, hash);
    x = w.end - (kKey - 1) + 1;
  }
}

// The next window from x on that may be a run, and the last pixel in it that
// differs from the one to its left. It is called where the window at x ends
// in pixels that are all alike, which is most often a plain place.
Search::Window Search::Next(const uint8_t* row, int32_t last, int32_t x) {
  auto at = [row](int32_t px) { return row + static_cast<size_t>(px) * 4; };
  if (const uint64_t end = Bits16<false>(at(x + 48), Load4(at(x + 47)))) {
    return {x, x + 47 + static_cast<int32_t>(std::bit_width(end))};
  }
  uint64_t changes = ChangesOf(at(x));
  for (int n = std::popcount(changes); n < kRunMinChanges;) {
    // Too plain for a run, and so are the windows after it, up to the one
    // that the missing changes come into.
    if (n == 0) {
      while (x + kRunLength <= last && AllLike(at(x + kRunLength), Load4(at(x)).xxxx)) x += kRunLength;
    }
    // Of the kRunLength - 1 pixels after the window: bit i for pixel i of
    // the window that begins with the last pixel of this one.
    const int32_t next = x + kRunLength - 1, inside = std::min(next, last);
    uint64_t more = ChangesOf(at(inside)) >> (next - inside) & ~1ull;
    const int m = std::popcount(more);
    if (n + m >= kRunMinChanges) {
      while (++n < kRunMinChanges) more &= more - 1;
      x += std::countr_zero(more);
      return {x, x + kRunLength - 1};
    }
    if (next > last) return {next, 0};
    x = next;
    changes = more;
    n = m;
  }
  return {x, x + kRunLength - 1 - std::countl_zero(changes)};
}

// Some run may have the key that ends at w.end: looks at the windows from w.x
// on that would have it where that run has it.
void Search::LookCloser(const uint8_t* row, int32_t last, int32_t y, Window w, uint64_t hash) {
  uint64_t ends = ends_[hash >> ends_shift_] & ~0ull >> (kRunLength - 1 - (w.end - w.x));
  if (w.end > last) ends &= ~0ull << (w.end - last);  // the row ends before the others do
  if (ends == 0) return;
  // The patterns of all windows from w.x on, in two overlapping pieces.
  const int32_t second = std::min(w.x + kRunLength - 1, last);
  const uint64_t a = PatternOf(row + static_cast<size_t>(w.x) * 4);
  const uint64_t b = PatternOf(row + static_cast<size_t>(second) * 4);
  for (; ends != 0; ends &= ends - 1) {
    const int32_t x = w.end - std::countr_zero(ends);
    const uint64_t pattern = a >> (x - w.x) | b << (second - x) | 1;
    if (patterns_.Get(pattern) == 0) continue;
    const uint32_t i = by_hash_.Get(HashRun(row + static_cast<size_t>(x) * 4) | 1);
    if (i == 0 || runs_[i - 1].found > limit_) continue;
    Run& run = runs_[i - 1];
    found_.push_back({i - 1, x, y});
    if (++run.found > limit_) --patterns_[run.pattern];
  }
}

std::vector<RunPlace> Search::Found() const {
  std::vector<RunPlace> out;
  out.reserve(found_.size());
  for (const RunPlace& p : found_) {
    if (runs_[p.run].found > limit_) continue;
    for (uint32_t i = p.run; i != kNone; i = runs_[i].next_equal) out.push_back({i, p.x, p.y});
  }
  return out;
}

}  // namespace

int32_t MostDetailedRow(const ImageView& img, const Rect& r) {
  int32_t best = -1;
  int most = kRunMinChanges - 1;
  for (int32_t y = r.y; y < r.bottom(); ++y) {
    const int n = std::popcount(ChangesOf(At(img, r.x, y)));
    if (n > most) {
      most = n;
      best = y;
    }
  }
  return best;
}

std::vector<RunPlace> FindRuns(const ImageView& img, std::span<const uint8_t* const> runs, size_t limit) {
  if (runs.empty() || img.width < kRunLength) return {};
  Search search(runs, limit);
  for (int32_t y = 0; y < img.height; ++y) search.Row(At(img, 0, y), img.width, y);
  return search.Found();
}

}  // namespace rdacore::tile
