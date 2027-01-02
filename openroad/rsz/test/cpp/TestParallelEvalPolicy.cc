// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// PARALLEL_EVAL policy: presets, batch control, stop rules, selection
// and cone weights.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BatchSelector.hh"
#include "BottleneckAnalysis.hh"
#include "DecomposeMtCandidate.hh"
#include "DelayEstimator.hh"
#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "ParallelEvalState.hh"
#include "Rebuffer.hh"
#include "RebufferMtGenerator.hh"
#include "RepairSetupContext.hh"
#include "RepairSetupProfiler.hh"
#include "SequentialTimingEstimator.hh"
#include "SetupParallelEvalPolicy.hh"
#include "SizeUpMtCandidate.hh"
#include "TestResizerMtFixture.hh"
#include "UnbufferMtCandidate.hh"
#include "VtSwapMtCandidate.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"
#include "est/EstimateParasitics.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"

namespace rsz {

TEST_F(TestResizerMt,
       SetupParallelEvalPolicyPreservesEstimatesAcrossThreadCounts)
{
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  resizer_.runRepairSetupPreamble();
  std::vector<std::vector<Estimate>> reference;
  for (const int threads : {1, 4}) {
    sta_->setThreadCount(threads);
    MoveCommitter committer(resizer_);
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.setup_slack_margin = 1.0;
    SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    std::vector<Target> targets{
        makeTarget("out0", "target", "Z"),
        makeTarget("path_out", "path_pre0", "Z"),
        makeTarget("path_out", "path_target", "ZN"),
    };
    ResizerTestPeer::prewarmTargets(policy, targets);
    ResizerTestPeer::prepareTargets(policy, targets);

    std::vector<Target*> scored;
    scored.reserve(targets.size());
    for (Target& target : targets) {
      scored.push_back(&target);
    }

    std::vector<TargetEvaluation> evaluations
        = ResizerTestPeer::generateCandidates(policy, scored);
    ResizerTestPeer::estimateTargets(policy, evaluations);
    for (size_t index = 0; index < evaluations.size(); ++index) {
      const std::vector<Estimate>& estimates = evaluations[index].estimates;
      ASSERT_FALSE(estimates.empty());
      if (threads == 1) {
        reference.push_back(estimates);
        continue;
      }

      ASSERT_EQ(estimates.size(), reference[index].size());
      for (size_t move = 0; move < estimates.size(); ++move) {
        EXPECT_EQ(estimates[move].legal, reference[index][move].legal);
        EXPECT_EQ(estimates[move].reason, reference[index][move].reason);
        EXPECT_EQ(estimates[move].raw_gain, reference[index][move].raw_gain);
        EXPECT_EQ(estimates[move].score, reference[index][move].score);
      }
    }
  }
}

TEST_F(TestResizerMt, OptimizationPolicyConfigScoreScaleMapsMoveWeights)
{
  OptimizationPolicyConfig config;
  config.vt_swap_mt_score_scale = 1.5f;
  config.size_up_mt_score_scale = 0.25f;
  config.rebuffer_mt_score_scale = 0.125f;
  config.split_load_mt_score_scale = 0.5f;
  config.size_down_fanout_mt_score_scale = 0.75f;
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kVtSwap), 1.5f);
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kSizeUp), 0.25f);
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kBuffer), 0.125f);
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kSplitLoad), 0.5f);
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kSizeDownFanout), 0.75f);
  // SwapPinsMt and UnbufferMt keep their scores.
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kSwapPins), 1.0f);
  EXPECT_FLOAT_EQ(config.scoreScale(MoveType::kUnbuffer), 1.0f);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyWeightsCandidateScores)
{
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 1.0;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  std::vector<Target> targets{
      makeTarget("out0", "target", "Z"),
      makeTarget("path_out", "path_target", "ZN"),
  };
  ResizerTestPeer::prewarmTargets(policy, targets);
  ResizerTestPeer::prepareTargets(policy, targets);
  std::vector<Target*> scored;
  scored.reserve(targets.size());
  for (Target& target : targets) {
    scored.push_back(&target);
  }

  // The candidates score their own gain and cost; the policy weights each
  // score by its move.
  std::vector<TargetEvaluation> evaluations
      = ResizerTestPeer::generateCandidates(policy, scored);
  ResizerTestPeer::estimateTargets(policy, evaluations);
  const OptimizationPolicyConfig& policy_config
      = ResizerTestPeer::policyConfig(policy);
  int weighted = 0;
  for (TargetEvaluation& evaluation : evaluations) {
    ASSERT_EQ(evaluation.estimates.size(), evaluation.candidates.size());
    for (size_t index = 0; index < evaluation.candidates.size(); ++index) {
      MoveCandidate& candidate = *evaluation.candidates[index];
      const float scale = policy_config.scoreScale(candidate.type());
      EXPECT_FLOAT_EQ(evaluation.estimates[index].score,
                      candidate.estimate().score * scale);
      if (scale != 1.0f) {
        ++weighted;
      }
    }
  }
  EXPECT_GT(weighted, 0);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyCountsWorkerPlannerWarnings)
{
  // Placed loads give RebufferMt a Steiner tree to plan on.
  int x = 1000;
  for (odb::dbInst* inst : block_->getInsts()) {
    inst->setLocation(x, 1000);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    x += 20000;
  }
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  // No buffer tree meets a 1 fs design slew limit, so the tree planning of
  // RebufferMt fails with RSZ-2009 and RSZ-2021.
  sta::Network* network = sta_->network();
  sta_->setSlewLimit(network->cell(network->topInstance()),
                     sta::MinMax::max(),
                     1e-15,
                     sta_->cmdMode()->sdc());

  for (const int threads : {1, 4}) {
    sta_->setThreadCount(threads);
    MoveCommitter committer(resizer_);
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.sequence = {MoveType::kBuffer};
    SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    std::vector<Target> targets{makeTarget("out0", "target", "Z")};
    targets.front().fanout
        = ResizerTestPeer::targetFanout(policy, targets.front());
    ResizerTestPeer::prewarmTargets(policy, targets);
    ResizerTestPeer::prepareTargets(policy, targets);

    logger_.redirectStringBegin();
    ResizerTestPeer::generateCandidates(policy, {&targets.front()});
    const std::string generation_log = logger_.redirectStringEnd();
    logger_.redirectStringBegin();
    policy.finish();
    const std::string finish_log = logger_.redirectStringEnd();

    if (threads == 1) {
      // The main thread plans and logs each warning.
      EXPECT_NE(generation_log.find("[WARNING RSZ-2009]"), std::string::npos);
      EXPECT_NE(generation_log.find("[WARNING RSZ-2021]"), std::string::npos);
      EXPECT_EQ(finish_log, "");
    } else {
      // A worker planner counts its warnings, and the phase end logs one line.
      EXPECT_EQ(generation_log, "");
      EXPECT_EQ(finish_log,
                "[WARNING RSZ-2034] 2 RebufferMt planning warnings on worker "
                "threads were not logged: RSZ-2009 x1, RSZ-2021 x1. Run with "
                "set_thread_count 1 to log them.\n");
    }
  }
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyDefaultSequenceIsFiltered)
{
  // The default set contains RebufferMt, whose planning needs wire RC.
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);

  // No VT category (Nangate45 has no implant layers) drops the default
  // VtSwapMt, as it drops a requested one.
  // repair_setup_parallel_eval_default_sequence covers the multi-VT case.
  ASSERT_EQ(resizer_.vtCategoryCount(), 0);

  OptimizerRunConfig config;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  const std::vector<MoveType> without_vt_swap{
      MoveType::kUnbuffer,
      MoveType::kSizeUp,
      MoveType::kBuffer,
      MoveType::kSplitLoad,
      MoveType::kDecompose,
  };
  EXPECT_EQ(ResizerTestPeer::moveSequence(policy), without_vt_swap);

  OptimizerRunConfig requested;
  requested.sequence = {MoveType::kVtSwap, MoveType::kSizeUp};
  SetupParallelEvalPolicy explicit_policy(
      resizer_, committer, setup_context, requested);
  ASSERT_TRUE(explicit_policy.start());
  const std::vector<MoveType> size_up_only{MoveType::kSizeUp};
  EXPECT_EQ(ResizerTestPeer::moveSequence(explicit_policy), size_up_only);

  // -skip_buffering removes the default RebufferMt and SplitLoadMt the same
  // way.
  OptimizerRunConfig skipped;
  skipped.skip_buffering = true;
  SetupParallelEvalPolicy filtered(resizer_, committer, setup_context, skipped);
  ASSERT_TRUE(filtered.start());
  const std::vector<MoveType> unbuffer_and_size_up{
      MoveType::kUnbuffer,
      MoveType::kSizeUp,
      MoveType::kDecompose,
  };
  EXPECT_EQ(ResizerTestPeer::moveSequence(filtered), unbuffer_and_size_up);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyAcceptsSwapPinsInSequence)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSwapPins, MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  ASSERT_EQ(ResizerTestPeer::moveSequence(policy).size(), 2u);
  EXPECT_EQ(ResizerTestPeer::moveSequence(policy).front(), MoveType::kSwapPins);
  ASSERT_EQ(ResizerTestPeer::moveGenerators(policy).size(), 2u);
  EXPECT_EQ(ResizerTestPeer::moveGenerators(policy).front()->type(),
            MoveType::kSwapPins);
}

namespace {

// Move types of the generators a PARALLEL_EVAL run holds, in order.
std::vector<MoveType> generatorTypes(const SetupParallelEvalPolicy& policy)
{
  std::vector<MoveType> types;
  for (const std::unique_ptr<MoveGenerator>& generator :
       ResizerTestPeer::moveGenerators(policy)) {
    types.push_back(generator->type());
  }
  return types;
}

class TestResizerMtBank : public TestResizerMt
{
 protected:
  void SetUp() override
  {
    readLiberty(getFilePath(
        "_main/openroad/rsz/test/repair_setup_parallel_eval_mbff.lib"));
    odb::dbTechLayer::create(
        db_->getTech(), "MBFF_LVT", odb::dbTechLayerType::IMPLANT);
    ASSERT_TRUE(updateLib(
        lib_, "_main/openroad/rsz/test/repair_setup_parallel_eval_mbff.lef"));
    readVerilogAndSetup("TestResizerMt_DelayEstimator.v", true, false);
  }
};

}  // namespace

