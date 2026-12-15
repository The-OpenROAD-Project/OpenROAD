// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Global placement on small designs, checked by what a good placement must
// satisfy instead of by diffing the placed DEF:
//  - QoR limits: final HPWL and iteration count within a tolerance of the
//    recorded values, better or worse, and overflow within the target.
//  - Invariants: movable cells placed with their center in the core, fixed
//    cells unmoved, and HPWL well below a random spread of the same cells.
//  - Convergence path: overflow mostly falls, with only small upticks, and
//    the density penalty ramps up.
//  - Determinism: the same input gives the same placement, whatever the
//    thread count.
//  - Options: each option the flow uses changes what it should.
//  - Constraints: placement clusters move as one cell, and region members
//    stay inside their region while other cells keep out.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ostream>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include "gpl/Replace.h"
#include "gtest/gtest.h"
#include "nesterov_place_fixture.h"
#include "odb/db.h"
#include "odb/geom.h"

namespace gpl {
namespace {

constexpr Design kGcd = nangate45("gcd.def");
constexpr Design kInsetCore = nangate45("inset_core.def");

// ---------------------------------------------------------------------------
// QoR limits, invariants and convergence path, on each design and option set
// the flow exercises.

struct QorCase
{
  const char* name;
  Design design;
  PlaceOptions options{};
  // Recorded results. A run must stay within tolerance of them in both
  // directions, so a gain beyond the tolerance is recorded and kept.
  int64_t hpwl;
  int iterations;
};

void PrintTo(const QorCase& c, std::ostream* os)
{
  *os << c.name;
}

// Designs with enough cells for spreading and the convergence path to mean
// something; the rest are 1-6 cell edge cases.
constexpr int kMinCellsForQualityChecks = 100;

// The recorded results use an initial density penalty of 0.01, above the
// PlaceOptions default of 0.00008; a case that wants another passes it.
PlaceOptions withoutInitialPlace(const float density_penalty = 0.01f)
{
  PlaceOptions options;
  options.initDensityPenaltyFactor = density_penalty;
  options.initialPlaceMaxIter = 0;
  return options;
}

PlaceOptions withDensity(const float density, PlaceOptions options = {})
{
  options.density = density;
  return options;
}

PlaceOptions coarseBins()
{
  PlaceOptions options = withDensity(0.75f);
  options.binGridCntX = 64;
  options.binGridCntY = 64;
  options.overflow = 0.2f;
  return options;
}

PlaceOptions uniformDensity()
{
  PlaceOptions options = withoutInitialPlace();
  options.uniformTargetDensityMode = true;
  return options;
}

PlaceOptions referenceHpwl()
{
  PlaceOptions options = withoutInitialPlace();
  options.referenceHpwl = 384000;
  return options;
}

PlaceOptions skipIo()
{
  PlaceOptions options;
  options.skipIo();
  return options;
}

std::vector<QorCase> qorCases()
{
  const Design one_movable_cell{
      .def = "one_movable_cell.def",
      .tech_lef = "sky130hd.lef",
  };
  return {
      // 294-cell gcd, 65% utilization, IOs on all four sides.
      {.name = "Basic",
       .design = kGcd,
       .options = withoutInitialPlace(),
       .hpwl = 5195638,
       .iterations = 235,},
      {.name = "WithInitialPlace",
       .design = kGcd,
       .hpwl = 5200644,
       .iterations = 357,},
      {.name = "MovedIos",
       .design = nangate45("moved_ios.def"),
       .hpwl = 5299387,
       .iterations = 363,},
      // A row one site short adds a dummy cell; the target is raised to fit.
      {.name = "DensityBelowUtilization",
       .design = nangate45("density_below_utilization.def"),
       .options = withDensity(0.6f, withoutInitialPlace()),
       .hpwl = 5361141,
       .iterations = 240,},
      // The core is inset from the die.
      {.name = "InsetCore",
       .design = kInsetCore,
       .options = withDensity(0.6f, withoutInitialPlace()),
       .hpwl = 5770600,
       .iterations = 236,},
      {.name = "TallCore",
       .design = nangate45("tall_core.def"),
       .options = withDensity(0.6f, withoutInitialPlace()),
       .hpwl = 5989080,
       .iterations = 236,},
      {.name = "WideCore",
       .design = nangate45("wide_core.def"),
       .options = withDensity(0.6f, withoutInitialPlace()),
       .hpwl = 5905140,
       .iterations = 232,},
      // A hard and a 50% partial placement blockage.
      {.name = "Blockages",
       .design = nangate45("blockages.def"),
       .options = withDensity(0.8f, withoutInitialPlace()),
       .hpwl = 5432148,
       .iterations = 239,},
      {.name = "UniformDensity",
       .design = kGcd,
       .options = uniformDensity(),
       .hpwl = 5327360,
       .iterations = 240,},
      {.name = "ReferenceHpwl",
       .design = kGcd,
       .options = referenceHpwl(),
       .hpwl = 5199938,
       .iterations = 242,},
      {.name = "SkipIo",
       .design = kGcd,
       .options = skipIo(),
       .hpwl = 6002435,
       .iterations = 376,},
      // One cell, two nets, in a 2x2 bin grid.
      {.name = "SingleCellSmallCore",
       .design = nangate45("single_cell_small_core.def"),
       .options = withoutInitialPlace(0.00008f),
       .hpwl = 28787,
       .iterations = 0,},
      // One cell with a density penalty high enough to diverge a real
      // design.
      {.name = "SingleCellHighPenalty",
       .design = nangate45("single_cell_high_penalty.def"),
       .options = withoutInitialPlace(1.0f),
       .hpwl = 9989,
       .iterations = 0,},
      // One movable inverter between two IO pins, among 31 fixed tap and
      // decap cells with no signal nets.
      {.name = "OneMovableCell",
       .design = one_movable_cell,
       .options = withDensity(0.75f),
       .hpwl = 84481,
       .iterations = 0,},
      {.name = "OneMovableCellCoarseBins",
       .design = one_movable_cell,
       .options = coarseBins(),
       .hpwl = 84481,
       .iterations = 0,},
      // One movable cell in an 8 mm die: a 2048 x 2048 bin grid.
      {.name = "OneCellHugeDie",
       .design = {.def = "one_cell_huge_die.def", .tech_lef = "sky130hd.lef"},
       .options = withDensity(0.75f),
       .hpwl = 2065311,
       .iterations = 0,},
      // Six buffers, each driven by one IO pin and driving another. With
      // skip_io every net has a single pin, so wirelength gives no gradient
      // and the density penalty alone has to start the spreading.
      {.name = "NetsWithoutGradient",
       .design = {.def = "nets_without_gradient.def",
                  .tech_lef = "asap7/asap7_tech_1x_201209.lef",
                  .lib_lef = "asap7/asap7sc7p5t_28_R_1x_220121a.lef",},
       .options = skipIo(),
       .hpwl = 4560638,
       .iterations = 2,},
  };
}

class QorTest : public NesterovPlaceTest,
                public testing::WithParamInterface<QorCase>
{
};

TEST_P(QorTest, PlacesWithinLimits)
{
  const QorCase& c = GetParam();
  ASSERT_NO_FATAL_FAILURE(load(c.design));
  const std::vector<CellState> before = cells();

  Replace replace = placer();
  replace.doInitialPlace(1, c.options);
  const int64_t initial_hpwl = hpwl();
  const PlaceResult result = replace.doNesterovPlace(1, c.options);

  expectRecordedResult(result, c.options, c.hpwl, c.iterations);
  expectInvariants(before);

  if (movableCount() < kMinCellsForQualityChecks) {
    return;
  }
  // Spreading costs wirelength, but not much more than the clumped initial
  // placement, and far less than ignoring the nets.
  EXPECT_LT(result.hpwl, 2 * initial_hpwl);
  EXPECT_LT(result.hpwl, 0.5 * randomSpreadHpwl());
  expectConvergencePath(result);
}

INSTANTIATE_TEST_SUITE_P(Designs,
                         QorTest,
                         testing::ValuesIn(qorCases()),
                         [](const testing::TestParamInfo<QorCase>& info) {
                           return info.param.name;
                         });

// ---------------------------------------------------------------------------
// Determinism.

TEST_F(NesterovPlaceTest, SameInputGivesTheSamePlacement)
{
  ASSERT_NO_FATAL_FAILURE(load(kInsetCore));
  const PlaceOptions options = withDensity(0.6f, withoutInitialPlace());
  const std::vector<CellState> input = cells();

  placer().doPlace(1, options);
  const std::vector<CellState> first = cells();
  restore(input);
  placer().doPlace(1, options);

  EXPECT_EQ(cells(), first);
}

TEST_F(NesterovPlaceTest, ThreadCountDoesNotChangeThePlacement)
{
  ASSERT_NO_FATAL_FAILURE(load(kInsetCore));
  const PlaceOptions options = withDensity(0.6f, withoutInitialPlace());
  const std::vector<CellState> input = cells();

  placer().doPlace(1, options);
  const std::vector<CellState> single = cells();
  restore(input);
  placer().doPlace(8, options);

  EXPECT_EQ(cells(), single);
}

// ---------------------------------------------------------------------------
// Options.

// A target below what the cells need, whether just under or far under, is
// raised to the uniform density with a warning, and placement converges to it.
TEST_F(NesterovPlaceTest, TargetDensityBelowUtilizationIsRaised)
{
  ASSERT_NO_FATAL_FAILURE(
      load({"density_below_utilization.def", "nangate45.lef"}));
  const float uniform = placer().getUniformTargetDensity(uniformDensity(), 1);
  for (const float density : {0.6f, 0.001f}) {
    SCOPED_TRACE(density);
    ASSERT_LT(density, uniform);
    PlaceResult result;
    const std::string log
        = placeAndLog(withDensity(density, withoutInitialPlace()), &result);

    EXPECT_NE(log.find("GPL-0302"), std::string::npos);
    const std::optional<float> target = targetDensity(log);
    ASSERT_TRUE(target);
    // The log prints the target to four decimal places.
    EXPECT_NEAR(*target, uniform, 1e-4);
    EXPECT_EQ(result.stop, PlaceStop::kConverged);
    EXPECT_LE(result.overflow, PlaceOptions{}.overflow);
  }
}

// Uniform density targets the design's own utilization instead of the
// default 0.7.
TEST_F(NesterovPlaceTest, UniformDensityTargetsTheUtilization)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  const float utilization
      = placer().getUniformTargetDensity(uniformDensity(), 1);
  const std::string log = placeAndLog(uniformDensity());

