// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Checks bin overflow against a hand computation.
//
// The core is split into a 4x4 grid of bins.  Each case runs with the core
// near the die origin and far from it, where bin indices computed from die
// rather than core coordinates would land in the wrong bins.  A bin holding
// more cell area than its capacity (target density x bin area) overflows by the
// excess. Fixed instances take up capacity too: they count as non-placeable
// area scaled by the target density.  The total overflow is the sum of the
// per-bin excesses divided by the movable cell area.
//
// Where fixed instances overlap, the plain overflow counts their union once.
// The binormal overflow adds up each instance's overlap but caps the sum at
// 1.1 x the union.
//
// The same setup checks how gpl spreads movable cells that start stacked on
// one spot: over a grid of slots one cell apart, centered on the stack and
// kept inside the core.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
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

// The core's lower-left corner.  Both are on the site and row grid, and the
// far one is not a multiple of the bin size.
struct Origin
{
  int x;
  int y;
};

std::ostream& operator<<(std::ostream& os, const Origin& origin)
{
  return os << "core at (" << origin.x << ", " << origin.y << ")";
}

class OverflowTest : public ::testing::TestWithParam<Origin>
{
 protected:
  static constexpr int kDbuPerMicron = 1000;
  static constexpr int kSiteWidth = 200;
  static constexpr int kRowHeight = 2000;
  static constexpr int kRowSites = 100;
  static constexpr int kRows = 10;
  // The core is kRowSites * kSiteWidth by kRows * kRowHeight: 20000 square.
  static constexpr int kBins = 4;
  static constexpr int kBinSize = 5000;
  // Cells wider than sqrt(2) bins keep their own size in the density
  // computation; smaller ones are spread over a larger area.
  static constexpr int kCellSize = 8000;
  static constexpr float kTargetDensity = 0.7f;
  // gpl sums per-bin areas in float and truncates each to an integer DBU^2,
  // and 0.7f is not exactly 0.7.
  static constexpr double kTolerance = 1e-6;

  struct Cell
  {
    int lx;  // relative to the core origin
    int ly;
    bool fixed = false;
  };

