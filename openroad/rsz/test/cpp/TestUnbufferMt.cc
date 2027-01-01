// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// UnbufferMt: the targets isApplicable() takes, the removal gain
// prepareInputs() estimates, the candidate generate() offers, and the buffer
// apply() removes.

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include "DelayEstimator.hh"
#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "RebufferMtGenerator.hh"
#include "TestResizerMtFixture.hh"
#include "UnbufferMtCandidate.hh"
#include "UnbufferMtGenerator.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"

namespace rsz {
namespace {

// The fixture's path_pre0 -> path_pre1 chain: path_pre1 is a BUF_X16 that
// drives one NAND2 input, so its removal saves most of its own delay.
class TestUnbufferMt : public TestResizerMt
{
 protected:
  void SetUp() override
  {
    TestResizerMt::SetUp();

    // The removal estimate stitches the Steiner trees of the two nets, which
    // need placed pins.
    int x = 1000;
    for (odb::dbInst* inst : block_->getInsts()) {
      inst->setLocation(x, 1000);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      x += 2000;
    }
    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.estimateWireParasitics();
    resizer_.runRepairSetupPreamble();
    resizer_.updateParasiticsAndTiming();
  }

  UnbufferMtGenerator makeGenerator(MoveCommitter& committer)
  {
    return UnbufferMtGenerator(
        makeGeneratorContext(resizer_, committer, run_config_, policy_config_));
  }

  void connectInputA(const char* inst_name, odb::dbNet* net)
  {
    odb::dbITerm* iterm = block_->findInst(inst_name)->findITerm("A");
    iterm->disconnect();
    iterm->connect(net);
  }

  std::optional<float> estimatePathPre1Gain()
  {
    MoveCommitter committer(resizer_);
    UnbufferMtGenerator generator = makeGenerator(committer);
    Target target = makeTarget("path_out", "path_pre1", "Z");
    EXPECT_TRUE(generator.isApplicable(target));
    generator.prepareInputs(target);
    return target.unbuffer_gain;
  }

