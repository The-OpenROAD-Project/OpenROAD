// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// repair_design, repair_clock_nets and repair_timing -hold on placed designs:
// each test creates one kind of electrical or hold violation and checks that
// the repair removes it without changing the logic function.

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "RszDesignFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "tst/logger_checks.h"
#include "utl/Logger.h"

namespace rsz {
namespace {

class RepairDesignFlowTest : public RszDesignFixture
{
 protected:
  // drvr/Q drives the D pins of `fanout` registers on a grid with 20 um pitch.
  void loadHighFanout(const int fanout, const char* driver = "DFF_X1")
  {
    loadNangate45();
    makeEmptyDesign(1000, 1000);
    makePort("clk", odb::dbIoType::INPUT);
    makeCell(
        "drvr", driver, 10, 10, {{"CK", "clk"}, {"D", "loop"}, {"Q", "n"}});
    makeCell("inv", "INV_X1", 14, 10, {{"A", "n"}, {"ZN", "loop"}});
    for (int i = 0; i < fanout; ++i) {
      makeCell("load" + std::to_string(i),
               "DFF_X1",
               20 + 20 * (i % 10),
               20 + 20 * (i / 10),
               {{"CK", "clk"}, {"D", "n"}});
    }
    makeClock("clk", 10.0);
  }

  // in -> u1 -> u2 -> 2 mm wire -> u3 -> out
  void loadLongWire()
  {
    loadNangate45();
    readDefDesign("repair_wire1.def");
    estimatePlacement();
  }

  double longestNetUm()
  {
    double longest = 0.0;
    for (odb::dbNet* db_net : block_->getNets()) {
      if (!db_net->getSigType().isSupply()
          && db_net->getFirstDriverTerm() != nullptr) {
        longest = std::max(
            longest,
            resizer_.maxLoadManhattenDistance(network_->dbToSta(db_net)));
      }
    }
    return longest * 1e6;
  }

