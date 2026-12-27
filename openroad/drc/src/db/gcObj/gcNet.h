// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "db/gcObj/gcBlockObject.h"
#include "db/gcObj/gcPin.h"
#include "db/gcObj/gcShape.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frBlockage.h"
#include "db/obj/frInstBlockage.h"
#include "db/obj/frNet.h"
#include "frBaseTypes.h"
#include "gc/DrcNetShapes.h"
#include "gc/StandaloneLimits.h"
#include "odb/geom.h"

namespace drt {
class frNet;
class gcNet : public gcBlockObject
{
 public:
  // constructors
  gcNet(const int numLayers)
      : fixedPolygons_(numLayers),
        routePolygons_(numLayers),
        routePolygonBoxes_(numLayers),
        fixedRectangles_(numLayers),
        routeRectangles_(numLayers),
        pins_(numLayers),
        taperedRects_(numLayers),
        nonTaperedRects_(numLayers)
  {
  }
  // setters
  void addPolygon(const odb::Rect& box,
                  frLayerNum layerNum,
                  bool isFixed = false)
  {
    recordShape(
        layerNum, isFixed ? NetShapeOp::kFixed : NetShapeOp::kRoute, box);
    gtl::rectangle_data<frCoord> rect(
        box.xMin(), box.yMin(), box.xMax(), box.yMax());
    using gtl::operators::operator+=;
    if (isFixed) {
      fixedPolygons_[layerNum] += rect;
    } else {
      routePolygons_[layerNum] += rect;
      if (box.dx() > 0 && box.dy() > 0) {
        routePolygonBoxes_[layerNum].push_back(box);
      }
    }
  }
  void addRectangle(const odb::Rect& box,
                    frLayerNum layerNum,
                    bool isFixed = false)
  {
    recordShape(
        layerNum, isFixed ? NetShapeOp::kFixedCut : NetShapeOp::kRouteCut, box);
    gtl::rectangle_data<frCoord> rect(
        box.xMin(), box.yMin(), box.xMax(), box.yMax());
    if (isFixed) {
      fixedRectangles_[layerNum].push_back(rect);
    } else {
      routeRectangles_[layerNum].push_back(rect);
    }
  }
  void addPin(const gtl::polygon_90_with_holes_data<frCoord>& shape,
              frLayerNum layerNum)
  {
    auto pin = std::make_unique<gcPin>(shape, layerNum, this);
    pin->setId(pins_[layerNum].size());
    pins_[layerNum].push_back(std::move(pin));
  }
  void addPin(const gtl::rectangle_data<frCoord>& rect, frLayerNum layerNum)
  {
    gtl::polygon_90_with_holes_data<frCoord> shape;
    std::vector<frCoord> coords
        = {gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)};
    shape.set_compact(coords.begin(), coords.end());
    auto pin = std::make_unique<gcPin>(shape, layerNum, this);
    pin->setId(pins_[layerNum].size());
    pins_[layerNum].push_back(std::move(pin));
  }
  void setOwner(frBlockObject* in) { owner_ = in; }
  void clear()
  {
    drc_shapes_.clearRoute();
    auto size = routePolygons_.size();
    routePolygons_.clear();
    routePolygons_.resize(size);
    routePolygonBoxes_.clear();
    routePolygonBoxes_.resize(size);
    routeRectangles_.clear();
    routeRectangles_.resize(size);
    taperedRects_.clear();
    taperedRects_.resize(size);
    nonTaperedRects_.clear();
    nonTaperedRects_.resize(size);
    specialSpacingRects_.clear();
    for (auto& layerPins : pins_) {
      layerPins.clear();
    }
    geometry_storage_.reset();
  }
  void createGeometryStorage(size_t count, size_t limit)
  {
    requireInvariant(!geometry_storage_, "net geometry storage created twice");
    if (count) {
      geometry_storage_ = std::make_unique<GeometryStorage>(
          std::piecewise_construct,
          std::forward_as_tuple(count, limit),
          std::forward_as_tuple(count, limit));
    }
  }
  std::pair<std::span<gcSegment>, std::span<gcCorner>> addGeometryRing(
      gcPin* pin,
      size_t count)
  {
    if (!geometry_storage_) {
      return pin->addContiguousRing(count);
    }
    auto& [edges, corners] = *geometry_storage_;
    return pin->addGeometryRing(edges.take(count), corners.take(count));
  }
  // getters
  DrcNetShapes& getDrcShapes() { return drc_shapes_; }
  std::map<int, std::vector<gtl::polygon_90_with_holes_data<frCoord>>>&
  getIndexFixedPolygons()
  {
    return index_fixed_polygons_;
  }
  std::map<int, std::vector<gtl::rectangle_data<frCoord>>>&
  getIndexFixedRectangles()
  {
    return index_fixed_rectangles_;
  }
  std::map<int, std::vector<DrcFixedMembership>>& getIndexMemberships()
  {
    return index_memberships_;
  }
  std::map<uint32_t, uint32_t>& getIndexOmittedLayers()
  {
    return index_omitted_layers_;
  }
  const std::vector<gtl::polygon_90_set_data<frCoord>>& getPolygons(
      bool isFixed = false) const
  {
    if (isFixed) {
      return fixedPolygons_;
    }
    return routePolygons_;
  }
  const gtl::polygon_90_set_data<frCoord>& getPolygons(frLayerNum layerNum,
                                                       bool isFixed
                                                       = false) const
  {
    if (isFixed) {
      return fixedPolygons_[layerNum];
    }
    return routePolygons_[layerNum];
  }
  // True when the route polygons on the layer overlap the rect with positive
  // area, the same as a non-empty intersection with getPolygons(layerNum).
  bool hasRouteOverlap(frLayerNum layerNum,
                       const gtl::rectangle_data<frCoord>& rect) const
  {
    if (gtl::xl(rect) >= gtl::xh(rect) || gtl::yl(rect) >= gtl::yh(rect)) {
      return false;
    }
    for (const odb::Rect& box : routePolygonBoxes_[layerNum]) {
      if (box.xMin() < gtl::xh(rect) && gtl::xl(rect) < box.xMax()
          && box.yMin() < gtl::yh(rect) && gtl::yl(rect) < box.yMax()) {
        return true;
      }
    }
    return false;
  }
  const std::vector<std::vector<gtl::rectangle_data<frCoord>>>& getRectangles(
      bool isFixed = false) const
  {
    if (isFixed) {
      return fixedRectangles_;
    }
    return routeRectangles_;
  }
  const std::vector<gtl::rectangle_data<frCoord>>& getRectangles(
      frLayerNum layerNum,
      bool isFixed = false) const
  {
    if (isFixed) {
      return fixedRectangles_[layerNum];
    }
    return routeRectangles_[layerNum];
  }
  const std::vector<std::vector<std::unique_ptr<gcPin>>>& getPins() const
  {
    return pins_;
  }
  const std::vector<std::unique_ptr<gcPin>>& getPins(frLayerNum layerNum) const
  {
    return pins_[layerNum];
  }
  bool hasOwner() const { return owner_; }
  frBlockObject* getOwner() const { return owner_; }
  bool isBlockage() const
  {
    return hasOwner()
           && (owner_->typeId() == frcInstBlockage
               || owner_->typeId() == frcInst
               || owner_->typeId() == frcBlockage);
  }
  frCoord getDesignRuleWidth() const
  {
    if (hasOwner()) {
      switch (owner_->typeId()) {
        case frcInstBlockage:
          return static_cast<frInstBlockage*>(owner_)
              ->getBlockage()
              ->getDesignRuleWidth();
        case frcBlockage:
          return static_cast<frBlockage*>(owner_)->getDesignRuleWidth();
        default:
          return -1;
      }
    } else {
      return -1;
    }
  }
  frCoord getMinSpacing() const
  {
    if (hasOwner()) {
      switch (owner_->typeId()) {
        case frcInstBlockage:
          return static_cast<frInstBlockage*>(owner_)
              ->getBlockage()
              ->getMinSpacing();
        case frcBlockage:
          return static_cast<frBlockage*>(owner_)->getMinSpacing();
        default:
          return -1;
      }
    } else {
      return -1;
    }
  }
  // others
  frBlockObjectEnum typeId() const override { return gccNet; }

