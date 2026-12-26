// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <utility>
#include <vector>

#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "dr/FlexDR.h"
#include "frBaseTypes.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"

namespace drt {
namespace {

constexpr frUInt4 kShapeCost = 8;
constexpr frUInt4 kMarkerCost = 32;

void expectArgsEq(const FlexDR::SearchRepairArgs& actual,
                  const FlexDR::SearchRepairArgs& expected)
{
  EXPECT_EQ(actual.size, expected.size);
  EXPECT_EQ(actual.offset, expected.offset);
  EXPECT_EQ(actual.mazeEndIter, expected.mazeEndIter);
  EXPECT_EQ(actual.workerDRCCost, expected.workerDRCCost);
  EXPECT_EQ(actual.workerMarkerCost, expected.workerMarkerCost);
  EXPECT_EQ(actual.workerFixedShapeCost, expected.workerFixedShapeCost);
  EXPECT_FLOAT_EQ(actual.workerMarkerDecay, expected.workerMarkerDecay);
  EXPECT_EQ(actual.ripupMode, expected.ripupMode);
  EXPECT_EQ(actual.followGuide, expected.followGuide);
}

struct TraceRunner
{
  const std::vector<FlexDR::SearchRepairArgs> table
      = FlexDR::strategy(kShapeCost, kMarkerCost);
  FlexDRFlow flow;
  int iter{0};
  int current_drvs{0};

  explicit TraceRunner(const int post_it0_drvs,
                       const bool unidir = false,
                       const bool adaptive_enabled = true)
  {
    flow.configure(kShapeCost, kMarkerCost, unidir, adaptive_enabled);
    const auto it0_args = flow.nextArgs(/*iter=*/0, /*num_violations=*/0);
    EXPECT_TRUE(it0_args.has_value());
    if (it0_args.has_value()) {
      expectArgsEq(*it0_args, table[0]);
      flow.determineNextFlow({.num_violations = 0, .args = *it0_args});
      flow.recordIteration(/*iter=*/0, *it0_args, post_it0_drvs);
    }
    iter = 1;
    current_drvs = post_it0_drvs;
  }

