// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "odb/poly_decomp.h"

#include <cstddef>
#include <limits>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "odb/geom.h"
#include "odb/geom_boost.h"  // IWYU pragma: keep

namespace gtl = boost::polygon;

namespace odb {

bool polygon_is_rectilinear(const std::vector<Point>& points)
{
  const std::size_t num_vertices
      = (!points.empty() && points.front() == points.back()) ? points.size() - 1
                                                             : points.size();
  for (std::size_t i = 0; i < num_vertices; ++i) {
    const Point& p = points[i];
    const Point& q = points[(i + 1) % num_vertices];
    if (p.x() != q.x() && p.y() != q.y()) {
      return false;
    }
  }
  return true;
}

void decompose_polygon(const std::vector<Point>& points,
                       std::vector<Rect>& rects)
{
  // A polygon requires at least 4 distinct vertices.
  const std::size_t num_vertices
      = (!points.empty() && points.front() == points.back()) ? points.size() - 1
                                                             : points.size();
  if (num_vertices < 4) {
    return;
  }

  using boost::polygon::operators::operator+=;

  gtl::polygon_90_data<int> polygon;
  polygon.set(points.begin(), points.end());

  gtl::polygon_90_set_data<int> polygon_set;
  polygon_set += polygon;

  polygon_set.get_rectangles(rects);
}

// See "Orientation of a simple polygon" in
// https://en.wikipedia.org/wiki/Curve_orientation
// The a, b, c point names are used to match the wiki page
bool polygon_is_clockwise(const std::vector<Point>& P)
{
  const int n = P.size();

  if (n < 3) {
    return false;
  }

  // find a point on the convex hull of the polygon
  // Here we use the lowest-most in Y with lowest in X as a tie breaker
  int yMin = std::numeric_limits<int>::max();
  int xMin = std::numeric_limits<int>::max();
  int b = 0;  // the index of the point we are seeking
  for (int i = 0; i < n; ++i) {
    const int x = P[i].x();
    const int y = P[i].y();
    if (y < yMin || (y == yMin && x < xMin)) {
      b = i;
      yMin = y;
      xMin = x;
    }
  }

  const int a = b > 0 ? b - 1 : n - 1;  // previous pt to b
  const int c = b < n - 1 ? b + 1 : 0;  // next pt to b

  const double xa = P[a].getX();
  const double ya = P[a].getY();

  const double xb = P[b].getX();
  const double yb = P[b].getY();

  const double xc = P[c].getX();
  const double yc = P[c].getY();

  const double det
      = (xb * yc + xa * yb + ya * xc) - (ya * xb + yb * xc + xa * yc);
  return det < 0.0;
}

}  // namespace odb
