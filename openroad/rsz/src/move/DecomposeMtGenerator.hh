// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"

namespace rsz {

class DecomposeMtGenerator : public MoveGenerator
{
 public:
  explicit DecomposeMtGenerator(const GeneratorContext& context);

  MoveType type() const override { return MoveType::kDecompose; }
  const char* name() const override { return "DecomposeMtMove"; }
  bool isSupported() const override;
  void startPhase(size_t worker_count) override;
  void finishPhase() override;
  bool isApplicable(const Target& target) const override;
  void prepareInputs(Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

  void setTailActive(bool active) { tail_active_ = active; }
  float timeScale() const { return decomposer_.fo4TimeScale(); }
  void setTimingModelConfig(const TimingModelConfig& config)
  {
    decomposer_.setTimingModelConfig(config);
  }

 private:
  LogicDecomposer decomposer_;
  bool tail_active_{false};
};

}  // namespace rsz
