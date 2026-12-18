// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveScorer.hh"
#include "rsz/Resizer.hh"

namespace rsz {

// Domain-neutral MT-safe buffer-removal proposal.  apply() merges the buffer's
// input and output nets and deletes the buffer.  Objective scoring lives in
// policy/.
class UnbufferCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  UnbufferCandidate(Resizer& resizer, const Target& target);

  // === MoveCandidate API ====================================================
  Estimate accept(const MoveScorer& scorer) const override
  {
    return scorer.score(*this);
  }
  MoveResult apply() override;
  MoveType type() const override { return MoveType::kUnbuffer; }
  // The input net takes over the loads, the output net goes, and the upstream
  // driver and every load see new timing.
  MoveImpact impact() const override;
};

}  // namespace rsz
