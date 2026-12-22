// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/hold/HoldScorer.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "model/DelayModel.hh"
#include "move/CellSwap.hh"
#include "move/HoldBufferCandidate.hh"
#include "policy/hold/HoldSlowdownStrategy.hh"
#include "sta/Liberty.hh"

namespace rsz {

namespace {

// Floor on time denominators (~1 ps) so ratio penalties stay well-conditioned
// when a violation deficit or setup headroom approaches zero.
constexpr float kHoldMinTimeScale = 1.0e-12f;
// Converts positive max-corner driver output slew growth into downstream stage
// delay cost, matching DelayModel side-slew sensitivity.
constexpr float kDownstreamSlewDelayFactor = 0.3f;
// Floating-point slack/slew comparison noise floor (~1 fs).
constexpr float kSlackNoise = 1.0e-15f;
// Capacitance comparison noise floor (~1 zF = 1e-6 fF) for SI Farads.
constexpr float kCapNoise = 1.0e-21f;

// Weights for the unified minimal-perturbation cost divisor C_move >= 1.0.
constexpr float kHoldOverfixWeight = 0.5f;
constexpr float kHoldSetupHeadroomWeight = 0.5f;
constexpr float kHoldBufferBasePenalty = 0.5f;
constexpr float kHoldBufferCostScale = 3.0f;
constexpr float kHoldBufferInstOverhead = 0.15f;
constexpr float kHoldWireDetourWeight = 0.3f;
// Strictly secondary leakage/area tie-break for bufferless slowdown moves.
constexpr float kHoldSlowdownCostTieBreak = 0.01f;

Estimate makeRejected(const std::string_view reason,
                      const std::optional<float> raw_gain = std::nullopt)
{
  return {
      .legal = false,
      .score = raw_gain.value_or(0.0f),
      .raw_gain = raw_gain,
      .reason = reason,
  };
}

bool checkMaxCapLimit(const HoldMaxCornerCheck& check,
                      const HoldSlowdownCellLimits* limits,
                      std::string_view& reject_reason)
{
  if (limits == nullptr
      || check.scene_index >= limits->scene_max_cap_limits.size()) {
    return true;
  }
  const float cand_cap_limit = limits->scene_max_cap_limits[check.scene_index];
  if (cand_cap_limit > 0.0f) {
    const float new_cap_excess
        = std::max(0.0f, check.load_cap - cand_cap_limit);
    const float cap_tol = std::max(kCapNoise, 1.0e-6f * cand_cap_limit);
    if (new_cap_excess > check.current_cap_excess + cap_tol) {
      reject_reason = "max_cap_violation";
      return false;
    }
  }
  return true;
}

bool checkMaxSlewLimits(const HoldMaxCornerCheck& check,
                        const HoldSlowdownCellLimits* limits,
                        const float merged_out_slew,
                        std::string_view& reject_reason)
{
  float effective_driver_limit = check.driver_slew_limit;
  if (limits != nullptr
      && check.scene_index < limits->scene_max_slew_limits.size()) {
    const float cand_slew_limit
        = limits->scene_max_slew_limits[check.scene_index];
    if (cand_slew_limit > 0.0f
        && (effective_driver_limit <= 0.0f
            || cand_slew_limit < effective_driver_limit)) {
      effective_driver_limit = cand_slew_limit;
    }
  }
  if (effective_driver_limit > 0.0f) {
    const float base_excess
        = check.driver_slew_limit > 0.0f
              ? std::max(0.0f, check.current_sta_slew - check.driver_slew_limit)
              : 0.0f;
    const float new_excess
        = std::max(0.0f, merged_out_slew - effective_driver_limit);
    if (new_excess > base_excess + kSlackNoise) {
      reject_reason = "max_slew_violation";
      return false;
    }
  }
  if (std::isfinite(check.load_slew_drvr_cap)
      && merged_out_slew > check.load_slew_drvr_cap + kSlackNoise) {
    reject_reason = "load_slew_violation";
    return false;
  }
  return true;
}

struct AggregatedRelief
{
  float gross_relief{0.0f};
  float max_covered_deficit{0.0f};
  float min_setup_headroom{std::numeric_limits<float>::infinity()};
  std::unordered_set<const sta::Pin*> selected_set;
};

// Aggregate effective relief over deduplicated covered violating endpoints so
// shared-stem buffers covering K downstream endpoints score on the same
// per-endpoint scale as bufferless slowdown and downstream leaf buffers.
// Unmapped combinational siblings may piggyback on the shared buffer without
// inflating mapped endpoint relief.
AggregatedRelief aggregateSelectedLoadRelief(
    const std::vector<const HoldBufferLoadInfo*>& selected,
    const float added_min_delay,
    const bool allow_unmapped_fallback)
{
  AggregatedRelief out;
  out.selected_set.reserve(selected.size());
  std::vector<HoldCoveredEndpoint> unique_eps;
  std::unordered_map<const sta::Pin*, size_t> ep_indices;
  float fallback_relief = 0.0f;
  float fallback_max_deficit = 0.0f;
  for (const HoldBufferLoadInfo* load : selected) {
    out.min_setup_headroom
        = std::min(out.min_setup_headroom, load->setup_headroom);
    out.selected_set.insert(load->pin);
    if (load->covered_endpoints.empty()) {
      fallback_relief += std::min(load->hold_deficit, added_min_delay);
      fallback_max_deficit = std::max(fallback_max_deficit, load->hold_deficit);
      continue;
    }
    for (const HoldCoveredEndpoint& ep : load->covered_endpoints) {
      if (ep.pin == nullptr || ep.hold_deficit <= 0.0f) {
        continue;
      }
      const auto [it, inserted] = ep_indices.emplace(ep.pin, unique_eps.size());
      if (inserted) {
        unique_eps.push_back(ep);
      } else {
        unique_eps[it->second].hold_deficit
            = std::max(unique_eps[it->second].hold_deficit, ep.hold_deficit);
      }
    }
  }
  if (!unique_eps.empty()) {
    for (const HoldCoveredEndpoint& ep : unique_eps) {
      out.gross_relief += std::min(ep.hold_deficit, added_min_delay);
      out.max_covered_deficit
          = std::max(out.max_covered_deficit, ep.hold_deficit);
    }
  } else if (allow_unmapped_fallback) {
    out.gross_relief = fallback_relief;
    out.max_covered_deficit = fallback_max_deficit;
  }
  return out;
}

bool unbufferedSiblingsPassSetup(
    const HoldBufferInput& input,
    const float max_drvr_slowdown_max,
    const std::unordered_set<const sta::Pin*>& selected_set)
{
  if (input.allow_setup_violations || max_drvr_slowdown_max <= 0.0f) {
    return true;
  }
  for (const HoldBufferFanoutPin& fanout : input.fanout_pins) {
    if (fanout.pin == nullptr || selected_set.contains(fanout.pin)) {
      continue;
    }
    if (fanout.setup_headroom <= max_drvr_slowdown_max) {
      return false;
    }
  }
  return true;
}

// Model unbuffered sibling hold-slack regression caused by driver capacitance
// shedding onto the inserted buffer.  Returns std::nullopt when any unbuffered
// sibling drops below `input.side_slack_floor`; otherwise returns the total
// below-`input.hold_margin` sibling hold-TNS regression.
std::optional<float> evaluateUnbufferedSiblingSideLoss(
    const HoldBufferInput& input,
    const float max_drvr_speedup_min,
    const std::unordered_set<const sta::Pin*>& selected_set)
{
  float side_loss = 0.0f;
  if (max_drvr_speedup_min <= 0.0f || input.fanout_pins.empty()) {
    return side_loss;
  }
  for (const HoldBufferFanoutPin& fanout : input.fanout_pins) {
    if (fanout.pin == nullptr || selected_set.contains(fanout.pin)
        || !std::isfinite(fanout.hold_slack)) {
      continue;
    }
    const float slack_after = fanout.hold_slack - max_drvr_speedup_min;
    if (slack_after < input.side_slack_floor) {
      return std::nullopt;
    }
    const float loss = std::min(fanout.hold_slack, input.hold_margin)
                       - std::min(slack_after, input.hold_margin);
    side_loss += std::max(loss, 0.0f);
  }
  return side_loss;
}

}  // namespace

float computeHoldMoveScore(const HoldMoveScoreInput& in)
{
  if (!(in.effective_relief > 0.0f)) {
    return 0.0f;
  }

  const float deficit_denom
      = std::max(in.max_covered_deficit, kHoldMinTimeScale);
  const float overfix_ratio
      = std::max(0.0f, in.hold_gain - in.max_covered_deficit) / deficit_denom;
  const float overfix_penalty = kHoldOverfixWeight * std::log1p(overfix_ratio);

  const float setup_penalty = kHoldSetupHeadroomWeight
                              * std::clamp(in.setup_headroom_ratio, 0.0f, 1.0f);

  float base_cost = 1.0f;
  if (in.buffer_count > 0) {
    const float buf_count_f = static_cast<float>(in.buffer_count);
    const float area_cost = buf_count_f * std::max(in.buffer_area_ratio, 0.0f);
    // Scale buffer cost proportionally to silicon area + per-instance overhead
    // so bufferless slowdown outscores avoidable buffers and larger, lower
    // delay/area buffers cannot outscore compact primary cells.
    const float scaled_buf_cost
        = kHoldBufferCostScale
          * (kHoldBufferInstOverhead * buf_count_f + area_cost);
    base_cost = std::max(1.0f + kHoldBufferBasePenalty, scaled_buf_cost);
  }

  const float detour_penalty
      = kHoldWireDetourWeight
        * std::log1p(std::max(0.0f, in.wire_detour_ratio));

  const float cost_divisor
      = base_cost + overfix_penalty + setup_penalty + detour_penalty;
  const float tie_break
      = 1.0f
        + kHoldSlowdownCostTieBreak * std::clamp(in.cost_savings, 0.0f, 1.0f);
  return (in.effective_relief / cost_divisor) * tie_break;
}

HoldScorer::MaxCornerResult HoldScorer::checkSlowdownMaxCorner(
    const CellSwapCandidate& candidate) const
{
  MaxCornerResult result;
  const HoldSlowdownInput* input = candidate.target().hold_slowdown_input.get();
  const std::optional<EstimatorContext>& est_ctx
      = candidate.target().estimator_context;
  if (input == nullptr || !est_ctx.has_value()) {
    result.reject_reason = "missing_hold_slowdown_input";
    return result;
  }

  const sta::LibertyCell* cand_cell = candidate.candidateCell();
  const HoldSlowdownCellLimits* limits = slowdown_cache_.findLimits(
      cand_cell, est_ctx->target().arc.outputPort()->name());

  std::vector<std::pair<float, float>> arc_deltas;
  for (const HoldMaxCornerCheck& check : input->max_checks) {
    if (!checkMaxCapLimit(check, limits, result.reject_reason)) {
      return result;
    }
    if (check.arcs.empty()) {
      continue;
    }

    arc_deltas.clear();
    arc_deltas.reserve(check.arcs.size());
    float merged_out_slew = 0.0f;
    for (const HoldMaxArcCheck& arc_check : check.arcs) {
      const std::optional<DelayModel::ArcTiming> cand_timing
          = DelayModel::findArcDelayAndSlew(
              arc_check.arc, arc_check.input_slew, check.load_cap, cand_cell);
      if (!cand_timing.has_value()) {
        result.reject_reason = "missing_max_arc";
        return result;
      }
      const float arc_out_slew
          = std::max(0.0f, cand_timing->output_slew + check.slew_bias);
      merged_out_slew = std::max(merged_out_slew, arc_out_slew);
      arc_deltas.emplace_back(
          cand_timing->delay - arc_check.current_model_delay,
          arc_check.setup_headroom);
    }

    if (!checkMaxSlewLimits(
            check, limits, merged_out_slew, result.reject_reason)) {
      return result;
    }

    const float slew_growth
        = std::max(0.0f, merged_out_slew - check.current_sta_slew);
    for (const auto& [delay_delta, setup_headroom] : arc_deltas) {
      const float est_setup_cost = std::max(
          0.0f, delay_delta + kDownstreamSlewDelayFactor * slew_growth);
      result.max_setup_cost = std::max(result.max_setup_cost, est_setup_cost);
      if (est_setup_cost <= 0.0f) {
        continue;
      }
      if (!input->allow_setup_violations && est_setup_cost >= setup_headroom) {
        result.reject_reason = "setup_headroom_exceeded";
        return result;
      }
      result.min_remaining_setup_headroom = std::min(
          result.min_remaining_setup_headroom, setup_headroom - est_setup_cost);
      if (!input->allow_setup_violations && std::isfinite(setup_headroom)) {
        const float denom = std::max(setup_headroom, kHoldMinTimeScale);
        result.max_setup_headroom_ratio
            = std::max(result.max_setup_headroom_ratio, est_setup_cost / denom);
      }
    }
  }
  result.legal = true;
  return result;
}

float HoldScorer::slowdownRemainingSetupHeadroom(
    const CellSwapCandidate& candidate) const
{
  return checkSlowdownMaxCorner(candidate).min_remaining_setup_headroom;
}

Estimate HoldScorer::score(const CellSwapCandidate& candidate) const
{
  const std::optional<EstimatorContext>& est_ctx
      = candidate.target().estimator_context;
  const HoldSlowdownInput* input = candidate.target().hold_slowdown_input.get();
  if (!est_ctx.has_value() || input == nullptr) {
    return makeRejected(failReasonName(FailReason::kMissingCurrentTimingArc));
  }
  const DelayEstimate delay_est
      = DelayModel::estimate(*est_ctx, candidate.candidateCell());
  if (!delay_est.legal) {
    if (delay_est.reason == FailReason::kEstimateNonImproving) {
      return makeRejected(failReasonName(delay_est.reason),
                          delay_est.arrival_impr);
    }
    return makeRejected(failReasonName(delay_est.reason));
  }

  const float path_hold_gain = delay_est.arrival_impr;
  if (path_hold_gain <= 0.0f) {
    return makeRejected(failReasonName(FailReason::kEstimateNonImproving),
                        path_hold_gain);
  }

  float gross_relief = 0.0f;
  float max_covered_deficit = 0.0f;
  if (!input->covered_endpoints.empty()) {
    for (const HoldCoveredEndpoint& ep : input->covered_endpoints) {
      if (ep.hold_deficit > 0.0f) {
        gross_relief += std::min(path_hold_gain, ep.hold_deficit);
        max_covered_deficit = std::max(max_covered_deficit, ep.hold_deficit);
      }
    }
  } else {
    gross_relief = std::min(path_hold_gain, input->hold_deficit);
    max_covered_deficit = input->hold_deficit;
  }
  if (gross_relief <= 0.0f) {
    return makeRejected("no_hold_deficit", path_hold_gain);
  }
  // Subtract aggregate fanin side_loss once after summing per-endpoint relief
  // (it is a single move-level TNS cost, not a reduction in path_hold_gain).
  const float effective_relief = gross_relief - delay_est.side_loss;
  if (effective_relief <= 0.0f) {
    return makeRejected("side_loss_non_improving", path_hold_gain);
  }

  const MaxCornerResult max_res = checkSlowdownMaxCorner(candidate);
  if (!max_res.legal) {
    return makeRejected(max_res.reject_reason, path_hold_gain);
  }

  const float score = computeHoldMoveScore({
      .effective_relief = effective_relief,
      .hold_gain = path_hold_gain,
      .max_covered_deficit = max_covered_deficit,
      .setup_headroom_ratio = max_res.max_setup_headroom_ratio,
      .cost_savings = slowdown_cache_.costSavings(candidate.currentCell(),
                                                  candidate.candidateCell()),
  });
  return {
      .legal = true,
      .score = score,
      .raw_gain = path_hold_gain,
      .reason = failReasonName(FailReason::kEstimateLegal),
      .side_loss = delay_est.side_loss > 0.0f
                       ? std::optional<float>(delay_est.side_loss)
                       : std::nullopt,
      .slack_cost = max_res.max_setup_cost,
  };
}

Estimate HoldScorer::score(const HoldBufferCandidate& candidate) const
{
  const HoldBufferCellModel* tier = candidate.tierModel();
  const HoldBufferPlan& plan = candidate.plan();
  if (tier == nullptr || tier->buffer_cell == nullptr) {
    return makeRejected(failReasonName(FailReason::kInvalidBufferInsertion));
  }
  if (!plan.reject_reason.empty()) {
    return makeRejected(plan.reject_reason);
  }

  const HoldBufferInput& input = candidate.input();
  const HoldBufferChainEval& eval = plan.eval;
  const AggregatedRelief relief = aggregateSelectedLoadRelief(
      plan.selected_loads,
      eval.added_min_delay,
      /*allow_unmapped_fallback=*/
      candidate.target().hold_load_endpoints.empty());
  if (relief.gross_relief <= 0.0f) {
    return makeRejected(failReasonName(FailReason::kEstimateNonImproving));
  }

  if (!unbufferedSiblingsPassSetup(
          input, eval.max_drvr_slowdown_max, relief.selected_set)) {
    return makeRejected("unbuffered_sibling_setup_violation");
  }

  const std::optional<float> side_loss_opt = evaluateUnbufferedSiblingSideLoss(
      input, eval.max_drvr_speedup_min, relief.selected_set);
  if (!side_loss_opt.has_value()) {
    return makeRejected(failReasonName(FailReason::kSideSlackFloorViolation));
  }
  const float side_loss = *side_loss_opt;
  const float effective_relief = relief.gross_relief - side_loss;
  if (effective_relief <= 0.0f) {
    return makeRejected("side_loss_non_improving");
  }

  float setup_ratio = 0.0f;
  if (!input.allow_setup_violations
      && std::isfinite(relief.min_setup_headroom)) {
    setup_ratio = eval.total_max_delay
                  / std::max(relief.min_setup_headroom, kHoldMinTimeScale);
  }
  const float score = computeHoldMoveScore({
      .effective_relief = effective_relief,
      .hold_gain = eval.added_min_delay,
      .max_covered_deficit = relief.max_covered_deficit,
      .setup_headroom_ratio = setup_ratio,
      .buffer_count = candidate.bufferCount(),
      .buffer_area_ratio = tier->area_ratio,
      .wire_detour_ratio = eval.wire_detour_ratio,
  });
  return {
      .legal = true,
      .score = score,
      .raw_gain = eval.added_min_delay,
      .reason = failReasonName(FailReason::kEstimateLegal),
      .side_loss
      = side_loss > 0.0f ? std::optional<float>(side_loss) : std::nullopt,
      .slack_cost = eval.total_max_delay,
  };
}

}  // namespace rsz
