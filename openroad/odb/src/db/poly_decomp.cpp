// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "odb/poly_decomp.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "odb/geom.h"
#include "odb/geom_boost.h"  // IWYU pragma: keep

namespace gtl = boost::polygon;

namespace odb {

namespace {

bool is_manhattan(const std::vector<Point>& points)
{
  if (points.size() < 3) {
    return false;
  }
  for (std::size_t i = 0; i < points.size(); ++i) {
    const Point& p0 = points[i];
    const Point& p1 = points[(i + 1) % points.size()];
    if (p0.x() != p1.x() && p0.y() != p1.y()) {
      return false;
    }
  }
  return true;
}

int64_t floor_div(const int64_t num, const int64_t den)
{
  int64_t q = num / den;
  const int64_t r = num % den;
  if (r != 0 && r < 0) {
    --q;
  }
  return q;
}

int64_t ceil_div(const int64_t num, const int64_t den)
{
  int64_t q = num / den;
  const int64_t r = num % den;
  if (r != 0 && r > 0) {
    ++q;
  }
  return q;
}

void decompose_non_manhattan(const std::vector<Point>& points,
                             std::vector<Rect>& rects,
                             const PolyDecompMode mode,
                             const int max_step)
{
  if (points.size() < 3) {
    return;
  }

  gtl::polygon_data<int> polygon;
  polygon.set(points.begin(), points.end());

  gtl::polygon_set_data<int> polygon_set;
  polygon_set.insert(polygon);

  std::vector<gtl::polygon_data<int>> trapezoids;
  polygon_set.get_trapezoids(trapezoids, gtl::HORIZONTAL);

  constexpr int kDefaultStripsPerTrapezoid = 16;
  constexpr int kMaxStripsPerTrapezoid = 256;
  gtl::polygon_90_set_data<int> rect_set;

  for (const auto& trap : trapezoids) {
    if (trap.size() < 3) {
      continue;
    }

    int x_min = std::numeric_limits<int>::max();
    int y_min = std::numeric_limits<int>::max();
    int x_max = std::numeric_limits<int>::min();
    int y_max = std::numeric_limits<int>::min();
    for (const auto& pt : trap) {
      x_min = std::min(x_min, pt.x());
      y_min = std::min(y_min, pt.y());
      x_max = std::max(x_max, pt.x());
      y_max = std::max(y_max, pt.y());
    }
    if (x_min >= x_max || y_min >= y_max) {
      continue;
    }

    int x_bot_min = std::numeric_limits<int>::max();
    int x_bot_max = std::numeric_limits<int>::min();
    int x_top_min = std::numeric_limits<int>::max();
    int x_top_max = std::numeric_limits<int>::min();
    bool has_mid_vertex = false;
    for (const auto& pt : trap) {
      if (pt.y() == y_min) {
        x_bot_min = std::min(x_bot_min, pt.x());
        x_bot_max = std::max(x_bot_max, pt.x());
      } else if (pt.y() == y_max) {
        x_top_min = std::min(x_top_min, pt.x());
        x_top_max = std::max(x_top_max, pt.x());
      } else {
        has_mid_vertex = true;
      }
    }

    if (has_mid_vertex) {
      if (mode == PolyDecompMode::kOuter) {
        rect_set.insert(gtl::rectangle_data<int>(x_min, y_min, x_max, y_max));
      }
      continue;
    }

    if (x_bot_min == x_top_min && x_bot_max == x_top_max) {
      rect_set.insert(gtl::rectangle_data<int>(x_min, y_min, x_max, y_max));
      continue;
    }

    const int64_t dy = static_cast<int64_t>(y_max) - y_min;
    const int64_t left_dx = static_cast<int64_t>(x_top_min) - x_bot_min;
    const int64_t right_dx = static_cast<int64_t>(x_top_max) - x_bot_max;
    const int64_t dx_slant = std::max(std::abs(left_dx), std::abs(right_dx));

    int64_t desired_strips = kDefaultStripsPerTrapezoid;
    if (mode == PolyDecompMode::kOuter) {
      if (max_step > 0) {
        desired_strips = ceil_div(dx_slant, max_step);
      }
    } else {
      const int64_t max_width
          = std::max(static_cast<int64_t>(x_bot_max) - x_bot_min,
                     static_cast<int64_t>(x_top_max) - x_top_min);
      const int64_t width_step = std::max<int64_t>(1, max_width / 3);
      if (max_step > 0) {
        const int64_t eff_step = std::min<int64_t>(max_step, width_step);
        desired_strips = std::max<int64_t>(2, ceil_div(dx_slant, eff_step));
      } else {
        desired_strips = std::max<int64_t>(kDefaultStripsPerTrapezoid,
                                           ceil_div(dx_slant, width_step));
      }
    }

    const int num_strips = static_cast<int>(std::clamp<int64_t>(
        desired_strips, 1, std::min<int64_t>(dy, kMaxStripsPerTrapezoid)));
    for (int i = 0; i < num_strips; ++i) {
      const int y0 = y_min + static_cast<int>((dy * i) / num_strips);
      const int y1 = y_min + static_cast<int>((dy * (i + 1)) / num_strips);
      if (y0 >= y1) {
        continue;
      }
      const int64_t dy0 = static_cast<int64_t>(y0) - y_min;
      const int64_t dy1 = static_cast<int64_t>(y1) - y_min;
      int strip_xmin = 0;
      int strip_xmax = 0;
      if (mode == PolyDecompMode::kOuter) {
        const int xl0
            = static_cast<int>(x_bot_min + floor_div(left_dx * dy0, dy));
        const int xl1
            = static_cast<int>(x_bot_min + floor_div(left_dx * dy1, dy));
        const int xr0
            = static_cast<int>(x_bot_max + ceil_div(right_dx * dy0, dy));
        const int xr1
            = static_cast<int>(x_bot_max + ceil_div(right_dx * dy1, dy));
        strip_xmin = std::min(xl0, xl1);
        strip_xmax = std::max(xr0, xr1);
      } else {
        const int xl0
            = static_cast<int>(x_bot_min + ceil_div(left_dx * dy0, dy));
        const int xl1
            = static_cast<int>(x_bot_min + ceil_div(left_dx * dy1, dy));
        const int xr0
            = static_cast<int>(x_bot_max + floor_div(right_dx * dy0, dy));
        const int xr1
            = static_cast<int>(x_bot_max + floor_div(right_dx * dy1, dy));
        strip_xmin = std::max(xl0, xl1);
        strip_xmax = std::min(xr0, xr1);
      }
      if (strip_xmin < strip_xmax) {
        rect_set.insert(
            gtl::rectangle_data<int>(strip_xmin, y0, strip_xmax, y1));
      }
    }
  }

  rect_set.get_rectangles(rects);
}

}  // namespace

void decompose_polygon(const std::vector<Point>& points,
                       std::vector<Rect>& rects,
                       const PolyDecompMode mode,
                       const int max_step)
{
  if (!is_manhattan(points)) {
    decompose_non_manhattan(points, rects, mode, max_step);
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
