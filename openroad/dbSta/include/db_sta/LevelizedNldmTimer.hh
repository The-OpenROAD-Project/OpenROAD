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
  // otherwise run on Kokkos host backend (OpenMP / Serial).
  kAuto,
  // Always execute on Kokkos host backend (OpenMP / Serial).
  kCpu,
  // Execute on Kokkos CUDA backend when compiled with --config=gpu (even if
  // ENABLE_GPU is disabled); falls back to CPU when built without --config=gpu.
  kGpu,
};

struct LevelizedTimerSummary
{
  float wns = 0.0f;
  float tns = 0.0f;
  int endpoint_count = 0;
  int violating_endpoints = 0;
};

// Lifecycle note: internally initializes Kokkos lazily on first build() with an
// atexit finalizer (matching gpl's Kokkos runtime pattern). Instances must be
// destroyed before process exit (do not store in static-storage globals).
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
  //
  // Scope and preconditions:
  // - If scene is null, uses sta_->cmdScene().
  // - Only late/setup timing (MinMax::max(), or nullptr defaulting to
  //   MinMax::max()) is currently supported; passing MinMax::min() throws
  //   std::invalid_argument.
  // - Models single-scene lumped-cap + pre-extracted wire Elmore delay with
  //   frozen clock-tree arrival/slew seeds; multi-cycle/false-path exceptions,
  //   latch time-borrowing, and separate multi-clock domains are not modeled.
  void build(const Scene* scene = nullptr, const MinMax* min_max = nullptr);

  // Run net load-cap aggregation, levelized forward arrival/slew sweep,
  // reverse-level required-time sweep, and endpoint WNS/TNS reduction.
  LevelizedTimerSummary updateTiming();

  // Returns true when built with --config=gpu (CUDA execution space available).
  static bool gpuCompiledIn();

  // Returns true when compiled with --config=gpu and GPU execution is not
  // disabled via the ENABLE_GPU environment variable.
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
  // Thread-safe for concurrent const queries after updateTiming() completes.
  // Returns unset sentinel (-1e30f for arrival, 0.0f for slew, +1e30f for
  // required/slack) if updateTiming() has not run or pin is not in the graph.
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
