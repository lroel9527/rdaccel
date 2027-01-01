#pragma once

// Host side of a connection: every captured frame goes through tile change
// detection; frames with no changed tile are skipped entirely. Changed tiles
// with few colours (text, UI) go to the lossless layer; the rest are encoded
// as one video picture (HEVC) and sent with the list of regions the viewer
// should take from it.
//
// Before that, when many tiles change, they are checked for scrolling or
// window moves (tile/motion.h); moved tiles become copy commands. Tiles whose
// new content the viewer has kept in its tile cache (tile/tile_cache.h) are
// painted from there.
//
// The video encoder always sees a full frame, but lossless tiles are replaced
// by their dominant colour in that frame. Typing therefore costs the video
// encoder nothing (often no video frame at all), and the encoder never spends
// bits on text it would blur anyway.
//
// Areas that behave like video (tile/video_region.h) get their own video
// stream, cropped to the area, with its own bitrate and quality floor.
// Their tiles skip the classification above entirely; the full-screen encoder
// keeps seeing the area as it was when the area opened (so it spends nothing
// there), and when the area goes quiet its tiles are sent once more through
// the normal path, so a paused video ends up sharp.
//
// What the viewer shows of every tile and pixel, and the work each tile
// still has coming, is the TileLedger's (session/tile_ledger.h); the picture
// the encoder is fed is the EncoderPicture's (session/encoder_picture.h).
// OnFrame takes each frame through a fixed series of stages (see there).

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "capture/capturer.h"
#include "rdacore/host.h"
#include "codec/lossless.h"
#include "codec/video_codec.h"
#include "proto/messages.h"
#include "session/encoder_picture.h"
#include "session/lossless_bucket.h"
#include "session/picture_mirror.h"
#include "session/picture_rate.h"
#include "session/slot_book.h"
#include "session/steady_hold.h"
#include "session/tile_ledger.h"
#include "tile/motion.h"
#include "tile/tile_cache.h"
#include "tile/tile_diff.h"
#include "tile/video_region.h"
#include "transport/transport.h"

namespace rdacore::session {

using HostStats = rdacore::HostStats;

// What one frame did: why its rects went to the video encoder, what the
// encoder's picture was coded for and how large it came out. See
// HostOptions::trace.
struct FrameTrace {
  uint64_t frame_no = 0;
  bool key = false;      // a keyframe
  bool still = false;    // coded with the still-screen QP floor
  bool sharpen = false;  // the picture that ends a progressive keyframe
  size_t picture_bytes = 0;  // the full-screen encoder's picture; 0 = none
  int video_rects = 0;       // rects of new content the viewer takes from the picture
  // ... of which, by why they are not lossless:
  int video_colours = 0;         // too many colours for a palette
  int video_hot = 0;             // few enough for a palette, too many for content that changes every frame
  int video_budget = 0;          // a palette, but the lossless budget of the frame was spent
  int video_keyframe_first = 0;  // a palette, sent as video first with a progressive keyframe
  int video_motion = 0;          // text mode: part of motion, too many colours for a hot rect
  int refine_tiles = 0;  // tiles taken again from the picture: ordinary refinement
  int polish_tiles = 0;  // ... the still-screen polish
  int retake_rects = 0;  // ... text mode: cells of poor video taken again (HostOptions::text_video_min_db)
  int poor_cells = 0;    // cells of video this picture left poor (text mode, measured)
  int retaken_close = 0;  // cells a retake brought close enough: finished
  int retaken_left = 0;   // cells left as they are after a retake: no closer, or retaken often enough
  int lossless_rects = 0;
  int hot = 0;          // tiles that also changed in the frame before
  int hot_unmoved = 0;  // ... of which no move accounts for (text mode)
  int moved = 0;        // copy commands
  bool mass_motion = false;  // text mode treated the frame as motion
};

struct HostOptions {
  bool lossless = true;
  int lossless_max_colors = 256;
  int lossless_max_colors_hot = 4;  // see HostConfig
  bool detect_moves = true;
  // After a tile was video coded, the viewer keeps taking it from the next
  // this many video frames, so it gets the encoder's refinements of static
  // content (the low-latency encoder starts coarse and sharpens over a few
  // frames). Encoding continues while tiles are refining. 0 disables.
  int refine_frames = 8;
  // Once the screen is nearly still, tiles left at video quality (icons,
  // photos, gradients: whatever has too many colours for the lossless layer)
  // are taken from this many more pictures, coded with the QP floor lowered
  // to `still_min_qp`. The floor that suits a moving picture leaves a still
  // one visibly soft, and the encoder needs about a second to use a finer
  // one: on a 2816 x 1762 desktop 8 pictures at the usual floor left 64 of
  // 1232 tiles more than 30 levels off, 60 pictures at 12 none. Nothing is
  // spent while the picture moves. 0 frames (or 0 QP, or refine_frames 0:
  // no refinement at all) disables.
  int still_refine_frames = 60;
  int still_min_qp = 12;
  bool tile_cache = true;
  // Re-send tiles left at first-pass video quality once they are static
  // (typically content that scrolled in or was dragged).
  bool refresh = false;
  // Progressive keyframes: a keyframe (the first picture, or a refresh the
  // viewer asked for) goes out as video only, which is several times smaller
  // than the lossless tiles and shows up quickly on a slow link. The tiles
  // that qualify for the lossless layer then follow over the next frames,
  // within about half the bitrate budget.
  bool progressive = true;