  frNet* getFrNet() const
  {
    if (owner_->typeId() == frcNet) {
      return static_cast<frNet*>(owner_);
    }
    return nullptr;
  }
  bool isNondefault() const
  {
    return getFrNet() && getFrNet()->getNondefaultRule();
  }
  void addTaperedRect(const odb::Rect& bx, int zIdx)
  {
    recordShape(zIdx, NetShapeOp::kTaperedPatch, bx);
    taperedRects_[zIdx].push_back(bx);
  }
  const std::vector<odb::Rect>& getTaperedRects(int z) const
  {
    return taperedRects_[z];
  }
  void addNonTaperedRect(const odb::Rect& bx, int zIdx)
  {
    recordShape(zIdx, NetShapeOp::kNonTaperedPatch, bx);
    nonTaperedRects_[zIdx].push_back(bx);
  }
  const std::vector<odb::Rect>& getNonTaperedRects(int z) const
  {
    return nonTaperedRects_[z];
  }
  void addSpecialSpcRect(const odb::Rect& bx,
                         frLayerNum lNum,
                         gcPin* pin,
                         gcNet* net)
  {
    std::unique_ptr<gcRect> sp = std::make_unique<gcRect>();
    sp->setLayerNum(lNum);
    sp->addToNet(net);
    sp->addToPin(pin);
    sp->setRect(bx);
    specialSpacingRects_.push_back(std::move(sp));
  }
  const std::vector<std::unique_ptr<gcRect>>& getSpecialSpcRects() const
  {
    return specialSpacingRects_;
  }
  bool hasPolyCornerAt(frCoord x, frCoord y, frLayerNum ln) const
  {
    for (auto& pin : pins_[ln]) {
      for (auto& corners : pin->getPolygonCorners()) {
        for (auto& corner : corners) {
          if (corner->x() == x && corner->y() == y) {
            return true;
          }
        }
      }
    }
    return false;
  }
  gcCorner* getPolyCornerAt(frCoord x, frCoord y, frLayerNum ln) const
  {
    for (auto& pin : pins_[ln]) {
      for (auto& corners : pin->getPolygonCorners()) {
        for (auto& corner : corners) {
          if (corner->x() == x && corner->y() == y) {
            return corner.get();
          }
        }
      }
    }
    return nullptr;
  }

