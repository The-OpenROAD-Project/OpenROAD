// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PinGeometry.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "odb/isotropy.h"

namespace grt {

std::vector<odb::Rect> InstOutlines::find(odb::dbInst* inst)
{
  odb::dbMaster* master = inst->getMaster();
  auto it = master_overlaps_.find(master);
  if (it == master_overlaps_.end()) {
    std::vector<odb::Rect> overlaps;
    for (odb::dbBox* box : master->getObstructions()) {
      // Via boxes have no layer.
      odb::dbTechLayer* layer = box->getTechLayer();
      if (layer != nullptr
          && layer->getType() == odb::dbTechLayerType::OVERLAP) {
        overlaps.push_back(box->getBox());
      }
    }
    it = master_overlaps_.emplace(master, std::move(overlaps)).first;
  }
  if (it->second.empty()) {
    return {inst->getBBox()->getBox()};
  }
  const odb::dbTransform transform = inst->getTransform();
  std::vector<odb::Rect> outline = it->second;
  for (odb::Rect& rect : outline) {
    transform.apply(rect);
  }
  return outline;
}

std::vector<odb::Rect> findDieOutline(odb::dbBlock* block)
{
  const odb::Polygon die = block->getDieAreaPolygon();
  if (die.isRect()) {
    return {block->getDieArea()};
  }
  std::vector<odb::Rect> outline
      = odb::geom::extractRectangles(odb::geom::toPolygonSet90(die));
  if (outline.empty()) {
    outline.push_back(block->getDieArea());
  }
  return outline;
}

// Returns where a ray from point toward edge leaves the union of outline.
static int findExitCoordinate(const std::vector<odb::Rect>& outline,
                              const odb::Point& point,
                              const PinEdge edge)
{
  const odb::Orientation2D along
      = (edge == PinEdge::north || edge == PinEdge::south) ? odb::vertical
                                                           : odb::horizontal;
  const odb::Orientation2D across = along.turn_90();
  const bool forward = edge == PinEdge::north || edge == PinEdge::east;
  const int offset = point.get(across);
  int pos = point.get(along);
  bool moved = true;
  while (moved) {
    moved = false;
    for (const odb::Rect& rect : outline) {
      if (offset < rect.low(across) || offset > rect.high(across)) {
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

// Returns where rays from box's center, clamped into outline, leave it.
static odb::Rect findBoundsAround(const std::vector<odb::Rect>& outline,
                                  const odb::Rect& box)
{
  const odb::Point center = box.center();
  const odb::Rect nearest
      = std::ranges::min(outline, {}, [&](const odb::Rect& rect) {
          return odb::manhattanDistance(rect, center);
        });
  const odb::Point start = nearest.closestPtInside(center);
  return odb::Rect(findExitCoordinate(outline, start, PinEdge::west),
                   findExitCoordinate(outline, start, PinEdge::south),
                   findExitCoordinate(outline, start, PinEdge::east),
                   findExitCoordinate(outline, start, PinEdge::north));
}

// Returns the distance from box to edge of bounds.
static int distanceToEdge(const odb::Rect& bounds,
                          const odb::Rect& box,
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
static bool isClosestBoundsEdge(const odb::Rect& bounds,
                                const odb::Rect& box,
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

bool isClosestEdge(const std::vector<odb::Rect>& outline,
                   const odb::Rect& box,
                   const PinEdge edge)
{
  return isClosestBoundsEdge(findBoundsAround(outline, box), box, edge);
}

// Returns the edge of bounds closest to box; ties favor north, south, east.
static PinEdge findClosestEdge(const odb::Rect& bounds, const odb::Rect& box)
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

PinEdge findPinEdge(const std::vector<odb::Rect>& outline,
                    const std::vector<odb::Rect>& boxes)
{
  int n_count = 0;
  int s_count = 0;
  int e_count = 0;
  int w_count = 0;
  for (const odb::Rect& box : boxes) {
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

PinEdge findITermEdge(odb::dbITerm* iterm, InstOutlines& outlines)
{
  odb::dbInst* inst = iterm->getInst();
  const odb::dbTransform transform = inst->getTransform();
  std::vector<odb::Rect> boxes;
  for (odb::dbMPin* mpin : iterm->getMTerm()->getMPins()) {
    for (odb::dbBox* box : mpin->getGeometry()) {
      // Via boxes have no layer.
      odb::dbTechLayer* layer = box->getTechLayer();
      if (layer == nullptr
          || layer->getType() != odb::dbTechLayerType::ROUTING) {
        continue;
      }
      odb::Rect rect = box->getBox();
      transform.apply(rect);
      boxes.push_back(rect);
    }
  }
  return findPinEdge(outlines.find(inst), boxes);
}

int coordinateTowardEdge(const PinEdge edge, const odb::Point& point)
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

odb::dbITerm* findCoveringITerm(odb::dbBTerm* bterm)
{
  odb::dbNet* net = bterm->getNet();
  if (net == nullptr) {
    return nullptr;
  }

  std::vector<std::pair<odb::dbTechLayer*, odb::Rect>> port_shapes;
  for (odb::dbBPin* bpin : bterm->getBPins()) {
    if (!bpin->getPlacementStatus().isPlaced()) {
      continue;
    }
    for (odb::dbBox* box : bpin->getBoxes()) {
      odb::dbTechLayer* layer = box->getTechLayer();
      if (layer->getType() == odb::dbTechLayerType::ROUTING) {
        port_shapes.emplace_back(layer, box->getBox());
      }
    }
  }
  if (port_shapes.empty()) {
    return nullptr;
  }

  for (odb::dbITerm* iterm : net->getITerms()) {
    odb::dbInst* inst = iterm->getInst();
    if (!inst->isPlaced()) {
      continue;
    }
    const odb::dbTransform transform = inst->getTransform();
    std::vector<std::pair<odb::dbTechLayer*, odb::Rect>> pin_shapes;
    for (odb::dbMPin* mpin : iterm->getMTerm()->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::Rect rect = box->getBox();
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

}  // namespace grt