  // Text mode: as little traffic as possible with sharp text, whether the
  // link is metered or slow.
  //   * Tiles are reduced to `text_colors` of their own colours before the
  //     lossless layer (codec::ExtractReducedPalette; more where that many
  //     would show): edges stay where they are, the shades of anti-aliasing
  //     merge. Text on a soft gradient or a translucent panel (more than
  //     lossless_max_colors colours) qualifies too, where it would otherwise
  //     be video coded and blurred.
  //   * Text that stands still, or changes in a few tiles (typing), goes
  //     out exactly and at once: a keyframe carries the whole screen's text
  //     if half a second of the bitrate covers it.
  //   * Motion (many tiles changing frame after frame: a scroll that
  //     re-renders, a zoom to full screen, a film) goes through the video
  //     encoder as a whole, as without text mode, and what is text is sent
  //     again exactly once it stops. So does text beyond the lossless
  //     budget. Tiles wait with nothing but a plain colour only with a
  //     keyframe on a slow path.
  //   * Video (motion, photos, video areas) is coded as without text mode,
  //     at the same bitrate, but it is not refined or polished afterwards:
  //     what is not text gets the one picture, unless that came out poor
  //     (text_video_min_db). On a real desktop refinement and polish were 59%
  //     of the traffic while typing and 61% of an idle screen's.
  // See SetTextMode() to switch while streaming.
  bool text_mode = false;
  int text_colors = 16;
  // Text mode decides by 16 x 16 cells where a tile as a whole has too many
  // colours for a palette (text beside a window's shadow, an icon, a
  // translucent bar: a fifth of the text cells of a desktop sat in such
  // tiles and stayed at video quality). A cell of text (tile/text_cell.h)
  // goes out losslessly, in reduced colours where that stays faithful and
  // as it is otherwise; any other cell that fits a palette of up to
  // `split_cells` colours does too; the rest of the tile goes to the
  // encoder. 0 = off: the whole tile goes to the encoder.
  int split_cells = 16;
  // ... also tiles that changed in the frame before (typing next to a
  // picture, a caret). Off: those go to the encoder as before and are split
  // once they stop changing (splitting them at once cost a tenth more
  // traffic with a candidate window open, for text that changes again).
  bool split_hot = false;
  // Text mode: of a tile that changes in a few cells (typing, a caret, a
  // label that shimmers), or is owed for a few, only those are sent, where
  // the viewer has the rest for good. Off: the whole tile, as up to 3.6.5.
  bool missing_cells = true;
  // Text mode closes a video area this long after it stopped changing as an
  // area (without text mode: region_params.linger_us, 250 ms): after a
  // full-screen transition, or when a film is paused, the text in the area
  // stays at the area's quality until it closes and is coded again. With
  // the Host re-submitting a still screen every 100 ms the area closes on
  // the first re-submit instead of the third, and its text is sharp about
  // 200 ms after the motion instead of 450. 0 = as without text mode.
  int64_t text_linger_us = 100'000;
  // Text mode: the video the viewer takes from a picture counts as finished
  // only where it is close to the screen. Every full-screen picture is
  // decoded here as the viewer will decode it (session/picture_mirror.h),
  // and each 16 x 16 cell of video the viewer took from it is measured
  // against the screen (PSNR over the cell's video pixels). At
  // text_video_min_db or more it is finished; below, it is poor and is taken
  // again from a later picture, once the screen is nearly still and the
  // encoder has made no picture for half a second (it refines what it coded
  // coarsely only when its rate control is not paying for a busy picture).
  // A retake that changes nothing ends it: the encoder does no better there
  // (colour at half resolution along a sharp colour edge), and the cell
  // stays poor, not finished (kPxLimit). At most text_video_retakes since
  // the cell's tile changed (3 up to 3.6.4, when a retake also had to gain
  // 1 dB: after a busy scroll the encoder brings a photo closer a little
  // with each of five or six retakes). Until 3.5 the one
  // picture was finished whatever it was like: a picture coded while most
  // of the screen changed at once (an app switch, leaving full screen) at a
  // modest bitrate gave a hundred rects a kilobyte or two between them, and
  // the menu bar, the dock and icons stayed in blocks of plain colour beside
  // sharp text until they changed. No factory, or 0 dB: as before.
  using DecoderFactory = std::function<std::unique_ptr<codec::IHevcDecoder>()>;
  DecoderFactory mirror_decoder_factory = nullptr;
  int text_video_min_db = 30;
  int text_video_retakes = 8;
  // Text mode: the video encoders' bitrate, whatever the bandwidth (a lower
  // estimate still caps it). The lossless layer keeps bitrate_bps: text goes
  // out as fast as before. Data saver is for saving traffic: following the
  // estimate, a faster link only spent more on the same screen (a real
  // scroll took 2.3 MB at 0.3 Mbps, 6.3 MB at 8 Mbps), coding moving
  // pictures finer than anyone reads them. A still screen still comes out
  // sharp: the encoder refines it once it rests. 1 Mbps (3.6.1): on 7 clips
  // the menu bar, address bar and Dock are as sharp as at 8 Mbps once
  // still, and the traffic the same on both links. 500 kbps (3.6.0) was too
  // little for a scroll at 60 fps: the encoder dropped 860 of a real
  // scroll's 1040 pictures (288 at 1 Mbps) and black text had colour
  // fringes (2.1% of its strokes mid-scroll, 1.1% at 1 Mbps, 0.4% following
  // 8 Mbps). A QP floor instead (44, 51) blurred text that goes as video (on
  // colour or translucent backgrounds) even when still. 0: follow the
  // estimate (up to 3.5.2).
  // For a picture of up to 1408 x 880 pixels, where all of that was measured.
  // A larger one gets more, by the power 0.75 of its pixels (2.83 Mbps at
  // 2816 x 1760), but at most half the bandwidth where that is more than
  // this. Up to 3.11.0 a Retina desktop had the 1 Mbps as well, a quarter of
  // the bits for every pixel: of a fast scroll the encoder dropped 34 to 118
  // pictures, and blocks of an earlier scroll position stood in the page
  // (4 Mbps; the same scroll at 1x: none). In proportion to the pixels
  // (4 Mbps) it is no better on a good link and costs up to 8% more.
  // A video area's encoder goes by the area's own pixels, so it gets this at
  // least. Up to 3.6.2 it got its share by size, a quarter at least: 250 kbps
  // for the area a real scroll opens over a translucent toolbar and the top
  // rows of the page under it (see RegionBitrate).
  int64_t text_video_bps = 1'000'000;
  // Text mode: the video encoders are told how many pictures a second really
  // come (those of the last second), this many at least. VideoToolbox shares
  // the bitrate out over the rate it is told. Up to 3.10.0 that was always
  // `fps`, while a desktop has a few pictures a second: a keyframe or a new
  // page had then spent the budget of many pictures, and the encoder dropped
  // the next ones, however long it took them to come. On 15 clips at 1 Mbps
  // it dropped 329 pictures, now 46 (all in one fast scroll); the cells more
  // than 20 dB from the screen are 24% fewer (switching windows 40%, a
  // translucent panel 78%), for 2% more traffic. With no lower limit a window
  // switch costs 32% more traffic instead of 6%: at one picture a second each
  // may have a whole second's bits. Normal mode keeps `fps`: with enough
  // bandwidth nothing is dropped there, and this would only cost (12% on
  // switching windows at 8 Mbps). 0: always `fps`.
  int text_min_fps = 15;
  // Text mode: the rows a scroll uncovers (horizontal strips, and crumbs up
  // to 16 pixels high, that a move leaves to code in a moving tile) go out
  // losslessly at this many colours, the quick pass, and are sent exactly
  // once the tile has rested. Tall narrow strips (beside a dragged window)
  // are new in every frame and stay video. As video,
  // at text_video_bps, the encoder took most of such a strip from what its
  // last picture had there, the same page a few rows off: blocks of an
  // earlier scroll position stayed put while the page moved, and text came
  // out smeared along the scroll. 0: video, as in 3.6.0 and 3.6.1.
  int text_motion_coarse = 4;
  // Text mode: a small thing that changes all the time (a spinner, a label
  // that shimmers) is shown at most this many times a second (see
  // session/steady_hold.h). 0 = with every frame, as up to 3.6.5.
  int text_steady_fps = 8;
  // Text mode's tiles (2..16 colours) go through the context model
  // (codec/context_tiles.h), about half the bytes of deflate on text. Only
  // for a viewer that decodes it (proto::kCapContextTiles); see
  // SetContextTiles().
  bool context_tiles = false;
  // ... and also its tiles of 17..64 colours (proto::kCapContextTiles64).
  bool context_tiles_64 = false;

