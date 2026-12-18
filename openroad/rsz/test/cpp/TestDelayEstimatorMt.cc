// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// Delay estimator: fanin side loads, sequential timing and the opposite
// transition.

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "TestResizerMtFixture.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizationPolicy.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "gtest/gtest.h"
#include "model/DelayModel.hh"
#include "model/SequentialModel.hh"
#include "move/CellSwap.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "policy/setup/SetupPolicy.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/PocvMode.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

TEST_F(TestResizerMt, FaninSideLoadsChargeSiblingSlackLoss)
{
  // out2 is the only negative endpoint; load1/load2 are the fanin-net
  // siblings of the load0 target input.
  prepareUniqueViolatingEndpoint();
  const Target target = makeTarget("out0", "load0", "Z");

  FailReason fail_reason = FailReason::kNone;
  const std::optional<EstimatorContext> plain
      = DelayModel::buildContext(resizer_, target, 1, &fail_reason);
  ASSERT_TRUE(plain.has_value()) << failReasonName(fail_reason);
  EXPECT_TRUE(plain->fanin_side_nets.empty());

  // Only load2/A sits on a violating worst path; load1/A is off-path.
  sta::Instance* load1 = db_network_->dbToSta(block_->findInst("load1"));
  sta::Instance* load2 = db_network_->dbToSta(block_->findInst("load2"));
  const sta::Pin* load1_pin = db_network_->findPin(load1, "A");
  const sta::Pin* load2_pin = db_network_->findPin(load2, "A");
  const std::unordered_set<const sta::Pin*> critical_pins{load2_pin};
  const FaninSideLoadOptions options{
      .critical_load_pins = &critical_pins,
      .off_path_weight = 0.25f,
  };
  std::optional<EstimatorContext> context = DelayModel::buildContext(
      resizer_, target, 1, &fail_reason, false, false, nullptr, &options);
  ASSERT_TRUE(context.has_value()) << failReasonName(fail_reason);
  ASSERT_EQ(context->target_stage_index, 1);

  // A buffer has one input: the selected-arc net with two sibling loads.
  ASSERT_EQ(context->fanin_side_nets.size(), 1u);
  const FaninSideNet& fanin_net = context->fanin_side_nets.front();
  EXPECT_TRUE(fanin_net.selected_arc);
  EXPECT_EQ(fanin_net.input_port->name(), std::string("A"));
  ASSERT_EQ(fanin_net.loads.size(), 2u);

  sta::Vertex* load1_input = sta_->graph()->pinLoadVertex(load1_pin);
  sta::Vertex* load2_input = sta_->graph()->pinLoadVertex(load2_pin);
  const float offpath_slack
      = sta::delayAsFloat(sta_->slack(load1_input, resizer_.maxAnalysisMode()));
  const float sibling_slack
      = sta::delayAsFloat(sta_->slack(load2_input, resizer_.maxAnalysisMode()));
  EXPECT_LT(sibling_slack, 0.0f);
  EXPECT_GT(offpath_slack, 0.0f);
  float critical_weight = -1.0f;
  float offpath_weight = -1.0f;
  for (const SideLoad& side : fanin_net.loads) {
    if (side.slack == sibling_slack) {
      critical_weight = side.weight;
    } else if (side.slack == offpath_slack) {
      offpath_weight = side.weight;
    }
  }

  EXPECT_FLOAT_EQ(critical_weight, 1.0f);
  EXPECT_FLOAT_EQ(offpath_weight, 0.25f);

  sta::LibertyCell* bigger = sta_->network()->findLibertyCell("BUF_X32");
  ASSERT_NE(bigger, nullptr);
  const DelayEstimate baseline = DelayModel::estimate(*plain, bigger);
  EXPECT_EQ(baseline.side_paths_evaluated, 0);
  EXPECT_FLOAT_EQ(baseline.side_loss, 0.0f);

  // The window gain is unchanged.  The side loss, reported apart, is the fanin
  // delay growth charged to the negative sibling only.
  const DelayEstimate charged = DelayModel::estimate(*context, bigger);
  EXPECT_EQ(charged.side_paths_evaluated, 2);
  EXPECT_FLOAT_EQ(charged.arrival_impr, baseline.arrival_impr);
  EXPECT_GT(charged.side_loss, 0.0f);
  EXPECT_EQ(charged.legal, baseline.legal);

  // The weight scales the charged loss linearly.
  context->fanin_side_loss_weight = 2.0f;
  EXPECT_FLOAT_EQ(DelayModel::estimate(*context, bigger).side_loss,
                  2.0f * charged.side_loss);

  // A sibling at the worst slack may lose at most the margin.  With no margin,
  // the candidate is rejected.
  context->side_slack_floor = sibling_slack;
  context->side_floor_margin = 0.0f;
  const DelayEstimate rejected = DelayModel::estimate(*context, bigger);
  EXPECT_FALSE(rejected.legal);
  EXPECT_EQ(rejected.reason, FailReason::kSideSlackFloorViolation);

  // A margin covering the whole drop keeps the candidate legal.
  context->side_floor_margin
      = charged.side_loss / std::max(charged.arrival_impr, 1e-15f) + 1.0f;
  EXPECT_EQ(DelayModel::estimate(*context, bigger).legal, baseline.legal);
  context->side_floor_margin = 1.0f;

  // A smaller replacement lowers the fanin load and charges nothing.
  sta::LibertyCell* smaller = sta_->network()->findLibertyCell("BUF_X4");
  ASSERT_NE(smaller, nullptr);
  const DelayEstimate relieved = DelayModel::estimate(*context, smaller);
  EXPECT_EQ(relieved.side_paths_evaluated, 0);
  EXPECT_FLOAT_EQ(relieved.side_loss, 0.0f);

  // Without a critical pin set every sibling keeps full weight.
  const FaninSideLoadOptions all_critical{};
  const std::optional<EstimatorContext> unweighted = DelayModel::buildContext(
      resizer_, target, 1, &fail_reason, false, false, nullptr, &all_critical);
  ASSERT_TRUE(unweighted.has_value()) << failReasonName(fail_reason);
  ASSERT_EQ(unweighted->fanin_side_nets.size(), 1u);
  for (const SideLoad& side : unweighted->fanin_side_nets.front().loads) {
    EXPECT_FLOAT_EQ(side.weight, 1.0f);
  }
}

TEST_F(TestResizerMt, FaninSideLoadsCapHighFanoutLoss)
{
  // A fanin net's siblings all see the same driver slowdown.  Up to the fanout
  // cap the charge is their summed slack loss; beyond it the charge is capped
  // at the cap times the worst single load, so a high-fanout sibling net cannot
  // dominate the penalty by load count.  The cap is kSideLoadFanoutCap (4).
  prepareUniqueViolatingEndpoint();
  const Target target = makeTarget("out0", "load0", "Z");

  FailReason fail_reason = FailReason::kNone;
  const FaninSideLoadOptions all_critical{};
  std::optional<EstimatorContext> context = DelayModel::buildContext(
      resizer_, target, 1, &fail_reason, false, false, nullptr, &all_critical);
  ASSERT_TRUE(context.has_value()) << failReasonName(fail_reason);
  ASSERT_EQ(context->fanin_side_nets.size(), 1u);

  // Take the sibling at negative slack; all_critical gives it full weight.
  FaninSideNet& net = context->fanin_side_nets.front();
  std::optional<SideLoad> negative;
  for (const SideLoad& side : net.loads) {
    if (side.slack < 0.0f) {
      negative = side;
      break;
    }
  }
  ASSERT_TRUE(negative.has_value());
  EXPECT_FLOAT_EQ(negative->weight, 1.0f);

  sta::LibertyCell* bigger = sta_->network()->findLibertyCell("BUF_X32");
  ASSERT_NE(bigger, nullptr);

  // One negative sibling charges one load's slack drop.
  net.loads.assign(1, *negative);
  const DelayEstimate one = DelayModel::estimate(*context, bigger);
  EXPECT_EQ(one.side_paths_evaluated, 1);
  EXPECT_GT(one.side_loss, 0.0f);

  // Two identical siblings are under the cap, so the charge is their full sum.
  net.loads.assign(2, *negative);
  const DelayEstimate two = DelayModel::estimate(*context, bigger);
  EXPECT_EQ(two.side_paths_evaluated, 2);
  EXPECT_FLOAT_EQ(two.side_loss, 2.0f * one.side_loss);

  // Sixteen identical siblings are above the cap, so the charge is capped at
  // the cap (4) times the worst load, not their full sum, so fanout cannot
  // dominate.
  net.loads.assign(16, *negative);
  const DelayEstimate many = DelayModel::estimate(*context, bigger);
  EXPECT_EQ(many.side_paths_evaluated, 16);
  EXPECT_FLOAT_EQ(many.side_loss, 4.0f * one.side_loss);
}

