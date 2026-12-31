#pragma once

// The host's account of what the viewer shows, and of the work that is still
// to come for it.
//
// HostSession decides everything the viewer shows, so it knows without
// asking what the viewer has everywhere. Every pixel has a state (kPx...),
// and a state is either final or says what brings the pixel further: another
// picture, a turn of its own, a measurement. Whatever is not finished has its
// task, and work is planned for exactly as long as such a state exists
// (WorkPlanned).
//
// The states are kept per pixel because copies move pixels across tiles: a
// scroll is one copy of most of the screen, a dragged window copies itself
// along, the tile cache paints back what it stored. The state goes where the
// pixel goes. Going by tiles, a scroll was as good as the worst tile it read
// from: one icon at video quality made every tile it touched rough, and in
// text mode each was owed again once the scroll stopped (about a quarter of a
// slow scroll's traffic). Up to 3.9 only the quality travelled, while older
// content, the quick pass and what was owed stayed with the tile or in lists
// beside it: nearly every repair of text smeared by a scroll since 3.5 had
// that as its cause.
//
// Text mode decides, sends and measures by cells of 16 x 16 pixels (Cell):
// since when a cell has stood is what tells whether its turn may come,
// whatever goes on in the rest of its tile. What it knows of a tile (whether
// it is owed, how good it is) it reads off the pixels after every frame
// (Look). Without text mode the encoder refines whole tiles, and a tile has
// its plan itself (TileState: owed, refine, polish), one more picture because
// its video area closed (LeaveArea), or the parts of a picture the encoder
// dropped (Carry).
//
// The rule for every state: never better than what the viewer shows. A
// tile or pixel marked worse than it is costs a re-send; one marked better
// stays as it is for good, as nothing would look at it again.

#include <algorithm>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "rdacore/geometry.h"
#include "tile/motion.h"
#include "tile/tile_diff.h"
#include "tile/video_region.h"

namespace rdacore::session {

// How the viewer has a tile, against the host's pixels.
inline constexpr uint8_t kRough = 0;    // first-pass video, or copied from it: to be sent again
inline constexpr uint8_t kRefined = 1;  // video that had its refinement: finished
inline constexpr uint8_t kExact = 2;    // lossless (or a copy of that)

// How the viewer has a pixel, from best to worst: a rect is as good as its
// worst pixel (WorstPixel). Final:
inline constexpr uint8_t kPxExact = 0;     // lossless, or a copy of that
inline constexpr uint8_t kPxPolished = 1;  // video that is finished (polished, or text mode's picture
                                           // measured close to the screen)
// Text mode: video measured far from the screen (HostOptions::
// text_video_min_db) that nothing more is planned for: retakes brought it no
// closer (or cannot be made). Poor, and it says so: it is not finished. (Up
// to 3.6.4 it counted as finished, after one retake that gained less than
// 1 dB: cells of a photo stayed at 16 dB with nothing to tell them from
// video that was close to the screen.)
inline constexpr uint8_t kPxLimit = 2;
// Not final, all but kPxVideo in text mode only:
// Video measured far from the screen, taken again from a later picture once
// the screen is nearly still (the retake plan). Until 3.5 it counted as
// finished whatever the picture was like, and a starved picture's blocks
// stayed.
inline constexpr uint8_t kPxPoor = 3;
// Video that was looked at and is no text, in the picture this frame makes:
// measured as soon as that is made, and then one of the three above.
inline constexpr uint8_t kPxTaken = 4;
// The quick pass's few colours: sent exactly on its turn.
inline constexpr uint8_t kPxCoarse = 5;
// Any other video, which may be text (it went as video in motion, for want of
// budget, or in a tile that kept changing): looked at by cells on its turn.
// Without text mode: any video that is not polished.
inline constexpr uint8_t kPxVideo = 6;
// A keyframe's plain colour where text is to come: sent on its turn, before
// anything has to rest.
inline constexpr uint8_t kPxBlank = 7;
// With one of the above (not kPxExact, not kPxCoarse): the picture that was to
// bring it was dropped, and the viewer shows older content there. The next
// picture brings it, unless its own turn comes first.
inline constexpr uint8_t kPxOld = 0x80;

// The cells video is measured and taken again by (16 x 16, as text mode
// decides tiles that do not fit a palette).
inline constexpr int32_t kCellSize = 16;

// TileState::polish: content that changed since it was last polished.
inline constexpr uint8_t kUnpolished = 255;

// Frames a tile stands still before work that waits for that is due (it
// may still be changing until then).
inline constexpr uint64_t kRefreshDelay = 6;

// Text mode: a tile that changes again less than this after its last change
// is moving (a scroll, a dragged window, a film; see TileState::moving), and
// one that moved has rested once it stood for this long. By time: frames
// come only when the screen changes, so a line a second in a terminal has
// every frame follow the one before. 100 ms is the Host's idle re-submit, so
// what a scroll leaves owed goes out with the first frame after it; on a
// real scroll at 8 Mbps 50 ms sent 2% more (pauses inside the scroll count
// as stops), 200 and 300 ms the same within 0.2%, 100 ms later.
inline constexpr uint64_t kMotionRestUs = 100'000;

struct TileState {
  // --- What the viewer shows. ---
  uint8_t quality = kRough;
  // Text mode: some of it shows older content (kPxOld), or a keyframe's plain
  // colour (kPxBlank). Such a tile is not what the host had in the previous
  // frame: it is not stored in the tile cache.
  bool old = false, blank = false;
  // Progressive keyframe: sent losslessly while its text is still in the
  // encoder's picture (flattened in one go at the end).
  bool unflattened = false;
  // Part of a video area that is open: the area's own stream shows it, and
  // nothing else is sent for it until the area closes (LeaveArea).
  bool in_area = false;

