// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// repair_design, repair_clock_nets and repair_timing -hold on placed designs:
// each test creates one kind of electrical or hold violation and checks that
// the repair removes it without changing the logic function.

#include <algorithm>
#include <cstddef>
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
#include "sta/Liberty.hh"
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

// One BUF_X1 to BUF_X1 net, `dx_um` to the right and `dy_um` up.
class RepairWireTest : public RepairDesignFlowTest
{
 protected:
  static constexpr int kX = 100;
  static constexpr int kY = 200;

  void loadWire(const int dx_um, const int dy_um, const double res_scale = 1.0)
  {
    loadNangate45();
    makeEmptyDesign(6000, 6000);
    makePort("in", odb::dbIoType::INPUT, kX, kY);
    makePort("out", odb::dbIoType::OUTPUT, kX + dx_um, kY + dy_um);
    makeCell("u1", "BUF_X1", kX, kY, {{"A", "in"}, {"Z", "wire"}});
    makeCell(
        "u2", "BUF_X1", kX + dx_um, kY + dy_um, {{"A", "wire"}, {"Z", "out"}});
    wire_res_ *= res_scale;
    estimatePlacement();
  }

  double wireLengthUm()
  {
    return resizer_.maxLoadManhattenDistance(network_->dbToSta(net("wire")))
           * 1e6;
  }

  // Repairs the net and returns the repeaters.
  std::vector<odb::dbInst*> repairWire(const double max_length_um)
  {
    resizer_.repairNet(network_->dbToSta(net("wire")),
                       max_length_um * 1e-6,
                       /*slew_margin=*/0.0,
                       /*cap_margin=*/0.0);
    std::vector<odb::dbInst*> repeaters;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getName() != "u1" && inst->getName() != "u2") {
        repeaters.push_back(inst);
      }
    }
    return repeaters;
  }

  double xUm(odb::dbInst* inst) const
  {
    return static_cast<double>(inst->getLocation().x())
           / db_->getTech()->getDbUnitsPerMicron();
  }

  double yUm(odb::dbInst* inst) const
  {
    return static_cast<double>(inst->getLocation().y())
           / db_->getTech()->getDbUnitsPerMicron();
  }
};

// Only a wire above the length limit gets a repeater; zero means no limit.
TEST_F(RepairWireTest, LengthLimitDecidesOnTheRepeater)
{
  loadWire(150, 50);
  const double length = wireLengthUm();
  EXPECT_TRUE(repairWire(0.0).empty());
  EXPECT_TRUE(repairWire(length + 0.01).empty());
  EXPECT_EQ(repairWire(length - 0.01).size(), 1);
}

// Half the wire is within the limit, so the repeater goes 5% short of the
// middle, on the line between the pins.
TEST_F(RepairWireTest, LengthRepeaterSplitsDiagonalWire)
{
  loadWire(150, 60);
  const std::vector<odb::dbInst*> repeaters = repairWire(wireLengthUm() / 1.5);
  ASSERT_EQ(repeaters.size(), 1);
  EXPECT_NEAR(xUm(repeaters.front()), kX + 150 * 0.525, 3.0);
  EXPECT_NEAR(yUm(repeaters.front()), kY + 60 * 0.525, 3.0);
}

// Repeaters against the slew limit follow the line between the pins.
TEST_F(RepairWireTest, SlewRepeatersFollowDiagonalWire)
{
  loadWire(1000, 700, /*res_scale=*/5.0);
  const LogicSignature before = logicSignature();
  const std::vector<odb::dbInst*> repeaters = repairWire(0.0);
  ASSERT_GT(repeaters.size(), 1);
  for (odb::dbInst* repeater : repeaters) {
    const double x_share = (xUm(repeater) - kX) / 1000;
    const double y_share = (yUm(repeater) - kY) / 700;
    EXPECT_GT(x_share, 0.0);
    EXPECT_LT(x_share, 1.0);
    EXPECT_NEAR(x_share, y_share, 0.01);
  }
  EXPECT_EQ(logicSignature(), before);
  EXPECT_EQ(electricalViolations(), 0);
}

