// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "DelayEstimator.hh"
#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class LibertyCell;
}  // namespace sta

namespace rsz {

// MT-safe VT-swap candidate scored from a prepared EstimatorContext, or for
// a flip-flop target from its prepared SequentialTimingEstimator.
//
// Same concept as VtSwapCandidate but estimate() reads from a prepared
// EstimatorContext (built on the main thread and stored on Target) and
// evaluates the Liberty table model locally, making it thread-safe for
// parallel evaluation on worker threads. apply() still runs on the main
// thread via Resizer::replaceCell.
class VtSwapMtCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  // Scores from target.estimator_context, or for a flip-flop target from
  // target.sequential_timing_estimator; the one used must be prepared.
  VtSwapMtCandidate(Resizer& resizer,
                    const Target& target,
                    sta::Instance* inst,
                    sta::LibertyCell* candidate_cell,
                    float cost_divisor);

  // === MoveCandidate API ====================================================
  Estimate estimate() override;
  MoveResult apply() override;
  MoveImpact impact() const override;
  // Side pins whose slack the estimate charged: the other loads of the cell's
  // input nets and, for a flip-flop, its own data inputs and outputs.
  // Guarded means the caller re-checks them after the timing update and
  // reverts the move when one falls below the WNS before the move.
  std::vector<const sta::Pin*> guardedSidePins() const override;
  MoveType type() const override { return MoveType::kVtSwap; }
  const sta::Instance* replacedInstance() const override { return inst_; }

 protected:
  // === Candidate state ======================================================
  sta::Instance* inst_{nullptr};
  sta::LibertyCell* current_cell_{nullptr};
  sta::LibertyCell* candidate_cell_{nullptr};
  // Relative cell cost of the candidate among the target's VTs, at least 1
  // (relativeCellCosts()).
  const float cost_divisor_;

 private:
  // A positive score per unit of the candidate's relative cost.
  float costScaled(float score) const;
};

}  // namespace rsz