  void expectStep(const FlexDR::SearchRepairArgs& expected,
                  const int post_step_drvs = 0)
  {
    const auto actual = flow.nextArgs(iter, current_drvs);
    ASSERT_TRUE(actual.has_value()) << "at iter " << iter;
    // Window offsets must stay in (-size, 0]; offset <= -size makes
    // optimizationFlow add a duplicate 1-gcell worker strip at the die edge.
    EXPECT_GT(actual->offset, -actual->size) << "at iter " << iter;
    EXPECT_LE(actual->offset, 0) << "at iter " << iter;
    expectArgsEq(*actual, expected);
    const auto state = flow.determineNextFlow(
        {.num_violations = current_drvs, .args = *actual});
    if (state == FlexDRFlow::State::GUIDES
        || state == FlexDRFlow::State::STUBBORN) {
      flow.setLastIterationEffective(post_step_drvs < current_drvs);
    }
    flow.recordIteration(iter, *actual, post_step_drvs);
    current_drvs = post_step_drvs;
    ++iter;
  }
};

TEST(AdaptiveStrategyTest, UnidirStubbornThresholdLowersAndRestoresPrivately)
{
  const auto table = FlexDR::strategy(kShapeCost, kMarkerCost);

  // Small design (< kMinInitialDrvs) keeps default threshold 100.
  FlexDRFlow small_design_flow;
  small_design_flow.configure(
      kShapeCost, kMarkerCost, /*has_unidir_layer=*/true);
  small_design_flow.recordIteration(
      /*iter=*/0, table[0], FlexDRFlow::kMinInitialDrvs - 1);
  EXPECT_EQ(small_design_flow.determineNextFlow(
                {.num_violations = 50, .args = table[3]}),
            FlexDRFlow::State::GUIDES);

  // Slow reduction before iteration 3 (iter = 2) keeps lowered threshold 15.
  FlexDRFlow early_slow_flow;
  early_slow_flow.configure(kShapeCost, kMarkerCost, /*has_unidir_layer=*/true);
  for (const auto [it, post_drvs] :
       std::vector<std::pair<int, int>>{{0, 1000}, {1, 80}, {2, 70}}) {
    early_slow_flow.recordIteration(it, table[it], post_drvs);
  }
  EXPECT_EQ(early_slow_flow.determineNextFlow(
                {.num_violations = 70, .args = table[3]}),
            FlexDRFlow::State::OPTIMIZATION);

  // Large unidir trace lowers threshold to 15 at iter=0 and restores to 100
  // once iter >= 3 drops by < 40%.
  FlexDRFlow unidir_flow;
  unidir_flow.configure(kShapeCost, kMarkerCost, /*has_unidir_layer=*/true);
  const std::vector<int> trace_drvs = {274632, 42402, 1642, 124, 51, 35};
  for (int it = 0; it < static_cast<int>(trace_drvs.size()); ++it) {
    const int post_drvs = trace_drvs[it];
    unidir_flow.recordIteration(it, table[it], post_drvs);
    if (it == 4) {
      // 124 -> 51 is a 58.9% reduction (>= 40%), so threshold stays at 15.
      EXPECT_EQ(unidir_flow.determineNextFlow(
                    {.num_violations = post_drvs, .args = table[5]}),
                FlexDRFlow::State::OPTIMIZATION);
      EXPECT_EQ(unidir_flow.determineNextFlow(
                    {.num_violations = 15, .args = table[5]}),
                FlexDRFlow::State::GUIDES);
    } else if (it == 5) {
      // 51 -> 35 is a 31.4% reduction (< 40%), restoring threshold to 100.
      EXPECT_EQ(unidir_flow.determineNextFlow(
                    {.num_violations = post_drvs, .args = table[6]}),
                FlexDRFlow::State::GUIDES);
    }
  }
}

TEST(AdaptiveStrategyTest, StopsOnZeroDrvsOrEndOfTable)
{
  TraceRunner runner(1000);
  EXPECT_FALSE(
      runner.flow.nextArgs(/*iter=*/1, /*num_violations=*/0).has_value());
  EXPECT_FALSE(
      runner.flow.nextArgs(runner.flow.maxIterations(), /*num_violations=*/10)
          .has_value());
}

TEST(AdaptiveStrategyTest, SmallDesignsFollowDefaultStrategyAcrossAllPdks)
{
  for (const bool unidir : {false, true}) {
    TraceRunner runner(FlexDRFlow::kMinInitialDrvs - 1, unidir);
    for (size_t i = 1; i < runner.table.size(); ++i) {
      runner.expectStep(runner.table[i], /*post_step_drvs=*/5);
    }
    EXPECT_FALSE(
        runner.flow.nextArgs(runner.iter, /*num_violations=*/5).has_value());

    // Resumed run with no iter=0 history also follows default_strategy[iter]
    // across every row of the default table.
    FlexDRFlow resumed_flow;
    resumed_flow.configure(
        kShapeCost, kMarkerCost, unidir, /*adaptive_enabled=*/false);
    for (size_t i = 0; i < runner.table.size(); ++i) {
      const auto resumed
          = resumed_flow.nextArgs(static_cast<int>(i), /*num_violations=*/50);
      ASSERT_TRUE(resumed.has_value()) << "at iter " << i;
      expectArgsEq(*resumed, runner.table[i]);
    }
    EXPECT_FALSE(resumed_flow
                     .nextArgs(static_cast<int>(runner.table.size()),
                               /*num_violations=*/50)
                     .has_value());
  }
}

TEST(AdaptiveStrategyTest,
     HasUnidirRoutingLayerRespectsRoutingRangeAndLayerType)
{
  EXPECT_FALSE(FlexDR::hasUnidirRoutingLayer(nullptr, 2, 6));

  odb::dbDatabase* db = odb::dbDatabase::create();
  odb::dbTech* db_tech = odb::dbTech::create(db, "test_tech");
  frTechObject tech;

  auto add_layer = [&](const char* name,
                       const odb::dbTechLayerType type,
                       const frLayerNum lnum,
                       const bool unidir) {
    odb::dbTechLayer* db_layer = odb::dbTechLayer::create(db_tech, name, type);
    auto layer = std::make_unique<frLayer>();
    layer->setDbLayer(db_layer);
    layer->setLayerNum(lnum);
    layer->setUnidirectional(unidir);
    tech.addLayer(std::move(layer));
  };

  // M1 (unidir, below range), M2 (bidir), V2 (unidir cut, inside range),
  // M3 (bidir), M4 (bidir), M5 (unidir, above range).
  add_layer("M1", odb::dbTechLayerType::ROUTING, 2, /*unidir=*/true);
  add_layer("M2", odb::dbTechLayerType::ROUTING, 4, /*unidir=*/false);
  add_layer("V2", odb::dbTechLayerType::CUT, 5, /*unidir=*/true);
  add_layer("M3", odb::dbTechLayerType::ROUTING, 6, /*unidir=*/false);
  add_layer("M4", odb::dbTechLayerType::ROUTING, 8, /*unidir=*/false);
  add_layer("M5", odb::dbTechLayerType::ROUTING, 10, /*unidir=*/true);

  // Range [4, 8] excludes M1 (2) and M5 (10) and ignores cut layer V2 (5).
  EXPECT_FALSE(FlexDR::hasUnidirRoutingLayer(&tech, 4, 8));
  // Expanding to include M1 (2) or M5 (10) on the boundary returns true.
  EXPECT_TRUE(FlexDR::hasUnidirRoutingLayer(&tech, 2, 8));
  EXPECT_TRUE(FlexDR::hasUnidirRoutingLayer(&tech, 4, 10));

  odb::dbDatabase::destroy(db);
}

TEST(AdaptiveStrategyTest, UnidirSkipsResetRowsWhileConvergingAndStopsAtEnd)
{
  TraceRunner runner(4500, /*unidir=*/true);
  // Iteration 1 runs table[1] (shifted RipUpMode::ALL); iteration 2 skips
  // table[2] and steps through DRC rows while DRVs strictly decrease.
  runner.expectStep(runner.table[1], /*post_step_drvs=*/1500);
  int drvs = 1400;
  for (size_t idx = 3; idx < runner.table.size(); ++idx) {
    if (runner.table[idx].ripupMode != RipUpMode::DRC) {
      continue;
    }
    drvs -= 10;
    runner.expectStep(runner.table[idx], drvs);
  }
  // Once the cursor reaches the end of the table, nextArgs returns nullopt
  // instead of repeating row 64.
  EXPECT_FALSE(runner.flow.nextArgs(runner.iter, drvs).has_value());
}

TEST(AdaptiveStrategyTest, UnidirAllowsEscapeRowsOnStall)
{
  TraceRunner runner(4500, /*unidir=*/true);
  runner.expectStep(runner.table[1], /*post_step_drvs=*/1500);
  // Step through table[3..14] making progress.
  int drvs = 1400;
  for (size_t idx = 3; idx <= 14; ++idx) {
    drvs -= 20;
    runner.expectStep(runner.table[idx], drvs);
  }
  // Stall on table[15] and table[16] (stagnant_steps reaches 2).
  runner.expectStep(runner.table[15], drvs);
  runner.expectStep(runner.table[16], drvs);
  // On stall, table[17] (RipUpMode::ALL) is NOT skipped.
  runner.expectStep(runner.table[17], drvs - 50);
  // Progress resumes -> continues to table[18].
  runner.expectStep(runner.table[18], 0);

  // An early stall (at rows 4..5) still walks intermediate DRC rows 6..16
  // (preserving the default table's cost ramp) before reaching row 17 (ALL).
  TraceRunner early_stall(4500, /*unidir=*/true);
  early_stall.expectStep(early_stall.table[1], /*post_step_drvs=*/1500);
  early_stall.expectStep(early_stall.table[3], /*post_step_drvs=*/1400);
  early_stall.expectStep(early_stall.table[4], /*post_step_drvs=*/1400);
  early_stall.expectStep(early_stall.table[5], /*post_step_drvs=*/1400);
  for (size_t idx = 6; idx <= 16; ++idx) {
    early_stall.expectStep(early_stall.table[idx], /*post_step_drvs=*/1400);
  }
  early_stall.expectStep(early_stall.table[17], /*post_step_drvs=*/0);
}

TEST(AdaptiveStrategyTest, SkippedIterationCountsAsStallAndReachesDeepNeardrc)
{
  // Mirrors real FlexDR::searchRepair() behavior: setLastIterationEffective()
  // is called only for GUIDES and STUBBORN, never for OPTIMIZATION or SKIP.
  // A design stuck at 3 DRVs that only clears on a deep NEARDRC pass
  // (mazeEndIter >= 16, default_strategy[44]) must NOT freeze in SKIP.
  FlexDRFlow flow;
  flow.configure(kShapeCost, kMarkerCost, /*has_unidir_layer=*/false);
  int drvs = 0;
  bool saw_skip = false;
  bool cleared = false;

  for (int it = 0; it < flow.maxIterations(); ++it) {
    const auto args = flow.nextArgs(it, drvs);
    ASSERT_TRUE(args.has_value()) << "stopped unexpectedly at iter " << it;
    const auto state
        = flow.determineNextFlow({.num_violations = drvs, .args = *args});
    if (state == FlexDRFlow::State::SKIP) {
      saw_skip = true;
    } else {
      int next_drvs = drvs;
      if (it == 0) {
        next_drvs = 5000;
      } else if (it == 1) {
        next_drvs = 3;
      } else if (args->ripupMode == RipUpMode::NEARDRC
                 && args->mazeEndIter >= 16) {
        next_drvs = 0;
      }
      if (state == FlexDRFlow::State::GUIDES
          || state == FlexDRFlow::State::STUBBORN) {
        flow.setLastIterationEffective(next_drvs < drvs);
      }
      drvs = next_drvs;
    }
    flow.recordIteration(it, *args, drvs);
    if (drvs == 0) {
      cleared = true;
      break;
    }
  }

  EXPECT_TRUE(saw_skip);
  EXPECT_TRUE(cleared);
  EXPECT_EQ(drvs, 0);
}

TEST(AdaptiveStrategyTest,
     BidirectionalLargeDesignUsesTargetedDrcAndEscalatesOnStall)
{
  TraceRunner runner(5000);
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 5,
                                             .offset = 0,
                                             .mazeEndIter = 3,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    60);
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 3,
                                             .offset = -2,
                                             .mazeEndIter = 3,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    20);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 3,
                               .offset = -2,
                               .mazeEndIter = 3,
                               .workerDRCCost = kShapeCost,
                               .workerMarkerCost = kMarkerCost,
                               .workerFixedShapeCost = 2 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      20);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -4,
                               .mazeEndIter = 8,
                               .workerDRCCost = 4 * kShapeCost,
                               .workerMarkerCost = kMarkerCost,
                               .workerFixedShapeCost = 4 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      20);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 9,
                               .offset = -5,
                               .mazeEndIter = 8,
                               .workerDRCCost = 32 * kShapeCost,
                               .workerMarkerCost = 8 * kMarkerCost,
                               .workerFixedShapeCost = 32 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      0);
}