  // Video region streams. Off unless an encoder factory is given.
  using EncoderFactory = std::function<std::unique_ptr<codec::IHevcEncoder>(
      const codec::EncoderConfig&, std::string* error)>;
  EncoderFactory region_encoder_factory = nullptr;
  int32_t fps = 60;
  int64_t bitrate_bps = 8'000'000;          // the whole session's budget
  int32_t region_min_qp = 27;               // quality floor inside video areas
  int64_t region_bitrate_bps = 0;           // 0 = a share of bitrate_bps by area
  tile::VideoRegionParams region_params = {};
  // Called once for every frame that is not skipped, with what the frame
  // did (see FrameTrace). For tools that account for the traffic
  // (rdaccel_clip); costs one more palette search for each rect that goes
  // to the encoder.
  std::function<void(const FrameTrace&)> trace = nullptr;
  // Install the transport's receive callback (input, keyframe requests).
  // Host turns this off: its Link receives and calls in.
  bool own_receiver = true;
  // Send the Hello on the video channel instead of control: after a
  // resolution change it must arrive in order with the frames.
  bool hello_on_video = false;
  // Frame ids continue across sessions of one host.
  uint64_t first_frame_id = 1;
};

class HostSession {
 public:
  using InputFn = std::function<void(const proto::InputEvent&)>;

