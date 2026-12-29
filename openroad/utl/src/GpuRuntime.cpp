// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "utl/GpuRuntime.h"

#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string>

namespace utl {

namespace {

// Kokkos is a process-wide singleton, so its pre-init thread request and
// recorded live pool size are stored in process-scoped state under a mutex.
std::mutex g_kokkos_config_mutex;
int g_kokkos_num_threads = 0;
int g_kokkos_pool_threads = 0;
bool g_kokkos_initializing = false;

std::string toLower(const char* text)
{
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

}  // namespace

bool parseGpuEnabledEnv(const char* env_value)
{
  if (env_value == nullptr) {
    return true;
  }
  const std::string value = toLower(env_value);
  return !(value.empty() || value == "0" || value == "off" || value == "false"
           || value == "no");
}

bool gpuEnabled()
{
  static const bool enabled = parseGpuEnabledEnv(std::getenv("ENABLE_GPU"));
  return enabled;
}

bool setKokkosNumThreads(const int num_threads)
{
  const int normalized = num_threads > 0 ? num_threads : 0;
  const std::scoped_lock lock(g_kokkos_config_mutex);
  if (g_kokkos_initializing) {
    return false;
  }
  if (g_kokkos_pool_threads > 0) {
    return normalized > 0 && normalized == g_kokkos_pool_threads;
  }
  g_kokkos_num_threads = normalized;
  return true;
}

int getKokkosNumThreads()
{
  const std::scoped_lock lock(g_kokkos_config_mutex);
  return g_kokkos_num_threads;
}

int getKokkosPoolThreads()
{
  const std::scoped_lock lock(g_kokkos_config_mutex);
  return g_kokkos_pool_threads;
}

namespace detail {

int beginKokkosPoolInit()
{
  const std::scoped_lock lock(g_kokkos_config_mutex);
  g_kokkos_initializing = true;
  return g_kokkos_num_threads;
}

void finishKokkosPoolInit(const int pool_threads)
{
  const std::scoped_lock lock(g_kokkos_config_mutex);
  g_kokkos_initializing = false;
  if (pool_threads > 0 && g_kokkos_pool_threads == 0) {
    g_kokkos_pool_threads = pool_threads;
  }
}

void abortKokkosPoolInit()
{
  const std::scoped_lock lock(g_kokkos_config_mutex);
  g_kokkos_initializing = false;
}

}  // namespace detail

}  // namespace utl
