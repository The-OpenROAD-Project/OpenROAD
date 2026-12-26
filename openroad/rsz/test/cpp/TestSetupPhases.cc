// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// repair_timing -setup phases and moves. Every test repairs a placed design
// and checks that timing improves and the logic function is unchanged.

#include <filesystem>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "RszDesignFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "tst/logger_checks.h"

namespace rsz {
namespace {

class SetupPhasesTest : public RszDesignFixture
{
 protected:
  // A register driving a buffer chain and eleven other registers.
  void loadBufferChain(const double period = 0.3)
  {
    loadNangate45();
    readDefDesign("repair_setup1.def");
    makeClock("clk", period);
    estimatePlacement();
  }

  // Three input ports, a register and two outputs at a 0.1 ns period.
  void loadSmallLogic()
  {
    loadNangate45();
    readDefDesign("repair_setup2.def");
    setIoDelays(makeClock("clk", 0.1), 0.02, 0.02);
    estimatePlacement();
  }

  // Gates with a large fanout driving 1 pF output loads.
  void loadFanoutLogic()
  {
    loadNangate45();
    readDefDesign("repair_setup_size_down_fanout.def");
    makeClock("clk", 0.35);
    setOutputLoads(1.0);
    setDontUse("CLKBUF");
    estimatePlacement();
  }

  void loadGcd(const double period)
  {
    loadNangate45();
    readDefDesign("gcd_nangate45_placed.def");
    setIoDelays(makeClock("clk", period), 0.05, 0.05);
    setMaxFanout(100);
    estimatePlacement();
  }

  // Repairs and checks what every setup repair must keep: WNS never gets
  // worse and the gates compute the same function.
  void repairAndCheck(const SetupArgs& args)
  {
    wns_before_ = wns();
    tns_before_ = tns();
    ASSERT_LT(wns_before_, 0.0);
    const LogicSignature before = logicSignature();
    ASSERT_FALSE(before.empty());
    repairSetup(args);
    EXPECT_GE(wns(), wns_before_);
    EXPECT_EQ(logicSignature(), before);
  }

  // Timing before the last repairAndCheck().
  float wns_before_ = 0.0;
  float tns_before_ = 0.0;
};

// The other tests rely on the signature to notice a broken netlist. A few
// gates may be masked under all 64 input vectors.
TEST_F(SetupPhasesTest, LogicSignatureSeesChangedGates)
{
  loadGcd(1.0);
  const LogicSignature before = logicSignature();
  int gates = 0;
  int noticed = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getMaster()->getName() == "NAND2_X1") {
      ++gates;
      ASSERT_TRUE(inst->swapMaster(db_->findMaster("NOR2_X1")));
      noticed += logicSignature() != before;
      ASSERT_TRUE(inst->swapMaster(db_->findMaster("NAND2_X1")));
    }
  }
  ASSERT_GT(gates, 0);
  EXPECT_GE(noticed, 0.8 * gates);
  EXPECT_EQ(logicSignature(), before);
}

// === Phases ================================================================

class SetupPhaseTest : public SetupPhasesTest,
                       public testing::WithParamInterface<const char*>
{
};

TEST_P(SetupPhaseTest, ImprovesBufferChain)
{
  loadBufferChain();
  repairAndCheck({
      .phases = GetParam(),
      .skip_last_gasp = true,
      .skip_crit_vt_swap = true,
  });
  EXPECT_GT(wns(), wns_before_);
  EXPECT_GT(tns(), tns_before_);
}

TEST_P(SetupPhaseTest, ImprovesGcd)
{
  loadGcd(0.4);
  repairAndCheck({
      .phases = GetParam(),
      .repair_tns = 0.2,
      .max_passes = 30,
      .verbose = true,
  });
  EXPECT_GT(tns(), tns_before_);
}

TEST_P(SetupPhaseTest, KeepsMetTiming)
{
  loadBufferChain(/*period=*/10.0);
  const float wns_before = wns();
  ASSERT_GT(wns_before, 0.0);
  const int insts_before = instCount();
  EXPECT_FALSE(repairSetup({.phases = GetParam()}));
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_FLOAT_EQ(wns(), wns_before);
}

