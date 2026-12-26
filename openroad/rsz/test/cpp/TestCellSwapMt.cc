// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// VtSwapMt, SizeUpMt and SwapPinsMt moves.

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "TestResizerMtFixture.hh"
#include "engine/MoveCommitter.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "estimator/TimingEstimator.hh"
#include "gtest/gtest.h"
#include "move/CellSwap.hh"
#include "move/MoveGenerator.hh"
#include "move/SizeDownFanoutCandidate.hh"
#include "move/SizeDownFanoutGenerator.hh"
#include "move/SwapPinsCandidate.hh"
#include "move/SwapPinsGenerator.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "policy/setup/SetupPolicy.hh"
#include "policy/setup/SetupScorer.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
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
  const std::shared_ptr<const SwapPinsInput> input
      = std::make_shared<const SwapPinsInput>(SwapPinsInput{
          .input_port = a1,
          .input_delay = 50e-12f,
          .equivalents = {},
      });

  const OptimizationPolicyConfig policy_config;
  const SetupScorer scorer(policy_config);
  // Without a displaced signal the score is the plain arc delay difference.
  SwapPinsCandidate plain(
      resizer_, target, input, {.port = a2, .delay = 40e-12f});
  const Estimate plain_estimate = plain.accept(scorer);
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
  SwapPinsCandidate safe(
      resizer_,
      target,
      input,
      {.port = a2, .delay = 40e-12f, .pin = victim, .slack = 20e-12f});
  const Estimate safe_estimate = safe.accept(scorer);
  EXPECT_TRUE(safe_estimate.legal);
  EXPECT_FLOAT_EQ(safe_estimate.score, 10e-12f);
  ASSERT_TRUE(safe_estimate.side_loss.has_value());
  EXPECT_FLOAT_EQ(*safe_estimate.side_loss, 0.0f);

  // A negative-slack victim pays the full gain back, so the swap is rejected.
  SwapPinsCandidate wash(
      resizer_,
      target,
      input,
      {.port = a2, .delay = 40e-12f, .pin = victim, .slack = -5e-12f});
  const Estimate wash_estimate = wash.accept(scorer);
  EXPECT_FALSE(wash_estimate.legal);
  ASSERT_TRUE(wash_estimate.side_loss.has_value());
  EXPECT_FLOAT_EQ(*wash_estimate.side_loss, 10e-12f);
  EXPECT_EQ(wash_estimate.reason, std::string("side_loss_non_improving"));

  // A victim dropping below the worst-slack floor is rejected even with gain.
  target.estimator_context->side_slack_floor = 0.0f;
  target.estimator_context->side_floor_margin = 0.0f;
  SwapPinsCandidate floored(
      resizer_,
      target,
      input,
      {.port = a2, .delay = 40e-12f, .pin = victim, .slack = 5e-12f});
  EXPECT_FALSE(floored.accept(scorer).legal);
  target.estimator_context->side_floor_margin = 1.0f;
  EXPECT_TRUE(floored.accept(scorer).legal);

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
      = TimingEstimator::buildContext(resizer, target, 0, &fail_reason);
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
      = TimingEstimator::estimate(estimator_context.value(), replacement_cell);
  ASSERT_TRUE(raw_estimate.legal);

  const OptimizationPolicyConfig policy_config;
  const SetupScorer scorer(policy_config);
  // The policy applies the move weight; the scorer computes the gain and cost.
  CellSwapCandidate cheapest_candidate(resizer,
                                       target,
                                       target_inst,
                                       replacement_cell,
                                       MoveType::kSizeUp,
                                       /*cost_divisor=*/1.0f);
  const Estimate cheapest = cheapest_candidate.accept(scorer);
  EXPECT_EQ(cheapest.legal, raw_estimate.legal);
  EXPECT_FLOAT_EQ(cheapest.score, raw_estimate.arrival_impr);

  // The score is the gain per unit of relative cell cost.  raw_gain stays the
  // estimated gain.
  CellSwapCandidate costly_candidate(resizer,
                                     target,
                                     target_inst,
                                     replacement_cell,
                                     MoveType::kSizeUp,
                                     /*cost_divisor=*/2.0f);
  const Estimate costly = costly_candidate.accept(scorer);
  EXPECT_FLOAT_EQ(costly.score, raw_estimate.arrival_impr / 2.0f);
  ASSERT_TRUE(costly.raw_gain.has_value());
  EXPECT_FLOAT_EQ(*costly.raw_gain, raw_estimate.arrival_impr);

  // VT-swap mode applies its relative cell cost the same way.
  CellSwapCandidate vt_candidate(resizer,
                                 target,
                                 target_inst,
                                 replacement_cell,
                                 MoveType::kVtSwap,
                                 /*cost_divisor=*/2.0f);
  const Estimate vt = vt_candidate.accept(scorer);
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
  CellSwapGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config),
      std::make_unique<SetupSizeUpStrategy>());
  const auto& strategy
      = static_cast<const SetupSizeUpStrategy&>(generator.strategy());

  Target target = makeTarget("out0", "target", "Z");
  target.estimator_context = TimingEstimator::buildContext(resizer_, target, 0);
  ASSERT_TRUE(target.estimator_context.has_value());
  const SelectedArc& arc = target.estimator_context->target().arc;

  const ResizerTestPeer::SizeUpOptions& first
      = ResizerTestPeer::findSizeUpOptions(
          strategy, generator, arc.outputPort(), arc.scene, arc.min_max);
  const ResizerTestPeer::SizeUpOptions& second
      = ResizerTestPeer::findSizeUpOptions(
          strategy, generator, arc.outputPort(), arc.scene, arc.min_max);
  EXPECT_EQ(&first, &second);
  EXPECT_EQ(ResizerTestPeer::sizeUpOptionCount(strategy), 1u);
  EXPECT_FALSE(first.cells.empty());
  EXPECT_EQ(first.cells,
            ResizerTestPeer::buildSizeUpOptions(
                strategy, generator, arc.outputPort(), arc.scene, arc.min_max)
                .cells);

  // Generation consumes the cached options without changing the candidates;
  // generate() reads the prepared fanin headroom.
  generator.prepareInputs(target);
  const CandidateVector candidates = generator.generate(target);
  EXPECT_EQ(candidates.size(), first.cells.size());
  EXPECT_EQ(ResizerTestPeer::sizeUpOptionCount(strategy), 1u);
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
  CellSwapCandidate ideal_candidate(
      resizer_, ideal_target, seq_inst, dff_x2, MoveType::kSizeUp, 1.0f);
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
  CellSwapCandidate both_ideal_candidate(
      resizer_, ideal_target, seq_inst, dff_x2, MoveType::kSizeUp, 1.0f);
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
  CellSwapCandidate mixed_candidate(
      resizer_, ideal_target, seq_inst, dff_x2, MoveType::kSizeUp, 1.0f);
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
  CellSwapCandidate prop_candidate(
      resizer_, prop_target, seq_inst, dff_x2, MoveType::kSizeUp, 1.0f);
  const MoveImpact prop_impact = prop_candidate.impact();
  EXPECT_TRUE(prop_impact.complete);
  EXPECT_TRUE(contains_net(prop_impact, clk_net));
  EXPECT_TRUE(contains_net(prop_impact, data_net));
  EXPECT_TRUE(contains_net(prop_impact, q_net));
}

