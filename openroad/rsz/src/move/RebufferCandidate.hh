// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "Rebuffer.hh"
#include "engine/OptimizerTypes.hh"
#include "estimator/TimingEstimator.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveScorer.hh"
#include "odb/geom.h"

namespace rsz {

// Domain-neutral physical buffer-tree insertion proposal.  Objective scoring
// lives in policy/.
class RebufferCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  // side_contexts lists the plan's other loads with their current slack.
  RebufferCandidate(Resizer& resizer,
                    const Target& target,
                    const RebufferTreePlan& plan,
                    std::vector<BufferTreeSidePathContext> side_contexts = {});

  // === MoveCandidate API ====================================================
  Estimate accept(const MoveScorer& scorer) const override
  {
    return scorer.score(*this);
  }
  MoveResult apply() override;
  MoveType type() const override { return MoveType::kBuffer; }
  MoveImpact impact() const override;
  std::vector<const sta::Pin*> guardedSidePins() const override;
  // The tree plan and its side contexts, for policy scoring and accuracy
  // reporting.
  const RebufferTreePlan& plan() const { return plan_; }
  const std::vector<BufferTreeSidePathContext>& sideContexts() const
  {
    return side_contexts_;
  }

 private:
  std::string logName() const;

  // === Candidate state ======================================================
  RebufferTreePlan plan_;
  std::vector<BufferTreeSidePathContext> side_contexts_;
};

}  // namespace rsz
