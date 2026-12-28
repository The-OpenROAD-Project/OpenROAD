// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"

namespace rsz {

// Candidate for Shannon expansion / MUX-based critical signal isolation.
// Shared by both ShannonMuxGenerator (serial) and ShannonMuxMtGenerator
// (PARALLEL_EVAL): holds the pre-computed ShannonPlan and applies it on the
// main thread under MoveCommitter's ECO journal.
class ShannonMuxCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  ShannonMuxCandidate(Resizer& resizer,
                      const Target& target,
                      std::shared_ptr<const ShannonConeSnapshot> snapshot,
                      ShannonPlan plan);

  // === MoveCandidate API ====================================================
  MoveType type() const override { return MoveType::kShannonMux; }
  Estimate estimate() override;
  MoveResult apply() override;
  MoveImpact impact() const override;

 private:
  // === Candidate state ======================================================
  std::shared_ptr<const ShannonConeSnapshot> snapshot_;
  ShannonPlan plan_;
};

}  // namespace rsz
