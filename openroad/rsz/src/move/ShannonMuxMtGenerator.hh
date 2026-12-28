// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"
#include "ShannonMuxGenerator.hh"

namespace rsz {

// PARALLEL_EVAL move generator for Shannon expansion / MUX-based critical
// signal isolation. prepareInputs() captures the cone timing snapshot on the
// main thread; generate() runs cofactoring and scoring on worker threads.
class ShannonMuxMtGenerator : public ShannonMuxGenerator
{
 public:
  // === Construction =========================================================
  explicit ShannonMuxMtGenerator(const GeneratorContext& context);

  // === MoveGenerator API ====================================================
  void startPhase(size_t worker_count) override;
  void finishPhase() override;
  void prepareInputs(Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

 private:
  // Main-thread per-batch net load cache; invalidated whenever the netlist
  // changes (committer_.netlistEdits() advances) or the phase finishes.
  mutable ShannonNetTimingCache net_timing_cache_;
  mutable int cached_netlist_edits_{-1};
};

}  // namespace rsz