  const std::optional<float> target = targetDensity(log);
  ASSERT_TRUE(target);
  EXPECT_GE(*target, utilization);
  EXPECT_LT(*target, PlaceOptions{}.density);
}

// Padding widens every cell, so the uniform density counts it. On gcd
// each site of padding per side adds about 0.2.
TEST_F(NesterovPlaceTest, UniformDensityIncludesPadding)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  std::vector<float> densities;
  for (const int pad : {0, 1, 2}) {
    PlaceOptions options = withoutInitialPlace();
    options.padLeft = pad;
    options.padRight = pad;
    densities.push_back(placer().getUniformTargetDensity(options, 1));
  }

  EXPECT_NEAR(densities[0], 0.650f, 0.001f);
  EXPECT_NEAR(densities[1], 0.850f, 0.001f);
  EXPECT_NEAR(densities[2], 1.030f, 0.001f);
}

TEST_F(NesterovPlaceTest, BinGridCountIsUsed)
{
  ASSERT_NO_FATAL_FAILURE(load({"one_movable_cell.def", "sky130hd.lef"}));
  PlaceResult result;
  const std::string log = placeAndLog(coarseBins(), &result);

  EXPECT_TRUE(std::regex_search(
      log, std::regex(R"(Bin count \(X, Y\):\s+64\s*,\s*64)")))
      << log;
  // The looser 0.2 overflow target lets the run stop above the default 0.1.
  EXPECT_GT(result.overflow, PlaceOptions{}.overflow);
  EXPECT_LE(result.overflow, 0.2f);
}

