// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "decompose/LogicDecomposer.hh"

namespace rsz {

class DecomposeCandidate : public MoveCandidate
{
 public:
  DecomposeCandidate(Resizer& resizer,
                     const Target& target,
                     LogicDecomposer& decomposer,
                     DecompPlan plan);

  MoveType type() const override { return MoveType::kDecompose; }
  Estimate estimate() override;
  MoveResult apply() override;

 private:
  LogicDecomposer& decomposer_;
  DecompPlan plan_;
};

}  // namespace rsz
