// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "utl/KokkosRuntime.h"

#include <Kokkos_Core.hpp>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>

#ifdef KOKKOS_ENABLE_OPENMP
#include <omp.h>
#endif

#include "utl/GpuRuntime.h"

namespace utl {

namespace {

bool isEnvSet(const char* name)
{
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0';
}

// Parses a positive base-10 integer environment variable, clamping overflow to
// INT_MAX so oversized values (e.g. KOKKOS_NUM_THREADS=999999999999) are still
// bounded by kokkosHostMaxThreads(). Returns std::nullopt if unset, empty,
// non-positive, or malformed (leaving Kokkos to emit its own diagnostics).
std::optional<int> parsePositiveIntEnv(const char* name)
{
  const char* value = std::getenv(name);
  if (value == nullptr || value[0] == '\0') {
    return std::nullopt;
  }
  errno = 0;
  char* end = nullptr;
  const auto parsed = std::strtol(value, &end, 10);
  if (end == value) {
    return std::nullopt;
  }
  while (*end != '\0' && std::isspace(static_cast<unsigned char>(*end)) != 0) {
    ++end;
  }
  if (*end != '\0') {
    return std::nullopt;
  }
  if (errno == ERANGE) {
    return parsed > 0 ? std::optional<int>(std::numeric_limits<int>::max())
                      : std::nullopt;
  }
  if (parsed <= 0) {
    return std::nullopt;
  }
  if (parsed > std::numeric_limits<int>::max()) {
    return std::numeric_limits<int>::max();
  }
  return static_cast<int>(parsed);
}

}  // namespace

int kokkosHostMaxThreads()
{
#ifdef KOKKOS_ENABLE_OPENMP
  // Kokkos splits OpenMP work into one chunk per pool rank and assumes the
  // runtime supplies all of them; OMP_THREAD_LIMIT can cap the team below the
  // pool size, and the missing ranks' work is then skipped. Never ask for more
  // threads than OpenMP will provide.
  return std::max(1,
                  std::min(omp_get_thread_limit(),
                           Kokkos::Impl::OpenMPTraits::MAX_THREAD_COUNT));
#elif defined(KOKKOS_ENABLE_THREADS)
  return std::max(1, Kokkos::Impl::ThreadsInternal::MAX_THREAD_COUNT);
#else
  return 1;
#endif
}

void ensureKokkosInitialized(const std::optional<int> num_threads)
{
  static std::once_flag once;
  std::call_once(once, [num_threads] {
    if (Kokkos::is_finalized()) {
      throw std::runtime_error("Kokkos has already been finalized");
    }
    if (Kokkos::is_initialized()) {
      return;
    }
    Kokkos::InitializationSettings settings;
    // Keep Kokkos warnings enabled on GPU builds (e.g. CUDA architecture
    // mismatch notices), while suppressing host-only OpenMP startup warnings.
#ifndef ENABLE_GPU
    settings.set_disable_warnings(true);
#endif
    const int max_threads = kokkosHostMaxThreads();
    const bool kokkos_env_set = isEnvSet("KOKKOS_NUM_THREADS");
#ifdef KOKKOS_ENABLE_OPENMP
    const bool omp_env_set = isEnvSet("OMP_NUM_THREADS");
#else
    const bool omp_env_set = false;
#endif
    if (num_threads.has_value() && *num_threads > 0) {
      settings.set_num_threads(std::clamp(*num_threads, 1, max_threads));
    } else if (kokkos_env_set) {
      if (const std::optional<int> env_threads
          = parsePositiveIntEnv("KOKKOS_NUM_THREADS");
          env_threads.has_value() && *env_threads > max_threads) {
        settings.set_num_threads(max_threads);
      }
    } else if (omp_env_set) {
#ifdef KOKKOS_ENABLE_OPENMP
      const std::optional<int> env_threads
          = parsePositiveIntEnv("OMP_NUM_THREADS");
      if ((env_threads.has_value() && *env_threads > max_threads)
          || omp_get_max_threads() > max_threads) {
        settings.set_num_threads(max_threads);
      }
#endif
    } else if (const int configured_threads = getKokkosNumThreads();
               configured_threads > 0) {
      settings.set_num_threads(std::clamp(configured_threads, 1, max_threads));
    } else {
#ifdef KOKKOS_ENABLE_OPENMP
      if (omp_get_max_threads() > max_threads) {
        settings.set_num_threads(max_threads);
      }
#endif
    }
    Kokkos::initialize(settings);
    std::atexit([] {
      if (Kokkos::is_initialized() && !Kokkos::is_finalized()) {
        Kokkos::finalize();
      }
    });
  });
  if (Kokkos::is_finalized()) {
    throw std::runtime_error("Kokkos has already been finalized");
  }
}

bool isKokkosInitialized()
{
  return Kokkos::is_initialized();
}

int kokkosHostConcurrency()
{
  if (!Kokkos::is_initialized()) {
    return 0;
  }
  return Kokkos::DefaultHostExecutionSpace().concurrency();
}

}  // namespace utl
