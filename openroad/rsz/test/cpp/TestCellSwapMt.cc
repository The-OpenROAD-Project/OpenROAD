// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// VtSwapMt, SizeUpMt and SwapPinsMt moves.

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "DelayEstimator.hh"
#include "MoveCommitter.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "SizeUpMtCandidate.hh"
#include "SizeUpMtGenerator.hh"
#include "SwapPinsMtCandidate.hh"
#include "TestResizerMtFixture.hh"
#include "VtSwapMtCandidate.hh"
#include "gtest/gtest.h"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"

namespace rsz {

TEST_F(TestResizerMt, SwapPinsMtCandidateChargesDisplacedSignal)
{
  resizer_.runRepairSetupPreamble();
  Target target = makeTarget("path_out", "path_target", "ZN");
  sta::Instance* nand = db_network_->dbToSta(block_->findInst("path_target"));
  sta::LibertyCell* cell = sta_->network()->libertyCell(nand);
  ASSERT_NE(cell, nullptr);
  sta::LibertyPort* a1 = cell->findLibertyPort("A1");
  sta::LibertyPort* a2 = cell->findLibertyPort("A2");
  sta::LibertyPort* zn = cell->findLibertyPort("ZN");
  ASSERT_TRUE(a1 != nullptr && a2 != nullptr && zn != nullptr);
  const std::shared_ptr<const SwapPinsMtInput> input
      = std::make_shared<const SwapPinsMtInput>(SwapPinsMtInput{
          .input_port = a1,
          .input_delay = 50e-12f,
          .equivalents = {},
      });

  // Without a displaced signal the score is the plain arc delay difference.
  SwapPinsMtCandidate plain(
      resizer_, target, input, {.port = a2, .delay = 40e-12f});
  const Estimate plain_estimate = plain.estimate();
  EXPECT_TRUE(plain_estimate.legal);
  EXPECT_FLOAT_EQ(plain_estimate.score, 10e-12f);
  EXPECT_FALSE(plain_estimate.side_loss.has_value());

  // The side model reads its floor, margin and weight from the context.
  target.estimator_context = EstimatorContext{};
  target.estimator_context->side_slack_floor = -100e-12f;
  target.estimator_context->side_floor_margin = 1.0f;
  target.estimator_context->fanin_side_loss_weight = 1.0f;
  const sta::Pin* victim = sta_->network()->findPin(nand, a2);
  ASSERT_NE(victim, nullptr);

  // A positive-slack victim keeps the whole gain.
  SwapPinsMtCandidate safe(
      resizer_,
      target,
      input,
      {.port = a2, .delay = 40e-12f, .pin = victim, .slack = 20e-12f});
  const Estimate safe_estimate = safe.estimate();
  EXPECT_TRUE(safe_estimate.legal);
  EXPECT_FLOAT_EQ(safe_estimate.score, 10e-12f);
  ASSERT_TRUE(safe_estimate.side_loss.has_value());
  EXPECT_FLOAT_EQ(*safe_estimate.side_loss, 0.0f);

  // A negative-slack victim pays the full gain back, so the swap is rejected.
  SwapPinsMtCandidate wash(
      resizer_,
      target,
      input,
      {.port = a2, .delay = 40e-12f, .pin = victim, .slack = -5e-12f});
  const Estimate wash_estimate = wash.estimate();
  EXPECT_FALSE(wash_estimate.legal);
  ASSERT_TRUE(wash_estimate.side_loss.has_value());
  EXPECT_FLOAT_EQ(*wash_estimate.side_loss, 10e-12f);
  EXPECT_EQ(wash_estimate.reason, std::string("side_loss_non_improving"));

  // A victim dropping below the worst-slack floor is rejected even with gain.
  target.estimator_context->side_slack_floor = 0.0f;
  target.estimator_context->side_floor_margin = 0.0f;
  SwapPinsMtCandidate floored(
      resizer_,
      target,
      input,
      {.port = a2, .delay = 40e-12f, .pin = victim, .slack = 5e-12f});
  EXPECT_FALSE(floored.estimate().legal);
  target.estimator_context->side_floor_margin = 1.0f;
  EXPECT_TRUE(floored.estimate().legal);

  // Batch impact names the instance and both input pins for conflict checks.
  const MoveImpact impact = plain.impact();
  EXPECT_TRUE(impact.complete);
  ASSERT_EQ(impact.write_instances.size(), 1u);
  EXPECT_EQ(impact.write_instances.front(), nand);
  EXPECT_EQ(impact.reconnect_pins.size(), 2u);
  EXPECT_EQ(impact.timing_effect_nets.size(), 3u);
}

TEST_F(TestResizerMt, SizeUpMtCandidateAppliesCellCost)
{
  Resizer& resizer = resizer_;
  resizer.runRepairSetupPreamble();
  Target target = makeTarget("out0", "target", "Z");

  FailReason fail_reason = FailReason::kNone;
  const std::optional<EstimatorContext> estimator_context
      = DelayEstimator::buildContext(resizer, target, 0, &fail_reason);
  ASSERT_TRUE(estimator_context.has_value()) << failReasonName(fail_reason);
  if (!estimator_context.has_value()) {
    return;
  }
  target.estimator_context = estimator_context;

  sta::Instance* target_inst = target.inst(resizer);
  ASSERT_NE(target_inst, nullptr);

  sta::LibertyCell* replacement_cell
      = sta_->network()->findLibertyCell("BUF_X16");
  ASSERT_NE(replacement_cell, nullptr);

  const DelayEstimate raw_estimate
      = DelayEstimator::estimate(estimator_context.value(), replacement_cell);
  ASSERT_TRUE(raw_estimate.legal);

  // The policy applies the move weight; the candidate scores its own gain.
  SizeUpMtCandidate cheapest_candidate(resizer,
                                       target,
                                       target_inst,
                                       replacement_cell,
                                       /*cost_divisor=*/1.0f);
  const Estimate cheapest = cheapest_candidate.estimate();
  EXPECT_EQ(cheapest.legal, raw_estimate.legal);
  EXPECT_FLOAT_EQ(cheapest.score, raw_estimate.arrival_impr);

  // The score is the gain per unit of relative cell cost.  raw_gain stays the
  // estimated gain.
  SizeUpMtCandidate costly_candidate(resizer,
                                     target,
                                     target_inst,
                                     replacement_cell,
                                     /*cost_divisor=*/2.0f);
  const Estimate costly = costly_candidate.estimate();
  EXPECT_FLOAT_EQ(costly.score, raw_estimate.arrival_impr / 2.0f);
  ASSERT_TRUE(costly.raw_gain.has_value());
  EXPECT_FLOAT_EQ(*costly.raw_gain, raw_estimate.arrival_impr);

  // VtSwapMt applies its relative cell cost the same way.
  VtSwapMtCandidate vt_candidate(resizer,
                                 target,
                                 target_inst,
                                 replacement_cell,
                                 /*cost_divisor=*/2.0f);
  const Estimate vt = vt_candidate.estimate();
  EXPECT_FLOAT_EQ(vt.score, raw_estimate.arrival_impr / 2.0f);
  ASSERT_TRUE(vt.raw_gain.has_value());
  EXPECT_FLOAT_EQ(*vt.raw_gain, raw_estimate.arrival_impr);
}

TEST_F(TestResizerMt, RelativeCellCostsKeepTheCheapestOptionWhole)
{
  // The cheapest option above the current cost is the reference; an option at
  // most as costly as the current cell keeps its full score.
  const std::vector<float> divisors
      = relativeCellCosts({1.25f, 2.5f, 0.8f, 1.0f, 10.0f});
  ASSERT_EQ(divisors.size(), 5);
  EXPECT_FLOAT_EQ(divisors[0], 1.0f);
  EXPECT_FLOAT_EQ(divisors[1], 2.0f);
  EXPECT_FLOAT_EQ(divisors[2], 1.0f);
  EXPECT_FLOAT_EQ(divisors[3], 1.0f);
  EXPECT_FLOAT_EQ(divisors[4], 8.0f);
  EXPECT_TRUE(relativeCellCosts({}).empty());

  // Without a costlier option, as for a VT swap compared by LEF area, every
  // option keeps its full score; no divisor ever drops below 1.
  for (const float divisor : relativeCellCosts({0.5f, 1.0f, 0.9f})) {
    EXPECT_FLOAT_EQ(divisor, 1.0f);
  }
}

TEST_F(TestResizerMt, DualRfDriveGuardRequiresBothTransitions)
{
  // A stronger buffer dominates on both transitions, a weaker one on neither,
  // and a port dominates itself.
  sta::LibertyPort* weak
      = sta_->network()->findLibertyCell("BUF_X1")->findLibertyPort("Z");
  sta::LibertyPort* strong
      = sta_->network()->findLibertyCell("BUF_X16")->findLibertyPort("Z");
  EXPECT_TRUE(driveResNoHigherOnBothRf(weak, strong));
  EXPECT_FALSE(driveResNoHigherOnBothRf(strong, weak));
  EXPECT_TRUE(driveResNoHigherOnBothRf(weak, weak));
}

TEST_F(TestResizerMt, SizeUpMtGeneratorCachesLibraryOptionsPerDriverPort)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_config;
  OptimizationPolicyConfig policy_config;
  SizeUpMtGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));

  Target target = makeTarget("out0", "target", "Z");
  target.estimator_context = DelayEstimator::buildContext(resizer_, target, 0);
  ASSERT_TRUE(target.estimator_context.has_value());
  const SelectedArc& arc = target.estimator_context->target().arc;

  const ResizerTestPeer::SizeUpOptions& first
      = ResizerTestPeer::findSizeUpOptions(
          generator, arc.outputPort(), arc.scene, arc.min_max);
  const ResizerTestPeer::SizeUpOptions& second
      = ResizerTestPeer::findSizeUpOptions(
          generator, arc.outputPort(), arc.scene, arc.min_max);
  EXPECT_EQ(&first, &second);
  EXPECT_EQ(ResizerTestPeer::sizeUpOptionCount(generator), 1u);
  EXPECT_FALSE(first.cells.empty());
  EXPECT_EQ(first.cells,
            ResizerTestPeer::buildSizeUpOptions(
                generator, arc.outputPort(), arc.scene, arc.min_max)
                .cells);

  // Generation consumes the cached options without changing the candidates;
  // generate() reads the prepared fanin headroom.
  generator.prepareInputs(target);
  const CandidateVector candidates = generator.generate(target);
  EXPECT_EQ(candidates.size(), first.cells.size());
  EXPECT_EQ(ResizerTestPeer::sizeUpOptionCount(generator), 1u);
}

