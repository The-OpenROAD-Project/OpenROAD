// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// Public-API end-to-end tests for HoldPolicy (Resizer::repairHold with
// -phases PARALLEL_EVAL): single-stage slowdown+buffer competition, 1t==8t
// determinism, HoldSetupGuard WNS/TNS protection, -path_group scoping,
// -skip_buffering, buffer-restricted libraries, #8075 clock output exclusion,
// and phase validation.

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>

#include "TestHoldHelpers.hh"
#include "TestResizerMtFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "policy/hold/HoldPolicy.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

class TestHoldPolicy : public TestResizerMt
{
 protected:
  void SetUp() override
  {
    TestResizerMt::SetUp();
    tagNangate45VtImplants(db_.get());
  }

  void configureThreePathCircuit(const float out0_min,
                                 const float out1_min,
                                 const float out2_min,
                                 const float out0_max = 0.0f,
                                 const float out1_max = 0.0f,
                                 const float out2_max = 0.0f)
  {
    prepareUniqueViolatingEndpoint();
    sta::Sdc* sdc = sta_->cmdMode()->sdc();
    sta::Clock* clk = sdc->findClock("clk");
    ASSERT_NE(clk, nullptr);
    const std::array<const char*, 3> names = {"out0", "out1", "out2"};
    const std::array<float, 3> mins = {out0_min, out1_min, out2_min};
    const std::array<float, 3> maxs = {out0_max, out1_max, out2_max};
    for (size_t i = 0; i < 3; ++i) {
      sta::Pin* pin = db_network_->findPin(names[i]);
      ASSERT_NE(pin, nullptr);
      setPortOutputDelay(sta_, pin, clk, sta::MinMaxAll::min(), mins[i], sdc);
      setPortOutputDelay(sta_, pin, clk, sta::MinMaxAll::max(), maxs[i], sdc);
    }
    resizer_.updateParasiticsAndTiming();
  }

  std::map<std::string, std::string> snapshotCellMasters() const
  {
    std::map<std::string, std::string> masters;
    for (odb::dbInst* inst : block_->getInsts()) {
      masters[inst->getName()] = inst->getMaster()->getName();
    }
    return masters;
  }
};

TEST_F(TestHoldPolicy, SingleStageCompetitionPrefersSlowdownOverBuffer)
{
  // Upsize load0 to BUF_X8_L and add moderate output load so downsizing/VT swap
  // alone closes the small hold violation without inserting any hold buffers.
  configureThreePathCircuit(-0.11e-9f, 0.0f, 0.0f);
  sta::Instance* load0 = db_network_->dbToSta(block_->findInst("load0"));
  sta::LibertyCell* fast_lvt = db_network_->findLibertyCell("BUF_X8_L");
  ASSERT_NE(fast_lvt, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(load0, fast_lvt));
  sta::Pin* out0 = db_network_->findPin("out0");
  sta_->setPortExtPinCap(db_network_->port(out0),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         50e-15f,
                         sta_->cmdSdc());
  resizer_.updateParasiticsAndTiming();
  const sta::Slack hold_before = sta_->worstSlack(sta::MinMax::min());
  ASSERT_LT(hold_before, 0.0f);

  Resizer::RepairHoldOptions opts;
  opts.phases = "PARALLEL_EVAL";
  EXPECT_TRUE(resizer_.repairHold(opts));
  EXPECT_GE(sta_->worstSlack(sta::MinMax::min()), -1e-15f);
  EXPECT_EQ(resizer_.holdBufferCount(), 0);
  EXPECT_NE(block_->findInst("load0")->getMaster()->getName(), "BUF_X8_L");
  EXPECT_TRUE(hasNoDrvViolations(sta_.get(), block_, db_network_));
}