namespace {

// The target buffer drives the BUF_X16_L cells load0 to load2, whose outputs
// carry 50 fF each. The resizer sizes buffers within the LVT ones here.
class TestSizeDownFanoutMt : public TestResizerMt
{
 protected:
  static constexpr float kOutputCap = 50e-15f;

  void SetUp() override
  {
    TestResizerMt::SetUp();
    for (const char* load : {"load0", "load1", "load2"}) {
      sta_->replaceCell(db_network_->findInstance(load),
                        db_network_->findLibertyCell("BUF_X16_L"));
    }
    for (const char* port : {"out0", "out1", "out2"}) {
      setPortCap(port, kOutputCap);
    }
    resizer_.runRepairSetupPreamble();
  }

  void setPortCap(const char* port, const float cap)
  {
    sta_->setPortExtPinCap(db_network_->port(db_network_->findPin(port)),
                           sta::RiseFallBoth::riseFall(),
                           sta::MinMaxAll::all(),
                           cap,
                           sta_->cmdMode()->sdc());
  }

  // The target with the loads that SizeDownFanoutGenerator measured.
  Target prepareTarget()
  {
    sta_->updateTiming(true);
    Target target = makeTarget("out0", "target", "Z");
    target.estimator_context
        = TimingEstimator::buildContext(resizer_, target, 0);
    EXPECT_TRUE(target.estimator_context.has_value());
    generator_.prepareInputs(target);
    return target;
  }

