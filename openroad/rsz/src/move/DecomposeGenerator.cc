// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DecomposeGenerator.hh"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "DecomposeCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

namespace {

// Minimum modeled slack gain (1.0 ps) required to replace a cell in sequential
// single-move optimization so netlist churn is avoided on numerical noise.
constexpr float kMinSeqDecomposeGainSec = 1.0e-12f;

}  // namespace

DecomposeGenerator::DecomposeGenerator(const GeneratorContext& context)
    : MoveGenerator(context), decomposer_(context.resizer)
{
}

void DecomposeGenerator::startPhase(const size_t worker_count)
{
  static_cast<void>(worker_count);
  decomposer_.prepareForMovePhase();
}

bool DecomposeGenerator::isApplicable(const Target& target) const
{
  if (!MoveGenerator::isApplicable(target)) {
    return false;
  }
  sta::Instance* inst = target.inst(resizer_);
  return inst != nullptr && !committer_.hasMoves(MoveType::kDecompose, inst)
         && decomposer_.isMoveTarget(inst);
}

std::vector<std::unique_ptr<MoveCandidate>> DecomposeGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  sta::Instance* inst = target.inst(resizer_);
  if (inst == nullptr) {
    return candidates;
  }
  const bool prop_clk = decomposer_.phaseHasPropagatedClock();
  DecompPlan plan = decomposer_.planInstance(inst,
                                             kMinSeqDecomposeGainSec,
                                             !prop_clk,
                                             /*allow_supergate=*/false,
                                             prop_clk);
  if (plan.valid()) {
    candidates.push_back(std::make_unique<DecomposeCandidate>(
        resizer_, target, decomposer_, std::move(plan)));
  }
  return candidates;
}

}  // namespace rsz
