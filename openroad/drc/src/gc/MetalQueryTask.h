// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>

#include "frBaseTypes.h"

namespace drt {
// One query of a batched metal spacing check: the rectangle, its pin and the
// query box.
struct MetalQueryTask
{
  gcRect* rect = nullptr;
  gcPin* pin = nullptr;
  box_t box;
  bool special = false;
};
// The batched metal spacing check queues up to kMetalQueryBatchTasks
// rectangles and queries them together. The results kept for one batch hold
// at most kMetalQueryCandidates rectangles; a rectangle on a layer with more
// rectangles than that is queried when it is checked.
constexpr size_t kMetalQueryBatchTasks = 64;
constexpr size_t kMetalQueryCandidates = 65536;
}  // namespace drt