TEST_F(TestResizerMtBank, WnsTailExemptsOnlyBankSwapBatchesFromTnsLimit)
{
  odb::dbInst* ff
      = odb::dbInst::create(block_, db_->findMaster("MBFF_X1"), "bank");
  ASSERT_NE(ff, nullptr);
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, context, config);
  ASSERT_TRUE(policy.start());
  ASSERT_TRUE(ResizerTestPeer::startWnsTail(policy, "test"));

  Target bank;
  bank.driver_pin = db_network_->findPin("bank/Q0");
  bank.sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, bank, SideSlackRules{});
  ASSERT_NE(bank.sequential_timing_estimator, nullptr);
  VtSwapMtCandidate bank_swap(resizer_,
                              bank,
                              bank.inst(resizer_),
                              db_network_->findLibertyCell("MBFF_X1_L"),
                              1.0f);
  Target ordinary;
  ordinary.driver_pin = db_network_->findPin("target/Z");
  SizeUpMtCandidate path_swap(resizer_,
                              ordinary,
                              ordinary.inst(resizer_),
                              db_network_->findLibertyCell("BUF_X2"),
                              1.0f);
  const float gain = 1e-12f;
  const float loss = 100e-12f;
  EXPECT_FALSE(
      ResizerTestPeer::acceptsTailBatch(policy, {&path_swap}, gain, loss));
  // The path swap of a mixed batch still faces the TNS limit; the salvage
  // keeps the bank swap alone.
  EXPECT_FALSE(ResizerTestPeer::acceptsTailBatch(
      policy, {&path_swap, &bank_swap}, gain, loss));
  EXPECT_TRUE(
      ResizerTestPeer::acceptsTailBatch(policy, {&bank_swap}, gain, loss));
  EXPECT_FALSE(
      ResizerTestPeer::acceptsTailBatch(policy, {&bank_swap}, 0.0f, loss));
  // A missed mixed batch that gained WNS reverts its path swap alone.
  const std::pair<bool, std::vector<MoveCandidate*>> split
      = ResizerTestPeer::planTailSalvage(
          policy, {&path_swap, &bank_swap}, gain);
  EXPECT_TRUE(split.first);
  EXPECT_EQ(split.second, std::vector<MoveCandidate*>{&path_swap});

  // The speculative stage alone keeps the exemption.  A missed batch kept by
  // speculation stays in the open journal, which a saved bank swap would
  // commit with it: the TNS limit applies again, and a loss within it passes.
  WnsTail& tail = ResizerTestPeer::tail(policy);
  tail.beginSpeculativeStage();
  EXPECT_TRUE(
      ResizerTestPeer::acceptsTailBatch(policy, {&bank_swap}, gain, loss));
  tail.keepSpeculative({});
  EXPECT_FALSE(
      ResizerTestPeer::acceptsTailBatch(policy, {&bank_swap}, gain, loss));
  EXPECT_TRUE(
      ResizerTestPeer::acceptsTailBatch(policy, {&bank_swap}, gain, 0.0f));
  // Without the exemption a split would gain nothing: the culprit search
  // decides instead.
  EXPECT_FALSE(
      ResizerTestPeer::planTailSalvage(policy, {&path_swap, &bank_swap}, gain)
          .first);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyWnsTailHonorsSequenceAndSkips)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);

  // -skip_buffering keeps RebufferMt, which needs wire RC, out of every run
  // below.  The default sequence then holds UnbufferMt, SizeUpMt and
  // DecomposeMt.
  OptimizerRunConfig base;
  base.skip_buffering = true;
  const std::vector<MoveType> size_up_only{MoveType::kSizeUp};
  const std::vector<MoveType> size_up_and_decompose{
      MoveType::kSizeUp,
      MoveType::kDecompose,
  };

  // Under the default sequence the tail adds its pin swaps and size down.
  SetupParallelEvalPolicy default_policy(
      resizer_, committer, setup_context, base);
  ASSERT_TRUE(default_policy.start());
  ASSERT_TRUE(ResizerTestPeer::startWnsTail(default_policy, "test"));
  const std::vector<MoveType> default_tail{
      MoveType::kUnbuffer,
      MoveType::kSizeUp,
      MoveType::kDecompose,
      MoveType::kSwapPins,
      MoveType::kSizeDownFanout,
  };
  EXPECT_EQ(generatorTypes(default_policy), default_tail);

  // The -skip_* options keep each of them out.
  OptimizerRunConfig skipped = base;
  skipped.skip_pin_swap = true;
  skipped.skip_buffer_removal = true;
  skipped.skip_size_down_fanout = true;
  SetupParallelEvalPolicy skipped_policy(
      resizer_, committer, setup_context, skipped);
  ASSERT_TRUE(skipped_policy.start());
  ASSERT_TRUE(ResizerTestPeer::startWnsTail(skipped_policy, "test"));
  EXPECT_EQ(generatorTypes(skipped_policy), size_up_and_decompose);

  // An explicit -sequence is the complete move set, tail included.
  OptimizerRunConfig requested = base;
  requested.sequence = {MoveType::kSizeUp};
  SetupParallelEvalPolicy requested_policy(
      resizer_, committer, setup_context, requested);
  ASSERT_TRUE(requested_policy.start());
  ASSERT_TRUE(ResizerTestPeer::startWnsTail(requested_policy, "test"));
  EXPECT_EQ(generatorTypes(requested_policy), size_up_only);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyRepairTnsLimitsTargetEndpoints)
{
  // Every output port violates.
  resizer_.runRepairSetupPreamble();
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  for (const char* port : {"out0", "out1", "out2", "path_out"}) {
    sta_->setOutputDelay(db_network_->findPin(port),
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
  }

  resizer_.updateParasiticsAndTiming();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.skip_buffering = true;

  // The default -repair_tns of 100% targets every violating endpoint.
  SetupParallelEvalPolicy all_policy(
      resizer_, committer, setup_context, config);
  ASSERT_TRUE(all_policy.start());
  const size_t failing_endpoint_count
      = ResizerTestPeer::collectTargetEndpoints(all_policy);
  ASSERT_GE(failing_endpoint_count, 4u);

  // A smaller share targets the worst endpoints only, as many as LEGACY.
  config.repair_tns_end_percent = 0.5;
  SetupParallelEvalPolicy half_policy(
      resizer_, committer, setup_context, config);
  ASSERT_TRUE(half_policy.start());
  EXPECT_EQ(ResizerTestPeer::collectTargetEndpoints(half_policy),
            failing_endpoint_count / 2);

  // -repair_tns 0 still repairs the worst endpoint.
  config.repair_tns_end_percent = 0.0;
  SetupParallelEvalPolicy worst_policy(
      resizer_, committer, setup_context, config);
  ASSERT_TRUE(worst_policy.start());
  EXPECT_EQ(ResizerTestPeer::collectTargetEndpoints(worst_policy), 1u);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyHonorsMaxUtilization)
{
  // -max_utilization is a share of the core area, which the fixture lacks.
  const odb::Rect core(0, 0, 200000, 200000);
  block_->setDieArea(core);
  block_->setCoreArea(core);
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.skip_buffering = true;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);

  // Below -max_utilization, every batch is legal.
  EXPECT_TRUE(ResizerTestPeer::withinMaxUtilization(policy));

  // A -max_utilization the design already exceeds fails every batch, and the
  // run stops before it commits any move.
  resizer_.setMaxUtilization(1.0e-6);
  ASSERT_TRUE(resizer_.overMaxArea());
  EXPECT_FALSE(ResizerTestPeer::withinMaxUtilization(policy));
  ASSERT_TRUE(policy.start());
  policy.iterate();
  EXPECT_TRUE(policy.converged());
  EXPECT_EQ(ResizerTestPeer::committedMoves(policy), 0);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyHasNoUtilizationCap)
{
  // A core far smaller than the design puts utilization way above 100%.
  const odb::Rect core(0, 0, 1000, 1000);
  block_->setDieArea(core);
  block_->setCoreArea(core);
  prepareUniqueViolatingEndpoint();
  ASSERT_GT(resizer_.utilization(), 1.0);
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.skip_buffering = true;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);

  // Without -max_utilization, no utilization rejects a batch.
  EXPECT_TRUE(ResizerTestPeer::withinMaxUtilization(policy));
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyAreaStopCountsARemoval)
{
  // -max_utilization is a share of the core area, which the fixture lacks.
  const odb::Rect core(0, 0, 200000, 200000);
  block_->setDieArea(core);
  block_->setCoreArea(core);
  prepareUniqueViolatingEndpoint();
  Target removal = makeTarget("path_out", "path_pre1", "Z");
  Target upsize = makeTarget("out2", "target", "Z");
  sta::LibertyCell* larger = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(larger, nullptr);

  // Put the limit half an upsize above the current area, which counts the LEF
  // master areas.
  auto master_area = [this](const char* name) {
    const odb::dbMaster* master = db_->findMaster(name);
    return resizer_.dbuToMeters(master->getWidth())
           * resizer_.dbuToMeters(master->getHeight());
  };
  const double area = resizer_.designArea();
  const double upsize_area = master_area("BUF_X2") - master_area("BUF_X1");
  resizer_.setMaxUtilization((area + 0.5 * upsize_area) / resizer_.coreArea());
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kUnbuffer, MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  // A requested unbuffer move shares a batch with an upsize.  The removal frees
  // more area than the upsize takes, so the design stays below the limit and
  // the run goes on.
  ResizerTestPeer::openBatchJournal(policy);
  UnbufferMtCandidate unbuffer(resizer_, removal);
  SizeUpMtCandidate size_up(resizer_,
                            upsize,
                            upsize.inst(resizer_),
                            larger,
                            /*cost_divisor=*/1.0f);
  ASSERT_TRUE(committer.commit(unbuffer).accepted);
  ASSERT_TRUE(committer.commit(size_up).accepted);
  EXPECT_FALSE(resizer_.overMaxArea());
  EXPECT_TRUE(ResizerTestPeer::withinMaxUtilization(policy));
  EXPECT_FALSE(ResizerTestPeer::finishAtMaxArea(policy));
  EXPECT_FALSE(policy.converged());

  // A limit the batch really crosses ends the run at the checkpoint, which
  // undoes the open batch.
  resizer_.setMaxUtilization(0.5 * area / resizer_.coreArea());
  EXPECT_TRUE(ResizerTestPeer::finishAtMaxArea(policy));
  EXPECT_TRUE(policy.converged());
  EXPECT_FALSE(ResizerTestPeer::batchJournalOpen(policy));
  EXPECT_NE(block_->findInst("path_pre1"), nullptr);
  EXPECT_EQ(block_->findInst("target")->getMaster(), db_->findMaster("BUF_X1"));
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyInPlaceRevertForgetsTheMove)
{
  // A salvage that reverts a cell swap in place keeps the other moves of the
  // batch, as a re-commit without the swap would: the reverted move leaves
  // the batch's instances, so an undo of the batch does not count it.  A
  // batch records each move under its target's instance, so a kept move that
  // changes a cell beside the same target keeps its record.
  prepareUniqueViolatingEndpoint();
  ASSERT_FALSE(HasFatalFailure());
  Target target = makeTarget("out2", "target", "Z");
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  // Two size-ups under the same target, both selected for the batch: one of
  // the target's own buffer, one of path_target.
  const std::array<const char*, 2> instances{"target", "path_target"};
  const std::array<const char*, 2> larger{"BUF_X2", "NAND2_X2"};
  std::vector<TargetEvaluation> evaluations(instances.size());
  BatchSelection selection;
  for (size_t index = 0; index < instances.size(); ++index) {
    evaluations[index].candidates.push_back(std::make_unique<SizeUpMtCandidate>(
        resizer_,
        target,
        db_network_->findInstance(instances[index]),
        db_network_->findLibertyCell(larger[index]),
        1.0f));
    evaluations[index].best_candidate
        = evaluations[index].candidates.front().get();
    selection.evaluation_indices.push_back(index);
  }
  ResizerTestPeer::openBatchJournal(policy);
  ASSERT_EQ(ResizerTestPeer::commitBatch(policy, evaluations, selection), 2);
  ASSERT_TRUE(
      ResizerTestPeer::revertInPlace(policy, {evaluations[0].best_candidate}));
  EXPECT_EQ(block_->findInst("target")->getMaster(), db_->findMaster("BUF_X1"));
  EXPECT_EQ(block_->findInst("path_target")->getMaster(),
            db_->findMaster("NAND2_X2"));
  EXPECT_EQ(ResizerTestPeer::batchInstances(policy),
            std::vector<sta::Instance*>{target.inst(resizer_)});
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyRollbackRecountsDesignArea)
{
  // -max_utilization is a share of the core area, which the fixture lacks.
  const odb::Rect core(0, 0, 200000, 200000);
  block_->setDieArea(core);
  block_->setCoreArea(core);
  prepareUniqueViolatingEndpoint();
  sta::Instance* target = db_network_->findInstance("target");
  sta::LibertyCell* original = db_network_->libertyCell(target);
  sta::LibertyCell* larger = db_network_->findLibertyCell("BUF_X16");

  // Put the -max_utilization limit just above the current area.
  const double area = resizer_.designArea();
  resizer_.setMaxUtilization(area * 1.001 / resizer_.coreArea());
  ASSERT_FALSE(resizer_.overMaxArea());

  // Undoing a batch that crossed the limit puts the design back below it, so
  // later phases and the final report do not see the undone upsize.
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.skip_buffering = true;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  ResizerTestPeer::openBatchJournal(policy);
  ASSERT_TRUE(resizer_.replaceCell(target, larger));
  ASSERT_TRUE(resizer_.overMaxArea());
  ResizerTestPeer::undoBatch(policy);
  ASSERT_EQ(db_network_->libertyCell(target), original);
  EXPECT_FALSE(resizer_.overMaxArea());
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyEffortPresets)
{
  // The stop knobs a PARALLEL_EVAL run starts with for one effort.
  struct StopKnobs
  {
    int stall_max_batches;
    float progress_tns_pct;
    float progress_wns_period_pct;
    int endpoints;
    int max_endpoints;
    float work_pct;
    float min_work;
  };

  const std::function<StopKnobs(RepairEffort)> knobs
      = [](const RepairEffort effort) {
          const ParallelEvalPolicyConfig tuned
              = OptimizationPolicyConfig::forParallelEval(effort).parallel_eval;
          return StopKnobs{
              .stall_max_batches = tuned.stall_max_batches,
              .progress_tns_pct = tuned.progress_tns_pct,
              .progress_wns_period_pct = tuned.progress_wns_period_pct,
              .endpoints = tuned.wns_tail_endpoints,
              .max_endpoints = tuned.wns_tail_max_endpoints,
              .work_pct = tuned.wns_tail_work_pct,
              .min_work = tuned.wns_tail_min_work,
          };
        };

  // The preset values are tuning, so only their shape is checked: high is
  // the default and the reference, and the others only stop sooner.
  EXPECT_EQ(OptimizerRunConfig{}.effort, RepairEffort::kHigh);
  const StopKnobs high = knobs(RepairEffort::kHigh);
  EXPECT_GT(high.endpoints, 0);

  // medium keeps the tail, loosens nothing, and tightens at least one rule
  // on the batch side and one on the tail side.
  const StopKnobs medium = knobs(RepairEffort::kMedium);
  EXPECT_EQ(medium.endpoints, high.endpoints);
  EXPECT_LE(medium.stall_max_batches, high.stall_max_batches);
  EXPECT_GE(medium.progress_tns_pct, high.progress_tns_pct);
  EXPECT_GE(medium.progress_wns_period_pct, high.progress_wns_period_pct);
  EXPECT_LE(medium.max_endpoints, high.max_endpoints);
  EXPECT_LE(medium.work_pct, high.work_pct);
  EXPECT_LE(medium.min_work, high.min_work);
  EXPECT_TRUE(medium.stall_max_batches < high.stall_max_batches
              || medium.progress_tns_pct > high.progress_tns_pct);
  EXPECT_TRUE(medium.max_endpoints < high.max_endpoints
              || medium.work_pct < high.work_pct
              || medium.min_work < high.min_work);

  // low never starts the tail and leaves the batch stall as high has it.
  const StopKnobs low = knobs(RepairEffort::kLow);
  EXPECT_EQ(low.endpoints, 0);
  EXPECT_EQ(low.stall_max_batches, high.stall_max_batches);
  EXPECT_FLOAT_EQ(low.progress_tns_pct, high.progress_tns_pct);
  EXPECT_FLOAT_EQ(low.progress_wns_period_pct, high.progress_wns_period_pct);

  EXPECT_EQ(resizer_.repairEffortFromString("low"), RepairEffort::kLow);
  EXPECT_EQ(resizer_.repairEffortFromString("medium"), RepairEffort::kMedium);
  EXPECT_EQ(resizer_.repairEffortFromString("high"), RepairEffort::kHigh);
  EXPECT_THROW(resizer_.repairEffortFromString("max"), std::runtime_error);
}

TEST_F(TestResizerMtSequential,
       SequentialPolicyOffParityAndCandidateIntegration)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(5e-12, sta::MinMax::max());
  setDataSlack(5e-12, sta::MinMax::min());
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* larger = db_network_->findLibertyCell("DFF_X2");
  sta::LibertyCell* low_vt = db_network_->findLibertyCell("DFF_X1_L");
  ASSERT_NE(larger, nullptr);
  ASSERT_NE(low_vt, nullptr);
  copyFlipFlopChecks(current, low_vt);
  ASSERT_FALSE(HasFatalFailure());

  // Isolate a small D-load loss while retaining the candidate's faster Q model.
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    for (const sta::MinMax* min_max : sta::MinMax::range()) {
      low_vt->findLibertyPort("D")->setCapacitance(
          rf,
          min_max,
          current->findLibertyPort("D")->capacitance(rf, min_max) * 1.05f);
    }
  }

  for (const bool enabled : {true, false}) {
    SCOPED_TRACE(enabled ? "sequential" : "combinational");
    MoveCommitter committer(resizer_);
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.setup_slack_margin = 1.0;
    config.sequence = {MoveType::kSizeUp};
    SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    ResizerTestPeer::policyConfig(policy).delay_estimation_levels = 0;
    Target target = makeTarget("out0", "dq_seq", "Q");
    ResizerTestPeer::prepareTarget(
        policy, target, kEstimatorContextCache | kSequentialEstimatorCache);
    ASSERT_TRUE(target.estimator_context.has_value());
    ASSERT_NE(target.sequential_timing_estimator, nullptr);
    const std::shared_ptr<const SequentialTimingEstimator> prepared
        = target.sequential_timing_estimator;
    ResizerTestPeer::prepareTarget(
        policy, target, kEstimatorContextCache | kSequentialEstimatorCache);
    EXPECT_EQ(target.sequential_timing_estimator, prepared);
    // A target without the sequential estimator scores the plain window.
    if (!enabled) {
      target.sequential_timing_estimator = nullptr;
    }
    const std::optional<EstimatorContext> baseline
        = DelayEstimator::buildContext(resizer_, target, 0);
    ASSERT_TRUE(baseline.has_value());
    expectSameDelayContext(*target.estimator_context, *baseline);

    for (const bool size_up : {true, false}) {
      SCOPED_TRACE(size_up ? "size_up" : "vt_swap");
      sta::LibertyCell* replacement = size_up ? larger : low_vt;
      const DelayEstimate raw
          = DelayEstimator::estimate(*target.estimator_context, replacement);
      ASSERT_TRUE(raw.legal) << failReasonName(raw.reason);
      SizeUpMtCandidate size(resizer_,
                             target,
                             target.inst(resizer_),
                             replacement,
                             /*cost_divisor=*/1.0f);
      VtSwapMtCandidate vt(resizer_,
                           target,
                           target.inst(resizer_),
                           replacement,
                           /*cost_divisor=*/1.0f);
      const Estimate estimate = size_up ? size.estimate() : vt.estimate();
      ASSERT_TRUE(estimate.raw_gain.has_value());
      if (!enabled) {
        ASSERT_TRUE(estimate.legal) << estimate.reason;
        EXPECT_FLOAT_EQ(*estimate.raw_gain, raw.arrival_impr);
        EXPECT_FALSE(estimate.sequential_penalty.has_value());
        EXPECT_FLOAT_EQ(estimate.score, raw.arrival_impr);
        continue;
      }

      // The policy scores a flip-flop swap by the sequential estimate alone:
      // the change of the cell's worst setup slack.  The target's own gain
      // less that score is what the D check costs it.
      const SequentialTimingEstimator::Result swap
          = prepared->estimate(replacement);
      ASSERT_TRUE(swap.legal) << swap.reason;
      ASSERT_TRUE(estimate.sequential_penalty.has_value());
      EXPECT_FLOAT_EQ(estimate.score, swap.gain);
      EXPECT_FLOAT_EQ(*estimate.raw_gain, swap.target_gain);
      EXPECT_FLOAT_EQ(*estimate.sequential_penalty,
                      swap.target_gain - swap.gain);
      EXPECT_EQ(estimate.legal, swap.gain > 0.0f);
    }
  }

  EXPECT_EQ(block_->findInst("dq_seq")->getMaster(), db_->findMaster("DFF_X1"));
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyAdaptiveBatchControlsAndRetry)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ResizerTestPeer::policyConfig(policy).parallel_eval.min_batch_cap = 256;
  ResizerTestPeer::policyConfig(policy).parallel_eval.retry_batch_cap = 8;
  ResizerTestPeer::startSmallBatchRetry(policy);
  std::vector<BatchCandidate> candidates(12);
  for (size_t index = 0; index < candidates.size(); ++index) {
    candidates[index].evaluation_index = index;
    candidates[index].local_score = index == 0 ? 100.0f : 1.0f;
    candidates[index].priority_score = candidates[index].local_score;
    candidates[index].impact.complete = true;
  }

  EXPECT_TRUE(ResizerTestPeer::smallBatchRetryStarted(policy));

  // The retry ignores adaptive growth and keeps its small fixed cap.
  EXPECT_EQ(ResizerTestPeer::effectiveBatchCap(policy, 100000), 8);
  EXPECT_EQ(ResizerTestPeer::batchSelector(policy)
                .select(candidates,
                        ResizerTestPeer::effectiveBatchCap(policy, 100000),
                        false)
                .evaluation_indices.size(),
            8);
  ResizerTestPeer::smallBatchRetryStarted(policy) = false;
  EXPECT_EQ(ResizerTestPeer::effectiveBatchCap(policy, 100000),
            ResizerTestPeer::policyConfig(policy).parallel_eval.max_batch_cap);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyStallBudgetCountsMoves)
{
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ParallelEvalPolicyConfig& parallel_eval
      = ResizerTestPeer::policyConfig(policy).parallel_eval;
  parallel_eval.min_batch_cap = 64;
  parallel_eval.stall_batches = 6;

  // Budget: stall iterations worth of full batches.
  EXPECT_EQ(ResizerTestPeer::stall(policy).moveBudget(), 384);

  // A grown batch scales the budget so one missed batch cannot spend it.
  ResizerTestPeer::lastCap(ResizerTestPeer::stall(policy)) = 512;
  EXPECT_EQ(ResizerTestPeer::stall(policy).moveBudget(), 3072);

  // A small retry batch keeps the configured size as the floor.
  ResizerTestPeer::lastCap(ResizerTestPeer::stall(policy)) = 8;
  EXPECT_EQ(ResizerTestPeer::stall(policy).moveBudget(), 384);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyRetriesWhenNoMoveIsKept)
{
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.skip_buffering = true;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  sta::Instance* target = db_network_->findInstance("target");

  // Missed batches of 512 moves spend the stall budget of three batches
  // before the miss limit of five; the retry runs batches of four moves.
  ParallelEvalPolicyConfig& parallel_eval
      = ResizerTestPeer::policyConfig(policy).parallel_eval;
  parallel_eval.min_batch_cap = 64;
  parallel_eval.stall_batches = 3;
  parallel_eval.stall_max_batches = 24;
  parallel_eval.max_checkpoint_misses = 5;
  parallel_eval.retry_batch_cap = 4;

  // Each batch commits `cap` moves and misses the checkpoint.
  const auto miss_batches = [&](const int count, const int cap) {
    for (int batch = 0; batch < count; ++batch) {
      ResizerTestPeer::stall(policy).beginBatch(cap, 1000);
      ResizerTestPeer::stall(policy).endBatch(cap);
      ResizerTestPeer::noteMissedBatch(policy, true);
      ResizerTestPeer::applyStopRules(policy, cap);
    }
  };

  // A run that kept a move hands the batches to the WNS tail at the third
  // miss, which spends the stall budget.
  ASSERT_TRUE(policy.start());
  ResizerTestPeer::committedMoves(policy) = 1;
  miss_batches(2, 512);
  EXPECT_FALSE(ResizerTestPeer::tail(policy).active());
  miss_batches(1, 512);
  EXPECT_FALSE(ResizerTestPeer::smallBatchRetryStarted(policy));
  EXPECT_TRUE(ResizerTestPeer::tail(policy).active());

  // A run that kept no move retries with small batches instead, with a fresh
  // stall budget and the tabu targets back.
  ASSERT_TRUE(policy.start());
  ResizerTestPeer::tabu(policy).addTabu(target,
                                        ResizerTestPeer::batchIndex(policy));
  miss_batches(3, 512);
  ASSERT_TRUE(ResizerTestPeer::smallBatchRetryStarted(policy));
  EXPECT_FALSE(ResizerTestPeer::tail(policy).active());
  EXPECT_FALSE(policy.converged());
  EXPECT_EQ(ResizerTestPeer::effectiveBatchCap(policy, 100000), 4);
  EXPECT_EQ(ResizerTestPeer::stall(policy).stall(), StallMonitor::Stall::kNone);
  EXPECT_FALSE(ResizerTestPeer::tabu(policy).isTabu(target));

  // The retry runs once: its fifth miss hands the run to the tail.
  miss_batches(4, 4);
  EXPECT_FALSE(ResizerTestPeer::tail(policy).active());
  miss_batches(1, 4);
  EXPECT_TRUE(ResizerTestPeer::tail(policy).active());
}