// On a wire of low resistance the capacitance limit of the driver decides,
// and the last repeater takes 95% of the wire it may drive.
TEST_F(RepairWireTest, CapRepeaterDrivesTheWireItMay)
{
  loadWire(900, 300, /*res_scale=*/0.001);
  // Leave only BUF_X1, so that a larger driver cannot take the whole wire.
  for (const char* cells :
       {"BUF_X2", "BUF_X4", "BUF_X8", "BUF_X16", "BUF_X32", "CLKBUF"}) {
    setDontUse(cells);
  }
  const sta::LibertyCell* buf = network_->findLibertyCell("BUF_X1");
  const sta::LibertyPort* buf_out = buf->findLibertyPort("Z");
  float max_cap = 0.0;
  bool exists = false;
  buf_out->capacitanceLimit(sta::MinMax::max(), max_cap, exists);
  ASSERT_TRUE(exists);
  const double length_um
      = (max_cap - buf->findLibertyPort("A")->capacitance()) / wire_cap_ * 1e6;
  ASSERT_LT(length_um, 1200);
  const std::vector<odb::dbInst*> repeaters = repairWire(0.0);
  ASSERT_FALSE(repeaters.empty());
  double nearest = 1200;
  for (odb::dbInst* repeater : repeaters) {
    nearest = std::min(nearest,
                       kX + 900 - xUm(repeater) + kY + 300 - yUm(repeater));
  }
  EXPECT_NEAR(nearest, 0.95 * length_um, 5.0);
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

class DeferredGrtRepairDesignTest : public RepairDesignFlowTest
{
 protected:
  // Route with GRT layer cap scaled by `grt_cap_scale`, while keeping
  // placement wire-RC optimistic (`wire_rc_scale`) so deferred Steiner
  // under-estimates GRT wire load.
  void routeWithOptimisticWireRc(const double grt_cap_scale,
                                 const double wire_rc_scale)
  {
    odb::dbTech* tech = db_->getTech();
    const odb::Rect die = block_->getDieArea();
    odb::dbSite* site = *(*db_->getLibs().begin())->getSites().begin();
    ASSERT_NE(site, nullptr);
    const int site_w = site->getWidth();
    const int site_h = site->getHeight();
    const int num_sites = die.dx() / site_w;
    for (int row_y = 0, r = 0; row_y + site_h <= die.dy();
         row_y += site_h, ++r) {
      odb::dbRow::create(block_,
                         ("ROW_" + std::to_string(r)).c_str(),
                         site,
                         0,
                         row_y,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         num_sites,
                         site_w);
    }
    for (int l = 1; l <= 6; ++l) {
      odb::dbTechLayer* layer = tech->findRoutingLayer(l);
      ASSERT_NE(layer, nullptr);
      const int pitch = std::max(layer->getPitch(), 280);
      odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, layer);
      grid->addGridPatternX(pitch / 2, die.dx() / pitch, pitch);
      grid->addGridPatternY(pitch / 2, die.dy() / pitch, pitch);
    }
    const double base_cap = wire_cap_;
    const double base_res = wire_res_;
    wire_cap_ = base_cap * grt_cap_scale;
    estimateGlobalRouting(/*min_layer=*/2, /*max_layer=*/6);
    for (sta::Scene* scene : sta_->scenes()) {
      ep_.setHWireSignalRC(
          nullptr, scene, base_res * wire_rc_scale, base_cap * wire_rc_scale);
      ep_.setVWireSignalRC(
          nullptr, scene, base_res * wire_rc_scale, base_cap * wire_rc_scale);
    }
    ASSERT_TRUE(ep_.canDeferGrtUpdates());
  }
};

