// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Checks the bin grid and the filler cells gpl sets up when no bin count is
// given.
//
// The ideal bin area is the average movable cell area over the target
// density, and the ideal bin count is the core area over that.  The core's
// aspect ratio, rounded down to a power of two, sets how many more bins the
// long side gets.  gpl then picks the smallest power-of-two count c >= 2 on
// the short side for which 4 c^2 ratio bins exceed the ideal count.
//
// Fillers take up the free area the target density leaves: the core area
// times the density, less the cells' area.  Each filler is the mean cell size
// without the smallest and largest 5% of cells.  While the fillers' total
// area is over 10x the cells', they are scaled up, but to no more than the
// mean cell or 1/1024 of the core side, whichever is bigger.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <ostream>
#include <string>
#include <vector>

#include "gpl/Replace.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "openroad/gpl/src/nesterovBase.h"
#include "openroad/gpl/src/nesterovPlace.h"
#include "openroad/gpl/src/placerBase.h"
#include "utl/Logger.h"
#include "utl/deleter.h"

namespace gpl {
namespace {

constexpr int kDbuPerMicron = 1000;
constexpr int kSiteWidth = 200;
constexpr int kRowHeight = 2000;
// The core sits away from the die origin, so a size computed from its upper
// corner alone would be wrong.
constexpr int kCoreLx = 60000;
constexpr int kCoreLy = 40000;

// A core of rows of sites with one-row movable cells of the given widths, in
// sites, all at the core's lower-left corner, set up for Nesterov placement.
class Design
{
 public:
  Design(const int sites,
         const int rows,
         const std::vector<int>& cell_sites,
         const float density)
  {
    db_ = utl::UniquePtrWithDeleter<odb::dbDatabase>(odb::dbDatabase::create(),
                                                     odb::dbDatabase::destroy);
    db_->setLogger(&logger_);
    db_->setDbuPerMicron(kDbuPerMicron);
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    odb::dbTechLayer::create(tech, "metal1", odb::dbTechLayerType::ROUTING);
    odb::dbLib* lib = odb::dbLib::create(db_.get(), "lib", tech);
    odb::dbSite* site = odb::dbSite::create(lib, "site");
    site->setWidth(kSiteWidth);
    site->setHeight(kRowHeight);
    site->setClass(odb::dbSiteClass::CORE);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    odb::dbBlock* block = odb::dbBlock::create(chip, "top");
    block->setDieArea(odb::Rect(
        0, 0, kCoreLx + sites * kSiteWidth, kCoreLy + rows * kRowHeight));
    for (int row = 0; row < rows; ++row) {
      odb::dbRow::create(block,
                         ("row" + std::to_string(row)).c_str(),
                         site,
                         kCoreLx,
                         kCoreLy + row * kRowHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         sites,
                         kSiteWidth);
    }
    block->setCoreArea(block->computeCoreArea());

    for (std::size_t i = 0; i < cell_sites.size(); ++i) {
      const std::string name = "u" + std::to_string(i);
      odb::dbMaster* master = odb::dbMaster::create(lib, name.c_str());
      master->setType(odb::dbMasterType(odb::dbMasterType::CORE));
      master->setWidth(cell_sites[i] * kSiteWidth);
      master->setHeight(kRowHeight);
      master->setSite(site);
      master->setFrozen();
      odb::dbInst* inst = odb::dbInst::create(block, master, name.c_str());
      inst->setLocation(kCoreLx, kCoreLy);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    }

    PlaceOptions options;
    options.density = density;
    const PlacerBaseVars pb_vars(options);
    pbc_ = std::make_shared<PlacerBaseCommon>(db_.get(), pb_vars, &logger_);
    pb_ = std::make_shared<PlacerBase>(
        db_.get(), pbc_, &logger_, /* check_density = */ false);
    const NesterovBaseVars nb_vars(options);
    nbc_ = std::make_shared<NesterovBaseCommon>(
        nb_vars, pbc_, &logger_, /* num_threads = */ 1, Clusters{});
    nb_ = std::make_unique<NesterovBase>(nb_vars, pb_, nbc_, &logger_);
  }

  const NesterovBase& nb() const { return *nb_; }

 private:
  utl::Logger logger_;
  utl::UniquePtrWithDeleter<odb::dbDatabase> db_;
  std::shared_ptr<PlacerBaseCommon> pbc_;
  std::shared_ptr<PlacerBase> pb_;
  std::shared_ptr<NesterovBaseCommon> nbc_;
  std::unique_ptr<NesterovBase> nb_;
};

// One cell, at target density 1, so the ideal bin count is
// (sites x rows) / cell sites.
struct Case
{
  int sites;  // per row
  int rows;
  int cell_sites;
  int bins_x;
  int bins_y;
};

std::ostream& operator<<(std::ostream& os, const Case& c)
{
  return os << c.sites << " sites x " << c.rows << " rows, " << c.cell_sites
            << "-site cell";
}

class BinGridTest : public ::testing::TestWithParam<Case>
{
 protected:
  BinGridTest()
      : design_(GetParam().sites,
                GetParam().rows,
                {GetParam().cell_sites},
                /* density = */ 1.0f)
  {
  }