  // Number of signal pins, drivers and loads, that break their slew limit or,
  // for drivers, their capacitance limit.
  int electricalViolations()
  {
    sta_->checkSlewsPreamble();
    sta_->checkCapacitancesPreamble(sta_->scenes());
    int violations = 0;
    for (odb::dbITerm* iterm : block_->getITerms()) {
      const sta::Pin* iterm_pin = network_->dbToSta(iterm);
      if (iterm->getNet() == nullptr || iterm->getSigType().isSupply()) {
        continue;
      }
      const sta::RiseFall* rf = nullptr;
      const sta::Scene* scene = nullptr;
      float limit;
      float slew_slack;
      sta::Slew slew;
      sta_->checkSlew(iterm_pin,
                      sta_->scenes(),
                      sta::MinMax::max(),
                      /*check_clks=*/true,
                      slew,
                      limit,
                      slew_slack,
                      rf,
                      scene);
      const bool slew_violated = scene != nullptr && slew_slack < 0.0;
      scene = nullptr;
      float cap;
      float cap_slack;
      sta_->checkCapacitance(iterm_pin,
                             sta_->scenes(),
                             sta::MinMax::max(),
                             cap,
                             limit,
                             cap_slack,
                             rf,
                             scene);
      const bool cap_violated = scene != nullptr && cap_slack < 0.0;
      violations += slew_violated || cap_violated;
    }
    return violations;
  }
};

TEST_F(RepairDesignFlowTest, MaxFanoutSplitsNet)
{
  loadHighFanout(35);
  setMaxFanout(10);
  estimatePlacement();
  ASSERT_GT(maxNetFanout(), 10);
  const LogicSignature before = logicSignature();
  repairDesign(0.0, false, /*verbose=*/true);
  EXPECT_LE(net("n")->getITermCount() - 1, 10);
  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, CapAndSlewLimitsHold)
{
  loadHighFanout(100);
  estimatePlacement();
  ASSERT_GT(electricalViolations(), 0);
  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, LongWireGetsRepeaters)
{
  loadLongWire();
  ASSERT_GT(longestNetUm(), 1900);
  const LogicSignature before = logicSignature();
  repairDesign(/*max_wire_length_um=*/800);
  EXPECT_LE(longestNetUm(), 800);
  EXPECT_EQ(logicSignature(), before);
  resizer_.reportLongWires(4, 3);
}

TEST_F(RepairDesignFlowTest, RepairNetTouchesOneNet)
{
  loadLongWire();
  resizer_.repairNet(network_->dbToSta(net("n2")),
                     /*max_wire_length=*/600e-6,
                     /*slew_margin=*/0.0,
                     /*cap_margin=*/0.0);
  EXPECT_LE(longestNetUm(), 600);
  EXPECT_EQ(net("n1")->getITermCount(), 2);
}

TEST_F(RepairDesignFlowTest, ClockNetRepeatersStayOnClockNets)
{
  loadLongWire();
  makeClock("in1", 10.0, "in1", /*propagated=*/true);
  for (const char* name : {"in1", "n1", "n2", "out1"}) {
    net(name)->setSigType(odb::dbSigType::CLOCK);
  }
  const int insts_before = instCount();
  resizer_.repairClkNets(/*max_wire_length=*/600e-6);
  EXPECT_GT(instCount(), insts_before);
  EXPECT_LE(longestNetUm(), 600);
  for (odb::dbNet* db_net : block_->getNets()) {
    if (!db_net->getSigType().isSupply()) {
      EXPECT_EQ(db_net->getSigType(), odb::dbSigType::CLOCK)
          << db_net->getName();
    }
  }
}

TEST_F(RepairDesignFlowTest, PrePlacementBuffersByGain)
{
  loadHighFanout(100);
  sta_->ensureGraph();
  resizer_.initBlock();
  const LogicSignature before = logicSignature();
  repairDesign(0.0, /*pre_placement=*/true, /*verbose=*/true);
  EXPECT_LT(net("n")->getITermCount(), 50);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, RepairsWithGlobalRouteParasitics)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 2.0);
  estimateGlobalRouting(2, 10);
  const LogicSignature before = logicSignature();
  repairDesign(/*max_wire_length_um=*/40);
  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, RebufferWithGlobalRouteParasitics)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  setIoDelays(makeClock("clk", 0.4), 0.05, 0.05);
  estimateGlobalRouting(2, 10);
  const float tns_before = tns();
  ASSERT_LT(tns_before, 0.0);
  const LogicSignature before = logicSignature();
  repairSetup({
      .phases = "LEGACY",
      .sequence = {MoveType::kBuffer, MoveType::kSizeUp},
      .max_passes = 10,
      .skip_last_gasp = true,
      .skip_crit_vt_swap = true,
  });
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, ResizeToTargetSlewUpsizesLoadedDriver)
{
  loadNangate45();
  readDefDesign("reg2.def");
  makeClock("clk1", 10.0);
  estimatePlacement();
  sta_->setNetWireCap(network_->dbToSta(net("r1q")),
                      /*subtract_pin_cap=*/false,
                      sta::MinMaxAll::all(),
                      userCap(30),
                      sta_->cmdMode()->sdc());
  ASSERT_EQ(masterOf("r1"), "DFF_X1");
  resizer_.resizeDrvrToTargetSlew(pin("r1/Q"));
  EXPECT_EQ(masterOf("r1"), "DFF_X2");
}

// The slacks a placer reads are found on a trial-repaired design; the design
// itself is restored.
TEST_F(RepairDesignFlowTest, ResizeSlacksRestoreDesign)
{
  loadNangate45();
  readDefDesign("repair_setup1.def");
  makeClock("clk", 1.0);
  estimatePlacement();
  const int insts_before = instCount();
  resizer_.resizeSlackPreamble();
  resizer_.findResizeSlacks(/*run_journal_restore=*/true);
  EXPECT_EQ(instCount(), insts_before);
  const sta::NetSeq worst_nets = resizer_.resizeWorstSlackNets();
  ASSERT_FALSE(worst_nets.empty());
  const std::optional<sta::Slack> worst
      = resizer_.resizeNetSlack(worst_nets.front());
  const std::optional<sta::Slack> best
      = resizer_.resizeNetSlack(worst_nets.back());
  ASSERT_TRUE(worst.has_value() && best.has_value());
  EXPECT_LE(sta::delayAsFloat(*worst), sta::delayAsFloat(*best));
}

