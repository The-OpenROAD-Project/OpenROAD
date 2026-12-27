// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/NetGeometryBatch.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

#include "db/gcObj/gcNet.h"
#include "frBaseTypes.h"
#include "utl/algorithms.h"

namespace drt {

bool NetGeometryBatch::fixedMembershipEligible(const gcNet* net,
                                               int layer,
                                               bool cut)
{
  const auto& routed = net->getPolygons(layer, false);
  const auto& fixed = net->getPolygons(layer, true);
  return routed.begin() == routed.end()
         && net->getRectangles(layer, false).empty()
         && (cut ? fixed.begin() == fixed.end()
                 : net->getRectangles(layer, true).empty());
}

NetGeometryBatch::Context NetGeometryBatch::makeContext(
    gcNet* net,
    int layer,
    bool cut,
    bool skip_fixed_geometry)
{
  Context context{
      .cut = cut,
      .points = {},
      .edges = {},
      .fixed = net->getRectangles(layer, true),
      .routed = net->getRectangles(layer, false),
      .fixed_only = false,
  };
  if (skip_fixed_geometry) {
    return context;
  }
  std::vector<gtl::polygon_90_with_holes_data<frCoord>> polygons;
  const auto shared = net->getIndexFixedPolygons().find(layer);
  if (shared != net->getIndexFixedPolygons().end()) {
    polygons = shared->second;
  } else {
    net->getPolygons(layer, true).get(polygons);
  }
  for (const auto& polygon : polygons) {
    indexRing(context, polygon);
    for (auto hole = polygon.begin_holes(); hole != polygon.end_holes();
         ++hole) {
      indexRing(context, *hole);
    }
  }
  for (const auto& rect : context.fixed) {
    const std::array p{
        Point{gtl::xl(rect), gtl::yl(rect)},
        Point{gtl::xh(rect), gtl::yl(rect)},
        Point{gtl::xh(rect), gtl::yh(rect)},
        Point{gtl::xl(rect), gtl::yh(rect)},
    };
    for (int i = 0; i < 4; ++i) {
      context.edges.emplace_back(key(p[i]), key(p[(i + 1) % 4]));
    }
  }
  utl::sort_and_unique(context.points);
  utl::sort_and_unique(context.edges);
  return context;
}

frDirEnum NetGeometryBatch::direction(const Point& a, const Point& b)
{
  if (a.x() == b.x() && a.y() != b.y()) {
    return b.y() > a.y() ? frDirEnum::N : frDirEnum::S;
  }
  if (a.y() == b.y() && a.x() != b.x()) {
    return b.x() > a.x() ? frDirEnum::E : frDirEnum::W;
  }
  return frDirEnum::UNKNOWN;
}

namespace {

// One switch key for an (incoming, outgoing) direction pair.
static_assert(static_cast<unsigned>(frDirEnum::U) < 8,
              "frDirEnum values must fit in 3 bits");
constexpr unsigned turnKey(frDirEnum in, frDirEnum out)
{
  return static_cast<unsigned>(in) * 8 + static_cast<unsigned>(out);
}

}  // namespace

void NetGeometryBatch::evaluate(const Context& context,
                                const std::vector<Point>& points,
                                std::vector<Result>& output)
{
  for (size_t i = 0; i < points.size(); ++i) {
    const auto& a = points[(i + points.size() - 1) % points.size()];
    const auto& b = points[i];
    const auto& c = points[(i + 1) % points.size()];
    Result r;
    auto incoming = direction(a, b);
    r.direction = direction(b, c);
    switch (turnKey(incoming, r.direction)) {
      case turnKey(frDirEnum::E, frDirEnum::N):
        r.type = frCornerTypeEnum::CONVEX;
        r.quadrant = frCornerDirEnum::SE;
        break;
      case turnKey(frDirEnum::N, frDirEnum::W):
        r.type = frCornerTypeEnum::CONVEX;
        r.quadrant = frCornerDirEnum::NE;
        break;
      case turnKey(frDirEnum::W, frDirEnum::S):
        r.type = frCornerTypeEnum::CONVEX;
        r.quadrant = frCornerDirEnum::NW;
        break;
      case turnKey(frDirEnum::S, frDirEnum::E):
        r.type = frCornerTypeEnum::CONVEX;
        r.quadrant = frCornerDirEnum::SW;
        break;
      case turnKey(frDirEnum::N, frDirEnum::E):
        r.type = frCornerTypeEnum::CONCAVE;
        r.quadrant = frCornerDirEnum::SE;
        break;
      case turnKey(frDirEnum::W, frDirEnum::N):
        r.type = frCornerTypeEnum::CONCAVE;
        r.quadrant = frCornerDirEnum::NE;
        break;
      case turnKey(frDirEnum::S, frDirEnum::W):
        r.type = frCornerTypeEnum::CONCAVE;
        r.quadrant = frCornerDirEnum::NW;
        break;
      case turnKey(frDirEnum::E, frDirEnum::S):
        r.type = frCornerTypeEnum::CONCAVE;
        r.quadrant = frCornerDirEnum::SW;
        break;
      default:
        // Not a corner: type and quadrant stay UNKNOWN.
        break;
    }
    r.edge_fixed
        = context.fixed_only
          || std::ranges::binary_search(context.edges, Edge{key(b), key(c)});
    if (!context.cut) {
      r.corner_fixed = context.fixed_only
                       || std::ranges::binary_search(context.points, key(b));
    } else if (r.type == frCornerTypeEnum::CONVEX) {
      for (const auto& rect : context.fixed) {
        bool right = r.quadrant == frCornerDirEnum::NE
                     || r.quadrant == frCornerDirEnum::SE;
        bool top = r.quadrant == frCornerDirEnum::NE
                   || r.quadrant == frCornerDirEnum::NW;
        if (b.x() == (right ? gtl::xh(rect) : gtl::xl(rect))
            && b.y() == (top ? gtl::yh(rect) : gtl::yl(rect))) {
          r.corner_fixed = true;
          break;
        }
      }
    } else if (r.type == frCornerTypeEnum::CONCAVE) {
      r.corner_fixed = true;
      for (const auto& rect : context.routed) {
        if (gtl::contains(rect, b, true) && !gtl::contains(rect, b, false)) {
          r.corner_fixed = false;
          break;
        }
      }
    }
    output[i] = r;
  }
}

void NetGeometryBatch::materialize(const Ring& ring, int layer, gcNet* net)
{
  const size_t n = ring.points.size();
  auto [edges, corners] = net->addGeometryRing(ring.pin, n);
  for (size_t i = 0; i < n; ++i) {
    const size_t previous = (i + n - 1) % n, next = (i + 1) % n;
    auto& e = edges[i];
    e.setSegment(ring.points[i], ring.points[next]);
    e.setFixed(ring.results[i].edge_fixed);
    e.setLayerNum(layer);
    e.addToPin(ring.pin);
    e.addToNet(net);
    e.setPrevEdge(&edges[previous]);
    e.setNextEdge(&edges[next]);
    e.setLowCorner(&corners[i]);
    e.setHighCorner(&corners[next]);
    auto& c = corners[i];
    c.x(ring.points[i].x());
    c.y(ring.points[i].y());
    c.setType(ring.results[i].type);
    c.setDir(ring.results[i].quadrant);
    c.setFixed(ring.results[i].corner_fixed);
    c.setLayerNum(layer);
    c.addToPin(ring.pin);
    c.setPrevEdge(&edges[previous]);
    c.setNextEdge(&edges[i]);
    c.setPrevCorner(&corners[previous]);
    c.setNextCorner(&corners[next]);
  }
}

}  // namespace drt