  HostSession(transport::ITransport* transport, std::unique_ptr<codec::IHevcEncoder> encoder,
              int32_t width, int32_t height, HostOptions options = {});

  // Called with input events from the viewer (on the transport thread).
  void SetInputHandler(InputFn fn);

  // Feed captured frames here (typically the capturer's callback). Returns
  // false if the encoder failed on this frame; `error` explains.
  bool OnFrame(const capture::CapturedFrame& frame, std::string* error = nullptr);

  // Changes the video bitrate budget (adaptive bitrate): the full-screen
  // encoder gets `bps`, each video area its share of it.
  void SetBitrate(int64_t bps);

  // Turns text mode (HostOptions::text_mode) on or off between frames. Off
  // makes the next frame a keyframe: the reduced colours are replaced by the
  // exact ones. Not thread-safe against OnFrame.
  void SetTextMode(bool on);
  bool text_mode() const { return options_.text_mode; }
  // Whether the viewer decodes context tiles (HostOptions::context_tiles).
  // May change between any two frames.
  void SetContextTiles(bool on, bool up_to_64 = false) {
    options_.context_tiles = on;
    options_.context_tiles_64 = on && up_to_64;
  }

  // The viewer's user is scrolling or dragging something: nothing on the
  // screen is held back as decoration (HostOptions::text_steady_fps), as it
  // may be what is being moved. Not thread-safe against OnFrame.
  void SetHandsOn(bool on) { hands_on_ = on; }

