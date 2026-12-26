// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PrimalDualPolicy.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "MoveCommitter.hh"
#include "OptimizationPolicy.hh"
#include "OptimizerTypes.hh"
#include "PrimalDualGraph.hh"
#include "PrimalDualGraphBuilder.hh"
#include "PrimalDualSolver.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/GraphClass.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sta.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

namespace {

constexpr int kHugeCpuSkipInstThreshold = 1000000;
constexpr int kLargeCpuFastStepInstThreshold = 100000;
constexpr int kSmallFepThreshold = 10;
constexpr int kDefaultSteps = 80;
constexpr int kLargeCpuSmallFepSteps = 30;

double cellAreaMeters(const Resizer& resizer,
                      sta::dbNetwork* const db_network,
                      sta::LibertyCell* const cell)
{
  odb::dbMaster* master = db_network->staToDb(db_network->cell(cell));
  if (master == nullptr || !master->isCoreAutoPlaceable()) {
    return 0.0;
  }
  return resizer.dbuToMeters(master->getWidth())
         * resizer.dbuToMeters(master->getHeight());
}

const sta::Scene* selectWorstSetupScene(sta::dbSta* const sta,
                                        const sta::MinMax* const max)
{
  const sta::Scene* best_scene = nullptr;
  float worst_slack = sta::INF;
  for (const sta::Scene* scene : sta->scenes()) {
    sta::Slack scene_slack = sta::INF;
    sta::Vertex* worst_vertex = nullptr;
    sta->worstSlack(scene, max, scene_slack, worst_vertex);
    if (worst_vertex == nullptr) {
      continue;
    }
    const float slack = sta::delayAsFloat(scene_slack);
    if (best_scene == nullptr || slack < worst_slack) {
      worst_slack = slack;
      best_scene = scene;
    }
  }
  return best_scene != nullptr ? best_scene : sta->cmdScene();
}

}  // namespace

PrimalDualPolicy::PrimalDualPolicy(Resizer& resizer,
                                   MoveCommitter& committer,
                                   RepairSetupContext& setup_context,
                                   const OptimizerRunConfig& config,
                                   const PrimalDualBackend backend)
    : OptimizationPolicy(resizer, committer, setup_context, config),
      backend_(backend)
{
}

PrimalDualPolicy::~PrimalDualPolicy() = default;

bool PrimalDualPolicy::start()
{
  if (!OptimizationPolicy::start()) {
    return false;
  }
  db_network_ = resizer_.dbNetwork();
  return true;
}

PrimalDualPolicy::DesignSnap PrimalDualPolicy::computeDesignSnap(
    const float setup_slack_margin) const
{
  DesignSnap snap;
  snap.wns = sta::delayAsFloat(sta_->worstSlack(max_));
  snap.tns = sta::delayAsFloat(sta_->totalNegativeSlack(max_));
  snap.cap_violations = static_cast<int>(sta_->maxCapacitanceViolationCount());
  snap.slew_violations = static_cast<int>(sta_->maxSlewViolationCount());

  double margined_tns = 0.0;
  for (sta::Vertex* const v : sta_->endpoints()) {
    const float slack = sta::delayAsFloat(sta_->slack(v, max_));
    if (sta::fuzzyLess(slack, setup_slack_margin)) {
      ++snap.failing_endpoints;
      margined_tns += static_cast<double>(slack)
                      - static_cast<double>(setup_slack_margin);
    }
  }
  snap.margined_tns = static_cast<float>(margined_tns);

  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network_->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* const inst = iit->next();
    sta::LibertyCell* const cell = network_->libertyCell(inst);
    if (cell == nullptr) {
      continue;
    }
    ++snap.leaf_instances;
    const std::optional<float> leak = resizer_.cellLeakage(cell);
    if (leak.has_value()) {
      snap.total_leakage += *leak;
    }
    snap.total_area += cellAreaMeters(resizer_, db_network_, cell);
  }
  return snap;
}

bool PrimalDualPolicy::shouldSkipBeforeSolve(const DesignSnap& pre,
                                             const bool gpu_enabled)
{
  const bool erc_clean = (pre.cap_violations == 0 && pre.slew_violations == 0);
  if (pre.failing_endpoints == 0 && erc_clean) {
    return true;
  }
  return !gpu_enabled && erc_clean
         && pre.leaf_instances >= kHugeCpuSkipInstThreshold
         && pre.failing_endpoints < kSmallFepThreshold;
}