// Cells stay out of a hard placement blockage, apart from the slight overlap
// global placement leaves for detailed placement to remove.
TEST_F(NesterovPlaceTest, CellsStayOutOfHardBlockages)
{
  ASSERT_NO_FATAL_FAILURE(load({"blockages.def", "nangate45.lef"}));
  placer().doPlace(1, withDensity(0.8f, withoutInitialPlace()));

  int hard = 0;
  for (odb::dbBlockage* blockage : block_->getBlockages()) {
    if (blockage->isSoft() || blockage->getMaxDensity() > 0) {
      continue;
    }
    ++hard;
    const odb::Rect area = blockage->getBBox()->getBox();
    EXPECT_LT(coveredArea(area), 0.02 * area.area());
  }
  EXPECT_EQ(hard, 1);
}

// A partial blockage caps the cell density under it near its max density.
// Ignoring the blockage here leaves it about 70% covered.
TEST_F(NesterovPlaceTest, PartialBlockageLimitsDensity)
{
  ASSERT_NO_FATAL_FAILURE(load({"blockages.def", "nangate45.lef"}));
  const PlaceOptions options = withDensity(0.8f, withoutInitialPlace());
  placer().doPlace(1, options);

  int partial = 0;
  for (odb::dbBlockage* blockage : block_->getBlockages()) {
    if (blockage->getMaxDensity() <= 0) {
      continue;
    }
    ++partial;
    const odb::Rect area = blockage->getBBox()->getBox();
    const double density = static_cast<double>(coveredArea(area)) / area.area();
    // Max density is a percentage.
    EXPECT_LT(density, blockage->getMaxDensity() / 100.0 + 0.05);
  }
  EXPECT_EQ(partial, 1);
}

