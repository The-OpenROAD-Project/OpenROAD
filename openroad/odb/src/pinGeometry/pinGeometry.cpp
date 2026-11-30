// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "odb/pinGeometry.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace odb {

bool isPadOrMacro(const dbMaster* master)
{
  return master->isPad() || master->isBlock();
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

bool isClosestEdge(const Rect& bounds, const Rect& box, const PinEdge edge)
{
  const int min_dist = std::min({
      distanceToEdge(bounds, box, PinEdge::north),
      distanceToEdge(bounds, box, PinEdge::south),
      distanceToEdge(bounds, box, PinEdge::east),
      distanceToEdge(bounds, box, PinEdge::west),
  });
  return distanceToEdge(bounds, box, edge) == min_dist;
}

// Returns the edge of bounds closest to box; ties favor north, south, east.
static PinEdge findClosestEdge(const Rect& bounds, const Rect& box)
{
  if (isClosestEdge(bounds, box, PinEdge::north)) {
    return PinEdge::north;
  }
  if (isClosestEdge(bounds, box, PinEdge::south)) {
    return PinEdge::south;
  }
  if (isClosestEdge(bounds, box, PinEdge::east)) {
    return PinEdge::east;
  }
  return PinEdge::west;
}

PinEdge findPinEdge(const Rect& bounds, const std::vector<Rect>& boxes)
{
  int n_count = 0;
  int s_count = 0;
  int e_count = 0;
  int w_count = 0;
  for (const Rect& box : boxes) {
    const PinEdge edge = findClosestEdge(bounds, box);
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

PinEdge findITermEdge(dbITerm* iterm)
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
  return findPinEdge(inst->getBBox()->getBox(), boxes);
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
