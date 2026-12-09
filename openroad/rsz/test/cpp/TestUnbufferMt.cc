// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// UnbufferMt: the targets isApplicable() takes, the removal gain
// prepareInputs() estimates, the candidate generate() offers, and the buffer
// apply() removes.

#include "TestResizerMtFixture.hh"

namespace rsz {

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

  const OptimizerRunConfig run_config_;
  const OptimizationPolicyConfig policy_config_;
};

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

TEST_F(TestUnbufferMt, PrepareInputsCountsSetupSlackMarginOnce)
{
  // A large setup_slack_margin must not be subtracted twice when checking
  // whether removing path_pre1 improves slack on its direct fanout.
  OptimizerRunConfig margin_config = run_config_;
  margin_config.setup_slack_margin = 1.0e-9;

  MoveCommitter committer(resizer_);
  UnbufferMtGenerator generator(
      makeGeneratorContext(resizer_, committer, margin_config, policy_config_));
  Target target = makeTarget("path_out", "path_pre1", "Z");
  ASSERT_TRUE(generator.isApplicable(target));
  generator.prepareInputs(target);
  ASSERT_TRUE(target.unbuffer_gain.has_value());
  EXPECT_GT(*target.unbuffer_gain, 0.0f);
}

}  // namespace rsz