// Every member of a placement cluster is placed with its center at the
// cluster's center, so the cluster moves as one cell; the other cells spread.
TEST_F(NesterovPlaceTest, ClusterMembersShareACenter)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  // The cells on one net: the driver and its ten loads.
  odb::dbNet* net = block_->findNet("_110_");
  ASSERT_NE(net, nullptr);
  Cluster cluster;
  for (odb::dbITerm* iterm : net->getITerms()) {
    cluster.push_back(iterm->getInst());
  }
  ASSERT_EQ(cluster.size(), 11);

  Replace replace = placer();
  replace.addPlacementCluster(cluster);
  const PlaceOptions options = withoutInitialPlace();
  const PlaceResult result = replace.doPlace(1, options);

  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
  const odb::Point center = cluster[0]->getBBox()->getBox().center();
  for (odb::dbInst* inst : cluster) {
    EXPECT_TRUE(inst->isPlaced()) << inst->getName();
    EXPECT_EQ(inst->getBBox()->getBox().center(), center) << inst->getName();
  }
  int at_center = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    at_center += inst->getBBox()->getBox().center() == center;
  }
  EXPECT_EQ(at_center, cluster.size());
}

// Members of an exclusive region are placed inside it. Other cells keep out
// of it, apart from the slight overlap global placement leaves for detailed
// placement to remove.
class RegionTest : public NesterovPlaceTest
{
 protected:
  // Adds exclusive regions on the left and right edges of the core, each
  // width_fraction of the core wide, and gives each the next cell_fraction of
  // the movable cell area, in instance order.
  void addRegions(const double width_fraction, const double cell_fraction)
  {
    const odb::Rect core = block_->getCoreArea();
    const int width = static_cast<int>(core.dx() * width_fraction);
    areas_ = {
        {core.xMin(), core.yMin(), core.xMin() + width, core.yMax()},
        {core.xMax() - width, core.yMin(), core.xMax(), core.yMax()},
    };
    for (const odb::Rect& area : areas_) {
      const std::string name = "region" + std::to_string(groups_.size());
      odb::dbRegion* region = odb::dbRegion::create(block_, name.c_str());
      region->setRegionType(odb::dbRegionType::EXCLUSIVE);
      odb::dbBox::create(region, area);
      groups_.push_back(odb::dbGroup::create(region, name.c_str()));
    }
    int64_t cell_area = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      cell_area += inst->isFixed() ? 0 : inst->getBBox()->getBox().area();
    }
    int64_t assigned = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->isFixed()) {
        continue;
      }
      const int part = static_cast<int>(assigned / (cell_fraction * cell_area));
      if (part < std::ssize(groups_)) {
        groups_[part]->addInst(inst);
      }
      assigned += inst->getBBox()->getBox().area();
    }
  }

  void placeAndCheck(const PlaceOptions& options)
  {
    PlaceResult result;
    const std::string log = placeAndLog(options, &result);

    EXPECT_EQ(result.stop, PlaceStop::kConverged);
    for (odb::dbGroup* group : groups_) {
      // Each region is placed on its own.
      const std::string finished
          = std::string("Region '") + group->getName() + "' placement finished";
      EXPECT_NE(log.find(finished), std::string::npos) << finished;
    }
    for (int i = 0; i < std::ssize(areas_); ++i) {
      SCOPED_TRACE(groups_[i]->getName());
      int64_t intruding = 0;
      for (odb::dbInst* inst : block_->getInsts()) {
        if (inst->isFixed()) {
          continue;
        }
        EXPECT_TRUE(inst->isPlaced()) << inst->getName();
        const odb::Rect box = inst->getBBox()->getBox();
        if (inst->getGroup() == groups_[i]) {
          EXPECT_TRUE(areas_[i].intersects(box.center())) << inst->getName();
        } else if (areas_[i].overlaps(box)) {
          intruding += areas_[i].intersect(box).area();
        }
      }
      EXPECT_LT(intruding, 0.02 * areas_[i].area());
    }
  }

  std::vector<odb::Rect> areas_;
  std::vector<odb::dbGroup*> groups_;
};