TEST(TestParallelEvalRules, ParallelEvalCheckpointPrioritizesWns)
{
  EXPECT_TRUE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -9.0f, -110.0f, -10.0f, 0.0f));
  EXPECT_FALSE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -11.0f, -90.0f, -10.0f, 0.0f));
  EXPECT_TRUE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -10.0f, -90.0f, -10.0f, 0.0f));
  EXPECT_FALSE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -10.0f, -110.0f, -10.0f, 0.0f));

  // Within the tolerance band below the best WNS, TNS progress is enough.
  EXPECT_TRUE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -10.05f, -90.0f, -10.0f, 0.1f));
  EXPECT_FALSE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -10.05f, -100.0f, -10.0f, 0.1f));
  EXPECT_FALSE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.0f, -100.0f, -10.2f, -90.0f, -10.0f, 0.1f));

  // The band is anchored on the best checkpoint, not the last one.
  EXPECT_FALSE(SetupParallelEvalPolicy::batchImprovesCheckpoint(
      -10.1f, -100.0f, -10.15f, -90.0f, -10.0f, 0.1f));
}

// The WNS progress step is a share of the reference clock period, so the
// same gain counts the same at any WNS, also near zero.
TEST(TestParallelEvalRules, ParallelEvalStallProgressFollowsThePeriod)
{
  const ParallelEvalPolicyConfig config;
  const float period = 500e-12f;
  const float step = period * config.progress_wns_period_pct / 100.0f;
  StallMonitor stall(config);
  stall.reset(-1e-9f, period);

  // TNS stays flat, so the WNS gain alone decides.
  for (const float wns : {-100e-12f, -1e-12f, -0.01e-12f}) {
    stall.onSaved(-1e-9f, wns, wns + 2.0f * step, -1e-9f, 0.0);
    EXPECT_FALSE(stall.wnsStalled()) << wns;
    stall.onSaved(-1e-9f, wns, wns + 0.5f * step, -1e-9f, 0.0);
    EXPECT_TRUE(stall.wnsStalled()) << wns;
  }

  // A shorter period lowers the step with it.
  stall.reset(-1e-9f, period / 10.0f);
  stall.onSaved(-1e-9f, -1e-12f, -1e-12f + 0.5f * step, -1e-9f, 0.0);
  EXPECT_FALSE(stall.wnsStalled());
}

namespace {

// True when the stall window stops the batches after saves that each gain
// `gain` from `wns`, with TNS and the failing endpoint count unchanged.
bool windowStallsAfterGains(const ParallelEvalPolicyConfig& config,
                            const float period,
                            const float wns,
                            const float gain)
{
  StallMonitor stall(config);
  stall.reset(-1e-9f, period);
  float best_wns = wns;
  for (int save = 0; save <= config.stall_window; ++save) {
    stall.beginBatch(config.min_batch_cap, 10);
    stall.onSaved(-1e-9f, best_wns, best_wns + gain, -1e-9f, 100.0 * save);
    best_wns += gain;
  }
  return stall.windowStalled();
}

}  // namespace

// The window weighs the average WNS gain against the reference clock period,
// so gains far below it stop the batches near WNS zero as well.
TEST(TestParallelEvalRules, ParallelEvalStallWindowFollowsThePeriod)
{
  const ParallelEvalPolicyConfig config;
  const float period = 500e-12f;
  const float step = period * config.stall_wns_period_pct / 100.0f;
  EXPECT_TRUE(windowStallsAfterGains(config, period, -0.5e-12f, 0.5f * step));
  EXPECT_TRUE(windowStallsAfterGains(config, period, -100e-12f, 0.5f * step));
  EXPECT_FALSE(windowStallsAfterGains(config, period, -0.5e-12f, 2.0f * step));
  EXPECT_FALSE(windowStallsAfterGains(config, period, -100e-12f, 2.0f * step));
  EXPECT_FALSE(windowStallsAfterGains(config, period, -100e-12f, 1.2f * step));
}

// A tail batch is WNS progress only when it gains a share of the reference
// clock period, whatever the WNS.
TEST(TestParallelEvalRules, ParallelEvalTailGainFollowsThePeriod)
{
  const ParallelEvalPolicyConfig config;
  const float period = 500e-12f;
  const float min_gain = period * config.wns_tail_min_gain_period_pct / 100.0f;
  WnsTail tail(config);
  ASSERT_TRUE(tail.start(0.0, period));
  for (const float wns : {-100e-12f, -0.01e-12f}) {
    tail.afterBatch(wns, wns + 0.5f * min_gain, true);
    EXPECT_EQ(ResizerTestPeer::batchesWithoutGain(tail), 1) << wns;
    tail.afterBatch(wns, wns + 2.0f * min_gain, true);
    EXPECT_EQ(ResizerTestPeer::batchesWithoutGain(tail), 0) << wns;
  }
}

// The reference clock period is the shortest period of a clock with source
// pins, and it scales the checkpoint tolerance.  Without clocks the shortest
// set_max_delay sets it.
TEST_F(TestResizerMt, SetupParallelEvalPolicyReferencePeriod)
{
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  const float period = sdc->findClock("clk")->period();
  const ParallelEvalPolicyConfig& parallel_eval
      = ResizerTestPeer::policyConfig(policy).parallel_eval;
  EXPECT_FLOAT_EQ(ResizerTestPeer::referencePeriod(policy), period);
  EXPECT_FLOAT_EQ(
      ResizerTestPeer::checkpointWnsTolerance(policy),
      period * parallel_eval.checkpoint_wns_tolerance_period_pct / 100.0f);

  // A faster virtual clock times only IO constraints and does not count.
  const sta::FloatSeq waveform{0.0f, period / 8.0f};
  sta_->makeClock("vclk",
                  sta::PinSet(db_network_),
                  /*add_to_pins=*/false,
                  period / 4.0f,
                  waveform,
                  /*comment=*/"",
                  sta_->cmdMode());
  EXPECT_FLOAT_EQ(ResizerTestPeer::findReferencePeriod(policy, -1e-12f),
                  period);

  // Without a clock with source pins the virtual clock sets the scale, and
  // without any clock the initial WNS does.
  sta_->removeClock(sdc->findClock("clk"), sdc);
  EXPECT_FLOAT_EQ(ResizerTestPeer::findReferencePeriod(policy, -1e-12f),
                  period / 4.0f);
  sta_->removeClock(sdc->findClock("vclk"), sdc);
  EXPECT_FLOAT_EQ(ResizerTestPeer::findReferencePeriod(policy, -1e-12f),
                  1e-12f);

  // The shortest set_max_delay stands in for the period; a shorter
  // set_min_delay bounds hold and does not count.
  for (const sta::MinMax* min_max : {sta::MinMax::max(), sta::MinMax::min()}) {
    sta::PinSet* to_pins = new sta::PinSet(db_network_);
    to_pins->insert(db_network_->findPin("out2"));
    sta::ExceptionTo* to = sta_->makeExceptionTo(to_pins,
                                                 /*to_clks=*/nullptr,
                                                 /*to_insts=*/nullptr,
                                                 sta::RiseFallBoth::riseFall(),
                                                 sta::RiseFallBoth::riseFall(),
                                                 sdc);
    sta_->makePathDelay(
        /*from=*/nullptr,
        /*thrus=*/nullptr,
        to,
        min_max,
        /*ignore_clk_latency=*/false,
        /*break_path=*/false,
        min_max == sta::MinMax::max() ? period / 2.0f : period / 8.0f,
        /*comment=*/"",
        sdc);
  }
  EXPECT_FLOAT_EQ(ResizerTestPeer::findReferencePeriod(policy, -1e-12f),
                  period / 2.0f);

  // A clock outranks set_max_delay even when the max delay is shorter.
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  sta_->makeClock("clk",
                  clk_pins,
                  /*add_to_pins=*/false,
                  period,
                  sta::FloatSeq{0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());
  EXPECT_FLOAT_EQ(ResizerTestPeer::findReferencePeriod(policy, -1e-12f),
                  period);
}

// The tabu takes only instances a rollback kept: a deleted instance can hand
// its address to the next instance OpenDB creates.
TEST_F(TestResizerMt, ParallelEvalKeptInstancesSkipDeletedOnes)
{
  odb::dbInst* kept_db_inst = block_->findInst("target");
  ASSERT_NE(kept_db_inst, nullptr);
  odb::dbInst* deleted_db_inst
      = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "deleted_probe");
  ASSERT_NE(deleted_db_inst, nullptr);
  const std::vector<InstanceRecord> records{
      {
          .inst = db_network_->dbToSta(kept_db_inst),
          .name = "target",
          .extra_victims = {},
      },
      {
          .inst = db_network_->dbToSta(deleted_db_inst),
          .name = "deleted_probe",
          .extra_victims = {},
      },
  };

  // The next instance may take the address of the deleted one.
  odb::dbInst::destroy(deleted_db_inst);
  ASSERT_NE(odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "new_probe"),
            nullptr);

  EXPECT_EQ(keptInstances(db_network_, records),
            std::vector<sta::Instance*>{records[0].inst});
}

// A victim deleted and recreated by rollback may land at a new dbInst* address
// when another instance occupies its old slot; keptInstances() must still
// resolve both the primary victim and extra_victims by name.
TEST_F(TestResizerMt,
       ParallelEvalKeptInstancesResolvesRestoredInstanceAtNewAddress)
{
  odb::dbMaster* buffer = db_->findMaster("BUF_X1");
  ASSERT_NE(buffer, nullptr);
  odb::dbInst* orig_db_inst
      = odb::dbInst::create(block_, buffer, "victim_orig");
  odb::dbInst* extra_db_inst
      = odb::dbInst::create(block_, buffer, "victim_extra");
  ASSERT_NE(orig_db_inst, nullptr);
  ASSERT_NE(extra_db_inst, nullptr);

  const std::vector<InstanceRecord> records{
      {
          .inst = db_network_->dbToSta(orig_db_inst),
          .name = "victim_orig",
          .extra_victims = {"victim_extra"},
      },
  };

  // Occupy the deleted victim's OpenDB slot before recreating it by name so
  // the restored dbInst* has a distinct address.
  odb::dbInst::destroy(orig_db_inst);
  odb::dbInst* spacer = odb::dbInst::create(block_, buffer, "slot_spacer");
  ASSERT_NE(spacer, nullptr);
  odb::dbInst* restored_db_inst
      = odb::dbInst::create(block_, buffer, "victim_orig");
  ASSERT_NE(restored_db_inst, nullptr);
  ASSERT_NE(restored_db_inst, orig_db_inst);

  EXPECT_EQ(keptInstances(db_network_, records),
            (std::vector<sta::Instance*>{
                db_network_->dbToSta(restored_db_inst),
                db_network_->dbToSta(extra_db_inst),
            }));
}

// A new instance at the address of a deleted one does not inherit its tabu,
// undo count or exclusion.
TEST_F(TestResizerMt, ParallelEvalTabuSkipsReusedAddress)
{
  const ParallelEvalPolicyConfig config;
  ASSERT_GE(config.max_undos_per_instance, 2);
  MissTabu tabu(config);
  tabu.reset(db_network_);
  odb::dbMaster* buffer = db_->findMaster("BUF_X1");
  odb::dbInst* deleted_db_inst
      = odb::dbInst::create(block_, buffer, "deleted_probe");
  ASSERT_NE(deleted_db_inst, nullptr);
  sta::Instance* deleted = db_network_->dbToSta(deleted_db_inst);
  for (int undo = 0; undo < config.max_undos_per_instance; ++undo) {
    tabu.recordUndo(deleted, 0);
  }
  ASSERT_TRUE(tabu.isTabu(deleted));
  ASSERT_TRUE(tabu.isExcluded(deleted));

  // The table hands the freed slot to the next instance.
  odb::dbInst::destroy(deleted_db_inst);
  odb::dbInst* new_db_inst = odb::dbInst::create(block_, buffer, "new_probe");
  sta::Instance* reused = db_network_->dbToSta(new_db_inst);
  ASSERT_EQ(reused, deleted);
  EXPECT_FALSE(tabu.isTabu(reused));
  EXPECT_FALSE(tabu.isExcluded(reused));

  // Its undo count starts from zero.
  EXPECT_FALSE(tabu.recordUndo(reused, 1));
  EXPECT_TRUE(tabu.isTabu(reused));
  EXPECT_FALSE(tabu.isExcluded(reused));
}

namespace {

// The loads the RebufferMt candidate trees put behind a buffer, in order.
std::vector<const sta::Pin*> loadsBehindBuffers(
    const CandidateVector& candidates)
{
  std::vector<const sta::Pin*> loads;
  for (const std::unique_ptr<MoveCandidate>& candidate : candidates) {
    const RebufferTreePlan& plan
        = static_cast<const RebufferMtCandidate&>(*candidate).plan();
    for (const BufferTreeLoadPath& load_path : plan.load_paths) {
      if (std::ranges::any_of(
              load_path.stages, [](const BufferTreePathStage& stage) {
                return stage.type == BufferTreeStageType::kBuffer;
              })) {
        loads.push_back(load_path.load_pin);
      }
    }
  }
  return loads;
}

}  // namespace

// The tree export leaves a dont-touch load on the driver net, so RebufferMt
// makes no candidate from a tree that puts one behind a buffer.
TEST_F(TestResizerMt, RebufferMtDropsTreeWithDontTouchLoadBehindBuffer)
{
  // Placed loads give RebufferMt a Steiner tree to plan on.
  int x = 1000;
  for (odb::dbInst* inst : block_->getInsts()) {
    inst->setLocation(x, 1000);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    x += 200000;
  }
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();

  MoveCommitter committer(resizer_);
  committer.init();
  OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  RebufferMtGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  generator.startPhase(0);
  Target target = makeTarget("out0", "target", "Z");
  target.fanout = 3;
  target.estimator_context = DelayEstimator::buildContext(resizer_, target, 0);
  ASSERT_TRUE(generator.isApplicable(target));
  generator.prepareInputs(target);

  // Mark a load that a tree puts behind a buffer as dont-touch and plan again.
  const std::vector<const sta::Pin*> buffered
      = loadsBehindBuffers(generator.generate(target));
  ASSERT_FALSE(buffered.empty());
  const sta::Pin* load_pin = buffered.front();
  db_network_->staToDb(db_network_->instance(load_pin))->setDoNotTouch(true);
  const std::vector<const sta::Pin*> buffered_after
      = loadsBehindBuffers(generator.generate(target));
  generator.finishPhase();
  EXPECT_EQ(std::ranges::count(buffered_after, load_pin), 0);
}

// Resizer::makeBufferedNet() returns nullptr without a parasitics source, and
// in placement mode whenever any flat pin on the driver net is unplaced.  Both
// BufferGenerator and RebufferMtGenerator must reject such targets in
// isApplicable() instead of calling makeBufferedNet() and warning RSZ-0075.
TEST_F(TestResizerMt, BufferGeneratorsRejectNetWithoutBufferedNet)
{
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();

  MoveCommitter committer(resizer_);
  committer.init();
  OptimizerRunConfig run_config;
  const OptimizationPolicyConfig legacy_config;
  const OptimizationPolicyConfig pe_config
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  BufferGenerator legacy_generator(
      makeGeneratorContext(resizer_, committer, run_config, legacy_config));
  RebufferMtGenerator pe_generator(
      makeGeneratorContext(resizer_, committer, run_config, pe_config));

  Target target = makeTarget("out0", "target", "Z");
  target.fanout = 3;
  target.estimator_context = DelayEstimator::buildContext(resizer_, target, 0);

  // 1. All instances unplaced (pre-place netlist).
  for (odb::dbInst* inst : block_->getInsts()) {
    inst->setPlacementStatus(odb::dbPlacementStatus::NONE);
  }
  EXPECT_FALSE(legacy_generator.isApplicable(target));
  EXPECT_FALSE(pe_generator.isApplicable(target));

  // 2. Driver placed, but a load on the same flat net is still unplaced.
  odb::dbNet* db_net = db_network_->findFlatDbNet(target.driver_pin);
  ASSERT_NE(db_net, nullptr);
  odb::dbInst* driver_inst = db_network_->staToDb(target.inst(resizer_));
  ASSERT_NE(driver_inst, nullptr);
  driver_inst->setLocation(1000, 1000);
  driver_inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  EXPECT_FALSE(legacy_generator.isApplicable(target));
  EXPECT_FALSE(pe_generator.isApplicable(target));

  // 3. Once every pin on the net is placed, both generators accept the target.
  int x = 1000;
  for (odb::dbITerm* iterm : db_net->getITerms()) {
    odb::dbInst* inst = iterm->getInst();
    inst->setLocation(x, 1000);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    x += 200000;
  }
  EXPECT_TRUE(legacy_generator.isApplicable(target));
  EXPECT_TRUE(pe_generator.isApplicable(target));

  // 4. An unplaced port rejects the net even when its instances are placed.
  Target port_target = makeTarget("out0", "load0", "Z");
  port_target.fanout = 1;
  port_target.estimator_context
      = DelayEstimator::buildContext(resizer_, port_target, 0);
  EXPECT_FALSE(legacy_generator.isApplicable(port_target));
  EXPECT_FALSE(pe_generator.isApplicable(port_target));

  odb::dbBPin* bpin = odb::dbBPin::create(block_->findBTerm("out0"));
  odb::dbBox::create(
      bpin, db_->getTech()->findLayer("metal1"), 0, 0, 1000, 1000);
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  EXPECT_TRUE(legacy_generator.isApplicable(port_target));
  EXPECT_TRUE(pe_generator.isApplicable(port_target));

  // 5. Without a parasitics source, even a fully placed net is rejected.
  ep_.setParasiticsSrc(est::ParasiticsSrc::kNone);
  EXPECT_FALSE(legacy_generator.isApplicable(target));
  EXPECT_FALSE(pe_generator.isApplicable(target));
}