TEST_F(TestResizerMt, FaninSideLoadsCoverEveryTargetInput)
{
  // path_target is a NAND2: A1 is the selected arc (path_pre1 net), A2 comes
  // from path_side_buf whose only load is the target itself.
  resizer_.runRepairSetupPreamble();
  const Target target = makeTarget("path_out", "path_target", "ZN");
  FailReason fail_reason = FailReason::kNone;
  const FaninSideLoadOptions options{};
  const std::optional<EstimatorContext> context = DelayModel::buildContext(
      resizer_, target, 1, &fail_reason, false, false, nullptr, &options);
  ASSERT_TRUE(context.has_value()) << failReasonName(fail_reason);
  ASSERT_EQ(context->target_stage_index, 1);

  // The selected-arc net has no sibling, so only the A2 net is recorded.
  ASSERT_EQ(context->fanin_side_nets.size(), 1u);
  const FaninSideNet& side_net = context->fanin_side_nets.front();
  EXPECT_FALSE(side_net.selected_arc);
  EXPECT_EQ(side_net.input_port->name(), std::string("A2"));
  EXPECT_GT(side_net.delay_per_cap, 0.0f);
  ASSERT_EQ(side_net.loads.size(), 1u);

  // A larger NAND2 raises A2 capacitance, so the off-arc fanin driver slows:
  // with the floor at the side load's slack, the candidate is rejected.
  sta::LibertyCell* bigger = sta_->network()->findLibertyCell("NAND2_X4");
  ASSERT_NE(bigger, nullptr);
  EstimatorContext floored = *context;
  floored.side_slack_floor = side_net.loads.front().slack;
  floored.side_floor_margin = 0.0f;
  const DelayEstimate charged = DelayModel::estimate(floored, bigger);
  EXPECT_EQ(charged.side_paths_evaluated, 1);
  EXPECT_FALSE(charged.legal);
  EXPECT_EQ(charged.reason, FailReason::kSideSlackFloorViolation);
}

TEST_F(TestResizerMt, SequentialTimingOffPreservesCombinationalWindow)
{
  resizer_.runRepairSetupPreamble();
  const Target target = makeTarget("path_out", "path_target", "ZN");
  const sta::PathExpanded expanded(target.endpoint_path, sta_.get());
  for (const int levels : {0, 1, 2}) {
    SCOPED_TRACE(levels);
    const std::optional<EstimatorContext> baseline
        = DelayModel::buildContext(resizer_, target, levels);
    const std::optional<EstimatorContext> disabled = DelayModel::buildContext(
        resizer_, target, levels, nullptr, false, false);
    const std::optional<EstimatorContext> enabled = DelayModel::buildContext(
        resizer_, target, levels, nullptr, false, true);
    const std::optional<EstimatorContext> lower_default
        = DelayModel::buildContext(resizer_,
                                   target.inst(resizer_),
                                   target.driver_pin,
                                   expanded,
                                   target.path_index,
                                   target.scene,
                                   target.minMax(resizer_),
                                   levels);
    const std::optional<EstimatorContext> lower_disabled
        = DelayModel::buildContext(resizer_,
                                   target.inst(resizer_),
                                   target.driver_pin,
                                   expanded,
                                   target.path_index,
                                   target.scene,
                                   target.minMax(resizer_),
                                   levels,
                                   nullptr,
                                   false,
                                   false);

    ASSERT_TRUE(baseline.has_value());
    ASSERT_TRUE(disabled.has_value());
    ASSERT_TRUE(enabled.has_value());
    ASSERT_TRUE(lower_default.has_value());
    ASSERT_TRUE(lower_disabled.has_value());
    expectSameDelayContext(*baseline, *disabled);
    expectSameDelayContext(*baseline, *enabled);
    expectSameDelayContext(*baseline, *lower_default);
    expectSameDelayContext(*baseline, *lower_disabled);
    sta::LibertyCell* candidate = db_network_->findLibertyCell("NAND2_X1_L");
    const DelayEstimate before = DelayModel::estimate(*baseline, candidate);
    const DelayEstimate after = DelayModel::estimate(*disabled, candidate);
    EXPECT_EQ(before.legal, after.legal);
    EXPECT_EQ(before.reason, after.reason);
    EXPECT_FLOAT_EQ(before.candidate_delay, after.candidate_delay);
    EXPECT_FLOAT_EQ(before.arrival_impr, after.arrival_impr);
  }
}

TEST_F(TestResizerMtSequential, LatchWindowIncludesPhysicalDataFanin)
{
  prepareSequential("DLH_X1", "G");
  ASSERT_FALSE(HasFatalFailure());
  sta::Vertex* endpoint = findEndpointVertex("out0");
  ASSERT_NE(endpoint, nullptr);
  sta::Pin* data_driver = db_network_->findPin("target/Z");
  sta::Pin* clock_driver = db_network_->findPin("dq_clock_driver/Z");
  odb::dbInst* latch = block_->findInst("dq_seq");
  ASSERT_EQ(latch->findITerm("D")->getNet(),
            block_->findInst("target")->findITerm("Z")->getNet());
  ASSERT_NE(latch->findITerm("D")->getNet(), latch->findITerm("G")->getNet());
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DLH_X2");
  ASSERT_NE(candidate, nullptr);

  // The worst slack paths read required times.
  sta_->findRequireds();
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    SCOPED_TRACE(rf->index());
    const sta::Path* path
        = sta_->vertexWorstSlackPath(endpoint, rf, sta::MinMax::max());
    ASSERT_NE(path, nullptr);
    const sta::PathExpanded expanded(path, sta_.get());
    const sta::Path* data_path = latchDataPath(expanded);
    ASSERT_NE(data_path, nullptr);
    ASSERT_NE(data_path->prevPath(), nullptr);
    ASSERT_EQ(data_path->prevPath()->pin(sta_.get()), data_driver);
    const Target target = makePathDriverTarget(path,
                                               expanded,
                                               expanded.startIndex(),
                                               path->slack(sta_.get()),
                                               resizer_);
    ASSERT_EQ(target.driver_pin, db_network_->findPin("dq_seq/Q"));

    for (const int levels : {0, 1, 2}) {
      SCOPED_TRACE(levels);
      const std::optional<EstimatorContext> baseline
          = DelayModel::buildContext(resizer_, target, levels);
      const std::optional<EstimatorContext> disabled = DelayModel::buildContext(
          resizer_, target, levels, nullptr, false, false);

      FailReason reason = FailReason::kNone;
      const std::optional<EstimatorContext> enabled = DelayModel::buildContext(
          resizer_, target, levels, &reason, false, true);
      const std::optional<EstimatorContext> lower_enabled
          = DelayModel::buildContext(resizer_,
                                     target.inst(resizer_),
                                     target.driver_pin,
                                     expanded,
                                     target.path_index,
                                     target.scene,
                                     sta::MinMax::max(),
                                     levels,
                                     nullptr,
                                     false,
                                     true);

      ASSERT_TRUE(baseline.has_value());
      ASSERT_TRUE(disabled.has_value());
      ASSERT_TRUE(enabled.has_value()) << failReasonName(reason);
      ASSERT_TRUE(lower_enabled.has_value());
      expectSameDelayContext(*baseline, *disabled);
      expectSameDelayContext(*enabled, *lower_enabled);
      EXPECT_EQ(disabled->target_stage_index, 0);
      ASSERT_EQ(enabled->target_stage_index, 1);
      ASSERT_EQ(enabled->path_stages.size(), disabled->path_stages.size() + 1);
      const DelayStageState& fanin = enabled->path_stages.front();
      const DelayStageState& sequential = enabled->target();
      EXPECT_EQ(fanin.driver_pin, data_driver);
      EXPECT_EQ(sequential.arc.inputPort()->name(), "D");
      EXPECT_EQ(fanin.arc.outputRiseFall(), sequential.arc.inputRiseFall());
      EXPECT_EQ(sequential.arc.outputRiseFall(), rf);
      int data_driver_count = 0;
      float total_delay = 0.0f;
      for (const DelayStageState& stage : enabled->path_stages) {
        data_driver_count += stage.driver_pin == data_driver;
        EXPECT_NE(stage.driver_pin, clock_driver);
        EXPECT_EQ(stage.arc.scene, target.scene);
        EXPECT_EQ(stage.arc.min_max, sta::MinMax::max());
        total_delay += stage.current_delay;
      }

      EXPECT_EQ(data_driver_count, 1);
      EXPECT_FLOAT_EQ(enabled->current_total_delay, total_delay);

      const float input_cap_delta
          = candidate->sceneCell(target.scene, sta::MinMax::max())
                ->findLibertyPort("D")
                ->capacitance()
            - sequential.arc.inputPort()->capacitance();
      ASSERT_GT(input_cap_delta, 0.0f);
      std::vector<StageEvaluation> trace;
      const DelayEstimate charged
          = DelayModel::estimate(*enabled, candidate, &trace);
      const DelayEstimate uncharged
          = DelayModel::estimate(*disabled, candidate);

      ASSERT_EQ(trace.size(), enabled->path_stages.size());
      EXPECT_FLOAT_EQ(trace.front().load_cap, fanin.load_cap + input_cap_delta);
      EXPECT_GT(trace.front().stage_delay, fanin.current_delay);
      EXPECT_LT(charged.arrival_impr, uncharged.arrival_impr);
    }
  }
}

