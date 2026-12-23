// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The Resizer entry points behind the small commands: tie cells, clock
// inverters, net checks, dead logic, arithmetic module swaps and the cell
// reports.

#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "RszDesignFixture.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/PlacementDensityGrid.hh"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "tst/logger_checks.h"
#include "utl/Logger.h"

namespace rsz {
namespace {

using testing::HasSubstr;
using testing::Not;
using testing::UnorderedElementsAre;

class ResizerCommandsTest : public RszDesignFixture
{
 protected:
  template <typename Report>
  std::string textOf(const Report& report)
  {
    logger_.redirectStringBegin();
    report();
    return logger_.redirectStringEnd();
  }

  // set_opt_config: The property may exist with a default value.
  odb::dbDoubleProperty* setOption(const char* name, const double value)
  {
    odb::dbDoubleProperty* property = odb::dbDoubleProperty::find(block_, name);
    if (property == nullptr) {
      return odb::dbDoubleProperty::create(block_, name, value);
    }
    property->setValue(value);
    return property;
  }

  std::set<std::string> pinNames(const sta::PinSet& pins) const
  {
    std::set<std::string> names;
    for (const sta::Pin* pin : pins) {
      names.insert(network_->pathName(pin));
    }
    return names;
  }
};

// === Tie cells =============================================================

TEST_F(ResizerCommandsTest, TieFanoutGivesEachLoadItsOwnTie)
{
  loadNangate45();
  readDefDesign("repair_tie1.def");
  resizer_.initBlock();
  ASSERT_EQ(countMasters("LOGIC1"), 1);
  resizer_.repairTieFanout(
      network_->findLibertyCell("LOGIC1_X1")->findLibertyPort("Z"),
      /*separation=*/0.0,
      /*verbose=*/true);
  EXPECT_EQ(countMasters("LOGIC1"), 5);
  for (const std::string load : {"u0", "u1", "u2", "u3", "u4"}) {
    odb::dbInst* inst = block_->findInst(load.c_str());
    odb::dbNet* tie_net = inst->findITerm("A")->getNet();
    ASSERT_NE(tie_net, nullptr) << load;
    EXPECT_EQ(tie_net->getITermCount(), 2) << load;
    odb::dbInst* tie = tie_net->getFirstOutput()->getInst();
    EXPECT_EQ(tie->getMaster()->getName(), "LOGIC1_X1");
    EXPECT_TRUE(tie->isPlaced());
  }
}

TEST_F(ResizerCommandsTest, TieFanoutKeepsDontTouchLoads)
{
  loadNangate45();
  readDefDesign("repair_tie1.def");
  resizer_.initBlock();
  resizer_.setDontTouch(staInst("u0"), true);
  resizer_.repairTieFanout(
      network_->findLibertyCell("LOGIC1_X1")->findLibertyPort("Z"),
      /*separation=*/2e-6,
      /*verbose=*/false);
  // t1 still drives u0; the other four loads have ties of their own.
  EXPECT_EQ(block_->findInst("u0")->findITerm("A")->getNet(),
            block_->findInst("t1")->findITerm("Z")->getNet());
  EXPECT_EQ(countMasters("LOGIC1"), 5);
}

TEST_F(ResizerCommandsTest, TieFanoutWorksInsideHierarchy)
{
  loadAsap7({"INVBUF", "SIMPLE"});
  readVerilogDesign("repair_tie13_hier.v", "top", /*hierarchy=*/true);
  sta_->ensureGraph();
  resizer_.initBlock();
  const int axiom_warnings = network_->checkAxioms();
  resizer_.repairTieFanout(
      network_->findLibertyCell("TIEHIx1_ASAP7_75t_R")->findLibertyPort("H"),
      /*separation=*/0.0,
      /*verbose=*/true);
  // Arithmetic modules are swapped as a whole, so a tie for a load inside one
  // stays outside and drives the module port.
  int ties = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getMaster()->getName() == "TIEHIx1_ASAP7_75t_R") {
      EXPECT_FALSE(
          std::string(inst->getModule()->getName()).starts_with("ALU_"))
          << inst->getName();
      ++ties;
    }
  }
  EXPECT_GT(ties, 0);
  EXPECT_EQ(network_->checkAxioms(), axiom_warnings);
}

