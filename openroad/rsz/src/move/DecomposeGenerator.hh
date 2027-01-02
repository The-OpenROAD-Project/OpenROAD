// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "decompose/LogicDecomposer.hh"

namespace rsz {

class DecomposeGenerator : public MoveGenerator
{
 public:
  explicit DecomposeGenerator(const GeneratorContext& context);

  MoveType type() const override { return MoveType::kDecompose; }
  const char* name() const override { return "DecomposeMove"; }
  bool mayUndoEdit() const override { return true; }
  void startPhase(size_t worker_count) override;
  bool isApplicable(const Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

 private:
  LogicDecomposer decomposer_;
};

}  // namespace rsz
