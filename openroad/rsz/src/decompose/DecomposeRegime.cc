// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DecomposeRegime.hh"

#include <algorithm>
#include <cstddef>

#include "DecomposeTypes.hh"

namespace rsz {

namespace {

// Initial violating endpoint (FEP) counts that bound the 4 decompose regimes.
constexpr size_t kMidFepEndpoints = 500;
constexpr size_t kLargeFepEndpoints = 4000;
constexpr size_t kHugeFepEndpoints = 10000;
// A mid-FEP run above this clock period keeps the small-FEP limits.
constexpr float kDeepPeriodSec = 5.0e-10f;
// WNS tail work budget multiplier of the large-FEP regimes.
constexpr float kLongTailWorkScale = 2.0f;
// Post-route multi-cell restructuring yields more readily to in-place cell
// swaps to preserve existing global-route guides.
constexpr float kPostGrtMaxDecompBatchPct = 15.0f;
constexpr int kPostGrtMaxDecompBatchCap = 64;
constexpr float kPostGrtMinPreferSwapPs = 0.35f;
constexpr float kPostGrtHopViaScale = 1.05f;

}  // namespace

DecomposeRegime classifyDecomposeRegime(const size_t initial_fep,
                                        const float reference_period_sec,
                                        const bool is_routed)
{
  DecomposeRegime regime;
  regime.timing_model = TimingModelConfig{
      .allow_all_one_node = true,
      .driver_fanout_margin = 4.0f,
      .one_node_req_gain_scale = 0.4f,
      .cd_only_cap_penalty = 0.35f,
      .final_cap_retention = 0.25f,
      .post_cts_hop_via_sec = 0.90e-12f,
      .out_slew_deg_sensitivity = 0.20f,
  };

  if (initial_fep < kMidFepEndpoints) {
    regime.warmup_batches = 4;
    regime.batch_pct = 8.0f;
    regime.batch_cap = 24;
    regime.prefer_swap_ps = 0.50f;
  } else if (initial_fep < kLargeFepEndpoints) {
    const bool deep_period = reference_period_sec > kDeepPeriodSec;
    regime.warmup_batches = 4;
    regime.batch_pct = deep_period ? 8.0f : 10.0f;
    regime.batch_cap = deep_period ? 24 : 32;
    regime.prefer_swap_ps = 0.50f;
    if (!deep_period) {
      regime.timing_model.out_slew_deg_sensitivity = 0.45f;
    }
  } else if (initial_fep < kHugeFepEndpoints) {
    regime.warmup_batches = 1;
    regime.batch_pct = 20.0f;
    regime.batch_cap = 128;
    regime.prefer_swap_ps = 0.25f;
    regime.tail_work_scale = kLongTailWorkScale;
    regime.large_fep = true;
    regime.timing_model.cd_only_cap_penalty = 0.20f;
    regime.timing_model.final_cap_retention = 0.0f;
    regime.timing_model.post_cts_hop_via_sec = 1.45e-12f;
  } else {
    regime.warmup_batches = 2;
    regime.batch_pct = 15.0f;
    regime.batch_cap = 96;
    regime.prefer_swap_ps = 0.25f;
    regime.tail_work_scale = kLongTailWorkScale;
    regime.large_fep = true;
    regime.timing_model.cd_only_cap_penalty = 0.25f;
    regime.timing_model.final_cap_retention = 0.0f;
    regime.timing_model.post_cts_hop_via_sec = 1.45e-12f;
  }

  regime.timing_model.post_grt_hop_via_sec
      = kPostGrtHopViaScale * regime.timing_model.post_cts_hop_via_sec;

  if (is_routed) {
    regime.warmup_batches = 0;
    regime.batch_pct = std::min(regime.batch_pct, kPostGrtMaxDecompBatchPct);
    regime.batch_cap = std::min(regime.batch_cap, kPostGrtMaxDecompBatchCap);
    regime.prefer_swap_ps
        = std::max(regime.prefer_swap_ps, kPostGrtMinPreferSwapPs);
  }
  return regime;
}

}  // namespace rsz