TEST_F(TestResizerMtSequential, LatchContextBuildAndEstimatePreserveLiveTiming)
{
  prepareSequential("DLH_X1", "G");
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");
  odb::dbInst* latch = block_->findInst("dq_seq");
  odb::dbMaster* master = latch->getMaster();
  odb::dbNet* data_net = latch->findITerm("D")->getNet();
  odb::dbNet* output_net = latch->findITerm("Q")->getNet();
  const sta::Slack slack = target.endpoint_path->slack(sta_.get());
  const sta::Arrival arrival = target.endpoint_path->arrival();
  const float load_cap = sta_->graphDelayCalc()->loadCap(
      target.driver_pin, target.scene, sta::MinMax::max());
  const std::optional<EstimatorContext> context
      = DelayModel::buildContext(resizer_, target, 1, nullptr, false, true);
  ASSERT_TRUE(context.has_value());
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  const EstimatorContext captured = *context;
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DLH_X2");
  const DelayEstimate first = DelayModel::estimate(*context, candidate);
  for (int repeat = 0; repeat < 3; ++repeat) {
    const DelayEstimate repeated = DelayModel::estimate(*context, candidate);
    EXPECT_EQ(repeated.legal, first.legal);
    EXPECT_FLOAT_EQ(repeated.arrival_impr, first.arrival_impr);
  }

  expectSameDelayContext(*context, captured);
  EXPECT_EQ(latch->getMaster(), master);
  EXPECT_EQ(latch->findITerm("D")->getNet(), data_net);
  EXPECT_EQ(latch->findITerm("Q")->getNet(), output_net);
  EXPECT_FLOAT_EQ(target.endpoint_path->slack(sta_.get()), slack);
  EXPECT_FLOAT_EQ(target.endpoint_path->arrival(), arrival);
  EXPECT_FLOAT_EQ(sta_->graphDelayCalc()->loadCap(
                      target.driver_pin, target.scene, sta::MinMax::max()),
                  load_cap);

  EXPECT_NO_THROW(sta_->updateTiming(true));
  const Target refreshed = makeTarget("out0", "dq_seq", "Q");
  EXPECT_NEAR(refreshed.endpoint_path->slack(sta_.get()), slack, 1e-15);
  EXPECT_NEAR(refreshed.endpoint_path->arrival(), arrival, 1e-15);
  EXPECT_FLOAT_EQ(DelayModel::estimate(*context, candidate).arrival_impr,
                  first.arrival_impr);
}

