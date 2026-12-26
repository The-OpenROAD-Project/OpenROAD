// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "GlobalSizingPolicy.hh"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "OptimizationPolicy.hh"
#include "OptimizerTypes.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "fmt/format.h"
#include "lr/DualMultipliers.hh"
#include "lr/LrState.hh"
#include "lr/ObjectivePower.hh"
#include "lr/SweepEngine.hh"
#include "lr/Termination.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"  // NOLINT(misc-include-cleaner)

namespace rsz {

using utl::RSZ;

GlobalSizingPolicy::DesignSnap GlobalSizingPolicy::computeDesignSnap(
    const LrState& state,
    const SweepEngine& sweep_engine,
    const bool include_power)
{
  DesignSnap s;
  const ObjectivePower& power = state.objective_power;
  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network_->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    sta::LibertyCell* cell = network_->libertyCell(inst);
    if (cell == nullptr) {
      continue;
    }
    ++s.instances;
    const std::optional<float> leak = resizer_.cellLeakage(cell);
    if (leak.has_value()) {
      s.total_leakage += *leak;
      ++s.with_leakage;
    }
    if (include_power) {
      s.total_power
          += power.power(cell,
                         sweep_engine.leakageOrArea(cell),
                         sizingPowerInputs(power, resizer_, inst, max_));
    }
    s.total_area += resizer_.area(network_->cell(inst));
  }
  return s;
}

void GlobalSizingPolicy::reportSummary(const LrState& state,
                                       const DesignSnap& pre,
                                       const DesignSnap& post,
                                       const float wns_pre,
                                       const float tns_pre,
                                       const int iters_run,
                                       const int total_committed,
                                       const int total_attempted,
                                       const int total_upsizes,
                                       const int total_downsizes,
                                       const int total_cap_reverts,
                                       const bool cap_recheck_bound_hit)
{
  const float wns_post = sta::delayAsFloat(sta_->worstSlack(max_));
  const float tns_post = sta::delayAsFloat(sta_->totalNegativeSlack(max_));
  const auto rel = [](double after, double before) {
    return before > 0.0 ? 100.0 * (after - before) / before : 0.0;
  };

  logger_->info(RSZ,
                400,
                "GLOBAL_SIZING: {} cells replaced in {} iterations "
                "({} replacements attempted: {} upsize, {} downsize).",
                total_committed,
                iters_run,
                total_attempted,
                total_upsizes,
                total_downsizes);
  if (state.edge_carry.any()) {
    logger_->info(RSZ,
                  456,
                  "GLOBAL_SIZING multipliers: {} re-created timing edge(s) "
                  "took their pins' earlier multipliers; {} started at 0.",
                  state.edge_carry.carried,
                  state.edge_carry.started_at_zero);
  }
  if (total_cap_reverts > 0) {
    logger_->info(RSZ,
                  443,
                  "GLOBAL_SIZING: reverted {} move(s) to preserve "
                  "max-capacitance limits{}.",
                  total_cap_reverts,
                  cap_recheck_bound_hit ? " (pass limit reached)" : "");
  }
  const std::string total_power_str
      = state.config->power_objective
                == GlobalSizingConfig::PowerObjective::kTotal
            ? fmt::format("total_power {:.3g} -> {:.3g}W ({:+.2f}%); ",
                          pre.total_power,
                          post.total_power,
                          rel(post.total_power, pre.total_power))
            : "";
  logger_->info(RSZ,
                409,
                "GLOBAL_SIZING QoR: "
                "WNS {} -> {} ({}); "
                "TNS {} -> {} ({}); "
                "leakage {:.3g} -> {:.3g}W ({:+.2f}%); "
                "{}"
                "area {:.3g} -> {:.3g}m^2 ({:+.2f}%).",
                sta::delayAsString(wns_pre, 3, sta_),
                sta::delayAsString(wns_post, 3, sta_),
                sta::delayAsString(wns_post - wns_pre, 3, sta_),
                sta::delayAsString(tns_pre, 1, sta_),
                sta::delayAsString(tns_post, 1, sta_),
                sta::delayAsString(tns_post - tns_pre, 1, sta_),
                pre.total_leakage,
                post.total_leakage,
                rel(post.total_leakage, pre.total_leakage),
                total_power_str,
                pre.total_area,
                post.total_area,
                rel(post.total_area, pre.total_area));
}

bool GlobalSizingPolicy::start()
{
  if (!OptimizationPolicy::start()) {
    return false;
  }
  gs_config_ = GlobalSizingConfig::loadFromBlock(resizer_.block(), logger_);
  gs_config_.validate(logger_);
  thread_pool_ = makeWorkerThreadPool();

  logger_->info(
      RSZ,
      418,
      "GLOBAL_SIZING config: max_iter={} timing_bias={:.3g} "
      "power_objective={} size_registers={} clock_net={}.",
      gs_config_.max_iterations,
      gs_config_.timing_bias,
      gs_config_.power_objective == GlobalSizingConfig::PowerObjective::kLeakage
          ? "leakage"
          : "total",
      gs_config_.size_registers,
      gs_config_.include_clock_network);
  return true;
}

