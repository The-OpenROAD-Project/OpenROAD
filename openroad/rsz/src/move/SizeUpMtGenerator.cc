// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "SizeUpMtGenerator.hh"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "BufferSiteFinder.hh"
#include "MoveCandidate.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "RepairSetupProfiler.hh"
#include "SequentialTimingEstimator.hh"
#include "SizeUpMtCandidate.hh"
#include "db_sta/dbNetwork.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

SizeUpMtGenerator::SizeUpMtGenerator(const GeneratorContext& context)
    : MoveGenerator(context)
{
}

bool SizeUpMtGenerator::isApplicable(const Target& target) const
{
  sta::Instance* target_inst = target.inst(resizer_);
  return MoveGenerator::isApplicable(target) && target_inst != nullptr
         && !resizer_.dontTouch(target_inst) && !resizer_.isFixed(target_inst)
         && target.estimator_context.has_value();
}

void SizeUpMtGenerator::prepareInputs(Target& target) const
{
  prepareInputCapBudgets(target);

  // Build the replacement options of the target arc here, so generate() on a
  // worker only reads the cache.
  const SelectedArc& target_arc = target.estimator_context->target().arc;
  const SizeUpOptions& options = findSizeUpOptions(
      target_arc.outputPort(), target_arc.scene, target_arc.min_max);

  // -pnr_aware refuses an upsize where it does not fit only when it is
  // applied. An upsize that is refused after it won its target would win
  // again in every batch and keep the target's other moves out, so screen
  // the replacements here.
  target.pnr_refused_upsizes.clear();
  if (!resizer_.pnrAware()) {
    return;
  }
  sta::dbNetwork* network = resizer_.dbNetwork();
  odb::dbInst* db_inst = network->staToDb(target.inst(resizer_));
  BufferSiteFinder& finder = resizer_.bufferSiteFinder();
  for (sta::LibertyCell* replacement : options.cells) {
    if (!finder.upsizeAllowed(db_inst, network->staToDb(replacement))) {
      target.pnr_refused_upsizes.push_back(replacement);
    }
  }
}

std::vector<std::unique_ptr<MoveCandidate>> SizeUpMtGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  sta::Instance* target_inst = target.inst(resizer_);
  const EstimatorContext& estimator_context = target.estimator_context.value();
  const SelectedArc& target_arc = estimator_context.target().arc;
  const SizeUpOptions& options = size_up_options_.at(
      {target_arc.outputPort(), target_arc.scene, target_arc.min_max});
  if (options.dual_rf_rejects > 0) {
    RepairSetupProfiler::event("dual_rf_drive_guard_rejects",
                               options.dual_rf_rejects,
                               moveName(MoveType::kSizeUp));
  }

  const std::vector<sta::LibertyCell*>& replacements = options.cells;

  // Fanin max-cap headroom is instance-level, captured once per target.
  const std::vector<Resizer::InputCapBudget>& budgets = inputCapBudgets(target);
  std::vector<sta::LibertyCell*> fitting;
  std::vector<float> cost_ratios;
  for (size_t i = 0; i < replacements.size(); ++i) {
    sta::LibertyCell* replacement = replacements[i];
    if (std::ranges::find(target.pnr_refused_upsizes, replacement)
        != target.pnr_refused_upsizes.end()) {
      RepairSetupProfiler::event(
          "pnr_refused_upsizes", 1, moveName(MoveType::kSizeUp));
      continue;
    }
    if (!resizer_.replacementFitsInputCapBudgets(budgets, replacement)) {
      RepairSetupProfiler::event(
          "max_cap_rejects", 1, moveName(MoveType::kSizeUp));
      continue;
    }
    fitting.push_back(replacement);
    cost_ratios.push_back(options.cost_ratios[i]);
  }

  // The cheapest fitting size keeps its full score; a larger one pays only
  // its extra cost.
  const std::vector<float> cost_divisors = relativeCellCosts(cost_ratios);
  candidates.reserve(fitting.size());
  for (size_t i = 0; i < fitting.size(); ++i) {
    candidates.push_back(std::make_unique<SizeUpMtCandidate>(
        resizer_, target, target_inst, fitting[i], cost_divisors[i]));
  }
  return candidates;
}