bool PrimalDualPolicy::isUpsizeOrFasterVt(const double orig_area,
                                          const double cand_area,
                                          const std::optional<float> orig_leak,
                                          const std::optional<float> cand_leak)
{
  if (cand_area > orig_area * (1.0 + 1.0e-6)) {
    return true;
  }
  if (cand_area >= orig_area * (1.0 - 1.0e-6) && orig_leak.has_value()
      && cand_leak.has_value() && *cand_leak > *orig_leak * (1.0f + 1.0e-6f)) {
    return true;
  }
  return false;
}

int PrimalDualPolicy::resolveNumSteps(const DesignSnap& pre,
                                      const bool gpu_active,
                                      const int max_iterations)
{
  int num_steps = kDefaultSteps;
  if (!gpu_active && pre.leaf_instances >= kLargeCpuFastStepInstThreshold
      && pre.failing_endpoints < kSmallFepThreshold) {
    num_steps = kLargeCpuSmallFepSteps;
  }
  if (max_iterations > 0) {
    num_steps = std::min(num_steps, max_iterations);
  }
  return num_steps;
}

int PrimalDualPolicy::countUpsizeMoves(const PrimalDualBuildResult& built,
                                       const std::vector<int32_t>& best_k) const
{
  const size_t n
      = std::min(static_cast<size_t>(built.graph.num_sizable), best_k.size());
  int count = 0;
  for (size_t i = 0; i < n; ++i) {
    const int32_t k_init = built.graph.inst_init_k[i];
    const int32_t k_new = best_k[i];
    const int32_t n_cands = static_cast<int32_t>(built.sizable_cands[i].size());
    if (k_new == k_init || k_new < 0 || k_new >= n_cands || k_init < 0
        || k_init >= n_cands) {
      continue;
    }
    sta::LibertyCell* const orig_cell = built.sizable_cands[i][k_init];
    sta::LibertyCell* const cand_cell = built.sizable_cands[i][k_new];
    if (isUpsizeOrFasterVt(cellAreaMeters(resizer_, db_network_, orig_cell),
                           cellAreaMeters(resizer_, db_network_, cand_cell),
                           resizer_.cellLeakage(orig_cell),
                           resizer_.cellLeakage(cand_cell))) {
      ++count;
    }
  }
  return count;
}

PrimalDualPolicy::MoveCounts PrimalDualPolicy::applyCandidateMoves(
    const PrimalDualBuildResult& built,
    const std::vector<int32_t>& best_k,
    const bool upsize_only)
{
  const size_t n
      = std::min(static_cast<size_t>(built.graph.num_sizable), best_k.size());
  MoveCounts counts;
  for (size_t i = 0; i < n; ++i) {
    const int32_t k_init = built.graph.inst_init_k[i];
    const int32_t k_new = best_k[i];
    const int32_t n_cands = static_cast<int32_t>(built.sizable_cands[i].size());
    if (k_new == k_init || k_new < 0 || k_new >= n_cands) {
      continue;
    }
    sta::LibertyCell* const cand_cell = built.sizable_cands[i][k_new];
    sta::LibertyCell* const orig_cell
        = (k_init >= 0 && k_init < n_cands)
              ? built.sizable_cands[i][k_init]
              : network_->libertyCell(built.sizable_insts[i]);
    const double orig_area
        = orig_cell != nullptr
              ? cellAreaMeters(resizer_, db_network_, orig_cell)
              : 0.0;
    const double cand_area = cellAreaMeters(resizer_, db_network_, cand_cell);
    if (upsize_only) {
      if (orig_cell == nullptr) {
        continue;
      }
      if (!isUpsizeOrFasterVt(orig_area,
                              cand_area,
                              resizer_.cellLeakage(orig_cell),
                              resizer_.cellLeakage(cand_cell))) {
        continue;
      }
    }
    if (resizer_.replaceCell(built.sizable_insts[i], cand_cell, true)) {
      if (cand_area > orig_area * (1.0 + 1.0e-6)) {
        ++counts.size_up;
      } else if (cand_area < orig_area * (1.0 - 1.0e-6)) {
        ++counts.size_down;
      } else {
        ++counts.vt_swap;
      }
    }
  }
  return counts;
}

void PrimalDualPolicy::recordCommittedCounts(const MoveCounts& counts)
{
  committer_.recordCommittedMoves(MoveType::kSizeUp, counts.size_up);
  committer_.recordCommittedMoves(MoveType::kSizeDownFanout, counts.size_down);
  committer_.recordCommittedMoves(MoveType::kVtSwap, counts.vt_swap);
}

