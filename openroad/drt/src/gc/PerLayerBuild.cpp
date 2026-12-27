// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/PerLayerBuild.h"

#include <omp.h>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <functional>
#include <vector>

namespace drt {

void buildPerLayer(int count,
                   int requested_threads,
                   size_t items,
                   const std::function<void(int)>& build)
{
  const bool parallel = !omp_in_parallel() && items >= kPerLayerBuildMinItems
                        && requested_threads > 1 && count > 1;
  if (!parallel) {
    for (int i = 0; i < count; ++i) {
      build(i);
    }
    return;
  }
  std::vector<std::exception_ptr> errors(count);
#pragma omp parallel for num_threads(std::min(requested_threads, count)) \
    schedule(dynamic, 1)
  for (int i = 0; i < count; ++i) {
    try {
      build(i);
    } catch (...) {
      errors[i] = std::current_exception();
    }
  }
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
}
}  // namespace drt