TEST_F(TestResizerMtSequential, FlipFlopSwapScoresItsWorstSetupSlack)
{
  // A launch flip-flop's swap is scored by the change of the worst setup slack
  // over its timing points: the D setup check and the paths Q launches.  The
  // estimate leaves the design untouched and is the same from every thread.
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X2");
  ASSERT_NE(candidate, nullptr);
  odb::dbInst* flip_flop = block_->findInst("dq_seq");
  odb::dbMaster* original = flip_flop->getMaster();
  setDataSlack(5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");
  const float worst_before = cellWorstSetupSlack("dq_seq");
  const std::shared_ptr<const SequentialModel> estimator
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(estimator, nullptr);
  EXPECT_EQ(estimator->kind(), FlipFlopKind::kLaunchCell);

  const SequentialModel::Result identity = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.gain, 0.0f);
  EXPECT_FLOAT_EQ(identity.target_gain, 0.0f);
  const SequentialModel::Result swap = estimator->estimate(candidate);
  ASSERT_TRUE(swap.legal) << swap.reason;
  EXPECT_EQ(flip_flop->getMaster(), original);
  EXPECT_FLOAT_EQ(cellWorstSetupSlack("dq_seq"), worst_before);

  std::vector<SequentialModel::Result> parallel_results(4);
  std::vector<std::thread> workers;
  workers.reserve(parallel_results.size());
  for (SequentialModel::Result& result : parallel_results) {
    workers.emplace_back([&estimator, candidate, &result] {
      result = estimator->estimate(candidate);
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  for (const SequentialModel::Result& result : parallel_results) {
    EXPECT_EQ(result.legal, swap.legal);
    EXPECT_FLOAT_EQ(result.gain, swap.gain);
    EXPECT_FLOAT_EQ(result.target_gain, swap.target_gain);
    EXPECT_EQ(result.reason, swap.reason);
  }

  // The replay stops at Q: the gain DFF_X2's sharper Q slew brings in the
  // loads of Q, about 2 ps here, is not counted.
  expectSwapMatchesSta(target, "DFF_X2", "dq_seq/Q", 2.5e-12f);
}

TEST_F(TestResizerMtSequential, FlipFlopSwapLeavesHoldToHoldRepair)
{
  // DFF_X1 has a larger D capacitance than DFF_X2, which slows the data path
  // and costs hold slack at D, here pushing it into a violation.  The swap is
  // scored by setup slack alone; hold repair fixes the hold check.
  prepareFlipFlop("DFF_X2");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X2");
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(candidate, nullptr);
  ASSERT_GT(candidate->findLibertyPort("D")->capacitance(),
            current->findLibertyPort("D")->capacitance());
  setDataSlack(0.0f, sta::MinMax::min());
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");
  const SequentialModel::Result swap
      = SequentialModel::prepare(resizer_, target, SideSlackRules{})
            ->estimate(candidate);
  ASSERT_TRUE(swap.legal) << swap.reason;

  ASSERT_TRUE(resizer_.replaceCell(target.inst(resizer_), candidate, false));
  resizer_.updateParasiticsAndTiming();
  sta::Vertex* data_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D"));
  EXPECT_LT(sta_->slack(data_vertex, sta::MinMax::min()), 0.0f);
}

TEST_F(TestResizerMtSequential, FlipFlopDrivingItsOwnDataInputIsScored)
{
  // Q drives D: the candidate replaces the driver of its own data input, so
  // the estimator replays the candidate's launch instead of giving up.
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  odb::dbInst* flip_flop = block_->findInst("dq_seq");
  odb::dbITerm* data = flip_flop->findITerm("D");
  data->disconnect();
  data->connect(block_->findNet("dq_q"));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X2");
  const Target target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialModel> estimator
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(estimator, nullptr);

  const SequentialModel::Result identity = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.gain, 0.0f);
  const SequentialModel::Result swap = estimator->estimate(candidate);
  EXPECT_NE(swap.reason, "sequential_missing_check_context");
  EXPECT_NE(swap.reason, "sequential_missing_candidate_model");
}

TEST_F(TestResizerMtSequential, CaptureCellGainIsItsSetupSlackChange)
{
  // A capturing flip-flop's swap changes its setup time and its data input
  // load.  The target gain is the D setup slack change STA reports after the
  // swap, and the score the change of the cell's worst setup slack.
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const std::optional<Target> target = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(target.has_value());
  EXPECT_TRUE(target->canBeCaptureCell());
  EXPECT_FALSE(target->canBePathDriver());
  EXPECT_EQ(target->endpoint_pin, db_network_->findPin("dq_seq/D"));
  EXPECT_EQ(target->inst(resizer_), db_network_->findInstance("dq_seq"));
  EXPECT_FALSE(makeCaptureCellTarget("out0").has_value());

  const std::shared_ptr<const SequentialModel> estimator
      = SequentialModel::prepare(resizer_, *target, SideSlackRules(), nullptr);
  ASSERT_NE(estimator, nullptr);
  EXPECT_EQ(estimator->kind(), FlipFlopKind::kCaptureCell);
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  const SequentialModel::Result identity = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.gain, 0.0f);
  EXPECT_FLOAT_EQ(identity.target_gain, 0.0f);
  expectCaptureGainMatchesSta("DFF_X2");
}

TEST_F(TestResizerMtSequential, CaptureCellIsScoredUnderPocv)
{
  // A POCV run scores a capture cell on mean delays and nominal check
  // margins, as it scores a path driver.  Without sigma tables the slacks
  // equal the scalar ones, so the gain is still the STA setup slack change.
  sta_->setPocvMode(sta::PocvMode::normal);
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  expectCaptureGainMatchesSta("DFF_X2");
}

TEST_F(TestResizerMtSequential, CaptureCellScoresTheWorstOfItsLaunchedPaths)
{
  // dq_seq/D violates by 5 ps, but the path dq_seq/Q launches to out0
  // violates by 20 ps, so that path is the cell's worst point.  The LVT
  // candidate shortens the setup time at D and the clock-to-Q delay at Q:
  // the score is the launched path's setup slack change at its own edge, and
  // the target gain the D setup slack change.
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  setLaunchedSetupSlack(-20e-12);
  ASSERT_FALSE(HasFatalFailure());
  const std::optional<Target> target = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(target.has_value());
  expectCaptureGainMatchesSta("DFF_X1_L");
}

TEST_F(TestResizerMtSequential, CaptureCellReplaysItsLaunchAtTheIdealClockSlew)
{
  // With an ideal clock, delay calculation launches Q at the clock's 100 ps
  // transition, not at the slew of the clock net.  With the launched path as
  // the cell's worst point, the score is the setup slack change STA reports
  // for it after the swap.
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setClockSlew(sdc->findClock("clk"),
                     sta::RiseFallBoth::riseFall(),
                     sta::MinMaxAll::all(),
                     100e-12f,
                     sdc);
  sta_->delaysInvalid();
  sta_->updateTiming(true);
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  setLaunchedSetupSlack(-20e-12);
  ASSERT_FALSE(HasFatalFailure());
  expectCaptureGainMatchesSta("DFF_X1_L");
}

TEST_F(TestResizerMtSequential, CaptureCellScoresItsFeedbackPathOnce)
{
  // dq_seq/QN drives dq_seq/D and Q is unloaded, so the only launched path
  // is the feedback path.  Its setup slack is scored at D, where the
  // candidate's clock-to-QN and check changes meet; QN does not score the
  // same path again.  DFF_X2 launches QN later: the feedback path loses
  // setup slack, a negative gain.  Its CK capacitance, raised to 3 fF, also
  // delays and slows the clock edge that launches the path.
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());
  odb::dbInst* flip_flop = block_->findInst("dq_seq");
  odb::dbNet* feedback = odb::dbNet::create(block_, "dq_qn");
  flip_flop->findITerm("D")->disconnect();
  flip_flop->findITerm("D")->connect(feedback);
  flip_flop->findITerm("QN")->connect(feedback);
  for (const char* name : {"load0", "load1", "load2"}) {
    block_->findInst(name)->findITerm("A")->disconnect();
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  const std::optional<Target> target = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(target.has_value());
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X2");
  candidate->findLibertyPort("CK")->setCapacitance(3e-15f);
  const SequentialModel::Result swap
      = SequentialModel::prepare(resizer_, *target, SideSlackRules(), nullptr)
            ->estimate(candidate);
  ASSERT_TRUE(swap.legal) << swap.reason;

  sta::Vertex* data_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D"));
  const float setup_before = sta_->slack(data_vertex, sta::MinMax::max());
  ASSERT_TRUE(resizer_.replaceCell(target->inst(resizer_), candidate, false));
  resizer_.updateParasiticsAndTiming();
  const float setup_change
      = sta_->slack(data_vertex, sta::MinMax::max()) - setup_before;
  EXPECT_LT(setup_change, 0.0f);
  EXPECT_NEAR(swap.gain, setup_change, 0.1e-12f);
  EXPECT_NEAR(swap.target_gain, setup_change, 0.1e-12f);
}

TEST_F(TestResizerMtSequential, CaptureCellMoveDependsOnItsDataNet)
{
  // A capture-cell estimate reads the D net n1 and its driver, so the batch
  // selector defers the move behind a batch member that changes them, as it
  // defers a path move behind a change of its fanin stage.  The swap itself
  // changes n1, so a second capture swap on n1 waits behind it.
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const std::optional<Target> target = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(target.has_value());
  const CellSwapCandidate swap(resizer_,
                               *target,
                               target->inst(resizer_),
                               db_network_->findLibertyCell("DFF_X1_L"),
                               MoveType::kVtSwap,
                               1.0f);
  const MoveImpact impact = swap.impact();
  sta::Net* data_net = db_network_->dbToSta(block_->findNet("n1"));
  EXPECT_EQ(impact.timing_dependency_nets, std::vector<sta::Net*>{data_net});
  EXPECT_EQ(impact.timing_dependency_instances,
            std::vector<sta::Instance*>{db_network_->findInstance("target")});
  EXPECT_TRUE(std::ranges::find(impact.timing_effect_nets, data_net)
              != impact.timing_effect_nets.end());
}

TEST_F(TestResizerMtSequential, CaptureCellKeepsItsInputNetLoadsAboveTheFloor)
{
  // load2 shares n1 with dq_seq/D and violates at out2.  A candidate with a
  // larger D capacitance slows the driver of n1.  The loads of n1 only gate
  // legality: none may fall below the side slack floor, and the score does
  // not depend on them.
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());
  odb::dbITerm* sibling = block_->findInst("load2")->findITerm("A");
  sibling->disconnect();
  sibling->connect(block_->findNet("n1"));
  prepareUniqueViolatingEndpoint();
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const std::optional<Target> target = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(target.has_value());
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X1_L");
  ASSERT_NE(candidate, nullptr);
  candidate->findLibertyPort("D")->setCapacitance(6e-15f);

  const float worst_slack
      = sta::delayAsFloat(sta_->worstSlack(resizer_.maxAnalysisMode()));
  const FaninSideLoadOptions every_load;
  const auto estimate = [&](const float floor,
                            const FaninSideLoadOptions* fanin_side_loads) {
    const SideSlackRules rules{
        .side_slack_floor = floor,
        .side_floor_margin = 0.0f,
    };
    return SequentialModel::prepare(resizer_, *target, rules, fanin_side_loads)
        ->estimate(candidate);
  };
  const SequentialModel::Result unloaded = estimate(-1.0f, nullptr);
  const SequentialModel::Result loaded = estimate(-1.0f, &every_load);
  ASSERT_TRUE(unloaded.legal) << unloaded.reason;
  ASSERT_TRUE(loaded.legal) << loaded.reason;
  EXPECT_FLOAT_EQ(loaded.gain, unloaded.gain);

  // No load may fall below the worst slack, so the slower n1 is illegal.
  EXPECT_TRUE(estimate(worst_slack, nullptr).legal);
  const SequentialModel::Result floored = estimate(worst_slack, &every_load);
  EXPECT_FALSE(floored.legal);
  EXPECT_EQ(floored.reason,
            failReasonName(FailReason::kSideSlackFloorViolation));

  // STA agrees: load2 ends below the worst slack after the swap.
  sta::Vertex* sibling_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("load2/A"));
  ASSERT_TRUE(resizer_.replaceCell(target->inst(resizer_), candidate, false));
  resizer_.updateParasiticsAndTiming();
  EXPECT_LT(sta_->slack(sibling_vertex, sta::MinMax::max()), worst_slack);
}