TEST_F(TestHoldPolicy, BufferRestrictedLibraryClosesHoldViaVtSwap)
{
  // Mark hold buffers dont_use; HoldPolicy must still classify VT categories
  // and close a modest hold violation via VT swap/downsizing with zero buffers.
  configureThreePathCircuit(-0.14e-9f, 0.0f, 0.0f);
  sta::Instance* load0 = db_network_->dbToSta(block_->findInst("load0"));
  sta::LibertyCell* fast_lvt = db_network_->findLibertyCell("BUF_X8_L");
  ASSERT_NE(fast_lvt, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(load0, fast_lvt));
  sta::Pin* out0 = db_network_->findPin("out0");
  sta_->setPortExtPinCap(db_network_->port(out0),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         50e-15f,
                         sta_->cmdSdc());
  // Mark all buffers dont_use except the current cell's non-buffer equivalents
  // (keep BUF_X1..X32 swappable if needed, OR mark hold buffers dont_use).
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyCellIterator cell_iter(lib_iter->next());
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      if (cell->isBuffer() && cell->name().starts_with("CLKBUF")) {
        resizer_.setDontUse(cell, true);
      }
    }
  }
  resizer_.updateParasiticsAndTiming();
  ASSERT_LT(sta_->worstSlack(sta::MinMax::min()), 0.0f);

  Resizer::RepairHoldOptions opts;
  opts.phases = "PARALLEL_EVAL";
  opts.skip_buffering = true;
  EXPECT_TRUE(resizer_.repairHold(opts));
  EXPECT_GE(sta_->worstSlack(sta::MinMax::min()), -1e-15f);
  EXPECT_EQ(resizer_.holdBufferCount(), 0);
}

TEST(TestHoldPolicyDeterminism,
     DeepViolationClosesWithBuffersAndIsThreadDeterministic)
{
  struct RunSnapshot
  {
    float hold_wns{0.0f};
    float hold_tns{0.0f};
    float setup_wns{0.0f};
    int hold_bufs{0};
    std::map<std::string, std::string> masters;
  };

  class LocalFixture : public TestHoldPolicy
  {
   public:
    RunSnapshot runWithThreads(const int threads)
    {
      SetUp();
      sta_->setThreadCount(threads);
      configureThreePathCircuit(-0.28e-9f, -0.25e-9f, -0.22e-9f);
      placeInst("target", 0, 0);
      placeInst("load0", 10000, 0);
      placeInst("load1", 12000, 0);
      placeInst("load2", 14000, 0);
      resizer_.updateParasiticsAndTiming();
      EXPECT_LT(sta_->worstSlack(sta::MinMax::min()), -0.05e-9f);

      Resizer::RepairHoldOptions opts;
      opts.phases = "PARALLEL_EVAL";
      EXPECT_TRUE(resizer_.repairHold(opts));
      const HoldQor qor = measureHoldQor(resizer_, 0.0);
      RunSnapshot snap{
          .hold_wns = sta::delayAsFloat(qor.wns),
          .hold_tns = sta::delayAsFloat(qor.tns),
          .setup_wns = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())),
          .hold_bufs = resizer_.holdBufferCount(),
          .masters = snapshotCellMasters(),
      };
      TearDown();
      return snap;
    }

   private:
    void TestBody() override {}
  };

  LocalFixture f1;
  const RunSnapshot run_1t = f1.runWithThreads(1);
  EXPECT_GE(run_1t.hold_wns, -1e-15f);
  EXPECT_FLOAT_EQ(run_1t.hold_tns, 0.0f);
  EXPECT_GT(run_1t.hold_bufs, 0);

  LocalFixture f8;
  const RunSnapshot run_8t = f8.runWithThreads(8);
  EXPECT_FLOAT_EQ(run_8t.hold_wns, run_1t.hold_wns);
  EXPECT_FLOAT_EQ(run_8t.hold_tns, run_1t.hold_tns);
  EXPECT_FLOAT_EQ(run_8t.setup_wns, run_1t.setup_wns);
  EXPECT_EQ(run_8t.hold_bufs, run_1t.hold_bufs);
  EXPECT_EQ(run_8t.masters, run_1t.masters);
}

