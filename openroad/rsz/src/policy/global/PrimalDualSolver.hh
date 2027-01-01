// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Kokkos-free PIMPL interface to the unified CPU (OpenMP/Serial) + GPU (CUDA)
// topological primal-dual gate-sizing solver.

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "policy/global/PrimalDualGraph.hh"

namespace rsz {

class PrimalDualSolver
{
 public:
  explicit PrimalDualSolver(PrimalDualBackend backend
                            = PrimalDualBackend::kAuto);
  ~PrimalDualSolver();

  PrimalDualSolver(const PrimalDualSolver&) = delete;
  PrimalDualSolver& operator=(const PrimalDualSolver&) = delete;
  PrimalDualSolver(PrimalDualSolver&&) = delete;
  PrimalDualSolver& operator=(PrimalDualSolver&&) = delete;

  // Upload a host-extracted CSR graph and candidate table onto the active
  // Kokkos execution space.
  void load(const PrimalDualGraphData& host);

  // Run the continuous primal-dual Adam + Augmented-Lagrangian ERC loop
  // followed by discrete ERC repair and one-hot KKT reduced-cost polish.
  PrimalDualResult solve(const PrimalDualConfig& config);

  // Evaluate a discrete candidate assignment k_idx (size num_sizable) using
  // the exact levelized NLDM forward pass.
  PrimalDualMetrics evaluateDiscrete(const std::vector<int32_t>& k_idx);

  // Evaluate the continuous loss and analytical reverse-level adjoint gradient
  // dL/d(logits) at a given logit vector (size total_cands) and temperature
  // tau. Exposed for unit-level finite-difference and CPU/GPU parity checks.
  PrimalDualMetrics evaluateLossAndGrad(const std::vector<float>& logits,
                                        const PrimalDualConfig& config,
                                        float tau,
                                        float beta_prox,
                                        const std::vector<float>& mu_cap,
                                        const std::vector<float>& mu_slew,
                                        std::vector<float>& grad_logits);

  static bool gpuCompiledIn();
  static bool gpuRuntimeEnabled();

  bool isLoaded() const;
  bool isGpuActive() const;
  const char* backendName() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rsz