TEST_F(TestResizerMt, BottleneckAnalysisWeighsTheViolatingCone)
{
  resizer_.runRepairSetupPreamble();
  // A margin above every slack makes every endpoint violating.
  const float margin = 1.0f;
  std::vector<BottleneckAnalysis::EndpointSlack> endpoints;
  for (sta::Vertex* endpoint : sta_->endpoints()) {
    endpoints.emplace_back(endpoint->pin(),
                           sta_->slack(endpoint, sta::MinMax::max()));
  }
  std::ranges::sort(endpoints,
                    [](const BottleneckAnalysis::EndpointSlack& lhs,
                       const BottleneckAnalysis::EndpointSlack& rhs) {
                      return lhs.second < rhs.second;
                    });
  ASSERT_FALSE(endpoints.empty());

  BottleneckAnalysis analysis(sta_.get(), sta::MinMax::max());
  analysis.analyze(endpoints, margin, 1024, 1024);
  EXPECT_GT(analysis.coneSize(), endpoints.size());

  // The driver on out0's worst path sits in the cone, so its rank grows by
  // 1 + bottleneck_scale * severity_ratio^bottleneck_exponent,
  // with severity_ratio in (0, 1].
  const BatchPriorityConfig priority{
      .bottleneck_scale = 2.0f,
      .bottleneck_exponent = 2.0f,
  };
  const Target target = makeTarget("out0", "target", "Z");
  const float driver = analysis.bottleneckPriorityScore(
      1.0f, target.vertex(resizer_), priority);
  EXPECT_GT(driver, 1.0f);
  EXPECT_LE(driver, 3.0f);

  // A vertex outside the cone keeps its local score.
  EXPECT_FLOAT_EQ(analysis.bottleneckPriorityScore(5.0f, nullptr, priority),
                  5.0f);
}

// Vertex ids start at 1, so the newest vertex has an id equal to the vertex
// count.  A buffer inserted in the violating cone gets its cone weight.
TEST_F(TestResizerMt, BottleneckAnalysisWeighsTheNewestVertex)
{
  resizer_.runRepairSetupPreamble();
  sta::Instance* buffer = resizer_.insertBufferAfterDriver(
      db_network_->findNet("n1"), db_network_->findLibertyCell("BUF_X1"));
  ASSERT_NE(buffer, nullptr);
  resizer_.updateParasiticsAndTiming();

  sta::Graph* graph = sta_->graph();
  sta::Vertex* newest = nullptr;
  sta::VertexIterator vertex_iter(graph);
  while (vertex_iter.hasNext()) {
    sta::Vertex* vertex = vertex_iter.next();
    if (newest == nullptr || graph->id(vertex) > graph->id(newest)) {
      newest = vertex;
    }
  }
  ASSERT_NE(newest, nullptr);
  ASSERT_EQ(db_network_->instance(newest->pin()), buffer);
  ASSERT_GE(graph->id(newest), graph->vertexCount());

  // A margin above every slack makes every endpoint violating.
  std::vector<BottleneckAnalysis::EndpointSlack> endpoints;
  for (sta::Vertex* endpoint : sta_->endpoints()) {
    endpoints.emplace_back(endpoint->pin(),
                           sta_->slack(endpoint, sta::MinMax::max()));
  }
  BottleneckAnalysis analysis(sta_.get(), sta::MinMax::max());
  analysis.analyze(endpoints, 1.0f, 1024, 1024);
  const BatchPriorityConfig priority{
      .bottleneck_scale = 2.0f,
      .bottleneck_exponent = 2.0f,
  };
  EXPECT_GT(analysis.bottleneckPriorityScore(1.0f, newest, priority), 1.0f);
}

namespace {

// kWide registers src<i> meet in one buffer, "shared", which drives kWide
// registers dst<i>.  Next to them, src_alone drives dst_alone directly.  kWide
// is above the 64 endpoints or startpoints that one bitset word holds.
class TestResizerMtWideCone : public TestResizerMt
{
 protected:
  static constexpr int kWide = 70;
  // Above every slack, so every vertex violates.
  static constexpr float kMargin = 10e-9f;

  void SetUp() override
  {
    TestResizerMt::SetUp();
    std::vector<std::string> level;
    for (int i = 0; i < kWide; ++i) {
      const std::string id = std::to_string(i);
      makeInst("src" + id, "DFF_X1", {{"CK", "clk"}, {"Q", "q" + id}});
      level.push_back("q" + id);
    }
    // An OR tree brings the launched paths together.
    int gates = 0;
    while (level.size() > 1) {
      std::vector<std::string> next;
      for (size_t i = 0; i + 1 < level.size(); i += 2) {
        const std::string gate = "or" + std::to_string(gates++);
        makeInst(gate,
                 "OR2_X1",
                 {{"A1", level[i]}, {"A2", level[i + 1]}, {"ZN", gate + "_z"}});
        next.push_back(gate + "_z");
      }
      if (level.size() % 2 == 1) {
        next.push_back(level.back());
      }
      level = next;
    }
    makeInst("shared", "BUF_X16", {{"A", level.front()}, {"Z", "wide"}});
    for (int i = 0; i < kWide; ++i) {
      makeInst(
          "dst" + std::to_string(i), "DFF_X1", {{"CK", "clk"}, {"D", "wide"}});
    }
    makeInst(
        "src_alone", "DFF_X1", {{"CK", "clk"}, {"D", "q0"}, {"Q", "alone"}});
    makeInst("dst_alone", "DFF_X1", {{"CK", "clk"}, {"D", "alone"}});
    sta_->updateTiming(true);
    sta_->findRequireds();

    // Distinct endpoint slacks tell the endpoints apart in the sums.
    for (int i = 0; i < kWide; ++i) {
      endpoints_.emplace_back(pin("dst" + std::to_string(i) + "/D"),
                              i * -10e-12f);
    }
    endpoints_.emplace_back(pin("dst_alone/D"), -3e-9f);
  }

  // Key of `pins`: Master pin name. Value: Name of the net to connect.
  void makeInst(const std::string& name,
                const char* master,
                const std::map<std::string, std::string>& pins)
  {
    odb::dbInst* inst
        = odb::dbInst::create(block_, db_->findMaster(master), name.c_str());
    for (const std::pair<const std::string, std::string>& pin : pins) {
      odb::dbNet* net = block_->findNet(pin.second.c_str());
      if (net == nullptr) {
        net = odb::dbNet::create(block_, pin.second.c_str());
      }
      inst->findITerm(pin.first.c_str())->connect(net);
    }
  }

  const sta::Pin* pin(const std::string& name) const
  {
    const sta::Pin* found = db_network_->findPin(name);
    EXPECT_NE(found, nullptr) << name;
    return found;
  }

  sta::Vertex* driver(const std::string& name) const
  {
    return sta_->graph()->pinDrvrVertex(pin(name));
  }

  sta::Vertex* load(const std::string& name) const
  {
    return sta_->graph()->pinLoadVertex(pin(name));
  }

  // The deficit the analysis reads from STA at a launching register.
  float launchDeficit(const std::string& name) const
  {
    return kMargin
           - sta::delayAsFloat(sta_->slack(driver(name), sta::MinMax::max()));
  }

  static float sumDeficits(
      const std::span<const BottleneckAnalysis::EndpointSlack> endpoints)
  {
    float sum = 0.0f;
    for (const BottleneckAnalysis::EndpointSlack& endpoint : endpoints) {
      sum += kMargin - sta::delayAsFloat(endpoint.second);
    }
    return sum;
  }

  void expectDeficits(const BottleneckAnalysis& analysis,
                      const sta::Vertex* vertex,
                      const float startpoint_sum,
                      const float endpoint_sum) const
  {
    const std::optional<ResizerTestPeer::ConeDeficits> deficits
        = ResizerTestPeer::coneDeficits(analysis, vertex);
    ASSERT_TRUE(deficits.has_value());
    EXPECT_NEAR(deficits->startpoint_deficit_sum,
                startpoint_sum,
                1e-4f * startpoint_sum);
    EXPECT_NEAR(
        deficits->endpoint_deficit_sum, endpoint_sum, 1e-4f * endpoint_sum);
  }

  // dst0 to dst<kWide - 1>, then dst_alone.
  std::vector<BottleneckAnalysis::EndpointSlack> endpoints_;
};

}  // namespace

// Every vertex sums the distinct endpoints it reaches and the distinct
// startpoints that reach it, also past the first bitset word.
TEST_F(TestResizerMtWideCone, BottleneckAnalysisSumsOverManyEndpoints)
{
  BottleneckAnalysis analysis(sta_.get(), sta::MinMax::max());
  // A repeated endpoint counts once and one above the margin not at all.
  std::vector<BottleneckAnalysis::EndpointSlack> endpoints = endpoints_;
  endpoints.push_back(endpoints_.front());
  endpoints.emplace_back(pin("src_alone/D"), 2 * kMargin);
  analysis.analyze(endpoints, kMargin, 1024, 1024);

  float all_starts = 0.0f;
  for (int i = 0; i < kWide; ++i) {
    all_starts += launchDeficit("src" + std::to_string(i) + "/Q");
  }
  const float all_ends = sumDeficits(std::span(endpoints_).first(kWide));
  expectDeficits(analysis, driver("shared/Z"), all_starts, all_ends);
  for (const int i : {0, 1, 63, 64, kWide - 1}) {
    const std::string id = std::to_string(i);
    expectDeficits(analysis,
                   driver("src" + id + "/Q"),
                   launchDeficit("src" + id + "/Q"),
                   all_ends);
    expectDeficits(analysis,
                   load("dst" + id + "/D"),
                   all_starts,
                   sumDeficits(std::span(endpoints_).subspan(i, 1)));
  }

  // The lone path shares nothing, and the cone stops at its register.
  const float lone_end = sumDeficits(std::span(endpoints_).last(1));
  expectDeficits(
      analysis, driver("src_alone/Q"), launchDeficit("src_alone/Q"), lone_end);
  EXPECT_FALSE(
      ResizerTestPeer::coneDeficits(analysis, load("src_alone/D")).has_value());

  // The shared buffer is the worst bottleneck; the others rank by the square
  // root of their two sums against it.
  const BatchPriorityConfig priority{
      .bottleneck_scale = 2.0f,
      .bottleneck_exponent = 1.0f,
  };
  EXPECT_NEAR(
      analysis.bottleneckPriorityScore(5.0f, driver("shared/Z"), priority),
      5.0f * 3.0f,
      1e-3f);
  const float lone_ratio = std::sqrt(launchDeficit("src_alone/Q") * lone_end
                                     / (all_starts * all_ends));
  EXPECT_NEAR(
      analysis.bottleneckPriorityScore(5.0f, driver("src_alone/Q"), priority),
      5.0f * (1.0f + 2.0f * lone_ratio),
      1e-3f);
}

// The caps keep the first endpoints of the list and the worst startpoints.
TEST_F(TestResizerMtWideCone, BottleneckAnalysisCapsEndpointsAndStartpoints)
{
  BottleneckAnalysis analysis(sta_.get(), sta::MinMax::max());
  analysis.analyze(std::span(endpoints_).first(kWide),
                   kMargin,
                   /*max_endpoints=*/66,
                   /*max_startpoints=*/10);
  std::vector<float> starts;
  starts.reserve(kWide);
  for (int i = 0; i < kWide; ++i) {
    starts.push_back(launchDeficit("src" + std::to_string(i) + "/Q"));
  }
  std::ranges::sort(starts, std::greater<float>());
  float worst_starts = 0.0f;
  for (int i = 0; i < 10; ++i) {
    worst_starts += starts[i];
  }
  expectDeficits(analysis,
                 driver("shared/Z"),
                 worst_starts,
                 sumDeficits(std::span(endpoints_).first(66)));
  EXPECT_FALSE(
      ResizerTestPeer::coneDeficits(analysis, load("dst66/D")).has_value());
}

// Levelization skips a disabled preset/clear arc, so RN can sit above Q.  The
// cone skips that arc too: RN reaches only its own recovery check, not the
// endpoints behind Q.
TEST_F(TestResizerMtSequential, BottleneckAnalysisSkipsPresetClearArcs)
{
  prepareSequential("DFFR_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());
  block_->findInst("dq_seq")->findITerm("RN")->connect(
      block_->findNet("path_n3"));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  ASSERT_FALSE(sta_->presetClrArcsEnabled());

  sta::Graph* graph = sta_->graph();
  sta::Vertex* reset = graph->pinLoadVertex(db_network_->findPin("dq_seq/RN"));
  sta::Vertex* q = graph->pinDrvrVertex(db_network_->findPin("dq_seq/Q"));
  ASSERT_NE(reset, nullptr);
  ASSERT_NE(q, nullptr);
  ASSERT_GT(reset->level(), q->level());

  // A margin above every slack makes every endpoint violating.
  std::vector<BottleneckAnalysis::EndpointSlack> endpoints;
  for (sta::Vertex* endpoint : sta_->endpoints()) {
    endpoints.emplace_back(endpoint->pin(),
                           sta_->slack(endpoint, sta::MinMax::max()));
  }
  BottleneckAnalysis analysis(sta_.get(), sta::MinMax::max());
  analysis.analyze(endpoints, 1.0f, 1024, 1024);

  const std::optional<ResizerTestPeer::ConeDeficits> reset_deficits
      = ResizerTestPeer::coneDeficits(analysis, reset);
  const std::optional<ResizerTestPeer::ConeDeficits> q_deficits
      = ResizerTestPeer::coneDeficits(analysis, q);
  ASSERT_TRUE(reset_deficits.has_value());
  ASSERT_TRUE(q_deficits.has_value());
  EXPECT_GT(q_deficits->endpoint_deficit_sum, 0.0f);
  EXPECT_FLOAT_EQ(reset_deficits->endpoint_deficit_sum,
                  reset_deficits->slack_deficit);
}

// A capture-cell target repairs the setup check at its D pin, not the launch
// cone behind Q: repairVertex() resolves D so BottleneckAnalysis boosts it
// even when Q is outside the violating cone.
TEST_F(TestResizerMtSequential,
       BottleneckPriorityWeightsCaptureTargetByEndpointPin)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());

  sta::Pin* d_pin = db_network_->findPin("dq_seq/D");
  sta::Pin* q_pin = db_network_->findPin("dq_seq/Q");
  ASSERT_NE(d_pin, nullptr);
  ASSERT_NE(q_pin, nullptr);

  sta::Graph* graph = sta_->graph();
  sta::Vertex* d_vertex = graph->pinLoadVertex(d_pin);
  sta::Vertex* q_vertex = graph->pinDrvrVertex(q_pin);
  ASSERT_NE(d_vertex, nullptr);
  ASSERT_NE(q_vertex, nullptr);

  const float d_slack
      = sta::delayAsFloat(sta_->slack(d_vertex, sta::MinMax::max()));
  ASSERT_TRUE(std::isfinite(d_slack));
  const std::vector<BottleneckAnalysis::EndpointSlack> endpoints{
      {d_pin, d_slack},
  };
  BottleneckAnalysis analysis(sta_.get(), sta::MinMax::max());
  analysis.analyze(endpoints, d_slack + 10e-12f, 1024, 1024);

  Target capture_target;
  capture_target.views = kCaptureCellView;
  capture_target.endpoint_pin = d_pin;
  capture_target.driver_pin = q_pin;
  EXPECT_EQ(capture_target.vertex(resizer_), q_vertex);
  EXPECT_EQ(capture_target.repairVertex(resizer_), d_vertex);

  const BatchPriorityConfig priority{
      .bottleneck_scale = 2.0f,
      .bottleneck_exponent = 2.0f,
  };
  EXPECT_FLOAT_EQ(analysis.bottleneckPriorityScore(
                      1.0f, capture_target.vertex(resizer_), priority),
                  1.0f);
  EXPECT_GT(analysis.bottleneckPriorityScore(
                1.0f, capture_target.repairVertex(resizer_), priority),
            1.0f);
}

