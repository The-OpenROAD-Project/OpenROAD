// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/CellSwap.hh"

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "engine/profile/RepairSetupProfiler.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

// ============================================================================
// CellSwapCandidate
// ============================================================================

CellSwapCandidate::CellSwapCandidate(Resizer& resizer,
                                     const Target& target,
                                     sta::Instance* inst,
                                     sta::LibertyCell* replacement,
                                     const MoveType move_type,
                                     const float cost_divisor)
    : MoveCandidate(resizer, target),
      inst_(inst),
      current_cell_(resizer.network()->libertyCell(inst)),
      replacement_(replacement),
      move_type_(move_type),
      cost_divisor_(cost_divisor)
{
}

const char* CellSwapCandidate::logTag() const
{
  if (move_type_ == MoveType::kSizeUp) {
    return "size_up";
  }
  if (move_type_ == MoveType::kSizeDown) {
    return "size_down";
  }
  return "vt_swap";
}

MoveResult CellSwapCandidate::apply()
{
  // Re-validate max-cap against state mutated earlier in this commit batch:
  // two swaps on loads of one driver could each pass on the pre-batch snapshot
  // yet combine past its limit.  A flip-flop's own outputs are rechecked for
  // max cap and max slew as well.
  if (!replacementKeepsLimits(inst_, replacement_)) {
    debugPrint(resizer_.logger(),
               RSZ,
               "opt_moves",
               1,
               "REJECT {} {}: {} -> {} limit re-check failed",
               logTag(),
               resizer_.network()->pathName(target().driver_pin),
               current_cell_->name(),
               replacement_->name());
    return {
        .accepted = false,
        .type = move_type_,
        .touched_instances = {},
    };
  }

  const bool accepted = resizer_.replaceCell(inst_, replacement_);
  debugPrint(resizer_.logger(),
             RSZ,
             "opt_moves",
             1,
             accepted ? "ACCEPT {} {}: {} -> {}"
                      : "REJECT {} {}: {} -> {} replace failed",
             logTag(),
             resizer_.network()->pathName(target().driver_pin),
             current_cell_->name(),
             replacement_->name());
  return {
      .accepted = accepted,
      .type = move_type_,
      .move_count = accepted ? 1 : 0,
      .touched_instances = accepted ? std::vector<sta::Instance*>{inst_}
                                    : std::vector<sta::Instance*>{},
  };
}

MoveImpact CellSwapCandidate::impact() const
{
  return cellSwapImpact(inst_);
}

std::vector<const sta::Pin*> CellSwapCandidate::guardedSidePins() const
{
  return cellSwapSidePins();
}

std::vector<std::pair<const sta::Pin*, float>>
CellSwapCandidate::guardedSidePinSlacks() const
{
  const std::optional<EstimatorContext>& est_ctx = target().estimator_context;
  if (!est_ctx.has_value()) {
    return {};
  }
  std::vector<std::pair<const sta::Pin*, float>> pins;
  for (const FaninSideNet& side_net : est_ctx->fanin_side_nets) {
    for (const SideLoad& load : side_net.loads) {
      if (load.pin == nullptr
          || (load.on_target && est_ctx->skip_target_side_loads)) {
        continue;
      }
      pins.emplace_back(load.pin, load.slack);
    }
  }
  return pins;
}

// ============================================================================
// CellSwapStrategy & CellSwapGenerator
// ============================================================================

std::unique_ptr<MoveCandidate> CellSwapStrategy::makeCandidate(
    Resizer& resizer,
    const Target& target,
    sta::Instance* inst,
    sta::LibertyCell* replacement,
    const float cost_divisor) const
{
  return std::make_unique<CellSwapCandidate>(
      resizer, target, inst, replacement, moveType(), cost_divisor);
}

CellSwapGenerator::CellSwapGenerator(const GeneratorContext& context,
                                     std::unique_ptr<CellSwapStrategy> strategy)
    : MoveGenerator(context), strategy_(std::move(strategy))
{
}

bool CellSwapGenerator::isApplicable(const Target& target) const
{
  return MoveGenerator::isApplicable(target)
         && strategy_->isApplicable(*this, target);
}

void CellSwapGenerator::prepareInputs(Target& target) const
{
  prepareInputCapBudgets(target);
  strategy_->prepareInputs(*this, target);
}

std::vector<std::unique_ptr<MoveCandidate>> CellSwapGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  const CellSwapStrategy::CandidateOptions options
      = strategy_->enumerate(*this, target);
  if (options.cells.empty()) {
    return candidates;
  }

  const bool has_costs = options.cost_ratios.size() == options.cells.size();
  const std::vector<Resizer::InputCapBudget>& budgets = inputCapBudgets(target);
  std::vector<sta::LibertyCell*> fitting;
  std::vector<float> cost_ratios;
  fitting.reserve(options.cells.size());
  if (has_costs) {
    cost_ratios.reserve(options.cells.size());
  }
  for (size_t i = 0; i < options.cells.size(); ++i) {
    sta::LibertyCell* candidate_cell = options.cells[i];
    if (!resizer_.replacementFitsInputCapBudgets(budgets, candidate_cell)) {
      RepairSetupProfiler::event(
          "max_cap_rejects", 1, moveName(strategy_->moveType()));
      continue;
    }
    fitting.push_back(candidate_cell);
    if (has_costs) {
      cost_ratios.push_back(options.cost_ratios[i]);
    }
  }

  const std::vector<float> cost_divisors
      = has_costs ? relativeCellCosts(cost_ratios)
                  : std::vector<float>(fitting.size(), 1.0f);
  sta::Instance* inst = target.inst(resizer_);
  candidates.reserve(fitting.size());
  for (size_t i = 0; i < fitting.size(); ++i) {
    if (std::unique_ptr<MoveCandidate> candidate = strategy_->makeCandidate(
            resizer_, target, inst, fitting[i], cost_divisors[i])) {
      candidates.push_back(std::move(candidate));
    }
  }
  return candidates;
}

}  // namespace rsz
