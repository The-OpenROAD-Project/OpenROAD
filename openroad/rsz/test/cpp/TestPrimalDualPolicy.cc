// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <gtest/gtest.h>

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "Optimizer.hh"
#include "OptimizerTypes.hh"
#include "PrimalDualPolicy.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"

namespace rsz {

namespace {

class TestPrimalDualPolicy : public tst::IntegratedFixture
{
 protected:
  TestPrimalDualPolicy()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  float ns(const double val_ns) const
  {
    return sta_->units()->timeUnit()->userToSta(val_ns);
  }

  void loadRepairSetup2(const double period_ns = 0.1)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    def_reader.readChip(
        search_libs,
        getFilePath("_main/openroad/rsz/test/repair_setup2.def").c_str(),
        chip);
    block_ = db_->getChip()->getBlock();
    sta_->postReadDef(block_);

    sta::PinSet clk_pins(db_network_);
    sta::Pin* clk_pin = db_network_->findPin("clk");
    ASSERT_NE(clk_pin, nullptr);
    clk_pins.insert(clk_pin);
    const float period = ns(period_ns);
    sta_->makeClock("clk",
                    clk_pins,
                    /*add_to_pins=*/false,
                    period,
                    {0.0f, 0.5f * period},
                    /*comment=*/"",
                    sta_->cmdMode());
    sta::Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
    ASSERT_NE(clk, nullptr);
    for (const char* pname : {"a1", "a2", "a3"}) {
      sta::Pin* pin = db_network_->findPin(pname);
      ASSERT_NE(pin, nullptr);
      sta_->setInputDelay(pin,
                          sta::RiseFallBoth::riseFall(),
                          clk,
                          sta::RiseFall::rise(),
                          /*ref_pin=*/nullptr,
                          /*source_latency_included=*/false,
                          /*network_latency_included=*/false,
                          sta::MinMaxAll::all(),
                          /*add=*/false,
                          ns(0.02),
                          sta_->cmdMode()->sdc());
    }
    for (const char* pname : {"y1", "y2"}) {
      sta::Pin* pin = db_network_->findPin(pname);
      ASSERT_NE(pin, nullptr);
      sta_->setOutputDelay(pin,
                           sta::RiseFallBoth::riseFall(),
                           clk,
                           sta::RiseFall::rise(),
                           /*ref_pin=*/nullptr,
                           /*source_latency_included=*/false,
                           /*network_latency_included=*/false,
                           sta::MinMaxAll::all(),
                           /*add=*/false,
                           ns(0.02),
                           sta_->cmdMode()->sdc());
    }

    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.estimateWireParasitics();
    resizer_.runRepairSetupPreamble();
    sta_->updateTiming(true);
    sta_->findRequireds();
  }
};

TEST(PrimalDualPolicyAcceptanceTest, RejectsTnsRegressionEvenWhenWnsImproves)
{
  PrimalDualPolicy::DesignSnap pre;
  pre.wns = -1.0e-10f;
  pre.tns = -5.0e-10f;
  pre.total_leakage = 1.0e-3;

  // Improving WNS by +5 ps while regressing TNS by -20 ps must be rejected.
  PrimalDualPolicy::DesignSnap after = pre;
  after.wns = -0.95e-10f;
  after.tns = -5.2e-10f;
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              after,
                                              /*replaced=*/3,
                                              /*over_area=*/false,
                                              /*setup_slack_margin=*/0.0f));

  // Improving WNS without regressing TNS is accepted.
  after.tns = -5.0e-10f;
  EXPECT_TRUE(PrimalDualPolicy::shouldAccept(pre,
                                             after,
                                             /*replaced=*/3,
                                             /*over_area=*/false,
                                             /*setup_slack_margin=*/0.0f));

  // Any cap/slew violation increase or over-area flag rejects the pass.
  after.cap_violations = 1;
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              after,
                                              /*replaced=*/3,
                                              /*over_area=*/false,
                                              /*setup_slack_margin=*/0.0f));
  after.cap_violations = 0;
  after.slew_violations = 1;
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              after,
                                              /*replaced=*/3,
                                              /*over_area=*/false,
                                              /*setup_slack_margin=*/0.0f));
  after.slew_violations = 0;
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              after,
                                              /*replaced=*/3,
                                              /*over_area=*/true,
                                              /*setup_slack_margin=*/0.0f));

  // Zero replacements or zero improvement must be rejected.
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              after,
                                              /*replaced=*/0,
                                              /*over_area=*/false,
                                              /*setup_slack_margin=*/0.0f));
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              pre,
                                              /*replaced=*/2,
                                              /*over_area=*/false,
                                              /*setup_slack_margin=*/0.0f));

  // WNS regression below setup_slack_margin must be rejected even with leakage
  // win.
  PrimalDualPolicy::DesignSnap wns_drop = pre;
  wns_drop.wns = -1.2e-10f;
  wns_drop.total_leakage = 0.5e-3;
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              wns_drop,
                                              /*replaced=*/2,
                                              /*over_area=*/false,
                                              /*setup_slack_margin=*/0.0f));

  // WNS drop staying >= setup_slack_margin with leakage win is accepted.
  PrimalDualPolicy::DesignSnap met_pre = pre;
  met_pre.wns = 2.0e-10f;
  met_pre.tns = 0.0f;
  PrimalDualPolicy::DesignSnap met_after = met_pre;
  met_after.wns = 1.0e-10f;
  met_after.total_leakage = 0.8e-3;
  EXPECT_TRUE(PrimalDualPolicy::shouldAccept(met_pre,
                                             met_after,
                                             /*replaced=*/2,
                                             /*over_area=*/false,
                                             /*setup_slack_margin=*/0.0f));

  // ERC-only improvement without timing regression is accepted.
  PrimalDualPolicy::DesignSnap erc_pre = pre;
  erc_pre.slew_violations = 2;
  PrimalDualPolicy::DesignSnap erc_after = erc_pre;
  erc_after.slew_violations = 1;
  EXPECT_TRUE(PrimalDualPolicy::shouldAccept(erc_pre,
                                             erc_after,
                                             /*replaced=*/1,
                                             /*over_area=*/false,
                                             /*setup_slack_margin=*/0.0f));

  // When Liberty omits leakage (total_leakage == 0), area reduction is
  // accepted.
  PrimalDualPolicy::DesignSnap no_leak_pre = met_pre;
  no_leak_pre.total_leakage = 0.0;
  no_leak_pre.total_area = 1.0e-10;
  PrimalDualPolicy::DesignSnap no_leak_after = no_leak_pre;
  no_leak_after.total_area = 0.9e-10;
  EXPECT_TRUE(PrimalDualPolicy::shouldAccept(no_leak_pre,
                                             no_leak_after,
                                             /*replaced=*/1,
                                             /*over_area=*/false,
                                             /*setup_slack_margin=*/0.0f));
}