// -max_iterations ends the run in the WNS tail as well.
TEST_F(TestResizerMt, ParallelEvalMaxIterationsEndsTheTail)
{
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.max_iterations = 2;
  config.sequence = {MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  policy.start();
  ASSERT_FALSE(policy.converged());
  ASSERT_TRUE(ResizerTestPeer::tail(policy).start(0.0, 0.0f));

  ResizerTestPeer::batchIndex(policy) = config.max_iterations;
  ResizerTestPeer::applyStopRules(policy, 1);
  EXPECT_FALSE(ResizerTestPeer::tail(policy).active());
  EXPECT_TRUE(policy.converged());
}

TEST(TestParallelEvalRules, ParallelEvalWnsTailStopPrecedence)
{
  const ParallelEvalPolicyConfig config;
  WnsTail tail(config);
  ASSERT_TRUE(tail.start(100.0, 0.0f));
  const char* reason = nullptr;
  EXPECT_EQ(tail.nextStep(1, 100.0, reason), WnsTail::Step::kContinue);
  EXPECT_EQ(reason, nullptr);

  // The work budget alone ends the tail.
  EXPECT_EQ(tail.nextStep(1, 1000.0, reason), WnsTail::Step::kStop);
  EXPECT_STREQ(reason, "wns_tail_work_budget");

  // A stall masks the spent budget and first retries with speculation.
  ResizerTestPeer::batchesWithoutGain(tail) = config.wns_tail_stall;
  EXPECT_EQ(tail.nextStep(1, 1000.0, reason), WnsTail::Step::kSpeculate);
  EXPECT_STREQ(reason, "wns_tail_stalled");

  // No committed move masks the stall, so the stage widens instead.
  EXPECT_EQ(tail.nextStep(0, 1000.0, reason), WnsTail::Step::kWiden);
  EXPECT_STREQ(reason, "wns_tail_no_committed_moves");

  // After the speculative stage, a stall widens.
  ResizerTestPeer::greedyStalled(tail) = true;
  EXPECT_EQ(tail.nextStep(1, 100.0, reason), WnsTail::Step::kWiden);

  // The batch limit ends the tail whatever rule fired first.
  ResizerTestPeer::batches(tail) = config.wns_tail_max_batches;
  EXPECT_EQ(tail.nextStep(1, 100.0, reason), WnsTail::Step::kStop);
  EXPECT_STREQ(reason, "wns_tail_stalled");

  // At the widest stage, a stall ends the tail.
  ResizerTestPeer::batches(tail) = 0;
  ResizerTestPeer::endpoints(tail) = config.wns_tail_max_endpoints;
  EXPECT_EQ(tail.nextStep(1, 100.0, reason), WnsTail::Step::kStop);
}

// Work is the weighted sum of the five counts.
TEST(TestParallelEvalRules, ParallelEvalWorkMeterWeighsEveryCount)
{
  const ParallelEvalPolicyConfig config{
      .priority = {},
      .work_sta_per_vertex = 0.5f,
      .work_per_pending_net = 2.0f,
      .work_per_estimate = 3.0f,
      .work_per_plan = 5.0f,
      .work_per_endpoint = 7.0f,
  };
  WorkMeter meter;
  meter.reset(/*graph_vertices=*/8);
  EXPECT_DOUBLE_EQ(meter.seconds(config), 0.0);
  meter.addTimingUpdate(/*pending_nets=*/3);
  meter.addTimingUpdate(/*pending_nets=*/4);
  meter.addEstimates(5);
  meter.addPlanRequest();
  meter.addPlanRequest();
  meter.addEndpoints(6);
  EXPECT_DOUBLE_EQ(meter.seconds(config),
                   0.5 * 8 * 2 + 2 * (3 + 4) + 3 * 5 + 5 * 2 + 7 * 6);
}

// Without WNS gains, a batch is progress when TNS moves by its share of the
// initial TNS.
TEST(TestParallelEvalRules, ParallelEvalStallProgressFollowsTheInitialTns)
{
  const ParallelEvalPolicyConfig config{.priority = {}, .stall_max_batches = 2};
  const float initial_tns = -10e-9f;
  const float step = 10e-9f * config.progress_tns_pct / 100.0f;
  StallMonitor stall(config);
  const auto stalls_after_two_gains = [&](const float gain) {
    stall.reset(initial_tns, 500e-12f);
    stall.beginBatch(config.min_batch_cap, 10);
    for (int save = 0; save < 2; ++save) {
      EXPECT_EQ(stall.stall(), StallMonitor::Stall::kNone);
      stall.onSaved(-5e-9f, -1e-10f, -1e-10f, -5e-9f + gain, 0.0);
    }
    return stall.stall() == StallMonitor::Stall::kBatches;
  };
  EXPECT_TRUE(stalls_after_two_gains(0.7f * step));
  EXPECT_FALSE(stalls_after_two_gains(1.4f * step));
}

// Moves without progress add up over missed and saved batches.
TEST(TestParallelEvalRules, ParallelEvalStallCountsTheMovesOfEveryBatch)
{
  const ParallelEvalPolicyConfig config{
      .min_batch_cap = 10,
      .priority = {},
      .stall_batches = 2,
  };
  StallMonitor stall(config);
  stall.reset(-1e-9f, 500e-12f);
  stall.beginBatch(/*batch_cap=*/5, 10);
  ASSERT_EQ(stall.moveBudget(), 20);
  stall.endBatch(12);
  stall.onMissed();
  EXPECT_EQ(stall.stall(), StallMonitor::Stall::kNone);
  stall.endBatch(8);
  stall.onSaved(-1e-9f, -1e-10f, -1e-10f, -1e-9f, 0.0);
  EXPECT_EQ(stall.stall(), StallMonitor::Stall::kMoves);

  // A saved batch with progress clears both counts.
  stall.endBatch(8);
  stall.onSaved(-1e-9f, -1e-10f, 0.0f, -1e-9f, 0.0);
  EXPECT_EQ(stall.stall(), StallMonitor::Stall::kNone);
}

// The cone weight ranks the targets for the first stalled batches only.
TEST(TestParallelEvalRules, ParallelEvalConeWeightLastsForItsBatches)
{
  ParallelEvalPolicyConfig config;
  config.priority.bottleneck_max_wns_stall_batches = 3;
  StallMonitor stall(config);
  stall.reset(-1e-9f, 500e-12f);
  EXPECT_FALSE(stall.weightsPriority());
  for (int save = 1; save <= 4; ++save) {
    stall.onSaved(-1e-9f, -1e-10f, -1e-10f, -1e-9f, 0.0);
    EXPECT_EQ(stall.weightsPriority(), save <= 3) << save;
  }
}

// With WNS and TNS flat, the window keeps the batches going while they are
// cheap or while the failing endpoint count falls fast enough.
TEST(TestParallelEvalRules, ParallelEvalStallWindowWeighsWorkAndEndpoints)
{
  const ParallelEvalPolicyConfig config{
      .priority = {},
      .stall_window = 3,
      .stall_failing_endpoint_pct = 10.0f,
      .stall_window_min_work = 30.0f,
  };
  // Four saves; the window compares the last three.
  const auto stalls = [&](const std::vector<int>& failing_endpoints,
                          const double work_per_save) {
    StallMonitor stall(config);
    stall.reset(-1e-9f, 500e-12f);
    double work = 1000.0;
    for (const int failing : failing_endpoints) {
      EXPECT_FALSE(stall.windowStalled());
      stall.beginBatch(config.min_batch_cap, failing);
      stall.onSaved(-1e-9f, -1e-10f, -1e-10f, -1e-9f, work);
      work += work_per_save;
    }
    return stall.windowStalled();
  };
  // Two intervals of 14 and 16 around the minimum of 30.
  EXPECT_FALSE(stalls({100, 100, 100, 100}, 14.0));
  EXPECT_TRUE(stalls({100, 100, 100, 100}, 16.0));
  // An average drop of 10 and of 7 per save against 10% of the last count.
  EXPECT_FALSE(stalls({100, 100, 90, 80}, 100.0));
  EXPECT_TRUE(stalls({100, 100, 90, 86}, 100.0));
}

// The tail starts once, unless it is off, and its work budget is a share of
// the batch stage's work above a floor.
TEST(TestParallelEvalRules, ParallelEvalTailStartsOnceWithItsBudget)
{
  const ParallelEvalPolicyConfig off{.priority = {}, .wns_tail_endpoints = 0};
  WnsTail no_tail(off);
  EXPECT_FALSE(no_tail.start(100.0, 500e-12f));
  EXPECT_FALSE(no_tail.active());

  const ParallelEvalPolicyConfig config{
      .priority = {},
      .wns_tail_work_pct = 50.0f,
      .wns_tail_min_work = 60.0f,
  };
  WnsTail tail(config);
  ASSERT_TRUE(tail.start(400.0, 500e-12f));
  EXPECT_TRUE(tail.active());
  EXPECT_DOUBLE_EQ(tail.workBudget(), 200.0);
  EXPECT_FALSE(tail.start(400.0, 500e-12f));

  // The budget counts from the start of the tail and may be used up.
  const char* reason = nullptr;
  EXPECT_EQ(tail.nextStep(1, 600.0, reason), WnsTail::Step::kContinue);
  EXPECT_EQ(tail.nextStep(1, 601.0, reason), WnsTail::Step::kStop);

  WnsTail floored(config);
  ASSERT_TRUE(floored.start(10.0, 500e-12f));
  EXPECT_DOUBLE_EQ(floored.workBudget(), 60.0);
}

// Saves double the tail batch up to its cap, a miss drops it to one move and
// widening raises the endpoints and the cap.
TEST(TestParallelEvalRules, ParallelEvalTailBatchCapFollowsTheSaves)
{
  const ParallelEvalPolicyConfig config{
      .priority = {},
      .wns_tail_endpoints = 8,
      .wns_tail_batch = 4,
      .wns_tail_grow = 3,
      .wns_tail_max_endpoints = 30,
  };
  WnsTail tail(config);
  ASSERT_TRUE(tail.start(0.0, 500e-12f));
  EXPECT_EQ(tail.batchCap(), 1);
  const auto cap_after_saves = [&tail](const int saves) {
    for (int save = 0; save < saves; ++save) {
      tail.afterBatch(-1e-10f, -1e-10f, true);
    }
    return tail.batchCap();
  };
  EXPECT_EQ(cap_after_saves(1), 2);
  EXPECT_EQ(cap_after_saves(1), 4);
  EXPECT_EQ(cap_after_saves(1), 4);
  tail.afterBatch(-1e-10f, -1e-10f, false);
  EXPECT_EQ(tail.batchCap(), 1);
  EXPECT_EQ(tail.batches(), 4);

  tail.widen();
  EXPECT_EQ(tail.endpoints(), 24);
  EXPECT_EQ(cap_after_saves(5), 12);
  tail.widen();
  EXPECT_EQ(tail.endpoints(), 30);
}

// Speculation needs a stalled greedy stage, keeps a limited number of missed
// batches and is judged only when it ends.
TEST(TestParallelEvalRules, ParallelEvalTailLimitsSpeculation)
{
  const ParallelEvalPolicyConfig config{
      .priority = {},
      .wns_tail_speculate = 2,
  };
  WnsTail tail(config);
  ASSERT_TRUE(tail.start(0.0, 500e-12f));
  EXPECT_FALSE(tail.maySpeculate());
  tail.beginSpeculativeStage();
  EXPECT_TRUE(tail.maySpeculate());
  tail.keepSpeculative({{.inst = nullptr, .name = "a", .extra_victims = {}}});
  EXPECT_TRUE(tail.speculating());
  EXPECT_TRUE(tail.maySpeculate());
  tail.afterBatch(-1e-10f, -1e-10f, false);
  EXPECT_EQ(ResizerTestPeer::batchesWithoutGain(tail), 0);
  tail.keepSpeculative({{.inst = nullptr, .name = "b", .extra_victims = {}}});
  EXPECT_FALSE(tail.maySpeculate());

  const std::vector<InstanceRecord> kept = tail.endSpeculation();
  ASSERT_EQ(kept.size(), 2);
  EXPECT_EQ(kept[0].name, "a");
  EXPECT_EQ(kept[1].name, "b");
  EXPECT_FALSE(tail.speculating());
  EXPECT_TRUE(tail.endSpeculation().empty());
  tail.afterBatch(-1e-10f, -1e-10f, false);
  EXPECT_EQ(ResizerTestPeer::batchesWithoutGain(tail), 1);
}

// A tabu set at batch 2 for 3 batches ends at batch 5.
TEST_F(TestResizerMt, ParallelEvalTabuEndsAfterItsBatches)
{
  const ParallelEvalPolicyConfig config{.priority = {}, .miss_tabu_batches = 3};
  MissTabu tabu(config);
  tabu.reset(db_network_);
  sta::Instance* inst = db_network_->findInstance("target");
  tabu.addTabu(inst, /*now=*/2);
  tabu.expire(4);
  EXPECT_TRUE(tabu.isTabu(inst));
  EXPECT_FALSE(tabu.isExcluded(inst));
  tabu.expire(5);
  EXPECT_FALSE(tabu.isTabu(inst));
}

TEST(TestParallelEvalRules, ParallelEvalAdaptiveBatchSize)
{
  // The configured cap is the floor, the failing endpoint count grows the
  // batch and the adaptive maximum bounds it.
  const size_t max_failing_endpoints = std::numeric_limits<size_t>::max();
  EXPECT_EQ(SetupParallelEvalPolicy::adaptiveBatchSize(0, 64, 512), 64);
  EXPECT_EQ(SetupParallelEvalPolicy::adaptiveBatchSize(64, 64, 512), 64);
  EXPECT_EQ(SetupParallelEvalPolicy::adaptiveBatchSize(65, 64, 512), 65);
  EXPECT_EQ(SetupParallelEvalPolicy::adaptiveBatchSize(457, 64, 512), 457);
  EXPECT_EQ(SetupParallelEvalPolicy::adaptiveBatchSize(1826, 64, 512), 512);
  EXPECT_EQ(SetupParallelEvalPolicy::adaptiveBatchSize(
                max_failing_endpoints, 64, 512),
            512);
}

TEST(TestBatchSelector, BatchSelectorDefersForwardDependency)
{
  sta::Instance* inst1 = reinterpret_cast<sta::Instance*>(0x201);
  sta::Instance* inst2 = reinterpret_cast<sta::Instance*>(0x202);
  sta::Instance* inst3 = reinterpret_cast<sta::Instance*>(0x203);
  sta::Net* net1 = reinterpret_cast<sta::Net*>(0x301);
  sta::Net* net2 = reinterpret_cast<sta::Net*>(0x302);
  sta::Net* net3 = reinterpret_cast<sta::Net*>(0x303);

  // impact1 reads net1, which impact0 writes, so it waits.  impact2 reads
  // net3, which impact3 writes, but the check is one way, so impact3 still
  // joins the batch after impact2.
  MoveImpact impact0;
  impact0.complete = true;
  impact0.write_instances = {inst1};
  impact0.timing_effect_nets = {net1};
  MoveImpact impact1;
  impact1.complete = true;
  impact1.write_instances = {inst2};
  impact1.timing_dependency_nets = {net1};
  MoveImpact impact2;
  impact2.complete = true;
  impact2.write_instances = {inst2};
  impact2.timing_effect_nets = {net2};
  impact2.timing_dependency_nets = {net3};
  MoveImpact impact3;
  impact3.complete = true;
  impact3.write_instances = {inst3};
  impact3.timing_effect_nets = {net3};

  std::vector<BatchCandidate> candidates;
  candidates.reserve(4);
  candidates.push_back({
      .evaluation_index = 0,
      .local_score = 10.0f,
      .priority_score = 10.0f,
      .impact = std::move(impact0),
  });
  candidates.push_back({
      .evaluation_index = 1,
      .local_score = 9.0f,
      .priority_score = 9.0f,
      .impact = std::move(impact1),
  });
  candidates.push_back({
      .evaluation_index = 2,
      .local_score = 8.0f,
      .priority_score = 8.0f,
      .impact = std::move(impact2),
  });
  candidates.push_back({
      .evaluation_index = 3,
      .local_score = 7.0f,
      .priority_score = 7.0f,
      .impact = std::move(impact3),
  });

  const BatchSelector selector({});
  const BatchSelection selection = selector.select(candidates, 64, false);
  EXPECT_EQ(selection.evaluation_indices, (std::vector<size_t>{0, 2, 3}));
  EXPECT_EQ(selection.stats.deferred[static_cast<size_t>(
                BatchConflictReason::kForwardDependency)],
            1);
}

TEST(TestBatchSelector, BatchSelectorAlwaysRejectsHardConflicts)
{
  sta::Net* net = reinterpret_cast<sta::Net*>(0x401);
  MoveImpact impact;
  impact.complete = true;
  impact.write_nets = {net};
  std::vector<BatchCandidate> candidates{
      {
          .evaluation_index = 0,
          .local_score = 2.0f,
          .priority_score = 2.0f,
          .impact = impact,
      },
      {
          .evaluation_index = 1,
          .local_score = 1.0f,
          .priority_score = 1.0f,
          .impact = impact,
      },
  };

  BatchSelector selector({});
  const BatchSelection selection = selector.select(candidates, 64, false);

  EXPECT_EQ(selection.evaluation_indices, (std::vector<size_t>{0}));
  EXPECT_EQ(selection.stats
                .deferred[static_cast<size_t>(BatchConflictReason::kWriteNet)],
            1);
  const BatchSelection limited = selector.select(candidates, 2, false);
  EXPECT_EQ(limited.evaluation_indices, selection.evaluation_indices);
  EXPECT_EQ(limited.stats.deferred, selection.stats.deferred);
}

TEST(TestBatchSelector, BatchSelectorRejectsSameDriverInstance)
{
  sta::Instance* driver = reinterpret_cast<sta::Instance*>(0x451);
  sta::Net* net1 = reinterpret_cast<sta::Net*>(0x452);
  sta::Net* net2 = reinterpret_cast<sta::Net*>(0x453);
  MoveImpact impact1;
  impact1.complete = true;
  impact1.write_instances = {driver};
  impact1.write_nets = {net1};
  MoveImpact impact2;
  impact2.complete = true;
  impact2.write_instances = {driver};
  impact2.write_nets = {net2};
  std::vector<BatchCandidate> candidates{
      {
          .evaluation_index = 0,
          .local_score = 2.0f,
          .priority_score = 2.0f,
          .impact = impact1,
      },
      {
          .evaluation_index = 1,
          .local_score = 1.0f,
          .priority_score = 1.0f,
          .impact = impact2,
      },
  };

  BatchSelector selector({});
  const BatchSelection selection = selector.select(candidates, 64, false);

  EXPECT_EQ(selection.evaluation_indices, (std::vector<size_t>{0}));
  EXPECT_EQ(
      selection.stats
          .deferred[static_cast<size_t>(BatchConflictReason::kWriteInstance)],
      1);
}

TEST(TestBatchSelector, BatchSelectorSupportsBatchCap)
{
  MoveImpact impact;
  impact.complete = true;
  std::vector<BatchCandidate> candidates{
      {
          .evaluation_index = 0,
          .local_score = 3.0f,
          .priority_score = 3.0f,
          .impact = impact,
      },
      {
          .evaluation_index = 1,
          .local_score = 2.0f,
          .priority_score = 2.0f,
          .impact = impact,
      },
      {
          .evaluation_index = 2,
          .local_score = 1.0f,
          .priority_score = 1.0f,
          .impact = impact,
      },
  };

  BatchSelector selector({});
  const BatchSelection selection = selector.select(candidates, 2, false);

  EXPECT_EQ(selection.evaluation_indices, (std::vector<size_t>{0, 1}));
  EXPECT_EQ(selection.stats.batch_limited, 1);
  EXPECT_EQ(selector.select(candidates, 1, false).evaluation_indices.size(),
            1u);
  EXPECT_EQ(selector.select(candidates, 1, false).stats.batch_limited, 2);
  EXPECT_EQ(selector.select(candidates, 3, false).evaluation_indices,
            (std::vector<size_t>{0, 1, 2}));
}

TEST(TestBatchSelector, BatchSelectorScoresCaptureCellsWithPathDrivers)
{
  // Four capture-cell moves outscore four path-driver moves and compete
  // directly by priority score.  The worst endpoint is a capture cell's.
  std::vector<BatchCandidate> candidates;
  candidates.reserve(8);
  for (size_t index = 0; index < 8; ++index) {
    MoveImpact impact;
    impact.complete = true;
    const bool capture_cell = index < 4;
    const float score
        = (capture_cell ? 100.0f : 50.0f) - static_cast<float>(index % 4);
    candidates.push_back({
        .evaluation_index = index,
        .local_score = score,
        .priority_score = score,
        .endpoint_slack = index == 3 ? -10e-9f : -1e-9f,
        .is_capture_cell = capture_cell,
        .impact = std::move(impact),
    });
  }

  BatchSelector selector({.wns_reserve_pct = 25});
  const BatchSelection top_four = selector.select(candidates, 4, false);
  EXPECT_EQ(top_four.evaluation_indices, (std::vector<size_t>{0, 1, 2, 3}));
  EXPECT_EQ(top_four.stats.capture_cells, 4);

  // Remaining slots go to path-driver moves by score.
  const BatchSelection roomy = selector.select(candidates, 6, false);
  EXPECT_EQ(roomy.evaluation_indices, (std::vector<size_t>{0, 1, 2, 3, 4, 5}));
  EXPECT_EQ(roomy.stats.capture_cells, 4);

  // The worst-endpoint reserve still takes the worst endpoint first.
  const BatchSelection reserved = selector.select(candidates, 4, true);
  EXPECT_EQ(reserved.stats.wns_reserved, 1);
  EXPECT_EQ(reserved.stats.capture_cells, 4);
  EXPECT_EQ(reserved.evaluation_indices, (std::vector<size_t>{0, 1, 2, 3}));

  // The score floor still comes from the best path-driver move: a floor at 60%
  // of the best capture-cell score would cut every path-driver move after the
  // first.
  BatchSelector floored({.score_floor_start = 1, .min_score_ratio = 0.6f});
  const BatchSelection all = floored.select(candidates, 8, false);
  EXPECT_EQ(all.evaluation_indices.size(), 8u);
  EXPECT_EQ(all.stats.score_limited, 0);
}

TEST(TestBatchSelector, BatchSelectorReservesSlotsForTheWorstPath)
{
  // Twenty candidates: the score order is the reverse of the criticality
  // order, so a cap of four never reaches the worst endpoints on its own.
  std::vector<BatchCandidate> candidates;
  candidates.reserve(20);
  for (size_t index = 0; index < 20; ++index) {
    MoveImpact impact;
    impact.complete = true;
    candidates.push_back({
        .evaluation_index = index,
        .local_score = 100.0f - static_cast<float>(index),
        .priority_score = 100.0f - static_cast<float>(index),
        .endpoint_slack = -1e-9f * (1.0f + index),
        .impact = std::move(impact),
    });
  }

  BatchSelector selector({.wns_reserve_pct = 25});

  // Off unless the policy asks for it.
  const BatchSelection plain = selector.select(candidates, 4, false);
  EXPECT_EQ(plain.evaluation_indices, (std::vector<size_t>{0, 1, 2, 3}));
  EXPECT_EQ(plain.stats.wns_reserved, 0);

  // One slot of four goes to the worst endpoint, and the batch still commits
  // in score order.
  const BatchSelection reserved = selector.select(candidates, 4, true);
  EXPECT_EQ(reserved.stats.wns_reserved, 1);
  EXPECT_EQ(reserved.evaluation_indices, (std::vector<size_t>{0, 1, 2, 19}));

  // A batch that holds every candidate has nothing to reserve against.
  const BatchSelection roomy = selector.select(candidates, 20, true);
  EXPECT_EQ(roomy.stats.wns_reserved, 0);
  EXPECT_EQ(roomy.evaluation_indices.size(), 20u);

  // Endpoints that already meet their constraint are never reserved.
  for (BatchCandidate& candidate : candidates) {
    candidate.endpoint_slack = 1e-12f;
  }

  EXPECT_EQ(selector.select(candidates, 4, true).stats.wns_reserved, 0);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyReservesInsideTheSetupMargin)
{
  // start() hands -setup_margin to the batch selector, so a stalled WNS
  // reserves a slot for an endpoint that meets timing by less than the
  // margin.
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  resizer_.runRepairSetupPreamble();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 20e-12;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  // Twenty candidates whose score order is the reverse of their criticality;
  // every endpoint meets timing, but by less than the margin.
  std::vector<BatchCandidate> candidates;
  candidates.reserve(20);
  for (size_t index = 0; index < 20; ++index) {
    MoveImpact impact;
    impact.complete = true;
    candidates.push_back({
        .evaluation_index = index,
        .local_score = 100.0f - static_cast<float>(index),
        .priority_score = 100.0f - static_cast<float>(index),
        .endpoint_slack = 10e-12f - 0.1e-12f * static_cast<float>(index),
        .impact = std::move(impact),
    });
  }

  // selectBatch() turns the reserve on when WNS stalls: the worst endpoint
  // takes one of four slots.
  const BatchSelection selection
      = ResizerTestPeer::batchSelector(policy).select(candidates, 4, true);
  EXPECT_EQ(selection.stats.wns_reserved, 1);
  EXPECT_EQ(selection.evaluation_indices, (std::vector<size_t>{0, 1, 2, 19}));
}

TEST(TestBatchSelector, BatchSelectorStopsAtScoreTail)
{
  std::vector<BatchCandidate> candidates;
  candidates.reserve(20);
  for (size_t index = 0; index < 20; ++index) {
    MoveImpact impact;
    impact.complete = true;
    const float score = index < 16 ? 100.0f - static_cast<float>(index) : 10.0f;
    candidates.push_back({
        .evaluation_index = index,
        .local_score = score,
        .priority_score = score,
        .impact = std::move(impact),
    });
  }

  BatchSelector selector({.score_floor_start = 16, .min_score_ratio = 0.25f});
  const BatchSelection selection = selector.select(candidates, 64, false);

  EXPECT_EQ(selection.evaluation_indices.size(), 16);
  EXPECT_EQ(selection.stats.score_limited, 4);
  for (size_t index = 8; index < candidates.size(); ++index) {
    candidates[index].local_score = 10.0f;
    candidates[index].priority_score = 10.0f;
  }

  const BatchSelection limited = selector.select(candidates, 12, false);
  EXPECT_EQ(limited.evaluation_indices.size(), 12u);
  EXPECT_EQ(limited.stats.score_limited, 0);
  EXPECT_EQ(limited.stats.batch_limited, 8);
  EXPECT_EQ(selector.select(candidates, 64, false).evaluation_indices.size(),
            16u);
}

TEST(TestBatchSelector, BatchSelectorRanksByPriorityAndKeepsLocalScoreTail)
{
  MoveImpact impact;
  impact.complete = true;
  const std::vector<BatchCandidate> candidates{
      {
          .evaluation_index = 0,
          .local_score = 100.0f,
          .priority_score = 100.0f,
          .impact = impact,
      },
      {
          .evaluation_index = 1,
          .local_score = 90.0f,
          .priority_score = 200.0f,
          .impact = impact,
      },
      {
          .evaluation_index = 2,
          .local_score = 10.0f,
          .priority_score = 190.0f,
          .impact = impact,
      },
      {
          .evaluation_index = 3,
          .local_score = 80.0f,
          .priority_score = 180.0f,
          .impact = impact,
      },
  };

  const BatchSelector selector(
      {.score_floor_start = 1, .min_score_ratio = 0.25f});
  const BatchSelection selection = selector.select(candidates, 4, false);

  EXPECT_EQ(selection.evaluation_indices, (std::vector<size_t>{1, 3, 0}));
  EXPECT_EQ(selection.stats.score_limited, 1);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyEvaluationEndpointLimit)
{
  EXPECT_EQ(SetupParallelEvalPolicy::evaluationEndpointLimit(64, 4, 256), 256u);
  EXPECT_EQ(SetupParallelEvalPolicy::evaluationEndpointLimit(64, 2, 256), 256u);
  EXPECT_EQ(SetupParallelEvalPolicy::evaluationEndpointLimit(8, 4, 0), 32u);
  EXPECT_EQ(SetupParallelEvalPolicy::evaluationEndpointLimit(512, 2, 256),
            1024u);
}

namespace {

class PendingNetProbeCandidate : public MoveCandidate
{
 public:
  PendingNetProbeCandidate(Resizer& resizer,
                           const Target& target,
                           size_t* out,
                           const odb::dbInst* watch_inst = nullptr,
                           odb::dbMaster** master_out = nullptr)
      : MoveCandidate(resizer, target),
        out_(out),
        watch_inst_(watch_inst),
        master_out_(master_out)
  {
  }

  MoveResult apply() override
  {
    *out_ = resizer_.estimateParasitics()->pendingNetCount();
    if (watch_inst_ != nullptr && master_out_ != nullptr) {
      *master_out_ = watch_inst_->getMaster();
    }
    return rejectedMove();
  }

  MoveType type() const override { return MoveType::kBuffer; }

 private:
  size_t* out_;
  const odb::dbInst* watch_inst_;
  odb::dbMaster** master_out_;
};

}  // namespace

TEST_F(TestResizerMtSequential,
       CommitBatchDefersFlipFlopLimitsAndRevertsLaterSharedFaninViolator)
{
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());

  odb::dbInst* ff2
      = odb::dbInst::create(block_, db_->findMaster("DFF_X1"), "dq_seq2");
  odb::dbNet* q2_net = odb::dbNet::create(block_, "dq_q2");
  ff2->findITerm("D")->connect(block_->findNet("n1"));
  ff2->findITerm("CK")->connect(block_->findNet("dq_clock"));
  ff2->findITerm("Q")->connect(q2_net);
  ff2->setLocation(20000, 1000);
  ff2->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  // Use a distinct cell from BUF_X1 for the clock driver because the timer
  // reads pin capacitance limits from the cell rather than the instance pin.
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(buf_x2, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(
      db_network_->findInstance("dq_clock_driver"), buf_x2, false));
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  ASSERT_TRUE(ep_.haveEstimatedParasitics());
  sta_->updateTiming(true);

  sta::LibertyCell* base_cell = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* low_vt = db_network_->findLibertyCell("DFF_X1_L");
  ASSERT_NE(base_cell, nullptr);
  ASSERT_NE(low_vt, nullptr);
  copyFlipFlopChecks(base_cell, low_vt);
  ASSERT_FALSE(HasFatalFailure());

  // Raise CK pin capacitance by 5 fF so one swap fits and two overload
  // dq_clock_driver.
  // Keep D pin capacitance unchanged so an existing violation on n1 is ignored.
  constexpr float kClkDelta = 5.0e-15f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    for (const sta::MinMax* mm : sta::MinMax::range()) {
      const float base_ck
          = base_cell->findLibertyPort("CK")->capacitance(rf, mm);
      low_vt->findLibertyPort("CK")->setCapacitance(
          rf, mm, base_ck + kClkDelta);
      const float base_d = base_cell->findLibertyPort("D")->capacitance(rf, mm);
      low_vt->findLibertyPort("D")->setCapacitance(rf, mm, base_d);
    }
  }

  sta::Pin* clk_drvr = db_network_->findPin("dq_clock_driver/Z");
  sta::Pin* n1_drvr
      = db_network_->dbToSta(block_->findNet("n1")->getFirstOutput());
  ASSERT_NE(clk_drvr, nullptr);
  ASSERT_NE(n1_drvr, nullptr);
  sta::Cell* clk_cell = db_network_->cell(db_network_->instance(clk_drvr));
  sta::Cell* n1_cell = db_network_->cell(db_network_->instance(n1_drvr));
  ASSERT_NE(clk_cell, n1_cell);
  const sta::Scene* scene = sta_->scenes().front();
  const float base_clk_cap
      = sta_->graphDelayCalc()->loadCap(clk_drvr, scene, sta::MinMax::max());
  const float base_n1_cap
      = sta_->graphDelayCalc()->loadCap(n1_drvr, scene, sta::MinMax::max());
  sta_->setCapacitanceLimit(clk_cell,
                            sta::MinMax::max(),
                            base_clk_cap + 1.5f * kClkDelta,
                            sta_->cmdMode()->sdc());
  sta_->setCapacitanceLimit(
      n1_cell, sta::MinMax::max(), base_n1_cap * 0.5f, sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  ASSERT_FALSE(resizer_.skipsFaninMaxCap(db_network_->findPin("dq_seq/CK"),
                                         sta_->cmdMode()));
  ASSERT_NEAR(resizer_.maxCapIncrease(clk_drvr), 1.5f * kClkDelta, 1.0e-17f);
  ASSERT_EQ(resizer_.maxCapIncrease(n1_drvr), 0.0f);

  std::optional<Target> t1 = makeCaptureCellTarget("dq_seq/D");
  std::optional<Target> t2 = makeCaptureCellTarget("dq_seq2/D");
  ASSERT_TRUE(t1.has_value());
  ASSERT_TRUE(t2.has_value());
  t1->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t1, SideSlackRules{});
  t2->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t2, SideSlackRules{});
  ASSERT_NE(t1->sequential_timing_estimator, nullptr);
  ASSERT_NE(t2->sequential_timing_estimator, nullptr);

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kVtSwap};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  // Non-incremental mode checks limits eagerly because deferral requires
  // incremental parasitics.
  size_t probe_mid = 0;
  size_t probe_end = 0;
  odb::dbMaster* ff2_mid_master = nullptr;
  auto build_batch = [&] {
    std::vector<TargetEvaluation> evals(4);
    evals[0].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
        resizer_, *t1, db_network_->findInstance("dq_seq"), low_vt, 1.0f));
    evals[1].candidates.push_back(
        std::make_unique<PendingNetProbeCandidate>(resizer_, *t1, &probe_mid));
    evals[2].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
        resizer_, *t2, db_network_->findInstance("dq_seq2"), low_vt, 1.0f));
    evals[3].candidates.push_back(std::make_unique<PendingNetProbeCandidate>(
        resizer_, *t2, &probe_end, ff2, &ff2_mid_master));
    BatchSelection sel;
    for (size_t i = 0; i < evals.size(); ++i) {
      evals[i].best_candidate = evals[i].candidates.front().get();
      sel.evaluation_indices.push_back(i);
    }
    return std::pair{std::move(evals), std::move(sel)};
  };

  {
    ff2_mid_master = nullptr;
    auto [evals, sel] = build_batch();
    ResizerTestPeer::openBatchJournal(policy);
    ASSERT_EQ(ResizerTestPeer::commitBatch(policy, evals, sel), 1);
    EXPECT_EQ(ff2_mid_master, db_->findMaster("DFF_X1"));
    EXPECT_EQ(block_->findInst("dq_seq")->getMaster(),
              db_->findMaster("DFF_X1_L"));
    EXPECT_EQ(block_->findInst("dq_seq2")->getMaster(),
              db_->findMaster("DFF_X1"));
    ResizerTestPeer::undoBatch(policy);
    ASSERT_EQ(block_->findInst("dq_seq")->getMaster(),
              db_->findMaster("DFF_X1"));
  }

  // Incremental mode defers ff2 so dq_clock stays pending until the batch
  // flush, which then reverts only the later swap (dq_seq2).
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.updateParasitics();
  {
    probe_mid = 0;
    probe_end = 0;
    ff2_mid_master = nullptr;
    auto [evals, sel] = build_batch();
    ResizerTestPeer::openBatchJournal(policy);
    ASSERT_EQ(ResizerTestPeer::commitBatch(policy, evals, sel), 1);
    EXPECT_EQ(ff2_mid_master, db_->findMaster("DFF_X1_L"));
    EXPECT_GT(probe_mid, 0u);
    EXPECT_GT(probe_end, probe_mid);
    EXPECT_EQ(ep_.pendingNetCount(), 0u);
    EXPECT_EQ(block_->findInst("dq_seq")->getMaster(),
              db_->findMaster("DFF_X1_L"));
    EXPECT_EQ(block_->findInst("dq_seq2")->getMaster(),
              db_->findMaster("DFF_X1"));
    EXPECT_EQ(ResizerTestPeer::batchInstances(policy),
              std::vector<sta::Instance*>{db_network_->findInstance("dq_seq")});
    ResizerTestPeer::undoBatch(policy);
    ASSERT_EQ(block_->findInst("dq_seq")->getMaster(),
              db_->findMaster("DFF_X1"));
  }

  // Without an open journal, incremental mode checks eagerly because deferral
  // needs a journal for reverts.
  ep_.updateParasitics();
  {
    probe_mid = 0;
    probe_end = 0;
    ff2_mid_master = nullptr;
    auto [evals, sel] = build_batch();
    ASSERT_EQ(ResizerTestPeer::commitBatch(policy, evals, sel), 1);
    EXPECT_EQ(ff2_mid_master, db_->findMaster("DFF_X1"));
    EXPECT_GT(probe_mid, 0u);
    EXPECT_LE(probe_end, probe_mid);
    EXPECT_EQ(block_->findInst("dq_seq")->getMaster(),
              db_->findMaster("DFF_X1_L"));
    EXPECT_EQ(block_->findInst("dq_seq2")->getMaster(),
              db_->findMaster("DFF_X1"));
    ep_.updateParasitics();
  }
  ep_.setIncrementalParasiticsEnabled(false);
}

