// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "ShannonMuxMtGenerator.hh"

#include <cstddef>
#include <memory>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"
#include "ShannonMuxGenerator.hh"
#include "rsz/Resizer.hh"

namespace rsz {

ShannonMuxMtGenerator::ShannonMuxMtGenerator(const GeneratorContext& context)
    : ShannonMuxGenerator(context)
{
}

void ShannonMuxMtGenerator::startPhase(const size_t /*worker_count*/)
{
  resizer_.ensureShannonCellIndex();
  net_timing_cache_.clear();
  cached_netlist_edits_ = -1;
}

void ShannonMuxMtGenerator::finishPhase()
{
  net_timing_cache_ = {};
  cached_netlist_edits_ = -1;
}

void ShannonMuxMtGenerator::prepareInputs(Target& target) const
{
  const int edits = committer_.netlistEdits();
  if (edits != cached_netlist_edits_) {
    net_timing_cache_.clear();
    cached_netlist_edits_ = edits;
  }

  target.shannon_mux_inputs = extractShannonCones(
      resizer_, target, makeExtractOptions(&net_timing_cache_));
}

std::vector<std::unique_ptr<MoveCandidate>> ShannonMuxMtGenerator::generate(
    const Target& target)
{
  return makeCandidatesFromSnapshots(target,
                                     target.shannon_mux_inputs,
                                     policy_config_.shannon_mux_mt_min_gain);
}

}  // namespace rsz
