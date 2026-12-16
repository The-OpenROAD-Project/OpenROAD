// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "Termination.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>

#include "LrState.hh"
#include "fmt/format.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

namespace {

constexpr float kTnsTargetFrac = 0.1f;
constexpr float kWnsTargetFrac = 0.01f;
constexpr float kTnsImproveFrac = 0.1f;
constexpr float kPowerImproveFrac = 0.01f;
constexpr int kImproveWindow = 3;

float relImprovement(const float prev, const float cur)
{
  return prev == 0.0f ? 0.0f : (prev - cur) / std::abs(prev);
}

const char* toString(const StopReason reason)
{
  switch (reason) {
    case StopReason::kNone:
      return "none";
    case StopReason::kTnsTarget:
      return "TNS target met";
    case StopReason::kWnsTarget:
      return "WNS target met";
    case StopReason::kTnsStall:
      return "TNS improvement stalled";
    case StopReason::kPowerStall:
      return "power improvement stalled";
    case StopReason::kTnsDegraded:
      return "TNS degraded past the end of the timing phase";
    case StopReason::kWallClock:
      return "wall-clock limit";
    case StopReason::kIterationCap:
      return "iteration cap reached, no battery criterion met";
  }
  return "unknown";
}

}  // namespace

StopReason thresholdBatteryStop(const ThresholdBatteryInputs& in)
{
  if (in.elapsed_s > in.max_wall_time_s) {
    return StopReason::kWallClock;
  }
  switch (in.phase) {
    case BatteryPhase::kTiming:
      if (in.T > 0.0f && in.wns >= in.setup_slack_margin) {
        if (std::abs(in.tns) < kTnsTargetFrac * in.T) {
          return StopReason::kTnsTarget;
        }
        if (std::abs(std::min(0.0f, in.wns)) < kWnsTargetFrac * in.T) {
          return StopReason::kWnsTarget;
        }
      }
      if (in.have_window
          && relImprovement(std::abs(in.tns_window_ago), std::abs(in.tns))
                 < kTnsImproveFrac) {
        return StopReason::kTnsStall;
      }
      return StopReason::kNone;
    case BatteryPhase::kPower:
      if (in.tns < in.tns_at_handover) {
        return StopReason::kTnsDegraded;
      }
      if (in.have_window
          && relImprovement(in.power_window_ago, in.power)
                 < kPowerImproveFrac) {
        return StopReason::kPowerStall;
      }
      return StopReason::kNone;
  }
  return StopReason::kNone;
}

std::string totalPowerField(const LrState& state, const IterMetrics& metrics)
{
  if (state.config->power_objective
      != GlobalSizingConfig::PowerObjective::kTotal) {
    return "";
  }
  return fmt::format(" total_power={:.6g}", metrics.power);
}

bool Termination::stopAfterSweep(const LrState& state,
                                 const int iter,
                                 const IterMetrics& metrics)
{
  tns_history_.push_back(metrics.tns);
  power_history_.push_back(metrics.power);
  iters_run_ = iter + 1;
  last_metrics_ = metrics;

  const int n = static_cast<int>(tns_history_.size());
  const bool have_window = (n > kImproveWindow);
  const float elapsed_s
      = std::chrono::duration<float>(std::chrono::steady_clock::now() - start_)
            .count();

  const StopReason reason = thresholdBatteryStop({
      .phase = phase_,
      .tns = metrics.tns,
      .wns = metrics.wns,
      .T = state.T,
      .setup_slack_margin = state.setup_slack_margin,
      .power = metrics.power,
      .have_window = have_window,
      .tns_window_ago
      = have_window ? tns_history_[n - 1 - kImproveWindow] : 0.0f,
      .power_window_ago
      = have_window ? power_history_[n - 1 - kImproveWindow] : 0.0f,
      .tns_at_handover = tns_at_handover_,
      .elapsed_s = elapsed_s,
      .max_wall_time_s = state.config->max_wall_time_s,
  });
  if (reason == StopReason::kNone) {
    return false;
  }
  if (phase_ == BatteryPhase::kTiming && reason != StopReason::kWallClock) {
    phase_ = BatteryPhase::kPower;
    tns_at_handover_ = metrics.tns;
    handover_iter_ = iter;
    tns_history_.clear();
    power_history_.clear();
    state.logger->info(RSZ,
                       450,
                       "GLOBAL_SIZING: timing phase ended after {} "
                       "iteration(s) ({}); switching to power recovery "
                       "[tns={:.6g} wns={:.6g} leakage={:.6g}{} T={:.6g}].",
                       iter + 1,
                       toString(reason),
                       metrics.tns,
                       metrics.wns,
                       metrics.leakage,
                       totalPowerField(state, metrics),
                       state.T);
    return false;
  }
  reportStop(state, reason, metrics);
  return true;
}

