// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "OptimizationPolicy.hh"
#include "OptimizerTypes.hh"
#include "PrimalDualGraph.hh"

namespace sta {
class dbNetwork;
}  // namespace sta

namespace rsz {

class MoveCommitter;
class Resizer;
struct PrimalDualBuildResult;
struct RepairSetupContext;

// PrimalDualPolicy: Kokkos CPU/GPU topological primal-dual Lagrangian gate
// sizing and Vt assignment, packaged as an OptimizationPolicy phase
// (`PRIMAL_DUAL`) alongside GlobalSizingPolicy.
//
// Extracts a compact levelized NLDM + swappable-candidate CSR graph directly
// from live dbSta/Resizer state, runs continuous Adam + Augmented-Lagrangian
// ERC optimization with an exact reverse-level adjoint and KKT discrete polish,
// commits cell replacements inside a Resizer journal, and verifies acceptance
// against full OpenSTA timing, ERC, and area limits (with an upsize/faster-Vt
// fallback pass before full rollback).
class PrimalDualPolicy : public OptimizationPolicy
{
 public:
  PrimalDualPolicy(Resizer& resizer,
                   MoveCommitter& committer,
                   RepairSetupContext& setup_context,
                   const OptimizerRunConfig& config,
                   PrimalDualBackend backend = PrimalDualBackend::kAuto);
  ~PrimalDualPolicy() override;

  struct DesignSnap
  {
    double total_leakage = 0.0;
    double total_area = 0.0;
    float wns = 0.0f;
    float tns = 0.0f;
    float margined_tns = 0.0f;
    int cap_violations = 0;
    int slew_violations = 0;
    int leaf_instances = 0;
    int failing_endpoints = 0;
  };

  static bool shouldAccept(const DesignSnap& pre,
                           const DesignSnap& after,
                           int replaced,
                           bool over_area,
                           float setup_slack_margin);

  // Returns true when setup/ERC is already clean or when running full-chip
  // CPU sizing on a >=1M-instance design with <10 failing endpoints would
  // spend disproportionate runtime for negligible benefit.
  static bool shouldSkipBeforeSolve(const DesignSnap& pre, bool gpu_enabled);

  // Returns true if replacing a cell with a candidate increases area or
  // increases leakage at equal area (upsize or faster-Vt swap).
  static bool isUpsizeOrFasterVt(double orig_area,
                                 double cand_area,
                                 std::optional<float> orig_leak,
                                 std::optional<float> cand_leak);

  // Computes the solver step budget for the current design snapshot, strictly
  // capping (never inflating) against a positive cross-phase max_iterations.
  static int resolveNumSteps(const DesignSnap& pre,
                             bool gpu_active,
                             int max_iterations);

  const char* name() const override { return "PrimalDualPolicy"; }
  bool start() override;
  void iterate() override;

 private:
  struct MoveCounts
  {
    int size_up = 0;
    int size_down = 0;
    int vt_swap = 0;
    int total() const { return size_up + size_down + vt_swap; }
  };

  DesignSnap computeDesignSnap(float setup_slack_margin) const;
  MoveCounts applyCandidateMoves(const PrimalDualBuildResult& built,
                                 const std::vector<int32_t>& best_k,
                                 bool upsize_only);
  void recordCommittedCounts(const MoveCounts& counts);
  int countUpsizeMoves(const PrimalDualBuildResult& built,
                       const std::vector<int32_t>& best_k) const;
  int commitOrRollback(const PrimalDualBuildResult& built,
                       const std::vector<int32_t>& best_k,
                       const DesignSnap& pre,
                       float margin,
                       DesignSnap& post);
  void logSummary(const char* backend_name,
                  const PrimalDualResult& res,
                  int num_sizable,
                  int kept_replacements,
                  const DesignSnap& pre,
                  const DesignSnap& post) const;

  PrimalDualBackend backend_ = PrimalDualBackend::kAuto;
  sta::dbNetwork* db_network_ = nullptr;
};

}  // namespace rsz
