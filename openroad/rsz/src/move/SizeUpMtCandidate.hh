// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "DelayEstimator.hh"
#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "rsz/Resizer.hh"

namespace sta {
class LibertyCell;
class Pin;
class Instance;
}  // namespace sta

namespace rsz {

// MT-safe size-up candidate scored from a prepared EstimatorContext, or for
// a flip-flop target from its prepared SequentialTimingEstimator.
//
// Unlike the legacy SizeUpCandidate which queries STA on the fly, this
// variant receives a state of the timing arc (EstimatorContext) built on
// the main thread and stored in Target. estimate() evaluates the Liberty table
// model purely from that snapshot (thread-safe; no STA mutation), so MT
// policies can run it on worker threads. apply() still
// executes on the main thread via Resizer::replaceCell.
class SizeUpMtCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  // Scores from target.estimator_context, or for a flip-flop target from
  // target.sequential_timing_estimator; the one used must be prepared.
  SizeUpMtCandidate(Resizer& resizer,
                    const Target& target,
                    sta::Instance* inst,
                    sta::LibertyCell* replacement,
                    float cost_divisor);

  // === MoveCandidate API ====================================================
  Estimate estimate() override;
  MoveResult apply() override;
  MoveType type() const override { return MoveType::kSizeUp; }
  const sta::Instance* replacedInstance() const override { return inst_; }
  MoveImpact impact() const override;
  std::vector<const sta::Pin*> guardedSidePins() const override
  {
    return cellSwapSidePins();
  }

 private:
  std::string logName() const;
  // A positive score per unit of the replacement's relative cost.
  float costScaled(float score) const;

  // === Candidate state ======================================================
  sta::Instance* inst_{nullptr};
  sta::LibertyCell* current_cell_{nullptr};
  sta::LibertyCell* replacement_{nullptr};
  // Relative cell cost of the replacement among the target's sizes, at least
  // 1 (relativeCellCosts()).
  const float cost_divisor_;
};

}  // namespace rsz