TEST_F(TestResizerMtSequential, FlipFlopSidePinsLeaveOutTheTargetsOwnPin)
{
  // The side pins of a flip-flop swap are the pins the batch re-checks after
  // it: the other loads of the cell's input nets, which may fall to the side
  // slack floor, but never the target's own pin.  load2 shares n1 with
  // dq_seq/D.
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());
  odb::dbITerm* sibling = block_->findInst("load2")->findITerm("A");
  sibling->disconnect();
  sibling->connect(block_->findNet("n1"));
  prepareUniqueViolatingEndpoint();
  ASSERT_FALSE(HasFatalFailure());
  const FaninSideLoadOptions every_load;
  const auto side_pins = [&](const Target& target) {
    return SequentialModel::prepare(
               resizer_, target, SideSlackRules(), &every_load)
        ->sidePins();
  };
  const auto has_pin = [&](const std::vector<const sta::Pin*>& pins,
                           const char* name) {
    return std::ranges::find(pins, db_network_->findPin(name)) != pins.end();
  };

  const std::optional<Target> capture = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(capture.has_value());
  const std::vector<const sta::Pin*> capture_pins = side_pins(*capture);
  EXPECT_TRUE(has_pin(capture_pins, "load2/A"));
  EXPECT_FALSE(has_pin(capture_pins, "dq_seq/D"));

  const Target launch = makeTarget("out0", "dq_seq", "Q");
  const std::vector<const sta::Pin*> launch_pins = side_pins(launch);
  EXPECT_TRUE(has_pin(launch_pins, "load2/A"));
  EXPECT_FALSE(has_pin(launch_pins, "dq_seq/Q"));
}

namespace {

// TestResizerMtSequential plus the 2-bit flip-flop MBFF_X1 and its faster-VT
// MBFF_X1_L of repair_setup_parallel_eval_mbff.lib.
class TestResizerMtBankCapture : public TestResizerMtSequential
{
 protected:
  TestResizerMtBankCapture()
  {
    readLiberty(getFilePath(
        "_main/openroad/rsz/test/repair_setup_parallel_eval_mbff.lib"));
    for (const char* implant : {"MBFF_SVT", "MBFF_LVT"}) {
      odb::dbTechLayer::create(
          db_->getTech(), implant, odb::dbTechLayerType::IMPLANT);
    }
    if (!updateLib(
            lib_,
            "_main/openroad/rsz/test/repair_setup_parallel_eval_mbff.lef")) {
      throw std::runtime_error(
          "failed to load repair_setup_parallel_eval_mbff.lef");
    }
  }
};

}  // namespace

TEST_F(TestResizerMtBankCapture, BankSwapKeepsItsInputNetLoadsAboveTheFloor)
{
  // bank/D0 shares n1 with load0..load2, and out2 makes load2 violate.  A
  // bank candidate with a larger D0 capacitance slows the driver of n1.  The
  // loads do not weigh against the swap's score, but none of them may fall
  // below the side slack floor.
  odb::dbInst* bank
      = odb::dbInst::create(block_, db_->findMaster("MBFF_X1"), "bank");
  ASSERT_NE(bank, nullptr);
  bank->findITerm("D0")->connect(block_->findNet("n1"));
  bank->findITerm("CK")->connect(block_->findNet("clk"));
  prepareUniqueViolatingEndpoint();
  ASSERT_FALSE(HasFatalFailure());
  setDataInputDelay(0.95e-9, sta::MinMaxAll::all());
  resizer_.updateParasiticsAndTiming();
  const std::optional<Target> target = makeCaptureCellTarget("bank/D0");
  ASSERT_TRUE(target.has_value());

  // MBFF_X1_L has the shorter D0 setup time; give it a larger D0 capacitance.
  sta::LibertyCell* candidate = db_network_->findLibertyCell("MBFF_X1_L");
  ASSERT_NE(candidate, nullptr);
  candidate->findLibertyPort("D0")->setCapacitance(3e-15f);

  const float worst_slack
      = sta::delayAsFloat(sta_->worstSlack(resizer_.maxAnalysisMode()));
  ASSERT_LT(worst_slack, 0.0f);
  const FaninSideLoadOptions every_load;
  const auto estimate = [&](const SideSlackRules& rules,
                            const FaninSideLoadOptions* fanin_side_loads) {
    const std::shared_ptr<const SequentialModel> estimator
        = SequentialModel::prepare(resizer_, *target, rules, fanin_side_loads);
    EXPECT_NE(estimator, nullptr);
    if (estimator == nullptr) {
      return SequentialModel::Result{};
    }
    EXPECT_EQ(estimator->kind(), FlipFlopKind::kBank);
    return estimator->estimate(candidate);
  };

  // A loose floor: the loads only gate legality, so the swap scores alike.
  const SideSlackRules loose{
      .side_slack_floor = -1.0f,
      .side_floor_margin = 1.0f,
  };
  const SequentialModel::Result plain = estimate(loose, nullptr);
  const SequentialModel::Result checked = estimate(loose, &every_load);
  ASSERT_TRUE(plain.legal) << plain.reason;
  ASSERT_TRUE(checked.legal) << checked.reason;
  EXPECT_GT(plain.gain, 0.0f);
  EXPECT_FLOAT_EQ(checked.gain, plain.gain);

  // No load may fall below the worst slack, so the slower n1 is illegal.
  const SideSlackRules floor_at_worst{
      .side_slack_floor = worst_slack,
      .side_floor_margin = 0.0f,
  };
  EXPECT_TRUE(estimate(floor_at_worst, nullptr).legal);
  const SequentialModel::Result floored = estimate(floor_at_worst, &every_load);
  EXPECT_FALSE(floored.legal);
  EXPECT_EQ(floored.reason,
            failReasonName(FailReason::kSideSlackFloorViolation));
}

TEST_F(TestResizerMtBankCapture,
       CaptureVtSwapRejectsSlowerOutputOnViolatingBank)
{
  // MBFF_X1 -> MBFF_X1_L shortens D0 setup by 20 ps but slows Q1 clk->Q by
  // 40 ps.  CAPTURE_VT_SWAP must reject the swap while Q1 violates setup, and
  // accept it once Q1 has enough positive slack to absorb the 40 ps delay.
  // VT categories are discovered from buffer masters; attach the MBFF implant
  // layers to two buffers as repair_setup_parallel_eval_mbff.tcl does.
  odb::dbTech* tech = db_->getTech();
  odb::dbBox::create(
      db_->findMaster("BUF_X1"), tech->findLayer("MBFF_SVT"), 0, 0, 100, 100);
  odb::dbBox::create(
      db_->findMaster("BUF_X2"), tech->findLayer("MBFF_LVT"), 0, 0, 100, 100);
  odb::dbInst* bank
      = odb::dbInst::create(block_, db_->findMaster("MBFF_X1"), "bank");
  ASSERT_NE(bank, nullptr);
  odb::dbNet* q1_net = odb::dbNet::create(block_, "bank_q1_out");
  odb::dbBTerm* q1_port = odb::dbBTerm::create(q1_net, "bank_q1_out");
  q1_port->setIoType(odb::dbIoType::OUTPUT);
  bank->findITerm("D0")->connect(block_->findNet("n1"));
  bank->findITerm("CK")->connect(block_->findNet("clk"));
  bank->findITerm("Q1")->connect(q1_net);

  prepareUniqueViolatingEndpoint();
  ASSERT_FALSE(HasFatalFailure());
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  setDataInputDelay(0.95e-9, sta::MinMaxAll::all());

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  auto set_q1_output_delay = [&](const float delay) {
    sta_->setOutputDelay(db_network_->findPin("bank_q1_out"),
                         sta::RiseFallBoth::riseFall(),
                         sdc->findClock("clk"),
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::max(),
                         false,
                         delay,
                         sdc);
  };

  set_q1_output_delay(1.05e-9f);
  resizer_.updateParasiticsAndTiming();

  auto run_capture_vt_swap = [&] {
    resizer_.repairSetup(/*setup_margin=*/0.0,
                         /*repair_tns_end_percent=*/1.0,
                         /*max_passes=*/100,
                         /*max_iterations=*/100,
                         /*max_repairs_per_pass=*/1,
                         /*match_cell_footprint=*/false,
                         /*verbose=*/false,
                         /*sequence=*/{},
                         /*phases=*/"CAPTURE_VT_SWAP",
                         /*path_group=*/"",
                         /*skip_pin_swap=*/false,
                         /*skip_gate_cloning=*/false,
                         /*skip_size_down_fanout=*/false,
                         /*skip_buffering=*/false,
                         /*skip_buffer_removal=*/false,
                         /*skip_buffer_to_inverters=*/false,
                         /*skip_last_gasp=*/false,
                         /*skip_vt_swap=*/false,
                         /*skip_crit_vt_swap=*/false);
  };
  run_capture_vt_swap();
  EXPECT_EQ(bank->getMaster()->getName(), "MBFF_X1");

  // Once Q1 has ample positive slack, CAPTURE_VT_SWAP swaps the bank to
  // shorten D0's violating setup check.
  set_q1_output_delay(0.0f);
  resizer_.updateParasiticsAndTiming();
  run_capture_vt_swap();
  EXPECT_EQ(bank->getMaster()->getName(), "MBFF_X1_L");
}