INSTANTIATE_TEST_SUITE_P(Phases,
                         SetupPhaseTest,
                         testing::Values("LEGACY",
                                         "WNS",
                                         "WNS_PATH",
                                         "WNS_CONE",
                                         "TNS",
                                         "ENDPOINT_FANIN",
                                         "STARTPOINT_FANOUT"));

TEST_F(SetupPhasesTest, LastGaspImprovesWhatWnsLeaves)
{
  loadGcd(0.35);
  repairSetup({.phases = "WNS", .max_passes = 2, .skip_last_gasp = true});
  repairAndCheck({.phases = "LAST_GASP", .verbose = true});
  EXPECT_GT(tns(), tns_before_);
}

TEST_F(SetupPhasesTest, LastGaspRepairsPositiveMarginBandAtZeroTns)
{
  loadBufferChain(/*period=*/10.0);
  const float wns_before = wns();
  const float r2_before = slack("r2/D");
  ASSERT_GT(wns_before, 0.0f);
  ASSERT_FLOAT_EQ(tns(), 0.0f);
  const LogicSignature before = logicSignature();
  const float margin = wns_before + userTime(0.05);
  EXPECT_TRUE(repairSetup({.phases = "LAST_GASP",
                           .setup_margin = margin,
                           .max_passes = 10,
                           .verbose = true}));
  EXPECT_GT(slack("r2/D"), r2_before);
  EXPECT_GT(wns(), wns_before);
  EXPECT_EQ(logicSignature(), before);
  EXPECT_FLOAT_EQ(tns(), 0.0f);
}

TEST_F(SetupPhasesTest, PhasesRunInSequence)
{
  loadSmallLogic();
  repairDesign();
  repairAndCheck({
      .phases = "WNS TNS ENDPOINT_FANIN STARTPOINT_FANOUT "
                "LEGACY LAST_GASP",
      .max_passes = 20,
      .verbose = true,
  });
  EXPECT_GT(wns(), wns_before_);
}

TEST_F(SetupPhasesTest, DefaultPhasesImproveTwoScenes)
{
  loadNangate45FastSlow();
  readDefDesign("repair_setup1.def");
  makeClock("clk", 0.3);
  estimatePlacement();
  repairAndCheck({.verbose = true});
  EXPECT_GT(wns(), wns_before_);
}

TEST_F(SetupPhasesTest, UnknownPhaseIsAnError)
{
  loadBufferChain();
  EXPECT_THROW(repairSetup({.phases = "NO_SUCH_PHASE"}), std::runtime_error);
}

TEST_F(SetupPhasesTest, IterationLimitStopsRepair)
{
  loadGcd(0.4);
  repairAndCheck({
      .phases = "LEGACY",
      .max_passes = 1,
      .max_iterations = 1,
      .skip_last_gasp = true,
      .skip_crit_vt_swap = true,
  });
  // One iteration cannot reach what the full run does.
  const float limited_tns = tns();
  repairSetup({.phases = "LEGACY", .repair_tns = 1.0});
  EXPECT_GT(tns(), limited_tns);
}

TEST_F(SetupPhasesTest, PathGroupLimitsRepair)
{
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  setIoDelays(makeClock("clk", 0.6, "core_clock"), 0.05, 0.3);
  estimatePlacement();
  EXPECT_EQ(resizer_.resolvePathGroup("bogus"), "");
  const std::string group = resizer_.resolvePathGroup("reg2out");
  EXPECT_EQ(group, "reg2out");
  repairAndCheck({.phases = "LEGACY", .max_passes = 5, .path_group = group});
  EXPECT_GT(wns(), wns_before_);
}