TEST_F(TestResizerMtSequential,
       CommitBatchRevertsSingleDeferredOutputLimitViolator)
{
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());

  sta::LibertyCell* base_cell = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* low_vt = db_network_->findLibertyCell("DFF_X1_L");
  ASSERT_NE(base_cell, nullptr);
  ASSERT_NE(low_vt, nullptr);
  copyFlipFlopChecks(base_cell, low_vt);
  ASSERT_FALSE(HasFatalFailure());

  sta::Pin* q_pin = db_network_->findPin("dq_seq/Q");
  const sta::Scene* scene = sta_->scenes().front();
  const float q_load
      = sta_->graphDelayCalc()->loadCap(q_pin, scene, sta::MinMax::max());
  base_cell->findLibertyPort("Q")->setCapacitanceLimit(q_load * 2.0f,
                                                       sta::MinMax::max());
  low_vt->findLibertyPort("Q")->setCapacitanceLimit(q_load * 0.5f,
                                                    sta::MinMax::max());
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  ASSERT_TRUE(ep_.haveEstimatedParasitics());
  sta_->updateTiming(true);

  std::optional<Target> t1 = makeCaptureCellTarget("dq_seq/D");
  ASSERT_TRUE(t1.has_value());
  t1->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t1, SideSlackRules{});
  ASSERT_NE(t1->sequential_timing_estimator, nullptr);

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kVtSwap};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  ep_.setIncrementalParasiticsEnabled(true);
  std::vector<TargetEvaluation> evals(1);
  evals[0].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
      resizer_, *t1, db_network_->findInstance("dq_seq"), low_vt, 1.0f));
  evals[0].best_candidate = evals[0].candidates.front().get();
  BatchSelection sel;
  sel.evaluation_indices = {0};

  ResizerTestPeer::openBatchJournal(policy);
  EXPECT_EQ(ResizerTestPeer::commitBatch(policy, evals, sel), 0);
  EXPECT_EQ(ep_.pendingNetCount(), 0u);
  EXPECT_EQ(block_->findInst("dq_seq")->getMaster(), db_->findMaster("DFF_X1"));
  EXPECT_TRUE(ResizerTestPeer::batchInstances(policy).empty());
  ep_.setIncrementalParasiticsEnabled(false);
}

