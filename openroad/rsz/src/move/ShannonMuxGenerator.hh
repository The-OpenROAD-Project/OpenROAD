// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"

namespace rsz {

// Serial move generator for Shannon expansion / MUX-based critical signal
// isolation. Runs in LEGACY, WNS_PATH, WNS_CONE, TNS, ENDPOINT_FANIN, and
// STARTPOINT_FANOUT policies when listed in -sequence.
class ShannonMuxGenerator : public MoveGenerator
{
 public:
  // === Construction =========================================================
  explicit ShannonMuxGenerator(const GeneratorContext& context);

  // === MoveGenerator API ====================================================
  MoveType type() const override { return MoveType::kShannonMux; }
  bool isApplicable(const Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

 protected:
  ShannonExtractOptions makeExtractOptions(
      ShannonNetTimingCache* net_cache) const;
  std::vector<std::unique_ptr<MoveCandidate>> makeCandidatesFromSnapshots(
      const Target& target,
      const std::vector<std::shared_ptr<const ShannonConeSnapshot>>& snapshots,
      float min_raw_gain) const;
};

}  // namespace rsz