void Termination::reportStop(const LrState& state,
                             const StopReason reason,
                             const IterMetrics& metrics)
{
  reported_ = true;
  const int timing_iters
      = (handover_iter_ >= 0) ? handover_iter_ + 1 : iters_run_;
  state.logger->info(RSZ,
                     451,
                     "GLOBAL_SIZING: stopped after {} iteration(s) "
                     "({} timing + {} power) in {} phase ({}) "
                     "[tns={:.6g} wns={:.6g} leakage={:.6g}{} T={:.6g}].",
                     iters_run_,
                     timing_iters,
                     iters_run_ - timing_iters,
                     phase_ == BatteryPhase::kTiming ? "timing" : "power",
                     toString(reason),
                     metrics.tns,
                     metrics.wns,
                     metrics.leakage,
                     totalPowerField(state, metrics),
                     state.T);
}

void Termination::reportRunEnd(const LrState& state)
{
  if (reported_ || iters_run_ == 0) {
    return;
  }
  reportStop(state, StopReason::kIterationCap, last_metrics_);
}

// Flach et al. (TCAD 2014, Alg. 1): prefer any timing-closed iterate
// (|TNS| < kTnsTargetFrac * T) with lowest power; before timing closes (or on
// unclosable designs), keep the best-TNS iterate as a fallback so a degrading
// power-phase sweep can be rolled back.
void BestTracker::consider(const LrState& state,
                           const int iter,
                           const IterMetrics& metrics)
{
  if (state.resizer != nullptr && state.resizer->overMaxArea()) {
    return;
  }
  const bool closed = state.T > 0.0f && metrics.wns >= state.setup_slack_margin
                      && std::abs(metrics.tns) < kTnsTargetFrac * state.T;
  if (has_best_) {
    if (best_closed_) {
      if (!closed || metrics.power >= best_power_) {
        return;
      }
    } else if (!closed
               && (metrics.tns < best_tns_
                   || (metrics.tns == best_tns_
                       && metrics.power >= best_power_))) {
      return;
    }
  }
  best_closed_ = closed;
  best_tns_ = metrics.tns;
  best_power_ = metrics.power;
  best_cells_.clear();
  sta::Network* network = state.network;
  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    sta::LibertyCell* cell = network->libertyCell(inst);
    if (cell != nullptr && !state.resizer->dontTouch(inst)) {
      best_cells_.emplace_back(inst, cell);
    }
  }
  has_best_ = true;
  best_iter_ = iter;
}

bool BestTracker::restore(LrState& state)
{
  if (!has_best_) {
    return false;
  }
  sta::Network* network = state.network;
  int replaced = 0;
  for (const auto& [inst, cell] : best_cells_) {
    if (network->libertyCell(inst) != cell
        && state.resizer->replaceCell(inst, cell)) {
      ++replaced;
    }
  }
  debugPrint(state.logger,
             RSZ,
             "global_sizing",
             1,
             "LR best-solution restore: iteration {}, {} cells reinstated",
             best_iter_ + 1,
             replaced);
  return replaced > 0;
}

}  // namespace rsz
