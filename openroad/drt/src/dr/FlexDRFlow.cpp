// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>

#include "dr/FlexDR.h"
#include "frBaseTypes.h"
#include "utl/Logger.h"

namespace drt {

namespace {

const char* ripupModeName(const RipUpMode mode)
{
  switch (mode) {
    case RipUpMode::DRC:
      return "DRC";
    case RipUpMode::ALL:
      return "ALL";
    case RipUpMode::NEARDRC:
      return "NEARDRC";
    case RipUpMode::INCR:
      return "INCR";
    case RipUpMode::VIASWAP:
      return "VIASWAP";
  }
  return "UNKNOWN";
}

void logStrategySelection(utl::Logger* logger,
                          const int iter,
                          const int num_violations,
                          const char* rule,
                          const FlexDR::SearchRepairArgs& args)
{
  if (logger == nullptr) {
    return;
  }
  debugPrint(logger,
             utl::DRT,
             "strategy",
             1,
             "iter {}: rule={} drvs={} size={} offset={} mazeEndIter={} "
             "drcCost={} markerCost={} fixedShapeCost={} decay={:.3f} "
             "ripupMode={} followGuide={}",
             iter,
             rule,
             num_violations,
             args.size,
             args.offset,
             args.mazeEndIter,
             args.workerDRCCost,
             args.workerMarkerCost,
             args.workerFixedShapeCost,
             args.workerMarkerDecay,
             ripupModeName(args.ripupMode),
             args.followGuide);
}

void logStrategyStop(utl::Logger* logger,
                     const int iter,
                     const int num_violations,
                     const char* reason)
{
  if (logger == nullptr) {
    return;
  }
  debugPrint(logger,
             utl::DRT,
             "strategy",
             1,
             "iter {}: rule={} drvs={} (stop)",
             iter,
             reason,
             num_violations);
}

}  // namespace

void FlexDRFlow::configure(const frUInt4 shape_cost,
                           const frUInt4 marker_cost,
                           const bool has_unidir_layer,
                           const bool adaptive_enabled)
{
  shape_cost_ = shape_cost;
  marker_cost_ = marker_cost;
  has_unidir_layer_ = has_unidir_layer;
  adaptive_enabled_ = adaptive_enabled;
  default_strategy_ = FlexDR::strategy(shape_cost_, marker_cost_);

  current_state_ = State::OPTIMIZATION;
  last_iteration_effective_ = true;
  fixing_max_spacing_ = false;
  stubborn_flow_violation_threshold_ = STUBBORN_FLOW_VIOLATION_THRESHOLD;
  last_args_ = {};
  unidir_table_idx_ = kUnidirFirstDrcRow;
  last_rule_ = "unknown";

  history_args_.clear();
  history_drvs_.clear();
  history_args_.reserve(default_strategy_.size());
  history_drvs_.reserve(default_strategy_.size());
}

int FlexDRFlow::maxIterations() const
{
  return static_cast<int>(default_strategy_.size());
}

int FlexDRFlow::countStagnantSteps() const
{
  // State::SKIP iterations are intentionally counted as stagnant steps:
  // SKIP means GUIDES and STUBBORN were both ineffective with the current
  // args, so advancing stagnant_steps is what drives nextArgs() to escalate
  // to new args and exit SKIP.
  int stagnant_steps = 0;
  for (int i = static_cast<int>(history_drvs_.size()) - 1; i > 0; --i) {
    if (history_drvs_[i] >= history_drvs_[i - 1]) {
      ++stagnant_steps;
    } else {
      break;
    }
  }
  return stagnant_steps;
}

int FlexDRFlow::previousDrvs(const int fallback_drvs) const
{
  if (history_drvs_.size() >= 2) {
    return history_drvs_[history_drvs_.size() - 2];
  }
  return fallback_drvs;
}

int FlexDRFlow::lastSuccessfulWindowSize() const
{
  const int n
      = static_cast<int>(std::min(history_drvs_.size(), history_args_.size()));
  for (int i = n - 1; i > 0; --i) {
    if (history_drvs_[i] < history_drvs_[i - 1]
        && history_args_[i].ripupMode != RipUpMode::ALL) {
      return history_args_[i].size;
    }
  }
  return kMinAdaptiveWindowSize;
}

std::optional<FlexDRFlow::RuleSelection> FlexDRFlow::selectUnidirArgs(
    const int iter,
    const int stagnant_steps)
{
  if (iter == 1) {
    unidir_table_idx_ = kUnidirFirstDrcRow;
    return RuleSelection{default_strategy_[1], "unidir_initial_all"};
  }
  // While converging, skip scheduled ALL/NEARDRC reset rows. Once stalled,
  // stop skipping them rather than jumping ahead past intermediate DRC rows,
  // preserving the default table's cost ramp until the next scheduled
  // ALL/NEARDRC row is reached.
  if (stagnant_steps < kStallThreshold) {
    while (unidir_table_idx_ < default_strategy_.size()
           && default_strategy_[unidir_table_idx_].ripupMode
                  != RipUpMode::DRC) {
      ++unidir_table_idx_;
    }
  }
  if (unidir_table_idx_ >= default_strategy_.size()) {
    return std::nullopt;
  }
  const auto& row = default_strategy_[unidir_table_idx_++];
  const char* rule = (row.ripupMode == RipUpMode::DRC) ? "unidir_drc_walk"
                                                       : "unidir_stall_escape";
  return RuleSelection{row, rule};
}

std::optional<FlexDRFlow::RuleSelection> FlexDRFlow::selectEarlyExpressArgs(
    const int iter,
    const int drvs,
    const double improvement_rate) const
{
  if (iter == 2 && improvement_rate >= kFastImprovementRate) {
    if (drvs <= kFastExpressMaxDrvsIt2) {
      return RuleSelection{FlexDR::SearchRepairArgs{
                               .size = 3,
                               .offset = -2,
                               .mazeEndIter = 3,
                               .workerDRCCost = shape_cost_,
                               .workerMarkerCost = shape_cost_,
                               .workerFixedShapeCost = shape_cost_,
                               .workerMarkerDecay = 0.950f,
                               .ripupMode = RipUpMode::DRC,
                               .followGuide = true,
                           },
                           "early_express_it2_small"};
    }
    return RuleSelection{FlexDR::SearchRepairArgs{
                             .size = 5,
                             .offset = -2,
                             .mazeEndIter = 4,
                             .workerDRCCost = shape_cost_,
                             .workerMarkerCost = shape_cost_,
                             .workerFixedShapeCost = shape_cost_,
                             .workerMarkerDecay = 0.950f,
                             .ripupMode = RipUpMode::DRC,
                             .followGuide = true,
                         },
                         "early_express_it2_medium"};
  }
  if (iter == 3 && drvs <= kFastExpressMaxDrvsIt3
      && improvement_rate >= kFastImprovementRate) {
    return RuleSelection{FlexDR::SearchRepairArgs{
                             .size = 3,
                             .offset = -2,
                             .mazeEndIter = 3,
                             .workerDRCCost = shape_cost_,
                             .workerMarkerCost = marker_cost_,
                             .workerFixedShapeCost = 2 * shape_cost_,
                             .workerMarkerDecay = 0.950f,
                             .ripupMode = RipUpMode::DRC,
                             .followGuide = false,
                         },
                         "early_express_it3"};
  }
  return std::nullopt;
}

FlexDR::SearchRepairArgs FlexDRFlow::makeDrc5x5Args(const int iter) const
{
  return FlexDR::SearchRepairArgs{
      .size = 5,
      .offset = -(iter % 5),
      .mazeEndIter = 8,
      .workerDRCCost = 4 * shape_cost_,
      .workerMarkerCost = marker_cost_,
      .workerFixedShapeCost = 4 * shape_cost_,
      .workerMarkerDecay = 0.950f,
      .ripupMode = RipUpMode::DRC,
      .followGuide = false,
  };
}

FlexDR::SearchRepairArgs FlexDRFlow::makeSlowProgressNearDrcArgs(
    const int iter,
    const int window_size) const
{
  return FlexDR::SearchRepairArgs{
      .size = window_size,
      .offset = -(iter % window_size),
      .mazeEndIter = 8,
      .workerDRCCost = 8 * shape_cost_,
      .workerMarkerCost = 2 * marker_cost_,
      .workerFixedShapeCost = 8 * shape_cost_,
      .workerMarkerDecay = 0.950f,
      .ripupMode = RipUpMode::NEARDRC,
      .followGuide = false,
  };
}

std::optional<FlexDRFlow::RuleSelection> FlexDRFlow::selectEndgameArgs(
    const AdaptiveInputs& inputs) const
{
  constexpr int kFallbackStepOffset = 6;
  constexpr int kFallbackStartRow = 30;

  if (inputs.stagnant_steps >= kStallThreshold) {
    const int stall_step = inputs.stagnant_steps - kStallThreshold;
    switch (stall_step) {
      case 0:
        return RuleSelection{FlexDR::SearchRepairArgs{
                                 .size = 5,
                                 .offset = -(inputs.iter % 5),
                                 .mazeEndIter = 8,
                                 .workerDRCCost = 8 * shape_cost_,
                                 .workerMarkerCost = 2 * marker_cost_,
                                 .workerFixedShapeCost = 8 * shape_cost_,
                                 .workerMarkerDecay = 0.990f,
                                 .ripupMode = RipUpMode::NEARDRC,
                                 .followGuide = false,
                             },
                             "endgame_neardrc_5x5"};
      case 1:
        return RuleSelection{FlexDR::SearchRepairArgs{
                                 .size = 7,
                                 .offset = -(inputs.iter % 7),
                                 .mazeEndIter = 8,
                                 .workerDRCCost = 16 * shape_cost_,
                                 .workerMarkerCost = 4 * marker_cost_,
                                 .workerFixedShapeCost = 16 * shape_cost_,
                                 .workerMarkerDecay = 0.990f,
                                 .ripupMode = RipUpMode::NEARDRC,
                                 .followGuide = false,
                             },
                             "endgame_neardrc_7x7"};
      case 2:
      case 3:
      case 4:
        return RuleSelection{FlexDR::SearchRepairArgs{
                                 .size = 3,
                                 .offset = -(stall_step - 2),
                                 .mazeEndIter = 12,
                                 .workerDRCCost = 8 * shape_cost_,
                                 .workerMarkerCost = 2 * marker_cost_,
                                 .workerFixedShapeCost = 8 * shape_cost_,
                                 .workerMarkerDecay = 0.990f,
                                 .ripupMode = RipUpMode::ALL,
                                 .followGuide = false,
                             },
                             "endgame_unbox_all_3x3"};
      case 5:
        return RuleSelection{FlexDR::SearchRepairArgs{
                                 .size = 7,
                                 .offset = -4,
                                 .mazeEndIter = 8,
                                 .workerDRCCost = 2 * shape_cost_,
                                 .workerMarkerCost = marker_cost_,
                                 .workerFixedShapeCost = 3 * shape_cost_,
                                 .workerMarkerDecay = 0.950f,
                                 .ripupMode = RipUpMode::DRC,
                                 .followGuide = false,
                             },
                             "endgame_cleanup_drc_7x7"};
      default: {
        const size_t idx = static_cast<size_t>(
            kFallbackStartRow + (stall_step - kFallbackStepOffset));
        if (idx >= default_strategy_.size()) {
          return std::nullopt;
        }
        return RuleSelection{default_strategy_[idx],
                             "endgame_default_fallback"};
      }
    }
  }
  if (inputs.moderate_post_it1) {
    return RuleSelection{FlexDR::SearchRepairArgs{
                             .size = inputs.adaptive_size,
                             .offset = -(inputs.iter % inputs.adaptive_size),
                             .mazeEndIter = 6,
                             .workerDRCCost = 4 * shape_cost_,
                             .workerMarkerCost = marker_cost_,
                             .workerFixedShapeCost = 4 * shape_cost_,
                             .workerMarkerDecay = 0.990f,
                             .ripupMode = RipUpMode::DRC,
                             .followGuide = false,
                         },
                         "endgame_moderate_drc"};
  }
  return RuleSelection{makeDrc5x5Args(inputs.iter), "endgame_drc_5x5"};
}

FlexDRFlow::RuleSelection FlexDRFlow::selectHighDrvArgs(
    const AdaptiveInputs& inputs) const
{
  const bool is_very_high = (inputs.drvs > kVeryHighDrvs);

  if (inputs.stagnant_steps >= kStallThreshold) {
    if (inputs.stagnant_steps == kStallThreshold) {
      return RuleSelection{FlexDR::SearchRepairArgs{
                               .size = 9,
                               .offset = -(inputs.iter % 9),
                               .mazeEndIter = 8,
                               .workerDRCCost = 32 * shape_cost_,
                               .workerMarkerCost = 8 * marker_cost_,
                               .workerFixedShapeCost = 32 * shape_cost_,
                               .workerMarkerDecay = 0.990f,
                               .ripupMode = RipUpMode::NEARDRC,
                               .followGuide = false,
                           },
                           "high_drv_stall_neardrc_9x9"};
    }
    // Cap > 10 DRV escalation at 128x NEARDRC instead of falling back to
    // default_strategy_[30..64], whose 3x3 ALL rows rip up every net and whose
    // late rows run up to 64 maze iterations. The <= 10 DRV endgame keeps that
    // fallback so its late escape rows can still clear the last few violations.
    const bool first_deep_stall
        = (inputs.stagnant_steps == kStallThreshold + 1);
    const float decay = is_very_high ? (first_deep_stall ? 0.990f : 0.995f)
                                     : (first_deep_stall ? 0.995f : 0.999f);
    const frUInt4 drc_cost
        = first_deep_stall ? (64 * shape_cost_) : (128 * shape_cost_);
    const frUInt4 mkr_cost
        = first_deep_stall ? (16 * marker_cost_) : (32 * marker_cost_);
    return RuleSelection{FlexDR::SearchRepairArgs{
                             .size = 11,
                             .offset = -(inputs.iter % 11),
                             .mazeEndIter = 12,
                             .workerDRCCost = drc_cost,
                             .workerMarkerCost = mkr_cost,
                             .workerFixedShapeCost = drc_cost,
                             .workerMarkerDecay = decay,
                             .ripupMode = RipUpMode::NEARDRC,
                             .followGuide = false,
                         },
                         "high_drv_stall_neardrc_11x11"};
  }

  if (!inputs.moderate_post_it1) {
    if (!is_very_high) {
      return RuleSelection{makeDrc5x5Args(inputs.iter), "mid_drv_drc_5x5"};
    }
    if (inputs.improvement_rate < kSlowImprovementRate) {
      return RuleSelection{
          makeSlowProgressNearDrcArgs(inputs.iter, inputs.low_progress_size),
          "high_drv_slow_progress_neardrc"};
    }
    return RuleSelection{FlexDR::SearchRepairArgs{
                             .size = 5,
                             .offset = -(inputs.iter % 5),
                             .mazeEndIter = 6,
                             .workerDRCCost = shape_cost_,
                             .workerMarkerCost = shape_cost_,
                             .workerFixedShapeCost = 2 * shape_cost_,
                             .workerMarkerDecay = 0.950f,
                             .ripupMode = RipUpMode::DRC,
                             .followGuide = false,
                         },
                         "high_drv_fast_drc_5x5"};
  }

  if (is_very_high && inputs.stagnant_steps == 0
      && inputs.improvement_rate < kSlowImprovementRate
      && !history_args_.empty()
      && history_args_.back().ripupMode != RipUpMode::NEARDRC) {
    return RuleSelection{
        makeSlowProgressNearDrcArgs(inputs.iter, inputs.low_progress_size),
        "moderate_post_it1_slow_neardrc"};
  }

  const bool follow_guide = is_very_high && (inputs.iter <= 2);
  const int maze_end = is_very_high ? 4 : 6;
  const frUInt4 drc_cost = is_very_high ? (2 * shape_cost_) : (4 * shape_cost_);
  const frUInt4 mkr_cost = is_very_high ? (2 * shape_cost_) : marker_cost_;
  const float decay = is_very_high ? 0.950f : 0.990f;
  return RuleSelection{FlexDR::SearchRepairArgs{
                           .size = inputs.adaptive_size,
                           .offset = -(inputs.iter % inputs.adaptive_size),
                           .mazeEndIter = maze_end,
                           .workerDRCCost = drc_cost,
                           .workerMarkerCost = mkr_cost,
                           .workerFixedShapeCost = drc_cost,
                           .workerMarkerDecay = decay,
                           .ripupMode = RipUpMode::DRC,
                           .followGuide = follow_guide,
                       },
                       "moderate_post_it1_adaptive_drc"};
}

std::optional<FlexDR::SearchRepairArgs> FlexDRFlow::nextArgs(
    const int iter,
    const int num_violations,
    utl::Logger* logger)
{
  if (iter < 0 || iter >= static_cast<int>(default_strategy_.size())) {
    return std::nullopt;
  }

  if (!adaptive_enabled_) {
    last_rule_ = "default_table";
    return default_strategy_[iter];
  }

  if (iter == 0) {
    last_rule_ = "initial_route";
    return default_strategy_[0];
  }

  if (num_violations == 0) {
    logStrategyStop(logger, iter, num_violations, "zero_violations");
    return std::nullopt;
  }

  // Small designs with low initial DRV count (e.g., gcd, incremental repair
  // passes, drt unit tests): follow baseline strategy() for bit-exact outputs.
  if (history_drvs_.empty() || history_drvs_[0] < kMinInitialDrvs) {
    last_rule_ = "small_design_default";
    return default_strategy_[iter];
  }

  const int stagnant_steps = countStagnantSteps();

  if (has_unidir_layer_) {
    const auto sel = selectUnidirArgs(iter, stagnant_steps);
    if (!sel.has_value()) {
      logStrategyStop(logger, iter, num_violations, "unidir_table_exhausted");
      return std::nullopt;
    }
    last_rule_ = sel->rule;
    return sel->args;
  }

  if (iter == 1) {
    last_rule_ = "bidir_iter1_targeted_drc";
    return FlexDR::SearchRepairArgs{
        .size = 5,
        .offset = -5,
        .mazeEndIter = 3,
        .workerDRCCost = shape_cost_,
        .workerMarkerCost = shape_cost_,
        .workerFixedShapeCost = shape_cost_,
        .workerMarkerDecay = 0.950f,
        .ripupMode = RipUpMode::DRC,
        .followGuide = true,
    };
  }

  const int prev_drvs = previousDrvs(num_violations);
  const double improvement_rate
      = (history_drvs_.size() >= 2)
            ? static_cast<double>(prev_drvs - num_violations)
                  / std::max(1, prev_drvs)
            : 0.0;

  // Moderate post-it1 regime (500 <= history_drvs_[1] < 600), an empirical
  // band discovered by AlphaEvolve search: skip the low-cost it=2..3 express
  // lane and use steeper DRC costs (2x/4x shapeCost) with slower marker decay
  // (0.990) and adaptive window sizing.
  const bool moderate_post_it1
      = (history_drvs_.size() >= 2
         && history_drvs_[1] >= kModeratePostIt1MinDrvs
         && history_drvs_[1] < kModeratePostIt1MaxDrvs);

  if (!moderate_post_it1) {
    if (const auto sel
        = selectEarlyExpressArgs(iter, num_violations, improvement_rate);
        sel.has_value()) {
      last_rule_ = sel->rule;
      return sel->args;
    }
  }

  const int last_success_size = lastSuccessfulWindowSize();
  const int adaptive_size
      = (last_success_size > kMaxWindowSize)
            ? kAdaptiveWindowCap
            : std::max(kMinAdaptiveWindowSize,
                       last_success_size - kWindowShrinkStep);
  const int low_progress_size = std::min(
      kMaxWindowSize, std::max(kMinLowProgressWindowSize, last_success_size));

  const AdaptiveInputs inputs{
      .iter = iter,
      .drvs = num_violations,
      .stagnant_steps = stagnant_steps,
      .improvement_rate = improvement_rate,
      .moderate_post_it1 = moderate_post_it1,
      .adaptive_size = adaptive_size,
      .low_progress_size = low_progress_size,
  };
  if (num_violations <= kEndgameMaxDrvs) {
    const auto sel = selectEndgameArgs(inputs);
    if (!sel.has_value()) {
      logStrategyStop(logger, iter, num_violations, "endgame_table_exhausted");
      return std::nullopt;
    }
    last_rule_ = sel->rule;
    return sel->args;
  }
  const RuleSelection sel = selectHighDrvArgs(inputs);
  last_rule_ = sel.rule;
  return sel.args;
}

void FlexDRFlow::logAppliedArgs(utl::Logger* logger,
                                const int iter,
                                const int num_violations,
                                const FlexDR::SearchRepairArgs& args) const
{
  logStrategySelection(logger, iter, num_violations, last_rule_, args);
}

void FlexDRFlow::recordIteration(const int iter,
                                 const FlexDR::SearchRepairArgs& args,
                                 const int post_drvs)
{
  if (adaptive_enabled_ && has_unidir_layer_) {
    updateUnidirStubbornThreshold(iter, post_drvs);
  }
  history_args_.push_back(args);
  history_drvs_.push_back(post_drvs);
}

void FlexDRFlow::updateUnidirStubbornThreshold(const int iter,
                                               const int post_drvs)
{
  if (iter == 0 && post_drvs >= kMinInitialDrvs) {
    stubborn_flow_violation_threshold_ = kUnidirStubbornThreshold;
  } else if (iter >= 3 && !history_drvs_.empty()
             && post_drvs * kUnidirSlowReductionDen
                    > history_drvs_.back() * kUnidirSlowReductionNum) {
    stubborn_flow_violation_threshold_ = STUBBORN_FLOW_VIOLATION_THRESHOLD;
  }
}

FlexDRFlow::State FlexDRFlow::determineNextFlow(const FlowContext& context)
{
  if (context.num_violations > stubborn_flow_violation_threshold_
      || context.args.ripupMode == RipUpMode::ALL
      || context.args.ripupMode == RipUpMode::INCR || fixing_max_spacing_) {
    current_state_ = State::OPTIMIZATION;
  } else {
    // When nextArgs() switches rules (changing cost, decay, ripupMode,
    // mazeEndIter, or followGuide), isArgsChanged() restarts the
    // GUIDES -> STUBBORN -> SKIP sequence so the new rule runs from GUIDES.
    if (last_iteration_effective_ || isArgsChanged(context)) {
      current_state_ = State::GUIDES;
    } else if (current_state_ == State::GUIDES) {
      current_state_ = State::STUBBORN;
    } else {
      current_state_ = State::SKIP;
    }
  }
  last_args_ = context.args;
  return current_state_;
}

FlexDRFlow::State FlexDRFlow::getCurrentState() const
{
  return current_state_;
}

std::string FlexDRFlow::getFlowName() const
{
  switch (current_state_) {
    case State::OPTIMIZATION:
      return "optimization";
    case State::STUBBORN:
      return "stubborn tiles";
    case State::GUIDES:
      return "guides tiles";
    case State::SKIP:
      return "skip";
  }
  return "";
}

void FlexDRFlow::setLastIterationEffective(bool value)
{
  last_iteration_effective_ = value;
}

void FlexDRFlow::setFixingMaxSpacing(bool value)
{
  fixing_max_spacing_ = value;
}

bool FlexDRFlow::isArgsChanged(const FlowContext& context) const
{
  return !context.args.isEqualIgnoringSizeAndOffset(last_args_);
}

}  // namespace drt
