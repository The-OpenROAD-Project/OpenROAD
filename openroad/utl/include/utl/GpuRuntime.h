// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Kokkos-free runtime configuration helpers shared by GPU/Kokkos backends
// (gpl, dbSta, rsz) and the top-level OpenRoad driver. Keeping this header and
// its implementation free of Kokkos lets //openroad/utl and non-Kokkos targets
// propagate -threads N and query ENABLE_GPU without pulling @kokkos or CUDA.

#pragma once

namespace utl {

// Parses an ENABLE_GPU environment variable value. A null pointer (env var
// unset) returns true so compiled-in GPU paths are enabled by default. The
// values "", "0", "off", "false", and "no" (case-insensitive) return false.
// Any other value returns true.
bool parseGpuEnabledEnv(const char* env_value);

// Reads the ENABLE_GPU environment variable once (magic-static cached) and
// returns whether GPU kernels should run in this process.
bool gpuEnabled();

// Configures the Kokkos host thread count (clamped to kokkosHostMaxThreads())
// that ensureKokkosInitialized() passes to Kokkos::InitializationSettings when
// not overridden by KOKKOS_NUM_THREADS (or OMP_NUM_THREADS on the OpenMP
// backend). Values <= 0 reset to Kokkos's default while uninitialized.
// Returns true if the setting can take effect (Kokkos is not initialized yet,
// or the live pool already matches the requested count); returns false without
// modifying the stored count if Kokkos initialization is in progress or Kokkos
// is already initialized with a different pool size (including <= 0 post-init).
bool setKokkosNumThreads(int num_threads);

// Returns the configured Kokkos host thread count, or 0 if unset (use default).
int getKokkosNumThreads();

// Returns the live Kokkos default host pool concurrency recorded at
// initialization, or 0 if Kokkos has not been initialized through utl yet.
int getKokkosPoolThreads();

namespace detail {

// Atomically marks Kokkos initialization as in progress and returns the
// snapshotted configured thread count.
int beginKokkosPoolInit();

// Records the live Kokkos default host pool concurrency and clears the
// in-progress flag (write-once for pool_threads > 0).
void finishKokkosPoolInit(int pool_threads);

// Clears the in-progress flag if initialization throws before Kokkos starts.
void abortKokkosPoolInit();

}  // namespace detail

}  // namespace utl