  // Makes the next encoded frame a keyframe.
  void RequestKeyframe() { force_keyframe_ = true; }
  // Sends the stream's Hello again (thread-safe), for a viewer that
  // connected after the stream started.
  void SendHello();
  bool keyframe_pending() const { return force_keyframe_; }
  // Pictures the full-screen encoder has failed to make since the last one it
  // made (one it chose to drop is no failure). It is the owner's to replace:
  // with a new session, as for another size. Not thread-safe against OnFrame.
  int encoder_failures() const { return encoder_failures_; }
  // Something is still owed to the viewer that needs no new picture: a
  // keyframe, video tiles of a picture the encoder dropped, tiles waiting to
  // be sent losslessly or still refining, poor video to be taken again, a
  // video area that is open (it closes, and its picture is sharpened, only
  // on a frame), what is held back because it keeps changing (it may have
  // stopped). A source that
  // stops delivering frames while the screen is static (ScreenCaptureKit)
  // would leave them at video quality, or older, until the next change (a
  // paused video stayed at the area's quality); the Host re-submits the last
  // frame instead. Not thread-safe against OnFrame.
  bool work_pending() const { return WorkOwed() || ledger_.poor_tiles() > 0; }
  // ... that is due by `now_us` (a capture time, as the frames'): poor video
  // is taken again only once the encoder has rested (kRetakeRestUs), and a
  // frame sent sooner would do nothing for it (counted as a frame, it also
  // made what changed after a pause look like new content rather than a
  // scroll resuming). For a source's idle loop.
  bool work_pending(uint64_t now_us) const {
    return WorkOwed() ||
           (ledger_.poor_tiles() > 0 && now_us - std::min(now_us, last_picture_us_) >= kRetakeRestUs);
  }

  // How the viewer has `r` as of the last frame: 0 = all of it from the
  // lossless layer (or a copy of that), 1 = some of it finished video (it
  // had its still-screen polish, or text mode measured it close to the
  // screen), 2 = some of it other video (poor video, to be taken again or
  // left as it is, included). For tools that measure (rdaccel_clip). Not thread-safe
  // against OnFrame.
  int ShownQuality(const Rect& r) const {
    return ledger_.size() == 0 ? 2 : std::min<int>(ledger_.WorstPixel(r), 2);
  }

  // The host's account of the cell `r` lies in (inside one tile), for tools
  // that measure whether anything is still coming for what the viewer shows
  // there (rdaccel_clip eval --rest=1). Not thread-safe against OnFrame.
  struct CellAccount {
    uint8_t worst = kPxVideo;  // the worst pixel of `r` (kPxExact .. kPxBlank)
    bool old = false;          // a dropped picture was to bring some of it: the next one does (kPxOld)
    bool owed = false;         // it waits for a turn of its own (without text mode: its tile does)
    bool moving = false;       // ... which comes once it has rested (TileState::moving)
    bool rough = false;        // its tile is rough
    bool in_area = false;      // its tile is part of a video area
    uint8_t retakes = 0;       // how often the cell's video was taken again
    uint8_t measured = 0;      // what it last measured (quarters of a dB, 0 = not measured)
    uint64_t born_us = 0;      // when what it shows last changed (without text mode: its tile)
  };
  CellAccount AccountOf(const Rect& r) const {
    CellAccount a;
    if (ledger_.size() == 0) return a;
    const size_t idx = static_cast<size_t>(r.y / kTileSize) * differ_.cols() + r.x / kTileSize;
    const TileState& t = ledger_[idx];
    const Cell& c = ledger_.cell(r.x, r.y);
    const bool text = options_.text_mode;
    a.worst = text ? c.state : ledger_.WorstPixel(r);
    a.old = c.old;
    for (const auto& part : ledger_.carried()) a.old |= TileIndex(part) == idx;
    a.owed = text ? c.state >= kPxCoarse && !t.in_area : t.owed;
    a.moving = t.moving;
    a.rough = t.quality == kRough;
    a.in_area = t.in_area;
    a.retakes = c.retakes;
    a.measured = c.measured;
    a.born_us = text ? c.since_us : t.born_us;
    return a;
  }

  // The screen as of the last frame passed to OnFrame (BGRA, rows of
  // width * 4 bytes), e.g. to encode a requested keyframe when no new frame
  // comes. Not thread-safe against OnFrame.
  std::vector<uint8_t> last_frame() const {
    std::vector<uint8_t> px = prev_;
    steady_.Restore(px);  // (the session was given what is held back as it was before)
    return px;
  }
  int32_t width() const { return width_; }
  int32_t height() const { return height_; }

  HostStats stats() const;
  // Continues the counters of an earlier session (resolution change).
  void AdoptStats(const HostStats& s);
  uint64_t next_frame_id() const { return next_frame_id_; }  // under the frame path

 private:
  // What one frame works with on its way through OnFrame's stages (defined
  // in host_session.cpp).
  struct Frame;

