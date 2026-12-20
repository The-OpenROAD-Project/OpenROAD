// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Checks the bin grid gpl picks when no bin count is given.
//
// The ideal bin area is the average movable cell area over the target
// density, and the ideal bin count is the core area over that.  The core's
// aspect ratio, rounded down to a power of two, sets how many more bins the
// long side gets.  gpl then picks the smallest power-of-two count c >= 2 on
// the short side for which 4 c^2 ratio bins exceed the ideal count.
//
// The cells here are one row tall and the target density is 1, so the ideal
// bin count is (sites x rows) / cell sites.

#include <algorithm>
#include <memory>
#include <ostream>
#include <string>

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

struct Case
{
  int sites;  // per row
  int rows;
  int cell_sites;  // width of the one movable cell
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

  utl::Logger logger;
  auto db = utl::UniquePtrWithDeleter<odb::dbDatabase>(
      odb::dbDatabase::create(), odb::dbDatabase::destroy);
  db->setLogger(&logger);
  db->setDbuPerMicron(kDbuPerMicron);
  odb::dbTech* tech = odb::dbTech::create(db.get(), "tech");
  odb::dbTechLayer::create(tech, "metal1", odb::dbTechLayerType::ROUTING);
  odb::dbLib* lib = odb::dbLib::create(db.get(), "lib", tech);
  odb::dbSite* site = odb::dbSite::create(lib, "site");
  site->setWidth(kSiteWidth);
  site->setHeight(kRowHeight);
  site->setClass(odb::dbSiteClass::CORE);

  odb::dbChip* chip = odb::dbChip::create(db.get(), tech);
  odb::dbBlock* block = odb::dbBlock::create(chip, "top");
  block->setDieArea(odb::Rect(0, 0, kCoreLx + width, kCoreLy + height));
  for (int row = 0; row < c.rows; ++row) {
    odb::dbRow::create(block,
                       ("row" + std::to_string(row)).c_str(),
                       site,
                       kCoreLx,
                       kCoreLy + row * kRowHeight,
                       odb::dbOrientType::R0,
                       odb::dbRowDir::HORIZONTAL,
                       c.sites,
                       kSiteWidth);
  }
  block->setCoreArea(block->computeCoreArea());

  odb::dbMaster* master = odb::dbMaster::create(lib, "cell");
  master->setType(odb::dbMasterType(odb::dbMasterType::CORE));
  master->setWidth(c.cell_sites * kSiteWidth);
  master->setHeight(kRowHeight);
  master->setSite(site);
  master->setFrozen();
  odb::dbInst* inst = odb::dbInst::create(block, master, "u0");
  inst->setLocation(kCoreLx, kCoreLy);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  PlaceOptions options;
  options.density = 1.0f;
  const PlacerBaseVars pb_vars(options);
  auto pbc = std::make_shared<PlacerBaseCommon>(db.get(), pb_vars, &logger);
  auto pb = std::make_shared<PlacerBase>(
      db.get(), pbc, &logger, /* check_density = */ false);
  const NesterovBaseVars nb_vars(options);
  auto nbc = std::make_shared<NesterovBaseCommon>(
      nb_vars, pbc, &logger, /* num_threads = */ 1, Clusters{});
  NesterovBase nb(nb_vars, pb, nbc, &logger);

  EXPECT_EQ(nb.getBinCntX(), c.bins_x);
  EXPECT_EQ(nb.getBinCntY(), c.bins_y);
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

}  // namespace
}  // namespace gpl