// The debug code queries timing and loads between the edits.
TEST_F(RepairDesignFlowTest, RepairsWithDebugOutput)
{
  loadHighFanout(100);
  setMaxFanout(20);
  estimatePlacement();
  const LogicSignature before = logicSignature();
  for (const char* group : {
           "repair_design",
           "repair_net",
           "early_sizing",
           "resizer",
           "slew_check",
           "max_wire_length",
           "make_buffered_net",
           "buffer_under_slew",
           "bufchar",
           "memory",
       }) {
    logger_.setDebugLevel(utl::RSZ, group, 5);
  }
  logger_.redirectStringBegin();
  repairDesign(/*max_wire_length_um=*/100);
  EXPECT_NE(logger_.redirectStringEnd().find("[DEBUG RSZ-"), std::string::npos);
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_LE(net("n")->getITermCount() - 1, 20);
  EXPECT_EQ(logicSignature(), before);
}

// A repeater on a wire that leaves the U-shaped core must be moved back in.
TEST_F(RepairDesignFlowTest, RepeatersStayInsideRectilinearCore)
{
  loadNangate45();
  makeEmptyDesign(400, 300);
  const int dbu = block_->getDbUnitsPerMicron();
  const std::vector<odb::Rect> core_rects = {
      odb::Rect(20 * dbu, 20 * dbu, 80 * dbu, 280 * dbu),
      odb::Rect(320 * dbu, 20 * dbu, 380 * dbu, 280 * dbu),
      odb::Rect(20 * dbu, 220 * dbu, 380 * dbu, 280 * dbu),
  };
  block_->setCoreArea(odb::Polygon({
      {20 * dbu, 20 * dbu},
      {20 * dbu, 280 * dbu},
      {380 * dbu, 280 * dbu},
      {380 * dbu, 20 * dbu},
      {320 * dbu, 20 * dbu},
      {320 * dbu, 220 * dbu},
      {80 * dbu, 220 * dbu},
      {80 * dbu, 20 * dbu},
  }));
  makePort("clk", odb::dbIoType::INPUT);
  makeCell("drvr", "DFF_X1", 40, 30, {{"CK", "clk"}, {"D", "q"}, {"Q", "n"}});
  makeCell("load", "DFF_X1", 340, 30, {{"CK", "clk"}, {"D", "n"}, {"Q", "q"}});
  makeClock("clk", 10.0);
  estimatePlacement();
  repairDesign(/*max_wire_length_um=*/60);
  EXPECT_GT(countMasters("BUF"), 0);
  for (odb::dbInst* inst : block_->getInsts()) {
    const odb::Rect box = inst->getBBox()->getBox();
    EXPECT_TRUE(std::ranges::any_of(core_rects, [&box](const odb::Rect& rect) {
      return rect.contains(box);
    })) << inst->getName();
  }
}

// A resistive wire degrades the slew at the far loads, whatever drives it.
TEST_F(RepairDesignFlowTest, MaxTransitionHoldsOnResistiveWires)
{
  loadHighFanout(60);
  wire_res_ *= 10;
  const float max_slew = userTime(0.08);
  sta_->setSlewLimit(network_->cell(network_->topInstance()),
                     sta::MinMax::max(),
                     max_slew,
                     sta_->cmdMode()->sdc());
  estimatePlacement();
  ASSERT_GT(electricalViolations(), 0);
  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, RepairsNetAcrossHierarchy)
{
  loadNangate45();
  readPlacedHierDesign(
      "repair_fanout1_hier.v", "hi_fanout", "repair_fanout1_hier.def");
  makeClock("clk1", 10.0);
  setMaxFanout(10);
  estimatePlacement();
  const LogicSignature before = logicSignature();
  const int axiom_warnings = network_->checkAxioms();
  repairDesign();
  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  EXPECT_EQ(network_->checkAxioms(), axiom_warnings);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairDesignFlowTest, UnprunedBuffersRepairToo)
{
  loadHighFanout(100);
  estimatePlacement();
  odb::dbBoolProperty::create(block_, "disable_buffer_pruning", true);
  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_EQ(logicSignature(), before);
}

// === Hold ==================================================================

class RepairHoldFlowTest : public RepairDesignFlowTest
{
 protected:
  bool repairHold(const double hold_margin = 0.0,
                  const double max_buffer_percent = 1.0,
                  const bool verbose = false)
  {
    return resizer_.repairHold(/*setup_margin=*/0.0,
                               userTime(hold_margin),
                               /*allow_setup_violations=*/false,
                               max_buffer_percent,
                               /*max_passes=*/10000,
                               /*max_iterations=*/-1,
                               /*match_cell_footprint=*/false,
                               verbose,
                               /*path_group=*/"");
  }
};

