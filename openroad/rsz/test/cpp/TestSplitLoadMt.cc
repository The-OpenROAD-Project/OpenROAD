// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// SplitLoadMt: the split prepareInputs() chooses, the candidate generate()
// wraps around it, and the loads apply() moves.

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "TestResizerMtFixture.hh"
#include "engine/MoveCommitter.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "estimator/TimingEstimator.hh"
#include "gtest/gtest.h"
#include "move/MoveCandidate.hh"
#include "move/SplitLoadCandidate.hh"
#include "move/SplitLoadGenerator.hh"
#include "odb/db.h"
#include "odb/geom.h"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"

namespace rsz {
namespace {

// One driver with twelve buffer loads and a top-level port on its net.
class TestSplitLoadMt : public TestResizerMt
{
 protected:
  void SetUp() override
  {
    readVerilogAndSetup("TestSplitLoadMt.v");

    // Placed pins give the split model its bounding boxes.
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

    // out<i> requires its data 300 + 20 x i ps before the clock edge, so
    // load0 is the least critical load and load11 the most.
    sta::Sdc* sdc = sta_->cmdMode()->sdc();
    for (int i = 0; i < kLoadCount; ++i) {
      const std::string port = "out" + std::to_string(i);
      sta_->setOutputDelay(db_network_->findPin(port),
                           sta::RiseFallBoth::riseFall(),
                           sdc->findClock("clk"),
                           sta::RiseFall::rise(),
                           nullptr,
                           false,
                           false,
                           sta::MinMaxAll::all(),
                           false,
                           300e-12 + i * 20e-12,
                           sdc);
    }
    resizer_.updateParasiticsAndTiming();
  }

  // The split_drv target on the worst path, with its path window.
  Target makeSplitTarget()
  {
    Target target = makeTarget("out11", "split_drv", "Z");
    // The twelve loads and the port.
    target.fanout = kFanoutCount;
    FailReason fail_reason = FailReason::kNone;
    target.estimator_context
        = TimingEstimator::buildContext(resizer_, target, 0, &fail_reason);
    EXPECT_TRUE(target.estimator_context.has_value())
        << failReasonName(fail_reason);
    return target;
  }

  std::string pathName(const sta::Pin* pin) const
  {
    return sta_->network()->pathName(pin);
  }

  static constexpr int kLoadCount = 12;
  static constexpr int kFanoutCount = kLoadCount + 1;
};

}  // namespace

TEST_F(TestSplitLoadMt, PrepareInputsSplitsOffTheLessCriticalHalf)
{
  Target target = makeSplitTarget();
  ASSERT_TRUE(target.estimator_context.has_value());
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  SplitLoadGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  ASSERT_TRUE(generator.isApplicable(target));
  generator.prepareInputs(target);
  ASSERT_NE(target.split_load_input, nullptr);

  // The port is the least critical of the 13 fanout pins and the cut takes
  // the first 6, but a top-level port never moves: load0 to load4 move.
  const SplitLoadInput& input = *target.split_load_input;
  ASSERT_EQ(input.load_pins.size(), 5u);
  for (size_t i = 0; i < input.load_pins.size(); ++i) {
    EXPECT_EQ(pathName(input.load_pins[i]), "load" + std::to_string(i) + "/A");
  }

  // Every moved load has a finite slack, so each pays the buffer delay.
  EXPECT_EQ(input.moved_loads.size(), input.load_pins.size());
  EXPECT_GT(input.moved_pin_cap, 0.0f);
  EXPECT_GT(input.moved_wire_cap, 0.0f);
  ASSERT_NE(input.resized_cell, nullptr);
  EXPECT_TRUE(input.resized_cell->isBuffer());
}

TEST_F(TestSplitLoadMt, IsApplicableNeedsALargeFanout)
{
  Target target = makeSplitTarget();
  ASSERT_TRUE(target.estimator_context.has_value());
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  SplitLoadGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));

  // A driver with 8 or fewer loads is not split.
  EXPECT_TRUE(generator.isApplicable(target));
  target.fanout = 8;
  EXPECT_FALSE(generator.isApplicable(target));
}

TEST_F(TestSplitLoadMt, GenerateWrapsThePreparedSplit)
{
  Target target = makeSplitTarget();
  ASSERT_TRUE(target.estimator_context.has_value());
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  SplitLoadGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  generator.prepareInputs(target);
  ASSERT_NE(target.split_load_input, nullptr);

  // One candidate, which reconnects exactly the prepared loads.
  const std::vector<std::unique_ptr<MoveCandidate>> candidates
      = generator.generate(target);
  ASSERT_EQ(candidates.size(), 1u);
  const MoveImpact impact = candidates.front()->impact();
  EXPECT_EQ(impact.reconnect_pins, target.split_load_input->load_pins);

  // generate() reads nothing but the prepared split, so it can run on a
  // worker: a target holding only the split gets the same candidate.
  Target bare;
  bare.split_load_input = target.split_load_input;
  const std::vector<std::unique_ptr<MoveCandidate>> bare_candidates
      = generator.generate(bare);
  ASSERT_EQ(bare_candidates.size(), 1u);
  EXPECT_EQ(bare_candidates.front()->guardedSidePins(),
            candidates.front()->guardedSidePins());
}