TEST_F(TestResizerMtSequential,
       CommitBatchBatchesDisjointDeferredViolatorsInOnePass)
{
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());

  // Disjoint nets place this flip-flop in a separate component so both
  // deferred swaps can revert in one pass.
  odb::dbNet* clk2_in = odb::dbNet::create(block_, "disj_clk_in");
  odb::dbBTerm::create(clk2_in, "disj_clk_in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* clk2_net = odb::dbNet::create(block_, "disj_clk");
  odb::dbInst* clk2_drv
      = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "disj_clk_drv");
  clk2_drv->findITerm("A")->connect(clk2_in);
  clk2_drv->findITerm("Z")->connect(clk2_net);
  clk2_drv->setLocation(30000, 1000);
  clk2_drv->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbNet* d2_in = odb::dbNet::create(block_, "disj_d_in");
  odb::dbBTerm::create(d2_in, "disj_d_in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* d2_net = odb::dbNet::create(block_, "disj_d");
  odb::dbInst* d2_drv
      = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "disj_d_drv");
  d2_drv->findITerm("A")->connect(d2_in);
  d2_drv->findITerm("Z")->connect(d2_net);
  d2_drv->setLocation(32000, 1000);
  d2_drv->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbNet* q2_net = odb::dbNet::create(block_, "disj_q");
  odb::dbInst* ff2
      = odb::dbInst::create(block_, db_->findMaster("DFF_X1"), "disj_seq");
  ff2->findITerm("D")->connect(d2_net);
  ff2->findITerm("CK")->connect(clk2_net);
  ff2->findITerm("Q")->connect(q2_net);
  ff2->setLocation(35000, 1000);
  ff2->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbInst* q2_load
      = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "disj_q_load");
  q2_load->findITerm("A")->connect(q2_net);
  q2_load->findITerm("Z")->connect(odb::dbNet::create(block_, "disj_q_out"));
  q2_load->setLocation(38000, 1000);
  q2_load->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Pin* clk2_port = db_network_->findPin("disj_clk_in");
  ASSERT_NE(clk2_port, nullptr);
  sta::PinSet clk2_pins(db_network_);
  clk2_pins.insert(clk2_port);
  sta_->makeClock("disj_clk",
                  clk2_pins,
                  /*add_to_pins=*/false,
                  10.0e-9f,
                  {0.0f, 5.0e-9f},
                  "",
                  sta_->cmdMode());
  sta_->setPropagatedClock(sdc->findClock("disj_clk"), sta_->cmdMode());
  sta_->setInputDelay(db_network_->findPin("disj_d_in"),
                      sta::RiseFallBoth::riseFall(),
                      sdc->findClock("disj_clk"),
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.10e-9,
                      sdc);

  sta::LibertyCell* base_cell = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* low_vt = db_network_->findLibertyCell("DFF_X1_L");
  ASSERT_NE(base_cell, nullptr);
  ASSERT_NE(low_vt, nullptr);
  copyFlipFlopChecks(base_cell, low_vt);
  ASSERT_FALSE(HasFatalFailure());

  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  ASSERT_TRUE(ep_.haveEstimatedParasitics());
  sta_->updateTiming(true);

  const sta::Scene* scene = sta_->scenes().front();
  const float q1_load = sta_->graphDelayCalc()->loadCap(
      db_network_->findPin("dq_seq/Q"), scene, sta::MinMax::max());
  const float q2_load_cap = sta_->graphDelayCalc()->loadCap(
      db_network_->findPin("disj_seq/Q"), scene, sta::MinMax::max());
  const float max_q = std::max(q1_load, q2_load_cap);
  const float min_q = std::min(q1_load, q2_load_cap);
  base_cell->findLibertyPort("Q")->setCapacitanceLimit(max_q * 2.0f,
                                                       sta::MinMax::max());
  low_vt->findLibertyPort("Q")->setCapacitanceLimit(min_q * 0.5f,
                                                    sta::MinMax::max());
  sta_->updateTiming(true);

  std::optional<Target> t1 = makeCaptureCellTarget("dq_seq/D");
  std::optional<Target> t2 = makeCaptureCellTarget("disj_seq/D");
  ASSERT_TRUE(t1.has_value());
  ASSERT_TRUE(t2.has_value());
  t1->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t1, SideSlackRules{});
  t2->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t2, SideSlackRules{});
  ASSERT_NE(t1->sequential_timing_estimator, nullptr);
  ASSERT_NE(t2->sequential_timing_estimator, nullptr);

  class ProbeTimingPolicy : public SetupParallelEvalPolicy
  {
   public:
    using SetupParallelEvalPolicy::SetupParallelEvalPolicy;
    size_t pending_at_update_timing = 0;
    int update_timing_calls = 0;

   protected:
    void updateTiming() override
    {
      ++update_timing_calls;
      pending_at_update_timing
          = resizer_.estimateParasitics()->pendingNetCount();
      SetupParallelEvalPolicy::updateTiming();
    }
  };

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kVtSwap};
  ProbeTimingPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  ep_.setIncrementalParasiticsEnabled(true);
  std::vector<TargetEvaluation> evals(2);
  evals[0].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
      resizer_, *t1, db_network_->findInstance("dq_seq"), low_vt, 1.0f));
  evals[0].best_candidate = evals[0].candidates.front().get();
  evals[1].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
      resizer_, *t2, db_network_->findInstance("disj_seq"), low_vt, 1.0f));
  evals[1].best_candidate = evals[1].candidates.front().get();
  BatchSelection sel;
  sel.evaluation_indices = {0, 1};

  ResizerTestPeer::openBatchJournal(policy);
  EXPECT_EQ(ResizerTestPeer::commitBatch(policy, evals, sel), 0);
  // Both disjoint violators revert in one pass and exit straight into
  // updateTiming(), so all 6 reverted incident nets remain pending there.
  EXPECT_EQ(policy.update_timing_calls, 1);
  EXPECT_EQ(policy.pending_at_update_timing, 6u);
  EXPECT_EQ(ep_.pendingNetCount(), 0u);
  EXPECT_EQ(block_->findInst("dq_seq")->getMaster(), db_->findMaster("DFF_X1"));
  EXPECT_EQ(block_->findInst("disj_seq")->getMaster(),
            db_->findMaster("DFF_X1"));
  ep_.setIncrementalParasiticsEnabled(false);
}

TEST_F(TestResizerMtSequential,
       CommitBatchPreservesReverseOrderAcrossSharedNetChain)
{
  prepareSequential("DFF_X1", "CK");
  ASSERT_FALSE(HasFatalFailure());

  // Both n1 (ff1, ff2) and dq_clock (ff2, ff3) fit one swap but not two.
  // Reverse commit order must revert ff3 then ff2 so ff1 can remain.
  odb::dbNet* clk1_in = odb::dbNet::create(block_, "chain_clk1_in");
  odb::dbBTerm::create(clk1_in, "chain_clk1_in")
      ->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* clk1_net = odb::dbNet::create(block_, "chain_clk1");
  odb::dbInst* clk1_drv = odb::dbInst::create(
      block_, db_->findMaster("BUF_X1"), "chain_clk1_drv");
  clk1_drv->findITerm("A")->connect(clk1_in);
  clk1_drv->findITerm("Z")->connect(clk1_net);
  clk1_drv->setLocation(1000, 10000);
  clk1_drv->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbInst* ff1 = block_->findInst("dq_seq");
  ff1->findITerm("CK")->disconnect();
  ff1->findITerm("CK")->connect(clk1_net);

  odb::dbInst* ff2
      = odb::dbInst::create(block_, db_->findMaster("DFF_X1"), "chain_ff2");
  ff2->findITerm("D")->connect(block_->findNet("n1"));
  ff2->findITerm("CK")->connect(block_->findNet("dq_clock"));
  ff2->findITerm("Q")->connect(odb::dbNet::create(block_, "chain_q2"));
  ff2->setLocation(20000, 1000);
  ff2->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbNet* d3_in = odb::dbNet::create(block_, "chain_d3_in");
  odb::dbBTerm::create(d3_in, "chain_d3_in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* d3_net = odb::dbNet::create(block_, "chain_d3");
  odb::dbInst* d3_drv
      = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "chain_d3_drv");
  d3_drv->findITerm("A")->connect(d3_in);
  d3_drv->findITerm("Z")->connect(d3_net);
  d3_drv->setLocation(25000, 1000);
  d3_drv->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbInst* ff3
      = odb::dbInst::create(block_, db_->findMaster("DFF_X1"), "chain_ff3");
  ff3->findITerm("D")->connect(d3_net);
  ff3->findITerm("CK")->connect(block_->findNet("dq_clock"));
  ff3->findITerm("Q")->connect(odb::dbNet::create(block_, "chain_q3"));
  ff3->setLocation(28000, 1000);
  ff3->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Distinct driver cells give n1 and dq_clock independent max capacitance
  // limits that allow one swap on each net but not two.
  ASSERT_TRUE(resizer_.replaceCell(db_network_->findInstance("dq_clock_driver"),
                                   db_network_->findLibertyCell("BUF_X2"),
                                   false));
  odb::dbInst* n1_inst = block_->findNet("n1")->getFirstOutput()->getInst();
  ASSERT_TRUE(resizer_.replaceCell(db_network_->dbToSta(n1_inst),
                                   db_network_->findLibertyCell("BUF_X4"),
                                   false));

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Pin* clk1_port = db_network_->findPin("chain_clk1_in");
  ASSERT_NE(clk1_port, nullptr);
  sta::PinSet clk1_pins(db_network_);
  clk1_pins.insert(clk1_port);
  sta_->makeClock("chain_clk1",
                  clk1_pins,
                  /*add_to_pins=*/false,
                  10.0e-9f,
                  {0.0f, 5.0e-9f},
                  "",
                  sta_->cmdMode());
  sta_->setPropagatedClock(sdc->findClock("chain_clk1"), sta_->cmdMode());
  sta_->setInputDelay(db_network_->findPin("chain_d3_in"),
                      sta::RiseFallBoth::riseFall(),
                      sdc->findClock("clk"),
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.10e-9,
                      sdc);

  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  ASSERT_TRUE(ep_.haveEstimatedParasitics());
  sta_->updateTiming(true);

  sta::LibertyCell* base_cell = db_network_->findLibertyCell("DFF_X1");
  sta::LibertyCell* low_vt = db_network_->findLibertyCell("DFF_X1_L");
  ASSERT_NE(base_cell, nullptr);
  ASSERT_NE(low_vt, nullptr);
  copyFlipFlopChecks(base_cell, low_vt);
  ASSERT_FALSE(HasFatalFailure());

  constexpr float kDelta = 5.0e-15f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    for (const sta::MinMax* mm : sta::MinMax::range()) {
      const float base_ck
          = base_cell->findLibertyPort("CK")->capacitance(rf, mm);
      low_vt->findLibertyPort("CK")->setCapacitance(rf, mm, base_ck + kDelta);
      const float base_d = base_cell->findLibertyPort("D")->capacitance(rf, mm);
      low_vt->findLibertyPort("D")->setCapacitance(rf, mm, base_d + kDelta);
    }
  }

  sta::Pin* clk_drvr = db_network_->findPin("dq_clock_driver/Z");
  sta::Pin* n1_drvr
      = db_network_->dbToSta(block_->findNet("n1")->getFirstOutput());
  const sta::Scene* scene = sta_->scenes().front();
  const float base_clk_cap
      = sta_->graphDelayCalc()->loadCap(clk_drvr, scene, sta::MinMax::max());
  const float base_n1_cap
      = sta_->graphDelayCalc()->loadCap(n1_drvr, scene, sta::MinMax::max());
  sta_->setCapacitanceLimit(db_network_->cell(db_network_->instance(clk_drvr)),
                            sta::MinMax::max(),
                            base_clk_cap + 1.5f * kDelta,
                            sta_->cmdMode()->sdc());
  sta_->setCapacitanceLimit(db_network_->cell(db_network_->instance(n1_drvr)),
                            sta::MinMax::max(),
                            base_n1_cap + 1.5f * kDelta,
                            sta_->cmdMode()->sdc());
  sta_->updateTiming(true);

  std::optional<Target> t1 = makeCaptureCellTarget("dq_seq/D");
  std::optional<Target> t2 = makeCaptureCellTarget("chain_ff2/D");
  std::optional<Target> t3 = makeCaptureCellTarget("chain_ff3/D");
  ASSERT_TRUE(t1.has_value());
  ASSERT_TRUE(t2.has_value());
  ASSERT_TRUE(t3.has_value());
  t1->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t1, SideSlackRules{});
  t2->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t2, SideSlackRules{});
  t3->sequential_timing_estimator
      = SequentialTimingEstimator::prepare(resizer_, *t3, SideSlackRules{});

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kVtSwap};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  ep_.setIncrementalParasiticsEnabled(true);
  std::vector<TargetEvaluation> evals(3);
  evals[0].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
      resizer_, *t1, db_network_->findInstance("dq_seq"), low_vt, 1.0f));
  evals[0].best_candidate = evals[0].candidates.front().get();
  evals[1].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
      resizer_, *t2, db_network_->findInstance("chain_ff2"), low_vt, 1.0f));
  evals[1].best_candidate = evals[1].candidates.front().get();
  evals[2].candidates.push_back(std::make_unique<VtSwapMtCandidate>(
      resizer_, *t3, db_network_->findInstance("chain_ff3"), low_vt, 1.0f));
  evals[2].best_candidate = evals[2].candidates.front().get();
  BatchSelection sel;
  sel.evaluation_indices = {0, 1, 2};

  ResizerTestPeer::openBatchJournal(policy);
  EXPECT_EQ(ResizerTestPeer::commitBatch(policy, evals, sel), 1);
  EXPECT_EQ(ep_.pendingNetCount(), 0u);
  EXPECT_EQ(block_->findInst("dq_seq")->getMaster(),
            db_->findMaster("DFF_X1_L"));
  EXPECT_EQ(block_->findInst("chain_ff2")->getMaster(),
            db_->findMaster("DFF_X1"));
  EXPECT_EQ(block_->findInst("chain_ff3")->getMaster(),
            db_->findMaster("DFF_X1"));
  ResizerTestPeer::undoBatch(policy);
  ep_.setIncrementalParasiticsEnabled(false);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicySalvagesUnbufferCulpritWithoutUaf)
{
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kUnbuffer, MoveType::kSizeUp};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  Target buf_target;
  buf_target.driver_pin = db_network_->findPin("target/Z");
  buf_target.endpoint_pin = db_network_->findPin("out2");
  buf_target.unbuffer_gain = 10.0e-12f;
  ASSERT_NE(buf_target.driver_pin, nullptr);

  Target gate_target;
  gate_target.driver_pin = db_network_->findPin("path_target/ZN");
  gate_target.endpoint_pin = db_network_->findPin("path_out");
  ASSERT_NE(gate_target.driver_pin, nullptr);
  sta::LibertyCell* nand2_x2 = db_network_->findLibertyCell("NAND2_X2");
  ASSERT_NE(nand2_x2, nullptr);

  std::vector<TargetEvaluation> evals(2);
  evals[0].candidates.push_back(
      std::make_unique<UnbufferMtCandidate>(resizer_, buf_target));
  evals[0].estimates.push_back({.legal = true, .score = 10.0e-12f});
  evals[0].best_candidate = evals[0].candidates.front().get();

  evals[1].candidates.push_back(std::make_unique<SizeUpMtCandidate>(
      resizer_,
      gate_target,
      db_network_->findInstance("path_target"),
      nand2_x2,
      1.0f));
  evals[1].estimates.push_back({.legal = true, .score = 5.0e-12f});
  evals[1].best_candidate = evals[1].candidates.front().get();

  BatchSelection sel;
  sel.evaluation_indices = {0, 1};

  ResizerTestPeer::openBatchJournal(policy);
  int batch_moves = ResizerTestPeer::commitBatch(policy, evals, sel);
  ASSERT_EQ(batch_moves, 2);
  // The buffer was deleted by UnbufferMtCandidate::apply().
  ASSERT_EQ(block_->findInst("target"), nullptr);

  // Salvaging with the deleted kUnbuffer culprit must not dereference its
  // deleted pin before rollback, must restore it via rollback, and must record
  // it on the miss tabu once restored.
  ResizerTestPeer::SalvagePlan plan;
  plan.reverts = {evals[0].best_candidate};
  plan.tabu_reverts = true;
  plan.allow_rollback = true;
  (void) ResizerTestPeer::salvageMissedBatch(
      policy, evals, sel, std::move(plan), batch_moves);

  odb::dbInst* restored_buf = block_->findInst("target");
  ASSERT_NE(restored_buf, nullptr);
  EXPECT_TRUE(
      ResizerTestPeer::tabu(policy).isTabu(db_network_->dbToSta(restored_buf)));
  EXPECT_GT(batch_moves, 0);
  if (ResizerTestPeer::batchJournalOpen(policy)) {
    ResizerTestPeer::undoBatch(policy);
  }
  policy.finish();
}