TEST(PrimalDualPolicyAcceptanceTest, EnforcesMarginedTnsWhenSetupMarginPositive)
{
  const float margin = 2.0e-10f;
  PrimalDualPolicy::DesignSnap pre;
  pre.wns = 0.5e-10f;
  pre.tns = 0.0f;
  pre.margined_tns = -2.5e-10f;
  pre.total_leakage = 1.0e-3;

  // Flat WNS with margined-TNS improvement in (0, margin) must be accepted
  // even though unmargined TNS stays 0 -> 0 and leakage increases.
  PrimalDualPolicy::DesignSnap improved = pre;
  improved.margined_tns = -1.5e-10f;
  improved.total_leakage = 1.2e-3;
  EXPECT_TRUE(PrimalDualPolicy::shouldAccept(pre,
                                             improved,
                                             /*replaced=*/2,
                                             /*over_area=*/false,
                                             margin));

  // Improving WNS slightly while regressing margined TNS (pushing endpoints
  // below margin while unmargined TNS stays 0 -> 0) must be rejected.
  PrimalDualPolicy::DesignSnap regressed = pre;
  regressed.wns = 0.6e-10f;
  regressed.margined_tns = -3.0e-10f;
  EXPECT_FALSE(PrimalDualPolicy::shouldAccept(pre,
                                              regressed,
                                              /*replaced=*/2,
                                              /*over_area=*/false,
                                              margin));
}