// === Clock inverters =======================================================

TEST_F(ResizerCommandsTest, ClockInvertersMoveToRegisters)
{
  loadNangate45();
  readDefDesign("repair_clk_inverters1.def");
  makeClock("clk1", 1.0);
  net("clk1")->setSigType(odb::dbSigType::CLOCK);
  estimatePlacement();
  ASSERT_EQ(countMasters("INV"), 1);
  resizer_.repairClkInverters();
  EXPECT_EQ(countMasters("INV"), 2);
  for (const char* name : {"r2", "r3"}) {
    odb::dbNet* clk_net = block_->findInst(name)->findITerm("CK")->getNet();
    EXPECT_EQ(clk_net->getITermCount(), 2) << name;
    odb::dbInst* inverter = clk_net->getFirstOutput()->getInst();
    EXPECT_EQ(inverter->getMaster()->getName(), "INV_X1");
    EXPECT_EQ(inverter->findITerm("A")->getNet(), net("clk1"));
    EXPECT_EQ(clk_net->getSigType(), odb::dbSigType::CLOCK);
  }
}

TEST_F(ResizerCommandsTest, ClockInvertersMoveAcrossHierarchy)
{
  loadNangate45();
  readVerilogDesign("repair_clk_inverters2_hier.v", "top", /*hierarchy=*/true);
  makeClock("clk", 1.0);
  const int inverters_before = countMasters("INV");
  ASSERT_GT(inverters_before, 0);
  sta_->ensureGraph();
  resizer_.initBlock();
  resizer_.repairClkInverters();
  // Every remaining clock inverter drives registers only.
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getMaster()->getName().find("INV") == std::string::npos) {
      continue;
    }
    for (odb::dbITerm* load : inst->getFirstOutput()->getNet()->getITerms()) {
      if (load->getInst() != inst) {
        EXPECT_THAT(load->getInst()->getMaster()->getName(), HasSubstr("DFF"));
      }
    }
  }
  EXPECT_EQ(network_->checkAxioms(), 0);
}

// === Net checks ============================================================

TEST_F(ResizerCommandsTest, FindsFloatingNets)
{
  loadNangate45();
  readVerilogDesign("report_floating_nets1.v", "top", /*hierarchy=*/false);
  sta_->ensureGraph();
  const std::unique_ptr<sta::NetSeq> nets(resizer_.findFloatingNets());
  ASSERT_EQ(nets->size(), 1);
  EXPECT_EQ(network_->pathName(nets->front()), "r2q");
}

TEST_F(ResizerCommandsTest, FindsFloatingPins)
{
  loadNangate45();
  makeEmptyDesign(100, 100);
  makePort("in", odb::dbIoType::INPUT);
  makePort("out", odb::dbIoType::OUTPUT);
  makeCell("u1", "NAND2_X1", 10, 10, {{"A1", "in"}, {"ZN", "out"}});
  sta_->ensureGraph();
  const std::unique_ptr<sta::PinSet> pins(resizer_.findFloatingPins());
  EXPECT_THAT(pinNames(*pins), UnorderedElementsAre("u1/A2"));
}

TEST_F(ResizerCommandsTest, FindsOverdrivenNets)
{
  loadNangate45();
  makeEmptyDesign(100, 100);
  for (const char* name : {"a", "b"}) {
    makePort(name, odb::dbIoType::INPUT);
  }
  // `same` has two equal buffers with one input; `conflict` has two inputs.
  makeCell("p1", "BUF_X1", 10, 10, {{"A", "a"}, {"Z", "same"}});
  makeCell("p2", "BUF_X1", 20, 10, {{"A", "a"}, {"Z", "same"}});
  makeCell("c1", "BUF_X1", 10, 20, {{"A", "a"}, {"Z", "conflict"}});
  makeCell("c2", "BUF_X1", 20, 20, {{"A", "b"}, {"Z", "conflict"}});
  makeCell("l1", "INV_X1", 30, 10, {{"A", "same"}});
  makeCell("l2", "INV_X1", 30, 20, {{"A", "conflict"}});
  sta_->ensureGraph();
  const std::unique_ptr<sta::NetSeq> conflicts(
      resizer_.findOverdrivenNets(/*include_parallel_driven=*/false));
  ASSERT_EQ(conflicts->size(), 1);
  EXPECT_EQ(network_->pathName(conflicts->front()), "conflict");
  const std::unique_ptr<sta::NetSeq> all(
      resizer_.findOverdrivenNets(/*include_parallel_driven=*/true));
  EXPECT_EQ(all->size(), 2);
}

