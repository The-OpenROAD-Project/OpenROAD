// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "definPolygon.h"

#include <algorithm>
#include <cstdint>
#include <vector>

#include "odb/db.h"
#include "odb/geom.h"
#include "odb/poly_decomp.h"

namespace odb {

definPolygon::definPolygon(const std::vector<Point>& points) : _points(points)
{
  if (_points.size() < 3) {
    return;
  }

  if (_points[0] == _points[_points.size() - 1]) {
    _points.pop_back();
  }

  if (_points.size() < 3) {
    return;
  }

  if (!polygon_is_clockwise(_points)) {
    std::ranges::reverse(_points);
  }
}

void definPolygon::decompose(std::vector<Rect>& rects,
                             const PolyDecompMode mode,
                             const dbTechLayer* layer)
{
  if (_points.size() < 3) {
    return;
  }

  int max_step = 0;
  if (layer != nullptr) {
    const uint32_t width = layer->getWidth();
    if (width > 0) {
      max_step = std::max(1, static_cast<int>(width / 2));
    } else {
      const int pitch = layer->getPitch();
      if (pitch > 0) {
        max_step = std::max(1, pitch / 4);
      }
    }
  }

  decompose_polygon(_points, rects, mode, max_step);
}

}  // namespace odb
