// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "move/MoveScorer.hh"

namespace rsz {

// Setup-domain MoveScorer for all six active move/ transforms.
// Worker-safe (const, no OpenDB/STA mutation) and directly composable by
// multi-objective policies.
class SetupScorer : public MoveScorer
{
 public:
  explicit SetupScorer(const OptimizationPolicyConfig& policy_config)
      : policy_config_(policy_config)
  {
  }

  Estimate score(const CellSwapCandidate& candidate) const override;
  Estimate score(const RebufferCandidate& candidate) const override;
  Estimate score(const SplitLoadCandidate& candidate) const override;
  Estimate score(const SwapPinsCandidate& candidate) const override;
  Estimate score(const UnbufferCandidate& candidate) const override;
  Estimate score(const SizeDownFanoutCandidate& candidate) const override;

 private:
  const OptimizationPolicyConfig& policy_config_;
};

}  // namespace rsz