bool PrimalDualPolicy::shouldAccept(const DesignSnap& pre,
                                    const DesignSnap& after,
                                    const int replaced,
                                    const bool over_area,
                                    const float setup_slack_margin)
{
  if (replaced <= 0 || over_area) {
    return false;
  }
  if (after.cap_violations > pre.cap_violations
      || after.slew_violations > pre.slew_violations) {
    return false;
  }
  const float eps = 1.0e-12f;
  const bool wns_improved = sta::fuzzyGreater(after.wns, pre.wns + eps);
  const bool wns_ok = sta::fuzzyGreaterEqual(after.wns, pre.wns - eps)
                      || sta::fuzzyGreaterEqual(after.wns, setup_slack_margin);
  if (!wns_ok) {
    return false;
  }
  const bool tns_regressed
      = sta::fuzzyLess(after.tns, pre.tns - eps)
        || sta::fuzzyLess(after.margined_tns, pre.margined_tns - eps);
  if (tns_regressed) {
    return false;
  }
  const bool tns_improved
      = sta::fuzzyGreater(after.tns, pre.tns + eps)
        || sta::fuzzyGreater(after.margined_tns, pre.margined_tns + eps);
  const bool leak_improved
      = pre.total_leakage > 0.0
            ? (after.total_leakage < pre.total_leakage * (1.0 - 1.0e-6))
            : (after.total_area < pre.total_area * (1.0 - 1.0e-6));
  const bool erc_improved = (after.cap_violations < pre.cap_violations)
                            || (after.slew_violations < pre.slew_violations);
  return wns_improved || tns_improved || leak_improved || erc_improved;
}

void PrimalDualPolicy::logSummary(const char* const backend_name,
                                  const PrimalDualResult& res,
                                  const int num_sizable,
                                  const int kept_replacements,
                                  const DesignSnap& pre,
                                  const DesignSnap& post) const
{
  const auto rel = [](const double after_v, const double before_v) {
    return before_v > 0.0 ? 100.0 * (after_v - before_v) / before_v : 0.0;
  };
  logger_->info(
      RSZ,
      420,
      "PRIMAL_DUAL [{}]: {} cells replaced ({} steps, {} KKT polish passes, "
      "{} sizable instances).",
      backend_name,
      kept_replacements,
      res.steps_run,
      res.kkt_passes_accepted,
      num_sizable);
  logger_->info(RSZ,
                421,
                "PRIMAL_DUAL QoR: WNS {} -> {} ({}); TNS {} -> {} ({}); "
                "leakage {:.3g} -> {:.3g}W ({:+.2f}%); "
                "area {:.3g} -> {:.3g}m^2 ({:+.2f}%).",
                sta::delayAsString(pre.wns, 3, sta_),
                sta::delayAsString(post.wns, 3, sta_),
                sta::delayAsString(post.wns - pre.wns, 3, sta_),
                sta::delayAsString(pre.tns, 1, sta_),
                sta::delayAsString(post.tns, 1, sta_),
                sta::delayAsString(post.tns - pre.tns, 1, sta_),
                pre.total_leakage,
                post.total_leakage,
                rel(post.total_leakage, pre.total_leakage),
                pre.total_area,
                post.total_area,
                rel(post.total_area, pre.total_area));
}