  static const SizeDownFanoutLoad* findLoad(const Target& target,
                                            const sta::Instance* inst)
  {
    for (const std::shared_ptr<const SizeDownFanoutLoad>& load :
         target.size_down_fanout_loads) {
      if (load->load_inst == inst) {
        return load.get();
      }
    }
    return nullptr;
  }

  float gateDelay(const sta::LibertyCell* cell, const char* port, float cap)
  {
    return sta::delayAsFloat(resizer_.gateDelay(cell->findLibertyPort(port),
                                                cap,
                                                sta_->cmdScene(),
                                                sta::MinMax::max()));
  }

  float loadSlack(const char* pin) const
  {
    return sta::delayAsFloat(
        sta_->slack(sta_->graph()->pinLoadVertex(db_network_->findPin(pin)),
                    sta::MinMax::max()));
  }

  MoveCommitter committer_{resizer_};
  OptimizerRunConfig run_config_;
  OptimizationPolicyConfig policy_config_;
  SizeDownFanoutGenerator generator_{
      makeGeneratorContext(resizer_, committer_, run_config_, policy_config_)};
};

}  // namespace

// Each load steps down to the next smaller input pin.  The step costs the
// load its own delay and gives back what the lighter pin saves the driver.
TEST_F(TestSizeDownFanoutMt, MeasuresOneStepDownPerLoad)
{
  const Target target = prepareTarget();
  ASSERT_EQ(target.size_down_fanout_loads.size(), 3);
  const SizeDownFanoutLoad* load
      = findLoad(target, db_network_->findInstance("load1"));
  ASSERT_NE(load, nullptr);

  // The expected step: the largest input pin below the current one.
  sta::LibertyCell* current = db_network_->findLibertyCell("BUF_X16_L");
  const float current_cap = current->findLibertyPort("A")->capacitance();
  const sta::LibertyCell* step = load->step_down.cell;
  ASSERT_NE(step, nullptr);
  const float step_cap = step->findLibertyPort("A")->capacitance();
  EXPECT_LT(step_cap, current_cap);
  for (const sta::LibertyCell* cell : resizer_.getFastBufferSizes(current)) {
    const float cap = cell->findLibertyPort("A")->capacitance();
    EXPECT_TRUE(cap <= step_cap || cap >= current_cap) << cell->name();
  }
  EXPECT_FLOAT_EQ(load->input_cap, current_cap);
  EXPECT_FLOAT_EQ(load->step_down.input_cap, step_cap);
  EXPECT_FLOAT_EQ(load->step_down.target_load_delta.value_or(0.0f),
                  step_cap - current_cap);
  EXPECT_FALSE(load->step_down.violates_output_limits);
  EXPECT_FLOAT_EQ(load->delay_budget, loadSlack("load1/A"));

  const float driver_res = db_network_->findLibertyCell("BUF_X1")
                               ->findLibertyPort("Z")
                               ->driveResistance();
  const float expected = gateDelay(step, "Z", kOutputCap)
                         - gateDelay(current, "Z", kOutputCap)
                         - driver_res * (current_cap - step_cap);
  EXPECT_NEAR(load->step_down.worst_delay_change, expected, 1e-15);
}

TEST_F(TestSizeDownFanoutMt, SkipsLoadsThatMustNotChange)
{
  resizer_.setDontTouch(db_network_->findInstance("load0"), true);
  block_->findInst("load2")->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  const Target target = prepareTarget();
  ASSERT_EQ(target.size_down_fanout_loads.size(), 1);
  EXPECT_EQ(target.size_down_fanout_loads.front()->load_inst,
            db_network_->findInstance("load1"));
}

// 700 fF is above the limit of the smaller buffer and below that of BUF_X16_L.
TEST_F(TestSizeDownFanoutMt, OutputCapLimitDropsTheStep)
{
  setPortCap("out0", 700e-15f);
  const Target target = prepareTarget();
  const SizeDownFanoutLoad* heavy
      = findLoad(target, db_network_->findInstance("load0"));
  const SizeDownFanoutLoad* light
      = findLoad(target, db_network_->findInstance("load1"));
  ASSERT_TRUE(heavy != nullptr && light != nullptr);
  EXPECT_TRUE(heavy->step_down.violates_output_limits);
  EXPECT_FALSE(light->step_down.violates_output_limits);
}