// When a downstream cell upsizes during deferred GRT repair, its fanin net
// must keep its valid global route and GRT RC rather than falling back to
// optimistic wire-RC Steiner and hiding a driver violation.
TEST_F(DeferredGrtRepairDesignTest, KeepsGrtRcOnResizedSinkDuringDeferredPass)
{
  loadNangate45();
  makeEmptyDesign(600, 200);
  makePort("in", odb::dbIoType::INPUT, 20, 100);
  makePort("out", odb::dbIoType::OUTPUT, 405, 100);
  makeCell("u1", "BUF_X4", 20, 100, {{"A", "in"}, {"Z", "n1"}});
  makeCell("u2", "BUF_X8", 405, 100, {{"A", "n1"}, {"Z", "out"}});
  wire_res_ *= 0.05;
  sta_->setSlewLimit(network_->cell(network_->topInstance()),
                     sta::MinMax::max(),
                     userTime(0.135),
                     sta_->cmdMode()->sdc());
  sta_->setPortExtPinCap(
      network_->findPort(network_->cell(network_->topInstance()), "out"),
      sta::RiseFallBoth::riseFall(),
      sta::MinMaxAll::all(),
      userCap(700.0),
      sta_->cmdMode()->sdc());
  routeWithOptimisticWireRc(/*grt_cap_scale=*/8.0, /*wire_rc_scale=*/0.2);

  ASSERT_EQ(electricalViolations(), 1);
  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_NE(block_->findInst("u1")->getMaster()->getName(), "BUF_X4");
  EXPECT_EQ(logicSignature(), before);
}

// A fanout-split net whose child nets are buffered under optimistic wire-RC
// Steiner can still violate once those new nets receive real GRT routes and RC.
TEST_F(DeferredGrtRepairDesignTest, RechecksBufferedNetUnderGrtRc)
{
  loadNangate45();
  makeEmptyDesign(1400, 200);
  makePort("in", odb::dbIoType::INPUT, 20, 100);
  makeCell("u1", "BUF_X1", 20, 100, {{"A", "in"}, {"Z", "n1"}});
  const int sink_xs[] = {120, 320, 520, 720, 920, 1120};
  for (int i = 0; i < 6; ++i) {
    const std::string out_name = "out" + std::to_string(i);
    const int sink_y = 100 + (i % 2) * 10;
    makePort(out_name, odb::dbIoType::OUTPUT, sink_xs[i] + 10, sink_y);
    makeCell("sink" + std::to_string(i),
             "BUF_X1",
             sink_xs[i],
             sink_y,
             {{"A", "n1"}, {"Z", out_name}});
  }
  setMaxFanout(3);
  routeWithOptimisticWireRc(/*grt_cap_scale=*/12.0, /*wire_rc_scale=*/0.15);

  ASSERT_GT(electricalViolations(), 0);
  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  EXPECT_EQ(logicSignature(), before);
}

// Upsizing a driver during the post-flush GRT recheck adds load to its
// untouched fanin net; the worklist must propagate to that upstream driver.
TEST_F(DeferredGrtRepairDesignTest, RecheckPropagatesResizeToFaninDriver)
{
  loadNangate45();
  makeEmptyDesign(900, 200);
  makePort("in", odb::dbIoType::INPUT, 20, 100);
  makeCell("u0", "BUF_X2", 20, 100, {{"A", "in"}, {"Z", "n0"}});
  makeCell("u1", "BUF_X4", 213, 100, {{"A", "n0"}, {"Z", "n1"}});
  const int sink_xs[] = {225, 235, 245, 620, 630, 640};
  for (int i = 0; i < 6; ++i) {
    const std::string out_name = "out" + std::to_string(i);
    const int sink_y = 100 + (i % 2) * 10;
    makePort(out_name, odb::dbIoType::OUTPUT, sink_xs[i] + 5, sink_y);
    makeCell("sink" + std::to_string(i),
             "BUF_X1",
             sink_xs[i],
             sink_y,
             {{"A", "n1"}, {"Z", out_name}});
  }
  setMaxFanout(3);
  wire_res_ *= 0.05;
  sta_->setSlewLimit(network_->cell(network_->topInstance()),
                     sta::MinMax::max(),
                     userTime(0.135),
                     sta_->cmdMode()->sdc());
  routeWithOptimisticWireRc(/*grt_cap_scale=*/8.0, /*wire_rc_scale=*/0.15);

  // u0/Z must be clean before repairDesign so n0 is untouched in the main pass.
  sta_->checkSlewsPreamble();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta::Slew u0_slew;
  float u0_lim, u0_slack;
  const sta::RiseFall* rf = nullptr;
  const sta::Scene* scene = nullptr;
  sta_->checkSlew(pin("u0/Z"),
                  sta_->scenes(),
                  sta::MinMax::max(),
                  true,
                  u0_slew,
                  u0_lim,
                  u0_slack,
                  rf,
                  scene);
  ASSERT_GE(u0_slack, 0.0f);

  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_NE(block_->findInst("u1")->getMaster()->getName(), "BUF_X4");
  EXPECT_NE(block_->findInst("u0")->getMaster()->getName(), "BUF_X2");
  EXPECT_EQ(logicSignature(), before);
}