TEST_F(TestHoldPolicy, SetupGuardProtectsSetupAndAllowSetupViolationsOverrides)
{
  // Make out0 hold-violating AND setup-tight so hold repair cannot insert
  // delay on out0 without violating setup unless allow_setup_violations=true.
  configureThreePathCircuit(-0.35e-9f, -0.35e-9f, 0.0f, 0.90e-9f, 0.0f, 0.0f);
  const float setup_wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float setup_tns_before
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));

  Resizer::RepairHoldOptions guarded_opts;
  guarded_opts.phases = "PARALLEL_EVAL";
  guarded_opts.allow_setup_violations = false;
  resizer_.repairHold(guarded_opts);

  // Setup WNS and TNS must not degrade, while unconstrained out1 closes hold.
  EXPECT_GE(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())),
            std::min(setup_wns_before, 0.0f) - 1e-15f);
  EXPECT_GE(sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max())),
            setup_tns_before - 1e-15f);
  sta::Vertex* out1_v
      = sta_->graph()->pinLoadVertex(db_network_->findPin("out1"));
  ASSERT_NE(out1_v, nullptr);
  EXPECT_GE(sta::delayAsFloat(sta_->slack(out1_v, sta::MinMax::min())),
            -1e-15f);

  // Now allow setup violations: out0 hold must also close.
  Resizer::RepairHoldOptions relaxed_opts;
  relaxed_opts.phases = "PARALLEL_EVAL";
  relaxed_opts.allow_setup_violations = true;
  EXPECT_TRUE(resizer_.repairHold(relaxed_opts));
  EXPECT_GE(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::min())), -1e-15f);
}

TEST_F(TestHoldPolicy, ZeroViolationFastExitAndPathGroupScoping)
{
  // 1. Clean design (0 hold violations): fast exit with 0 moves.
  configureThreePathCircuit(0.0f, 0.0f, 0.0f);
  ASSERT_GE(sta_->worstSlack(sta::MinMax::min()), 0.0f);
  Resizer::RepairHoldOptions opts;
  opts.phases = "PARALLEL_EVAL";
  EXPECT_FALSE(resizer_.repairHold(opts));
  EXPECT_EQ(resizer_.holdBufferCount(), 0);

  // 2. Define a user path_group covering only out0; out1 also has a hold
  // violation but must remain untouched when -path_group targets grp_out0.
  configureThreePathCircuit(-0.40e-9f, -0.40e-9f, 0.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::PinSet* to_out0 = new sta::PinSet(db_network_);
  to_out0->insert(db_network_->findPin("out0"));
  sta::ExceptionTo* exc_to
      = sta_->makeExceptionTo(to_out0,
                              nullptr,
                              nullptr,
                              sta::RiseFallBoth::riseFall(),
                              sta::RiseFallBoth::riseFall(),
                              sdc);
  sta_->makeGroupPath("grp_out0", false, nullptr, nullptr, exc_to, "", sdc);
  resizer_.updateParasiticsAndTiming();

  const float out1_before = sta::delayAsFloat(
      sta_->slack(sta_->graph()->pinLoadVertex(db_network_->findPin("out1")),
                  sta::MinMax::min()));
  ASSERT_LT(out1_before, -0.05e-9f);

  Resizer::RepairHoldOptions pg_opts;
  pg_opts.phases = "PARALLEL_EVAL";
  pg_opts.path_group = "grp_out0";
  EXPECT_TRUE(resizer_.repairHold(pg_opts));

  const float out0_after = sta::delayAsFloat(
      sta_->slack(sta_->graph()->pinLoadVertex(db_network_->findPin("out0")),
                  sta::MinMax::min()));
  const float out1_after = sta::delayAsFloat(
      sta_->slack(sta_->graph()->pinLoadVertex(db_network_->findPin("out1")),
                  sta::MinMax::min()));
  EXPECT_GE(out0_after, -1e-15f);
  EXPECT_LT(out1_after, -0.05e-9f);
}

TEST_F(TestHoldPolicy, ClockOutputExcludedAndInvalidPhaseErrorsCleanly)
{
  // Clock output port without checks must not be treated as a violating hold
  // endpoint (#8075).
  configureThreePathCircuit(0.0f, 0.0f, 0.0f);
  const HoldQor qor = measureHoldQor(resizer_, 0.0);
  EXPECT_GE(sta::delayAsFloat(qor.wns), 0.0f);
  EXPECT_FLOAT_EQ(sta::delayAsFloat(qor.tns), 0.0f);

  // Unknown hold phase raises an OpenROAD logger error (exception in gtest).
  Resizer::RepairHoldOptions bad_opts;
  bad_opts.phases = "UNKNOWN_PHASE";
  EXPECT_THROW(resizer_.repairHold(bad_opts), std::runtime_error);
}

}  // namespace
}  // namespace rsz