TEST_F(TestResizerMtBankCapture,
       BankLaunchTargetKeepsItsInputNetLoadsAboveTheFloor)
{
  // bank/Q0 drives the path to path_out through path_side_buf, and bank/D0
  // shares n1 with the violating load2.  The policy prepares the bank as a
  // path driver under its side slack rules, so a candidate whose D0
  // capacitance pushes load2 below the floor is illegal.
  odb::dbInst* bank
      = odb::dbInst::create(block_, db_->findMaster("MBFF_X1"), "bank");
  ASSERT_NE(bank, nullptr);
  odb::dbNet* q_net = odb::dbNet::create(block_, "bank_q0");
  bank->findITerm("D0")->connect(block_->findNet("n1"));
  bank->findITerm("CK")->connect(block_->findNet("clk"));
  bank->findITerm("Q0")->connect(q_net);
  block_->findInst("path_side_buf")->findITerm("A")->connect(q_net);
  prepareUniqueViolatingEndpoint();
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* candidate = db_network_->findLibertyCell("MBFF_X1_L");
  ASSERT_NE(candidate, nullptr);
  candidate->findLibertyPort("D0")->setCapacitance(6e-15f);

  // Cell swaps only, so the policy needs no wire RC for buffering.
  MoveCommitter committer(resizer_);
  OptimizationContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSizeUp, MoveType::kVtSwap};
  SetupPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  Target target = makeTarget("path_out", "bank", "Q0");
  ResizerTestPeer::prepareTarget(
      policy, target, kEstimatorContextCache | kSequentialEstimatorCache);
  ASSERT_NE(target.sequential_timing_estimator, nullptr);
  ASSERT_EQ(target.sequential_timing_estimator->kind(), FlipFlopKind::kBank);
  const SequentialModel::Result swap
      = target.sequential_timing_estimator->estimate(candidate);
  EXPECT_FALSE(swap.legal);
  EXPECT_EQ(swap.reason, failReasonName(FailReason::kSideSlackFloorViolation));
  EXPECT_GT(swap.gain, 0.0f);

  // Prepared without rules, as a unit test or a direct caller does, the
  // same swap is legal.
  const std::shared_ptr<const SequentialModel> unchecked
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(unchecked, nullptr);
  EXPECT_TRUE(unchecked->estimate(candidate).legal);
}

TEST_F(TestResizerMtSequential, CaptureCellTargetsComeOncePerConstrainedCell)
{
  // A scan flip-flop with D and SI on the same violating net constrains two
  // violating endpoints but gives one target, made from the worse of them; a
  // port endpoint has no cell.
  prepareFlipFlop("SDFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  block_->findInst("dq_seq")->findITerm("SI")->connect(block_->findNet("n1"));
  ep_.estimateWireParasitics();
  setDataSlack(-50e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const float d_slack = sta_->slack(
      sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D")),
      sta::MinMax::max());
  const float si_slack = sta_->slack(
      sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/SI")),
      sta::MinMax::max());
  ASSERT_LT(si_slack, 0.0f);
  ASSERT_NE(d_slack, si_slack);

  TargetCollector collector(&resizer_);
  collector.init(1.0f);
  const size_t endpoint_count = collector.getViolatingEndpoints().size();
  ASSERT_GT(endpoint_count, 2u);
  // Both endpoints of the cell, D and SI, are among the violating ones.
  const std::vector<std::pair<const sta::Pin*, sta::Slack>>& violating
      = collector.getViolatingEndpoints();
  for (const char* pin_name : {"dq_seq/D", "dq_seq/SI"}) {
    const sta::Pin* pin = db_network_->findPin(pin_name);
    EXPECT_TRUE(std::ranges::any_of(
        violating,
        [pin](const std::pair<const sta::Pin*, sta::Slack>& endpoint) {
          return endpoint.first == pin;
        }))
        << pin_name;
  }
  const std::vector<Target> targets = collector.collectCaptureCellTargets(
      [this](sta::Instance* inst) {
        return resizer_.isEditableLogicStdCell(inst);
      },
      endpoint_count);
  ASSERT_EQ(targets.size(), 1u);
  EXPECT_TRUE(targets.front().canBeCaptureCell());
  EXPECT_EQ(
      targets.front().endpoint_pin,
      db_network_->findPin(d_slack < si_slack ? "dq_seq/D" : "dq_seq/SI"));
}

TEST_F(TestResizerMtSequential, ParallelEvalAlwaysPreparesCaptureCells)
{
  // One violating endpoint, the flip-flop's data input.  Capture cells are
  // prepared even when path-driver moves alone can fill the batch cap.
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  setDataSlack(-20e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  MoveCommitter committer(resizer_);
  OptimizationContext setup_context(resizer_);
  OptimizerRunConfig config;
  SetupPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  ResizerTestPeer::useSizeUpAndVtSwap(policy);

  // Each result is {prepared capture cells, selected capture-cell moves}.
  const std::pair<int, int> full
      = ResizerTestPeer::evaluateCaptureCells(policy, 1);
  EXPECT_EQ(full.first, 1);
  EXPECT_LE(full.second, 1);
  const std::pair<int, int> roomy
      = ResizerTestPeer::evaluateCaptureCells(policy, 64);
  EXPECT_EQ(roomy.first, 1);
  EXPECT_LE(roomy.second, 1);
}

TEST_F(TestResizerMtSequential, ClockGateIsNeverACaptureCellTarget)
{
  // A clock gate sits on the clock tree: a swap would move the clock of every
  // register it gates, so its enable endpoint gets no capture-cell target.
  // The flip-flop it clocks keeps the target of its own data endpoint.
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());
  odb::dbInst* clock_gate = odb::dbInst::create(
      block_, db_->findMaster("CLKGATE_X4"), "dq_clock_gate");
  odb::dbNet* gated_clock = odb::dbNet::create(block_, "dq_gated_clock");
  odb::dbInst* flip_flop = block_->findInst("dq_seq");
  flip_flop->findITerm("CK")->disconnect();
  flip_flop->findITerm("CK")->connect(gated_clock);
  clock_gate->findITerm("CK")->connect(block_->findNet("dq_clock"));
  clock_gate->findITerm("E")->connect(block_->findNet("n1"));
  clock_gate->findITerm("GCK")->connect(gated_clock);
  clock_gate->setLocation(1000, 3000);
  clock_gate->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  setDataSlack(-20e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());

  EXPECT_FALSE(makeCaptureCellTarget("dq_clock_gate/E").has_value());
  EXPECT_TRUE(makeCaptureCellTarget("dq_seq/D").has_value());
}

TEST_F(TestResizerMtSequential, FlipFlopEstimatorExcludesLatchAndCombinational)
{
  prepareSequential("DLH_X1", "G");
  ASSERT_FALSE(HasFatalFailure());
  const Target latch = makeTarget("out0", "dq_seq", "Q");
  const Target combinational = makeTarget("path_out", "path_target", "ZN");
  EXPECT_EQ(SequentialModel::prepare(resizer_, latch, SideSlackRules{}),
            nullptr);
  EXPECT_EQ(SequentialModel::prepare(resizer_, combinational, SideSlackRules{}),
            nullptr);
}

TEST_F(TestResizerMtSequential, FlipFlopPreparationCountsCandidateCells)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  ProfileTestDirectory directory;
  {
    RepairSetupProfiler profiler(resizer_,
                                 RepairSetupProfiler::Mode::kTiming,
                                 directory.root().string());
    profiler.beginPhase("PARALLEL_EVAL", 1);
    const Target target = makeTarget("out0", "dq_seq", "Q");
    ASSERT_NE(SequentialModel::prepare(resizer_, target, SideSlackRules{}),
              nullptr);
    profiler.complete(true);
  }

  const std::string stats
      = readProfileFile(directory.root() / "run_1/stats.csv");
  EXPECT_NE(stats.find("\"sequential_candidate_cells_prepared\""),
            std::string::npos);
  EXPECT_EQ(stats.find("\"sequential_cells_snapshotted\""), std::string::npos);
}

TEST_F(TestResizerMtSequential, FlipFlopPropagatedClockUsesCheckSlewPoint)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta_->setAnalysisType(sta::AnalysisType::single, sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  Target target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialModel> ideal
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(ideal, nullptr);
  ASSERT_TRUE(ideal->estimate(current).legal);

  sta_->setPropagatedClock(sta_->cmdMode()->sdc()->findClock("clk"),
                           sta_->cmdMode());

  sta_->updateTiming(true);
  target = makeTarget("out0", "dq_seq", "Q");
  ASSERT_NE(target.scene->checkClkSlewMinMax(sta::MinMax::max()),
            target.minMax(resizer_));

  sta::Vertex* clock_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/CK"));
  ASSERT_GT(
      sta_->graph()->slew(clock_vertex,
                          sta::RiseFall::rise(),
                          target.scene->checkClkSlewIndex(sta::MinMax::max())),
      0.0f);
  const std::shared_ptr<const SequentialModel> propagated
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(propagated, nullptr);
  const SequentialModel::Result identity = propagated->estimate(current);
  EXPECT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.gain, 0.0f);
}

