// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "OptimizationPolicy.hh"
#include "OptimizerTypes.hh"
#include "PrimalDualGraph.hh"

namespace sta {
class dbNetwork;
}  // namespace sta

namespace rsz {

class MoveCommitter;
class Resizer;
struct RepairSetupContext;

// PrimalDualPolicy: Kokkos CPU/GPU topological primal-dual Lagrangian gate
// sizing and Vt assignment, packaged as an OptimizationPolicy phase
// (`PRIMAL_DUAL`) alongside GlobalSizingPolicy.
//
// Extracts a compact levelized NLDM + swappable-candidate CSR graph directly
// from live dbSta/Resizer state, runs continuous Adam + Augmented-Lagrangian
// ERC optimization with an exact reverse-level adjoint and KKT discrete polish,
// commits cell replacements inside a Resizer journal, and verifies acceptance
// against full OpenSTA timing, ERC, and area limits.
class PrimalDualPolicy : public OptimizationPolicy
{
 public:
  PrimalDualPolicy(Resizer& resizer,
                   MoveCommitter& committer,
                   RepairSetupContext& setup_context,
                   const OptimizerRunConfig& config,
                   PrimalDualBackend backend = PrimalDualBackend::kAuto);
  ~PrimalDualPolicy() override;

  const char* name() const override { return "PrimalDualPolicy"; }
  bool start() override;
  void iterate() override;

 private:
  struct DesignSnap
  {
    double total_leakage = 0.0;
    double total_area = 0.0;
    float wns = 0.0f;
    float tns = 0.0f;
    int cap_violations = 0;
    int slew_violations = 0;
    int instances = 0;
  };

  DesignSnap computeDesignSnap() const;
  bool shouldAccept(const DesignSnap& pre,
                    const DesignSnap& after,
                    int replaced,
                    bool over_area) const;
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
