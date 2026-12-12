// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "kokkosRuntime.h"

#include <Kokkos_Core.hpp>
#ifdef KOKKOS_ENABLE_OPENMP
#include <algorithm>
#endif

#ifdef KOKKOS_ENABLE_CUDA
#include <cuda_runtime.h>
#endif

#include "utl/KokkosRuntime.h"
#include "utl/Logger.h"

namespace gpl {

namespace {

// Kokkos::initialize starts every compiled backend, so a CUDA-enabled Kokkos
// needs a device even when gpl's GPU path is off (ENABLE_GPU=0). Check up
// front so a missing device is an OpenROAD error, not a Kokkos abort.
void checkKokkosDevice(utl::Logger* logger)
{
#ifdef KOKKOS_ENABLE_CUDA
  if (Kokkos::is_initialized()) {
    return;
  }
  int count = 0;
  const cudaError_t err = cudaGetDeviceCount(&count);
  if (err != cudaSuccess || count == 0) {
    logger->error(
        utl::GPL,
        339,
        "OpenROAD was built with GPU support (--config=gpu) and "
        "needs a usable CUDA device, even with ENABLE_GPU=0: {}.",
        err != cudaSuccess ? cudaGetErrorString(err) : "no CUDA device found");
  }
#else
  (void) logger;
#endif
}

}  // namespace

Kokkos::DefaultHostExecutionSpace hostExecutionSpace(utl::Logger* logger,
                                                     int num_threads)
{
  checkKokkosDevice(logger);
  // Initialize the shared Kokkos pool with the process-wide configuration so
  // gpl's placementThreads() cap does not shrink the pool for other modules.
  // On OpenMP, the returned instance uses num_threads directly; on
  // Threads/Serial, Kokkos has only the single fixed host pool.
  utl::ensureKokkosInitialized();
#ifdef KOKKOS_ENABLE_OPENMP
  num_threads = std::clamp(num_threads, 1, utl::kokkosHostMaxThreads());
  return Kokkos::DefaultHostExecutionSpace(num_threads);
#else
  (void) num_threads;
  return Kokkos::DefaultHostExecutionSpace();
#endif
}

}  // namespace gpl
