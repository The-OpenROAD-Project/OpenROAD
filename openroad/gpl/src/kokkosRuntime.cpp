// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "kokkosRuntime.h"

#include <Kokkos_Core.hpp>
#include <algorithm>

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
  num_threads = std::clamp(num_threads, 1, utl::kokkosHostMaxThreads());
  utl::ensureKokkosInitialized(num_threads);
#ifdef KOKKOS_ENABLE_OPENMP
  return Kokkos::DefaultHostExecutionSpace(num_threads);
#else
  return Kokkos::DefaultHostExecutionSpace();
#endif
}

}  // namespace gpl