const SizeUpMtGenerator::SizeUpOptions& SizeUpMtGenerator::findSizeUpOptions(
    const sta::LibertyPort* drvr_port,
    const sta::Scene* scene,
    const sta::MinMax* min_max) const
{
  const SizeUpOptionKey key{drvr_port, scene, min_max};
  std::map<SizeUpOptionKey, SizeUpOptions>::iterator cached
      = size_up_options_.find(key);
  if (cached == size_up_options_.end()) {
    cached = size_up_options_
                 .emplace(key, buildSizeUpOptions(drvr_port, scene, min_max))
                 .first;
  }

  return cached->second;
}

SizeUpMtGenerator::SizeUpOptions SizeUpMtGenerator::buildSizeUpOptions(
    const sta::LibertyPort* drvr_port,
    const sta::Scene* scene,
    const sta::MinMax* min_max) const
{
  SizeUpOptions options;
  std::vector<sta::LibertyCell*>& replacements = options.cells;
  if (drvr_port == nullptr || scene == nullptr || min_max == nullptr) {
    return options;
  }

  const int lib_ap = scene->libertyIndex(min_max);
  sta::LibertyCell* cell = drvr_port->libertyCell();
  sta::LibertyCellSeq swappable_cells = resizer_.getSwappableCells(cell);
  if (swappable_cells.empty()) {
    return options;
  }

  const std::string& drvr_port_name = drvr_port->name();

  const sta::LibertyPort* scene_drvr_port = drvr_port->scenePort(lib_ap);
  if (scene_drvr_port == nullptr) {
    return options;
  }

  const bool bank = SequentialTimingEstimator::isRegisterBank(cell);
  const float drive_r = scene_drvr_port->driveResistance();
  // A cell more than size_up_mt_max_drive_ratio times stronger grows the input
  // capacitance by about the same factor, so the jump is bounded.
  const float max_ratio = policy_config_.size_up_mt_max_drive_ratio;
  const bool limit_ratio = max_ratio > 0.0f && drive_r > 0.0f;
  const float min_drive_r = limit_ratio ? drive_r / max_ratio : 0.0f;
  odb::dbMaster* current_master = resizer_.dbNetwork()->staToDb(cell);
  // The current cell's costs, shared by every swap below.
  const CellCosts cell_costs = cellCosts(cell);
  for (sta::LibertyCell* swappable : swappable_cells) {
    if (swappable == cell) {
      continue;
    }
    odb::dbMaster* swappable_master = resizer_.dbNetwork()->staToDb(swappable);
    if (current_master == nullptr || swappable_master == nullptr) {
      continue;
    }

    // Keep size-up in the same VT class so VT changes stay owned by kVtSwap.
    if (resizer_.cellVTType(current_master).vt_index
        != resizer_.cellVTType(swappable_master).vt_index) {
      continue;
    }

    sta::LibertyCell* swappable_corner = swappable->sceneCell(lib_ap);
    if (swappable_corner == nullptr) {
      continue;
    }
    sta::LibertyPort* swappable_drvr
        = swappable_corner->findLibertyPort(drvr_port_name);
    if (swappable_drvr == nullptr) {
      continue;
    }
    if (!bank && policy_config_.dual_rf_drive_guard
        && !driveResNoHigherOnBothRf(scene_drvr_port, swappable_drvr)) {
      ++options.dual_rf_rejects;
      continue;
    }
    // Keep every equivalent cell that does not weaken drive resistance and let
    // candidate::estimate require a strict delay improvement.
    const float swappable_drive_r = swappable_drvr->driveResistance();
    // A larger register bank can improve its worst bit even when this Q gets
    // slower.
    const bool size_up
        = bank ? swappable_master->getArea() >= current_master->getArea()
               : swappable_drive_r <= drive_r;
    if (size_up && (!limit_ratio || swappable_drive_r >= min_drive_r)) {
      // As in SizeUpGenerator::upsizeCell, a cell without a cost on a metric
      // both cells have is not a candidate.  cellLeakage() fills a cache, so
      // the costs are found here on the main thread.
      const std::optional<float> cost_ratio
          = cellCostRatio(cell_costs, swappable);
      if (!cost_ratio) {
        continue;
      }
      replacements.push_back(swappable);
      options.cost_ratios.push_back(*cost_ratio);
    }
  }
  return options;
}

}  // namespace rsz