// The output slew grows with the drive resistance.
TEST_F(TestSizeDownFanoutMt, OutputSlewLimitDropsTheStep)
{
  const Target target = prepareTarget();
  const SizeDownFanoutLoad* load
      = findLoad(target, db_network_->findInstance("load1"));
  ASSERT_NE(load, nullptr);
  sta::LibertyCell* step = load->step_down.cell;
  const float slew = sta::delayAsFloat(
      sta_->slew(sta_->graph()->pinDrvrVertex(db_network_->findPin("load1/Z")),
                 sta::RiseFallBoth::riseFall(),
                 sta_->scenes(),
                 sta::MinMax::max()));
  const float step_slew = slew * step->findLibertyPort("Z")->driveResistance()
                          / db_network_->findLibertyCell("BUF_X16_L")
                                ->findLibertyPort("Z")
                                ->driveResistance();
  ASSERT_GT(step_slew, slew);
  const auto violates_at = [&](const float limit) {
    sta_->setSlewLimit(db_network_->cell(db_network_->topInstance()),
                       sta::MinMax::max(),
                       limit,
                       sta_->cmdMode()->sdc());
    const Target limited = prepareTarget();
    return findLoad(limited, db_network_->findInstance("load1"))
        ->step_down.violates_output_limits;
  };
  EXPECT_FALSE(violates_at(1.05f * step_slew));
  EXPECT_TRUE(violates_at(0.95f * step_slew));
}

// generate() keeps a step that fits the budget, up to and including it.
// Without a positive budget the delay must not grow at all.
TEST_F(TestSizeDownFanoutMt, BudgetDecidesOnTheStep)
{
  const Target prepared = prepareTarget();
  ASSERT_FALSE(prepared.size_down_fanout_loads.empty());
  const auto accepts = [&](const float budget,
                           const float delay_change,
                           const bool violates_limits = false) {
    SizeDownFanoutLoad load = *prepared.size_down_fanout_loads.front();
    load.delay_budget = budget;
    load.step_down.worst_delay_change = delay_change;
    load.step_down.violates_output_limits = violates_limits;
    Target target = prepared;
    target.size_down_fanout_loads
        = {std::make_shared<const SizeDownFanoutLoad>(load)};
    return !generator_.generate(target).empty();
  };
  EXPECT_TRUE(accepts(10e-12f, 9e-12f));
  EXPECT_TRUE(accepts(10e-12f, 10e-12f));
  EXPECT_FALSE(accepts(10e-12f, 11e-12f));
  EXPECT_FALSE(accepts(10e-12f, 9e-12f, /*violates_limits=*/true));
  EXPECT_TRUE(accepts(-10e-12f, 0.0f));
  EXPECT_FALSE(accepts(-10e-12f, 1e-12f));
}

// The pin of a flip-flop starts another path than its output, so the step
// costs only the clock-to-output delay, within the output slack.
TEST_F(TestResizerMtSequential, SizeDownFanoutMtMeasuresRegisterOutputs)
{
  prepareFlipFlop("DFF_X1_L");
  ASSERT_FALSE(HasFatalFailure());
  Target target = makeTarget("dq_seq/D", "target", "Z");
  target.estimator_context = TimingEstimator::buildContext(resizer_, target, 0);
  ASSERT_TRUE(target.estimator_context.has_value());
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  SizeDownFanoutGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  generator.prepareInputs(target);
  ASSERT_EQ(target.size_down_fanout_loads.size(), 1);
  const SizeDownFanoutLoad& load = *target.size_down_fanout_loads.front();
  ASSERT_EQ(load.step_down.cell, db_network_->findLibertyCell("DFF_X1"));

  float expected = -std::numeric_limits<float>::infinity();
  for (const char* port : {"Q", "QN"}) {
    const sta::Pin* pin = db_network_->findPin(std::string("dq_seq/") + port);
    const float cap = sta_->graphDelayCalc()->loadCap(
        pin, sta_->cmdScene(), sta::MinMax::max());
    const auto delay = [&](const sta::LibertyCell* cell) {
      return sta::delayAsFloat(resizer_.gateDelay(cell->findLibertyPort(port),
                                                  cap,
                                                  sta_->cmdScene(),
                                                  sta::MinMax::max()));
    };
    expected = std::max(expected,
                        delay(load.step_down.cell) - delay(load.current_cell));
  }
  EXPECT_NEAR(load.step_down.worst_delay_change, expected, 1e-15);
  const float q_slack = sta::delayAsFloat(sta_->slack(
      sta_->graph()->pinDrvrVertex(db_network_->findPin("dq_seq/Q")),
      sta::MinMax::max()));
  EXPECT_FLOAT_EQ(load.delay_budget, q_slack);
}

