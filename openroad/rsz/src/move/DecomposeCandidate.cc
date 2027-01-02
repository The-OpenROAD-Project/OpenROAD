// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DecomposeCandidate.hh"

#include <utility>
#include <vector>

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "decompose/BoundarySlewWatch.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"

namespace rsz {

DecomposeCandidate::DecomposeCandidate(Resizer& resizer,
                                       const Target& target,
                                       LogicDecomposer& decomposer,
                                       DecompPlan plan)
    : MoveCandidate(resizer, target),
      decomposer_(decomposer),
      plan_(std::move(plan))
{
}

Estimate DecomposeCandidate::estimate()
{
  if (!plan_.valid()) {
    return {.legal = false, .score = 0.0f};
  }
  return {
      .legal = true,
      .score = plan_.slack_gain,
      .raw_gain = plan_.raw_gain,
      .reason = failReasonName(FailReason::kEstimateLegal),
  };
}

MoveResult DecomposeCandidate::apply()
{
  if (resizer_.overMaxArea()) {
    return rejectedMove();
  }
  odb::dbBlock* block = resizer_.block();
  BoundarySlewWatch watch = BoundarySlewWatch::capture(resizer_, plan_);
  odb::dbDatabase::beginEco(block);
  std::vector<sta::Instance*> created;
  const bool applied = decomposer_.applyPlan(plan_, created);
  if (!applied) {
    odb::dbDatabase::commitEco(block);
    return rejectedMove();
  }
  // An inactive watch (no boundary limits) checks nothing.
  if (watch.active()) {
    watch.recordCreatedInsts(resizer_, created);
    resizer_.updateParasiticsAndTiming();
    if (watch.violated(resizer_)) {
      // Undo the decomposition and tell the caller its paths are stale.
      resizer_.undoEcoAndUpdateTiming();
      MoveResult result = rejectedMove();
      result.edit_undone = true;
      return result;
    }
  }
  odb::dbDatabase::commitEco(block);
  return {
      .accepted = true,
      .type = MoveType::kDecompose,
      .move_count = 1,
      .touched_instances = std::move(created),
  };
}

}  // namespace rsz
