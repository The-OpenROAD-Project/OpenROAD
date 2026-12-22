// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"

namespace rsz {

// MT form of SplitLoad.  On the main thread, prepareInputs() picks the less
// critical half of the loads and the buffer.  The candidate scores the move
// from prepared data.
class SplitLoadGenerator : public MoveGenerator
{
 public:
  // === Construction =========================================================
  explicit SplitLoadGenerator(const GeneratorContext& context);

  // === MoveGenerator API ====================================================
  MoveType type() const override { return MoveType::kSplitLoad; }
  const char* name() const override { return "SplitLoadMove"; }
  PrepareCacheMask prepareRequirements() const override
  {
    return kEstimatorContextCache;
  }
  bool isApplicable(const Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

  // Main thread, before generate(): picks the less critical half of the
  // loads (top-level ports stay), estimates the loading change and sizes the
  // new buffer.  Stores the split in target.split_load_input, which stays
  // null when the target cannot be split.
  void prepareInputs(Target& target) const override;
};

}  // namespace rsz