  // Text mode: its last change was part of motion (HostSession::
  // ClassifyChanges): it went to the encoder whatever it holds, and a cell of
  // it has its turn once that has stood for kMotionRestUs (DueCells).
  bool moving = false;
  // Text mode: it kept changing by itself, or came with a keyframe, and went
  // to the encoder without a look at its cells: its cells have their turn once
  // all of it has stood for kRefreshDelay frames. (Each by itself: a candidate
  // window's words came sharp sooner, and typing cost 3.5% more.)
  bool restless = false;

  // --- Its plan. ---
  // To be sent again: losslessly where a palette takes it, else as video
  // (the owed queue: a progressive keyframe's tiles, text that went as video
  // in motion or over the budget, rough tiles once the screen is still).
  bool owed = false;
  // Pictures the viewer still takes it from: the encoder refines static
  // content over a few pictures (HostOptions::refine_frames).
  uint8_t refine = 0;
  // Still-screen polish: 0 = nothing owed (lossless, polished, or not in the
  // encoder's picture); kUnpolished = changed since it was last polished;
  // otherwise the still pictures it is yet to be taken from.
  uint8_t polish = kUnpolished;
  // Palette content that went as video because it kept changing ends up
  // refined and polished by the encoder, never rough: such a tile is looked
  // at once it stands still and owed losslessly if a palette takes it. born
  // + 1 of the content that was looked at (0 = none), so each is tried once.
  uint64_t palette_checked = 0;

  // --- Its content. ---
  uint64_t born = 0;    // the frame number when its content appeared
  uint64_t born_us = 0;  // ... and its capture time
  uint64_t hot_us = 0;  // capture time it last changed as a hot tile (0 = not hot)
  // The tile cache slot that last stored what was here, and the content it
  // stored: when a dragged window uncovers part of the tile, the uncovered
  // pixels usually equal it and can be painted from the slot.
  int64_t slot = -1;
  uint64_t slot_hash = 0;
};

// Text mode: 16 x 16 pixels of the screen (kCellSize). It stays where it is
// when the picture moves.
struct Cell {
  uint64_t since_us = 0;     // capture time what it shows last became something else
  uint8_t state = kPxVideo;  // its worst pixel, kPxOld aside (as of the last Look)
  bool old = false;          // some pixel of it is kPxOld
  uint8_t retakes = 0;       // how often its video was taken again since it changed
  uint8_t measured = 0;      // what it measured when it was last taken from a picture (PSNR in quarters of a dB,
                             // see MeasuredAs; 0 = not measured since it changed)
};

class TileLedger {
 public:
  // A screen of `cols` x `rows` tiles and `width` x `height` pixels: every
  // tile rough with nothing planned, every pixel video.
  void Resize(int32_t width, int32_t height, int32_t cols, int32_t rows);
  size_t size() const { return tiles_.size(); }
  int32_t cols() const { return cols_; }

  TileState& operator[](size_t idx) { return tiles_[idx]; }
  const TileState& operator[](size_t idx) const { return tiles_[idx]; }

  // --- Transitions of the whole screen. ---

