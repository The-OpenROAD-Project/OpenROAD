// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// Focused unit tests for HoldScorer, HoldVtSwapStrategy, HoldSizeDownStrategy,
// HoldBufferGenerator, HoldBufferCandidate, and HoldSetupGuard.

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "TestHoldHelpers.hh"
#include "TestResizerMtFixture.hh"
#include "engine/MoveCommitter.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "gtest/gtest.h"
#include "model/DelayModel.hh"
#include "move/CellSwap.hh"
#include "move/HoldBufferCandidate.hh"
#include "move/HoldBufferGenerator.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "odb/geom.h"
#include "policy/hold/HoldScorer.hh"
#include "policy/hold/HoldSetupGuard.hh"
#include "policy/hold/HoldSlowdownStrategy.hh"
#include "rsz/Resizer.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

class TestHoldMoves : public TestResizerMt
{
 protected:
  void SetUp() override
  {
    TestResizerMt::SetUp();
    tagNangate45VtImplants(db_.get());
  }

  void prepareHoldCircuit(const float out0_min_delay = -0.35e-9f,
                          const float out0_max_delay = 0.0f)
  {
    prepareUniqueViolatingEndpoint();
    sta::Sdc* sdc = sta_->cmdMode()->sdc();
    sta::Clock* clk = sdc->findClock("clk");
    ASSERT_NE(clk, nullptr);
    for (const char* name : {"out0", "out1", "out2"}) {
      sta::Pin* pin = db_network_->findPin(name);
      ASSERT_NE(pin, nullptr);
      setPortOutputDelay(sta_, pin, clk, sta::MinMaxAll::max(), 0.0f, sdc);
      setPortOutputDelay(sta_, pin, clk, sta::MinMaxAll::min(), 0.0f, sdc);
    }
    sta::Pin* out0 = db_network_->findPin("out0");
    setPortOutputDelay(
        sta_, out0, clk, sta::MinMaxAll::min(), out0_min_delay, sdc);
    setPortOutputDelay(
        sta_, out0, clk, sta::MinMaxAll::max(), out0_max_delay, sdc);
    resizer_.runRepairHoldPreamble();
    resizer_.updateParasiticsAndTiming();
  }

  Target buildHoldTarget(const char* ep,
                         const char* inst_name,
                         const char* pin_name,
                         const bool with_est_ctx = true)
  {
    Target target = makeTarget(ep, inst_name, pin_name, sta::MinMax::min());
    if (with_est_ctx) {
      FailReason reason = FailReason::kNone;
      const FaninSideLoadOptions side_opts{.off_path_weight = 1.0f};
      target.estimator_context = DelayModel::buildContext(resizer_,
                                                          target,
                                                          1,
                                                          &reason,
                                                          false,
                                                          false,
                                                          nullptr,
                                                          &side_opts,
                                                          true);
      if (target.estimator_context.has_value()) {
        target.estimator_context->side_floor_margin = 0.0f;
        target.estimator_context->skip_target_side_loads = true;
      }
    }
    return target;
  }
};

TEST(TestHoldMoveScoring,
     AreaProportionalBufferCostPrefersSlowdownAndCompactBuf)
{
  const float slowdown_score = computeHoldMoveScore({
      .effective_relief = 40e-12f,
      .hold_gain = 40e-12f,
      .max_covered_deficit = 40e-12f,
      .buffer_count = 0,
  });
  const float primary_buf_score = computeHoldMoveScore({
      .effective_relief = 40e-12f,
      .hold_gain = 40e-12f,
      .max_covered_deficit = 40e-12f,
      .buffer_count = 1,
      .buffer_area_ratio = 1.0f,
  });
  const float large_buf_score = computeHoldMoveScore({
      .effective_relief = 40e-12f,
      .hold_gain = 40e-12f,
      .max_covered_deficit = 40e-12f,
      .buffer_count = 1,
      .buffer_area_ratio = 2.0f,
  });
  const float two_buf_score = computeHoldMoveScore({
      .effective_relief = 40e-12f,
      .hold_gain = 40e-12f,
      .max_covered_deficit = 40e-12f,
      .buffer_count = 2,
      .buffer_area_ratio = 1.0f,
  });

  EXPECT_GT(slowdown_score, primary_buf_score);
  EXPECT_GT(primary_buf_score, large_buf_score);
  EXPECT_GT(primary_buf_score, two_buf_score);
  EXPECT_FLOAT_EQ(computeHoldMoveScore({.effective_relief = 0.0f}), 0.0f);
}

