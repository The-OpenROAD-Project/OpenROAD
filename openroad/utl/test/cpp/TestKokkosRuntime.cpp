// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <optional>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "utl/GpuRuntime.h"
#include "utl/KokkosRuntime.h"

namespace utl {

namespace {

bool isEnvSet(const char* name)
{
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0';
}

std::optional<int> parsePositiveIntEnv(const char* name)
{
  const char* value = std::getenv(name);
  if (value == nullptr || value[0] == '\0') {
    return std::nullopt;
  }
  char* end = nullptr;
  const auto parsed = std::strtol(value, &end, 10);
  if (end == value || *end != '\0' || parsed <= 0
      || parsed > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  return static_cast<int>(parsed);
}

TEST(TestKokkosRuntime, InitializesOnceAndRespectsConfiguredThreads)
{
  EXPECT_EQ(gpuEnabled(), parseGpuEnabledEnv(std::getenv("ENABLE_GPU")));

  const int hw_threads
      = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  const int target_threads = std::min(2, hw_threads);

  EXPECT_FALSE(isKokkosInitialized());
  EXPECT_EQ(kokkosHostConcurrency(), 0);
  const int max_threads = kokkosHostMaxThreads();
  EXPECT_GE(max_threads, 1);

  const std::optional<int> omp_limit = parsePositiveIntEnv("OMP_THREAD_LIMIT");
  if (omp_limit.has_value()) {
    EXPECT_LE(max_threads, *omp_limit);
  }

  setKokkosNumThreads(target_threads);

  // Initialize on the main thread first so Kokkos's Threads backend records the
  // main thread as the process thread matching std::atexit finalization, then
  // exercise concurrent calls across worker threads.
  ensureKokkosInitialized();
  std::vector<std::thread> workers;
  workers.reserve(8);
  for (int i = 0; i < 8; ++i) {
    workers.emplace_back([] { ensureKokkosInitialized(); });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }

  EXPECT_TRUE(isKokkosInitialized());
  const int actual_concurrency = kokkosHostConcurrency();
  if (omp_limit.has_value()) {
    EXPECT_LE(actual_concurrency, *omp_limit);
  }
  const std::optional<int> kokkos_env
      = parsePositiveIntEnv("KOKKOS_NUM_THREADS");
  if (kokkos_env.has_value()) {
    EXPECT_EQ(actual_concurrency, std::min(*kokkos_env, max_threads));
  } else if (!isEnvSet("KOKKOS_NUM_THREADS") && !isEnvSet("OMP_NUM_THREADS")) {
    EXPECT_EQ(actual_concurrency, std::min(target_threads, max_threads));
  } else {
    EXPECT_GE(actual_concurrency, 1);
  }

  // Subsequent calls are idempotent and updating setKokkosNumThreads() after
  // initialization does not alter the live host concurrency.
  setKokkosNumThreads(1);
  ensureKokkosInitialized();
  EXPECT_TRUE(isKokkosInitialized());
  EXPECT_EQ(kokkosHostConcurrency(), actual_concurrency);
}

}  // namespace

}  // namespace utl