  void SetUp() override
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
    block_ = odb::dbBlock::create(chip, "top");
    const Origin& origin = GetParam();
    block_->setDieArea(odb::Rect(0,
                                 0,
                                 origin.x + (kRowSites + 1) * kSiteWidth,
                                 origin.y + (kRows + 1) * kRowHeight));
    for (int row = 0; row < kRows; ++row) {
      odb::dbRow::create(block_,
                         ("row" + std::to_string(row)).c_str(),
                         site,
                         origin.x,
                         origin.y + row * kRowHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kRowSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    // Four rows tall: a multi-row standard cell, not a macro.
    master_ = odb::dbMaster::create(lib, "core_cell");
    master_->setType(odb::dbMasterType(odb::dbMasterType::CORE));
    master_->setWidth(kCellSize);
    master_->setHeight(kCellSize);
    master_->setSite(site);
    master_->setFrozen();
  }

  // Places the cells and runs the density setup that computes overflow.
  NesterovBase& place(const std::vector<Cell>& cells)
  {
    for (std::size_t i = 0; i < cells.size(); ++i) {
      odb::dbInst* inst = odb::dbInst::create(
          block_, master_, ("u_" + std::to_string(i)).c_str());
      inst->setLocation(GetParam().x + cells[i].lx, GetParam().y + cells[i].ly);
      inst->setPlacementStatus(cells[i].fixed ? odb::dbPlacementStatus::FIRM
                                              : odb::dbPlacementStatus::PLACED);
    }

    PlaceOptions options;
    options.density = kTargetDensity;
    // Keep cells exactly where the test put them.
    options.initialPlacePerturbationDist = 0.0f;
    options.binGridCntX = kBins;
    options.binGridCntY = kBins;

    const PlacerBaseVars pb_vars(options);
    pbc_ = std::make_shared<PlacerBaseCommon>(db_.get(), pb_vars, &logger_);
    pb_ = std::make_shared<PlacerBase>(
        db_.get(), pbc_, &logger_, /* check_density = */ false);
    const NesterovBaseVars nb_vars(options);
    nbc_ = std::make_shared<NesterovBaseCommon>(
        nb_vars, pbc_, &logger_, /* num_threads = */ 1, Clusters{});
    nb_ = std::make_shared<NesterovBase>(nb_vars, pb_, nbc_, &logger_);
    np_vars_ = std::make_unique<NesterovPlaceVars>(options, nbc_->getHpwl());
    nb_->setNpVars(np_vars_.get());
    nb_->initDensity1();

    EXPECT_EQ(nb_->getBinCntX(), kBins);
    EXPECT_EQ(nb_->getBinCntY(), kBins);
    return *nb_;
  }

  static int64_t overlap(const Cell& cell, int bin_x, int bin_y)
  {
    const int lx = std::max(cell.lx, bin_x * kBinSize);
    const int ly = std::max(cell.ly, bin_y * kBinSize);
    const int ux = std::min(cell.lx + kCellSize, (bin_x + 1) * kBinSize);
    const int uy = std::min(cell.ly + kCellSize, (bin_y + 1) * kBinSize);
    if (lx >= ux || ly >= uy) {
      return 0;
    }
    return static_cast<int64_t>(ux - lx) * (uy - ly);
  }

  // The area of the union of the fixed cells inside a bin, counted on a
  // kGrain raster; the test cells sit on that raster.
  static int64_t fixedUnion(const std::vector<Cell>& cells,
                            int bin_x,
                            int bin_y)
  {
    constexpr int kGrain = 1000;
    int64_t area = 0;
    for (int x = bin_x * kBinSize; x < (bin_x + 1) * kBinSize; x += kGrain) {
      for (int y = bin_y * kBinSize; y < (bin_y + 1) * kBinSize; y += kGrain) {
        const bool covered = std::ranges::any_of(cells, [&](const Cell& c) {
          EXPECT_EQ(c.lx % kGrain, 0);
          EXPECT_EQ(c.ly % kGrain, 0);
          return c.fixed && c.lx <= x && x < c.lx + kCellSize && c.ly <= y
                 && y < c.ly + kCellSize;
        });
        if (covered) {
          area += static_cast<int64_t>(kGrain) * kGrain;
        }
      }
    }
    return area;
  }

  enum class Measure
  {
    kPlain,     // getSumOverflow
    kBinormal,  // getSumOverflowBinormal
  };

  // The overflow definition, computed independently of gpl, at a target
  // density.
  static double expectedOverflow(const std::vector<Cell>& cells,
                                 const Measure measure = Measure::kPlain,
                                 const double density = kTargetDensity)
  {
    const double capacity = density * static_cast<double>(kBinSize) * kBinSize;
    double excess = 0;
    for (int bx = 0; bx < kBins; ++bx) {
      for (int by = 0; by < kBins; ++by) {
        double used = 0;
        double fixed_sum = 0;
        for (const Cell& cell : cells) {
          const double area = overlap(cell, bx, by);
          if (cell.fixed) {
            fixed_sum += area;
          } else {
            used += area;
          }
        }
        const double fixed_union = fixedUnion(cells, bx, by);
        const double fixed = measure == Measure::kPlain
                                 ? fixed_union
                                 : std::min(fixed_sum, 1.1 * fixed_union);
        used += fixed * density;
        excess += std::max(0.0, used - capacity);
      }
    }
    double movable_area = 0;
    for (const Cell& cell : cells) {
      if (!cell.fixed) {
        movable_area += static_cast<double>(kCellSize) * kCellSize;
      }
    }
    return excess / movable_area;
  }

  void expectEstimatedDensityGivesOverflow(const std::vector<Cell>& cells)
  {
    NesterovBase& nb = place(cells);
    const double uniform = nb.getUniformTargetDensity();
    const double at_uniform = expectedOverflow(cells, Measure::kPlain, uniform);
    const double requested
        = (at_uniform + expectedOverflow(cells, Measure::kPlain, 1.0)) / 2;
    ASSERT_GT(at_uniform, requested + 0.01);

    const float density = nb.estimateTargetDensity(requested);
    EXPECT_GT(density, uniform);
    EXPECT_LT(density, 1.0f);
    EXPECT_NEAR(
        expectedOverflow(cells, Measure::kPlain, density), requested, 1e-4);
  }

  // The density boxes of the movable cells relative to the core origin,
  // sorted by lower-left corner.
  std::vector<odb::Rect> densityBoxes() const
  {
    std::vector<odb::Rect> boxes;
    for (const GCellHandle& handle : nb_->getGCells()) {
      const GCell* gcell = handle;
      if (gcell->isInstance()) {
        boxes.emplace_back(gcell->dLx() - GetParam().x,
                           gcell->dLy() - GetParam().y,
                           gcell->dUx() - GetParam().x,
                           gcell->dUy() - GetParam().y);
      }
    }
    std::ranges::sort(boxes, {}, [](const odb::Rect& r) {
      return std::pair(r.yMin(), r.xMin());
    });
    return boxes;
  }

  // The boxes of a cols x rows grid of cells with lower-left corners at
  // xs x ys, in densityBoxes() order.
  static std::vector<odb::Rect> gridBoxes(const std::vector<int>& xs,
                                          const std::vector<int>& ys)
  {
    std::vector<odb::Rect> boxes;
    for (const int y : ys) {
      for (const int x : xs) {
        boxes.emplace_back(x, y, x + kCellSize, y + kCellSize);
      }
    }
    return boxes;
  }

  utl::Logger logger_;
  utl::UniquePtrWithDeleter<odb::dbDatabase> db_;
  odb::dbBlock* block_ = nullptr;
  odb::dbMaster* master_ = nullptr;
  std::shared_ptr<PlacerBaseCommon> pbc_;
  std::shared_ptr<PlacerBase> pb_;
  std::shared_ptr<NesterovBaseCommon> nbc_;
  std::shared_ptr<NesterovBase> nb_;
  std::unique_ptr<NesterovPlaceVars> np_vars_;
};

// Each cell straddles a 2x2 block of bins and puts 4000 x 4000 = 16e6 in
// each, under the 0.7 x 25e6 = 17.5e6 capacity.
TEST_P(OverflowTest, SpreadCellsDoNotOverflow)
{
  const std::vector<Cell> cells{
      {.lx = 1000, .ly = 1000},
      {.lx = 11000, .ly = 11000},
  };
  ASSERT_EQ(expectedOverflow(cells), 0.0);

  const NesterovBase& nb = place(cells);
  EXPECT_EQ(nb.getSumOverflowBinormal(), 0.0f);
  EXPECT_EQ(nb.getSumOverflow(), 0.0f);
}

// Four cells on the same spot put 64e6 in each of four bins: 46.5e6 over
// capacity per bin, 186e6 in total, over 256e6 of cell area.
TEST_P(OverflowTest, StackedCellsOverflow)
{
  const std::vector<Cell> cells(4, Cell{.lx = 1000, .ly = 1000});
  ASSERT_NEAR(expectedOverflow(cells), 186.0 / 256.0, kTolerance);

  const NesterovBase& nb = place(cells);
  EXPECT_NEAR(nb.getSumOverflowBinormal(), 186.0 / 256.0, kTolerance);
  EXPECT_NEAR(nb.getSumOverflow(), 186.0 / 256.0, kTolerance);
}

// A cell in the core corner covers its first bin fully, with 25e6 against
// 17.5e6 of capacity, and overflows it by 7.5e6. It puts only 15e6 in each
// edge bin and 9e6 in the diagonal bin, which stay under capacity: 7.5e6
// over 64e6 of cell area.
TEST_P(OverflowTest, PartialOverlapOverflowsOnlyFullBins)
{
  const std::vector<Cell> cells{{.lx = 0, .ly = 0}};
  ASSERT_NEAR(expectedOverflow(cells), 7.5 / 64.0, kTolerance);

  const NesterovBase& nb = place(cells);
  EXPECT_NEAR(nb.getSumOverflowBinormal(), 7.5 / 64.0, kTolerance);
  EXPECT_NEAR(nb.getSumOverflow(), 7.5 / 64.0, kTolerance);
}

// A fixed instance under a movable one uses 0.7 of its overlap with each
// bin as capacity.  Both sit 4000 wide in each of two bin columns and
// 3000 / 5000 tall in two bin rows, so the bins hold 12e6 + 8.4e6 and
// 20e6 + 14e6 against 17.5e6 of capacity: 2 x (2.9e6 + 16.5e6) = 38.8e6 over
// 64e6 of movable area.  gpl snaps fixed instances outward to the site grid,
// so this one starts on a row boundary to keep its size.
TEST_P(OverflowTest, FixedInstanceUsesCapacity)
{
  const std::vector<Cell> cells{
      {.lx = 1000, .ly = 2000, .fixed = true},
      {.lx = 1000, .ly = 2000},
  };
  ASSERT_NEAR(expectedOverflow(cells), 38.8 / 64.0, kTolerance);

  const NesterovBase& nb = place(cells);
  EXPECT_NEAR(nb.getSumOverflowBinormal(), 38.8 / 64.0, kTolerance);
  EXPECT_NEAR(nb.getSumOverflow(), 38.8 / 64.0, kTolerance);
}

// Two fixed instances overlap under a movable one.  The plain overflow counts
// the fixed area under both once; the binormal one counts it 1.1 times.
TEST_P(OverflowTest, OverlappingFixedInstancesShareCapacity)
{
  const std::vector<Cell> cells{
      {.lx = 1000, .ly = 2000, .fixed = true},
      {.lx = 3000, .ly = 4000, .fixed = true},
      {.lx = 1000, .ly = 2000},
  };
  const double plain = expectedOverflow(cells, Measure::kPlain);
  const double binormal = expectedOverflow(cells, Measure::kBinormal);
  ASSERT_GT(binormal, plain + 0.01);

  const NesterovBase& nb = place(cells);
  EXPECT_NEAR(nb.getSumOverflow(), plain, kTolerance);
  EXPECT_NEAR(nb.getSumOverflowBinormal(), binormal, kTolerance);
}

// estimateTargetDensity searches for the target density at which the
// overflow comes to a given value.  Asked for an overflow halfway between
// the overflows at the uniform density and at density 1, it returns a density
// that gives that overflow.
TEST_P(OverflowTest, EstimatedDensityGivesRequestedOverflowForStack)
{
  expectEstimatedDensityGivesOverflow(
      std::vector<Cell>(4, Cell{.lx = 1000, .ly = 1000}));
}

TEST_P(OverflowTest, EstimatedDensityGivesRequestedOverflowOverFixed)
{
  expectEstimatedDensityGivesOverflow({
      {.lx = 1000, .ly = 2000, .fixed = true},
      {.lx = 3000, .ly = 4000, .fixed = true},
      {.lx = 1000, .ly = 2000},
      {.lx = 1000, .ly = 2000},
  });
}

// Four cells stacked mid-core spread to a 2x2 grid of slots one cell apart,
// centered on the stack's center at (10000, 10000).
TEST_P(OverflowTest, StackSpreadsAroundItsCenter)
{
  place(std::vector<Cell>(4, Cell{.lx = 6000, .ly = 6000}))
      .spreadStackedGCells();
  EXPECT_EQ(densityBoxes(), gridBoxes({2000, 10000}, {2000, 10000}));
}

// Near the core's upper corner the grid shifts down and left to fit.
TEST_P(OverflowTest, StackAtUpperCornerShiftsInside)
{
  place(std::vector<Cell>(4, Cell{.lx = 12000, .ly = 12000}))
      .spreadStackedGCells();
  EXPECT_EQ(densityBoxes(), gridBoxes({4000, 12000}, {4000, 12000}));
}

// Near the core's lower corner the grid shifts up and right to fit.
TEST_P(OverflowTest, StackAtLowerCornerShiftsInside)
{
  place(std::vector<Cell>(4, Cell{.lx = 0, .ly = 0})).spreadStackedGCells();
  EXPECT_EQ(densityBoxes(), gridBoxes({0, 8000}, {0, 8000}));
}

// Nine 8000-wide cells don't fit three abreast in the 20000 core, so the
// slots close up to 20000 / 3 apart and the outer cells, which would stick
// out by 667, are pulled back inside the core.
TEST_P(OverflowTest, OversizedStackSqueezesInside)
{
  place(std::vector<Cell>(9, Cell{.lx = 6000, .ly = 6000}))
      .spreadStackedGCells();
  EXPECT_EQ(densityBoxes(), gridBoxes({0, 6000, 12000}, {0, 6000, 12000}));
}

INSTANTIATE_TEST_SUITE_P(CoreOrigins,
                         OverflowTest,
                         ::testing::Values(Origin{.x = 200, .y = 2000},
                                           Origin{.x = 61800, .y = 46000}));

}  // namespace
}  // namespace gpl
