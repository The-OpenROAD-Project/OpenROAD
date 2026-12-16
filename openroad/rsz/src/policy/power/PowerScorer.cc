// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/power/PowerScorer.hh"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string_view>
#include <vector>

#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "estimator/PowerEstimator.hh"
#include "estimator/SequentialTimingEstimator.hh"
#include "estimator/TimingEstimator.hh"
#include "move/CellSwap.hh"
#include "policy/power/VtBudget.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/PortDirection.hh"

namespace rsz {

namespace {

// Floor on the slack cost, so that free swaps rank first without dividing by
// zero.
constexpr float kMinPowerSwapCost = 1e-15f;

Estimate rejectedPowerSwap(const std::string_view reason)
{
  return {.legal = false, .reason = reason};
}

void outputCapLimit(const sta::LibertyPort* port,
                    const sta::MinMax* max,
                    float& limit,
                    bool& exists)
{
  port->capacitanceLimit(max, limit, exists);
  if (!exists && port->direction()->isAnyOutput()) {
    port->libertyLibrary()->defaultMaxCapacitance(limit, exists);
  }
}

bool breaksOutputCapLimit(const sta::LibertyPort* cur_port,
                          const sta::LibertyPort* new_port,
                          const float load_cap,
                          const sta::MinMax* max)
{
  float cap_limit = 0.0f;
  float new_cap_limit = 0.0f;
  bool cap_exists = false;
  bool new_cap_exists = false;
  outputCapLimit(cur_port, max, cap_limit, cap_exists);
  outputCapLimit(new_port, max, new_cap_limit, new_cap_exists);
  return new_cap_exists && load_cap > new_cap_limit
         && (!cap_exists || new_cap_limit < cap_limit);
}

bool breaksTargetOutputSlew(const SlewHeadroom::Output& out,
                            const DelayStageState& stage,
                            const float new_slew,
                            const OppositeRfChange& opposite,
                            const float slew_limit,
                            const bool slew_exists)
{
  const float slew_growth = new_slew - stage.current_slew;
  if (slew_growth > 0.0f && slew_growth > out.slew_margin) {
    return true;
  }
  if (slew_exists && new_slew > slew_limit && new_slew > stage.current_slew) {
    return true;
  }
  return opposite.slew_delta > 0.0f
         && (opposite.slew_delta > out.slew_margin
             || (slew_exists && opposite.output_slew > slew_limit));
}

bool breaksSideOutputSlew(const SlewHeadroom::Output& out,
                          const sta::LibertyPort* cur_port,
                          const sta::LibertyPort* new_port,
                          const float slew_limit,
                          const bool slew_exists)
{
  if (out.current_slew <= 0.0f) {
    return false;
  }
  const float cur_res = cur_port->driveResistance();
  const float new_res = new_port->driveResistance();
  if (cur_res <= 0.0f || new_res <= cur_res) {
    return false;
  }
  const float est_slew = out.current_slew * (new_res / cur_res);
  const float slew_growth = est_slew - out.current_slew;
  return slew_growth > out.slew_margin
         || (slew_exists && est_slew > slew_limit);
}

}  // namespace

PowerScorer::PowerScorer(Resizer& resizer,
                         const PowerEstimator& power_estimator,
                         const VtBudgetCounts& vt_budget,
                         const PowerSwapLimits& limits,
                         const SlewHeadroomMap& slew_headroom)
    : resizer_(resizer),
      power_estimator_(power_estimator),
      vt_budget_(vt_budget),
      limits_(limits),
      slew_headroom_(slew_headroom)
{
}

Estimate PowerScorer::score(const CellSwapCandidate& candidate) const
{
  const Target& target = candidate.target();
  // A slower cell is non-improving to the estimator; only its other rejects
  // stop the swap.
  if (!target.estimator_context.has_value()) {
    return rejectedPowerSwap("missing_estimator_context");
  }
  sta::LibertyCell* replacement = candidate.candidateCell();
  const EstimatorContext& context = *target.estimator_context;
  std::vector<StageEvaluation> trace;
  const DelayEstimate delay_est
      = TimingEstimator::estimate(context, replacement, &trace);
  if (delay_est.reason != FailReason::kEstimateLegal
      && delay_est.reason != FailReason::kEstimateNonImproving) {
    return rejectedPowerSwap(failReasonName(delay_est.reason));
  }

  static const SlewHeadroom kEmptyHeadroom{};
  const auto headroom_it = slew_headroom_.find(target.driver_pin);
  const SlewHeadroom& slew_headroom = headroom_it != slew_headroom_.end()
                                          ? headroom_it->second
                                          : kEmptyHeadroom;

  // The estimate follows the path's output transition.  The swap slows the
  // other one too, which spends the target's slack past the gap between their
  // slacks and may grow opposite-RF output slew.
  float cost = std::max(-delay_est.arrival_impr, 0.0f);
  const DelayStageState& stage = context.target();
  const sta::LibertyCell* scene_cell
      = replacement->sceneCell(stage.arc.scene, stage.arc.min_max);
  const std::optional<OppositeRfChange> opposite
      = scene_cell != nullptr ? oppositeRfChange(context, scene_cell)
                              : std::nullopt;
  if (scene_cell != nullptr
      && breaksDrvLimits(context,
                         scene_cell,
                         slew_headroom,
                         trace,
                         opposite.value_or(OppositeRfChange{}))) {
    return rejectedPowerSwap("power_drv_limit");
  }
  if (opposite.has_value() && std::isfinite(context.opposite_rf_slack)) {
    const float gap = std::max(
        context.opposite_rf_slack - sta::delayAsFloat(target.slack), 0.0f);
    cost = std::max(cost, opposite->delay_delta - gap);
  }
  Estimate estimate{.legal = true, .raw_gain = delay_est.arrival_impr};
  if (target.sequential_timing_estimator != nullptr) {
    // Every timing point of the cell (data-input setup checks and launched
    // paths) must stay at or above the setup floor, and its worst setup drop
    // is the slack the swap spends when larger than the target's own.
    const SequentialTimingEstimator::Result side
        = target.sequential_timing_estimator->estimateWithSetupFloor(
            replacement, limits_.setup_floor);
    if (!side.legal) {
      return rejectedPowerSwap(side.reason);
    }
    estimate.sequential_penalty = std::max(-side.worst_gain - cost, 0.0f);
    cost += *estimate.sequential_penalty;
  }
  if (delay_est.side_paths_evaluated > 0) {
    estimate.side_loss = delay_est.side_loss;
    cost += delay_est.side_loss;
  }

  const float slack = sta::delayAsFloat(target.slack) - limits_.setup_floor;
  if (cost > limits_.slack_ratio * slack) {
    return rejectedPowerSwap(kBudgetReason);
  }
  const float power_gain
      = vt_budget_.lowering()
            ? 0.0f
            : power_estimator_.gain(candidate.inst(), replacement);
  estimate.slack_cost = cost;
  estimate.score = (limits_.cheapest_first ? 1.0f : power_gain)
                   / std::max(cost, kMinPowerSwapCost);
  estimate.reason = failReasonName(FailReason::kEstimateLegal);
  return estimate;
}

bool PowerScorer::breaksDrvLimits(const EstimatorContext& context,
                                  const sta::LibertyCell* new_cell,
                                  const SlewHeadroom& slew_headroom,
                                  const std::vector<StageEvaluation>& trace,
                                  const OppositeRfChange& opposite) const
{
  const sta::LibertyCell* cur_cell = context.target().arc.currentCell();
  if (cur_cell == nullptr || new_cell == nullptr
      || context.target_stage_index >= trace.size()) {
    return false;
  }
  return breaksOutputDrvLimits(
             context, cur_cell, new_cell, slew_headroom, trace, opposite)
         || breaksFaninSlewLimits(cur_cell, new_cell, slew_headroom);
}

bool PowerScorer::breaksOutputDrvLimits(
    const EstimatorContext& context,
    const sta::LibertyCell* cur_cell,
    const sta::LibertyCell* new_cell,
    const SlewHeadroom& slew_headroom,
    const std::vector<StageEvaluation>& trace,
    const OppositeRfChange& opposite) const
{
  const DelayStageState& stage = context.target();
  const sta::LibertyPort* target_port = stage.arc.outputPort();
  const sta::MinMax* max = sta::MinMax::max();
  const float target_new_slew = trace[context.target_stage_index].output_slew;

  for (const SlewHeadroom::Output& out : slew_headroom.outputs) {
    const sta::LibertyPort* cur_port = cur_cell->findLibertyPort(out.port);
    const sta::LibertyPort* new_port = new_cell->findLibertyPort(out.port);
    if (cur_port == nullptr || new_port == nullptr) {
      continue;
    }
    const bool is_target
        = target_port != nullptr && out.port == target_port->name();
    const float load_cap = is_target ? stage.load_cap : out.load_cap;
    if (breaksOutputCapLimit(cur_port, new_port, load_cap, max)) {
      return true;
    }

    float slew_limit = 0.0f;
    bool slew_exists = false;
    resizer_.sta()->findSlewLimit(
        new_port, stage.arc.scene, max, slew_limit, slew_exists);
    if (is_target) {
      if (breaksTargetOutputSlew(
              out, stage, target_new_slew, opposite, slew_limit, slew_exists)) {
        return true;
      }
    } else if (breaksSideOutputSlew(
                   out, cur_port, new_port, slew_limit, slew_exists)) {
      return true;
    }
  }
  return false;
}

bool PowerScorer::breaksFaninSlewLimits(const sta::LibertyCell* cur_cell,
                                        const sta::LibertyCell* new_cell,
                                        const SlewHeadroom& slew_headroom) const
{
  // The fanin driver's slew grows about with its load.
  for (const SlewHeadroom::Fanin& fanin : slew_headroom.fanins) {
    const sta::LibertyPort* input = cur_cell->findLibertyPort(fanin.port);
    const sta::LibertyPort* new_input = new_cell->findLibertyPort(fanin.port);
    if (input == nullptr || new_input == nullptr || fanin.load_cap <= 0.0f) {
      continue;
    }
    const float added = new_input->capacitance() - input->capacitance();
    if (added > 0.0f
        && (fanin.load_cap + added) / fanin.load_cap > fanin.headroom) {
      return true;
    }
  }
  return false;
}

}  // namespace rsz