TEST(PrimalDualPolicyAcceptanceTest, EarlySkipAndUpsizeFilterBehaveCorrectly)
{
  // Already timing-met and ERC-clean designs skip immediately.
  PrimalDualPolicy::DesignSnap clean;
  clean.leaf_instances = 5000;
  clean.failing_endpoints = 0;
  EXPECT_TRUE(
      PrimalDualPolicy::shouldSkipBeforeSolve(clean, /*gpu_enabled=*/false));
  EXPECT_TRUE(
      PrimalDualPolicy::shouldSkipBeforeSolve(clean, /*gpu_enabled=*/true));

  // If ERC violations exist, do not skip even with 0 failing setup endpoints.
  clean.cap_violations = 2;
  EXPECT_FALSE(
      PrimalDualPolicy::shouldSkipBeforeSolve(clean, /*gpu_enabled=*/false));
  clean.cap_violations = 0;
  clean.slew_violations = 1;
  EXPECT_FALSE(
      PrimalDualPolicy::shouldSkipBeforeSolve(clean, /*gpu_enabled=*/false));

  // Huge (>=1M) CPU-only designs with tiny FEP (<10) skip; GPU and FEP>=10 do
  // not skip.
  PrimalDualPolicy::DesignSnap huge_small_fep;
  huge_small_fep.leaf_instances = 1000000;
  huge_small_fep.failing_endpoints = 9;
  EXPECT_TRUE(PrimalDualPolicy::shouldSkipBeforeSolve(huge_small_fep,
                                                      /*gpu_enabled=*/false));
  EXPECT_FALSE(PrimalDualPolicy::shouldSkipBeforeSolve(huge_small_fep,
                                                       /*gpu_enabled=*/true));
  huge_small_fep.failing_endpoints = 10;
  EXPECT_FALSE(PrimalDualPolicy::shouldSkipBeforeSolve(huge_small_fep,
                                                       /*gpu_enabled=*/false));

  // Medium/large chips (e.g. 540k with FEP=3) still run on CPU.
  PrimalDualPolicy::DesignSnap med_small_fep;
  med_small_fep.leaf_instances = 540000;
  med_small_fep.failing_endpoints = 3;
  EXPECT_FALSE(PrimalDualPolicy::shouldSkipBeforeSolve(med_small_fep,
                                                       /*gpu_enabled=*/false));

  // Upsize / faster-Vt filter keeps larger-area and same-area higher-leakage
  // cells, and filters out area downsizes and same-area slower-Vt cells.
  EXPECT_TRUE(
      PrimalDualPolicy::isUpsizeOrFasterVt(1.0e-12, 2.0e-12, 1.0e-8f, 2.0e-8f));
  EXPECT_TRUE(
      PrimalDualPolicy::isUpsizeOrFasterVt(1.0e-12, 1.0e-12, 1.0e-8f, 3.0e-8f));
  EXPECT_FALSE(
      PrimalDualPolicy::isUpsizeOrFasterVt(2.0e-12, 1.0e-12, 2.0e-8f, 1.0e-8f));
  EXPECT_FALSE(
      PrimalDualPolicy::isUpsizeOrFasterVt(1.0e-12, 1.0e-12, 3.0e-8f, 1.0e-8f));
  EXPECT_FALSE(PrimalDualPolicy::isUpsizeOrFasterVt(
      1.0e-12, 1.0e-12, std::nullopt, std::nullopt));
}

TEST_F(TestPrimalDualPolicy, OptimizerPrimalDualPhaseImprovesSetup)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float tns_before
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  opt.run();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float tns_after
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before);
  EXPECT_GE(tns_after, tns_before - 1.0e-12f);
}

TEST_F(TestPrimalDualPolicy, RollsBackCleanlyWhenOverMaxArea)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  std::map<std::string, std::string> masters_before;
  for (odb::dbInst* inst : block_->getInsts()) {
    masters_before[inst->getName()] = inst->getMaster()->getName();
  }
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float tns_before
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));

  // Cap utilization at +10% above the current design area so tentative
  // upsizing exceeds overMaxArea() and exercises journalRestore() +
  // recountDesignAreaAfterUndo().
  const double tight_util = 1.1 * (resizer_.designArea() / resizer_.coreArea());
  resizer_.setMaxUtilization(tight_util);
  ASSERT_FALSE(resizer_.overMaxArea());

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  opt.run();

  EXPECT_FALSE(resizer_.overMaxArea());
  EXPECT_EQ(resizer_.acceptedLegacyMoveCount(), 0);

  std::map<std::string, std::string> masters_after;
  for (odb::dbInst* inst : block_->getInsts()) {
    masters_after[inst->getName()] = inst->getMaster()->getName();
  }
  EXPECT_EQ(masters_after, masters_before);

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float tns_after
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));
  EXPECT_NEAR(wns_after, wns_before, 1.0e-12f);
  EXPECT_NEAR(tns_after, tns_before, 1.0e-12f);
}

TEST_F(TestPrimalDualPolicy, HandlesZeroSizableInstancesCleanly)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  for (odb::dbInst* inst : block_->getInsts()) {
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  }
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  opt.run();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_NEAR(wns_after, wns_before, 1.0e-12f);
}

TEST_F(TestPrimalDualPolicy, HandlesAlreadyMetTimingWithoutRegression)
{
  loadRepairSetup2(/*period_ns=*/10.0);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_GT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  const bool repaired = opt.run();
  EXPECT_EQ(repaired, resizer_.acceptedLegacyMoveCount() > 0);

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float tns_after
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));
  EXPECT_GE(wns_after, 0.0f);
  EXPECT_GE(tns_after, -1.0e-12f);
}