TEST(AdaptiveStrategyTest, HighDrvRegimeSlowProgressAnd11x11Escalation)
{
  TraceRunner runner(5000);
  // it=1: targeted 5x5 DRC (5000 -> 1200).
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 5,
                                             .offset = 0,
                                             .mazeEndIter = 3,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    1200);
  // it=2: > 80 DRVs with >= 50% reduction takes 5x5 mazeEndIter=4 DRC.
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 5,
                                             .offset = -2,
                                             .mazeEndIter = 4,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    400);
  // it=3: drvs > 100 with healthy progress (66.7% >= 15%) uses 5x5 DRC.
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -3,
                               .mazeEndIter = 6,
                               .workerDRCCost = kShapeCost,
                               .workerMarkerCost = kShapeCost,
                               .workerFixedShapeCost = 2 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      380);
  // it=4: slow progress (400 -> 380, 5% < 15%) switches to 7x7 NEARDRC.
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 7,
                               .offset = -4,
                               .mazeEndIter = 8,
                               .workerDRCCost = 8 * kShapeCost,
                               .workerMarkerCost = 2 * kMarkerCost,
                               .workerFixedShapeCost = 8 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      380);
  // it=5 (stagnant_steps == 1, improvement_rate == 0 < 15%): stays 7x7 NEARDRC.
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 7,
                               .offset = -5,
                               .mazeEndIter = 8,
                               .workerDRCCost = 8 * kShapeCost,
                               .workerMarkerCost = 2 * kMarkerCost,
                               .workerFixedShapeCost = 8 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      380);
  // it=6..8 (stagnant_steps == 2..4): escalates 9x9 -> 11x11 (64x/128x).
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 9,
                               .offset = -6,
                               .mazeEndIter = 8,
                               .workerDRCCost = 32 * kShapeCost,
                               .workerMarkerCost = 8 * kMarkerCost,
                               .workerFixedShapeCost = 32 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      380);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 11,
                               .offset = -7,
                               .mazeEndIter = 12,
                               .workerDRCCost = 64 * kShapeCost,
                               .workerMarkerCost = 16 * kMarkerCost,
                               .workerFixedShapeCost = 64 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      380);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 11,
                               .offset = -8,
                               .mazeEndIter = 12,
                               .workerDRCCost = 128 * kShapeCost,
                               .workerMarkerCost = 32 * kMarkerCost,
                               .workerFixedShapeCost = 128 * kShapeCost,
                               .workerMarkerDecay = 0.995f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      0);
}