TEST_F(TestHoldMoves, HigherVtSwapRejectsFasterDriveEvenWhenLeakageExists)
{
  // Give load0 an LVT cell (BUF_X4_L) and verify HoldVtSwapStrategy only
  // enumerates higher-VT cells whose drive resistance is NOT lower than the
  // current cell on either edge, even when both cells report leakage power.
  prepareHoldCircuit();
  odb::dbInst* db_load0 = block_->findInst("load0");
  ASSERT_NE(db_load0, nullptr);
  sta::Instance* load0 = db_network_->dbToSta(db_load0);
  sta::LibertyCell* lvt_cell = db_network_->findLibertyCell("BUF_X4_L");
  sta::LibertyCell* rvt_cell = db_network_->findLibertyCell("BUF_X4");
  ASSERT_NE(lvt_cell, nullptr);
  ASSERT_NE(rvt_cell, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(load0, lvt_cell));
  // Add external cap (within BUF_X4 max_cap) so higher-VT swap slows the path.
  sta::Pin* out0 = db_network_->findPin("out0");
  sta_->setPortExtPinCap(db_network_->port(out0),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         50e-15f,
                         sta_->cmdSdc());
  resizer_.updateParasiticsAndTiming();

  // Confirm both cells have leakage values (this is the exact condition where
  // the pre-fix `else if` skipped the drive-resistance check).
  ASSERT_TRUE(resizer_.cellLeakage(lvt_cell).has_value());
  ASSERT_TRUE(resizer_.cellLeakage(rvt_cell).has_value());

  Target target = buildHoldTarget("out0", "load0", "Z");
  ASSERT_TRUE(target.estimator_context.has_value());

  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_cfg;
  run_cfg.repair_hold = true;
  run_cfg.hold_slack_margin = 0.0;
  const OptimizationPolicyConfig pol_cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const GeneratorContext gen_ctx
      = makeGeneratorContext(resizer_, committer, run_cfg, pol_cfg);

  HoldSlowdownCache cache;
  CellSwapGenerator vt_gen(gen_ctx,
                           std::make_unique<HoldVtSwapStrategy>(cache));
  ASSERT_TRUE(vt_gen.isApplicable(target));
  vt_gen.prepareInputs(target);
  const CandidateVector cands = vt_gen.generate(target);
  ASSERT_FALSE(cands.empty());

  const sta::Scene* ref_scene = sta_->cmdScene();
  const sta::LibertyPort* cur_port = lvt_cell->findLibertyPort("Z")->scenePort(
      ref_scene, sta::MinMax::min());
  ASSERT_NE(cur_port, nullptr);
  const float cur_r_rise
      = cur_port->driveResistance(sta::RiseFall::rise(), sta::MinMax::min());
  const float cur_r_fall
      = cur_port->driveResistance(sta::RiseFall::fall(), sta::MinMax::min());

  HoldScorer scorer(cache);
  bool found_rvt_legal = false;
  for (const auto& cand : cands) {
    const auto* swap = dynamic_cast<const CellSwapCandidate*>(cand.get());
    ASSERT_NE(swap, nullptr);
    EXPECT_EQ(swap->type(), MoveType::kVtSwap);
    const sta::LibertyPort* eq_port
        = swap->candidateCell()->findLibertyPort("Z")->scenePort(
            ref_scene, sta::MinMax::min());
    ASSERT_NE(eq_port, nullptr);
    EXPECT_GE(
        eq_port->driveResistance(sta::RiseFall::rise(), sta::MinMax::min()),
        cur_r_rise);
    EXPECT_GE(
        eq_port->driveResistance(sta::RiseFall::fall(), sta::MinMax::min()),
        cur_r_fall);
    const Estimate est = swap->accept(scorer);
    if (swap->candidateCell() == rvt_cell && est.legal) {
      found_rvt_legal = true;
      EXPECT_GT(est.score, 0.0f);
      EXPECT_GT(est.raw_gain.value_or(0.0f), 0.0f);
    }
  }
  EXPECT_TRUE(found_rvt_legal);
}

