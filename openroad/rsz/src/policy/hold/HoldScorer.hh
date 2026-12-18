// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <limits>

#include "engine/OptimizerTypes.hh"
#include "move/MoveScorer.hh"

namespace rsz {

class CellSwapCandidate;
class HoldBufferCandidate;
class HoldSlowdownCache;

// Inputs to the unified cost-normalized hold score: effective_relief / C_move.
struct HoldMoveScoreInput
{
  float effective_relief{0.0f};
  float hold_gain{0.0f};
  float max_covered_deficit{0.0f};
  // Worst per-arc or per-load setup_cost / setup_headroom in [0, 1].
  float setup_headroom_ratio{0.0f};
  // Zero for bufferless slowdown; buffer chain length for hold buffering.
  int buffer_count{0};
  // Candidate buffer area divided by primary hold buffer area.
  float buffer_area_ratio{0.0f};
  // Excess HPWL growth ratio for grouped hold-buffer loads (0 for slowdown or
  // single-load buffering).
  float wire_detour_ratio{0.0f};
  // Relative leakage/area savings clamp(1 - cost_ratio, 0, 1) for slowdown.
  float cost_savings{0.0f};
};

// Compute unified minimal-perturbation score = effective_relief / C_move
// (with a strictly secondary slowdown tie-break), keeping C_move >= 1.0.
float computeHoldMoveScore(const HoldMoveScoreInput& in);

// Worker-safe double-dispatch scorer for HoldPolicy.  Scores both bufferless
// slowdown (CellSwapCandidate: kVtSwap / kSizeDown) and shared hold delay
// buffering (HoldBufferCandidate: kHoldBuffer) on a unified minimal-
// perturbation cost-normalized scale.
class HoldScorer : public MoveScorer
{
 public:
  explicit HoldScorer(const HoldSlowdownCache& slowdown_cache)
      : slowdown_cache_(slowdown_cache)
  {
  }

  Estimate score(const CellSwapCandidate& candidate) const override;
  Estimate score(const HoldBufferCandidate& candidate) const override;

  // Minimum post-move setup margin across all max-corner arcs with positive
  // slowdown: min_i(setup_headroom_i - est_setup_cost_i).  Called on the main
  // thread during batch budget admission for winning slowdown candidates.
  float slowdownRemainingSetupHeadroom(
      const CellSwapCandidate& candidate) const;

 private:
  struct MaxCornerResult
  {
    bool legal{false};
    std::string_view reject_reason;
    float max_setup_cost{0.0f};
    float min_remaining_setup_headroom{std::numeric_limits<float>::infinity()};
    float max_setup_headroom_ratio{0.0f};
  };

  MaxCornerResult checkSlowdownMaxCorner(
      const CellSwapCandidate& candidate) const;

  const HoldSlowdownCache& slowdown_cache_;
};

}  // namespace rsz