TEST(AdaptiveStrategyTest, ModeratePostIt1Regime500To599Rule)
{
  // Slow-progress branch when 500 <= history_drvs_[1] < 600 and drvs > 100.
  TraceRunner slow_runner(10904);
  slow_runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = 0,
                               .mazeEndIter = 3,
                               .workerDRCCost = kShapeCost,
                               .workerMarkerCost = kShapeCost,
                               .workerFixedShapeCost = kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = true},
      572);
  slow_runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -2,
                               .mazeEndIter = 4,
                               .workerDRCCost = 2 * kShapeCost,
                               .workerMarkerCost = 2 * kShapeCost,
                               .workerFixedShapeCost = 2 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = true},
      550);
  slow_runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 7,
                               .offset = -3,
                               .mazeEndIter = 8,
                               .workerDRCCost = 8 * kShapeCost,
                               .workerMarkerCost = 2 * kMarkerCost,
                               .workerFixedShapeCost = 8 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      0);

  // Normal progress through mid-DRV (85 DRVs) and endgame (5 DRVs).
  TraceRunner runner(10904);
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 5,
                                             .offset = 0,
                                             .mazeEndIter = 3,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    572);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -2,
                               .mazeEndIter = 4,
                               .workerDRCCost = 2 * kShapeCost,
                               .workerMarkerCost = 2 * kShapeCost,
                               .workerFixedShapeCost = 2 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = true},
      85);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -3,
                               .mazeEndIter = 6,
                               .workerDRCCost = 4 * kShapeCost,
                               .workerMarkerCost = kMarkerCost,
                               .workerFixedShapeCost = 4 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      5);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -4,
                               .mazeEndIter = 6,
                               .workerDRCCost = 4 * kShapeCost,
                               .workerMarkerCost = kMarkerCost,
                               .workerFixedShapeCost = 4 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      0);
}