// When multiple sequential cells sharing a higher-level D-pin driver upsize
// during the post-flush GRT recheck after that driver was already popped, the
// worklist must defer revisits until first visits finish so all loads upsize
// before the shared driver is rechecked once (without hitting the visit cap).
TEST_F(DeferredGrtRepairDesignTest,
       RecheckReenqueuesPoppedFaninDriverOfSequential)
{
  loadNangate45();
  makeEmptyDesign(900, 300);
  makePort("clk", odb::dbIoType::INPUT, 20, 40);
  makePort("rn", odb::dbIoType::INPUT, 20, 60);
  makePort("in", odb::dbIoType::INPUT, 20, 100);
  makePort("out_help", odb::dbIoType::OUTPUT, 260, 40);
  makeCell("pre1", "BUF_X4", 20, 100, {{"A", "in"}, {"Z", "p1"}});
  makeCell("pre2", "BUF_X4", 100, 100, {{"A", "p1"}, {"Z", "p2"}});
  makeCell("u0", "BUF_X4", 180, 100, {{"A", "p2"}, {"Z", "n0"}});
  makeCell("reg_help",
           "DFFR_X1",
           180,
           80,
           {{"CK", "clk"}, {"RN", "rn"}, {"D", "n0"}, {"Q", "out_help"}});
  const int sink_xs[] = {225, 235, 245, 610, 620, 630};
  for (int r = 0; r < 4; ++r) {
    const int reg_y = 100 + r * 30;
    const std::string q_net = "n_reg" + std::to_string(r);
    makeCell("reg" + std::to_string(r),
             "DFF_X1",
             213,
             reg_y,
             {{"CK", "clk"}, {"D", "n0"}, {"Q", q_net}});
    for (int i = 0; i < 6; ++i) {
      const std::string tag = std::to_string(r) + "_" + std::to_string(i);
      const int sink_y = reg_y + (i % 2) * 10;
      makePort("out_" + tag, odb::dbIoType::OUTPUT, sink_xs[i] + 5, sink_y);
      makeCell("sink_" + tag,
               "BUF_X1",
               sink_xs[i],
               sink_y,
               {{"A", q_net}, {"Z", "out_" + tag}});
    }
  }
  // Size DFF_X2/D so 3 upsized flops stay clean for BUF_X4 while all 4 push
  // u0/Z over the slew limit, catching both permanent-seen and eager re-pop.
  network_->findLibertyCell("DFF_X2")->findLibertyPort("D")->setCapacitance(
      userCap(45.0));
  makeClock("clk", 10.0);
  setMaxFanout(5);
  wire_res_ *= 0.05;
  sta_->setSlewLimit(network_->cell(network_->topInstance()),
                     sta::MinMax::max(),
                     userTime(0.135),
                     sta_->cmdMode()->sdc());
  // Force reg_help to upsize during the main pass (after u0/Z was visited),
  // invalidating n0 so n0 and reg0..3 enter the post-flush recheck worklist.
  sta_->setPortExtPinCap(
      network_->findPort(network_->cell(network_->topInstance()), "out_help"),
      sta::RiseFallBoth::riseFall(),
      sta::MinMaxAll::all(),
      userCap(100.0),
      sta_->cmdMode()->sdc());
  routeWithOptimisticWireRc(/*grt_cap_scale=*/8.0, /*wire_rc_scale=*/0.15);

  sta_->ensureLevelized();
  sta::Graph* graph = sta_->ensureGraph();
  ASSERT_GT(graph->pinDrvrVertex(pin("u0/Z"))->level(),
            graph->pinDrvrVertex(pin("reg0/Q"))->level());

  const LogicSignature before = logicSignature();
  repairDesign();
  EXPECT_EQ(block_->findInst("reg_help")->getMaster()->getName(), "DFFR_X2");
  for (int r = 0; r < 4; ++r) {
    EXPECT_EQ(block_->findInst(("reg" + std::to_string(r)).c_str())
                  ->getMaster()
                  ->getName(),
              "DFF_X2");
  }
  EXPECT_NE(block_->findInst("u0")->getMaster()->getName(), "BUF_X4");
  EXPECT_EQ(electricalViolations(), 0);
  EXPECT_EQ(logicSignature(), before);
}