  // A keyframe codes every tile again: nothing is owed, old, blank, poor or
  // unflattened any more, no video area is open or has just closed, and no
  // part of a dropped picture is waited for.
  void StartKeyframe();
  // The encoder failed: the viewer will get a keyframe, and until then
  // nothing it shows may count as more than rough.
  void ForgetAll();

  // --- Transitions of a tile. ---

  // Into the owed queue (no-op if it is there).
  void Owe(size_t idx);
  // Out of it: coded now, or no longer worth it (became part of a video area).
  void Settle(size_t idx);
  // The pictures the viewer takes the tile from (0 = none). Coded as video
  // again, its still-screen polish is owed afresh.
  void SetRefine(size_t idx, uint8_t pictures);
  // The viewer took the tile from one more picture of its refinement: true
  // when that was the last one (the encoder has had its chance to sharpen
  // it).
  bool Refined(size_t idx);
  // The video areas that are open now (TileState::in_area).
  void SetAreas(std::span<const tile::VideoRegion> areas);
  // Content arrived in a video area: the area's stream shows it.
  void EnterArea(size_t idx, uint64_t frame_no, uint64_t now_us);
  // An area closed: its tiles get one more picture, a sharp one, with the
  // next frame, which asks for them (TakeLeftAreas, in the order they came).
  void LeaveArea(const Rect& area);
  std::vector<size_t> TakeLeftAreas() { return std::exchange(left_areas_, {}); }
  // The encoder dropped the picture the viewer was to take `part` from: the
  // next one brings it.
  void Carry(const tile::TileChange& part) { carried_.push_back(part); }
  const std::vector<tile::TileChange>& carried() const { return carried_; }
  std::vector<tile::TileChange> TakeCarried() { return std::exchange(carried_, {}); }

  // --- Plans. ---

  // Work that is due by the tile's own state (the caller adds what depends
  // on the rest of the frame: video areas, tiles that change now):
  // Rough and static: to be sent again (HostOptions::refresh).
  bool DueRefresh(size_t idx, uint64_t frame_no) const {
    const TileState& t = tiles_[idx];
    return t.quality == kRough && t.refine == 0 && frame_no - t.born >= kRefreshDelay;
  }
  // ... and not owed yet: into the owed queue.
  bool DueOwing(size_t idx, uint64_t frame_no) const {
    return DueRefresh(idx, frame_no) && !tiles_[idx].owed && !tiles_[idx].in_area;
  }
  // Finished video that may be palette content (see palette_checked).
  bool DuePaletteCheck(size_t idx, uint64_t frame_no) const {
    const TileState& t = tiles_[idx];
    return t.quality == kRefined && t.refine == 0 && !t.owed && !t.old && !t.in_area &&
           frame_no - t.born >= kRefreshDelay && t.palette_checked != t.born + 1;
  }

  // The tile's content has stood for kMotionRestUs by `now_us` (capture
  // times, as born_us).
  bool Rested(size_t idx, uint64_t now_us) const {
    return now_us - std::min(now_us, tiles_[idx].born_us) >= kMotionRestUs;
  }
  // Text mode: the cells of tile `idx` that wait for a turn of their own (bit
  // 4 * row + column of the tile's cells), and those of them whose turn may
  // come: at once, unless the tile moved or kept changing, and then once the
  // cell has rested. Sent while it moves, text is paid for and replaced a
  // frame later: on a real scroll at 8 Mbps a third of the lossless bytes were
  // turns of tiles that were still scrolling. Asked of the cell, not of the
  // tile: up to 3.9 text that had come to rest stayed at the quality of motion
  // for as long as anything else went on changing in its tile.
  uint16_t OwedCells(size_t idx) const;
  uint16_t DueCells(size_t idx, uint64_t frame_no, uint64_t now_us) const;

  // Whether some tile is still to be polished (areas have encoders of their
  // own), as of LookForPolish(). `on`: there is a polish at all.
  void LookForPolish(bool on);
  bool polish_owed() const { return polish_owed_; }

  // Whether anything is still to be done for some tile, whatever it is: it is
  // what a source must go on sending frames for (HostSession::work_pending;
  // poor video apart, see poor_tiles, as it waits for the encoder). True for
  // as long as something is in one of the states that are not final.
  bool WorkPlanned() const {
    return owed_count_ > 0 || old_tiles_ > 0 || refining_ > 0 || polish_owed_ || areas_open_ || !left_areas_.empty() ||
           !carried_.empty();
  }
  size_t owed_count() const { return owed_count_; }
  size_t refining() const { return refining_; }
  size_t old_tiles() const { return old_tiles_; }
  size_t blank_tiles() const { return blank_tiles_; }
  size_t poor_tiles() const { return poor_tiles_; }
  // Owed tiles go out round the screen from here, so that each gets its
  // turn.
  size_t cursor = 0;

