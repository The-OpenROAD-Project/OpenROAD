// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/EolEdgeQuery.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

#include "db/gcObj/gcShape.h"
#include "frBaseTypes.h"

namespace drt {

frDirEnum EolEdgeQuery::direction(const Edge& e)
{
  if (e.y1 == e.y2 && e.x1 != e.x2) {
    return e.x1 < e.x2 ? frDirEnum::E : frDirEnum::W;
  }
  if (e.x1 == e.x2 && e.y1 != e.y2) {
    return e.y1 < e.y2 ? frDirEnum::N : frDirEnum::S;
  }
  return frDirEnum::UNKNOWN;
}

bool EolEdgeQuery::opposite(frDirEnum a, frDirEnum b)
{
  switch (a) {
    case frDirEnum::E:
      return b == frDirEnum::W;
    case frDirEnum::W:
      return b == frDirEnum::E;
    case frDirEnum::N:
      return b == frDirEnum::S;
    case frDirEnum::S:
      return b == frDirEnum::N;
    default:
      return false;
  }
}

EolEdgeQuery::Box EolEdgeQuery::trigger(const Edge& e)
{
  Box box = bounds(e);
  switch (direction(e)) {
    case frDirEnum::E:
      ++box.yh;
      break;
    case frDirEnum::W:
      --box.yl;
      break;
    case frDirEnum::N:
      --box.xl;
      break;
    case frDirEnum::S:
      ++box.xh;
      break;
    default:
      break;
  }
  return box;
}

EolEdgeQuery::Box EolEdgeQuery::bounds(const Edge& e)
{
  return {
      .xl = std::min(e.x1, e.x2),
      .yl = std::min(e.y1, e.y2),
      .xh = std::max(e.x1, e.x2),
      .yh = std::max(e.y1, e.y2),
  };
}

bool EolEdgeQuery::keep(const Edge& source,
                        const Edge& target,
                        const Box& query)
{
  const frDirEnum sd = direction(source), td = direction(target);
  if (sd == frDirEnum::UNKNOWN || td == frDirEnum::UNKNOWN) {
    return true;
  }
  if (source.pin == target.pin || (source.fixed && target.fixed)
      || !opposite(sd, td)) {
    return false;
  }
  return intersects(query, trigger(target), false);
}

EolEdgeQuery::Edge EolEdgeQuery::pack(gcSegment* e)
{
  return {
      .x1 = e->low().x(),
      .y1 = e->low().y(),
      .x2 = e->high().x(),
      .y2 = e->high().y(),
      .pin = reinterpret_cast<uintptr_t>(e->getPin()),
      .fixed = e->isFixed(),
  };
}

void EolEdgeQuery::query(const EdgeTree& tree,
                         const box_t& q,
                         gcSegment* source,
                         const gtl::rectangle_data<frCoord>& rect,
                         std::vector<gcSegment*>& result)
{
  using View = bgi::detail::rtree::utilities::view<EdgeTree>;
  Search<View::members_holder> visitor(q,
                                       {
                                           .xl = gtl::xl(rect),
                                           .yl = gtl::yl(rect),
                                           .xh = gtl::xh(rect),
                                           .yh = gtl::yh(rect),
                                       },
                                       source,
                                       result);
  View(tree).apply_visitor(visitor);
}

bool EolRectCache::intersectsBySetOps(const Poly& p, const Rect& q)
{
  using boost::polygon::operators::operator+=;
  using boost::polygon::operators::operator&=;
  Poly clipped;
  clipped += q;
  clipped &= p;
  return !gtl::empty(clipped);
}

EolRectCacheScope::EolRectCacheScope(bool enabled, EolRectCache*& cache_slot)
    : slot(cache_slot), previous(cache_slot)
{
  if (enabled) {
    owned = std::make_unique<EolRectCache>();
  }
  slot = owned.get();
}

bool EolRectCache::scan(const Entry& entry, const Rect& q)
{
  return gtl::xl(q) < gtl::xh(q) && gtl::yl(q) < gtl::yh(q)
         && std::ranges::any_of(
             entry.rectangles,
             [&](const Rect& r) {
               return gtl::xl(q) < gtl::xh(r) && gtl::xh(q) > gtl::xl(r)
                      && gtl::yl(q) < gtl::yh(r) && gtl::yh(q) > gtl::yl(r);
             });
}

bool EolRectCache::intersects(const Poly& p,
                              const Rect& query,
                              EolRectCache* cache)
{
  bool result = false;
  Entry* entry = nullptr;
  if (cache) {
    uintptr_t key = reinterpret_cast<uintptr_t>(&p);
    const unsigned slot = ((key >> kAlignmentShift) ^ (key >> kFoldShift1)
                           ^ (key >> kFoldShift2))
                          % kRouteSlots;
    entry = &cache->entries[slot];
    if (entry->key != &p) {
      entry->key = &p;
      entry->usable = false;
      entry->rectangles.clear();
      // size() canonicalizes the set before get_rectangles().
      if (p.size() <= kMaxCachedPolygonSize) {
        p.get_rectangles(entry->rectangles);
        entry->usable = entry->rectangles.size() <= kMaxCachedRectangles;
      }
      if (!entry->usable) {
        std::vector<Rect>().swap(entry->rectangles);
      }
    }
  }
  if (!entry || !entry->usable) {
    result = intersectsBySetOps(p, query);
  } else {
    result = scan(*entry, query);
  }
  return result;
}

}  // namespace drt
