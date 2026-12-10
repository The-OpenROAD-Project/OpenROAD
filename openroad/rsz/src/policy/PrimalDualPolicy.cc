// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PrimalDualPolicy.hh"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "OptimizationPolicy.hh"
#include "OptimizerTypes.hh"
#include "PrimalDualGraph.hh"
#include "PrimalDualGraphBuilder.hh"
#include "PrimalDualSolver.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/LibertyClass.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sta.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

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

PrimalDualPolicy::DesignSnap PrimalDualPolicy::computeDesignSnap() const
{
  DesignSnap snap;
  snap.wns = sta::delayAsFloat(sta_->worstSlack(max_));
  snap.tns = sta::delayAsFloat(sta_->totalNegativeSlack(max_));
  snap.cap_violations = static_cast<int>(sta_->maxCapacitanceViolationCount());
  snap.slew_violations = static_cast<int>(sta_->maxSlewViolationCount());

  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network_->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    sta::LibertyCell* cell = network_->libertyCell(inst);
    if (cell == nullptr) {
      continue;
    }
    ++snap.instances;
    const std::optional<float> leak = resizer_.cellLeakage(cell);
    if (leak.has_value()) {
      snap.total_leakage += *leak;
    }
    snap.total_area += cellAreaMeters(resizer_, db_network_, cell);
  }
  return snap;
}

bool PrimalDualPolicy::shouldAccept(const DesignSnap& pre,
                                    const DesignSnap& after,
                                    const int replaced,
                                    const bool over_area) const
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
  const bool wns_ok
      = sta::fuzzyGreaterEqual(after.wns, pre.wns - eps)
        || sta::fuzzyGreaterEqual(after.wns, config_.setup_slack_margin);
  if (!wns_ok) {
    return false;
  }
  const bool tns_regressed = sta::fuzzyLess(after.tns, pre.tns - eps);
  if (!wns_improved && tns_regressed) {
    return false;
  }
  const bool tns_improved = sta::fuzzyGreater(after.tns, pre.tns + eps);
  const bool leak_improved
      = after.total_leakage < pre.total_leakage * (1.0 - 1.0e-6);
  const bool erc_improved = (after.cap_violations < pre.cap_violations)
                            || (after.slew_violations < pre.slew_violations);
  return wns_improved || tns_improved || leak_improved || erc_improved;
}

void PrimalDualPolicy::logSummary(const char* backend_name,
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

void PrimalDualPolicy::iterate()
{
  if (converged_) {
    return;
  }

  sta_->findRequireds();
  const DesignSnap pre = computeDesignSnap();

  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  if (built.graph.num_sizable == 0) {
    logger_->info(
        RSZ,
        423,
        "PRIMAL_DUAL: 0 sizable instances found; leaving netlist unchanged.");
    markRunComplete(true);
    return;
  }

  PrimalDualConfig pd_cfg;
  pd_cfg.setup_slack_margin = config_.setup_slack_margin;
  if (config_.max_iterations > 0) {
    pd_cfg.num_steps = config_.max_iterations;
  }

  PrimalDualSolver solver(backend_);
  solver.load(built.graph);
  const PrimalDualResult res = solver.solve(pd_cfg);

  resizer_.journalBegin();
  int replaced = 0;
  for (int32_t i = 0; i < built.graph.num_sizable; ++i) {
    const int32_t k_new = res.best_k[i];
    if (k_new == built.graph.inst_init_k[i] || k_new < 0
        || static_cast<size_t>(k_new) >= built.sizable_cands[i].size()) {
      continue;
    }
    if (resizer_.replaceCell(
            built.sizable_insts[i], built.sizable_cands[i][k_new], true)) {
      ++replaced;
    }
  }
  if (replaced > 0) {
    estimate_parasitics_->updateParasitics();
    sta_->findRequireds();
  }

  const DesignSnap after = computeDesignSnap();
  const bool over_area = resizer_.overMaxArea();
  const bool accept = shouldAccept(pre, after, replaced, over_area);

  if (accept) {
    resizer_.journalEnd();
  } else {
    resizer_.journalRestore();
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
    }
  }

  const DesignSnap post = accept ? after : computeDesignSnap();
  logSummary(solver.backendName(),
             res,
             built.graph.num_sizable,
             accept ? replaced : 0,
             pre,
             post);
  markRunComplete(true);
}

}  // namespace rsz
