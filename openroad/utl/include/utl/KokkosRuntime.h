// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Shared Kokkos lifecycle helper for opt-in CPU/GPU Kokkos targets across
// OpenROAD (gpl, dbSta, rsz).
//
// This header is intentionally Kokkos-free so plain-C++ translation units can
// include it without pulling <Kokkos_Core.hpp>. Link against
// //openroad/utl:kokkos_runtime to use these functions.

#pragma once

#include <optional>

namespace utl {

// Lazily initializes Kokkos on first call (std::call_once). If num_threads is
// specified (and > 0), passes it (clamped to [1, kokkosHostMaxThreads()]) to
// Kokkos::InitializationSettings; otherwise uses the count configured via
// setKokkosNumThreads() (similarly clamped) when > 0 and not overridden by
// KOKKOS_NUM_THREADS (or OMP_NUM_THREADS on the OpenMP backend), clamping any
// effective thread count to kokkosHostMaxThreads(). Registers a std::atexit
// handler that finalizes Kokkos once at process shutdown; under the Threads
// backend, the first call must happen on the main thread so atexit finalization
// runs on the initializing thread.
// Throws std::runtime_error if Kokkos has already been finalized.
void ensureKokkosInitialized(std::optional<int> num_threads = {});

// Returns whether Kokkos is currently initialized.
bool isKokkosInitialized();

// Returns the maximum safe host thread count for the compiled Kokkos host
// backend (clamped to omp_get_thread_limit() and OpenMP/Threads pool limits,
// or 1 for Serial).
int kokkosHostMaxThreads();

// Returns Kokkos::DefaultHostExecutionSpace().concurrency() if Kokkos is
// initialized, or 0 otherwise.
int kokkosHostConcurrency();

}  // namespace utl