// The input cap budgets that SizeUpMt and VtSwapMt read on workers accept the
// same replacements as the live max-cap check, with headroom left and after a
// violation.
TEST_F(TestResizerMt, InputCapBudgetsMatchMaxCapCheck)
{
  resizer_.runRepairSetupPreamble();
  sta::Network* network = sta_->network();
  sta::Instance* inst = network->findInstance("path_target");
  ASSERT_NE(inst, nullptr);
  std::vector<sta::LibertyCell*> cells;
  for (const char* name : {"NAND2_X1", "NAND2_X2", "NAND2_X4"}) {
    sta::LibertyCell* cell = network->findLibertyCell(name);
    ASSERT_NE(cell, nullptr) << name;
    cells.push_back(cell);
  }

  const auto input_cap = [](const sta::LibertyCell* cell, const char* port) {
    float cap = 0.0f;
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      cap = std::max(
          cap,
          cell->findLibertyPort(port)->capacitance(rf, sta::MinMax::max()));
    }
    return cap;
  };
  const auto driver_load = [this](const sta::Pin* driver) {
    float cap;
    float limit;
    float slack;
    const sta::RiseFall* rf;
    const sta::Scene* scene;
    sta_->checkCapacitance(driver,
                           sta_->scenes(),
                           sta::MinMax::max(),
                           cap,
                           limit,
                           slack,
                           rf,
                           scene);
    return cap;
  };
  // Every replacement gets the same answer from both checks.
  const auto expect_same_answers = [&] {
    const std::vector<Resizer::InputCapBudget> budgets
        = resizer_.inputCapBudgets(inst);
    std::vector<bool> fits;
    for (sta::LibertyCell* cell : cells) {
      const bool budget_fits
          = resizer_.replacementFitsInputCapBudgets(budgets, cell);
      EXPECT_EQ(budget_fits, resizer_.replacementPreservesMaxCap(inst, cell))
          << cell->name();
      fits.push_back(budget_fits);
    }
    return fits;
  };

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Pin* a1_driver = network->findPin("path_pre1/Z");
  sta::Pin* a2_driver = network->findPin("path_side_buf/Z");
  ASSERT_NE(a1_driver, nullptr);
  ASSERT_NE(a2_driver, nullptr);

  // Headroom on the A1 net that the X2 input fits and the X4 input does not.
  const float x2_increase
      = input_cap(cells[1], "A1") - input_cap(cells[0], "A1");
  const float x4_increase
      = input_cap(cells[2], "A1") - input_cap(cells[0], "A1");
  ASSERT_GT(x2_increase, 0.0f);
  ASSERT_GT(x4_increase, x2_increase);
  // STA takes the limit of an instance pin from its cell, not from the pin.
  sta_->setCapacitanceLimit(
      network->cell(network->instance(a1_driver)),
      sta::MinMax::max(),
      driver_load(a1_driver) + (x2_increase + x4_increase) / 2.0f,
      sdc);
  EXPECT_EQ(expect_same_answers(), (std::vector<bool>{true, true, false}));

  // A violated limit on the A2 net takes no input growth at all.
  sta_->setCapacitanceLimit(network->cell(network->instance(a2_driver)),
                            sta::MinMax::max(),
                            driver_load(a2_driver) / 2.0f,
                            sdc);
  EXPECT_EQ(expect_same_answers(), (std::vector<bool>{true, false, false}));
}

