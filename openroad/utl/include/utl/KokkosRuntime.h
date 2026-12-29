// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Shared Kokkos lifecycle helper for opt-in CPU/GPU Kokkos targets across
// OpenROAD (gpl, dbSta, rsz).
//
// This header is intentionally Kokkos-free so plain-C++ translation units can
// include it without pulling <Kokkos_Core.hpp>. Link against
// //openroad/utl:kokkos_runtime to use these functions.

#pragma once

namespace utl {

// Lazily initializes Kokkos on first call (std::call_once) using one uniform
// process-wide thread-count precedence independent of which module calls first:
//   1. KOKKOS_NUM_THREADS (validated and clamped to kokkosHostMaxThreads())
//   2. OMP_NUM_THREADS (OpenMP backend, clamped to kokkosHostMaxThreads())
//   3. setKokkosNumThreads() (from -threads / set_thread_count, clamped)
//   4. Kokkos backend default (clamped to kokkosHostMaxThreads() on OpenMP)
// Registers a std::atexit handler that finalizes Kokkos once at process
// shutdown. Under the Threads backend, the first call must happen on the main
// thread so atexit finalization runs on the initializing thread (throws
// std::logic_error otherwise).
// Throws std::invalid_argument if KOKKOS_NUM_THREADS is set to a malformed or
// out-of-range value, or std::runtime_error if Kokkos has already been
// finalized.
void ensureKokkosInitialized();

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