  // The frame with what keeps changing held back (text mode).
  const capture::CapturedFrame& HoldSteady(const capture::CapturedFrame& in);
  // OnFrame's stages, in order (see OnFrame).
  void BeginFrame(Frame& f);
  void TrackAreas(Frame& f);
  void FillLosslessBucket(Frame& f);
  void PlanOwedWork(Frame& f);
  void PlanPolish(Frame& f);
  void PlanRetakes(Frame& f);
  bool NothingToDo(const Frame& f) const;
  void StoreLeavingTiles(Frame& f);
  void ClassifyChanges(Frame& f);
  void DetectMotion(Frame& f);
  void KeepMovesOutOfAreas(Frame& f);
  void FindScrolledBox(Frame& f);
  void CodeTiles(Frame& f);
  void AssemblePicture(Frame& f);
  bool EncodePicture(Frame& f, std::string* error, bool* done);
  void SendFrame(Frame& f);
  void MeasureVideo(Frame& f);
  // PlanRetakes and MeasureVideo, cell by cell.
  bool PlanRetakesOfTile(Frame& f, size_t idx, bool& given_up);
  std::vector<uint8_t> MarkTaken(const Frame& f);
  void JudgeCell(Frame& f, const ImageView& picture, const Rect& cell);

  // CodeTiles, for one changed (or owed) tile, by how it can be sent.
  void CodeChange(Frame& f, size_t i);
  void CodeMovedTile(Frame& f, size_t i);
  bool LoadFromCache(Frame& f, size_t i);
  bool CodeFromSlot(Frame& f, size_t i);
  void CodeCells(Frame& f, size_t i);
  bool CodeByCells(Frame& f, size_t i, const std::vector<Rect>& parts);
  void CodeWholeTile(Frame& f, size_t i);
  uint16_t ChangedCells(const Frame& f, const tile::TileChange& c) const;
  // Codes `r` (all or part of tile `c`) losslessly if it has few colours,
  // else through the video encoder (see the definition). CodeRect also keeps
  // the pixels' quality up to date with what `r` is now.
  enum : int { kCodedLossless = 0, kCodedVideo = 1, kDeferred = 2 };
  // `smooth_levels`, text mode: how far a smooth pixel may be off in reduced
  // colours (codec::ExtractReducedPalette); kAsIs: colours not reduced.
  static constexpr int kAsIs = 0;
  int CodeRectAs(Frame& f, const tile::TileChange& c, const Rect& r, bool is_hot, int smooth_levels);
  int CodeRect(Frame& f, const tile::TileChange& c, const Rect& r, bool is_hot, int smooth_levels = 1);
  bool InMotion(const Frame& f, size_t idx) const;
  // Paints the parts of `r` (inside tile `c`) that equal what the tile's
  // last stored slot holds from that slot; returns the parts still to code.
  std::vector<Rect> PaintFromSlot(Frame& f, const tile::TileChange& c, const Rect& r, double min_share, uint8_t& q);
  // AssemblePicture's parts.
  void ListCarriedTiles(Frame& f);
  void CoarsenVideoParts(Frame& f);
  void ContinueRefinement(Frame& f);
  void FinishVideoTiles(Frame& f);
  void SharpenAfterProgressive(Frame& f);
  void PolishStillScreen(Frame& f);

  // What work_pending reports besides poor video.
  bool WorkOwed() const { return force_keyframe_ || ledger_.WorkPlanned() || steady_.holding(); }
  void OnReceive(transport::Channel ch, std::span<const uint8_t> bytes);
  size_t TileIndex(const tile::TileChange& c) const { return static_cast<size_t>(c.row) * differ_.cols() + c.col; }
  Rect TileRect(size_t idx) const;
  // A copied rect is as good as the worst tile it was copied from.
  uint8_t QualityUnder(const Rect& r) const;
  // Encodes the video areas that need it into `out`; false = a region
  // encoder failed (the areas are then given back to the normal path, see
  // RestRegions).
  bool EncodeRegions(const capture::CapturedFrame& frame, const std::vector<bool>& dirty,
                     uint64_t frame_id, std::vector<uint8_t>& out, size_t& bytes, size_t& pictures,
                     uint64_t& us);
  void FinishRegions(const std::vector<uint8_t>& busy, const std::vector<uint8_t>& changed, uint64_t now_us);
  void RestRegions(const std::string& why, uint64_t now_us);
  int64_t VideoBitrate() const;
  int64_t TextVideoBitrate(int32_t width, int32_t height) const;
  // What an encoder is told before the picture captured at `now_us`.
  int ExpectedRate(PictureRate& pictures, uint64_t now_us) const;
  int64_t RegionBitrate(const Rect& r) const;
  void Send(transport::Channel ch, const proto::Message& m);