TEST_F(ResizerCommandsTest, FaninFanoutsStopAtRegisters)
{
  loadNangate45();
  readDefDesign("fanin_fanout1.def");
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  sta::PinSet ends(network_);
  ends.insert(pin("r3/D"));
  EXPECT_THAT(pinNames(resizer_.findFaninFanouts(ends)),
              UnorderedElementsAre(
                  "u1/A", "u1/Z", "u2/A1", "u2/A2", "u2/ZN", "u3/A", "u3/Z"));
}

TEST_F(ResizerCommandsTest, FaninsReachBackToRegisters)
{
  loadNangate45();
  readDefDesign("fanin_fanout1.def");
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  sta::PinSet ends(network_);
  ends.insert(pin("r3/D"));
  const std::set<std::string> fanins = pinNames(resizer_.findFanins(ends));
  EXPECT_THAT(fanins, testing::IsSupersetOf({"u1/A", "u1/Z", "u2/A1"}));
  EXPECT_FALSE(fanins.contains("u3/A"));
}

// === Dead logic ============================================================

TEST_F(ResizerCommandsTest, DeadLogicIsRemoved)
{
  loadNangate45();
  makeEmptyDesign(100, 100);
  makePort("in", odb::dbIoType::INPUT);
  makePort("out", odb::dbIoType::OUTPUT);
  makeCell("live", "BUF_X1", 10, 10, {{"A", "in"}, {"Z", "out"}});
  makeCell("dead1", "INV_X1", 20, 10, {{"A", "in"}, {"ZN", "d1"}});
  makeCell("dead2", "INV_X1", 30, 10, {{"A", "d1"}, {"ZN", "d2"}});
  makeCell("touch1", "INV_X1", 20, 20, {{"A", "in"}, {"ZN", "t1"}});
  makeCell("touch2", "INV_X1", 30, 20, {{"A", "t1"}, {"ZN", "t2"}});
  sta_->ensureGraph();
  resizer_.initBlock();
  resizer_.setDontTouch(staInst("touch2"), true);
  resizer_.eliminateDeadLogic(/*clean_nets=*/true);
  std::set<std::string> names;
  for (odb::dbInst* inst : block_->getInsts()) {
    names.insert(inst->getName());
  }
  // The fanin of a dont_touch instance stays with it.
  EXPECT_THAT(names, UnorderedElementsAre("live", "touch1", "touch2"));
  EXPECT_EQ(block_->findNet("d1"), nullptr);
  EXPECT_NE(block_->findNet("t1"), nullptr);
}

// === Arithmetic module swap ================================================

class ArithSwapTest : public ResizerCommandsTest
{
 protected:
  void SetUp() override
  {
    loadNangate45();
    readVerilogDesign("cpp/TestArithSwap.v", "top", /*hierarchy=*/true);
    makeClock("clk", 0.1);
    sta_->ensureGraph();
    resizer_.initBlock();
  }

  std::string aluModule()
  {
    return block_->findModInst("u_alu")->getMaster()->getName();
  }
};

