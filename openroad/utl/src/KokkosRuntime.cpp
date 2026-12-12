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
#include <string>

#ifdef KOKKOS_ENABLE_OPENMP
#include <omp.h>
#endif

#ifdef KOKKOS_ENABLE_THREADS
#if defined(__linux__)
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread.h>
#else
#include <thread>
#endif
#endif

#include "utl/GpuRuntime.h"

namespace utl {

namespace {

#ifdef KOKKOS_ENABLE_THREADS
bool isMainThread()
{
#if defined(__linux__)
  return getpid() == static_cast<pid_t>(syscall(SYS_gettid));
#elif defined(__APPLE__)
  return pthread_main_np() != 0;
#else
  static const std::thread::id kFirstThreadId = std::this_thread::get_id();
  return std::this_thread::get_id() == kFirstThreadId;
#endif
}
#endif

class KokkosInitScope
{
 public:
  KokkosInitScope() : configured_threads_(detail::beginKokkosPoolInit()) {}
  ~KokkosInitScope()
  {
    if (!finished_) {
      detail::abortKokkosPoolInit();
    }
  }
  KokkosInitScope(const KokkosInitScope&) = delete;
  KokkosInitScope& operator=(const KokkosInitScope&) = delete;

  int configuredThreads() const { return configured_threads_; }

  void finish(const int pool_threads)
  {
    detail::finishKokkosPoolInit(pool_threads);
    finished_ = true;
  }

 private:
  int configured_threads_ = 0;
  bool finished_ = false;
};

#ifdef KOKKOS_ENABLE_OPENMP
// Parses the leading positive base-10 integer from OMP_NUM_THREADS (accepting
// OpenMP's optional comma-separated nested-level list, e.g. "4,2"), clamping
// overflow to INT_MAX so oversized values are still bounded by
// kokkosHostMaxThreads().
std::optional<int> parseOmpNumThreadsEnv()
{
  const char* value = std::getenv("OMP_NUM_THREADS");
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
  if (*end != '\0' && *end != ',') {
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
#endif

// Strictly validates KOKKOS_NUM_THREADS before Kokkos::initialize(). Kokkos
// parses environment variables before combining InitializationSettings, accepts
// leading numeric prefixes via strtol (e.g. "513x"), and aborts on empty or
// out-of-range 32-bit int values (e.g. "", "999999999999"). Rejecting malformed
// or out-of-range values up front prevents both thread-limit bypasses and
// Kokkos::abort().
std::optional<int> parseKokkosNumThreadsEnv()
{
  const char* value = std::getenv("KOKKOS_NUM_THREADS");
  if (value == nullptr) {
    return std::nullopt;
  }
  errno = 0;
  char* end = nullptr;
  const auto parsed = std::strtol(value, &end, 10);
  const bool has_digits = (end != value);
  while (*end != '\0' && std::isspace(static_cast<unsigned char>(*end)) != 0) {
    ++end;
  }
  if (!has_digits || *end != '\0' || errno == ERANGE || parsed <= 0
      || parsed > std::numeric_limits<int>::max()) {
    throw std::invalid_argument(
        "Invalid KOKKOS_NUM_THREADS value '" + std::string(value)
        + "': expected a positive 32-bit base-10 integer");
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

void ensureKokkosInitialized()
{
  static std::once_flag once;
  std::call_once(once, [] {
    if (Kokkos::is_finalized()) {
      throw std::runtime_error("Kokkos has already been finalized");
    }
    KokkosInitScope init_scope;
    if (Kokkos::is_initialized()) {
      init_scope.finish(Kokkos::DefaultHostExecutionSpace().concurrency());
      return;
    }
#ifdef KOKKOS_ENABLE_THREADS
    if (!isMainThread()) {
      throw std::logic_error(
          "Under the Kokkos Threads backend, utl::ensureKokkosInitialized() "
          "must be called on the main thread first");
    }
#endif
    const std::optional<int> kokkos_env_threads = parseKokkosNumThreadsEnv();
    Kokkos::InitializationSettings settings;
    // Keep Kokkos warnings enabled on GPU builds (e.g. CUDA architecture
    // mismatch notices), while suppressing host-only OpenMP startup warnings.
#ifndef ENABLE_GPU
    settings.set_disable_warnings(true);
#endif
    const int max_threads = kokkosHostMaxThreads();
    if (kokkos_env_threads.has_value()) {
      settings.set_num_threads(std::min(*kokkos_env_threads, max_threads));
    }
#ifdef KOKKOS_ENABLE_OPENMP
    else if (const std::optional<int> omp_threads = parseOmpNumThreadsEnv();
             omp_threads.has_value()) {
      settings.set_num_threads(std::min(*omp_threads, max_threads));
    }
#endif
    else if (const int configured_threads = init_scope.configuredThreads();
             configured_threads > 0) {
      settings.set_num_threads(std::clamp(configured_threads, 1, max_threads));
    }
#ifdef KOKKOS_ENABLE_OPENMP
    else if (omp_get_max_threads() > max_threads) {
      settings.set_num_threads(max_threads);
    }
#endif
    Kokkos::initialize(settings);
    init_scope.finish(Kokkos::DefaultHostExecutionSpace().concurrency());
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