// Two regions each hold a third of the core and of the cells; the top level
// places the rest between them.
TEST_F(RegionTest, MembersStayInsideAndOthersOutside)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  addRegions(1.0 / 3, 1.0 / 3);
  placeAndCheck(PlaceOptions{});
}

// Every cell belongs to a region, so the top level has nothing to place.
TEST_F(RegionTest, RegionsHoldEveryCell)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  addRegions(0.45, 0.5);
  for (odb::dbInst* inst : block_->getInsts()) {
    ASSERT_TRUE(inst->isFixed() || inst->getGroup() != nullptr)
        << inst->getName();
  }
  placeAndCheck(withDensity(0.8f));
}

// Initial placement alone places every cell and pulls connected cells
// together; on gcd it ends near 0.16 of a random spread's HPWL.
TEST_F(NesterovPlaceTest, InitialPlaceFollowsTheNets)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  placer().doInitialPlace(1, PlaceOptions{});

  for (odb::dbInst* inst : block_->getInsts()) {
    EXPECT_TRUE(inst->isPlaced()) << inst->getName();
  }
  EXPECT_LT(hpwl(), 0.25 * randomSpreadHpwl());
}

// With -skip_io the nets to IO pins are ignored, so moving the pins does not
// move any cell.
TEST_F(NesterovPlaceTest, SkipIoIgnoresPinLocations)
{
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  const std::vector<CellState> input = cells();
  placer().doPlace(1, skipIo());
  const std::vector<CellState> placed = cells();

  restore(input);
  // Reflect every pin through the die center.
  const odb::Rect die = block_->getDieArea();
  for (odb::dbBTerm* bterm : block_->getBTerms()) {
    for (odb::dbBPin* pin : bterm->getBPins()) {
      std::vector<std::pair<odb::dbTechLayer*, odb::Rect>> shapes;
      for (odb::dbBox* box : pin->getBoxes()) {
        shapes.emplace_back(box->getTechLayer(), box->getBox());
      }
      for (auto it = pin->getBoxes().begin(); it != pin->getBoxes().end();) {
        odb::dbBox* box = *it;
        ++it;
        odb::dbBox::destroy(box);
      }
      for (const auto& [layer, r] : shapes) {
        odb::dbBox::create(pin,
                           layer,
                           die.xMax() + die.xMin() - r.xMax(),
                           die.yMax() + die.yMin() - r.yMax(),
                           die.xMax() + die.xMin() - r.xMin(),
                           die.yMax() + die.yMin() - r.yMin());
      }
    }
  }
  placer().doPlace(1, skipIo());

  EXPECT_EQ(cells(), placed);
}

// The density penalty ramp slows in proportion to the HPWL change over the
// reference HPWL. A reference far below the design's HPWL eases the ramp at
// some iterations; by default this design's penalty always grows at the
// full rate.
TEST_F(NesterovPlaceTest, ReferenceHpwlEasesThePenaltyRamp)
{
  auto slowestGrowth = [](const PlaceResult& result) {
    float slowest = INFINITY;
    for (int i = 1; i < std::ssize(result.trace); ++i) {
      slowest = std::min(slowest,
                         result.trace[i].density_penalty
                             / result.trace[i - 1].density_penalty);
    }
    return slowest;
  };
  ASSERT_NO_FATAL_FAILURE(load(kGcd));
  const std::vector<CellState> input = cells();
  const PlaceResult by_default = placer().doPlace(1, withoutInitialPlace());
  restore(input);
  const PlaceResult with_reference = placer().doPlace(1, referenceHpwl());

  EXPECT_LT(slowestGrowth(with_reference), 1.0f);
  EXPECT_GT(slowestGrowth(by_default), 1.0f);
}

}  // namespace
}  // namespace gpl