TEST_F(TestPrimalDualPolicy,
       StandalonePrimalDualReturnsTrueWhenClosingAllViolations)
{
  loadRepairSetup2(/*period_ns=*/0.30);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  const bool repaired = opt.run();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GE(wns_after, 0.0f);
  EXPECT_GT(resizer_.acceptedLegacyMoveCount(), 0);
  EXPECT_TRUE(repaired);
}

TEST_F(TestPrimalDualPolicy,
       PrimalDualBeforeLegacyReturnsTrueWhenClosingAllViolations)
{
  loadRepairSetup2(/*period_ns=*/0.30);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL LEGACY";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  logger_.redirectStringBegin();
  const bool repaired = opt.run();
  const std::string log_output = logger_.redirectStringEnd();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GE(wns_after, 0.0f);
  EXPECT_GT(resizer_.acceptedLegacyMoveCount(), 0);
  EXPECT_TRUE(repaired);
  EXPECT_EQ(log_output.find("RSZ-0098"), std::string::npos);
  EXPECT_EQ(log_output.find("RSZ-0100"), std::string::npos);
  EXPECT_NE(log_output.find("RSZ-0051"), std::string::npos);

  // Re-running on the same Optimizer instance after timing is met must reset
  // committer state and report no setup violations.
  logger_.redirectStringBegin();
  const bool repaired_again = opt.run();
  const std::string second_log = logger_.redirectStringEnd();
  EXPECT_FALSE(repaired_again);
  EXPECT_NE(second_log.find("RSZ-0098"), std::string::npos);
}

TEST_F(TestPrimalDualPolicy,
       PrimalDualBeforeLegacyReturnsFalseOnAlreadyCleanDesign)
{
  loadRepairSetup2(/*period_ns=*/10.0);
  // Keep instances FIRM so PRIMAL_DUAL makes no ERC edits and LEGACY sees an
  // untouched design with zero setup violations.
  for (odb::dbInst* inst : block_->getInsts()) {
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  }
  ASSERT_GT(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())), 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL LEGACY";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  logger_.redirectStringBegin();
  const bool repaired = opt.run();
  const std::string log_output = logger_.redirectStringEnd();

  EXPECT_FALSE(repaired);
  EXPECT_EQ(resizer_.acceptedLegacyMoveCount(), 0);
  EXPECT_NE(log_output.find("RSZ-0098"), std::string::npos);
}

TEST_F(TestPrimalDualPolicy,
       PrimalDualBeforeLegacyComposesWithRemainingViolations)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL LEGACY";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  const bool repaired = opt.run();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_TRUE(repaired);
  EXPECT_GT(wns_after, wns_before);
}

TEST(PrimalDualPolicyStepBudgetTest, MaxIterationsCapsWithoutInflating)
{
  PrimalDualPolicy::DesignSnap standard;
  standard.leaf_instances = 1000;
  standard.failing_endpoints = 50;
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(standard, false, -1), 80);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(standard, false, 0), 80);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(standard, false, 1), 1);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(standard, false, 1000), 80);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(standard, false, 12), 12);

  PrimalDualPolicy::DesignSnap large_cpu_small_fep;
  large_cpu_small_fep.leaf_instances = 100000;
  large_cpu_small_fep.failing_endpoints = 5;
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(large_cpu_small_fep, false, -1),
            30);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(large_cpu_small_fep, false, 0),
            30);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(large_cpu_small_fep, false, 1),
            1);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(large_cpu_small_fep, false, 1000),
            30);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(large_cpu_small_fep, false, 10),
            10);
  EXPECT_EQ(PrimalDualPolicy::resolveNumSteps(large_cpu_small_fep, true, 1000),
            80);
}

TEST_F(TestPrimalDualPolicy, RepairsPositiveSlackBelowSetupMargin)
{
  loadRepairSetup2(/*period_ns=*/0.40);
  const float margin = ns(0.20);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float tns_before
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));
  ASSERT_GT(wns_before, 0.0f);
  ASSERT_LT(wns_before, margin);
  ASSERT_NEAR(tns_before, 0.0f, 1.0e-12f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  cfg.setup_slack_margin = margin;
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  const bool repaired = opt.run();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_TRUE(repaired);
  EXPECT_GT(resizer_.acceptedLegacyMoveCount(), 0);
  EXPECT_GT(wns_after, wns_before);
}

TEST_F(TestPrimalDualPolicy, ComposesWithParallelEvalPhase)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL PARALLEL_EVAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  opt.run();

  sta_->updateTiming(true);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before);
}

}  // namespace

}  // namespace rsz
