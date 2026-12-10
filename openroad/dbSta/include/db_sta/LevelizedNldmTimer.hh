// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// LevelizedNldmTimer — template-indexed, levelized NLDM static timing engine
// backed by a unified Kokkos CPU (OpenMP/Serial) + GPU (CUDA) implementation.
//
// This header is intentionally Kokkos-free (PIMPL): callers in dbSta, rsz,
// and unit tests can include it from plain C++ translation units without
// compiling as CUDA or pulling Kokkos headers.

#pragma once

#include <memory>

namespace sta {

class MinMax;
class Pin;
class RiseFall;
class Scene;
class dbSta;

enum class TimerBackend
{
  // Use GPU when compiled with --config=gpu and ENABLE_GPU is not disabled;
  // otherwise run on Kokkos CPU (OpenMP).
  kAuto,
  // Always execute on Kokkos host backend (OpenMP / Serial).
  kCpu,
  // Execute on Kokkos CUDA backend (requires --config=gpu / ENABLE_GPU;
  // falls back to CPU if compiled without --config=gpu).
  kGpu,
};

struct LevelizedTimerSummary
{
  float wns = 0.0f;
  float tns = 0.0f;
  int endpoint_count = 0;
  int violating_endpoints = 0;
};

class LevelizedNldmTimer
{
 public:
  explicit LevelizedNldmTimer(dbSta* sta,
                              TimerBackend backend = TimerBackend::kAuto);
  ~LevelizedNldmTimer();

  LevelizedNldmTimer(const LevelizedNldmTimer&) = delete;
  LevelizedNldmTimer& operator=(const LevelizedNldmTimer&) = delete;
  LevelizedNldmTimer(LevelizedNldmTimer&&) noexcept;
  LevelizedNldmTimer& operator=(LevelizedNldmTimer&&) noexcept;

  // Build deduplicated NLDM template tables and levelized CSR timing graph
  // directly from dbSta's in-memory Graph, Liberty libraries, and Parasitics.
  // If scene is null, uses sta_->cmdScene().
  void build(const Scene* scene = nullptr, const MinMax* min_max = nullptr);

  // Run net load-cap aggregation, levelized forward arrival/slew sweep,
  // reverse-level required-time sweep, and endpoint WNS/TNS reduction.
  LevelizedTimerSummary updateTiming();

  // Returns true when built with --config=gpu (CUDA execution space available).
  static bool gpuCompiledIn();

  // Returns true when GPU execution is enabled via ENABLE_GPU env var
  // (matching gpl::gpuEnabled semantics).
  static bool gpuRuntimeEnabled();

  bool isBuilt() const;
  bool isGpuActive() const;
  const char* backendName() const;

  int numVertices() const;
  int numNets() const;
  int numLevels() const;
  int numTemplates() const;
  int numCellArcs() const;
  int numWireArcs() const;
  int numEndpoints() const;

  // Summary from the most recent updateTiming() call (seconds).
  LevelizedTimerSummary summary() const;

  // Per-pin timing queries from the most recent updateTiming() call (seconds).
  // Returns unset sentinel (+/-1e30f) if pin is not in the timing graph.
  float arrival(const Pin* pin, const RiseFall* rf) const;
  float slew(const Pin* pin, const RiseFall* rf) const;
  float required(const Pin* pin, const RiseFall* rf) const;
  float slack(const Pin* pin, const RiseFall* rf) const;

  // Evaluate a packed template directly using the active backend's bilinear
  // NLDM lookup math (seconds). Useful for unit-level table parity checks.
  bool evaluateTemplate(int template_id,
                        float in_slew,
                        float load_cap,
                        float& delay,
                        float& out_slew) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace sta