  const OptimizerRunConfig run_config_;
  const OptimizationPolicyConfig policy_config_;
};

}  // namespace

TEST_F(TestUnbufferMt, IsApplicableTakesABufferWithADrivingStage)
{
  MoveCommitter committer(resizer_);
  UnbufferMtGenerator generator = makeGenerator(committer);

  // path_pre1 is a buffer driven by path_pre0; the NAND2 is not a buffer.
  EXPECT_TRUE(generator.isApplicable(makeTarget("path_out", "path_pre1", "Z")));
  EXPECT_FALSE(
      generator.isApplicable(makeTarget("path_out", "path_target", "ZN")));
}

TEST_F(TestUnbufferMt, GenerateOffersARemovalThatGains)
{
  MoveCommitter committer(resizer_);
  UnbufferMtGenerator generator = makeGenerator(committer);
  Target target = makeTarget("path_out", "path_pre1", "Z");
  ASSERT_TRUE(generator.isApplicable(target));

  // The removal saves the buffer delay and costs path_pre0 little.
  generator.prepareInputs(target);
  ASSERT_TRUE(target.unbuffer_gain.has_value());
  EXPECT_GT(*target.unbuffer_gain, 0.0f);
  const std::vector<std::unique_ptr<MoveCandidate>> candidates
      = generator.generate(target);
  ASSERT_EQ(candidates.size(), 1u);
  EXPECT_FLOAT_EQ(candidates.front()->estimate().score, *target.unbuffer_gain);

  // A removal that estimates as no gain is not offered.
  target.unbuffer_gain = 0.0f;
  EXPECT_TRUE(generator.generate(target).empty());
}

// The impact reconnects the pins removeBuffer() moves: those of the output
// net, or those of the input net when only the output net has a port.
TEST_F(TestUnbufferMt, ImpactReconnectsThePinsOfTheDroppedNet)
{
  // path_pre1 keeps its input net, so the NAND2 input moves.
  const Target inner_target = makeTarget("path_out", "path_pre1", "Z");
  const UnbufferMtCandidate inner(resizer_, inner_target);
  EXPECT_EQ(
      inner.impact().reconnect_pins,
      std::vector<const sta::Pin*>{db_network_->findPin("path_target/A1")});

  // path_load drives the path_out port, so its output net stays and the NAND2
  // output moves onto it.
  const Target outer_target = makeTarget("path_out", "path_load", "Z");
  const UnbufferMtCandidate outer(resizer_, outer_target);
  EXPECT_EQ(
      outer.impact().reconnect_pins,
      std::vector<const sta::Pin*>{db_network_->findPin("path_target/ZN")});
}

TEST_F(TestUnbufferMt, ApplyRemovesTheBuffer)
{
  MoveCommitter committer(resizer_);
  UnbufferMtGenerator generator = makeGenerator(committer);
  Target target = makeTarget("path_out", "path_pre1", "Z");
  ASSERT_TRUE(generator.isApplicable(target));
  generator.prepareInputs(target);
  const std::vector<std::unique_ptr<MoveCandidate>> candidates
      = generator.generate(target);
  ASSERT_EQ(candidates.size(), 1u);

  // path_pre1 is gone and path_pre0 drives the NAND2 input directly.
  const MoveResult result = candidates.front()->apply();
  ASSERT_TRUE(result.accepted);
  EXPECT_EQ(result.type, MoveType::kUnbuffer);
  EXPECT_EQ(result.move_count, 1);
  EXPECT_EQ(result.touched_instances.size(), 1u);
  EXPECT_EQ(block_->findInst("path_pre1"), nullptr);
  sta::Network* network = sta_->network();
  EXPECT_EQ(network->net(db_network_->findPin("path_target/A1")),
            network->net(db_network_->findPin("path_pre0/Z")));
}

TEST_F(TestUnbufferMt, RebufferMtCandidateReportsInsertedBuffersAsTouched)
{
  // Spread load0 far from target so RebufferMt inserts at least one buffer.
  odb::dbInst* drv = block_->findInst("target");
  odb::dbInst* load0 = block_->findInst("load0");
  ASSERT_NE(drv, nullptr);
  ASSERT_NE(load0, nullptr);
  drv->setLocation(0, 1000);
  load0->setLocation(800000, 1000);
  ep_.estimateWireParasitics();
  resizer_.updateParasiticsAndTiming();

  MoveCommitter committer(resizer_);
  RebufferMtGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config_, policy_config_));
  generator.startPhase(0);

  Target target = makeTarget("out0", "target", "Z");
  target.fanout = 3;
  FailReason fail_reason = FailReason::kNone;
  target.estimator_context
      = DelayEstimator::buildContext(resizer_, target, 0, &fail_reason);
  ASSERT_TRUE(target.estimator_context.has_value())
      << failReasonName(fail_reason);
  ASSERT_TRUE(generator.isApplicable(target));
  generator.prepareInputs(target);

  const std::vector<std::unique_ptr<MoveCandidate>> candidates
      = generator.generate(target);
  ASSERT_FALSE(candidates.empty());

  const MoveResult result = committer.commit(*candidates.front());
  ASSERT_TRUE(result.accepted);
  ASSERT_GT(result.move_count, 0);
  ASSERT_EQ(result.touched_instances.size(),
            static_cast<size_t>(result.move_count) + 1);
  EXPECT_EQ(result.touched_instances.front(),
            db_network_->instance(target.driver_pin));
  for (size_t i = 1; i < result.touched_instances.size(); ++i) {
    std::string reason;
    EXPECT_TRUE(committer.hasBlockingBufferRemovalMove(
        result.touched_instances[i], reason));
    EXPECT_EQ(reason, "it was from rebuffering");
  }
}