// Only a gate the path enters through an input, with a second input, that may
// change can swap pins.
TEST_F(TestResizerMt, SwapPinsMtIsApplicableToMultiInputGates)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  const SwapPinsGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  Target nand = makeTarget("path_out", "path_target", "ZN");
  EXPECT_TRUE(generator.isApplicable(nand));
  nand.path_index = 0;
  EXPECT_FALSE(generator.isApplicable(nand));
  EXPECT_FALSE(
      generator.isApplicable(makeTarget("path_out", "path_pre1", "Z")));

  sta::Instance* inst = db_network_->findInstance("path_target");
  resizer_.setDontTouch(inst, true);
  EXPECT_FALSE(
      generator.isApplicable(makeTarget("path_out", "path_target", "ZN")));
}

// prepareInputs() finds the other NAND2 input with its delay and signal, and
// generate() takes the fastest input that beats the current one.
TEST_F(TestResizerMt, SwapPinsMtPicksTheFastestInput)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  Target target = makeTarget("path_out", "path_target", "ZN");
  target.estimator_context = TimingEstimator::buildContext(resizer_, target, 0);
  ASSERT_TRUE(target.estimator_context.has_value());
  OptimizationPolicyConfig policy_config;
  EquivPinCache equiv_pin_cache;
  GeneratorContext context
      = makeGeneratorContext(resizer_, committer, run_config, policy_config);
  context.equiv_pin_cache = &equiv_pin_cache;
  SwapPinsGenerator generator(context);
  const SetupScorer scorer(policy_config);

  // The displaced signal matters only to the side model.
  generator.prepareInputs(target);
  ASSERT_NE(target.swap_pins_input, nullptr);
  ASSERT_EQ(target.swap_pins_input->equivalents.size(), 1);
  EXPECT_EQ(target.swap_pins_input->equivalents.front().pin, nullptr);
  policy_config.fanin_side_loss = true;
  generator.prepareInputs(target);
  const SwapPinsInput prepared = *target.swap_pins_input;
  ASSERT_EQ(prepared.equivalents.size(), 1);
  const SwapPinsInput::Equivalent& other = prepared.equivalents.front();
  EXPECT_NE(other.port, prepared.input_port);
  EXPECT_GT(prepared.input_delay, 0.0f);
  EXPECT_GT(other.delay, 0.0f);
  EXPECT_NE(other.delay, prepared.input_delay);
  const sta::Pin* other_pin = db_network_->findPin(
      db_network_->findInstance("path_target"), other.port);
  EXPECT_EQ(other.pin, other_pin);
  EXPECT_FLOAT_EQ(
      other.slack,
      sta::delayAsFloat(sta_->slack(sta_->graph()->pinLoadVertex(other_pin),
                                    sta::MinMax::max())));

  // Scores of the candidates for the given delays of the other inputs.
  const auto scores = [&](const std::vector<float>& delays) {
    SwapPinsInput input{
        .input_port = prepared.input_port,
        .input_delay = 50e-12f,
        .equivalents = {},
    };
    for (const float delay : delays) {
      input.equivalents.push_back({.port = other.port, .delay = delay});
    }
    target.swap_pins_input = std::make_shared<const SwapPinsInput>(input);
    std::vector<float> result;
    for (const std::unique_ptr<MoveCandidate>& candidate :
         generator.generate(target)) {
      result.push_back(candidate->accept(scorer).score);
    }
    return result;
  };
  EXPECT_TRUE(scores({60e-12f, 50e-12f}).empty());
  const std::vector<float> best = scores({45e-12f, 30e-12f, 40e-12f});
  ASSERT_EQ(best.size(), 1);
  EXPECT_FLOAT_EQ(best.front(), 20e-12f);
}

}  // namespace rsz
