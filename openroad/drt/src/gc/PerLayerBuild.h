// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <functional>

namespace drt {
// Below this many shapes a per-layer build is not worth a parallel region.
constexpr size_t kPerLayerBuildMinItems = 4096;

// Calls build(i) for each layer i in [0, count), in parallel when there are
// at least kPerLayerBuildMinItems items, more than one thread and layer, and
// the caller is not already in a parallel region. build(i) may touch only
// layer i's data. An exception from build reaches the caller; in parallel,
// after all layers finish, as the one of the lowest failing layer.
void buildPerLayer(int count,
                   int requested_threads,
                   size_t items,
                   const std::function<void(int)>& build);
}  // namespace drt