TEST_F(ArithSwapTest, SetupTargetPicksTheFastModule)
{
  logger_.setDebugLevel(utl::RSZ, "replace_arith", 2);
  const float wns_before = wns();
  ASSERT_LT(wns_before, 0.0);
  ASSERT_THAT(aluModule(), HasSubstr("HAN_CARLSON"));
  const LogicSignature before = logicSignature();
  resizer_.swapArithModules(/*path_count=*/10, "setup", /*slack_margin=*/0.0);
  EXPECT_THAT(aluModule(), HasSubstr("KOGGE_STONE"));
  EXPECT_GT(wns(), wns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(ArithSwapTest, UnsupportedTargetIsAnError)
{
  EXPECT_LOGGER_ERROR(resizer_.swapArithModules(10, "power", 0.0), "RSZ-0155");
}

TEST_F(ArithSwapTest, MetPathsAreLeftAlone)
{
  resizer_.swapArithModules(/*path_count=*/10, "setup", /*slack_margin=*/-1.0);
  EXPECT_THAT(aluModule(), HasSubstr("HAN_CARLSON"));
}

// === Clock buffers =========================================================

TEST_F(ResizerCommandsTest, ClockBufferListFollowsUserPattern)
{
  loadNangate45();
  makeEmptyDesign(100, 100);
  resizer_.initBlock();
  std::vector<std::string> buffers;
  resizer_.inferClockBufferList(nullptr, buffers);
  ASSERT_FALSE(buffers.empty());
  for (const std::string& name : buffers) {
    EXPECT_THAT(name, HasSubstr("CLKBUF"));
  }

  resizer_.setClockBufferString("buf_x4");
  ASSERT_TRUE(resizer_.hasClockBufferString());
  buffers.clear();
  resizer_.inferClockBufferList(nullptr, buffers);
  EXPECT_THAT(buffers, UnorderedElementsAre("BUF_X4"));

  // Debug output names the rule that picked each buffer.
  logger_.setDebugLevel(utl::RSZ, "inferClockBufferList", 1);
  EXPECT_THAT(textOf([&] { resizer_.inferClockBufferList(nullptr, buffers); }),
              HasSubstr("BUF_X4 found by user-configured string"));
  resizer_.resetClockBufferPattern();
  EXPECT_FALSE(resizer_.hasClockBufferString());
  EXPECT_THAT(textOf([&] { resizer_.inferClockBufferList(nullptr, buffers); }),
              HasSubstr("found by 'CLKBUF' pattern match"));
  buffers.clear();
  EXPECT_LOGGER_ERROR(resizer_.inferClockBufferList("no_such_lib", buffers),
                      "RSZ-0110");
}

// === Skew budget ===========================================================

class SkewBudgetTest : public ResizerCommandsTest
{
 protected:
  // ra -> 8 buffers -> rb -> rc. The first stage violates and the second has
  // slack to give, so delaying the clock of rb closes timing.
  void SetUp() override
  {
    loadNangate45();
    makeEmptyDesign(200, 200);
    makePort("clk", odb::dbIoType::INPUT);
    makeCell("ra", "DFF_X1", 10, 10, {{"CK", "clk"}, {"D", "qc"}, {"Q", "n0"}});
    for (int i = 0; i < 8; ++i) {
      makeCell(
          "u" + std::to_string(i),
          "BUF_X1",
          14 + 4 * i,
          10,
          {{"A", "n" + std::to_string(i)}, {"Z", "n" + std::to_string(i + 1)}});
    }
    makeCell("rb", "DFF_X1", 60, 10, {{"CK", "clk"}, {"D", "n8"}, {"Q", "m0"}});
    // Two buffers keep the short stage out of hold violations.
    makeCell("h0", "BUF_X1", 64, 10, {{"A", "m0"}, {"Z", "m1"}});
    makeCell("h1", "BUF_X1", 68, 10, {{"A", "m1"}, {"Z", "m2"}});
    makeCell("rc", "DFF_X1", 72, 10, {{"CK", "clk"}, {"D", "m2"}, {"Q", "qc"}});
    makeClock("clk", 0.28);
    estimatePlacement();
    slack_before_ = slack("rb/D");
    ASSERT_LT(slack_before_, 0.0);
    ASSERT_GT(slack("rc/D"), 0.0);
  }

  float slack_before_ = 0.0;
};

TEST_F(SkewBudgetTest, BorrowsFromTheNextStage)
{
  logger_.setDebugLevel(utl::RSZ, "skew_budget", 3);
  const float max_skew = userTime(0.15);
  resizer_.computeSkewBudget({.max_skew = max_skew});
  odb::dbDoubleProperty* target = odb::dbDoubleProperty::find(
      block_->findInst("rb"), "useful_skew_target");
  ASSERT_NE(target, nullptr);
  // The delay covers the violation. It is a request to CTS: the timing itself
  // stays as it was.
  EXPECT_GE(target->getValue(), -slack_before_ * 0.999);
  EXPECT_LE(target->getValue(), max_skew * 1.001);
  EXPECT_FLOAT_EQ(slack("rb/D"), slack_before_);
}

TEST_F(SkewBudgetTest, HonorsItsOptions)
{
  logger_.setDebugLevel(utl::RSZ, "skew_budget", 3);
  const float quantum = userTime(0.01);
  resizer_.computeSkewBudget({
      .max_skew = userTime(0.1),
      .hold_margin = 0.0f,
      .one_sided = true,
      .quantum = quantum,
      .paths_per_endpoint = 4,
  });
  int targets = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    odb::dbDoubleProperty* target
        = odb::dbDoubleProperty::find(inst, "useful_skew_target");
    if (target != nullptr) {
      // One-sided schedules only delay clocks, in whole quanta.
      const double steps = target->getValue() / quantum;
      EXPECT_GT(steps, 0.0);
      EXPECT_NEAR(steps, std::round(steps), 1e-3);
      ++targets;
    }
  }
  EXPECT_GT(targets, 0);
}

// === Reports ===============================================================

TEST_F(ResizerCommandsTest, BufferReportsHonorDontUse)
{
  loadNangate45();
  readDefDesign("reg2.def");
  resizer_.initBlock();
  const std::string all = textOf([&] { resizer_.reportBuffers(true); });
  EXPECT_THAT(all, HasSubstr("There are 6 buffers"));
  EXPECT_THAT(all, HasSubstr("BUF_X32"));

  setDontUse("BUF_X32");
  const std::string fewer = textOf([&] { resizer_.reportBuffers(true); });
  EXPECT_THAT(fewer, HasSubstr("There are 5 buffers"));
  EXPECT_THAT(fewer, Not(HasSubstr("BUF_X32 ")));
  EXPECT_THAT(textOf([&] { resizer_.reportDontUse(); }), HasSubstr("BUF_X32"));
  EXPECT_THAT(textOf([&] { resizer_.reportFastBufferSizes(); }),
              HasSubstr("BUF_X16"));
}

TEST_F(ResizerCommandsTest, EquivalentCellReportHonorsLimits)
{
  loadSky130hd();
  readDefDesign("repair_design2.def");
  estimatePlacement();
  sta::LibertyCell* inverter
      = network_->findLibertyCell("sky130_fd_sc_hd__clkinv_2");
  ASSERT_NE(inverter, nullptr);
  // Cells above twice the area leave the list, unless all are asked for.
  odb::dbProperty* limit = setOption("limit_sizing_area", 2.0);
  resizer_.initBlock();
  const std::string limited = textOf([&] {
    resizer_.reportEquivalentCells(inverter,
                                   /*match_cell_footprint=*/false,
                                   /*report_all_cells=*/false,
                                   /*report_vt_equiv=*/false);
  });
  EXPECT_THAT(limited, HasSubstr("sky130_fd_sc_hd__inv_2"));
  EXPECT_THAT(limited, Not(HasSubstr("sky130_fd_sc_hd__inv_16")));
  const std::string marked = textOf(
      [&] { resizer_.reportEquivalentCells(inverter, false, true, false); });
  EXPECT_THAT(marked, HasSubstr("*sky130_fd_sc_hd__inv_16"));

  odb::dbProperty::destroy(limit);
  resizer_.initBlock();
  EXPECT_THAT(textOf([&] {
                resizer_.reportEquivalentCells(inverter, false, false, false);
              }),
              HasSubstr("sky130_fd_sc_hd__inv_16"));
}

// Each set_opt_config option takes effect with its property and ends with it.
TEST_F(ResizerCommandsTest, SizingOptionsFollowTheirProperties)
{
  loadSky130hd();
  readDefDesign("repair_design2.def");
  estimatePlacement();
  sta::LibertyCell* inverter
      = network_->findLibertyCell("sky130_fd_sc_hd__clkinv_2");
  const std::function<std::string()> listed_cells = [&] {
    return textOf(
        [&] { resizer_.reportEquivalentCells(inverter, false, false, false); });
  };
  odb::dbProperty* properties[] = {
      setOption("limit_sizing_leakage", 2.0),
      setOption("limit_sizing_area", 1.5),
      odb::dbBoolProperty::create(block_, "keep_sizing_site", true),
      odb::dbBoolProperty::create(block_, "keep_sizing_vt", true),
      odb::dbBoolProperty::create(block_, "disable_buffer_pruning", true),
      setOption("early_sizing_cap_ratio", 5.0),
      setOption("early_buffer_sizing_cap_ratio", 8.0),
  };
  resizer_.initBlock();
  const std::string limited = listed_cells();

  for (odb::dbProperty* property : properties) {
    odb::dbProperty::destroy(property);
  }
  resizer_.initBlock();
  EXPECT_GT(listed_cells().size(), limited.size());
}

TEST_F(ResizerCommandsTest, SwappablePinReportListsSymmetricInputs)
{
  loadSky130hd();
  readDefDesign("repair_design2.def");
  estimatePlacement();
  EXPECT_THAT(textOf([&] { resizer_.reportSwappablePins(); }),
              HasSubstr("sky130_fd_sc_hd__nand2_1"));
}

TEST_F(ResizerCommandsTest, DontTouchReportListsObjects)
{
  loadNangate45();
  readDefDesign("repair_setup1.def");
  resizer_.initBlock();
  resizer_.setDontTouch(staInst("u1"), true);
  resizer_.setDontTouch(network_->dbToSta(net("u2z")), true);
  const std::string report = textOf([&] { resizer_.reportDontTouch(); });
  EXPECT_THAT(report, HasSubstr("u1"));
  EXPECT_THAT(report, HasSubstr("u2z"));
  EXPECT_THAT(report, Not(HasSubstr("u3z")));
}

TEST_F(ResizerCommandsTest, PlacementDensityReportCoversRegion)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  resizer_.initBlock();
  block_->setMinRoutingLayer(2);
  block_->setMaxRoutingLayer(10);
  const odb::Rect core = block_->getCoreArea();
  const std::optional<PlacementDensity> density
      = resizer_.placementDensity(core);
  ASSERT_TRUE(density.has_value());
  EXPECT_NEAR(density->getDensity(), resizer_.utilization(), 0.02);
  EXPECT_THAT(textOf([&] { resizer_.reportPlacementDensity(core); }),
              HasSubstr("ensity"));
}

