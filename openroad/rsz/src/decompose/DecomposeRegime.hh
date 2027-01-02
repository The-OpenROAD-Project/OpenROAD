// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>

#include "DecomposeTypes.hh"

namespace rsz {

// Single source of truth for the 2D (initial violating endpoints, reference
// clock period) adaptive logic-decomposition regime used by both
// SetupParallelEvalPolicy (batch caps, warmup, swap margin, tail work budget)
// and DecomposeMtGenerator (TimingModelConfig scoring weights).
struct DecomposeRegime
{
  // Batches in which decompose is withheld outside the WNS tail.
  int warmup_batches{0};
  // Batch cap on restructuring decompose moves: batch_pct percent of a batch,
  // at most batch_cap; 0 for no cap.
  float batch_pct{0.0f};
  int batch_cap{0};
  // A restructuring decompose must beat the target's best cell swap by this
  // score margin (ps) to win.
  float prefer_swap_ps{0.0f};
  // Multiplier on the WNS tail work budget.
  float tail_work_scale{1.0f};
  // Large-FEP regime enables cone-bottleneck weighting and decompose boost.
  bool large_fep{false};
  // Adaptive timing model weights configured on LogicDecomposer.
  TimingModelConfig timing_model{};
};

DecomposeRegime classifyDecomposeRegime(size_t initial_fep,
                                        float reference_period_sec,
                                        bool is_routed);

}  // namespace rsz