TEST_F(TestResizerMtSequential, CellSwapImpactSkipsIdealRegisterClockNet)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setOutputDelay(db_network_->findPin("out0"),
                       sta::RiseFallBoth::riseFall(),
                       sdc->findClock("clk"),
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       false,
                       1e-9,
                       sdc);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  sta::Network* network = sta_->network();
  sta::Instance* seq_inst = network->findInstance("dq_seq");
  sta::LibertyCell* dff_x2 = network->findLibertyCell("DFF_X2");
  const sta::Net* clk_net = network->net(network->findPin("dq_seq/CK"));
  const sta::Net* data_net = network->net(network->findPin("dq_seq/D"));
  const sta::Net* q_net = network->net(network->findPin("dq_seq/Q"));
  ASSERT_NE(seq_inst, nullptr);
  ASSERT_NE(dff_x2, nullptr);
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(data_net, nullptr);
  ASSERT_NE(q_net, nullptr);

  const auto contains_net = [](const MoveImpact& impact, const sta::Net* net) {
    return std::ranges::find(impact.timing_effect_nets, net)
           != impact.timing_effect_nets.end();
  };

  // Ideal clock on CK in every mode is omitted from timing_effect_nets so
  // independent register swaps sharing an ideal clock net can commit in the
  // same batch.
  Target ideal_target = makeTarget("out0", "dq_seq", "Q");
  SizeUpMtCandidate ideal_candidate(
      resizer_, ideal_target, seq_inst, dff_x2, 1.0f);
  const MoveImpact ideal_impact = ideal_candidate.impact();
  EXPECT_TRUE(ideal_impact.complete);
  EXPECT_FALSE(contains_net(ideal_impact, clk_net));
  EXPECT_TRUE(contains_net(ideal_impact, data_net));
  EXPECT_TRUE(contains_net(ideal_impact, q_net));

  // While alt_mode also keeps CK ideal (with its clock network built),
  // clk_net is still omitted from timing_effect_nets.
  sta::Mode* alt_mode = sta_->makeMode("alt_prop");
  ASSERT_NE(alt_mode, nullptr);
  sta::PinSet alt_clk_pins(network);
  alt_clk_pins.insert(network->findPin("clk"));
  sta_->makeClock("clk",
                  alt_clk_pins,
                  /*add_to_pins=*/false,
                  1e-9f,
                  {0.0f, 0.5e-9f},
                  "",
                  alt_mode);
  sta_->ensureClkNetwork(alt_mode);
  SizeUpMtCandidate both_ideal_candidate(
      resizer_, ideal_target, seq_inst, dff_x2, 1.0f);
  const MoveImpact both_ideal_impact = both_ideal_candidate.impact();
  EXPECT_TRUE(both_ideal_impact.complete);
  EXPECT_FALSE(contains_net(both_ideal_impact, clk_net));
  EXPECT_TRUE(contains_net(both_ideal_impact, data_net));
  EXPECT_TRUE(contains_net(both_ideal_impact, q_net));

  // If alt_mode marks CK propagated while target_.mode() keeps it ideal,
  // the clock net must remain in timing_effect_nets because a cell swap
  // changes clock-pin capacitance globally across all modes.
  sta_->setPropagatedClock(alt_mode->sdc()->findClock("clk"), alt_mode);
  sta_->ensureClkNetwork(alt_mode);
  SizeUpMtCandidate mixed_candidate(
      resizer_, ideal_target, seq_inst, dff_x2, 1.0f);
  const MoveImpact mixed_impact = mixed_candidate.impact();
  EXPECT_TRUE(mixed_impact.complete);
  EXPECT_TRUE(contains_net(mixed_impact, clk_net));
  EXPECT_TRUE(contains_net(mixed_impact, data_net));
  EXPECT_TRUE(contains_net(mixed_impact, q_net));

  // Propagated clock on CK changes real clock network capacitance and stays in
  // timing_effect_nets.
  sta_->setPropagatedClock(sdc->findClock("clk"), sta_->cmdMode());
  sta_->updateTiming(true);
  Target prop_target = makeTarget("out0", "dq_seq", "Q");
  SizeUpMtCandidate prop_candidate(
      resizer_, prop_target, seq_inst, dff_x2, 1.0f);
  const MoveImpact prop_impact = prop_candidate.impact();
  EXPECT_TRUE(prop_impact.complete);
  EXPECT_TRUE(contains_net(prop_impact, clk_net));
  EXPECT_TRUE(contains_net(prop_impact, data_net));
  EXPECT_TRUE(contains_net(prop_impact, q_net));
}

}  // namespace rsz
