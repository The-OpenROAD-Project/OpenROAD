// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DecomposeMtGenerator.hh"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "DecomposeMtCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

namespace {

// Slightly larger slack-gain floor (1.5 ps) for parallel multi-move batches to
// absorb batch-level parasitic coupling.
constexpr float kMinMtDecomposeGainSec = 1.5e-12f;

}  // namespace

bool DecomposeMtGenerator::isSupported() const
{
  return !LogicDecomposer::warnIfUnsupportedMoveParasitics(resizer_);
}

DecomposeMtGenerator::DecomposeMtGenerator(const GeneratorContext& context)
    : MoveGenerator(context), decomposer_(context.resizer)
{
}

void DecomposeMtGenerator::startPhase(const size_t worker_count)
{
  static_cast<void>(worker_count);
  if (decomposer_.prepareForMovePhase()) {
    decomposer_.setBatchUpstreamCacheEnabled(true);
  }
}

void DecomposeMtGenerator::finishPhase()
{
  decomposer_.setBatchUpstreamCacheEnabled(false);
}

bool DecomposeMtGenerator::isApplicable(const Target& target) const
{
  if (!MoveGenerator::isApplicable(target)) {
    return false;
  }
  sta::Instance* inst = target.inst(resizer_);
  if (inst == nullptr
      || committer_.hasPendingMoves(MoveType::kDecompose, inst)) {
    return false;
  }
  if (decomposer_.isMoveTarget(inst)) {
    return true;
  }
  return tail_active_ && target.fanout == 1
         && decomposer_.isSupergateDriverTarget(inst);
}

void DecomposeMtGenerator::prepareInputs(Target& target) const
{
  sta::Instance* inst = target.inst(resizer_);
  if (inst == nullptr) {
    return;
  }
  const bool prop_clk = decomposer_.phaseHasPropagatedClock();
  target.decomp_input
      = decomposer_.prepareInstance(inst,
                                    /*skew_safe=*/!prop_clk,
                                    /*allow_supergate=*/tail_active_,
                                    prop_clk,
                                    /*supergate_skew_safe=*/tail_active_);
}

std::vector<std::unique_ptr<MoveCandidate>> DecomposeMtGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  if (target.decomp_input == nullptr) {
    return candidates;
  }
  const float min_gain = kMinMtDecomposeGainSec * decomposer_.fo4TimeScale();
  DecompPlan plan
      = decomposer_.planPrepared(*target.decomp_input, min_gain, tail_active_);
  if (plan.valid()) {
    candidates.push_back(std::make_unique<DecomposeMtCandidate>(
        resizer_,
        target,
        decomposer_,
        std::make_shared<const DecompPlan>(std::move(plan))));
  }
  return candidates;
}

}  // namespace rsz