// When fanout splitting during the post-flush recheck inserts and resizes a
// child repeater without changing the driver's own master, fanin propagation
// must not spuriously re-enqueue upstream drivers.
TEST_F(DeferredGrtRepairDesignTest,
       RecheckChildRepeaterResizeSkipsUnchangedDriverFanin)
{
  loadNangate45();
  makeEmptyDesign(900, 200);
  makePort("in", odb::dbIoType::INPUT, 20, 100);
  makePort("out_a", odb::dbIoType::OUTPUT, 330, 120);
  makePort("out_b", odb::dbIoType::OUTPUT, 430, 120);
  makePort("out_c", odb::dbIoType::OUTPUT, 530, 120);
  makeCell("u0", "BUF_X4", 20, 100, {{"A", "in"}, {"Z", "n0"}});
  makeCell("u_mid", "BUF_X8", 40, 100, {{"A", "n0"}, {"Z", "n_mid"}});
  makeCell("u1", "BUF_X4", 213, 100, {{"A", "n_mid"}, {"Z", "n1"}});
  makeCell("u1_a", "BUF_X1", 320, 120, {{"A", "n_mid"}, {"Z", "out_a"}});
  makeCell("u1_b", "BUF_X1", 420, 120, {{"A", "n_mid"}, {"Z", "out_b"}});
  makeCell("u1_c", "BUF_X1", 520, 120, {{"A", "n_mid"}, {"Z", "out_c"}});
  const int sink_xs[] = {225, 235, 245, 610, 620, 630, 640};
  for (int i = 0; i < 7; ++i) {
    const std::string out_name = "out" + std::to_string(i);
    const int sink_y = 100 + (i % 2) * 10;
    makePort(out_name, odb::dbIoType::OUTPUT, sink_xs[i] + 5, sink_y);
    makeCell("sink" + std::to_string(i),
             "BUF_X1",
             sink_xs[i],
             sink_y,
             {{"A", "n1"}, {"Z", out_name}});
  }
  for (const char* name : {"BUF_X1", "BUF_X4"}) {
    network_->findLibertyCell(name)->findLibertyPort("A")->setFanoutLoad(0.5f);
  }
  for (const char* name : {"BUF_X8", "BUF_X16", "BUF_X32"}) {
    network_->findLibertyCell(name)->findLibertyPort("A")->setFanoutLoad(2.0f);
  }
  setMaxFanout(3);
  wire_res_ *= 0.05;
  sta_->setSlewLimit(network_->cell(network_->topInstance()),
                     sta::MinMax::max(),
                     userTime(0.135),
                     sta_->cmdMode()->sdc());
  routeWithOptimisticWireRc(/*grt_cap_scale=*/8.0, /*wire_rc_scale=*/0.15);

  const LogicSignature before = logicSignature();
  logger_.setDebugLevel(utl::RSZ, "repair_net", 1);
  logger_.redirectStringBegin();
  repairDesign();
  const std::string log = logger_.redirectStringEnd();
  logger_.setDebugLevel(utl::RSZ, "repair_net", 0);

  EXPECT_NE(block_->findInst("u1")->getMaster()->getName(), "BUF_X4");
  EXPECT_EQ(block_->findInst("u_mid")->getMaster()->getName(), "BUF_X8");
  EXPECT_EQ(logicSignature(), before);
  auto count_visits = [&](const std::string& net_name) {
    const std::string needle = "repair net " + net_name + "\n";
    int count = 0;
    for (size_t pos = 0; (pos = log.find(needle, pos)) != std::string::npos;
         pos += needle.size()) {
      ++count;
    }
    return count;
  };
  // u_mid is rechecked and splits fanout (resizing a child repeater) without
  // changing its own master, so u0/Z must not be re-enqueued during recheck.
  EXPECT_EQ(count_visits("u_mid/Z"), 2) << log;
  EXPECT_NE(log.find("Resized 2 instances."), std::string::npos) << log;
  EXPECT_EQ(count_visits("u0/Z"), 1) << log;
}

}  // namespace
}  // namespace rsz