  Design design_;
};

// The rule from the header comment, for cross-checking the expected counts.
int shortSideBins(const int ideal, const int ratio)
{
  int c = 2;
  while (4 * c * c * ratio <= ideal) {
    c *= 2;
  }
  return c;
}

TEST_P(BinGridTest, PicksSmallestPowerOfTwoAboveIdeal)
{
  const Case& c = GetParam();
  const int width = c.sites * kSiteWidth;
  const int height = c.rows * kRowHeight;
  const int ideal = std::max(c.sites * c.rows / c.cell_sites, 4);
  int ratio = 1;
  while (2 * ratio <= std::max(width, height) / std::min(width, height)) {
    ratio *= 2;
  }
  const int bins = shortSideBins(ideal, ratio);
  ASSERT_EQ(std::min(c.bins_x, c.bins_y), bins);
  ASSERT_EQ(std::max(c.bins_x, c.bins_y), bins * ratio);

  EXPECT_EQ(design_.nb().getBinCntX(), c.bins_x);
  EXPECT_EQ(design_.nb().getBinCntY(), c.bins_y);
}

// One small cell leaves far more than 10x its area free, so the fillers are
// scaled up to the cap.
TEST_P(BinGridTest, FillersFillTheCoreAtMostCellSized)
{
  const Case& c = GetParam();
  const NesterovBase& nb = design_.nb();
  const int width = c.sites * kSiteWidth;
  const int height = c.rows * kRowHeight;
  const int cell_width = c.cell_sites * kSiteWidth;
  EXPECT_LE(nb.getFillerDx(), std::max(width / 1024, cell_width));
  EXPECT_LE(nb.getFillerDy(), std::max(height / 1024, kRowHeight));

  const int64_t free_area = static_cast<int64_t>(width) * height
                            - static_cast<int64_t>(cell_width) * kRowHeight;
  const int64_t filler_area
      = static_cast<int64_t>(nb.getFillerCnt()) * nb.getFillerCellArea();
  EXPECT_LE(filler_area, free_area);
  EXPECT_GT(filler_area, free_area - nb.getFillerCellArea());
}

INSTANTIATE_TEST_SUITE_P(
    Cores,
    BinGridTest,
    ::testing::Values(
        // Square: 1000 ideal bins, under 4 x 16^2.
        Case{.sites = 100,
             .rows = 10,
             .cell_sites = 1,
             .bins_x = 16,
             .bins_y = 16},
        // 1024 ideal bins is exactly 4 x 16^2, which is not enough.
        Case{.sites = 128,
             .rows = 8,
             .cell_sites = 1,
             .bins_x = 32,
             .bins_y = 32},
        // Four times wider than tall.
        Case{.sites = 100,
             .rows = 2,
             .cell_sites = 1,
             .bins_x = 16,
             .bins_y = 4},
        // Twice as tall as wide.
        Case{.sites = 50,
             .rows = 10,
             .cell_sites = 1,
             .bins_x = 8,
             .bins_y = 16},
        // 10 ideal bins: below the 4 x ratio = 16 bins of the smallest grid,
        // which gpl takes anyway.
        Case{.sites = 40,
             .rows = 1,
             .cell_sites = 4,
             .bins_x = 8,
             .bins_y = 2}));

// Cells 1 to 20 sites wide fill the 100 x 10 core enough that the fillers
// keep the trimmed mean size: 2 to 19 sites, 10.5 on average, without the
// smallest and largest cell.  At density 0.8 the free area is
// 0.8 x 4e8 - 210 x 4e5 = 2.36e8.
TEST(FillerTest, FillersAreTheTrimmedMeanCellSize)
{
  std::vector<int> widths(20);
  std::iota(widths.begin(), widths.end(), 1);
  const Design design(100, 10, widths, /* density = */ 0.8f);
  const NesterovBase& nb = design.nb();

  EXPECT_EQ(nb.getFillerDx(), 2100);
  EXPECT_EQ(nb.getFillerDy(), kRowHeight);
  constexpr int64_t kFreeArea = 236'000'000;
  const int64_t filler_area
      = static_cast<int64_t>(nb.getFillerCnt()) * nb.getFillerCellArea();
  EXPECT_LE(filler_area, kFreeArea);
  EXPECT_GT(filler_area, kFreeArea - nb.getFillerCellArea());
}

}  // namespace
}  // namespace gpl