  // --- Cells (text mode). ---

  // Reads every cell's state off its pixels, and every tile's off its cells:
  // as good as its worst cell, owed while some cell waits for its turn, old
  // while some waits for the next picture. After every frame.
  void Look();
  // The cell holding pixel (x, y).
  Cell& cell(int32_t x, int32_t y) { return cells_[static_cast<size_t>(y / kCellSize) * cell_cols_ + x / kCellSize]; }
  const Cell& cell(int32_t x, int32_t y) const {
    return cells_[static_cast<size_t>(y / kCellSize) * cell_cols_ + x / kCellSize];
  }
  // The screen changed in `cells` of tile `idx` (bits as in OwedCells).
  void Touch(size_t idx, uint16_t cells, uint64_t now_us);
  // New content was coded in `r`: its cells' retakes count from 0 again.
  void NewContent(const Rect& r);
  static uint8_t MeasuredAs(double db) { return static_cast<uint8_t>(std::clamp(db * 4.0, 1.0, 255.0)); }

  // --- Pixels. ---

  void SetPixels(const Rect& r, uint8_t q);
  // A row of the pixels' qualities (width bytes), for measuring.
  uint8_t* PixelRow(int32_t y) { return px_.data() + static_cast<size_t>(y) * width_; }
  const uint8_t* PixelRow(int32_t y) const { return px_.data() + static_cast<size_t>(y) * width_; }
  // The viewer takes `r` from the picture that was made: exact pixels become
  // kPxVideo, and nothing in it is old any more.
  void TakenFromVideo(const Rect& r);
  // The picture that was to bring the video in `r` was dropped. (What went out
  // losslessly with the frame is there.)
  void MarkOld(const Rect& r);
  // Finished video in `r` turned out to be worth another look (kPxVideo).
  void LookAgain(const Rect& r);
  // The pixels of `r` of quality `from` become `to`.
  void Replace(const Rect& r, uint8_t from, uint8_t to);
  // Whether some pixel of `r` is of quality `q`.
  bool Has(const Rect& r, uint8_t q) const;
  // The pixels of `r` of quality `from` or worse, as rects.
  std::vector<Rect> Worse(const Rect& r, uint8_t from) const;
  uint8_t WorstPixel(const Rect& r) const;
  // The pixels' quality goes where the pixels go.
  void ApplyMoves(std::span<const tile::Move> moves, uint64_t now_us);
  // The qualities of `r` (inside `tile`), as a kTileSize x kTileSize block
  // `out` keeps for a cache slot, and back.
  void SavePixels(const Rect& tile, uint8_t* out) const;
  void RestorePixels(const Rect& tile, const Rect& r, const uint8_t* saved);

  // The tiles `r` covers (tile aligned, as video areas are).
  std::vector<size_t> TilesOf(const Rect& r) const;

 private:
  // Calls `visit(bit, cell)` for the cells of tile `idx` (fewer than sixteen
  // at the screen's right and bottom edge).
  template <class Cells, class F>
  void VisitCells(Cells& cells, size_t idx, F&& visit) const {
    const auto x0 = static_cast<int32_t>(idx % cols_) * kTileSize, y0 = static_cast<int32_t>(idx / cols_) * kTileSize;
    for (int k = 0; k < 16; ++k) {
      const int32_t x = x0 + k % 4 * kCellSize, y = y0 + k / 4 * kCellSize;
      if (x < width_ && y < height_) visit(k, cells[static_cast<size_t>(y / kCellSize) * cell_cols_ + x / kCellSize]);
    }
  }

  int32_t width_ = 0, height_ = 0, cols_ = 0, cell_cols_ = 0;
  std::vector<TileState> tiles_;
  std::vector<Cell> cells_;
  size_t old_tiles_ = 0, blank_tiles_ = 0, poor_tiles_ = 0;
  bool polish_owed_ = false, areas_open_ = false;
  std::vector<size_t> left_areas_;
  std::vector<tile::TileChange> carried_;
  size_t owed_count_ = 0;
  size_t refining_ = 0;
  std::vector<uint8_t> px_;  // width_ * height_
  std::vector<uint8_t> px_scratch_;
  std::vector<uint8_t> row_;  // Look: a row of cells, folded into one row of pixels
};

}  // namespace rdacore::session
