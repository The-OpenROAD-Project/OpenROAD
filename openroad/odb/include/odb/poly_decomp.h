// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <vector>

#include "odb/geom.h"

namespace odb {

enum class PolyDecompMode
{
  kOuter,  // Covering outer approximation (for obstructions/blockages)
  kInner,  // Inscribed inner approximation (for pin geometry)
};

// Decompose a simple polygon into rectangles.
// Rectilinear polygons are decomposed exactly; non-rectilinear polygons are
// approximated according to `mode`. When `max_step > 0`, slanted edges are
// subdivided to bound horizontal step error to `max_step` DBU (up to a
// safety strip cap).
// The polygon points are assumed to be in clockwise order.
void decompose_polygon(const std::vector<Point>& points,
                       std::vector<Rect>& rects,
                       PolyDecompMode mode = PolyDecompMode::kOuter,
                       int max_step = 0);

// Returns true if the verticies of this polygon are clockwise orderd.
bool polygon_is_clockwise(const std::vector<Point>& points);

}  // namespace odb
