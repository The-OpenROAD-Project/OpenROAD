// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "utl/GpuRuntime.h"
#include "utl/KokkosRuntime.h"

namespace utl {

namespace {

std::optional<int> parsePositiveIntEnv(const char* name,
                                       const bool allow_comma_list = false)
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
  const bool valid_end = (*end == '\0') || (allow_comma_list && *end == ',');
  if (!valid_end || errno == ERANGE || parsed <= 0
      || parsed > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  return static_cast<int>(parsed);
}

TEST(TestKokkosRuntime, InitializesOnceAndRespectsConfiguredThreads)
{
  EXPECT_EQ(gpuEnabled(), parseGpuEnabledEnv(std::getenv("ENABLE_GPU")));
#ifdef ENABLE_GPU
  EXPECT_TRUE(gpuEnabled());
#endif

  const int hw_threads
      = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  const int target_threads = std::min(2, hw_threads);

  EXPECT_FALSE(isKokkosInitialized());
  EXPECT_EQ(kokkosHostConcurrency(), 0);
  EXPECT_EQ(getKokkosPoolThreads(), 0);
  const int max_threads = kokkosHostMaxThreads();
  EXPECT_GE(max_threads, 1);

#ifdef UTL_TEST_KOKKOS_OPENMP
  const std::optional<int> omp_limit = parsePositiveIntEnv("OMP_THREAD_LIMIT");
  if (omp_limit.has_value()) {
    EXPECT_LE(max_threads, *omp_limit);
  }
#endif

  const std::optional<int> kokkos_env
      = parsePositiveIntEnv("KOKKOS_NUM_THREADS");
  if (std::getenv("KOKKOS_NUM_THREADS") != nullptr && !kokkos_env.has_value()) {
    EXPECT_THROW(ensureKokkosInitialized(), std::invalid_argument);
    EXPECT_FALSE(isKokkosInitialized());
    EXPECT_EQ(kokkosHostConcurrency(), 0);
    EXPECT_EQ(getKokkosPoolThreads(), 0);
    return;
  }

  EXPECT_TRUE(setKokkosNumThreads(target_threads));

#ifdef UTL_TEST_KOKKOS_THREADS
  // Under the Threads backend, calling ensureKokkosInitialized() from a worker
  // thread before main-thread init must throw without poisoning call_once.
  bool worker_threw = false;
  std::thread bad_init([&worker_threw] {
    try {
      ensureKokkosInitialized();
    } catch (const std::logic_error&) {
      worker_threw = true;
    }
  });
  bad_init.join();
  EXPECT_TRUE(worker_threw);
  EXPECT_FALSE(isKokkosInitialized());
  EXPECT_EQ(getKokkosPoolThreads(), 0);
#endif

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
  EXPECT_EQ(getKokkosPoolThreads(), actual_concurrency);
#ifdef UTL_TEST_KOKKOS_OPENMP
  if (omp_limit.has_value()) {
    EXPECT_LE(actual_concurrency, *omp_limit);
  }
#endif
  if (kokkos_env.has_value()) {
    EXPECT_EQ(actual_concurrency, std::min(*kokkos_env, max_threads));
  }
#ifdef UTL_TEST_KOKKOS_OPENMP
  else if (const std::optional<int> omp_env
           = parsePositiveIntEnv("OMP_NUM_THREADS", /*allow_comma_list=*/true);
           omp_env.has_value()) {
    EXPECT_EQ(actual_concurrency, std::min(*omp_env, max_threads));
  }
#endif
  else {
    EXPECT_EQ(actual_concurrency, std::min(target_threads, max_threads));
  }

  // Subsequent calls are idempotent; setKokkosNumThreads() returns true when
  // matching the live pool size and false (without overwriting the stored
  // request) when requesting a different count or <= 0 post-init.
  const int configured_before = getKokkosNumThreads();
  EXPECT_TRUE(setKokkosNumThreads(actual_concurrency));
  EXPECT_FALSE(setKokkosNumThreads(actual_concurrency + 1));
  EXPECT_FALSE(setKokkosNumThreads(0));
  EXPECT_FALSE(setKokkosNumThreads(-1));
  EXPECT_EQ(getKokkosNumThreads(), configured_before);
  ensureKokkosInitialized();
  EXPECT_TRUE(isKokkosInitialized());
  EXPECT_EQ(kokkosHostConcurrency(), actual_concurrency);
  EXPECT_EQ(getKokkosPoolThreads(), actual_concurrency);
}

}  // namespace

}  // namespace utl
