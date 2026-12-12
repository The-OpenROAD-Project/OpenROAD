// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Global placement on designs of 17k to 312k instances, some with movable
// macros, checked against recorded QoR limits and the invariants a good
// placement satisfies instead of by diffing the placed DEF.

#include <cstdint>
#include <iterator>
#include <ostream>
#include <vector>

#include "gpl/Replace.h"
#include "gtest/gtest.h"
#include "nesterov_place_fixture.h"
#include "odb/db.h"
#include "odb/geom.h"

namespace gpl {
namespace {

// Placement gives the same result at any thread count; more threads only
// make the test faster.
constexpr int kThreads = 8;

// Largest share of the macro area that may overlap another macro; the
// macro designs measure 0.04-0.41%.
constexpr double kMaxMacroOverlap = 0.01;

struct LargeCase
{
  const char* name;
  Design design;
  // 0 keeps the default target density.
  float density = 0;
  // Recorded results; see NesterovPlaceTest::expectRecordedResult.
  int64_t hpwl;
  int iterations;
};

void PrintTo(const LargeCase& c, std::ostream* os)
{
  *os << c.name;
}

std::vector<LargeCase> largeCases()
{
  return {
      // Movable macros among standard cells, at a 0.7 target density.
      {
          .name = "Macro01",
          .design = nangate45("macro01.def", "bp_be_top_macro.lef"),
          .density = 0.7f,
          .hpwl = 9240444150,
          .iterations = 424,
      },
      {
          .name = "Macro02",
          .design = nangate45("macro02.def", "bp_fe_top_macro.lef"),
          .density = 0.7f,
          .hpwl = 4386098486,
          .iterations = 389,
      },
      {
          .name = "Macro03",
          .design = nangate45("macro03.def", "swerv_wrapper_macro.lef"),
          .density = 0.7f,
          .hpwl = 7902096968,
          .iterations = 464,
      },
      // Standard cells among fixed cells.
      {
          .name = "Medium01",
          .design = nangate45("medium01.def"),
          .hpwl = 766210971,
          .iterations = 455,
      },
      {
          .name = "Medium02",
          .design = nangate45("medium02.def"),
          .hpwl = 1273965022,
          .iterations = 461,
      },
      {
          .name = "Medium03",
          .design = nangate45("medium03.def"),
          .hpwl = 2331673132,
          .iterations = 509,
      },
      {
          .name = "Medium04",
          .design = nangate45("medium04.def"),
          .hpwl = 7885135402,
          .iterations = 473,
      },
      {
          .name = "Medium05",
          .design = nangate45("medium05.def", "RocketTile_macro.lef"),
          .hpwl = 1388664983,
          .iterations = 497,
      },
      {
          .name = "Medium06",
          .design = nangate45("medium06.def"),
          .hpwl = 738894246,
          .iterations = 425,
      },
      {
          .name = "Medium07",
          .design = nangate45("medium07.def", "bp_fe_top_macro.lef"),
          .hpwl = 4807178346,
          .iterations = 452,
      },
      // 275k and 313k movable standard cells, no fixed cells.
      {
          .name = "Large01",
          .design = nangate45("large01.def"),
          .hpwl = 10235326244,
          .iterations = 574,
      },
      {
          .name = "Large02",
          .design = nangate45("large02.def"),
          .hpwl = 8843203658,
          .iterations = 545,
      },
  };
}

class LargeDesignTest : public NesterovPlaceTest,
                        public testing::WithParamInterface<LargeCase>
{
 protected:
  std::vector<odb::dbInst*> macros() const
  {
    std::vector<odb::dbInst*> result;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->isBlock()) {
        result.push_back(inst);
      }
    }
    return result;
  }

  // Every macro is wholly in the core, and only a small share of the macro
  // area overlaps another macro.
  void expectMacrosPlaced() const
  {
    const std::vector<odb::dbInst*> placed = macros();
    const odb::Rect core = block_->getCoreArea();
    int64_t area = 0;
    int64_t overlap = 0;
    for (int i = 0; i < std::ssize(placed); ++i) {
      const odb::Rect box = placed[i]->getBBox()->getBox();
      EXPECT_TRUE(core.contains(box)) << placed[i]->getName();
      area += box.area();
      for (int j = i + 1; j < std::ssize(placed); ++j) {
        const odb::Rect other = placed[j]->getBBox()->getBox();
        if (box.overlaps(other)) {
          overlap += box.intersect(other).area();
        }
      }
    }
    EXPECT_LE(overlap, kMaxMacroOverlap * area)
        << "overlap is " << static_cast<double>(overlap) / area
        << " of the macro area";
  }
};

TEST_P(LargeDesignTest, PlacesWithinLimits)
{
  const LargeCase& c = GetParam();
  ASSERT_NO_FATAL_FAILURE(load(c.design));
  PlaceOptions options;
  if (c.density > 0) {
    options.density = c.density;
  }
  const std::vector<CellState> before = cells();

  const PlaceResult result = placer().doPlace(kThreads, options);

  expectRecordedResult(result, options, c.hpwl, c.iterations);
  expectInvariants(before);
  // Initial placement clumps these designs far more than small ones (final
  // HPWL is 1.6-15x the initial), so only the random spread bounds it: the
  // designs measure 1.2-6.2% of it.
  EXPECT_LT(result.hpwl, 0.1 * randomSpreadHpwl());
  expectConvergencePath(result);
  if (!macros().empty()) {
    expectMacrosPlaced();
  }
}

INSTANTIATE_TEST_SUITE_P(Designs,
                         LargeDesignTest,
                         testing::ValuesIn(largeCases()),
                         [](const testing::TestParamInfo<LargeCase>& info) {
                           return info.param.name;
                         });

// Parallel sums have the most terms to reorder on a large design.
TEST_F(NesterovPlaceTest, ThreadCountDoesNotChangeALargePlacement)
{
  ASSERT_NO_FATAL_FAILURE(load(nangate45("medium01.def")));
  const std::vector<CellState> input = cells();

  placer().doPlace(1, {});
  const std::vector<CellState> single = cells();
  restore(input);
  placer().doPlace(kThreads, {});

  EXPECT_EQ(cells(), single);
}

}  // namespace
}  // namespace gpl