TEST(AdaptiveStrategyTest, EndgameTailProgressionAndFallbackToDefaultRows30Plus)
{
  TraceRunner runner(5000);
  // it=1..2: reach 5 DRVs, then stall from it=2 onward.
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 5,
                                             .offset = 0,
                                             .mazeEndIter = 3,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    5);
  runner.expectStep(FlexDR::SearchRepairArgs{.size = 3,
                                             .offset = -2,
                                             .mazeEndIter = 3,
                                             .workerDRCCost = kShapeCost,
                                             .workerMarkerCost = kShapeCost,
                                             .workerFixedShapeCost = kShapeCost,
                                             .workerMarkerDecay = 0.950f,
                                             .ripupMode = RipUpMode::DRC,
                                             .followGuide = true},
                    5);
  // it=3 (stagnant_steps == 1): 5x5 DRC.
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -3,
                               .mazeEndIter = 8,
                               .workerDRCCost = 4 * kShapeCost,
                               .workerMarkerCost = kMarkerCost,
                               .workerFixedShapeCost = 4 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      5);
  // it=4..5 (stagnant_steps == 2..3): 5x5 NEARDRC -> 7x7 NEARDRC.
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 5,
                               .offset = -4,
                               .mazeEndIter = 8,
                               .workerDRCCost = 8 * kShapeCost,
                               .workerMarkerCost = 2 * kMarkerCost,
                               .workerFixedShapeCost = 8 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      5);
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 7,
                               .offset = -5,
                               .mazeEndIter = 8,
                               .workerDRCCost = 16 * kShapeCost,
                               .workerMarkerCost = 4 * kMarkerCost,
                               .workerFixedShapeCost = 16 * kShapeCost,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false},
      5);
  // it=6..8 (stagnant_steps == 4..6): 3x3 ALL pin-unboxing with offsets 0,-1,-2
  for (int phase = 0; phase < 3; ++phase) {
    runner.expectStep(
        FlexDR::SearchRepairArgs{.size = 3,
                                 .offset = -phase,
                                 .mazeEndIter = 12,
                                 .workerDRCCost = 8 * kShapeCost,
                                 .workerMarkerCost = 2 * kMarkerCost,
                                 .workerFixedShapeCost = 8 * kShapeCost,
                                 .workerMarkerDecay = 0.990f,
                                 .ripupMode = RipUpMode::ALL,
                                 .followGuide = false},
        5);
  }
  // it=9 (stagnant_steps == 7): 7x7 DRC cleanup.
  runner.expectStep(
      FlexDR::SearchRepairArgs{.size = 7,
                               .offset = -4,
                               .mazeEndIter = 8,
                               .workerDRCCost = 2 * kShapeCost,
                               .workerMarkerCost = kMarkerCost,
                               .workerFixedShapeCost = 3 * kShapeCost,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = false},
      5);
  // it=10..44 (stagnant_steps == 8..42): fallback through
  // default_strategy[30..64], then stop instead of repeating row 64.
  for (size_t row = 30; row < runner.table.size(); ++row) {
    runner.expectStep(runner.table[row], 5);
  }
  EXPECT_FALSE(
      runner.flow.nextArgs(runner.iter, /*num_violations=*/5).has_value());
}