TEST_F(
    TestResizerMt,
    SetupParallelEvalPolicyFailedRollbackSalvagePreservesBatchMovesAndUndoState)
{
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kUnbuffer};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  Target buf0_target;
  buf0_target.driver_pin = db_network_->findPin("target/Z");
  buf0_target.endpoint_pin = db_network_->findPin("out2");
  buf0_target.unbuffer_gain = 10.0e-12f;

  Target buf1_target;
  buf1_target.driver_pin = db_network_->findPin("path_pre1/Z");
  buf1_target.endpoint_pin = db_network_->findPin("path_out");
  buf1_target.unbuffer_gain = 8.0e-12f;

  std::vector<TargetEvaluation> evals(2);
  evals[0].candidates.push_back(
      std::make_unique<UnbufferMtCandidate>(resizer_, buf0_target));
  evals[0].estimates.push_back({.legal = true, .score = 10.0e-12f});
  evals[0].best_candidate = evals[0].candidates.front().get();

  evals[1].candidates.push_back(
      std::make_unique<UnbufferMtCandidate>(resizer_, buf1_target));
  evals[1].estimates.push_back({.legal = true, .score = 8.0e-12f});
  evals[1].best_candidate = evals[1].candidates.front().get();

  BatchSelection sel;
  sel.evaluation_indices = {0, 1};

  ResizerTestPeer::openBatchJournal(policy);
  int batch_moves = ResizerTestPeer::commitBatch(policy, evals, sel);
  ASSERT_EQ(batch_moves, 2);

  // Rollback skips all kUnbuffer moves, leaving 0 re-committed moves.
  // salvageMissedBatch() must fail without zeroing the caller's batch_moves or
  // discarding batch_instances_, while tentativeMoves() stays 0 so speculation
  // cannot build on an empty journal.
  ResizerTestPeer::SalvagePlan plan;
  plan.reverts = {evals[0].best_candidate};
  plan.tabu_reverts = true;
  plan.allow_rollback = true;
  EXPECT_FALSE(ResizerTestPeer::salvageMissedBatch(
      policy, evals, sel, std::move(plan), batch_moves));
  EXPECT_EQ(batch_moves, 2);
  EXPECT_EQ(ResizerTestPeer::tentativeMoves(policy), 0);
  EXPECT_EQ(ResizerTestPeer::batchInstances(policy).size(), 2u);

  ResizerTestPeer::undoBatch(policy);
  policy.finish();
}

TEST_F(
    TestResizerMt,
    SetupParallelEvalPolicySelectCommittedBatchMovesEnforcesSalvageInvariants)
{
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSizeUp, MoveType::kDecompose};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  ResizerTestPeer::setDecomposeBatchCap(policy,
                                        /*batch_pct=*/0.0f,
                                        /*batch_cap=*/1);

  LogicDecomposer decomposer(resizer_);
  sta::LibertyCell* nand2_x2 = db_network_->findLibertyCell("NAND2_X2");
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(nand2_x2, nullptr);
  ASSERT_NE(buf_x2, nullptr);

  Target t0;
  t0.driver_pin = db_network_->findPin("path_target/ZN");
  t0.slack = -200.0e-12f;
  Target t1;
  t1.driver_pin = db_network_->findPin("target/Z");
  t1.slack = -100.0e-12f;

  auto make_restructuring_plan = [](const std::string& name) {
    auto plan = std::make_shared<DecompPlan>();
    plan->orig_inst_name = name;
    plan->nodes.resize(2);
    return plan;
  };

  std::vector<TargetEvaluation> evals(2);
  evals[0].candidates.push_back(std::make_unique<DecomposeMtCandidate>(
      resizer_, t0, decomposer, make_restructuring_plan("path_target")));
  evals[0].estimates.push_back({.legal = true, .score = 20.0e-12f});
  evals[0].candidates.push_back(std::make_unique<SizeUpMtCandidate>(
      resizer_, t0, db_network_->findInstance("path_target"), nand2_x2, 1.0f));
  evals[0].estimates.push_back({.legal = true, .score = 10.0e-12f});
  evals[0].best_candidate = evals[0].candidates[0].get();

  evals[1].candidates.push_back(std::make_unique<DecomposeMtCandidate>(
      resizer_, t1, decomposer, make_restructuring_plan("target")));
  evals[1].estimates.push_back({.legal = true, .score = 15.0e-12f});
  evals[1].candidates.push_back(std::make_unique<SizeUpMtCandidate>(
      resizer_, t1, db_network_->findInstance("target"), buf_x2, 1.0f));
  evals[1].estimates.push_back({.legal = true, .score = 8.0e-12f});
  evals[1].best_candidate = evals[1].candidates[0].get();

  MoveCandidate* dec0 = evals[0].candidates[0].get();
  MoveCandidate* swap0 = evals[0].candidates[1].get();
  MoveCandidate* swap1 = evals[1].candidates[1].get();

  BatchSelection sel;
  sel.evaluation_indices = {0, 1};

  // Initial commit: worst-slack dec0 gets the single decompose slot; dec1 is
  // capped to its cell-swap fallback swap1.
  std::vector<MoveCandidate*> initial
      = ResizerTestPeer::selectCommittedBatchMoves(policy, evals, sel, nullptr);
  ASSERT_EQ(initial.size(), 2u);
  EXPECT_EQ(initial[0], dec0);
  EXPECT_EQ(initial[1], swap1);

  // Culprit salvage skipping dec0: dec0 falls back to swap0, and previously
  // capped dec1 MUST NOT be newly promoted into the vacated decompose slot.
  std::unordered_set<const MoveCandidate*> skip_dec0{dec0};
  std::vector<MoveCandidate*> salvaged
      = ResizerTestPeer::selectCommittedBatchMoves(
          policy, evals, sel, &skip_dec0, /*allow_swap_fallback=*/true);
  ASSERT_EQ(salvaged.size(), 2u);
  EXPECT_EQ(salvaged[0], swap0);
  EXPECT_EQ(salvaged[1], swap1);

  // bank_split salvage (allow_swap_fallback = false): skipped dec0 and skipped
  // swap1 must both be dropped outright rather than replaced by non-bank swaps.
  std::unordered_set<const MoveCandidate*> skip_both{dec0, swap1};
  std::vector<MoveCandidate*> bank_only
      = ResizerTestPeer::selectCommittedBatchMoves(
          policy, evals, sel, &skip_both, /*allow_swap_fallback=*/false);
  ASSERT_EQ(bank_only.size(), 2u);
  EXPECT_EQ(bank_only[0], nullptr);
  EXPECT_EQ(bank_only[1], nullptr);

  policy.finish();
}

TEST_F(TestResizerMt,
       SetupParallelEvalPolicyGatesDecomposeTuningAndHonorsPostGrtRepairTnsZero)
{
  // Build multiple violating endpoints so -repair_tns 0 endpoint limiting is
  // observable.
  resizer_.runRepairSetupPreamble();
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  for (const char* port_name : {"out0", "out1", "out2", "path_out"}) {
    sta_->setOutputDelay(db_network_->findPin(port_name),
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
  }
  resizer_.updateParasiticsAndTiming();

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);

  // Non-decompose -sequence must retain upstream wns_reserve_pct (10) and
  // leave decompose regime state untouched.
  OptimizerRunConfig no_dec_cfg;
  no_dec_cfg.sequence = {MoveType::kVtSwap, MoveType::kSizeUp};
  SetupParallelEvalPolicy no_dec_policy(
      resizer_, committer, setup_context, no_dec_cfg);
  ASSERT_TRUE(no_dec_policy.start());
  EXPECT_EQ(ResizerTestPeer::wnsReservePct(no_dec_policy),
            OptimizationPolicyConfig::forParallelEval(no_dec_cfg.effort)
                .parallel_eval.selector.wns_reserve_pct);
  EXPECT_EQ(ResizerTestPeer::initialFep(no_dec_policy), 0u);
  no_dec_policy.finish();

  // Post-GRT -repair_tns 0 must still limit batches to the single worst
  // endpoint and must not silently start small-batch retry.
  ep_.setParasiticsSrc(est::ParasiticsSrc::kGlobalRouting);
  OptimizerRunConfig grt_wns_cfg;
  grt_wns_cfg.skip_buffering = true;
  grt_wns_cfg.repair_tns_end_percent = 0.0;
  SetupParallelEvalPolicy grt_policy(
      resizer_, committer, setup_context, grt_wns_cfg);
  ASSERT_TRUE(grt_policy.start());
  EXPECT_EQ(ResizerTestPeer::wnsReservePct(grt_policy), 25);
  EXPECT_EQ(ResizerTestPeer::collectTargetEndpoints(grt_policy), 1u);
  EXPECT_FALSE(ResizerTestPeer::smallBatchRetryStarted(grt_policy));
  grt_policy.finish();
  ep_.setParasiticsSrc(est::ParasiticsSrc::kPlacement);
}

TEST_F(TestResizerMt,
       SetupParallelEvalPolicyDropsDecomposeUnderSpefAndDetailedRouting)
{
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  prepareUniqueViolatingEndpoint();
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  const int base_wns_reserve
      = OptimizationPolicyConfig::forParallelEval(OptimizerRunConfig{}.effort)
            .parallel_eval.selector.wns_reserve_pct;

  // Under detailed-routing parasitics, selectMoveSequence() must drop
  // kDecompose with RSZ-0113 before setting wns_reserve_pct or
  // configureDecomposeRegime().
  ep_.setParasiticsSrc(est::ParasiticsSrc::kDetailedRouting);
  OptimizerRunConfig drt_cfg;
  SetupParallelEvalPolicy drt_policy(
      resizer_, committer, setup_context, drt_cfg);
  testing::internal::CaptureStdout();
  const bool drt_ok = drt_policy.start();
  const std::string drt_out = testing::internal::GetCapturedStdout();
  ASSERT_TRUE(drt_ok);
  EXPECT_NE(drt_out.find("RSZ-0113"), std::string::npos);
  EXPECT_EQ(ResizerTestPeer::wnsReservePct(drt_policy), base_wns_reserve);
  EXPECT_EQ(ResizerTestPeer::initialFep(drt_policy), 0u);
  drt_policy.finish();

  // Under SPEF parasitics, selectMoveSequence() must drop kDecompose with
  // RSZ-0115 before setting wns_reserve_pct or configureDecomposeRegime().
  ep_.setParasiticsSrc(est::ParasiticsSrc::kPlacement);
  ep_.spefRead();
  OptimizerRunConfig spef_cfg;
  SetupParallelEvalPolicy spef_policy(
      resizer_, committer, setup_context, spef_cfg);
  testing::internal::CaptureStdout();
  const bool spef_ok = spef_policy.start();
  const std::string spef_out = testing::internal::GetCapturedStdout();
  ASSERT_TRUE(spef_ok);
  EXPECT_NE(spef_out.find("RSZ-0115"), std::string::npos);
  EXPECT_EQ(ResizerTestPeer::wnsReservePct(spef_policy), base_wns_reserve);
  EXPECT_EQ(ResizerTestPeer::initialFep(spef_policy), 0u);
  spef_policy.finish();
}

TEST_F(TestResizerMt,
       SetupParallelEvalPolicyAnalysisModeCapturesSwapFallbackObservers)
{
  ProfileTestDirectory directory;
  prepareUniqueViolatingEndpoint();
  resizer_.runRepairSetupPreamble();

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.sequence = {MoveType::kSizeUp, MoveType::kDecompose};
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  ResizerTestPeer::setDecomposeBatchCap(policy,
                                        /*batch_pct=*/0.0f,
                                        /*batch_cap=*/1);

  LogicDecomposer decomposer(resizer_);
  sta::LibertyCell* nand2_x2 = db_network_->findLibertyCell("NAND2_X2");
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(nand2_x2, nullptr);
  ASSERT_NE(buf_x2, nullptr);

  Target t0 = makeTarget("path_out", "path_target", "ZN");
  t0.slack = -200.0e-12f;
  Target t1 = makeTarget("out2", "target", "Z");
  t1.slack = -100.0e-12f;
  ASSERT_NE(t0.endpoint_path, nullptr);
  ASSERT_NE(t1.endpoint_path, nullptr);

  auto make_restructuring_plan = [](const std::string& name) {
    auto plan = std::make_shared<DecompPlan>();
    plan->orig_inst_name = name;
    plan->nodes.resize(2);
    return plan;
  };

  {
    RepairSetupProfiler profiler(resizer_,
                                 RepairSetupProfiler::Mode::kAnalysis,
                                 directory.root().string());
    profiler.beginPhase("PARALLEL_EVAL", 1);

    ResizerTestPeer::BatchPool pool;
    pool.evaluations.resize(2);
    pool.evaluations[0].candidates.push_back(
        std::make_unique<DecomposeMtCandidate>(
            resizer_, t0, decomposer, make_restructuring_plan("path_target")));
    pool.evaluations[0].estimates.push_back(
        {.legal = true, .score = 20.0e-12f});
    pool.evaluations[0].candidates.push_back(
        std::make_unique<SizeUpMtCandidate>(
            resizer_,
            t0,
            db_network_->findInstance("path_target"),
            nand2_x2,
            1.0f));
    pool.evaluations[0].estimates.push_back(
        {.legal = true, .score = 10.0e-12f});
    pool.evaluations[0].best_candidate
        = pool.evaluations[0].candidates[0].get();

    pool.evaluations[1].candidates.push_back(
        std::make_unique<DecomposeMtCandidate>(
            resizer_, t1, decomposer, make_restructuring_plan("target")));
    pool.evaluations[1].estimates.push_back(
        {.legal = true, .score = 15.0e-12f});
    pool.evaluations[1].candidates.push_back(
        std::make_unique<SizeUpMtCandidate>(
            resizer_, t1, db_network_->findInstance("target"), buf_x2, 1.0f));
    pool.evaluations[1].estimates.push_back({.legal = true, .score = 8.0e-12f});
    pool.evaluations[1].best_candidate
        = pool.evaluations[1].candidates[0].get();

    for (TargetEvaluation& eval : pool.evaluations) {
      for (size_t i = 0; i < eval.candidates.size(); ++i) {
        RepairSetupProfiler::moveGenerated(*eval.candidates[i]);
        RepairSetupProfiler::moveEstimated(*eval.candidates[i],
                                           eval.estimates[i]);
      }
    }

    pool.selection.evaluation_indices = {0, 1};
    ResizerTestPeer::recordSelection(policy, pool);

    // Mutate and roll back a buffer on path_out so STA rebuilds graph edges
    // and invalidates the raw Target::endpoint_path pointers captured before
    // recordSelection().
    Target unbuf_target;
    unbuf_target.driver_pin = db_network_->findPin("path_pre1/Z");
    unbuf_target.endpoint_pin = db_network_->findPin("path_out");
    unbuf_target.unbuffer_gain = 1.0e-12f;
    UnbufferMtCandidate unbuf(resizer_, unbuf_target);
    committer.beginJournal();
    ASSERT_TRUE(unbuf.apply().accepted);
    resizer_.updateParasiticsAndTiming();
    committer.restoreJournal();

    // Commit with evals[0]'s decompose skipped: evals[0] falls back via
    // salvage swap fallback and evals[1] uses its capped swap fallback. Both
    // must reuse their pre-captured mode-3 observers without dereferencing
    // stale Target::endpoint_path handles.
    const std::unordered_set<const MoveCandidate*> skip
        = {pool.evaluations[0].candidates[0].get()};
    ResizerTestPeer::openBatchJournal(policy);
    const int batch_moves = ResizerTestPeer::commitBatch(
        policy, pool.evaluations, pool.selection, &skip, true);
    EXPECT_EQ(batch_moves, 2);
    EXPECT_EQ(block_->findInst("path_target")->getMaster(),
              db_->findMaster("NAND2_X2"));
    EXPECT_EQ(block_->findInst("target")->getMaster(),
              db_->findMaster("BUF_X2"));
    ResizerTestPeer::undoBatch(policy);
    profiler.complete(true);
  }

  const std::filesystem::path run = directory.root() / "run_1";
  EXPECT_NE(
      readProfileFile(run / "stats.csv")
          .find(",\"count\",\"analysis_selected_snapshots\",\"\",2,2,2\n"),
      std::string::npos);
  const std::string moves
      = readProfileFile(run / "analysis" / "analysis_moves.csv");
  EXPECT_NE(moves.find("path_target/ZN"), std::string::npos);
  EXPECT_NE(moves.find("target/Z"), std::string::npos);
  EXPECT_EQ(std::ranges::count(moves, '\n'), 3);
  policy.finish();
}

}  // namespace rsz
