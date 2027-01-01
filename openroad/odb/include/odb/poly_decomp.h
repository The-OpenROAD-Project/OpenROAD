// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <vector>

#include "odb/geom.h"

namespace odb {

//
// Decompose a simple polygon into rectangles.
// The polygon points are assumed to be in clockwise order.
// Non-rectilinear polygons are approximated by Boost's polygon_90 decomposition;
// check polygon_is_rectilinear() first when the caller needs an exact result.
//
void decompose_polygon(const std::vector<Point>& points,
                       std::vector<Rect>& rects);

// Returns true if every edge of this polygon is axis-aligned.
bool polygon_is_rectilinear(const std::vector<Point>& points);

// Returns true if the verticies of this polygon are clockwise orderd.
bool polygon_is_clockwise(const std::vector<Point>& points);

}  // namespace odb
