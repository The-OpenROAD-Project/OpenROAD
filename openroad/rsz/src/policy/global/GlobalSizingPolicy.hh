// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "engine/OptimizationPolicy.hh"
#include "engine/OptimizerTypes.hh"
#include "policy/global/LrState.hh"

namespace rsz {

class SweepEngine;

// GlobalSizingPolicy: Lagrangian-Relaxation-driven global gate sizing and Vth
// assignment, packaged as an OptimizationPolicy phase.
//
// Algorithm flow:
//   allocate -> state-adaptive lambda seed -> KKT flow projection ->
//   repeat {
//     if iter > 0: Sharma arc-slack lambda update -> KKT flow projection
//     parallel Jacobi snapshot sweep (with post-sweep max-cap re-check)
//     parasitics & STA update -> Flach-dominance best tracking
//     two-phase threshold-battery termination check
//   } -> restore best iterate.
class GlobalSizingPolicy : public OptimizationPolicy
{
 public:
  using OptimizationPolicy::OptimizationPolicy;

  const char* name() const override { return "GlobalSizingPolicy"; }
  bool start() override;
  void iterate() override;

 private:
  struct DesignSnap
  {
    double total_leakage = 0.0;
    double total_power = 0.0;
    double total_area = 0.0;
    int instances = 0;
    int with_leakage = 0;
  };

  DesignSnap computeDesignSnap(const LrState& state,
                               const SweepEngine& sweep_engine,
                               bool include_power);
  void reportSummary(const LrState& state,
                     const DesignSnap& pre,
                     const DesignSnap& post,
                     float wns_pre,
                     float tns_pre,
                     int iters_run,
                     int total_committed,
                     int total_attempted,
                     int total_upsizes,
                     int total_downsizes,
                     int total_cap_reverts,
                     bool cap_recheck_bound_hit);

  GlobalSizingConfig gs_config_;
};

}  // namespace rsz