  transport::ITransport* transport_;
  std::unique_ptr<codec::IHevcEncoder> encoder_;
  PictureRate pictures_;  // that encoder_ was given
  int32_t width_, height_;
  HostOptions options_;
  tile::TileDiffer differ_;
  // What the viewer shows of every tile and pixel, and what each tile still
  // has coming (session/tile_ledger.h).
  TileLedger ledger_;
  // What the video encoder is fed (session/encoder_picture.h).
  EncoderPicture picture_;
  // Text mode: the pictures as the viewer decodes them (null: not measured).
  std::unique_ptr<PictureMirror> mirror_;
  std::vector<uint8_t> taken_;  // MeasureVideo: the pixels the viewer takes from the picture (reused)
  // Poor video is taken again only once the full-screen encoder has made no
  // picture for this long. Right after a busy picture its rate control is
  // still paying for it: taken again 0.2 s later, starved cells came out
  // as they were; after 0.5 s without pictures they gained 4.5 dB on average
  // (switching clip, 1 Mbps).
  static constexpr uint64_t kRetakeRestUs = 500'000;
  uint64_t last_picture_us_ = 0;  // capture time of the last full-screen picture
  int encoder_failures_ = 0;      // see encoder_failures()
  // Poor video taken again in one frame, at most this many tiles of it
  // (spreads the cost out, as kMaxRefreshPerFrame does).
  static constexpr size_t kMaxRetakeTilesPerFrame = 24;
  // ... and at most this many rects per tile: more make CoarsenVideoParts
  // take the rect around them, over cells the viewer has exactly.
  static constexpr size_t kMaxRetakeRectsPerTile = 4;
  codec::LosslessEncoder lossless_;
  // The previous frame as captured (updated tile by tile as tiles are
  // coded), for move detection and what the tile cache stores.
  std::vector<uint8_t> prev_;
  // Text mode: holds back what keeps changing (session/steady_hold.h).
  SteadyHold steady_;
  bool hands_on_ = false;
  // The viewer's tile cache (session/slot_book.h).
  SlotBook slots_;

  // Text mode: many tiles that change frame after frame are motion (a
  // scroll that re-renders its text, a window zooming to full screen, a
  // film), not typing. Motion goes through the video encoder as a whole,
  // as without text mode: every tile of it in the same picture, a little
  // soft, and what is text is sent again exactly once it stops. Deciding
  // tile by tile (this one sharp now, that one later, a third as video)
  // showed the screen cut into pieces of different ages for as long as it
  // moved. A few such tiles (typing, a caret, a clock) stay exact.
  static constexpr size_t kTextMaxHotTiles = 8;

  // Text on a background that is not quite one colour (a menu bar, a
  // toolbar): its smooth pixels may be this many levels off in reduced
  // colours. On three real clips they came out 0.8 levels off on average, 3
  // at most for 99% of them; as video, 5 to 6 and 16 to 24.
  static constexpr int kTextSmooth = 3;
  // The rects of one tile the viewer takes from a picture, at most (see
  // CoarsenVideoParts). Text mode: as many runs as a tile's cells can make.
  static constexpr size_t kMaxPartsPerTile = 4;
  static constexpr size_t kMaxCellRuns = 8;

  // Text may use all of the bitrate: the allowance is on video, and what
  // the path cannot take is held back by the rate control's queue limit.
  // (At three quarters a fast scroll left rows of older text standing.)
  static constexpr double kTextLosslessShare = 1.0;
  // With a screenful owed (more than kTextCoarseBacklog tiles: the first
  // picture, a new window, a page that scrolled in), tiles the viewer has
  // nothing useful for first go out at kTextCoarseColors: a third of the
  // bytes again, so a page is readable in a third of the time. What had its
  // quick pass says so (kPxCoarse) and has another turn, at text_colors.
  // Only when the backlog would take longer than kTextCoarseBacklogSeconds
  // at the current bitrate: on a path that takes the screen in a moment the
  // quick pass would only add its bytes to the bill.
  static constexpr double kTextCoarseBacklogSeconds = 1.5;
  static constexpr size_t kTextCoarseBacklog = 48;
  static constexpr int kTextCoarseColors = 4;
  // Deflated size of lossless tiles over their raw (palette + index) size,
  // a running estimate: what a tile is counted at against the budget.
  double lossless_ratio_ = 0.25;

