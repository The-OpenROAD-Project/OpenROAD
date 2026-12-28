// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#include "Polygon.hh"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "AntennaCheckerImpl.hh"
#include "boost/polygon/polygon.hpp"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace ant {

Polygon rectToPolygon(const odb::Rect& rect)
{
  std::vector<Point> points{{gtl::construct<Point>(rect.xMin(), rect.yMin()),
                             gtl::construct<Point>(rect.xMin(), rect.yMax()),
                             gtl::construct<Point>(rect.xMax(), rect.yMax()),
                             gtl::construct<Point>(rect.xMax(), rect.yMin())}};
  Polygon pol;
  gtl::set_points(pol, points.begin(), points.end());
  return pol;
}

// used to find the indeces of the elements which intersect with the element pol
std::vector<int> findNodesWithIntersection(const GraphNodes& graph_nodes,
                                           const Polygon& pol)
{
  using gtl::operators::operator+=;
  using gtl::operators::operator&;

  GtlRect pol_bbox;
  if (graph_nodes.empty() || !gtl::extents(pol_bbox, pol)) {
    return {};
  }
  const int pxl = gtl::xl(pol_bbox);
  const int pxh = gtl::xh(pol_bbox);
  const int pyl = gtl::yl(pol_bbox);
  const int pyh = gtl::yh(pol_bbox);

  PolygonSet obj;
  bool scaled_ready = false;
  int index = 0;
  std::vector<int> ids;
  for (const auto& node : graph_nodes) {
    // Because pol is bloated by 1 DBU, touching boxes still intersect with
    // positive area; only strictly separated boxes can be rejected.
    if (gtl::xh(node->bbox) < pxl || gtl::xl(node->bbox) > pxh
        || gtl::yh(node->bbox) < pyl || gtl::yl(node->bbox) > pyh) {
      index++;
      continue;
    }
    if (!scaled_ready) {
      // expand object by 1
      obj += pol;
      obj += 1;
      scaled_ready = true;
    }
    if (!obj.empty() && gtl::area(node->pol & obj[0]) > 0) {
      ids.push_back(index);
    }
    index++;
  }
  return ids;
}

void wiresToPolygonSetMap(
    odb::dbWire* wires,
    odb::PtrMap<odb::dbTechLayer, PolygonSetData>& set_by_layer)
{
  odb::dbShape shape;
  odb::dbWireShapeItr shapes_it;
  std::vector<odb::dbShape> via_boxes;

  // Collect rectangles per layer and defer polygon merging until extraction.
  for (shapes_it.begin(wires); shapes_it.next(shape);) {
    if (shape.isVia()) {
      // Get three rectangles: upper_cut - via - lower_cut
      odb::dbShape::getViaBoxes(shape, via_boxes);
      for (const odb::dbShape& box : via_boxes) {
        odb::dbTechLayer* layer = box.getTechLayer();
        const odb::Rect via_rect = box.getBox();
        set_by_layer[layer].insert(gtl::construct<GtlRect>(via_rect.xMin(),
                                                           via_rect.yMin(),
                                                           via_rect.xMax(),
                                                           via_rect.yMax()));
      }
    } else {
      odb::dbTechLayer* layer = shape.getTechLayer();
      const odb::Rect wire_rect = shape.getBox();
      set_by_layer[layer].insert(gtl::construct<GtlRect>(wire_rect.xMin(),
                                                         wire_rect.yMin(),
                                                         wire_rect.xMax(),
                                                         wire_rect.yMax()));
    }
  }
}

void addPinShapes(odb::dbNet* db_net,
                  odb::PtrMap<odb::dbTechLayer, PolygonSetData>& set_by_layer)
{
  for (odb::dbITerm* iterm : db_net->getITerms()) {
    odb::dbMTerm* mterm = iterm->getMTerm();
    const bool is_block = mterm->getMaster()->getType().isBlock();
    std::vector<std::pair<double, odb::dbTechLayer*>> partial_areas;
    if (is_block) {
      mterm->getPartialMetalArea(partial_areas);
    }
    auto hasPartialArea = [&](const odb::dbTechLayer* layer) {
      return std::ranges::any_of(partial_areas, [&](const auto& entry) {
        return entry.second == nullptr || entry.second == layer;
      });
    };
    const odb::dbTransform transform = iterm->getInst()->getTransform();
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::dbTechLayer* tech_layer = box->getTechLayer();
        if (tech_layer == nullptr
            || tech_layer->getType() != odb::dbTechLayerType::ROUTING) {
          continue;
        }
        if (is_block && !hasPartialArea(tech_layer)) {
          continue;
        }
        odb::Rect pin_rect = box->getBox();
        transform.apply(pin_rect);
        set_by_layer[tech_layer].insert(
            gtl::construct<GtlRect>(pin_rect.xMin(),
                                    pin_rect.yMin(),
                                    pin_rect.xMax(),
                                    pin_rect.yMax()));
      }
    }
  }
}

}  // namespace ant