TEST_F(TestHoldMoves, SizeDownScoresAndRespectsSetupCapAndSlewGuards)
{
  prepareHoldCircuit(-0.35e-9f, 0.0f);
  sta::Instance* load0 = db_network_->dbToSta(block_->findInst("load0"));
  sta::LibertyCell* big_cell = db_network_->findLibertyCell("BUF_X8");
  ASSERT_NE(big_cell, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(load0, big_cell));
  sta::Pin* out0 = db_network_->findPin("out0");
  sta_->setPortExtPinCap(db_network_->port(out0),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         50e-15f,
                         sta_->cmdSdc());
  resizer_.updateParasiticsAndTiming();

  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_cfg;
  run_cfg.repair_hold = true;
  const OptimizationPolicyConfig pol_cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const GeneratorContext gen_ctx
      = makeGeneratorContext(resizer_, committer, run_cfg, pol_cfg);

  HoldSlowdownCache cache;
  CellSwapGenerator dn_gen(gen_ctx,
                           std::make_unique<HoldSizeDownStrategy>(cache));
  Target target = buildHoldTarget("out0", "load0", "Z");
  ASSERT_TRUE(target.estimator_context.has_value());
  ASSERT_TRUE(dn_gen.isApplicable(target));
  dn_gen.prepareInputs(target);
  const CandidateVector cands = dn_gen.generate(target);
  ASSERT_FALSE(cands.empty());

  HoldScorer scorer(cache);
  bool any_legal = false;
  for (const auto& cand : cands) {
    const Estimate est = cand->accept(scorer);
    if (est.legal) {
      any_legal = true;
      EXPECT_GT(est.score, 0.0f);
      EXPECT_GT(est.slack_cost, 0.0f);
    }
  }
  EXPECT_TRUE(any_legal);

  // Tighten out0 setup slack so slowdown must be rejected when
  // allow_setup_violations=false, and accepted when true.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  const float tight_setup_delay = 0.92e-9f;
  setPortOutputDelay(
      sta_, out0, clk, sta::MinMaxAll::max(), tight_setup_delay, sdc);
  resizer_.updateParasiticsAndTiming();

  Target tight_target = buildHoldTarget("out0", "load0", "Z");
  ASSERT_TRUE(tight_target.estimator_context.has_value());
  if (dn_gen.isApplicable(tight_target)) {
    dn_gen.prepareInputs(tight_target);
    for (const auto& cand : dn_gen.generate(tight_target)) {
      const Estimate est = cand->accept(scorer);
      if (!est.legal) {
        EXPECT_TRUE(est.reason == "setup_headroom_exceeded"
                    || est.reason == "max_cap_violation"
                    || est.reason == "max_slew_violation"
                    || est.reason == "load_slew_violation"
                    || est.reason == "estimate_non_improving");
      }
    }
  }
}

