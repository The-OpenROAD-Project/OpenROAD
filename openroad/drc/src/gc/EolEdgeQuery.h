// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "boost/geometry/index/detail/rtree/utilities/view.hpp"
#include "boost/polygon/polygon.hpp"
#include "db/gcObj/gcShape.h"
#include "frRTree.h"

namespace drt {
// The facing-edge query of the end-of-line check: a walk of the merged polygon
// edge R-tree of a layer that keeps only the edges an EOL rule can pair with
// the source edge.
class EolEdgeQuery
{
 public:
  using EdgeTree = RTree<gcSegment*, segment_t>;
  struct Box
  {
    int64_t xl, yl, xh, yh;
  };
  struct Edge
  {
    int32_t x1, y1, x2, y2;
    uint64_t pin;
    bool fixed;
  };
  // E/W/N/S; a non-Manhattan or zero-length edge is UNKNOWN, is never filtered
  // out and is left to the existing FlexGC check.
  static frDirEnum direction(const Edge& e);
  // Whether two edge directions face each other (E and W, or N and S).
  static bool opposite(frDirEnum a, frDirEnum b);
  static Box bounds(const Edge& e);
  // The bounds of an edge grown by one unit toward the side an EOL rule
  // looks at; unchanged for an UNKNOWN direction.
  static Box trigger(const Edge& e);
  static bool intersects(const Box& a, const Box& b, bool touch = true)
  {
    return touch ? a.xl <= b.xh && b.xl <= a.xh && a.yl <= b.yh && b.yl <= a.yh
                 : a.xl < b.xh && b.xl < a.xh && a.yl < b.yh && b.yl < a.yh;
  }
  static bool keep(const Edge& source, const Edge& target, const Box& query);
  static Edge pack(gcSegment* e);
  template <class BoxType>
  static Box box(const BoxType& b)
  {
    return {
        boost::geometry::get<boost::geometry::min_corner, 0>(b),
        boost::geometry::get<boost::geometry::min_corner, 1>(b),
        boost::geometry::get<boost::geometry::max_corner, 0>(b),
        boost::geometry::get<boost::geometry::max_corner, 1>(b),
    };
  }
  template <class Members>
  struct Search : Members::visitor_const
  {
    using Internal = Members::internal_node;
    using Leaf = Members::leaf;
    const box_t& query_box;
    Box query, area;
    Edge source;
    const frDirEnum source_direction;
    std::vector<gcSegment*>& result;
    Search(const box_t& q,
           const Box& a,
           gcSegment* s,
           std::vector<gcSegment*>& out)
        : query_box(q),
          query(box(q)),
          area(a),
          source(pack(s)),
          source_direction(direction(source)),
          result(out)
    {
    }
    void operator()(const Internal& n)
    {
      for (const auto& v : boost::geometry::index::detail::rtree::elements(n)) {
        if (intersects(query, box(v.first))) {
          boost::geometry::index::detail::rtree::apply_visitor(*this,
                                                               *v.second);
        }
      }
    }
    void operator()(const Leaf& n)
    {
      for (const auto& v : boost::geometry::index::detail::rtree::elements(n)) {
        // Most leaves miss the window. Read the coordinates stored in the
        // tree first, and touch gcSegment / gcPin metadata only for spatial
        // hits.
        Edge target{
            boost::geometry::get<0, 0>(v.first),
            boost::geometry::get<0, 1>(v.first),
            boost::geometry::get<1, 0>(v.first),
            boost::geometry::get<1, 1>(v.first),
            0,
            false,
        };
        const frDirEnum target_direction = direction(target);
        const bool facing = source_direction == frDirEnum::UNKNOWN
                            || target_direction == frDirEnum::UNKNOWN
                            || opposite(source_direction, target_direction);
        // An edge pair of known directions is a hit by bounds alone; otherwise
        // the edge must also meet the query box.
        if (facing && intersects(query, bounds(target))
            && ((source_direction != frDirEnum::UNKNOWN
                 && target_direction != frDirEnum::UNKNOWN)
                || boost::geometry::intersects(v.first, query_box))) {
          target.pin = reinterpret_cast<uintptr_t>(v.second->getPin());
          target.fixed = v.second->isFixed();
          if (keep(source, target, area)) {
            result.push_back(v.second);
          }
        }
      }
    }
  };
  static void query(const EdgeTree& tree,
                    const box_t& q,
                    gcSegment* source,
                    const gtl::rectangle_data<frCoord>& rect,
                    std::vector<gcSegment*>& result);
};

// Rectangles of route polygons, cached for one EOL pass of a standalone
// check. Polygons larger than the limits below are not cached.
struct EolRectCache
{
  using Poly = gtl::polygon_90_set_data<int>;
  using Rect = gtl::rectangle_data<int>;
  static constexpr unsigned kRouteSlots = 256;
  // Slot hash: XOR-fold of the polygon address. The low bits are dropped
  // because they are zero for aligned objects.
  static constexpr unsigned kAlignmentShift = 4;
  static constexpr unsigned kFoldShift1 = 13;
  static constexpr unsigned kFoldShift2 = 23;
  // Polygons are decomposed and cached only up to these sizes; larger ones use
  // the original Boost query.
  static constexpr size_t kMaxCachedPolygonSize = 512;
  static constexpr size_t kMaxCachedRectangles = 256;
  struct Entry
  {
    const Poly* key = nullptr;
    bool usable = false;
    std::vector<Rect> rectangles;
  };
  std::array<Entry, kRouteSlots> entries;
  static bool intersectsBySetOps(const Poly& p, const Rect& q);
  static bool scan(const Entry& entry, const Rect& q);
  static bool intersects(const Poly& p, const Rect& query, EolRectCache* cache);
};

// Only a standalone check opens a scope; other workers leave the cache unset.
// The scope owns the cache and points the worker's cache slot at it until the
// scope ends.
struct EolRectCacheScope
{
  std::unique_ptr<EolRectCache> owned;
  EolRectCache*& slot;
  EolRectCache* previous;
  EolRectCacheScope(bool enabled, EolRectCache*& cache_slot);
  ~EolRectCacheScope() { slot = previous; }
};
}  // namespace drt