TEST_F(TestResizerMtSequential, FlipFlopCandidateUsesActiveScaledCheckModel)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X1_L");
  sta::LibertyCell* scaled = db_network_->findLibertyCell("DFF_X2_L");
  copyFlipFlopChecks(current, candidate);
  copyFlipFlopChecks(current, scaled, 4e-12f);
  ASSERT_FALSE(HasFatalFailure());
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    for (const sta::MinMax* min_max : sta::MinMax::range()) {
      candidate->findLibertyPort("D")->setCapacitance(
          rf, min_max, current->findLibertyPort("D")->capacitance(rf, min_max));
    }
  }

  setDataSlack(2e-12f, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  sta::OperatingConditions* op_cond
      = current->libertyLibrary()->defaultOperatingConditions();
  ASSERT_NE(op_cond, nullptr);
  sta_->setOperatingConditions(
      op_cond, sta::MinMaxAll::all(), sta_->cmdMode()->sdc());

  sta_->updateTiming(true);
  const Target target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialModel> nominal
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(nominal, nullptr);
  ASSERT_TRUE(nominal->estimate(candidate).legal);
  EXPECT_FLOAT_EQ(nominal->estimate(candidate).gain, 0.0f);
  int scaled_checks = 0;
  for (sta::TimingArcSet* set : candidate->timingArcSets()) {
    if (set->role() != sta::TimingRole::setup()) {
      continue;
    }

    for (sta::TimingArc* arc : set->arcs()) {
      for (sta::TimingArcSet* scaled_set : scaled->timingArcSets()) {
        const sta::TimingArc* scaled_arc
            = findMatchingTimingArc(arc, scaled_set);
        if (scaled_arc != nullptr) {
          scaled_arc->model()->setIsScaled(true);
          ScaledTimingArc::addModel(arc, op_cond, scaled_arc->model());
          ASSERT_NE(arc->checkModel(target.scene, sta::MinMax::max()),
                    arc->model());
          ++scaled_checks;
        }
      }
    }
  }

  ASSERT_EQ(scaled_checks, 2);
  const std::shared_ptr<const SequentialModel> estimator
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(estimator, nullptr);
  const SequentialModel::Result result = estimator->estimate(candidate);
  EXPECT_TRUE(result.legal) << result.reason;
  EXPECT_NEAR(result.gain, -4e-12, 1e-15);
  EXPECT_FLOAT_EQ(nominal->estimate(candidate).gain, 0.0f);
  ASSERT_TRUE(resizer_.replaceCell(target.inst(resizer_), candidate, false));
  resizer_.updateParasiticsAndTiming();
  sta::Vertex* data_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D"));
  EXPECT_NEAR(sta_->slack(data_vertex, sta::MinMax::max()), -2e-12, 1e-15);
}

TEST_F(TestResizerMtSequential,
       FlipFlopCandidateUsesActiveScaledDataCapacitance)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* candidate = db_network_->findLibertyCell("DFF_X1_L");
  sta::LibertyCell* scaled = db_network_->findLibertyCell("DFF_X2_L");
  copyFlipFlopChecks(current, candidate);
  ASSERT_FALSE(HasFatalFailure());
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    for (const sta::MinMax* min_max : sta::MinMax::range()) {
      const float cap = current->findLibertyPort("D")->capacitance(rf, min_max);
      candidate->findLibertyPort("D")->setCapacitance(rf, min_max, cap);
      scaled->findLibertyPort("D")->setCapacitance(rf, min_max, cap * 1.05f);
    }
  }

  sta::OperatingConditions* op_cond
      = current->libertyLibrary()->defaultOperatingConditions();
  ASSERT_NE(op_cond, nullptr);
  sta_->setOperatingConditions(
      op_cond, sta::MinMaxAll::all(), sta_->cmdMode()->sdc());

  setDataSlack(5e-12f, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialModel> nominal
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(nominal, nullptr);
  ASSERT_TRUE(nominal->estimate(candidate).legal);
  EXPECT_FLOAT_EQ(nominal->estimate(candidate).gain, 0.0f);
  ScaledLibertyPort::addPort(
      candidate->findLibertyPort("D"), op_cond, scaled->findLibertyPort("D"));

  const std::shared_ptr<const SequentialModel> estimator
      = SequentialModel::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(estimator, nullptr);
  const SequentialModel::Result result = estimator->estimate(candidate);
  EXPECT_TRUE(result.legal) << result.reason;
  EXPECT_LT(result.gain, 0.0f);
  EXPECT_GT(result.gain, -5e-12f);
  EXPECT_FLOAT_EQ(nominal->estimate(candidate).gain, 0.0f);
  ASSERT_TRUE(resizer_.replaceCell(target.inst(resizer_), candidate, false));
  resizer_.updateParasiticsAndTiming();
  const sta::Pin* data_pin = db_network_->findPin("dq_seq/D");
  EXPECT_FLOAT_EQ(
      sta_->cmdMode()->sdc()->pinCapacitance(
          data_pin, sta::RiseFall::rise(), target.scene, sta::MinMax::max()),
      scaled->findLibertyPort("D")->capacitance(sta::RiseFall::rise(),
                                                sta::MinMax::max()));

  // Scaled-only fixture edits bypass STA's nominal-cap replacement test.
  ep_.estimateWireParasitics();
  sta_->delaysInvalid();
  sta_->findRequireds();
  sta::Vertex* data_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D"));
  EXPECT_LT(sta_->slack(data_vertex, sta::MinMax::max()), 5e-12f);
  EXPECT_GT(sta_->slack(data_vertex, sta::MinMax::max()), 0.0f);
}

TEST(TestDelayEstimatorRules, OppositeRfSideLossChargesNegativeRegionOnly)
{
  // Violating opposite transition: every picosecond of growth is lost.
  EXPECT_FLOAT_EQ(oppositeRfSideLoss(-10e-12f, 3e-12f), 3e-12f);

  // Positive slack absorbs part of the growth.
  EXPECT_FLOAT_EQ(oppositeRfSideLoss(2e-12f, 3e-12f), 1e-12f);

  // Enough slack, a faster opposite transition, or no timing: no loss.
  EXPECT_FLOAT_EQ(oppositeRfSideLoss(5e-12f, 3e-12f), 0.0f);
  EXPECT_FLOAT_EQ(oppositeRfSideLoss(-10e-12f, -1e-12f), 0.0f);
  EXPECT_FLOAT_EQ(
      oppositeRfSideLoss(std::numeric_limits<float>::infinity(), 3e-12f), 0.0f);
  // Positive slack margin charges slack drops into the [0, margin] band.
  EXPECT_FLOAT_EQ(oppositeRfSideLoss(4e-12f, 3e-12f, 5e-12f), 3e-12f);
}