TEST_F(RepairHoldFlowTest, RepairsOneEndpointPin)
{
  loadNangate45();
  readDefDesign("repair_hold1.def");
  setIoDelays(makeClock("clk", 2.0, "clk", /*propagated=*/true), 0.0, 0.0);
  estimatePlacement();
  const float slack_before = slack("r3/D", sta::MinMax::min());
  ASSERT_LT(slack_before, 0.0);
  resizer_.repairHold(pin("r3/D"),
                      /*setup_margin=*/0.0,
                      /*hold_margin=*/0.0,
                      /*allow_setup_violations=*/false,
                      /*max_buffer_percent=*/1.0,
                      /*max_passes=*/100);
  EXPECT_GT(slack("r3/D", sta::MinMax::min()), slack_before);
  EXPECT_GT(resizer_.holdBufferCount(), 0);
}

TEST_F(RepairHoldFlowTest, MarginForcesHoldBuffers)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 2.0);
  estimatePlacement();
  const float hold_before = wns(sta::MinMax::min());
  const LogicSignature before = logicSignature();
  EXPECT_TRUE(repairHold(/*hold_margin=*/0.2, 1.0, /*verbose=*/true));
  EXPECT_GT(wns(sta::MinMax::min()), hold_before);
  EXPECT_GE(wns(sta::MinMax::min()), userTime(0.2) * 0.99);
  EXPECT_GE(wns(), 0.0);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(RepairHoldFlowTest, BufferLimitIsAnError)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 2.0);
  estimatePlacement();
  EXPECT_LOGGER_ERROR(
      repairHold(/*hold_margin=*/0.4, /*max_buffer_percent=*/0.02), "RSZ-0060");
}

TEST_F(RepairHoldFlowTest, DebugKeepsResult)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 2.0);
  estimatePlacement();
  expectDebugKeepsResult({"repair_hold", "journal"},
                         [this] { repairHold(/*hold_margin=*/0.2); });
}

// Two scenes repair hold for the fast one without breaking the slow one.
TEST_F(RepairHoldFlowTest, RepairsHoldInTwoScenes)
{
  loadNangate45FastSlow();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 4.0);
  estimatePlacement();
  const float hold_before = wns(sta::MinMax::min());
  repairHold(/*hold_margin=*/0.15);
  EXPECT_GT(wns(sta::MinMax::min()), hold_before);
  EXPECT_GE(wns(), 0.0);
}

TEST_F(RepairHoldFlowTest, PicksDelayCellsWhereTheLibraryHasThem)
{
  loadSky130hd();
  readDefDesign("repair_hold10.def");
  makeClock("clk", 2.0, "clk", /*propagated=*/true);
  estimatePlacement();
  const float hold_before = wns(sta::MinMax::min());
  ASSERT_LT(hold_before, 0.0);
  const LogicSignature before = logicSignature();
  repairHold();
  EXPECT_GT(wns(sta::MinMax::min()), hold_before);
  EXPECT_GT(countMasters("dly"), 0);
  EXPECT_EQ(logicSignature(), before);
}

// r2 launches in the clk1 domain and captures data that comes from the clk2
// clock tree.
TEST_F(RepairHoldFlowTest, ClockUsedAsDataIsRepaired)
{
  loadNangate45();
  readDefDesign("repair_hold_clock_as_data.def");
  makeClock("clk1", 2.0, "clk1", /*propagated=*/true);
  sta::Clock* clk2 = makeClock("clk2", 2.0, "clk2", /*propagated=*/true);
  sta_->setClockLatency(clk2,
                        /*pin=*/nullptr,
                        sta::RiseFallBoth::riseFall(),
                        sta::MinMaxAll::all(),
                        userTime(0.6),
                        sta_->cmdMode()->sdc());
  estimatePlacement();
  ASSERT_LT(slack("r2/D", sta::MinMax::min()), 0.0);
  repairHold();
  EXPECT_GE(slack("r2/D", sta::MinMax::min()), 0.0);
}

}  // namespace
}  // namespace rsz
