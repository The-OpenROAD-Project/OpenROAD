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
// backend). Values <= 0 reset to Kokkos's default. Must be called before the
// first ensureKokkosInitialized() call to take effect on Kokkos initialization.
void setKokkosNumThreads(int num_threads);

// Returns the configured Kokkos host thread count, or 0 if unset (use default).
int getKokkosNumThreads();

}  // namespace utl