int PrimalDualPolicy::commitOrRollback(const PrimalDualBuildResult& built,
                                       const std::vector<int32_t>& best_k,
                                       const DesignSnap& pre,
                                       const float margin,
                                       DesignSnap& post)
{
  resizer_.journalBegin();
  const MoveCounts counts
      = applyCandidateMoves(built, best_k, /*upsize_only=*/false);
  const int replaced = counts.total();
  if (replaced > 0) {
    resizer_.updateParasiticsAndTiming();
  }
  const DesignSnap after = replaced > 0 ? computeDesignSnap(margin) : pre;
  const bool over_area = resizer_.overMaxArea();
  if (shouldAccept(pre, after, replaced, over_area, margin)) {
    resizer_.journalEnd();
    recordCommittedCounts(counts);
    post = after;
    return replaced;
  }

  resizer_.journalRestore();
  if (replaced > 0) {
    resizer_.recountDesignAreaAfterUndo();
  }

  // If full-chip sizing tripped OpenSTA acceptance (often from downsizing a
  // wire-RC-sensitive gate), retry keeping only upsizing/faster-Vt moves.
  const int upsize_moves
      = (replaced > 0 && !over_area) ? countUpsizeMoves(built, best_k) : 0;
  if (upsize_moves > 0 && upsize_moves < replaced) {
    resizer_.journalBegin();
    const MoveCounts fb_counts
        = applyCandidateMoves(built, best_k, /*upsize_only=*/true);
    const int fb_replaced = fb_counts.total();
    if (fb_replaced > 0) {
      resizer_.updateParasiticsAndTiming();
    }
    const DesignSnap fb_after
        = fb_replaced > 0 ? computeDesignSnap(margin) : pre;
    const bool fb_over_area = resizer_.overMaxArea();
    if (shouldAccept(pre, fb_after, fb_replaced, fb_over_area, margin)) {
      resizer_.journalEnd();
      recordCommittedCounts(fb_counts);
      post = fb_after;
      logger_->info(
          RSZ,
          425,
          "PRIMAL_DUAL: full pass rolled back; accepted {} upsize/faster-Vt "
          "replacements (filtered {} downsizes).",
          fb_replaced,
          replaced - fb_replaced);
      return fb_replaced;
    }
    resizer_.journalRestore();
    if (fb_replaced > 0) {
      resizer_.recountDesignAreaAfterUndo();
    }
  }

  if (replaced > 0) {
    logger_->info(
        RSZ,
        422,
        "PRIMAL_DUAL: rolled back {} tentative replacements (OpenSTA WNS {} "
        "-> {}, TNS {} -> {}, cap_viol {} -> {}, slew_viol {} -> {}, "
        "overMaxArea={}).",
        replaced,
        sta::delayAsString(pre.wns, 3, sta_),
        sta::delayAsString(after.wns, 3, sta_),
        sta::delayAsString(pre.tns, 1, sta_),
        sta::delayAsString(after.tns, 1, sta_),
        pre.cap_violations,
        after.cap_violations,
        pre.slew_violations,
        after.slew_violations,
        over_area);
    post = computeDesignSnap(margin);
  } else {
    post = pre;
  }
  return 0;
}

void PrimalDualPolicy::iterate()
{
  if (converged_) {
    return;
  }

  sta_->findRequireds();
  const float margin = static_cast<float>(config_.setup_slack_margin);
  const DesignSnap pre = computeDesignSnap(margin);
  bool gpu_active = false;
  if (backend_ == PrimalDualBackend::kGpu) {
    gpu_active = PrimalDualSolver::gpuCompiledIn();
  } else if (backend_ == PrimalDualBackend::kAuto) {
    gpu_active = PrimalDualSolver::gpuRuntimeEnabled();
  }
  if (shouldSkipBeforeSolve(pre, gpu_active)) {
    logger_->info(RSZ,
                  424,
                  "PRIMAL_DUAL: skipping full-chip pass ({} failing endpoints, "
                  "{} leaf instances).",
                  pre.failing_endpoints,
                  pre.leaf_instances);
    markRunComplete(true);
    return;
  }

  const sta::Scene* const target_scene = selectWorstSetupScene(sta_, max_);
  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, target_scene);
  if (built.graph.num_sizable == 0) {
    logger_->info(
        RSZ,
        423,
        "PRIMAL_DUAL: 0 sizable instances found; leaving netlist unchanged.");
    markRunComplete(true);
    return;
  }

  // Setup-repair objective weights: prioritize WNS/TNS closure while keeping
  // light leakage and dynamic-capacitance regularization.
  PrimalDualConfig pd_cfg;
  pd_cfg.num_steps = resolveNumSteps(pre, gpu_active, config_.max_iterations);
  pd_cfg.kkt_polish_iters = 4;
  pd_cfg.w_tns = 160.0f;
  pd_cfg.w_wns = 60.0f;
  pd_cfg.w_leak = 1.5f;
  pd_cfg.w_dyn_cap = 1.5f;
  pd_cfg.setup_slack_margin = margin;

  PrimalDualSolver solver(backend_);
  solver.load(built.graph);
  const PrimalDualResult res = solver.solve(pd_cfg);

  DesignSnap post = pre;
  const int kept_replacements
      = commitOrRollback(built, res.best_k, pre, margin, post);
  logSummary(solver.isGpuActive() ? "GPU" : "CPU",
             res,
             built.graph.num_sizable,
             kept_replacements,
             pre,
             post);
  markRunComplete(true);
}

}  // namespace rsz