 private:
  std::vector<gtl::polygon_90_set_data<frCoord>>
      fixedPolygons_;  // only routing layer
  std::vector<gtl::polygon_90_set_data<frCoord>>
      routePolygons_;  // only routing layer
  // The boxes added to routePolygons_, kept for fast overlap tests.
  std::vector<std::vector<odb::Rect>> routePolygonBoxes_;
  std::vector<std::vector<gtl::rectangle_data<frCoord>>>
      fixedRectangles_;  // only cut layer
  std::vector<std::vector<gtl::rectangle_data<frCoord>>>
      routeRectangles_;  // only cut layer
  using GeometryStorage
      = std::pair<GeometrySlab<gcSegment>, GeometrySlab<gcCorner>>;
  // Declared before pins: borrowed views are destroyed before their owner.
  std::unique_ptr<GeometryStorage> geometry_storage_;
  std::vector<std::vector<std::unique_ptr<gcPin>>> pins_;
  frBlockObject* owner_{nullptr};
  std::vector<std::vector<odb::Rect>> taperedRects_;     //(only routing layer)
  std::vector<std::vector<odb::Rect>> nonTaperedRects_;  //(only routing layer)
  // A non-tapered rect within a tapered max rectangle still require nondefault
  // spacing. This list hold these rectangles
  std::vector<std::unique_ptr<gcRect>> specialSpacingRects_;
  // Shapes recorded for the DrcGeometryIndex of a standalone check tile.
  DrcNetShapes drc_shapes_;
  // What the DrcGeometryIndex returned for this net: the fixed polygons and
  // maximal rectangles of the layers with both fixed and routed shapes, the
  // fixed memberships of the pin geometry, and the layers whose geometry
  // stays in the index.
  std::map<int, std::vector<gtl::polygon_90_with_holes_data<frCoord>>>
      index_fixed_polygons_;
  std::map<int, std::vector<gtl::rectangle_data<frCoord>>>
      index_fixed_rectangles_;
  std::map<int, std::vector<DrcFixedMembership>> index_memberships_;
  std::map<uint32_t, uint32_t> index_omitted_layers_;

  void recordShape(int layer, NetShapeOp op, const odb::Rect& box)
  {
    drc_shapes_.add({
        .layer = uint32_t(layer),
        .op = op,
        .xl = box.xMin(),
        .yl = box.yMin(),
        .xh = box.xMax(),
        .yh = box.yMax(),
    });
  }
  void init();
};
}  // namespace drt