void GlobalSizingPolicy::iterate()
{
  if (converged_) {
    return;
  }

  LrState state;
  state.sta = sta_;
  state.network = network_;
  state.graph = graph_;
  state.resizer = &resizer_;
  state.logger = logger_;
  state.config = &gs_config_;
  state.max = max_;
  state.setup_slack_margin = config_.setup_slack_margin;
  state.objective_power.setTotalPower(
      gs_config_.power_objective == GlobalSizingConfig::PowerObjective::kTotal);

  // Cache switching activities before any cell swap invalidates OpenSTA's
  // activity cache.
  if (state.objective_power.totalPower()) {
    state.objective_power.cacheActivities(sta_, sta_->cmdScene());
  }

  SweepEngine sweep_engine(&resizer_, thread_pool_.get());
  const DesignSnap pre
      = computeDesignSnap(state, sweep_engine, /*include_power=*/true);
  const float wns_pre = sta::delayAsFloat(sta_->worstSlack(max_));
  const float tns_pre = sta::delayAsFloat(sta_->totalNegativeSlack(max_));
  debugPrint(logger_,
             RSZ,
             "global_sizing",
             1,
             "Pre-global sizing design: instances={} (with leakage={}) "
             "leakage={:.3g}W area={:.3g}m^2 WNS={} TNS={}",
             pre.instances,
             pre.with_leakage,
             pre.total_leakage,
             pre.total_area,
             sta::delayAsString(wns_pre, 3, sta_),
             sta::delayAsString(tns_pre, 1, sta_));

  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();
  state.allocate();
  state.refreshTimingCache(thread_pool_.get());

  FlowProjection projection;
  BestTracker best_tracker;
  best_tracker.consider(state,
                        /*iter=*/-1,
                        {
                            .wns = wns_pre,
                            .tns = state.effectiveTns(),
                            .leakage = static_cast<float>(pre.total_leakage),
                            .power = static_cast<float>(pre.total_power),
                            .area = static_cast<float>(pre.total_area),
                        });

  seedStateAdaptive(state);
  projection.project(state);

  const float timing_weight = sweep_engine.computeTimingWeightBase(state);

  std::vector<std::pair<sta::Instance*, sta::LibertyCell*>> initial_cells;
  {
    std::unique_ptr<sta::LeafInstanceIterator> iit(
        network_->leafInstanceIterator());
    while (iit->hasNext()) {
      sta::Instance* inst = iit->next();
      if (sta::LibertyCell* cell = network_->libertyCell(inst)) {
        initial_cells.emplace_back(inst, cell);
      }
    }
  }

  int total_attempted = 0;
  int total_upsizes = 0;
  int total_downsizes = 0;
  int total_cap_reverts = 0;
  bool cap_recheck_bound_hit = false;
  int iters_run = 0;
  DesignSnap last_iter_snap = pre;

  bool power_phase = false;
  bool prev_sweep_power_phase = false;
  Termination termination;
  for (int iter = 0; iter < gs_config_.max_iterations; ++iter) {
    if (iter > 0) {
      state.refreshLiveEdges();
      state.refreshTimingCache(thread_pool_.get());
      // Update dual multipliers using the phase of the sweep that produced the
      // current slacks (so the first power-phase iteration finishes reacting to
      // the last timing-phase sweep before switching exponents).
      updateLambdaSharmaArcSlack(
          state, prev_sweep_power_phase, thread_pool_.get());
      projection.project(state);
    }

    const SweepEngine::Stats sweep
        = sweep_engine.sweep(state, timing_weight, power_phase);
    estimate_parasitics_->updateParasitics();
    sta_->findRequireds();

    ++iters_run;
    total_attempted += sweep.moves;
    total_upsizes += sweep.upsizes;
    total_downsizes += sweep.downsizes;
    total_cap_reverts += sweep.cap_reverts;
    cap_recheck_bound_hit |= sweep.cap_recheck_bound_hit;

    const float wns1 = sta::delayAsFloat(sta_->worstSlack(max_));
    last_iter_snap
        = computeDesignSnap(state, sweep_engine, /*include_power=*/true);
    const IterMetrics metrics{
        .wns = wns1,
        .tns = state.effectiveTns(),
        .leakage = static_cast<float>(last_iter_snap.total_leakage),
        .power = static_cast<float>(last_iter_snap.total_power),
        .area = static_cast<float>(last_iter_snap.total_area),
    };
    debugPrint(logger_,
               RSZ,
               "global_sizing",
               1,
               "iter={} wns={:.6g} tns={:.6g} leakage={:.6g}{} area={:.6g} "
               "up={} down={}",
               iter + 1,
               metrics.wns,
               metrics.tns,
               metrics.leakage,
               totalPowerField(state, metrics),
               metrics.area,
               sweep.upsizes,
               sweep.downsizes);

    const bool degraded_power_sweep
        = power_phase && metrics.tns < termination.tnsAtHandover();
    const bool stop = termination.stopAfterSweep(state, iter, metrics);
    if (!degraded_power_sweep) {
      best_tracker.consider(state, iter, metrics);
    }
    prev_sweep_power_phase = power_phase;
    power_phase = termination.inPowerPhase();
    if (stop) {
      break;
    }
  }

  termination.reportRunEnd(state);

  const bool restored = best_tracker.restore(state);
  if (restored) {
    estimate_parasitics_->updateParasitics();
    sta_->findRequireds();
  }

  const DesignSnap post
      = restored
            ? computeDesignSnap(state, sweep_engine, /*include_power=*/true)
            : last_iter_snap;
  int net_replaced = 0;
  for (const auto& [inst, orig_cell] : initial_cells) {
    if (network_->libertyCell(inst) != orig_cell) {
      ++net_replaced;
    }
  }
  reportSummary(state,
                pre,
                post,
                wns_pre,
                tns_pre,
                iters_run,
                net_replaced,
                total_attempted,
                total_upsizes,
                total_downsizes,
                total_cap_reverts,
                cap_recheck_bound_hit);
  markRunComplete(true);
}

}  // namespace rsz
