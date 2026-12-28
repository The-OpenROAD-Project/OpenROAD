// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "ShannonMuxGenerator.hh"

#include <memory>
#include <utility>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"
#include "ShannonMuxCandidate.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"
#include "sta/Search.hh"

namespace rsz {

ShannonMuxGenerator::ShannonMuxGenerator(const GeneratorContext& context)
    : MoveGenerator(context)
{
}

bool ShannonMuxGenerator::isApplicable(const Target& target) const
{
  if (!MoveGenerator::isApplicable(target)) {
    return false;
  }

  sta::Instance* inst = target.inst(resizer_);
  return isShannonRootEligible(resizer_, inst)
         && !committer_.hasMoves(MoveType::kShannonMux, inst);
}

ShannonExtractOptions ShannonMuxGenerator::makeExtractOptions(
    ShannonNetTimingCache* net_cache) const
{
  return {
      .critical_load_pins
      = policy_config_.fanin_side_loss ? critical_load_pins_ : nullptr,
      .off_path_weight = policy_config_.fanin_side_offpath_weight,
      .side_floor_margin = policy_config_.side_floor_margin,
      .fanin_side_loss_weight = policy_config_.fanin_side_loss_weight,
      .slack_margin = static_cast<float>(run_config_.setup_slack_margin),
      .net_cache = net_cache,
  };
}

std::vector<std::unique_ptr<MoveCandidate>>
ShannonMuxGenerator::makeCandidatesFromSnapshots(
    const Target& target,
    const std::vector<std::shared_ptr<const ShannonConeSnapshot>>& snapshots,
    const float min_raw_gain) const
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  auto best = selectBestShannonPlan(
      snapshots, resizer_.shannonCellIndex(), min_raw_gain);
  if (best.has_value()) {
    candidates.push_back(std::make_unique<ShannonMuxCandidate>(
        resizer_, target, std::move(best->snapshot), std::move(best->plan)));
  }
  return candidates;
}

std::vector<std::unique_ptr<MoveCandidate>> ShannonMuxGenerator::generate(
    const Target& target)
{
  if (!isApplicable(target)) {
    return {};
  }

  // When an earlier move in the same serial pass mutated the netlist (leaving
  // parasitics pending or STA arrivals invalid), or when parasitics come from
  // external SPEF (where pendingNetCount() stays 0 across edits), drop cached
  // sta::Path* pointers so extractShannonCones() queries a live worst-slack
  // path.
  est::EstimateParasitics* estimate_parasitics = resizer_.estimateParasitics();
  const bool drop_cached_paths
      = estimate_parasitics->pendingNetCount() > 0
        || !resizer_.sta()->search()->arrivalsValid()
        || !estimate_parasitics->haveEstimatedParasitics();

  ShannonExtractOptions options = makeExtractOptions(/*net_cache=*/nullptr);
  options.ignore_cached_paths = drop_cached_paths;
  const auto snapshots = extractShannonCones(resizer_, target, options);
  return makeCandidatesFromSnapshots(target, snapshots, /*min_raw_gain=*/0.0f);
}

}  // namespace rsz
