// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Setup repairs that need more than one threshold voltage or a routed
// design, on gcd in ASAP7 with its R, L and SL VT flavors.

#include <map>
#include <string>
#include <vector>

#include "RszDesignFixture.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "utl/Logger.h"

namespace rsz {
namespace {

using testing::HasSubstr;

class SetupAsap7Test : public RszDesignFixture
{
 protected:
  void loadGcd(const char* def_file, const double period)
  {
    loadAsap7();
    readDefDesign(def_file);
    setIoDelays(
        makeClock("clk", period, "core_clock"), period * 0.2, period * 0.2);
  }

  void repairAndCheck(const SetupArgs& args)
  {
    const float wns_before = wns();
    const float tns_before = tns();
    ASSERT_LT(wns_before, 0.0);
    const LogicSignature before = logicSignature();
    repairSetup(args);
    EXPECT_GE(wns(), wns_before);
    EXPECT_GT(tns(), tns_before);
    EXPECT_EQ(logicSignature(), before);
  }
};

TEST_F(SetupAsap7Test, CriticalVtSwapLowersVt)
{
  loadGcd("gcd_asap7_placed.def", 180);
  estimatePlacement();
  const int insts_before = instCount();
  const int slvt_before = countMasters("_SL");
  repairAndCheck({.phases = "CRIT_VT_SWAP"});
  EXPECT_GT(countMasters("_SL"), slvt_before);
  EXPECT_EQ(instCount(), insts_before);
}

// The only failing path ends at a register whose output is unused, so no
// driver on it can be swapped.
TEST_F(SetupAsap7Test, CaptureVtSwapShortensSetupTime)
{
  loadAsap7({"INVBUF", "SIMPLE", "SEQ"});
  makeEmptyDesign(20, 20);
  makePort("clk", odb::dbIoType::INPUT);
  makePort("d", odb::dbIoType::INPUT);
  makeCell("cap", "DFFHQNx1_ASAP7_75t_R", 5, 5, {{"CLK", "clk"}, {"D", "d"}});
  setIoDelays(makeClock("clk", 100), 95, 0);
  estimatePlacement();
  const float slack_before = slack("cap/D");
  ASSERT_LT(slack_before, 0.0);
  repairSetup({.phases = "CAPTURE_VT_SWAP"});
  EXPECT_NE(masterOf("cap"), "DFFHQNx1_ASAP7_75t_R");
  EXPECT_GT(slack("cap/D"), slack_before);
}

TEST_F(SetupAsap7Test, VtSwapMoveKeepsInstances)
{
  loadGcd("gcd_asap7_placed.def", 180);
  estimatePlacement();
  const int insts_before = instCount();
  repairAndCheck({
      .phases = "LEGACY",
      .sequence = {MoveType::kVtSwap},
      .repair_tns = 1.0,
      .max_passes = 20,
      .skip_last_gasp = true,
      .skip_crit_vt_swap = true,
  });
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_GT(countMasters("_SL"), 0);
}

TEST_F(SetupAsap7Test, ReroutePhaseUsesFasterLayers)
{
  loadGcd("gcd_asap7_placed_sparse.def", 220);
  estimateGlobalRouting(2, 6);
  const int insts_before = instCount();
  repairAndCheck(
      {.phases = "REROUTE", .repair_tns = 0.1, .skip_crit_vt_swap = true});
  EXPECT_EQ(instCount(), insts_before);
}

TEST_F(SetupAsap7Test, RerouteMoveRunsInLegacyPhase)
{
  loadGcd("gcd_asap7_placed_sparse.def", 220);
  estimateGlobalRouting(2, 6);
  repairAndCheck({
      .phases = "LEGACY",
      .sequence = {MoveType::kReroute},
      .repair_tns = 0.1,
      .max_passes = 100,
      .skip_last_gasp = true,
      .skip_crit_vt_swap = true,
  });
}

// === PARALLEL_EVAL =========================================================

TEST_F(SetupAsap7Test, ParallelEvalRunsEveryMtMove)
{
  loadGcd("gcd_asap7_placed.def", 220);
  estimatePlacement();
  repairAndCheck({.phases = "PARALLEL_EVAL",
                  .sequence = {MoveType::kSizeUp,
                               MoveType::kBuffer,
                               MoveType::kSplitLoad,
                               MoveType::kSizeDownFanout,
                               MoveType::kUnbuffer,
                               MoveType::kSwapPins,},
                  .max_iterations = 4,
                  .verbose = true,});
}

TEST_F(SetupAsap7Test, ParallelEvalVtSwapKeepsInstances)
{
  loadGcd("gcd_asap7_placed.def", 220);
  estimatePlacement();
  const int insts_before = instCount();
  repairAndCheck({
      .phases = "PARALLEL_EVAL",
      .sequence = {MoveType::kVtSwap},
      .max_iterations = 2,
      .verbose = true,
  });
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_GT(countMasters("_SL") + countMasters("_L"), 0);
}

TEST_F(SetupAsap7Test, ParallelEvalDefaultMovesWithLowEffort)
{
  loadGcd("gcd_asap7_placed.def", 220);
  estimatePlacement();
  repairAndCheck({.phases = "PARALLEL_EVAL", .effort = RepairEffort::kLow});
}

TEST_F(SetupAsap7Test, ParallelEvalTailImprovesOnLowEffort)
{
  loadGcd("gcd_asap7_placed.def", 220);
  estimatePlacement();
  repairAndCheck({.phases = "PARALLEL_EVAL", .effort = RepairEffort::kLow});
  const float low_effort_wns = wns();
  repairSetup({.phases = "PARALLEL_EVAL", .effort = RepairEffort::kHigh});
  EXPECT_GE(wns(), low_effort_wns);
}

// A reg2reg repair has no reason to swap cells that no register drives, even
// where late inputs make the paths through them the worst of the design.
TEST_F(SetupAsap7Test, PathGroupLimitsCriticalVtSwap)
{
  loadAsap7();
  readDefDesign("gcd_asap7_placed.def");
  setIoDelays(makeClock("clk", 180, "core_clock"), 150, 20);
  estimatePlacement();
  const std::string group = resizer_.resolvePathGroup("reg2reg");
  ASSERT_EQ(group, "reg2reg");
  const LogicSignature before = logicSignature();
  const float wns_before = wns();
  repairSetup({.phases = "CRIT_VT_SWAP", .path_group = group});
  const int group_swaps = countMasters("_SL");
  EXPECT_GT(group_swaps, 0);
  EXPECT_GE(wns(), wns_before);
  EXPECT_EQ(logicSignature(), before);
  // Without the group the sweep reaches the input paths as well.
  repairSetup({.phases = "CRIT_VT_SWAP"});
  EXPECT_GT(countMasters("_SL"), group_swaps);
}

TEST_F(SetupAsap7Test, DebugKeepsVtSwapResult)
{
  loadGcd("gcd_asap7_placed.def", 220);
  estimatePlacement();
  expectDebugKeepsResult(
      {
          "swap_crit_vt",
          "vt_swap_move",
          "path_group",
          "size_down_fanout_move",
          "size_up_move",
      },
      [this] {
        repairSetup({
            .phases = "LEGACY CRIT_VT_SWAP",
            .repair_tns = 0.1,
            .max_passes = 5,
        });
      });
}

// The divider drives a generated clock, so a slower or later cell there moves
// every edge of that clock: Its path must close without breaking the others.
TEST_F(SetupAsap7Test, ParallelEvalHandlesGeneratedClocks)
{
  loadAsap7({"INVBUF", "SIMPLE", "SEQ"});
  makeEmptyDesign(40, 40);
  makePort("clk", odb::dbIoType::INPUT);
  makeCell("div",
           "DFFHQNx1_ASAP7_75t_R",
           5,
           5,
           {{"CLK", "clk"}, {"D", "divb"}, {"QN", "divn"}});
  makeCell("dinv", "INVx1_ASAP7_75t_R", 7, 5, {{"A", "divn"}, {"Y", "divb"}});
  makeCell("launch",
           "DFFHQNx1_ASAP7_75t_R",
           5,
           10,
           {{"CLK", "divn"}, {"D", "loop"}, {"QN", "n0"}});
  for (int i = 0; i < 6; ++i) {
    makeCell(
        "i" + std::to_string(i),
        "INVx1_ASAP7_75t_R",
        7 + 2 * i,
        10,
        {{"A", "n" + std::to_string(i)}, {"Y", "n" + std::to_string(i + 1)}});
  }
  makeCell("capture",
           "DFFHQNx1_ASAP7_75t_R",
           20,
           10,
           {{"CLK", "divn"}, {"D", "n6"}, {"QN", "loop"}});
  makeClock("clk", 40);
  sta::PinSet clock_pins(network_);
  clock_pins.insert(pin("div/QN"));
  sta::Clock* master = sta_->cmdMode()->sdc()->findClock("clk");
  sta_->makeGeneratedClock("div_clk",
                           clock_pins,
                           /*add_to_pins=*/false,
                           /*src_pin=*/network_->findPin("clk"),
                           /*master_clk=*/master,
                           /*divide_by=*/2,
                           /*multiply_by=*/0,
                           /*duty_cycle=*/0.0,
                           /*invert=*/false,
                           /*combinational=*/false,
                           /*edges=*/{},
                           /*edge_shifts=*/{},
                           /*comment=*/"",
                           sta_->cmdMode());
  sta_->setPropagatedClock(sta_->cmdMode()->sdc()->findClock("div_clk"),
                           sta_->cmdMode());
  estimatePlacement();
  repairAndCheck({
      .phases = "PARALLEL_EVAL",
      .sequence = {MoveType::kVtSwap, MoveType::kSizeUp},
  });
  EXPECT_EQ(masterOf("div"), "DFFHQNx1_ASAP7_75t_R");
}

// === repair_power ==========================================================

TEST_F(SetupAsap7Test, RepairPowerRaisesVtWithinSlack)
{
  loadGcd("gcd_asap7_placed.def", 400);
  // Start from super low VT cells everywhere.
  for (odb::dbInst* inst : block_->getInsts()) {
    std::string name = inst->getMaster()->getName();
    if (name.ends_with("_R")) {
      name.replace(name.size() - 1, 1, "SL");
      inst->swapMaster(db_->findMaster(name.c_str()));
    }
  }
  estimatePlacement();
  ASSERT_GT(wns(), 0.0);
  const int slvt_before = countMasters("_SL");
  const LogicSignature before = logicSignature();
  resizer_.repairPower(/*setup_margin=*/0.0,
                       /*hold_margin=*/userTime(1),
                       /*verbose=*/true);
  EXPECT_LT(countMasters("_SL"), slvt_before);
  EXPECT_GE(wns(), 0.0);
  EXPECT_EQ(logicSignature(), before);
}

// Every buffer in the library has a VT and a footprint to choose from.
TEST_F(SetupAsap7Test, HoldBuffersUseTheLeastLeakyVt)
{
  loadGcd("gcd_asap7_placed.def", 1000);
  estimatePlacement();
  const float hold_before = wns(sta::MinMax::min());
  const int slvt_before = countMasters("_SL");
  const LogicSignature before = logicSignature();
  resizer_.repairHold(/*setup_margin=*/0.0,
                      /*hold_margin=*/hold_before + userTime(10),
                      /*allow_setup_violations=*/false,
                      /*max_buffer_percent=*/1.0,
                      /*max_passes=*/1000,
                      /*max_iterations=*/-1,
                      /*match_cell_footprint=*/false,
                      /*verbose=*/true,
                      /*path_group=*/"");
  EXPECT_GT(resizer_.holdBufferCount(), 0);
  EXPECT_GT(wns(sta::MinMax::min()), hold_before);
  EXPECT_EQ(countMasters("_SL"), slvt_before);
  EXPECT_EQ(logicSignature(), before);
}

// === repair_design =========================================================

TEST_F(SetupAsap7Test, RepairDesignReroutesResistiveNets)
{
  loadGcd("gcd_asap7_placed_sparse.def", 220);
  estimateGlobalRouting(2, 6);
  logger_.setDebugLevel(utl::RSZ, "reroute", 1);
  const float tns_before = tns();
  const LogicSignature before = logicSignature();
  repairDesign(/*max_wire_length_um=*/0.0,
               /*pre_placement=*/false,
               /*verbose=*/true,
               /*reroute=*/true);
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(SetupAsap7Test, VtUsageCountsEveryFlavor)
{
  loadGcd("gcd_asap7_placed.def", 180);
  estimatePlacement();
  repairSetup({.phases = "CRIT_VT_SWAP"});
  const std::vector<VTUsage> usage = resizer_.vtUsage(block_->getTopModule());
  ASSERT_FALSE(usage.empty());
  logger_.redirectStringBegin();
  resizer_.reportVTUsage(block_->getTopModule(),
                         /*vt_order=*/{},
                         /*activity_weighted=*/false,
                         /*verbose=*/true);
  EXPECT_THAT(logger_.redirectStringEnd(), HasSubstr("SL"));
}

}  // namespace
}  // namespace rsz
