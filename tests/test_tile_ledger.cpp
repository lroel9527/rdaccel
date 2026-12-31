#include <gtest/gtest.h>

#include "session/tile_ledger.h"

namespace rdacore::session {
namespace {

constexpr int32_t kCols = 4, kRows = 3;
constexpr int32_t W = kCols * kTileSize - 24, H = kRows * kTileSize - 8;  // the last tiles are cut short

TileLedger Fresh() {
  TileLedger ledger;
  ledger.Resize(W, H, kCols, kRows);
  return ledger;
}

}  // namespace

TEST(TileLedger, WorkIsPlannedForAsLongAsATileHasSomethingComing) {
  TileLedger ledger = Fresh();
  EXPECT_FALSE(ledger.WorkPlanned());

  ledger.Owe(5);
  EXPECT_TRUE(ledger.WorkPlanned());
  ledger.Settle(5);
  EXPECT_FALSE(ledger.WorkPlanned());

  ledger.SetRefine(5, 2);
  EXPECT_FALSE(ledger.Refined(5));
  EXPECT_TRUE(ledger.WorkPlanned());
  EXPECT_TRUE(ledger.Refined(5));
  EXPECT_FALSE(ledger.WorkPlanned());

  // A picture the encoder dropped: its parts wait for the next one.
  ledger.Carry({1, 1, 0, 0, {kTileSize, kTileSize, 16, 16}});
  EXPECT_TRUE(ledger.WorkPlanned());
  EXPECT_EQ(ledger.TakeCarried().size(), 1u);
  EXPECT_FALSE(ledger.WorkPlanned());

  // A video area: it closes only on a frame, and then its tiles go once more.
  tile::VideoRegion area;
  area.rect = {kTileSize, 0, 2 * kTileSize, 2 * kTileSize};
  ledger.SetAreas(std::vector<tile::VideoRegion>{area});
  EXPECT_TRUE(ledger.WorkPlanned());
  EXPECT_TRUE(ledger[1].in_area && ledger[2].in_area && ledger[5].in_area && ledger[6].in_area);
  EXPECT_FALSE(ledger[0].in_area || ledger[3].in_area || ledger[9].in_area);
  ledger.LeaveArea(area.rect);
  ledger.SetAreas({});
  EXPECT_FALSE(ledger[1].in_area);
  EXPECT_TRUE(ledger.WorkPlanned());
  EXPECT_EQ(ledger.TakeLeftAreas(), (std::vector<size_t>{1, 2, 5, 6}));
  EXPECT_FALSE(ledger.WorkPlanned());

  // The still-screen polish: every tile is unpolished, and none in an area.
  ledger.LookForPolish(true);
  EXPECT_TRUE(ledger.WorkPlanned());
  for (size_t i = 0; i < ledger.size(); ++i) ledger[i].quality = kExact;
  ledger.LookForPolish(true);
  EXPECT_FALSE(ledger.WorkPlanned());
}

TEST(TileLedger, AKeyframeLeavesNothingPlanned) {
  TileLedger ledger = Fresh();
  tile::VideoRegion area;
  area.rect = {0, 0, kTileSize, kTileSize};
  ledger.Owe(3);
  ledger.Carry({1, 1, 0, 0, {kTileSize, kTileSize, 16, 16}});
  ledger.LeaveArea(area.rect);
  ledger.SetAreas(std::vector<tile::VideoRegion>{area});
  ledger.StartKeyframe();
  EXPECT_FALSE(ledger.WorkPlanned());
  EXPECT_FALSE(ledger[0].in_area);
  EXPECT_TRUE(ledger.TakeLeftAreas().empty());
}

// Text mode: the state is the pixels'.

TEST(TileLedger, EveryStateIsFinalOrHasItsTask) {
  TileLedger ledger = Fresh();
  const Rect screen{0, 0, W, H}, cell{kTileSize + 16, 32, 16, 16};  // cell 9 of tile 1
  const auto look = [&](uint8_t state) {
    ledger.SetPixels(screen, kPxExact);
    ledger.SetPixels({cell.x + 3, cell.y + 5, 1, 1}, state);  // one pixel is enough
    ledger.Look();
  };
  for (const uint8_t state : {kPxExact, kPxPolished, kPxLimit}) {
    look(state);
    EXPECT_FALSE(ledger.WorkPlanned()) << int{state};
    EXPECT_EQ(ledger.poor_tiles(), 0u);
    EXPECT_EQ(ledger[1].quality, state == kPxExact ? kExact : kRefined);
  }
  look(kPxPoor);  // taken again, once the encoder has rested
  EXPECT_EQ(ledger.poor_tiles(), 1u);
  EXPECT_FALSE(ledger.WorkPlanned());
  for (const uint8_t state : {kPxCoarse, kPxVideo, kPxBlank}) {  // a turn of its own
    look(state);
    EXPECT_TRUE(ledger.WorkPlanned()) << int{state};
    EXPECT_EQ(ledger.owed_count(), 1u);
    EXPECT_EQ(ledger.OwedCells(1), 1u << 9);
    EXPECT_EQ(ledger[1].quality, kRough);
    EXPECT_EQ(ledger[0].quality, kExact);
  }
  look(kPxPolished | kPxOld);  // the next picture
  EXPECT_TRUE(ledger.WorkPlanned());
  EXPECT_EQ(ledger.old_tiles(), 1u);
  EXPECT_EQ(ledger.owed_count(), 0u);
  look(kPxVideo | kPxOld);  // ... or its turn, whichever comes first
  EXPECT_EQ(ledger.old_tiles(), 1u);
  EXPECT_EQ(ledger.OwedCells(1), 1u << 9);
}

TEST(TileLedger, OlderContentIsKeptByThePixelAndGoesWhereThePixelGoes) {
  TileLedger ledger = Fresh();
  ledger.SetPixels({0, 0, W, H}, kPxExact);
  const Rect video{16, 100, 32, 8};
  ledger.SetPixels(video, kPxTaken);
  ledger.SetPixels({16, 100, 8, 8}, kPxExact);  // text painted over the picture: it went out
  ledger.MarkOld(video);
  const std::vector<Rect> old{{24, 100, 24, 8}};
  EXPECT_EQ(ledger.Worse({0, 0, W, H}, kPxOld), old);
  // The page goes up by 37.
  ledger.ApplyMoves(std::vector<tile::Move>{{{0, 0, W, H - 37}, 0, -37}}, 5'000);
  EXPECT_EQ(ledger.Worse({0, 0, W, 90}, kPxOld), (std::vector<Rect>{{24, 63, 24, 8}}));
  // The next picture brings it.
  ledger.TakenFromVideo({0, 0, W, H});
  EXPECT_TRUE(ledger.Worse({0, 0, W, H}, kPxOld).empty());
}

TEST(TileLedger, ACellHasItsTurnOnceItHasRestedWhateverItsTileDoes) {
  TileLedger ledger = Fresh();
  ledger.SetPixels({0, 0, W, H}, kPxVideo);
  ledger.Look();
  TileState& t = ledger[5];
  t.moving = true;
  t.born_us = 200'000;
  ledger.Touch(5, 0xffff, 100'000);
  ledger.Touch(5, 0x000f, 200'000);  // its first row goes on moving
  EXPECT_EQ(ledger.DueCells(5, 10, 199'000), 0u);
  EXPECT_EQ(ledger.DueCells(5, 10, 200'000), 0xfff0u);
  EXPECT_EQ(ledger.DueCells(5, 10, 300'000), 0xffffu);
  // A keyframe's plain colour need not rest.
  ledger.SetPixels({kTileSize, kTileSize, 16, 16}, kPxBlank);
  ledger.Look();
  EXPECT_EQ(ledger.DueCells(5, 10, 250'000), 0xfff1u);
  // Changed once: at once. Kept changing: when all of it has stood for a while.
  t.moving = false;
  EXPECT_EQ(ledger.DueCells(5, 10, 200'001), 0xffffu);
  EXPECT_EQ(ledger.DueCells(5, 10, 200'000), 0xfff0u);
  t.restless = true;
  t.born = 10;
  EXPECT_EQ(ledger.DueCells(5, 10 + kRefreshDelay - 1, 300'000), 0u);
  EXPECT_EQ(ledger.DueCells(5, 10 + kRefreshDelay, 300'000), 0xffffu);
  // Tiles cut short by the screen's edge have fewer cells: 40 x 56 pixels.
  EXPECT_EQ(ledger.OwedCells(kCols * kRows - 1), 0x7777u);
}

}  // namespace rdacore::session