TEST_F(TestUnbufferMt, PrepareInputsAllowsUnbufferingWithViolatingSibling)
{
  // Attach sibling load2 onto path_n0 and make both path_out and out2 violate.
  // Removing BUF_X16 (path_pre1) shrinks path_n0 load cap so load2 does not
  // degrade and removal must be allowed.
  connectInputA("load2", block_->findNet("path_n0"));
  ep_.estimateWireParasitics();
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  for (const char* port : {"path_out", "out2"}) {
    sta_->setOutputDelay(db_network_->findPin(port),
                         sta::RiseFallBoth::riseFall(),
                         sdc->findClock("clk"),
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         false,
                         900e-12,
                         sdc);
  }
  resizer_.updateParasiticsAndTiming();

  ASSERT_LT(sta::delayAsFloat(sta_->slack(findEndpointVertex("path_out"),
                                          resizer_.maxAnalysisMode())),
            0.0f);
  ASSERT_LT(sta::delayAsFloat(sta_->slack(findEndpointVertex("out2"),
                                          resizer_.maxAnalysisMode())),
            0.0f);

  const std::optional<float> gain = estimatePathPre1Gain();
  ASSERT_TRUE(gain.has_value());
  EXPECT_GT(*gain, 0.0f);

  // The same violating sibling must be rejected when degradation is positive.
  const std::array<sta::Slew, sta::RiseFall::index_count> slew{
      10e-12f,
      10e-12f,
  };
  const UnbufferSlackParams params{
      .buffer_output_pin = nullptr,
      .upstream_driver_pin = nullptr,
      .buffer_input_pin = nullptr,
      .buffer_instance = db_network_->findInstance("path_pre1"),
      .buffer_path = nullptr,
      .upstream_path = nullptr,
      .buffer_cell = nullptr,
      .setup_slack_margin = 0.0f,
      .scene = sta_->cmdScene(),
  };
  EXPECT_FALSE(
      resizer_.estimateInputSlewImpact(db_network_->findInstance("load2"),
                                       sta_->cmdScene(),
                                       sta::MinMax::max(),
                                       slew,
                                       slew,
                                       /*delay_adjust=*/1e-12f,
                                       params,
                                       /*accept_if_slack_improves=*/false));
}

TEST_F(TestUnbufferMt, PrepareInputsRejectsDegradingViolatingSidePin)
{
  // Downsize path_pre1 to BUF_X1 and place BUF_X16 load1 on path_n1 so removing
  // path_pre1 increases path_n0 load cap (upstream_delay_delta > 0).
  block_->findInst("path_pre1")->swapMaster(db_->findMaster("BUF_X1"));
  connectInputA("load1", block_->findNet("path_n1"));

  odb::dbInst* side_ff
      = odb::dbInst::create(block_, db_->findMaster("DFF_X1"), "side_ff");
  side_ff->setLocation(3000, 3000);
  side_ff->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbNet* ff_q_net = odb::dbNet::create(block_, "side_ff_q");
  connectInputA("load2", ff_q_net);
  side_ff->findITerm("CK")->connect(block_->findNet("clk"));
  side_ff->findITerm("D")->connect(block_->findNet("path_n0"));
  side_ff->findITerm("Q")->connect(ff_q_net);
  ep_.estimateWireParasitics();
  resizer_.updateParasiticsAndTiming();

  // Baseline: when side_ff/D has positive slack, removing path_pre1 is allowed.
  const sta::Pin* side_d = db_network_->findPin("side_ff/D");
  ASSERT_GT(sta::delayAsFloat(sta_->slack(sta_->graph()->pinLoadVertex(side_d),
                                          resizer_.maxAnalysisMode())),
            0.0f);
  ASSERT_TRUE(estimatePathPre1Gain().has_value());

  // Make side_ff/D deeply violating (< -0.5ns, so a small upstream_delay_delta
  // is well within the old 10% ratio tolerance) while side_ff/Q stays positive.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setInputDelay(db_network_->findPin("path_in"),
                      sta::RiseFallBoth::riseFall(),
                      sdc->findClock("clk"),
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      2.0e-9,
                      sdc);
  resizer_.updateParasiticsAndTiming();

  ASSERT_LT(sta::delayAsFloat(sta_->slack(sta_->graph()->pinLoadVertex(side_d),
                                          resizer_.maxAnalysisMode())),
            -0.5e-9f);
  ASSERT_GT(sta::delayAsFloat(sta_->slack(
                sta_->graph()->pinDrvrVertex(db_network_->findPin("side_ff/Q")),
                resizer_.maxAnalysisMode())),
            0.0f);
  EXPECT_FALSE(estimatePathPre1Gain().has_value());
}

}  // namespace rsz