TEST_F(ResizerCommandsTest, BalanceRowUsageKeepsLogic)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 2.0);
  estimatePlacement();
  const LogicSignature before = logicSignature();
  const int insts_before = instCount();
  resizer_.balanceRowUsage();
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(ResizerCommandsTest, MoveSequenceNamesRoundTrip)
{
  loadNangate45();
  makeEmptyDesign(10, 10);
  EXPECT_THAT(
      resizer_.parseMoveSequence("buffer clone sizeup sizeup_match "
                                 "size_down_fanout swap vt_swap unbuffer split "
                                 "reroute buffer_to_inverters"),
      testing::ElementsAre(MoveType::kBuffer,
                           MoveType::kClone,
                           MoveType::kSizeUp,
                           MoveType::kSizeUpMatch,
                           MoveType::kSizeDownFanout,
                           MoveType::kSwapPins,
                           MoveType::kVtSwap,
                           MoveType::kUnbuffer,
                           MoveType::kSplitLoad,
                           MoveType::kReroute,
                           MoveType::kBufferToInverters));
  EXPECT_THROW(resizer_.parseMoveSequence("teleport"), std::runtime_error);
  EXPECT_EQ(resizer_.repairEffortFromString("low"), RepairEffort::kLow);
  EXPECT_EQ(resizer_.repairEffortFromString("medium"), RepairEffort::kMedium);
  EXPECT_THROW(resizer_.repairEffortFromString("max"), std::runtime_error);
}

}  // namespace
}  // namespace rsz