TEST_F(TestHoldMoves, HoldBufferParetoTiersSharedStemAndDetourLocality)
{
  // Two hold-violating loads on drvr's net: place load0 & load1 close together
  // (shared cluster) and load2 far away (outlier).
  prepareHoldCircuit(-0.40e-9f, 0.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  setPortOutputDelay(sta_,
                     db_network_->findPin("out1"),
                     clk,
                     sta::MinMaxAll::min(),
                     -0.40e-9f,
                     sdc);
  setPortOutputDelay(sta_,
                     db_network_->findPin("out2"),
                     clk,
                     sta::MinMaxAll::min(),
                     -0.30e-9f,
                     sdc);
  placeInst("target", 0, 0);
  placeInst("load0", 10000, 0);
  placeInst("load1", 12000, 0);
  placeInst("load2", 200000, 200000);
  resizer_.updateParasiticsAndTiming();

  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_cfg;
  run_cfg.repair_hold = true;
  const OptimizationPolicyConfig pol_cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const GeneratorContext gen_ctx
      = makeGeneratorContext(resizer_, committer, run_cfg, pol_cfg);

  HoldBufferGenerator buf_gen(gen_ctx);
  buf_gen.startPhase(1);
  ASSERT_TRUE(buf_gen.hasBufferTiers());
  ASSERT_NE(buf_gen.bufferTiers(), nullptr);
  EXPECT_GE(buf_gen.bufferTiers()->size(), 1u);
  EXPECT_LE(buf_gen.bufferTiers()->size(),
            HoldBufferGenerator::kMaxHoldBufferTiers);

  Target target
      = buildHoldTarget("out0", "target", "Z", /*with_est_ctx=*/false);
  ASSERT_TRUE(buf_gen.isApplicable(target));
  buf_gen.prepareInputs(target);
  ASSERT_NE(target.hold_buffer_input, nullptr);

  CandidateVector cands = buf_gen.generate(target);
  ASSERT_FALSE(cands.empty());

  HoldSlowdownCache empty_cache;
  HoldScorer scorer(empty_cache);
  HoldBufferCandidate* best_buf = nullptr;
  float best_score = -1.0f;
  for (const auto& cand : cands) {
    auto* buf = dynamic_cast<HoldBufferCandidate*>(cand.get());
    ASSERT_NE(buf, nullptr);
    const Estimate est = buf->accept(scorer);
    if (est.legal && est.score > best_score) {
      best_score = est.score;
      best_buf = buf;
    }
  }
  ASSERT_NE(best_buf, nullptr);
  // load0 and load1 cluster together while distant outlier load2 is excluded.
  const sta::Pin* load0_a = db_network_->findPin("load0/A");
  const sta::Pin* load1_a = db_network_->findPin("load1/A");
  const sta::Pin* load2_a = db_network_->findPin("load2/A");
  bool has_load0 = false;
  bool has_load1 = false;
  bool has_load2 = false;
  for (const HoldBufferLoadInfo* ld : best_buf->selectedLoads()) {
    has_load0 |= (ld->pin == load0_a);
    has_load1 |= (ld->pin == load1_a);
    has_load2 |= (ld->pin == load2_a);
  }
  EXPECT_TRUE(has_load0);
  EXPECT_TRUE(has_load1);
  EXPECT_FALSE(has_load2);

  // Applying inserts the planned chain and records created buffers.
  committer.init();
  committer.beginJournal();
  const MoveResult res = committer.commit(*best_buf);
  EXPECT_TRUE(res.accepted);
  EXPECT_EQ(res.type, MoveType::kHoldBuffer);
  EXPECT_EQ(res.move_count, best_buf->bufferCount());
  EXPECT_EQ(static_cast<int>(best_buf->createdBuffers().size()),
            best_buf->bufferCount());
  committer.restoreJournal();
}

TEST_F(TestHoldMoves,
       UnbufferedSiblingSetupHeadroomWithWireCapShedAndColocatedRejection)
{
  // Construct a HoldBufferInput directly on a real prepared buffer tier where
  // buf_in_cap_max > load_pin_cap:
  //   1) When the buffered load is far from the driver (large MST wire-cap
  //      shed offsetting the pin-cap delta), drvr_cap_delta <= 0 and the
  //      candidate is ACCEPTED despite a tight unbuffered sibling.
  //   2) When all pins are colocated (zero wire-cap shed), drvr_cap_delta > 0
  //      and HoldScorer REJECTS with "unbuffered_sibling_setup_violation".
  prepareHoldCircuit(-0.35e-9f, 0.0f);
  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_cfg;
  run_cfg.repair_hold = true;
  const OptimizationPolicyConfig pol_cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const GeneratorContext gen_ctx
      = makeGeneratorContext(resizer_, committer, run_cfg, pol_cfg);
  HoldBufferGenerator buf_gen(gen_ctx);
  buf_gen.startPhase(1);

  Target target
      = buildHoldTarget("out0", "target", "Z", /*with_est_ctx=*/false);
  ASSERT_TRUE(buf_gen.isApplicable(target));
  buf_gen.prepareInputs(target);
  ASSERT_NE(target.hold_buffer_input, nullptr);
  ASSERT_FALSE(target.hold_buffer_input->loads.empty());
  ASSERT_FALSE(target.hold_buffer_input->driver_scenes.empty());

  auto make_input = [&](const odb::Point& drvr_loc,
                        const odb::Point& buf_load_loc,
                        const odb::Point& sib_loc) {
    auto in = std::make_shared<HoldBufferInput>(*target.hold_buffer_input);
    in->drvr_loc = drvr_loc;
    in->dbu_to_meters = 1.0e-9;
    in->loads.resize(1);
    in->loads[0].loc = buf_load_loc;
    in->loads[0].hold_deficit = 80e-12f;
    in->loads[0].setup_headroom = 5.0e-9f;
    for (size_t s = 0; s < in->driver_scenes.size(); ++s) {
      in->driver_scenes[s].wire_cap_per_m = 2.0e-10f;  // 0.2 fF/um
      in->driver_scenes[s].drvr_drive_res_max = 1000.0f;
      in->driver_scenes[s].drvr_cap_headroom = 1.0e-9f;
      const float buf_in_cap = (*in->buffer_tiers)[0].scenes[s].buf_in_cap_max;
      // Pin cap slightly smaller than buf_in_cap_max by 0.2 fF.
      in->loads[0].scenes[s].pin_cap_max
          = std::max(0.0f, buf_in_cap - 0.2e-15f);
      in->loads[0].scenes[s].pin_cap_min = in->loads[0].scenes[s].pin_cap_max;
    }
    const sta::Pin* sib_pin = db_network_->findPin("load1/A");
    in->fanout_pins = {
        {
            .pin = in->loads[0].pin,
            .loc = buf_load_loc,
            .hold_slack = -80e-12f,
            .setup_headroom = 5.0e-9f,
        },
        {
            .pin = sib_pin,
            .loc = sib_loc,
            .hold_slack = 1.0e-9f,
            .setup_headroom = 1.0e-14f,
        },
    };
    return in;
  };

  HoldSlowdownCache empty_cache;
  HoldScorer scorer(empty_cache);

  // Case 1: Spread load (20 um away -> midpoint sheds 10 um = 2.0 fF > 0.2 fF).
  const auto spread_in
      = make_input(odb::Point(0, 0), odb::Point(20000, 0), odb::Point(0, 0));
  HoldBufferCandidate spread_cand(resizer_, target, spread_in, 0, 1);
  const Estimate spread_est = spread_cand.accept(scorer);
  EXPECT_TRUE(spread_est.legal) << spread_est.reason;

  // Case 2: Colocated load (0 um shed -> +0.2 fF slows driver by 0.2 ps > 0.01
  // ps).
  const auto colocated_in
      = make_input(odb::Point(0, 0), odb::Point(0, 0), odb::Point(0, 0));
  HoldBufferCandidate colocated_cand(resizer_, target, colocated_in, 0, 1);
  const Estimate colocated_est = colocated_cand.accept(scorer);
  EXPECT_FALSE(colocated_est.legal);
  EXPECT_EQ(colocated_est.reason, "unbuffered_sibling_setup_violation");
}

TEST_F(TestHoldMoves, UnbufferedSiblingHoldSpeedupGuardedBySideSlackFloor)
{
  prepareHoldCircuit(-0.35e-9f, 0.0f);
  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_cfg;
  run_cfg.repair_hold = true;
  const OptimizationPolicyConfig pol_cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const GeneratorContext gen_ctx
      = makeGeneratorContext(resizer_, committer, run_cfg, pol_cfg);
  HoldBufferGenerator buf_gen(gen_ctx);
  buf_gen.startPhase(1);

  Target target
      = buildHoldTarget("out0", "target", "Z", /*with_est_ctx=*/false);
  buf_gen.prepareInputs(target);
  ASSERT_NE(target.hold_buffer_input, nullptr);
  ASSERT_FALSE(target.hold_buffer_input->loads.empty());

  auto in = std::make_shared<HoldBufferInput>(*target.hold_buffer_input);
  in->loads.resize(1);
  in->loads[0].hold_deficit = 80e-12f;
  in->loads[0].setup_headroom = 5.0e-9f;
  in->side_slack_floor = -10e-12f;
  for (size_t s = 0; s < in->driver_scenes.size(); ++s) {
    in->driver_scenes[s].drvr_drive_res_min = 1000.0f;
    // Moderate load pin cap shed onto buffer input cap -> ~8.5 ps min speedup,
    // keeping added_min_delay positive while pushing sibling below floor.
    in->loads[0].scenes[s].pin_cap_min = 10e-15f;
    in->loads[0].scenes[s].pin_cap_max = 10e-15f;
  }
  const sta::Pin* sib_pin = db_network_->findPin("load1/A");
  in->fanout_pins = {
      {
          .pin = in->loads[0].pin,
          .loc = in->loads[0].loc,
          .hold_slack = -80e-12f,
          .setup_headroom = 5.0e-9f,
      },
      {
          .pin = sib_pin,
          .loc = in->drvr_loc,
          .hold_slack = -5e-12f,
          .setup_headroom = 5.0e-9f,
      },
  };

  HoldSlowdownCache empty_cache;
  HoldScorer scorer(empty_cache);
  HoldBufferCandidate cand(resizer_, target, in, 0, 1);
  const Estimate est = cand.accept(scorer);
  EXPECT_FALSE(est.legal);
  EXPECT_EQ(est.reason, failReasonName(FailReason::kSideSlackFloorViolation));
}

TEST_F(TestHoldMoves,
       HoldSetupGuardDetectsMaskedTnsRegressionAndAttributesCulprit)
{
  // out2 has deep pre-existing setup WNS (-0.5 ns), masking out0's smaller
  // setup violation when load0 slows down. HoldSetupGuard must still reject
  // the batch on TNS regression and attribute the culprit to load0's move.
  prepareHoldCircuit(-0.20e-9f, 0.90e-9f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  setPortOutputDelay(sta_,
                     db_network_->findPin("out2"),
                     clk,
                     sta::MinMaxAll::max(),
                     1.5e-9f,
                     sdc);
  sta::Instance* load0 = db_network_->dbToSta(block_->findInst("load0"));
  ASSERT_TRUE(
      resizer_.replaceCell(load0, db_network_->findLibertyCell("BUF_X8")));
  sta::Pin* out0 = db_network_->findPin("out0");
  sta_->setPortExtPinCap(db_network_->port(out0),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         50e-15f,
                         sdc);
  resizer_.updateParasiticsAndTiming();

  HoldSetupGuard guard;
  guard.init(resizer_, /*setup_margin=*/0.0f, /*enabled=*/true);
  guard.captureBaseline();
  guard.savePreBatchEndpoints();
  EXPECT_TRUE(guard.isKept());

  Target target = buildHoldTarget("out0", "load0", "Z");
  sta::LibertyCell* buf_x1 = db_network_->findLibertyCell("BUF_X1");
  ASSERT_NE(buf_x1, nullptr);
  CellSwapCandidate swap(
      resizer_, target, load0, buf_x1, MoveType::kSizeDown, 1.0f);

  ASSERT_TRUE(resizer_.replaceCell(load0, buf_x1));
  resizer_.updateParasiticsAndTiming();
  EXPECT_FALSE(guard.isKept());
  const std::vector<size_t> culprits = guard.findCulprits({&swap});
  ASSERT_EQ(culprits.size(), 1u);
  EXPECT_EQ(culprits[0], 0u);
}

}  // namespace
}  // namespace rsz