TEST(AdaptiveStrategyTest, MidDrvStallTopsOutAt128xNearDrcAndSkips)
{
  // Pin the documented (10, 100] mid-DRV escalation cap: once a stuck design
  // reaches the 128x NEARDRC pass and both GUIDES and STUBBORN fail to reduce
  // DRVs, subsequent iterations keep emitting 128x NEARDRC (differing only in
  // offset) and stay in State::SKIP through the end of the table.
  FlexDRFlow flow;
  flow.configure(kShapeCost, kMarkerCost, /*has_unidir_layer=*/false);
  int drvs = 0;
  bool saw_32x = false;
  bool saw_64x = false;
  bool saw_128x_guides = false;
  bool saw_128x_stubborn = false;
  int skip_iters_at_128x = 0;

  for (int it = 0; it < flow.maxIterations(); ++it) {
    const auto args = flow.nextArgs(it, drvs);
    ASSERT_TRUE(args.has_value()) << "stopped unexpectedly at iter " << it;
    const auto state
        = flow.determineNextFlow({.num_violations = drvs, .args = *args});
    if (args->ripupMode == RipUpMode::NEARDRC) {
      if (args->workerDRCCost == 32 * kShapeCost) {
        saw_32x = true;
      } else if (args->workerDRCCost == 64 * kShapeCost) {
        saw_64x = true;
      } else if (args->workerDRCCost == 128 * kShapeCost) {
        if (state == FlexDRFlow::State::GUIDES) {
          saw_128x_guides = true;
        } else if (state == FlexDRFlow::State::STUBBORN) {
          saw_128x_stubborn = true;
        } else if (state == FlexDRFlow::State::SKIP) {
          ++skip_iters_at_128x;
        }
      }
    }
    const int next_drvs = (it == 0) ? 5000 : 13;
    if (state == FlexDRFlow::State::GUIDES
        || state == FlexDRFlow::State::STUBBORN) {
      flow.setLastIterationEffective(next_drvs < drvs);
    }
    drvs = next_drvs;
    flow.recordIteration(it, *args, drvs);
  }

  EXPECT_TRUE(saw_32x);
  EXPECT_TRUE(saw_64x);
  EXPECT_TRUE(saw_128x_guides);
  EXPECT_TRUE(saw_128x_stubborn);
  EXPECT_GT(skip_iters_at_128x, 0);
}

}  // namespace
}  // namespace drt