  // Tile cache bookkeeping (see StoreLeavingTiles).
  static constexpr uint64_t kStableFrames = 8;
  static constexpr uint64_t kHotHoldUs = 250'000;  // a hot tile stays hot over gaps this short
  static constexpr size_t kMaxSeen = 1 << 16;
  static constexpr size_t kMaxRecurringStores = 16;
  uint64_t frame_no_ = 0;
  std::unordered_map<uint64_t, uint8_t> seen_;  // content hash -> times it appeared

  static constexpr size_t kMaxRefreshPerFrame = 24;  // HostOptions::refresh: spreads the cost out

  // Video areas and their encoders (by stream id).
  tile::VideoRegionTracker regions_;
  struct RegionEncoder {
    std::unique_ptr<codec::IHevcEncoder> enc;
    PictureRate pictures;
    bool need_key = true;
  };
  std::unordered_map<uint8_t, RegionEncoder> region_enc_;
  // An area's encoder failed, or could not be made: no areas until this
  // capture time, the full-screen encoder has all of the screen. Then a busy
  // area opens again, with a new encoder.
  static constexpr uint64_t kRegionsRestUs = 5'000'000;
  uint64_t regions_rest_until_us_ = 0;
  bool regions_failing_ = false;  // ... and none has made a picture since (logged once)
  double lossless_bytes_per_tile_ = 1500;  // running estimate, for the owed tiles' budget
  uint64_t progressive_last_us_ = 0;       // capture time of the last frame that sent owed tiles
  // Lossless budget (see FillLosslessBucket). New content deflates to about
  // half its raw palette + index size; content seen before costs much less
  // (the stream's history), but that cannot be told in advance.
  uint64_t last_frame_us_ = 0;          // capture time of the previous frame
  std::array<uint64_t, 3> late_us_{};  // capture times of the last frames that came late
  // The budget is a bucket of bytes: it fills at kLosslessRateShare of the
  // bitrate, holds at most kLosslessBurstFrames frame intervals of the
  // bitrate, and is charged what the lossless part of each frame really
  // came to (so frames the budget had to let through, such as keyframes,
  // hold back the next ones).
  static constexpr double kLosslessBurstFrames = 3;
  static constexpr double kLosslessRateShare = 0.5;
  // A tile is counted at its raw palette + index size, which deflate
  // hardly ever exceeds, so a frame stays within the bucket; content seen
  // before costs less, and the bucket is charged only what it cost.
  static constexpr double kLosslessRawShare = 1.0;
  LosslessBucket bucket_;
  bool progressive_active_ = false;  // a progressive keyframe is being completed
  bool sharpen_video_ = false;       // ... and was: re-send the video tiles sharp
  // Share of the bitrate the owed tiles may use. The screen is usually static
  // meanwhile; changes still go first, and the transport's queue limit holds
  // latency down if the estimate is off.
  static constexpr double kProgressiveShare = 0.8;
  // ... of at most this much time, in one frame.
  static constexpr double kOwedMaxUs = 100'000;
  // Lossless share while content is moving and the link is tight (the
  // previous frame had moved tiles and sent lossless tiles as video for want
  // of budget). A fast link never runs out, so nothing changes there.
  static constexpr double kLosslessMovingShare = 0.2;
  bool moving_ = false;
  // The previous frame changed at most 2% of the tiles.
  bool quiet_ = true;
  bool holding_back_ = false;  // the previous frame's view
  static constexpr size_t kMaxProgressivePerFrame = 64;
  uint64_t next_frame_id_ = 1;
  std::atomic<bool> force_keyframe_{true};

  mutable std::mutex mu_;
  HostStats stats_;
  InputFn on_input_;
  // One per channel: on the UDP transport the channels are separate
  // streams whose chunks may interleave mid-message.
  proto::StreamParser input_parser_;
  proto::StreamParser control_parser_;
};

// Merges changed tiles into horizontal runs, one rect per run, to keep the
// region list short.
std::vector<Rect> TilesToRegions(const std::vector<tile::TileChange>& changes);

}  // namespace rdacore::session
