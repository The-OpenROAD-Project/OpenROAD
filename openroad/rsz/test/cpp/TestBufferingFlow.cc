// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Buffering commands on placed designs: buffer_ports, unbuffer_net, the full
// rebuffer pass with and without driver sizing, and recover_power, which
// undoes sizing where slack allows.

#include <map>
#include <string>

#include "RszDesignFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace rsz {
namespace {

class BufferingFlowTest : public RszDesignFixture
{
 protected:
  void loadGcd(const double period)
  {
    loadNangate45();
    readDefDesign("gcd_nangate45_placed.def");
    setIoDelays(makeClock("clk", period), 0.05, 0.05);
    setMaxFanout(100);
    estimatePlacement();
  }

  // Ports of `io_type`, other than clocks, whose net has a buffer on it.
  int bufferedPorts(const odb::dbIoType io_type)
  {
    int buffered = 0;
    for (odb::dbBTerm* bterm : block_->getBTerms()) {
      if (bterm->getIoType() != io_type || bterm->getSigType().isSupply()) {
        continue;
      }
      odb::dbNet* port_net = bterm->getNet();
      if (port_net->getITermCount() == 1) {
        odb::dbInst* inst = (*port_net->getITerms().begin())->getInst();
        buffered += inst->getMaster()->getName().starts_with("BUF_");
      }
    }
    return buffered;
  }
};

TEST_F(BufferingFlowTest, BufferPortsIsolatesEveryDataPort)
{
  loadGcd(1.0);
  const LogicSignature before = logicSignature();
  resizer_.bufferInputs(network_->findLibertyCell("BUF_X2"),
                        /*verbose=*/true);
  resizer_.bufferOutputs(network_->findLibertyCell("BUF_X4"),
                         /*verbose=*/true);
  int inputs = 0;
  int outputs = 0;
  for (odb::dbBTerm* bterm : block_->getBTerms()) {
    if (!bterm->getSigType().isSupply() && bterm->getName() != "clk") {
      inputs += bterm->getIoType() == odb::dbIoType::INPUT;
      outputs += bterm->getIoType() == odb::dbIoType::OUTPUT;
    }
  }
  EXPECT_EQ(bufferedPorts(odb::dbIoType::INPUT), inputs);
  EXPECT_EQ(bufferedPorts(odb::dbIoType::OUTPUT), outputs);
  // The clock port keeps its net.
  EXPECT_GT(net("clk")->getITermCount(), 1);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(BufferingFlowTest, BufferPortsSkipsDontTouchNets)
{
  loadGcd(1.0);
  odb::dbBTerm* reset = block_->findBTerm("reset");
  ASSERT_NE(reset, nullptr);
  const int loads = reset->getNet()->getITermCount();
  resizer_.setDontTouch(network_->dbToSta(reset->getNet()), true);
  resizer_.bufferInputs();
  EXPECT_EQ(reset->getNet()->getITermCount(), loads);
}

TEST_F(BufferingFlowTest, UnbufferNetRemovesTheChain)
{
  loadNangate45();
  readDefDesign("repair_setup1.def");
  makeClock("clk", 0.3);
  estimatePlacement();
  const LogicSignature before = logicSignature();
  const int bufs_before = countMasters("BUF");
  ASSERT_GT(bufs_before, 0);
  resizer_.unbufferNet(network_->dbToSta(net("r1q")));
  EXPECT_LT(countMasters("BUF"), bufs_before);
  EXPECT_EQ(logicSignature(), before);
}

// === Full rebuffering ======================================================

class FullRebufferTest : public BufferingFlowTest,
                         public testing::WithParamInterface<bool>
{
};

TEST_P(FullRebufferTest, ImprovesTnsAndKeepsLogic)
{
  loadGcd(0.5);
  odb::dbBoolProperty::create(block_, "rebuffer_size_driver", GetParam());
  const float tns_before = tns();
  ASSERT_LT(tns_before, 0.0);
  const LogicSignature before = logicSignature();
  resizer_.fullyRebuffer(/*pin=*/nullptr);
  estimatePlacement();
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

INSTANTIATE_TEST_SUITE_P(SizeDriver, FullRebufferTest, testing::Bool());

TEST_F(BufferingFlowTest, FullRebufferFollowsGlobalRoutes)
{
  loadGcd(0.5);
  estimateGlobalRouting(2, 10);
  const LogicSignature before = logicSignature();
  const float tns_before = tns();
  ASSERT_LT(tns_before, 0.0);
  logger_.setDebugLevel(utl::RSZ, "make_buffered_net", 3);
  logger_.setDebugLevel(utl::RSZ, "groute_bnet", 3);
  logger_.setDebugLevel(utl::RSZ, "rebuffer", 3);
  logger_.redirectStringBegin();
  resizer_.fullyRebuffer(/*pin=*/nullptr);
  EXPECT_FALSE(logger_.redirectStringEnd().empty());
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

// The slew limit caps the wire length a buffer tree may leave unbuffered.
TEST_F(BufferingFlowTest, RebufferHonorsSlewLimitOnResistiveWires)
{
  loadGcd(0.5);
  wire_res_ *= 10;
  sta_->setSlewLimit(network_->cell(network_->topInstance()),
                     sta::MinMax::max(),
                     userTime(0.05),
                     sta_->cmdMode()->sdc());
  odb::dbBoolProperty::create(block_, "rebuffer_size_driver", true);
  estimatePlacement();
  const LogicSignature before = logicSignature();
  const float tns_before = tns();
  resizer_.fullyRebuffer(/*pin=*/nullptr);
  estimatePlacement();
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(BufferingFlowTest, RebufferSizesDriversInSetupRepair)
{
  loadGcd(0.4);
  odb::dbBoolProperty::create(block_, "rebuffer_size_driver", true);
  const float tns_before = tns();
  const LogicSignature before = logicSignature();
  repairSetup({
      .phases = "LEGACY",
      .sequence = {MoveType::kBuffer},
      .max_passes = 20,
      .skip_last_gasp = true,
      .skip_crit_vt_swap = true,
  });
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(BufferingFlowTest, ParallelEvalSizesDriversWithTrees)
{
  loadGcd(0.4);
  odb::dbBoolProperty::create(block_, "rebuffer_size_driver", true);
  const float tns_before = tns();
  const LogicSignature before = logicSignature();
  repairSetup({
      .phases = "PARALLEL_EVAL",
      .sequence = {MoveType::kBuffer, MoveType::kUnbuffer},
  });
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(BufferingFlowTest, ParallelEvalRunsEveryMoveOnFanoutLogic)
{
  loadNangate45();
  readDefDesign("repair_setup_size_down_fanout.def");
  makeClock("clk", 0.35);
  setOutputLoads(1.0);
  estimatePlacement();
  const float tns_before = tns();
  const LogicSignature before = logicSignature();
  repairSetup({.phases = "PARALLEL_EVAL",
               .sequence = {MoveType::kSizeDownFanout,
                            MoveType::kSwapPins,
                            MoveType::kSplitLoad,},});
  EXPECT_GE(tns(), tns_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(BufferingFlowTest, ParallelEvalSizesDownFanoutLoads)
{
  loadNangate45();
  readDefDesign("repair_setup_size_down_fanout.def");
  makeClock("clk", 0.35);
  setOutputLoads(1.0);
  estimatePlacement();
  const float tns_before = tns();
  const double area_before = resizer_.computeDesignArea();
  const int insts_before = instCount();
  const LogicSignature before = logicSignature();
  repairSetup({
      .phases = "PARALLEL_EVAL",
      .sequence = {MoveType::kSizeDownFanout},
  });
  EXPECT_GT(tns(), tns_before);
  EXPECT_LT(resizer_.computeDesignArea(), area_before);
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_EQ(logicSignature(), before);
}

// === Power recovery ========================================================

TEST_F(BufferingFlowTest, RecoverPowerDownsizesWithinSlack)
{
  loadGcd(2.0);
  ASSERT_GT(wns(), 0.0);
  const LogicSignature before = logicSignature();
  const double area_before = resizer_.computeDesignArea();
  EXPECT_TRUE(resizer_.recoverPower(/*recover_power_percent=*/1.0,
                                    /*match_cell_footprint=*/false,
                                    /*verbose=*/true));
  EXPECT_LT(resizer_.computeDesignArea(), area_before);
  EXPECT_GE(wns(), 0.0);
  EXPECT_EQ(logicSignature(), before);
}

// Independent paths in<i> -> buf<i> (BUF_X4) -> out<i>.
class RecoverPowerTest : public RszDesignFixture
{
 protected:
  // recover_power leaves paths with less slack alone.
  static constexpr float kMinSlack = 10e-12;

  void loadBufferPaths(const int count)
  {
    loadNangate45();
    makeEmptyDesign(200, 200);
    makePort("clk", odb::dbIoType::INPUT);
    for (int i = 0; i < count; ++i) {
      const std::string id = std::to_string(i);
      makePort("in" + id, odb::dbIoType::INPUT, 0, 20 * i);
      makePort("out" + id, odb::dbIoType::OUTPUT, 20, 20 * i);
      makeCell("buf" + id,
               "BUF_X4",
               10,
               20 * i,
               {{"A", "in" + id}, {"Z", "out" + id}});
    }
    clock_ = makeClock("clk", 1.0);
    setIoDelays(clock_, 0.0, 0.0);
    // Leave BUF_X1 as the only smaller buffer.
    setDontUse("BUF_X2");
    setDontUse("CLKBUF");
    estimatePlacement();
  }

  // Moves the setup slack of an output port to `target_slack` seconds.
  void setOutputSlack(const char* port, const float target_slack)
  {
    float& output_delay = output_delays_[port];
    output_delay += slack(port) - target_slack;
    sta_->setOutputDelay(pin(port),
                         sta::RiseFallBoth::riseFall(),
                         clock_,
                         sta::RiseFall::rise(),
                         /*ref_pin=*/nullptr,
                         /*source_latency_included=*/false,
                         /*network_latency_included=*/false,
                         sta::MinMaxAll::max(),
                         /*add=*/false,
                         output_delay,
                         sta_->cmdMode()->sdc());
    ASSERT_NEAR(slack(port), target_slack, 1e-15);
  }

  // The delay that recover_power expects BUF_X1 to add in place of BUF_X4.
  float downsizeDelay()
  {
    sta::Scene* scene = sta_->cmdScene();
    const sta::MinMax* max = sta::MinMax::max();
    const float load_cap
        = sta_->graphDelayCalc()->loadCap(pin("buf0/Z"), scene, max);
    const auto delay = [&](const char* cell) {
      return sta::delayAsFloat(resizer_.gateDelay(
          network_->findLibertyCell(cell)->findLibertyPort("Z"),
          load_cap,
          scene,
          max));
    };
    return delay("BUF_X1") - delay("BUF_X4");
  }

  bool recoverPower(const float percent)
  {
    return resizer_.recoverPower(
        percent, /*match_cell_footprint=*/false, /*verbose=*/false);
  }

  sta::Clock* clock_ = nullptr;
  // Key: Output port. Value: Its output delay in seconds.
  std::map<std::string, float> output_delays_;
};

TEST_F(RecoverPowerTest, PercentLimitsTheNumberOfPaths)
{
  loadBufferPaths(4);
  EXPECT_TRUE(recoverPower(0.5));
  EXPECT_EQ(countMasters("BUF_X4"), 2);
  EXPECT_EQ(countMasters("BUF_X1"), 2);
}

TEST_F(RecoverPowerTest, FixedCellsKeepTheirSize)
{
  loadBufferPaths(3);
  block_->findInst("buf1")->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  EXPECT_TRUE(recoverPower(1.0));
  EXPECT_EQ(masterOf("buf0"), "BUF_X1");
  EXPECT_EQ(masterOf("buf1"), "BUF_X4");
  EXPECT_EQ(masterOf("buf2"), "BUF_X1");
}

// A violating path is left alone, and it does not stop the others.
TEST_F(RecoverPowerTest, ViolatingPathsAreLeftAlone)
{
  loadBufferPaths(2);
  setOutputSlack("out0", -50e-12);
  EXPECT_TRUE(recoverPower(1.0));
  EXPECT_EQ(masterOf("buf0"), "BUF_X4");
  EXPECT_EQ(masterOf("buf1"), "BUF_X1");
}

// The estimated delay increase of a downsize, times 1.5, must fit the slack.
// Another path with less slack holds the worst slack of the design, so that
// only this rule decides on buf0.
TEST_F(RecoverPowerTest, DownsizeNeedsSlackBeyondItsDelay)
{
  loadBufferPaths(3);
  setOutputLoads(50);
  estimatePlacement();
  const float increase = downsizeDelay();
  ASSERT_GT(1.4 * increase, kMinSlack);
  setOutputSlack("out0", 1.4 * increase);
  setOutputSlack("out1", 0.2 * increase);
  EXPECT_TRUE(recoverPower(1.0));
  EXPECT_EQ(masterOf("buf0"), "BUF_X4");
  EXPECT_EQ(masterOf("buf1"), "BUF_X4");
  EXPECT_EQ(masterOf("buf2"), "BUF_X1");
  setOutputSlack("out0", 1.6 * increase);
  EXPECT_TRUE(recoverPower(1.0));
  EXPECT_EQ(masterOf("buf0"), "BUF_X1");
}

// A downsize that takes more than half of the worst slack is undone.
TEST_F(RecoverPowerTest, DownsizeKeepsHalfOfTheWorstSlack)
{
  loadBufferPaths(1);
  setOutputLoads(50);
  estimatePlacement();
  const float increase = downsizeDelay();
  ASSERT_GT(1.6 * increase, kMinSlack);
  const float full_slack = slack("out0");
  setOutputSlack("out0", 1.6 * increase);
  EXPECT_FALSE(recoverPower(1.0));
  EXPECT_EQ(masterOf("buf0"), "BUF_X4");
  EXPECT_NEAR(slack("out0"), 1.6 * increase, 1e-15);
  setOutputSlack("out0", full_slack);
  EXPECT_TRUE(recoverPower(1.0));
  EXPECT_EQ(masterOf("buf0"), "BUF_X1");
}

}  // namespace
}  // namespace rsz
