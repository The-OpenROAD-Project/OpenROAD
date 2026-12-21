// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/util.h"
#include "tst/db_fixture.h"

namespace odb {
namespace {

constexpr int kSiteWidth = 100;
constexpr int kRowHeight = 1000;
constexpr int kNumSites = 100;
constexpr int kNumRows = 12;
// Blockages span the middle of the core; the narrow regions they make are
// checked at this x.
constexpr int kBlockageXMin = 3000;
constexpr int kBlockageXMax = 7000;
constexpr int kProbeX = 5000;

// Narrow-region handling of odb::cutRows: a region between two vertically
// stacked blockages (or a blockage and the core edge) keeps its rows only if
// the rows lying inside it form a stack at least min_row_height tall.
class CutRowsTest : public tst::DbFixture
{
 protected:
  void SetUp() override
  {
    db_->setDbuPerMicron(1000);
    dbTech* tech = dbTech::create(db_.get(), "tech");
    dbLib* lib = dbLib::create(db_.get(), "lib", tech, ',');
    site_ = dbSite::create(lib, "core");
    site_->setWidth(kSiteWidth);
    site_->setHeight(kRowHeight);
    dbChip* chip = dbChip::create(db_.get(), tech);
    block_ = dbBlock::create(chip, "top");
    const Rect core(0, 0, kNumSites * kSiteWidth, kNumRows * kRowHeight);
    block_->setDieArea(core);
    block_->setCoreArea(core);
    for (int i = 0; i < kNumRows; i++) {
      dbRow::create(block_,
                    ("ROW_" + std::to_string(i)).c_str(),
                    site_,
                    0,
                    i * kRowHeight,
                    i % 2 == 0 ? dbOrientType::MX : dbOrientType::R0,
                    dbRowDir::HORIZONTAL,
                    kNumSites,
                    kSiteWidth);
    }
  }

  // Adds a blockage across the middle of the core from y_min to y_max.
  void addBlockage(const int y_min, const int y_max)
  {
    blockages_.push_back(
        dbBlockage::create(block_, kBlockageXMin, y_min, kBlockageXMax, y_max)
            ->getBBox());
  }

  void cut(const int min_row_height)
  {
    cutRows(block_,
            /* min_row_width */ 0,
            min_row_height,
            blockages_,
            /* halo_x */ 0,
            /* halo_y */ 0,
            &logger_);
  }

  // True if a row starting at y covers the middle of the blockages in x.
  bool hasRowAt(const int y) const
  {
    for (dbRow* row : block_->getRows()) {
      const Rect bbox = row->getBBox();
      if (bbox.yMin() == y && bbox.xMin() <= kProbeX && kProbeX < bbox.xMax()) {
        return true;
      }
    }
    return false;
  }

  dbSite* site_ = nullptr;
  dbBlock* block_ = nullptr;
  std::vector<dbBox*> blockages_;
};

TEST_F(CutRowsTest, AlignedGapOfMinHeightIsKept)
{
  // Two rows below the blockage, minimum stack two rows.
  addBlockage(2 * kRowHeight, 6 * kRowHeight);
  cut(2 * kRowHeight);
  EXPECT_TRUE(hasRowAt(0));
  EXPECT_TRUE(hasRowAt(kRowHeight));
}

TEST_F(CutRowsTest, AlignedGapBetweenBlockagesOfMinHeightIsKept)
{
  addBlockage(2 * kRowHeight, 5 * kRowHeight);
  addBlockage(7 * kRowHeight, 10 * kRowHeight);
  cut(2 * kRowHeight);
  EXPECT_TRUE(hasRowAt(5 * kRowHeight));
  EXPECT_TRUE(hasRowAt(6 * kRowHeight));
}

TEST_F(CutRowsTest, AlignedGapBelowMinHeightIsCut)
{
  // One row above the blockage, minimum stack two rows.
  addBlockage(4 * kRowHeight, (kNumRows - 1) * kRowHeight);
  cut(2 * kRowHeight);
  EXPECT_FALSE(hasRowAt((kNumRows - 1) * kRowHeight));
  EXPECT_TRUE(hasRowAt(0));
}

TEST_F(CutRowsTest, ThreeRowMinimumKeepsThreeAndCutsTwo)
{
  // The minimum stack with endcaps one row tall: endcap, cell, endcap.
  addBlockage(3 * kRowHeight, (kNumRows - 2) * kRowHeight);
  cut(3 * kRowHeight);
  for (int i = 0; i < 3; i++) {
    EXPECT_TRUE(hasRowAt(i * kRowHeight));
  }
  EXPECT_FALSE(hasRowAt((kNumRows - 2) * kRowHeight));
  EXPECT_FALSE(hasRowAt((kNumRows - 1) * kRowHeight));
}

TEST_F(CutRowsTest, MisalignedGapCountsWholeRows)
{
  // 1.5 rows below the blockage hold one whole row, which is cut; 2.5 rows
  // above it hold two whole rows, which are kept.
  addBlockage(kRowHeight + kRowHeight / 2,
              (kNumRows - 2) * kRowHeight - kRowHeight / 2);
  cut(2 * kRowHeight);
  EXPECT_FALSE(hasRowAt(0));
  EXPECT_TRUE(hasRowAt((kNumRows - 2) * kRowHeight));
  EXPECT_TRUE(hasRowAt((kNumRows - 1) * kRowHeight));
}

TEST_F(CutRowsTest, MisalignedGapOfMinHeightIsCut)
{
  // The gap is two rows tall but off the row grid, so it holds one whole row.
  addBlockage(0, kRowHeight / 2);
  addBlockage(2 * kRowHeight + kRowHeight / 2, 8 * kRowHeight);
  cut(2 * kRowHeight);
  EXPECT_FALSE(hasRowAt(kRowHeight));
}

}  // namespace
}  // namespace odb