TEST_F(SetupPhasesTest, RepairsOneEndpointPin)
{
  loadFanoutLogic();
  const float slack_before = slack("r2/D");
  ASSERT_LT(slack_before, 0.0);
  const LogicSignature before = logicSignature();
  resizer_.repairSetup(pin("r2/D"));
  EXPECT_GT(slack("r2/D"), slack_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(SetupPhasesTest, DebugKeepsPhaseResults)
{
  loadGcd(0.4);
  expectDebugKeepsResult(
      {"repair_setup", "opt_moves", "violator_collector", "journal"}, [this] {
        repairSetup({
            .phases = "WNS TNS ENDPOINT_FANIN LEGACY LAST_GASP",
            .repair_tns = 0.1,
            .max_passes = 10,
        });
      });
}

TEST_F(SetupPhasesTest, DebugKeepsMoveResults)
{
  loadGcd(0.4);
  expectDebugKeepsResult(
      {
          "size_up_move",
          "size_up_match_move",
          "size_down_fanout_move",
          "swap_pins_move",
          "buffer_move",
          "clone_move",
          "split_load_move",
          "unbuffer_move",
          "buffer_to_inverters_move",
          "vt_swap_move",
          "rebuffer",
          "target_load",
          "remove_buffer",
      },
      [this] {
        repairSetup({.phases = "LEGACY",
                     .sequence = {MoveType::kUnbuffer,
                                  MoveType::kVtSwap,
                                  MoveType::kSizeUp,
                                  MoveType::kSizeUpMatch,
                                  MoveType::kSizeDownFanout,
                                  MoveType::kSwapPins,
                                  MoveType::kBuffer,
                                  MoveType::kClone,
                                  MoveType::kSplitLoad,
                                  MoveType::kBufferToInverters,},
                     .repair_tns = 0.2,
                     .max_passes = 10,});
      });
}

TEST_F(SetupPhasesTest, DebugKeepsParallelEvalResult)
{
  loadGcd(0.4);
  expectDebugKeepsResult(
      {
          "repair_setup",
          "rebuffer_mt",
          "delay_estimator",
          "sequential",
          "unbuffer_move",
          "swap_pins_move",
          "opt_moves",
      },
      [this] {
        repairSetup({
            .phases = "PARALLEL_EVAL",
            .effort = RepairEffort::kMedium,
        });
      });
}

// The profiler records the run; every level writes its files.
class ProfileModeTest : public SetupPhasesTest,
                        public testing::WithParamInterface<int>
{
};

TEST_P(ProfileModeTest, WritesProfileAndKeepsTiming)
{
  const std::filesystem::path directory
      = std::filesystem::path(testing::TempDir())
        / ("rsz_profile_" + std::to_string(GetParam()));
  loadGcd(0.4);
  repairAndCheck({
      .phases = "WNS LEGACY LAST_GASP PARALLEL_EVAL",
      .repair_tns = 0.1,
      .max_passes = 5,
      .profile_mode = GetParam(),
      .profile_dir = directory.string(),
  });
  ASSERT_TRUE(std::filesystem::is_directory(directory));
  EXPECT_FALSE(std::filesystem::is_empty(directory));
  std::filesystem::remove_all(directory);
}

INSTANTIATE_TEST_SUITE_P(Modes, ProfileModeTest, testing::Values(1, 2, 3));

TEST_F(SetupPhasesTest, UnknownProfileModeIsAnError)
{
  loadBufferChain();
  EXPECT_LOGGER_ERROR(repairSetup({.phases = "LEGACY", .profile_mode = 4}),
                      "RSZ-3243");
}

// Every structural path group repairs its own endpoints with either engine.
class PathGroupTest
    : public SetupPhasesTest,
      public testing::WithParamInterface<std::tuple<const char*, const char*>>
{
};

TEST_P(PathGroupTest, RepairsTheGroup)
{
  const std::string phase = std::get<0>(GetParam());
  const std::string group_name = std::get<1>(GetParam());
  loadNangate45();
  readDefDesign("gcd_nangate45_placed.def");
  setIoDelays(makeClock("clk", 0.4, "core_clock"), 0.2, 0.2);
  estimatePlacement();
  const std::string group = resizer_.resolvePathGroup(group_name.c_str());
  ASSERT_EQ(group, group_name);
  repairAndCheck({.phases = phase, .max_passes = 5, .path_group = group});
  EXPECT_GT(tns(), tns_before_);
}

INSTANTIATE_TEST_SUITE_P(
    Groups,
    PathGroupTest,
    testing::Combine(testing::Values("LEGACY", "PARALLEL_EVAL"),
                     testing::Values("reg2reg", "in2reg", "reg2out")));

TEST_F(SetupPhasesTest, ParallelEvalImprovesTwoScenes)
{
  loadNangate45FastSlow();
  readDefDesign("gcd_nangate45_placed.def");
  setIoDelays(makeClock("clk", 0.8), 0.05, 0.05);
  estimatePlacement();
  repairAndCheck({.phases = "PARALLEL_EVAL"});
  EXPECT_GT(tns(), tns_before_);
}

// === Moves =================================================================

class SetupMoveTest : public SetupPhasesTest
{
 protected:
  void repairWith(const std::vector<MoveType>& sequence)
  {
    repairAndCheck({
        .phases = "LEGACY",
        .sequence = sequence,
        .repair_tns = 1.0,
        .max_passes = 20,
        .skip_last_gasp = true,
        .skip_crit_vt_swap = true,
    });
  }
};

TEST_F(SetupMoveTest, SizeUpKeepsInstanceCount)
{
  loadGcd(0.4);
  const int insts_before = instCount();
  repairWith({MoveType::kSizeUp});
  EXPECT_GT(wns(), wns_before_);
  EXPECT_EQ(instCount(), insts_before);
}

TEST_F(SetupMoveTest, SizeUpMatchCopiesPreviousStageDrive)
{
  loadFanoutLogic();
  const int insts_before = instCount();
  repairWith({MoveType::kSizeUpMatch});
  EXPECT_GT(tns(), tns_before_);
  EXPECT_EQ(instCount(), insts_before);
}

TEST_F(SetupMoveTest, SizeDownFanoutReducesDriverLoad)
{
  loadFanoutLogic();
  const double area_before = resizer_.computeDesignArea();
  repairWith({MoveType::kSizeDownFanout});
  EXPECT_GT(wns(), wns_before_);
  EXPECT_LT(resizer_.computeDesignArea(), area_before);
}

TEST_F(SetupMoveTest, BufferInsertsBuffers)
{
  loadBufferChain();
  const int bufs_before = countMasters("BUF");
  repairWith({MoveType::kBuffer});
  EXPECT_GT(wns(), wns_before_);
  EXPECT_GT(countMasters("BUF"), bufs_before);
}

TEST_F(SetupMoveTest, SplitLoadBuffersNonCriticalLoads)
{
  loadBufferChain();
  const int bufs_before = countMasters("BUF");
  repairWith({MoveType::kSplitLoad});
  EXPECT_GT(wns(), wns_before_);
  EXPECT_GT(countMasters("BUF"), bufs_before);
}

TEST_F(SetupMoveTest, BufferToInvertersKeepsPolarity)
{
  loadNangate45();
  readDefDesign("repair_setup_buffer_to_inverters.def");
  makeClock("clk", 1.0);
  estimatePlacement();
  ASSERT_EQ(countMasters("INV"), 0);
  repairWith({MoveType::kBufferToInverters});
  EXPECT_GT(countMasters("INV"), 0);
  EXPECT_EQ(countMasters("INV") % 2, 0);
  EXPECT_GT(tns(), tns_before_);
}

// The inverters go to 1/3 and 2/3 of the way from the driver of the buffer to
// the center of its loads, in both directions.
TEST_F(SetupMoveTest, BufferToInvertersSpreadsBothInverters)
{
  loadNangate45();
  makeEmptyDesign(5000, 5000);
  makePort("clk", odb::dbIoType::INPUT);
  makeCell(
      "r1", "DFF_X1", 2000, 1800, {{"CK", "clk"}, {"D", "q2"}, {"Q", "n"}});
  makeCell("u1", "BUF_X4", 2050, 1850, {{"A", "n"}, {"Z", "long"}});
  makeCell(
      "r2", "DFF_X1", 2600, 3000, {{"CK", "clk"}, {"D", "long"}, {"Q", "q2"}});
  makeCell("r3", "DFF_X1", 3000, 3400, {{"CK", "clk"}, {"D", "long"}});
  makeClock("clk", 0.5);
  estimatePlacement();
  repairWith({MoveType::kBufferToInverters});
  ASSERT_EQ(countMasters("INV"), 2);
  EXPECT_EQ(countMasters("BUF"), 0);

  // The driver is near (2000, 1800) and the loads center near (2800, 3200).
  const double dbu = db_->getTech()->getDbUnitsPerMicron();
  const odb::Point first = block_->findInst("u1_inv1")->getLocation();
  const odb::Point second = block_->findInst("u1_inv2")->getLocation();
  constexpr double kToleranceUm = 10.0;
  EXPECT_NEAR(first.x() / dbu, 2000 + 800 / 3.0, kToleranceUm);
  EXPECT_NEAR(first.y() / dbu, 1800 + 1400 / 3.0, kToleranceUm);
  EXPECT_NEAR(second.x() / dbu, 2000 + 2 * 800 / 3.0, kToleranceUm);
  EXPECT_NEAR(second.y() / dbu, 1800 + 2 * 1400 / 3.0, kToleranceUm);
}

TEST_F(SetupMoveTest, BufferToInvertersCrossesHierarchy)
{
  loadNangate45();
  readPlacedHierDesign("repair_setup_buffer_to_inverters_hier.v",
                       "reg1",
                       "repair_setup_buffer_to_inverters_hier.def");
  makeClock("clk", 1.0);
  estimatePlacement();
  ASSERT_EQ(countMasters("INV"), 0);
  // The input netlist has one net without a driver.
  const int axiom_warnings = network_->checkAxioms();
  repairWith({MoveType::kBufferToInverters});
  EXPECT_GT(countMasters("INV"), 0);
  EXPECT_EQ(network_->checkAxioms(), axiom_warnings);
}

TEST_F(SetupMoveTest, SplitLoadCrossesHierarchy)
{
  loadNangate45FastSlow();
  readPlacedHierDesign(
      "split_load_hier.v", "reg1", "repair_setup_split_load_hier_only.def");
  makeClock("clk", 0.3);
  estimatePlacement();
  const int bufs_before = countMasters("BUF");
  repairWith({MoveType::kSplitLoad});
  EXPECT_GT(countMasters("BUF"), bufs_before);
  EXPECT_EQ(network_->checkAxioms(), 0);
}

TEST_F(SetupMoveTest, SwapPinsMovesLateInputToFastPin)
{
  loadNangate45();
  readDefDesign("repair_setup_swappins_legacy_flat.def");
  setIoDelays(makeClock("clk", 0.1), 0.02, 0.01);
  estimatePlacement();
  const int insts_before = instCount();
  repairWith({MoveType::kSwapPins});
  EXPECT_GT(wns(), wns_before_);
  EXPECT_EQ(instCount(), insts_before);
}

TEST_F(SetupMoveTest, UnbufferRemovesChainBuffers)
{
  loadBufferChain();
  const int bufs_before = countMasters("BUF");
  repairWith({MoveType::kUnbuffer});
  EXPECT_GT(wns(), wns_before_);
  EXPECT_LT(countMasters("BUF"), bufs_before);
}

TEST_F(SetupMoveTest, CloneSplitsHighFanoutGate)
{
  loadNangate45();
  makeEmptyDesign(1000, 1000);
  makePort("clk", odb::dbIoType::INPUT);
  makeCell("ra", "DFF_X1", 10, 10, {{"CK", "clk"}, {"D", "qa"}, {"Q", "qa"}});
  makeCell("rb", "DFF_X1", 10, 20, {{"CK", "clk"}, {"D", "qb"}, {"Q", "qb"}});
  makeCell(
      "gate", "NAND2_X4", 20, 20, {{"A1", "qa"}, {"A2", "qb"}, {"ZN", "n"}});
  for (int i = 0; i < 30; ++i) {
    makeCell("load" + std::to_string(i),
             "DFF_X1",
             50 + 150 * (i % 6),
             50 + 150 * (i / 6),
             {{"CK", "clk"}, {"D", "n"}});
  }
  makeClock("clk", 0.1);
  estimatePlacement();
  repairWith({MoveType::kClone});
  EXPECT_GT(countMasters("NAND2"), 1);
  EXPECT_GT(tns(), tns_before_);
}

}  // namespace
}  // namespace rsz
