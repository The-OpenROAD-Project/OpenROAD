// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "odb/pinGeometry.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "odb/isotropy.h"

namespace odb {

bool isPadOrMacro(const dbMaster* master)
{
  return master->isPad() || master->isBlock();
}

std::vector<Rect> InstOutlines::find(dbInst* inst)
{
  dbMaster* master = inst->getMaster();
  auto it = master_overlaps_.find(master);
  if (it == master_overlaps_.end()) {
    std::vector<Rect> overlaps;
    for (dbBox* box : master->getObstructions()) {
      // Via boxes have no layer.
      dbTechLayer* layer = box->getTechLayer();
      if (layer != nullptr && layer->getType() == dbTechLayerType::OVERLAP) {
        overlaps.push_back(box->getBox());
      }
    }
    it = master_overlaps_.emplace(master, std::move(overlaps)).first;
  }
  if (it->second.empty()) {
    return {inst->getBBox()->getBox()};
  }
  const dbTransform transform = inst->getTransform();
  std::vector<Rect> outline = it->second;
  for (Rect& rect : outline) {
    transform.apply(rect);
  }
  return outline;
}

std::vector<Rect> findDieOutline(dbBlock* block)
{
  const Polygon die = block->getDieAreaPolygon();
  if (die.isRect()) {
    return {block->getDieArea()};
  }
  std::vector<Rect> outline
      = geom::extractRectangles(geom::toPolygonSet90(die));
  if (outline.empty()) {
    outline.push_back(block->getDieArea());
  }
  return outline;
}

namespace {

// Which side of a ray its rects must cover; both also takes zero-width rects.
enum class RaySide
{
  lower,
  upper,
  both,
};

}  // namespace

// Returns where a ray from point toward edge, on side of it, leaves the union
// of outline, or nullopt if that side of point is outside outline.
static std::optional<int> findExitOnSide(const std::vector<Rect>& outline,
                                         const Point& point,
                                         const PinEdge edge,
                                         const RaySide side)
{
  const Orientation2D along = (edge == PinEdge::north || edge == PinEdge::south)
                                  ? vertical
                                  : horizontal;
  const Orientation2D across = along.turn_90();
  const bool forward = edge == PinEdge::north || edge == PinEdge::east;
  const int offset = point.get(across);
  const auto covers_side = [&](const Rect& rect) {
    const int low = rect.low(across);
    const int high = rect.high(across);
    switch (side) {
      case RaySide::lower:
        return low < offset && offset <= high;
      case RaySide::upper:
        return low <= offset && offset < high;
      case RaySide::both:
        break;
    }
    return low <= offset && offset <= high;
  };
  int pos = point.get(along);
  const bool inside = std::ranges::any_of(outline, [&](const Rect& rect) {
    return covers_side(rect) && rect.low(along) <= pos
           && pos <= rect.high(along);
  });
  if (!inside) {
    return std::nullopt;
  }
  bool moved = true;
  while (moved) {
    moved = false;
    for (const Rect& rect : outline) {
      if (!covers_side(rect)) {
        continue;
      }
      if (forward && rect.low(along) <= pos && pos < rect.high(along)) {
        pos = rect.high(along);
        moved = true;
      } else if (!forward && rect.low(along) < pos && pos <= rect.high(along)) {
        pos = rect.low(along);
        moved = true;
      }
    }
  }
  return pos;
}

// Returns where a ray from point toward edge leaves the union of outline.
// A ray along a wall stops at the nearer exit of its two sides.
static int findExitCoordinate(const std::vector<Rect>& outline,
                              const Point& point,
                              const PinEdge edge)
{
  const std::optional<int> lower
      = findExitOnSide(outline, point, edge, RaySide::lower);
  const std::optional<int> upper
      = findExitOnSide(outline, point, edge, RaySide::upper);
  if (lower && upper) {
    const bool forward = edge == PinEdge::north || edge == PinEdge::east;
    return forward ? std::min(*lower, *upper) : std::max(*lower, *upper);
  }
  if (lower || upper) {
    return lower ? *lower : *upper;
  }
  // Only a zero-width rect holds point.
  return findExitOnSide(outline, point, edge, RaySide::both)
      .value_or(point.get(edge == PinEdge::north || edge == PinEdge::south
                              ? vertical
                              : horizontal));
}

// Returns the area where a and b overlap, or 0.
static int64_t overlapArea(const Rect& a, const Rect& b)
{
  const int64_t dx
      = int64_t{std::min(a.xMax(), b.xMax())} - std::max(a.xMin(), b.xMin());
  const int64_t dy
      = int64_t{std::min(a.yMax(), b.yMax())} - std::max(a.yMin(), b.yMin());
  return (dx > 0 && dy > 0) ? dx * dy : 0;
}

// Returns where rays from box's center, clamped into outline, leave it.
static Rect findBoundsAround(const std::vector<Rect>& outline, const Rect& box)
{
  const Point center = box.center();
  // Ties go to the rect overlapping box most, then the lowest, so the order of
  // outline does not matter.
  const Rect nearest = std::ranges::min(outline, {}, [&](const Rect& rect) {
    return std::tuple(
        Point::manhattanDistance(rect.closestPtInside(center), center),
        -overlapArea(rect, box),
        rect);
  });
  const Point start = nearest.closestPtInside(center);
  return Rect(findExitCoordinate(outline, start, PinEdge::west),
              findExitCoordinate(outline, start, PinEdge::south),
              findExitCoordinate(outline, start, PinEdge::east),
              findExitCoordinate(outline, start, PinEdge::north));
}

// Returns the distance from box to edge of bounds.
static int distanceToEdge(const Rect& bounds,
                          const Rect& box,
                          const PinEdge edge)
{
  switch (edge) {
    case PinEdge::north:
      return bounds.yMax() - box.yMax();
    case PinEdge::south:
      return box.yMin() - bounds.yMin();
    case PinEdge::east:
      return bounds.xMax() - box.xMax();
    case PinEdge::west:
      return box.xMin() - bounds.xMin();
    case PinEdge::none:
      break;
  }
  return std::numeric_limits<int>::max();
}

// Returns whether edge is one of the edges of bounds closest to box.
static bool isClosestBoundsEdge(const Rect& bounds,
                                const Rect& box,
                                const PinEdge edge)
{
  const int min_dist = std::min({
      distanceToEdge(bounds, box, PinEdge::north),
      distanceToEdge(bounds, box, PinEdge::south),
      distanceToEdge(bounds, box, PinEdge::east),
      distanceToEdge(bounds, box, PinEdge::west),
  });
  return distanceToEdge(bounds, box, edge) == min_dist;
}

bool isClosestEdge(const std::vector<Rect>& outline,
                   const Rect& box,
                   const PinEdge edge)
{
  return isClosestBoundsEdge(findBoundsAround(outline, box), box, edge);
}

// Returns the edge of bounds closest to box; ties favor north, south, east.
static PinEdge findClosestEdge(const Rect& bounds, const Rect& box)
{
  if (isClosestBoundsEdge(bounds, box, PinEdge::north)) {
    return PinEdge::north;
  }
  if (isClosestBoundsEdge(bounds, box, PinEdge::south)) {
    return PinEdge::south;
  }
  if (isClosestBoundsEdge(bounds, box, PinEdge::east)) {
    return PinEdge::east;
  }
  return PinEdge::west;
}

PinEdge findPinEdge(const std::vector<Rect>& outline,
                    const std::vector<Rect>& boxes)
{
  int n_count = 0;
  int s_count = 0;
  int e_count = 0;
  int w_count = 0;
  for (const Rect& box : boxes) {
    const PinEdge edge = findClosestEdge(findBoundsAround(outline, box), box);
    if (edge == PinEdge::north) {
      n_count += 1;
    } else if (edge == PinEdge::south) {
      s_count += 1;
    } else if (edge == PinEdge::east) {
      e_count += 1;
    } else {
      w_count += 1;
    }
  }

  // voting system to determine the pin edge after checking all pin boxes
  const int edge_count = std::max({n_count, s_count, e_count, w_count});
  if (edge_count == n_count) {
    return PinEdge::north;
  }
  if (edge_count == s_count) {
    return PinEdge::south;
  }
  if (edge_count == e_count) {
    return PinEdge::east;
  }
  return PinEdge::west;
}

PinEdge findITermEdge(dbITerm* iterm, InstOutlines& outlines)
{
  dbInst* inst = iterm->getInst();
  const dbTransform transform = inst->getTransform();
  std::vector<Rect> boxes;
  for (dbMPin* mpin : iterm->getMTerm()->getMPins()) {
    for (dbBox* box : mpin->getGeometry()) {
      // Via boxes have no layer.
      dbTechLayer* layer = box->getTechLayer();
      if (layer == nullptr || layer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      Rect rect = box->getBox();
      transform.apply(rect);
      boxes.push_back(rect);
    }
  }
  return findPinEdge(outlines.find(inst), boxes);
}

int coordinateTowardEdge(const PinEdge edge, const Point& point)
{
  switch (edge) {
    case PinEdge::north:
      return point.y();
    case PinEdge::south:
      return -point.y();
    case PinEdge::east:
      return point.x();
    case PinEdge::west:
      return -point.x();
    case PinEdge::none:
      break;
  }
  return 0;
}

dbITerm* findCoveringITerm(dbBTerm* bterm)
{
  dbNet* net = bterm->getNet();
  if (net == nullptr) {
    return nullptr;
  }

  std::vector<std::pair<dbTechLayer*, Rect>> port_shapes;
  for (dbBPin* bpin : bterm->getBPins()) {
    if (!bpin->getPlacementStatus().isPlaced()) {
      continue;
    }
    for (dbBox* box : bpin->getBoxes()) {
      dbTechLayer* layer = box->getTechLayer();
      if (layer->getType() == dbTechLayerType::ROUTING) {
        port_shapes.emplace_back(layer, box->getBox());
      }
    }
  }
  if (port_shapes.empty()) {
    return nullptr;
  }

  for (dbITerm* iterm : net->getITerms()) {
    dbInst* inst = iterm->getInst();
    if (!inst->isPlaced()) {
      continue;
    }
    const dbTransform transform = inst->getTransform();
    std::vector<std::pair<dbTechLayer*, Rect>> pin_shapes;
    for (dbMPin* mpin : iterm->getMTerm()->getMPins()) {
      for (dbBox* box : mpin->getGeometry()) {
        Rect rect = box->getBox();
        transform.apply(rect);
        pin_shapes.emplace_back(box->getTechLayer(), rect);
      }
    }
    const bool covers_port
        = std::ranges::all_of(port_shapes, [&](const auto& port_shape) {
            return std::ranges::any_of(pin_shapes, [&](const auto& pin_shape) {
              return pin_shape.first == port_shape.first
                     && pin_shape.second.contains(port_shape.second);
            });
          });
    if (covers_port) {
      return iterm;
    }
  }

  return nullptr;
}

}  // namespace odb
