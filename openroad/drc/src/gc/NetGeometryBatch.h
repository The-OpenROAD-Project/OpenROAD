// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "db/gcObj/gcNet.h"
#include "gc/StandaloneLimits.h"

namespace drt {
// Builds the polygon edges and corners of the pins of a gcNet of a standalone
// check_drc, one layer at a time, with the fixed memberships the
// DrcGeometryIndex returned for the net. The edges and corners it builds are
// those initNet_pins_polygonEdges and initNet_pins_polygonCorners build.
class NetGeometryBatch
{
 public:
  using Point = gtl::point_data<frCoord>;
  using Rect = gtl::rectangle_data<frCoord>;
  using Edge = std::pair<uint64_t, uint64_t>;
  // Vertices one net may place in its shared edge/corner slab.
  static constexpr size_t kSlabLimit = 65536;

  static uint64_t key(const Point& p)
  {
    return (uint64_t(uint32_t(p.x())) << 32) | uint32_t(p.y());
  }

  static bool fixedMembershipEligible(const gcNet* net, int layer, bool cut);

  struct Context
  {
    bool cut;
    std::vector<uint64_t> points;
    std::vector<Edge> edges;
    const std::vector<Rect>& fixed;
    const std::vector<Rect>& routed;
    bool fixed_only{false};
  };
  struct Result
  {
    frCornerTypeEnum type{frCornerTypeEnum::UNKNOWN};
    frCornerDirEnum quadrant{frCornerDirEnum::UNKNOWN};
    frDirEnum direction{frDirEnum::UNKNOWN};
    bool edge_fixed{false}, corner_fixed{false};
  };
  struct Ring
  {
    gcPin* pin;
    size_t ordinal;
    std::vector<Point> points;
    std::vector<Result> results;
  };

  template <class Polygon>
  static void indexRing(Context& context, const Polygon& polygon)
  {
    if (polygon.begin() == polygon.end()) {
      return;
    }
    auto first = *polygon.begin();
    auto previous = first;
    for (auto i = polygon.begin(); i != polygon.end(); ++i) {
      if (!context.cut) {
        context.points.push_back(key(*i));
      }
      if (i != polygon.begin()) {
        context.edges.emplace_back(key(previous), key(*i));
      }
      previous = *i;
    }
    context.edges.emplace_back(key(previous), key(first));
  }

  // With skip_fixed_geometry the points and edges of the fixed shapes are not
  // collected.
  static Context makeContext(gcNet* net,
                             int layer,
                             bool cut,
                             bool skip_fixed_geometry = false);

  static frDirEnum direction(const Point& a, const Point& b);

  // Computes the edge and corner results of one ring from its points alone.
  static void evaluate(const Context& context,
                       const std::vector<Point>& points,
                       std::vector<Result>& output);

  static void materialize(const Ring& ring, int layer, gcNet* net);

  // Builds the geometry of the pins of net on one layer.
  template <class Tech>
  static void initializeLayer(gcNet* net, Tech* tech, size_t layer)
  {
    const auto& pins = net->getPins(layer);
    const bool cut
        = tech->getLayer(layer)->getType() == odb::dbTechLayerType::CUT;
    const bool fixed_only = fixedMembershipEligible(net, layer, cut);
    const bool classified = !cut && net->getIndexMemberships().contains(layer);
    auto context = makeContext(net, layer, cut, fixed_only || classified);
    context.fixed_only = fixed_only;
    std::vector<Ring> rings;
    for (const auto& pin : pins) {
      size_t ordinal = 0;
      auto append = [&](const auto& p) {
        Ring ring{
            .pin = pin.get(),
            .ordinal = ordinal++,
            .points = std::vector<Point>(p.begin(), p.end()),
            .results = {},
        };
        ring.results.resize(ring.points.size());
        rings.push_back(std::move(ring));
      };
      const auto* polygon = pin->getPolygon();
      append(*polygon);
      for (auto hole = polygon->begin_holes(); hole != polygon->end_holes();
           ++hole) {
        append(*hole);
      }
    }
    for (auto& ring : rings) {
      evaluate(context, ring.points, ring.results);
    }
    if (classified) {
      const auto& memberships = net->getIndexMemberships().at(layer);
      for (auto& ring : rings) {
        const auto& flags
            = memberships.at(ring.pin->getId()).rings.at(ring.ordinal);
        requireInvariant(flags.size() == ring.results.size(),
                         "index ring memberships and ring differ in size");
        for (size_t i = 0; i < flags.size(); ++i) {
          ring.results[i].corner_fixed
              = (flags[i] & DrcFixedMembership::kFixedPoint) != 0;
          ring.results[i].edge_fixed
              = (flags[i] & DrcFixedMembership::kFixedEdge) != 0;
        }
      }
    }
    for (const auto& ring : rings) {
      materialize(ring, layer, net);
    }
  }

  template <class Tech>
  static bool initialize(gcNet* net, Tech* tech)
  {
    // Preflight the whole net before changing any object. For unsupported
    // geometry this returns false with the net unchanged, and FlexGC builds
    // the edges and corners in its usual way.
    size_t vertex_count = 0;
    bool fits_slab = true;
    for (size_t layer = 0; layer < tech->getLayers().size(); ++layer) {
      for (const auto& pin : net->getPins(layer)) {
        auto supported = [&](const auto& polygon) {
          std::vector<Point> p(polygon.begin(), polygon.end());
          if (fits_slab) {
            if (p.size() > kSlabLimit - vertex_count) {
              fits_slab = false;
            } else {
              vertex_count += p.size();
            }
          }
          if (p.size() < 3) {
            return false;
          }
          for (size_t i = 0; i < p.size(); ++i) {
            if (direction(p[i], p[(i + 1) % p.size()]) == frDirEnum::UNKNOWN) {
              return false;
            }
          }
          return true;
        };
        const auto* polygon = pin->getPolygon();
        if (!supported(*polygon)) {
          return false;
        }
        for (auto hole = polygon->begin_holes(); hole != polygon->end_holes();
             ++hole) {
          if (!supported(*hole)) {
            return false;
          }
        }
      }
    }
    if (fits_slab) {
      net->createGeometryStorage(vertex_count, kSlabLimit);
    }
    for (size_t layer = 0; layer < tech->getLayers().size(); ++layer) {
      if (!net->getPins(layer).empty()) {
        initializeLayer(net, tech, layer);
      }
    }
    return true;
  }
};
}  // namespace drt