TEST_F(TestResizerMt, MinAnalysisModeScoresSlowdownAndFaninSpeedupSideLoss)
{
  prepareUniqueViolatingEndpoint();
  // Add load on out0 so downsizing load0 slows the 2-stage path despite
  // unloading the fanin driver, while upsizing load0 speeds it up.
  sta::Pin* out0_pin = db_network_->findPin("out0");
  ASSERT_NE(out0_pin, nullptr);
  sta_->setPortExtPinCap(db_network_->port(out0_pin),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         1000e-15f,
                         sta_->cmdSdc());
  resizer_.updateParasiticsAndTiming();

  const Target target = makeTarget("out0", "load0", "Z", sta::MinMax::min());
  const FaninSideLoadOptions options{.off_path_weight = 1.0f};
  FailReason fail_reason = FailReason::kNone;
  std::optional<EstimatorContext> context = DelayModel::buildContext(
      resizer_, target, 1, &fail_reason, false, false, nullptr, &options, true);
  ASSERT_TRUE(context.has_value()) << failReasonName(fail_reason);
  EXPECT_EQ(context->minMax(), sta::MinMax::min());
  EXPECT_EQ(context->scene(), target.activeScene(resizer_));
  ASSERT_EQ(context->target_stage_index, 1);

  // Under MinMax::min(), downsizing load0 slows the path (positive
  // arrival_impr) while shrinking its input cap speeds up the fanin driver and
  // its siblings.
  sta::LibertyCell* slow_cell = db_network_->findLibertyCell("BUF_X1");
  sta::LibertyCell* fast_cell = db_network_->findLibertyCell("BUF_X32");
  ASSERT_NE(slow_cell, nullptr);
  ASSERT_NE(fast_cell, nullptr);
  context->side_slack_floor = -1.0f;
  context->fanin_side_loss_weight = 1.0f;
  // Seed a sibling load with negative hold slack so fanin speedup registers.
  ASSERT_FALSE(context->fanin_side_nets.empty());
  for (SideLoad& load : context->fanin_side_nets.front().loads) {
    load.slack = -10e-12f;
  }

  const DelayEstimate slow_est = DelayModel::estimate(*context, slow_cell);
  EXPECT_TRUE(slow_est.legal) << failReasonName(slow_est.reason);
  EXPECT_GT(slow_est.arrival_impr, 0.0f);
  EXPECT_GT(slow_est.side_loss, 0.0f);

  const DelayEstimate fast_est = DelayModel::estimate(*context, fast_cell);
  EXPECT_FALSE(fast_est.legal);
  EXPECT_EQ(fast_est.reason, FailReason::kEstimateNonImproving);
  EXPECT_LT(fast_est.arrival_impr, 0.0f);
}

TEST_F(TestResizerMt, MinAnalysisModeChargeMovedLoadsAndDualRfSign)
{
  prepareUniqueViolatingEndpoint();
  const Target target = makeTarget("out0", "load0", "Z", sta::MinMax::min());
  FailReason fail_reason = FailReason::kNone;
  std::optional<EstimatorContext> context = DelayModel::buildContext(
      resizer_, target, 0, &fail_reason, false, false, nullptr, nullptr, true);
  ASSERT_TRUE(context.has_value()) << failReasonName(fail_reason);
  context->side_slack_floor = -10e-12f;
  context->side_floor_margin = 0.0f;
  context->fanin_side_loss_weight = 1.0f;

  // Under MinMax::min(), negative delay_delta (speedup) reduces hold slack and
  // charges side_loss; positive delay_delta (slowdown) improves hold slack.
  const std::vector<SideLoad> moved{
      {.pin = target.driver_pin, .slack = -5e-12f, .weight = 1.0f},
  };
  DelayEstimate speedup_est{.legal = true, .arrival_impr = 1e-12f};
  DelayModel::chargeMovedLoads(*context, moved, -2e-12f, speedup_est);
  EXPECT_TRUE(speedup_est.legal);
  EXPECT_NEAR(speedup_est.side_loss, 2e-12f, 1e-18f);

  DelayEstimate floor_breach_est{.legal = true, .arrival_impr = 1e-12f};
  DelayModel::chargeMovedLoads(*context, moved, -8e-12f, floor_breach_est);
  EXPECT_FALSE(floor_breach_est.legal);
  EXPECT_EQ(floor_breach_est.reason, FailReason::kSideSlackFloorViolation);

  DelayEstimate slowdown_est{.legal = true, .arrival_impr = 1e-12f};
  DelayModel::chargeMovedLoads(*context, moved, 4e-12f, slowdown_est);
  EXPECT_TRUE(slowdown_est.legal);
  EXPECT_NEAR(slowdown_est.side_loss, -4e-12f, 1e-18f);
}

TEST_F(TestResizerMt, ScaledPinCapacitanceAndFindPvtMatchScenePort)
{
  prepareUniqueViolatingEndpoint();
  const Target target = makeTarget("out0", "load0", "Z", sta::MinMax::min());
  const sta::Scene* scene = target.activeScene(resizer_);
  sta::Instance* inst = target.inst(resizer_);
  ASSERT_NE(scene, nullptr);
  ASSERT_NE(inst, nullptr);
  const sta::Pvt* pvt = DelayModel::findPvt(scene, inst, sta::MinMax::min());
  sta::LibertyCell* cell = db_network_->libertyCell(inst);
  ASSERT_NE(cell, nullptr);
  const sta::LibertyPort* port
      = cell->sceneCell(scene, sta::MinMax::min())->findLibertyPort("A");
  ASSERT_NE(port, nullptr);
  const float scaled = DelayModel::scaledPinCapacitance(
      port, sta::RiseFall::rise(), sta::MinMax::min(), pvt);
  EXPECT_GT(scaled, 0.0f);
  EXPECT_FLOAT_EQ(scaled,
                  port->capacitance(sta::RiseFall::rise(), sta::MinMax::min())
                      * cell->libertyLibrary()->scaleFactor(
                          sta::ScaleFactorType::pin_cap, cell, pvt));
}

TEST_F(TestResizerMt, PolicyContextSideSlackFloorMatchesTargetAnalysisMode)
{
  prepareUniqueViolatingEndpoint();
  const OptimizationPolicyConfig cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const SideSlackRules min_rules
      = OptimizationPolicy::sideSlackRules(resizer_, cfg, sta::MinMax::min());
  const SideSlackRules max_rules
      = OptimizationPolicy::sideSlackRules(resizer_, cfg, sta::MinMax::max());
  EXPECT_FLOAT_EQ(min_rules.side_slack_floor,
                  sta::delayAsFloat(sta_->worstSlack(sta::MinMax::min())));
  EXPECT_FLOAT_EQ(max_rules.side_slack_floor,
                  sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())));
}

TEST_F(TestResizerMtSequential, MinModeRegisterExcludedFromSetupCellSwap)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  // Build a min-mode path-driver target on a launch register and verify setup
  // CellSwap strategies reject min-mode register swaps.
  sta_->findRequireds();
  Target target = makeTarget("out0", "dq_seq", "Q", sta::MinMax::min());
  FailReason fail_reason = FailReason::kNone;
  target.estimator_context
      = DelayModel::buildContext(resizer_, target, 0, &fail_reason);
  ASSERT_TRUE(target.estimator_context.has_value())
      << failReasonName(fail_reason);

  MoveCommitter committer(resizer_);
  OptimizerRunConfig run_cfg;
  const OptimizationPolicyConfig pol_cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  const GeneratorContext gen_ctx
      = makeGeneratorContext(resizer_, committer, run_cfg, pol_cfg);
  CellSwapGenerator size_up_gen(gen_ctx,
                                std::make_unique<SetupSizeUpStrategy>());
  CellSwapGenerator vt_swap_gen(gen_ctx,
                                std::make_unique<SetupVtSwapStrategy>());
  EXPECT_FALSE(size_up_gen.isApplicable(target));
  EXPECT_FALSE(vt_swap_gen.isApplicable(target));
}

}  // namespace rsz
