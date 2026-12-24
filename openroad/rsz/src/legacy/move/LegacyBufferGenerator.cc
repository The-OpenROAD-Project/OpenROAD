// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "legacy/move/LegacyBufferGenerator.hh"

#include <memory>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "legacy/move/LegacyBufferCandidate.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "rsz/Resizer.hh"

namespace rsz {

namespace {

constexpr int kRebufferMaxFanout = 20;

}  // namespace

LegacyBufferGenerator::LegacyBufferGenerator(const GeneratorContext& context)
    : MoveGenerator(context)
{
}

bool LegacyBufferGenerator::isApplicable(const Target& target) const
{
  return MoveGenerator::isApplicable(target) && target.fanout >= 1
         && target.fanout < kRebufferMaxFanout
         && resizer_.okToBufferNet(target.driver_pin)
         && resizer_.canMakeBufferedNet(target.driver_pin);
}

std::vector<std::unique_ptr<MoveCandidate>> LegacyBufferGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  candidates.push_back(std::make_unique<LegacyBufferCandidate>(
      resizer_, target, target.driver_pin));
  return candidates;
}

}  // namespace rsz
