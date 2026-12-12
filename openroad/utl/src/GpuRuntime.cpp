// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "utl/GpuRuntime.h"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <string>

namespace utl {

namespace {

std::atomic<int> g_kokkos_num_threads{0};

std::string toLower(const char* s)
{
  std::string out(s);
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

void setKokkosNumThreads(const int num_threads)
{
  g_kokkos_num_threads.store(num_threads > 0 ? num_threads : 0,
                             std::memory_order_relaxed);
}

int getKokkosNumThreads()
{
  return g_kokkos_num_threads.load(std::memory_order_relaxed);
}

}  // namespace utl