TEST_F(TestSplitLoadMt, ApplyMovesTheLoadsOfTheSplit)
{
  Target target = makeSplitTarget();
  ASSERT_TRUE(target.estimator_context.has_value());
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  SplitLoadGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  generator.prepareInputs(target);
  ASSERT_NE(target.split_load_input, nullptr);
  const std::vector<std::unique_ptr<MoveCandidate>> candidates
      = generator.generate(target);
  ASSERT_EQ(candidates.size(), 1u);

  // The new buffer drives exactly the loads of the split.
  const MoveResult result = candidates.front()->apply();
  ASSERT_TRUE(result.accepted);
  ASSERT_EQ(result.touched_instances.size(), 1u);
  sta::Network* network = sta_->network();
  sta::Instance* buffer = result.touched_instances.front();
  std::vector<std::string> buffer_loads;
  std::unique_ptr<sta::InstancePinIterator> buffer_pins(
      network->pinIterator(buffer));
  while (buffer_pins->hasNext()) {
    const sta::Pin* pin = buffer_pins->next();
    if (!network->isDriver(pin)) {
      continue;
    }
    std::unique_ptr<sta::PinConnectedPinIterator> loads(
        network->connectedPinIterator(pin));
    while (loads->hasNext()) {
      const sta::Pin* load = loads->next();
      if (network->isLoad(load) && !network->isHierarchical(load)) {
        buffer_loads.push_back(pathName(load));
      }
    }
  }
  std::vector<std::string> moved;
  moved.reserve(target.split_load_input->load_pins.size());
  for (const sta::Pin* pin : target.split_load_input->load_pins) {
    moved.push_back(pathName(pin));
  }
  std::ranges::sort(buffer_loads);
  std::ranges::sort(moved);
  EXPECT_EQ(buffer_loads, moved);
}

// The split moves the far loads, so the target net loses the wire to them and
// the new net gains its own, both by the half perimeters of the pin boxes.
TEST_F(TestSplitLoadMt, PrepareInputsMeasuresWiresInBothDirections)
{
  placeInst("split_drv", 10000, 10000);
  for (int i = 0; i < kLoadCount; ++i) {
    // The first five loads move; they sit far up and right of the others.
    const bool moves = i < 5;
    const std::string load = "load" + std::to_string(i);
    placeInst(load.c_str(),
              (moves ? 40000 : 12000) + 1000 * i,
              (moves ? 90000 : 11000) + 2000 * i);
  }
  resizer_.updateParasiticsAndTiming();
  Target target = makeSplitTarget();
  ASSERT_TRUE(target.estimator_context.has_value());
  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  SplitLoadGenerator generator(
      makeGeneratorContext(resizer_, committer, run_config, policy_config));
  generator.prepareInputs(target);
  ASSERT_NE(target.split_load_input, nullptr);
  const SplitLoadInput& input = *target.split_load_input;
  ASSERT_EQ(input.load_pins.size(), 5u);

  // The box of the driver and the pins of net fan that `use_moved` selects.
  const sta::Network* network = sta_->network();
  const auto box = [&](const bool use_kept, const bool use_moved) {
    const odb::Point drvr = db_network_->location(target.driver_pin);
    odb::Rect rect(drvr, drvr);
    std::unique_ptr<sta::PinConnectedPinIterator> pins(
        network->connectedPinIterator(target.driver_pin));
    while (pins->hasNext()) {
      const sta::Pin* pin = pins->next();
      const bool moved
          = std::ranges::find(input.load_pins, pin) != input.load_pins.end();
      if (network->isLoad(pin) && !network->isHierarchical(pin)
          && (moved ? use_moved : use_kept)) {
        rect.merge(db_network_->location(pin));
      }
    }
    return rect;
  };
  const odb::Rect all_box = box(true, true);
  const odb::Rect kept_box = box(true, false);
  const odb::Rect moved_box = box(false, true);
  ASSERT_GT(all_box.dx(), kept_box.dx());
  ASSERT_GT(all_box.dy(), kept_box.dy());

  const double cap_per_dbu = 1.0e-10 * resizer_.dbuToMeters(1);
  const double saved
      = cap_per_dbu
        * (all_box.dx() + all_box.dy() - kept_box.dx() - kept_box.dy());
  const double moved_wire = cap_per_dbu * (moved_box.dx() + moved_box.dy());
  EXPECT_NEAR(input.target_wire_cap_saved, saved, 1e-3 * saved);
  EXPECT_NEAR(input.moved_wire_cap, moved_wire, 1e-3 * moved_wire);

  // The target trades the moved pins and their wire for one buffer input.
  const float pin_cap = db_network_->findLibertyCell("BUF_X1")
                            ->findLibertyPort("A")
                            ->capacitance();
  EXPECT_NEAR(input.moved_pin_cap, 5 * pin_cap, 1e-3 * pin_cap);
  sta::LibertyPort* buffer_in = nullptr;
  sta::LibertyPort* buffer_out = nullptr;
  input.resized_cell->bufferPorts(buffer_in, buffer_out);
  EXPECT_NEAR(input.target_load_delta,
              buffer_in->capacitance() - input.moved_pin_cap - saved,
              1e-3 * saved);
}

}  // namespace rsz
