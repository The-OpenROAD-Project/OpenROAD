// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/setup/SetupScorer.hh"

#include <algorithm>
#include <optional>
#include <string_view>

#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "estimator/SequentialTimingEstimator.hh"
#include "estimator/TimingEstimator.hh"
#include "move/CellSwap.hh"
#include "move/RebufferCandidate.hh"
#include "move/SizeDownFanoutCandidate.hh"
#include "move/SplitLoadCandidate.hh"
#include "move/SwapPinsCandidate.hh"
#include "move/UnbufferCandidate.hh"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"

namespace rsz {

namespace {

Estimate makeRejectedEstimate(const std::string_view reason,
                              const std::optional<float> raw_gain
                              = std::nullopt)
{
  return {
      .legal = false,
      .score = raw_gain.value_or(0.0f),
      .raw_gain = raw_gain,
      .reason = reason,
  };
}

// Only a positive score pays the cost: dividing a negative score by a divisor
// of at least 1 would pull it toward zero and rank a costlier move higher.
float costScaled(const float score, const float cost_divisor)
{
  return score > 0.0f ? score / cost_divisor : score;
}

// The estimate of a flip-flop swap, which the sequential model scores, before
// the candidate's cost scaling; nullopt for any other target.
std::optional<Estimate> sequentialSwapEstimate(
    const Target& target,
    const sta::LibertyCell* replacement)
{
  const SequentialTimingEstimator* estimator
      = target.sequential_timing_estimator.get();
  if (estimator == nullptr) {
    return std::nullopt;
  }

  // The score is the rise of the cell's worst setup slack or, when larger, the
  // target's own gain bounded by the summed slack below margin over its timing
  // points; the target's own gain less the score is what the cell's other
  // timing points cost it, or, when negative, what they add.
  const SequentialTimingEstimator::Result swap
      = estimator->estimate(replacement);
  Estimate estimate{
      .legal = swap.legal,
      .score = swap.gain,
      .raw_gain = swap.target_gain,
      .reason = swap.reason,
      .sequential_penalty = swap.target_gain - swap.gain,
  };
  if (swap.legal && estimate.score <= 0.0f) {
    estimate.legal = false;
    estimate.reason = "sequential_non_improving";
  }
  return estimate;
}

// The fanin side paths' cost of a cell swap, charged against the own-path gain
// of delay_est.  Updates estimate's side loss and score (the adjusted gain)
// and rejects it once the gain is gone.
void chargeCellSwapSideCosts(const DelayEstimate& delay_est, Estimate& estimate)
{
  float adjusted_gain = delay_est.arrival_impr;
  if (delay_est.side_paths_evaluated > 0) {
    estimate.side_loss = delay_est.side_loss;
    adjusted_gain -= delay_est.side_loss;
    estimate.score = adjusted_gain;
    if (adjusted_gain <= 0.0f) {
      estimate.legal = false;
      estimate.reason = "side_loss_non_improving";
      estimate.tail_admissible = delay_est.arrival_impr > 0.0f;
    }
  }
}

}  // namespace

Estimate SetupScorer::score(const CellSwapCandidate& candidate) const
{
  const sta::LibertyCell* replacement = candidate.candidateCell();
  const float cost_divisor = candidate.costDivisor();
  if (std::optional<Estimate> estimate
      = sequentialSwapEstimate(candidate.target(), replacement)) {
    estimate->score = costScaled(estimate->score, cost_divisor);
    return *estimate;
  }

  const std::optional<EstimatorContext>& context
      = candidate.target().estimator_context;
  if (!context.has_value()) {
    return makeRejectedEstimate("missing_estimator_context");
  }
  const DelayEstimate delay_est
      = TimingEstimator::estimate(*context, replacement);
  if (!delay_est.legal) {
    if (candidate.type() == MoveType::kSizeUp) {
      // The opposite-transition reject carries the target gain in its score.
      return {
          .legal = false,
          .score = costScaled(delay_est.arrival_impr, cost_divisor),
          .raw_gain = delay_est.reason == FailReason::kEstimateNonImproving
                          ? std::optional<float>(delay_est.arrival_impr)
                          : std::nullopt,
          .reason = failReasonName(delay_est.reason),
          .tail_admissible = delay_est.reason == FailReason::kDualRfNonImproving
                             && delay_est.arrival_impr > 0.0f,
      };
    }
    // Preserve the computed score for non-improving VT swaps so policy ranking
    // can still compare rejected candidates consistently.
    if (delay_est.reason == FailReason::kEstimateNonImproving) {
      Estimate rejected = makeRejectedEstimate(failReasonName(delay_est.reason),
                                               delay_est.arrival_impr);
      rejected.score = costScaled(rejected.score, cost_divisor);
      return rejected;
    }
    return makeRejectedEstimate(failReasonName(delay_est.reason));
  }

  Estimate estimate{
      .legal = true,
      .raw_gain = delay_est.arrival_impr,
      .reason = failReasonName(FailReason::kEstimateLegal),
  };
  estimate.score = delay_est.arrival_impr;
  chargeCellSwapSideCosts(delay_est, estimate);
  estimate.score = costScaled(estimate.score, cost_divisor);
  return estimate;
}

Estimate SetupScorer::score(const RebufferCandidate& candidate) const
{
  // Score the same topology that apply() commits.  Side loads moved behind
  // new buffers pay their negative-region slack loss out of the target gain.
  if (!candidate.target().estimator_context.has_value()) {
    return {.legal = false, .reason = "missing_estimator_context"};
  }
  const EstimatorContext& estimator_context
      = *candidate.target().estimator_context;
  const DelayEstimate delay_est
      = TimingEstimator::estimateBufferTreeWithSidePaths(
          estimator_context, candidate.plan(), candidate.sideContexts());
  const float raw_score = delay_est.arrival_impr - delay_est.side_loss;
  Estimate estimate{.reason = failReasonName(delay_est.reason)};
  estimate.score = raw_score;
  if (delay_est.side_paths_evaluated > 0) {
    estimate.side_loss = delay_est.side_loss;
  }

  // An estimator reject keeps its own gain only when it computed one.
  if (!delay_est.legal) {
    if (delay_est.reason == FailReason::kEstimateNonImproving
        || delay_est.reason == FailReason::kSideSlackFloorViolation) {
      estimate.raw_gain = delay_est.arrival_impr;
    }
    return estimate;
  }

  // The side loss or the score floor can still reject a legal estimate; a
  // positive own gain stays admissible in the WNS tail.
  estimate.raw_gain = delay_est.arrival_impr;
  if (raw_score <= 0.0f || raw_score < policy_config_.rebuffer_mt_min_score) {
    estimate.reason
        = raw_score <= 0.0f ? "side_loss_non_improving" : "min_score";
    estimate.tail_admissible = delay_est.arrival_impr > 0.0f;
    return estimate;
  }

  estimate.legal = true;
  return estimate;
}

Estimate SetupScorer::score(const SplitLoadCandidate& candidate) const
{
  if (!candidate.target().estimator_context.has_value()) {
    return {.legal = false, .reason = "missing_estimator_context"};
  }
  const EstimatorContext& context = *candidate.target().estimator_context;
  const DelayStageState& stage = context.target();
  const SplitLoadInput& input = candidate.input();

  // The path gain: the target driver sheds the moved loads.
  DelayEstimate delay_est
      = TimingEstimator::estimateLoadChange(context, input.target_load_delta);
  if (!delay_est.legal) {
    return {
        .legal = false,
        .score = delay_est.arrival_impr,
        .raw_gain = delay_est.reason == FailReason::kEstimateNonImproving
                        ? std::optional<float>(delay_est.arrival_impr)
                        : std::nullopt,
        .reason = failReasonName(delay_est.reason),
    };
  }

  // The moved loads arrive through the faster driver and the new buffer.
  float driver_delay = 0.0f;
  float buffer_delay = 0.0f;
  if (!TimingEstimator::findArcDelay(
          stage.arc,
          stage.input_slew,
          std::max(stage.load_cap + input.target_load_delta, 0.0f),
          stage.arc.currentCell(),
          driver_delay)
      || !TimingEstimator::findBufferDelay(
          context,
          input.resized_cell,
          stage.current_slew,
          input.moved_pin_cap + input.moved_wire_cap,
          buffer_delay)) {
    return {
        .legal = false,
        .reason = failReasonName(FailReason::kMissingBufferTimingArc),
    };
  }

  const float moved_delta
      = driver_delay - stage.current_model_delay + buffer_delay;
  TimingEstimator::chargeMovedLoads(
      context, input.moved_loads, moved_delta, delay_est);

  const float gain = delay_est.arrival_impr - delay_est.side_loss;
  Estimate estimate{
      .legal = delay_est.legal && gain > 0.0f,
      .raw_gain = delay_est.arrival_impr,
      .reason = failReasonName(delay_est.reason),
      .side_loss = delay_est.side_loss,
  };
  estimate.score = gain;
  if (delay_est.legal && gain <= 0.0f) {
    estimate.reason = "side_loss_non_improving";
    estimate.tail_admissible = delay_est.arrival_impr > 0.0f;
  }

  return estimate;
}

Estimate SetupScorer::score(const SwapPinsCandidate& candidate) const
{
  const SwapPinsInput& input = candidate.input();
  const SwapPinsInput::Equivalent& swap = candidate.swap();
  const float gain = input.input_delay - swap.delay;
  if (swap.pin == nullptr) {
    const bool legal = gain > 0.0f;
    return {
        .legal = legal,
        .score = gain,
        .raw_gain = gain,
        .reason = failReasonName(legal ? FailReason::kEstimateLegal
                                       : FailReason::kEstimateNonImproving),
    };
  }

  // The displaced signal loses what the critical signal gains.  Charge only
  // the part below zero slack, and reject a fall below the side slack floor.
  if (!candidate.target().estimator_context.has_value()) {
    return {.legal = false, .reason = "missing_estimator_context"};
  }
  const EstimatorContext& context = *candidate.target().estimator_context;
  const float victim_after = swap.slack - gain;
  const float side_loss
      = context.fanin_side_loss_weight
        * (std::min(swap.slack, 0.0f) - std::min(victim_after, 0.0f));
  const float adjusted_gain = gain - side_loss;
  Estimate estimate{
      .legal = adjusted_gain > 0.0f,
      .raw_gain = gain,
      .reason = failReasonName(FailReason::kEstimateLegal),
      .side_loss = side_loss,
  };
  estimate.score = adjusted_gain;
  if (gain <= 0.0f) {
    estimate.legal = false;
    estimate.reason = failReasonName(FailReason::kEstimateNonImproving);
  } else if (victim_after < context.sideSlackFloor(gain)) {
    estimate.legal = false;
    estimate.reason = failReasonName(FailReason::kSideSlackFloorViolation);
  } else if (!estimate.legal) {
    estimate.reason = "side_loss_non_improving";
    estimate.tail_admissible = true;
  }

  return estimate;
}

Estimate SetupScorer::score(const UnbufferCandidate& candidate) const
{
  if (!candidate.target().unbuffer_gain.has_value()) {
    return {.legal = false, .reason = "missing_unbuffer_gain"};
  }
  const float gain = *candidate.target().unbuffer_gain;
  return {
      .legal = true,
      .score = gain,
      .raw_gain = gain,
      .reason = failReasonName(FailReason::kEstimateLegal),
  };
}

Estimate SetupScorer::score(const SizeDownFanoutCandidate& candidate) const
{
  const SizeDownFanoutLoad& load = candidate.load();
  if (!candidate.target().estimator_context.has_value()
      || !load.step_down.target_load_delta.has_value()) {
    return {.legal = false, .reason = "missing_estimator_context"};
  }
  const DelayEstimate delay_est = TimingEstimator::estimateLoadChange(
      *candidate.target().estimator_context, *load.step_down.target_load_delta);
  Estimate estimate{
      .legal = delay_est.legal,
      .raw_gain
      = delay_est.legal || delay_est.reason == FailReason::kEstimateNonImproving
            ? std::optional<float>(delay_est.arrival_impr)
            : std::nullopt,
      .reason = failReasonName(delay_est.reason),
  };
  estimate.score = delay_est.arrival_impr;
  return estimate;
}

}  // namespace rsz
