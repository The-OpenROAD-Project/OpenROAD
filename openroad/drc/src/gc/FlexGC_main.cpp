// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "boost/polygon/polygon.hpp"
#include "db/drObj/drFig.h"
#include "db/drObj/drNet.h"
#include "db/drObj/drPin.h"
#include "db/drObj/drShape.h"
#include "db/drObj/drVia.h"
#include "db/gcObj/gcShape.h"
#include "db/obj/frBTerm.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frInstTerm.h"
#include "db/obj/frMarker.h"
#include "db/obj/frShape.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frViaDef.h"
#include "frBaseTypes.h"
#include "frProfileTask.h"
#include "gc/DrcGeometryIndex.h"
#include "gc/DrcTileSession.h"
#include "gc/FlexGC.h"
#include "gc/FlexGC_impl.h"
#include "gc/MetalQueryTask.h"
#include "gc/MetalSpacingFilter.h"
#include "gc/StandaloneLimits.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/isotropy.h"

using odb::dbTechLayerType;

namespace drt {

using MetalPairKind = DrcGeometryIndex::MetalPairKind;
using CutPairKind = DrcGeometryIndex::CutPairKind;

using polygon_t = bg::model::polygon<point_t>;
using mpolygon_t = bg::model::multi_polygon<polygon_t>;

namespace {
bool isConcaveCornerOverlap(gcCorner* corner,
                            frCoord cornerX,
                            frCoord cornerY,
                            frCoord xMin,
                            frCoord yMin,
                            frCoord xMax,
                            frCoord yMax)
{
  const bool withinX = xMin <= cornerX && cornerX <= xMax;
  const bool withinY = yMin <= cornerY && cornerY <= yMax;
  switch (corner->getDir()) {
    case frCornerDirEnum::NE:
      return (cornerX == xMax && withinY) || (cornerY == yMax && withinX);
    case frCornerDirEnum::SE:
      return (cornerX == xMax && withinY) || (cornerY == yMin && withinX);
    case frCornerDirEnum::SW:
      return (cornerX == xMin && withinY) || (cornerY == yMin && withinX);
    case frCornerDirEnum::NW:
      return (cornerX == xMin && withinY) || (cornerY == yMax && withinX);
    default:
      return false;
  }
}
}  // namespace

bool FlexGCWorker::Impl::isCornerOverlap(gcCorner* corner, const odb::Rect& box)
{
  frCoord cornerX = corner->getNextEdge()->low().x();
  frCoord cornerY = corner->getNextEdge()->low().y();
  if (corner->getType() == frCornerTypeEnum::CONCAVE) {
    return isConcaveCornerOverlap(corner,
                                  cornerX,
                                  cornerY,
                                  box.xMin(),
                                  box.yMin(),
                                  box.xMax(),
                                  box.yMax());
  }
  switch (corner->getDir()) {
    case frCornerDirEnum::NE:
      if (cornerX == box.xMax() && cornerY == box.yMax()) {
        return true;
      }
      break;
    case frCornerDirEnum::SE:
      if (cornerX == box.xMax() && cornerY == box.yMin()) {
        return true;
      }
      break;
    case frCornerDirEnum::SW:
      if (cornerX == box.xMin() && cornerY == box.yMin()) {
        return true;
      }
      break;
    case frCornerDirEnum::NW:
      if (cornerX == box.xMin() && cornerY == box.yMax()) {
        return true;
      }
      break;
    default:;
  }
  return false;
}

bool FlexGCWorker::Impl::isCornerOverlap(
    gcCorner* corner,
    const gtl::rectangle_data<frCoord>& rect)
{
  frCoord cornerX = corner->getNextEdge()->low().x();
  frCoord cornerY = corner->getNextEdge()->low().y();
  if (corner->getType() == frCornerTypeEnum::CONCAVE) {
    return isConcaveCornerOverlap(corner,
                                  cornerX,
                                  cornerY,
                                  gtl::xl(rect),
                                  gtl::yl(rect),
                                  gtl::xh(rect),
                                  gtl::yh(rect));
  }
  switch (corner->getDir()) {
    case frCornerDirEnum::NE:
      if (cornerX == gtl::xh(rect) && cornerY == gtl::yh(rect)) {
        return true;
      }
      break;
    case frCornerDirEnum::SE:
      if (cornerX == gtl::xh(rect) && cornerY == gtl::yl(rect)) {
        return true;
      }
      break;
    case frCornerDirEnum::SW:
      if (cornerX == gtl::xl(rect) && cornerY == gtl::yl(rect)) {
        return true;
      }
      break;
    case frCornerDirEnum::NW:
      if (cornerX == gtl::xl(rect) && cornerY == gtl::yh(rect)) {
        return true;
      }
      break;
    default:;
  }
  return false;
}

void FlexGCWorker::Impl::myBloat(const gtl::rectangle_data<frCoord>& rect,
                                 frCoord val,
                                 box_t& box)
{
  bg::set<bg::min_corner, 0>(box, gtl::xl(rect) - val);
  bg::set<bg::min_corner, 1>(box, gtl::yl(rect) - val);
  bg::set<bg::max_corner, 0>(box, gtl::xh(rect) + val);
  bg::set<bg::max_corner, 1>(box, gtl::yh(rect) + val);
}

bool FlexGCWorker::Impl::hasRoute(gcRect* rect,
                                  gtl::rectangle_data<frCoord> markerRect)
{
  // marker enlarged by width
  auto width = rect->width();
  gtl::bloat(markerRect, width);
  // widthrect
  gtl::polygon_90_set_data<frCoord> tmpPoly;
  using boost::polygon::operators::operator+=;
  using boost::polygon::operators::operator&=;
  tmpPoly += markerRect;
  tmpPoly &= *rect;  // tmpPoly now is widthrect
  auto targetArea = gtl::area(tmpPoly);
  // get fixed shapes
  tmpPoly &= rect->getNet()->getPolygons(rect->getLayerNum(), true);
  return gtl::area(tmpPoly) < targetArea;
}

frCoord FlexGCWorker::Impl::checkMetalSpacing_getMaxSpcVal(frLayerNum layerNum,
                                                           bool checkNDRs)
{
  frCoord maxSpcVal = 0;
  auto currLayer = getTech()->getLayer(layerNum);
  if (currLayer->hasMinSpacing()) {
    auto con = currLayer->getMinSpacing();
    switch (con->typeId()) {
      case frConstraintTypeEnum::frcSpacingConstraint:
        maxSpcVal = static_cast<frSpacingConstraint*>(con)->getMinSpacing();
        break;
      case frConstraintTypeEnum::frcSpacingTablePrlConstraint:
        maxSpcVal = static_cast<frSpacingTablePrlConstraint*>(con)->findMax();
        break;
      case frConstraintTypeEnum::frcSpacingTableTwConstraint:
        maxSpcVal = static_cast<frSpacingTableTwConstraint*>(con)->findMax();
        break;
      default:
        logger_->warn(DRT, 41, "Unsupported metSpc rule.");
    }
    if (checkNDRs) {
      return std::max(maxSpcVal,
                      getTech()->getMaxNondefaultSpacing(layerNum / 2 - 1));
    }
  }
  return maxSpcVal;
}

void FlexGCWorker::Impl::checkMetalCornerSpacing_getMaxSpcVal(
    frLayerNum layerNum,
    frCoord& maxSpcValX,
    frCoord& maxSpcValY)
{
  maxSpcValX = 0;
  maxSpcValY = 0;
  auto currLayer = getTech()->getLayer(layerNum);
  auto& lef58CornerSpacingCons = currLayer->getLef58CornerSpacingConstraints();
  if (!lef58CornerSpacingCons.empty()) {
    for (auto& con : lef58CornerSpacingCons) {
      maxSpcValX = std::max(maxSpcValX, con->findMax(true));
      maxSpcValY = std::max(maxSpcValY, con->findMax(false));
    }
  }
}

bool FlexGCWorker::Impl::isOppositeDir(gcCorner* corner, gcSegment* seg)
{
  auto cornerDir = corner->getDir();
  auto segDir = seg->getDir();
  return (cornerDir == frCornerDirEnum::NE
          && (segDir == frDirEnum::S || segDir == frDirEnum::E))
         || (cornerDir == frCornerDirEnum::SE
             && (segDir == frDirEnum::S || segDir == frDirEnum::W))
         || (cornerDir == frCornerDirEnum::SW
             && (segDir == frDirEnum::N || segDir == frDirEnum::W))
         || (cornerDir == frCornerDirEnum::NW
             && (segDir == frDirEnum::N || segDir == frDirEnum::E));
}

box_t FlexGCWorker::Impl::checkMetalCornerSpacing_getQueryBox(
    gcCorner* corner,
    const frCoord maxSpcValX,
    const frCoord maxSpcValY)
{
  box_t queryBox;
  frCoord baseX = corner->x();
  frCoord baseY = corner->y();
  frCoord llx = baseX;
  frCoord lly = baseY;
  frCoord urx = baseX;
  frCoord ury = baseY;
  switch (corner->getDir()) {
    case frCornerDirEnum::NE:
      urx += maxSpcValX;
      ury += maxSpcValY;
      break;
    case frCornerDirEnum::SE:
      urx += maxSpcValX;
      lly -= maxSpcValY;
      break;
    case frCornerDirEnum::SW:
      llx -= maxSpcValX;
      lly -= maxSpcValY;
      break;
    case frCornerDirEnum::NW:
      llx -= maxSpcValX;
      ury += maxSpcValY;
      break;
    default:
      logger_->error(DRT, 42, "Unknown corner direction.");
  }

  bg::set<bg::min_corner, 0>(queryBox, llx);
  bg::set<bg::min_corner, 1>(queryBox, lly);
  bg::set<bg::max_corner, 0>(queryBox, urx);
  bg::set<bg::max_corner, 1>(queryBox, ury);

  return queryBox;
}

bool isPG(frBlockObject* obj)
{
  switch (obj->typeId()) {
    case frcNet: {
      auto type = static_cast<frNet*>(obj)->getType();
      return type.isSupply();
    }
    case frcInstTerm: {
      auto type = static_cast<frInstTerm*>(obj)->getTerm()->getType();
      return type.isSupply();
    }
    case frcBTerm: {
      auto type = static_cast<frTerm*>(obj)->getType();
      return type.isSupply();
    }
    default:
      return false;
  }
}

frCoord FlexGCWorker::Impl::checkMetalSpacing_prl_getReqSpcVal(gcRect* rect1,
                                                               gcRect* rect2,
                                                               frCoord prl,
                                                               bool& isSpcRange)
{
  isSpcRange = false;
  auto layerNum = rect1->getLayerNum();
  frCoord reqSpcVal = 0;
  auto currLayer = getTech()->getLayer(layerNum);
  bool isObs = false;
  auto width1 = rect1->width();
  auto width2 = rect2->width();
  // override width and spacing
  if (rect1->getNet()->isBlockage()) {
    isObs = true;
    if (router_cfg_->USEMINSPACING_OBS) {
      width1 = currLayer->getWidth();
    }
    if (rect1->getNet()->getDesignRuleWidth() != -1) {
      width1 = rect1->getNet()->getDesignRuleWidth();
    }
    if (rect1->getNet()->getMinSpacing() != -1) {
      return rect1->getNet()->getMinSpacing();
    }
  }
  if (rect2->getNet()->isBlockage()) {
    isObs = true;
    if (router_cfg_->USEMINSPACING_OBS) {
      width2 = currLayer->getWidth();
    }
    if (rect2->getNet()->getDesignRuleWidth() != -1) {
      width2 = rect2->getNet()->getDesignRuleWidth();
    }
    if (rect2->getNet()->getMinSpacing() != -1) {
      return rect2->getNet()->getMinSpacing();
    }
  }
  // check if width is a result of route shape
  // if the width a shape is smaller if only using fixed shape, then it's route
  // shape -- wrong...
  frCoord minSpcVal = 0;
  if (currLayer->hasMinSpacing()) {
    auto con = currLayer->getMinSpacing();
    switch (con->typeId()) {
      case frConstraintTypeEnum::frcSpacingTablePrlConstraint:
        reqSpcVal = static_cast<frSpacingTablePrlConstraint*>(con)->find(
            std::max(width1, width2), prl);
        minSpcVal = static_cast<frSpacingTablePrlConstraint*>(con)->findMin();
        break;
      case frConstraintTypeEnum::frcSpacingTableTwConstraint:
        reqSpcVal = static_cast<frSpacingTableTwConstraint*>(con)->find(
            width1, width2, prl);
        minSpcVal = static_cast<frSpacingTableTwConstraint*>(con)->findMin();
        break;
      default:
        logger_->warn(DRT, 43, "Unsupported metSpc rule.");
    }
    if (con->typeId() == frConstraintTypeEnum::frcSpacingTablePrlConstraint
        || con->typeId() == frConstraintTypeEnum::frcSpacingTableTwConstraint) {
      // same-net override
      if (!isObs && rect1->getNet() == rect2->getNet()) {
        if (currLayer->hasSpacingSamenet()) {
          auto conSamenet = currLayer->getSpacingSamenet();
          if (!conSamenet->hasPGonly()) {
            reqSpcVal = std::max(conSamenet->getMinSpacing(), minSpcVal);
          } else if (isPG(rect1->getNet()->getOwner())) {
            reqSpcVal = std::max(conSamenet->getMinSpacing(), minSpcVal);
          }
        }
      }
    }
  }
  if (currLayer->hasSpacingRangeConstraints()
      && rect2->getNet() != rect1->getNet()) {
    for (const auto& con : currLayer->getSpacingRangeConstraints()) {
      if (con->inRange(width1) || con->inRange(width2)) {
        if (con->getMinSpacing() > reqSpcVal) {
          isSpcRange = true;
          reqSpcVal = con->getMinSpacing();
        }
      }
    }
  }
  return reqSpcVal;
}

// type: 0 -- check H edge only
// type: 1 -- check V edge only
// type: 2 -- check both
bool FlexGCWorker::Impl::checkMetalSpacing_prl_hasPolyEdge(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    int type,
    frCoord prl)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  auto& workerRegionQuery = getWorkerRegionQuery();
  // Reuse a per-thread scratch buffer; queryPolygonEdge appends via
  // back_inserter so clear() first. This is a leaf check (its only callee that
  // matters is the region query; it does not recurse into another
  // hasPolyEdge), so a single reused worker buffer is safe and bit-identical
  // (deterministic rtree order, buffer fully overwritten each call).
  auto& result = prl_has_poly_edge_result_;
  result.clear();
  box_t queryBox(point_t(gtl::xl(markerRect), gtl::yl(markerRect)),
                 point_t(gtl::xh(markerRect), gtl::yh(markerRect)));
  workerRegionQuery.queryPolygonEdge(queryBox, layerNum, result);
  // whether markerRect edge has true poly edge of either net1 or net2
  bool flagL = false;
  bool flagR = false;
  bool flagB = false;
  bool flagT = false;
  // type == 2 allows zero overlapping
  if (prl <= 0) {
    for (auto& [seg, objPtr] : result) {
      if ((objPtr->getNet() != net1 && objPtr->getNet() != net2)) {
        continue;
      }
      if (objPtr->getDir() == frDirEnum::W
          && objPtr->low().y() == gtl::yl(markerRect)) {
        flagB = true;
      } else if (objPtr->getDir() == frDirEnum::E
                 && objPtr->low().y() == gtl::yh(markerRect)) {
        flagT = true;
      } else if (objPtr->getDir() == frDirEnum::N
                 && objPtr->low().x() == gtl::xl(markerRect)) {
        flagL = true;
      } else if (objPtr->getDir() == frDirEnum::S
                 && objPtr->low().x() == gtl::xh(markerRect)) {
        flagR = true;
      }
    }
    // type == 0 / 1 requires non-zero overlapping poly edge
  } else {
    for (auto& [seg, objPtr] : result) {
      if ((objPtr->getNet() != net1 && objPtr->getNet() != net2)) {
        continue;
      }
      // allow fake edge if inside markerRect has same dir edge
      if (objPtr->getDir() == frDirEnum::W
          && (objPtr->low().y() >= gtl::yl(markerRect)
              && objPtr->low().y() < gtl::yh(markerRect))
          && objPtr->low().x() > gtl::xl(markerRect)
          && objPtr->high().x() < gtl::xh(markerRect)) {
        flagB = true;
      } else if (objPtr->getDir() == frDirEnum::E
                 && (objPtr->low().y() > gtl::yl(markerRect)
                     && objPtr->low().y() <= gtl::yh(markerRect))
                 && objPtr->high().x() > gtl::xl(markerRect)
                 && objPtr->low().x() < gtl::xh(markerRect)) {
        flagT = true;
      } else if (objPtr->getDir() == frDirEnum::N
                 && (objPtr->low().x() >= gtl::xl(markerRect)
                     && objPtr->low().x() < gtl::xh(markerRect))
                 && objPtr->high().y() > gtl::yl(markerRect)
                 && objPtr->low().y() < gtl::yh(markerRect)) {
        flagL = true;
      } else if (objPtr->getDir() == frDirEnum::S
                 && (objPtr->low().x() > gtl::xl(markerRect)
                     && objPtr->low().x() <= gtl::xh(markerRect))
                 && objPtr->low().y() > gtl::yl(markerRect)
                 && objPtr->high().y() < gtl::yh(markerRect)) {
        flagR = true;
      }
    }
  }
  if ((type == 0 || type == 2) && (flagB && flagT)) {
    return true;
  }
  if ((type == 1 || type == 2) && (flagL && flagR)) {
    return true;
  }
  return false;
}
std::string rectToString(gcRect& r)
{
  std::string s = std::to_string(gtl::xl(r)) + " " + std::to_string(gtl::yl(r))
                  + " " + std::to_string(gtl::xh(r)) + " "
                  + std::to_string(gtl::yh(r)) + " tapered ? "
                  + std::to_string(r.isTapered());
  return s;
}
void FlexGCWorker::Impl::checkMetalSpacing_prl(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    frCoord prl,
    frCoord distX,
    frCoord distY,
    bool checkNDRs,
    bool checkPolyEdge)
{
  // no violation if fixed shapes
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  bool isSpcRange = false;
  auto reqSpcVal
      = checkMetalSpacing_prl_getReqSpcVal(rect1, rect2, prl, isSpcRange);
  if (checkNDRs) {
    frCoord ndrSpc1 = 0, ndrSpc2 = 0;
    if (!rect1->isFixed() && net1->isNondefault() && !rect1->isTapered()) {
      ndrSpc1
          = net1->getFrNet()->getNondefaultRule()->getSpacing(layerNum / 2 - 1);
    }
    if (!rect2->isFixed() && net2->isNondefault() && !rect2->isTapered()) {
      ndrSpc2
          = net2->getFrNet()->getNondefaultRule()->getSpacing(layerNum / 2 - 1);
    }
    reqSpcVal = std::max({reqSpcVal, ndrSpc1, ndrSpc2});
  }

  // no violation if spacing satisfied
  if (distX * distX + distY * distY >= reqSpcVal * reqSpcVal) {
    return;
  }
  // no violation if no two true polygon edges (prl > 0 requires non-zero true
  // poly edge; prl <= 0 allows zero true poly edge)
  int type = 0;
  if (prl <= 0) {
    type = 2;
  } else {
    if (distX == 0) {
      type = 0;
    } else if (distY == 0) {
      type = 1;
    }
  }
  if (checkPolyEdge) {
    if (!checkMetalSpacing_prl_hasPolyEdge(
            rect1, rect2, markerRect, type, prl)) {
      return;
    }
    // no violation if bloat width cannot find non-fixed route shapes
    if (!hasRoute(rect1, markerRect) && !hasRoute(rect2, markerRect)) {
      return;
    }
  } else {
    using boost::polygon::operators::operator+=;
    using boost::polygon::operators::operator-=;
    auto& netPoly = net1->getPolygons(
        layerNum, false);  // consider net1 since spc rect is always rect1
    gtl::polygon_90_set_data<frCoord> markerPoly;
    gtl::rectangle_data<frCoord> mRect(markerRect);
    // special treatment for  0 width marker since we cant create a polygon with
    // it
    if (gtl::xh(markerRect) - gtl::xl(markerRect) == 0
        || gtl::yh(markerRect) - gtl::yl(markerRect) == 0) {
      bool isX = gtl::xh(markerRect) - gtl::xl(markerRect) == 0;
      // bloat marker to be able to create a valid polygon
      if (isX) {
        gtl::xh(mRect, gtl::xh(mRect) + 1);
        gtl::xl(mRect, gtl::xl(mRect) - 1);
      } else {
        gtl::yh(mRect, gtl::yh(mRect) + 1);
        gtl::yl(mRect, gtl::yl(mRect) - 1);
      }
      markerPoly += mRect;
      markerPoly -= netPoly;
      if (markerPoly.empty()) {
        return;
      }
      // check if the edge related to the 0 width is within the net shape (this
      // is an indirect check)
      std::vector<gtl::rectangle_data<frCoord>> rects;
      markerPoly.get_rectangles(rects);
      if (rects.size() == 1) {
        if (isX) {
          if (gtl::xl(rects[0]) == gtl::xl(markerRect)
              || gtl::xh(rects[0]) == gtl::xl(markerRect)) {
            return;
          }
        } else {
          if (gtl::yl(rects[0]) == gtl::yl(markerRect)
              || gtl::yh(rects[0]) == gtl::yl(markerRect)) {
            return;
          }
        }
      }
    } else {
      markerPoly += mRect;
      markerPoly -= netPoly;
      if (markerPoly.empty()) {
        return;
      }
    }
  }
  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  if (isSpcRange) {
    marker->setConstraint(
        getTech()->getLayer(layerNum)->getSpacingRangeConstraints().at(0));
  } else {
    marker->setConstraint(getTech()->getLayer(layerNum)->getMinSpacing());
  }
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));
  addMarker(std::move(marker));
}

inline polygon_t rect2polygon(const gtl::rectangle_data<frCoord>& rect)
{
  polygon_t poly;
  bg::append(poly.outer(), point_t(gtl::xl(rect), gtl::yl(rect)));
  bg::append(poly.outer(), point_t(gtl::xl(rect), gtl::yh(rect)));
  bg::append(poly.outer(), point_t(gtl::xh(rect), gtl::yh(rect)));
  bg::append(poly.outer(), point_t(gtl::xh(rect), gtl::yl(rect)));
  bg::append(poly.outer(), point_t(gtl::xl(rect), gtl::yl(rect)));
  return poly;
}

inline gtl::polygon_90_set_data<frCoord> bg2gtl(const polygon_t& p)
{
  gtl::polygon_90_set_data<frCoord> set;
  gtl::polygon_90_data<frCoord> poly;
  std::vector<gtl::point_data<frCoord>> points;
  for (const auto& pt : p.outer()) {
    points.emplace_back(pt.x(), pt.y());
  }
  poly.set(points.begin(), points.end());
  using boost::polygon::operators::operator+=;
  set += poly;
  return set;
}
void FlexGCWorker::Impl::checkMetalSpacing_short_obs(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    const bool rects_abut)
{
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }
  bool isRect1Obs = rect1->getNet()->isBlockage();
  bool isRect2Obs = rect2->getNet()->isBlockage();
  if (isRect1Obs && isRect2Obs) {
    return;
  }
  if (rects_abut) {
    bool isSpcRange = false;
    auto reqSpcVal
        = checkMetalSpacing_prl_getReqSpcVal(rect1, rect2, 0, isSpcRange);
    if (reqSpcVal == 0) {
      return;
    }
  }
  // always make obs to be rect2
  if (isRect1Obs) {
    std::swap(rect1, rect2);
  }
  // now rect is not obs, rect2 is obs
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  // check if markerRect is covered by fixed shapes of net1
  mpolygon_t pins;
  auto& polys1 = net1->getPolygons(layerNum, true);
  std::vector<gtl::rectangle_data<frCoord>> rects;
  gtl::get_max_rectangles(rects, polys1);
  for (auto& rect : rects) {
    if (gtl::contains(rect, markerRect)) {
      return;
    }
    if (gtl::intersects(rect, markerRect)) {
      pins.push_back(rect2polygon(rect));
    }
  }
  polygon_t markerPoly = rect2polygon(markerRect);
  std::vector<polygon_t> result;
  if (pins.empty()) {
    result.push_back(std::move(markerPoly));
  } else {
    bg::difference(markerPoly, pins, result);
  }
  for (const auto& poly : result) {
    std::list<gtl::rectangle_data<frCoord>> res;
    gtl::get_max_rectangles(res, bg2gtl(poly));
    for (const auto& rect : res) {
      gcRect rect3 = *rect2;
      rect3.setRect(rect);
      gtl::rectangle_data<frCoord> newMarkerRect(markerRect);
      gtl::intersect(newMarkerRect, rect3);
      checkMetalSpacing_short(rect1, &rect3, newMarkerRect);
    }
  }
}

bool FlexGCWorker::Impl::checkMetalSpacing_short_skipFixed(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  gtl::rectangle_data<frCoord> bloatMarkerRect(markerRect);
  if (gtl::delta(markerRect, gtl::HORIZONTAL) == 0) {
    gtl::bloat(bloatMarkerRect, gtl::HORIZONTAL, 1);
  }
  if (gtl::delta(markerRect, gtl::VERTICAL) == 0) {
    gtl::bloat(bloatMarkerRect, gtl::VERTICAL, 1);
  }
  using boost::polygon::operators::operator&;
  auto& polys1 = net1->getPolygons(layerNum, false);
  auto intersection_polys1 = polys1 & bloatMarkerRect;
  auto& polys2 = net2->getPolygons(layerNum, false);
  auto intersection_polys2 = polys2 & bloatMarkerRect;
  return gtl::empty(intersection_polys1) && gtl::empty(intersection_polys2);
}

bool FlexGCWorker::Impl::checkMetalSpacing_short_skipSameNet(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  if (net1 == net2) {
    // skip if good
    int64_t minWidth = getTech()->getLayer(layerNum)->getMinWidth();
    auto xLen = gtl::delta(markerRect, gtl::HORIZONTAL);
    auto yLen = gtl::delta(markerRect, gtl::VERTICAL);
    if (xLen * xLen + yLen * yLen >= minWidth * minWidth) {
      return true;
    }
    // skip if rect < minwidth
    if ((gtl::delta(*rect1, gtl::HORIZONTAL) < minWidth
         || gtl::delta(*rect1, gtl::VERTICAL) < minWidth)
        || (gtl::delta(*rect2, gtl::HORIZONTAL) < minWidth
            || gtl::delta(*rect2, gtl::VERTICAL) < minWidth)) {
      return true;
    }
    // query third object that can bridge rect1 and rect2 in bloated marker area
    gtl::point_data<frCoord> centerPt;
    gtl::center(centerPt, markerRect);
    gtl::rectangle_data<frCoord> bloatMarkerRect(
        centerPt.x(), centerPt.y(), centerPt.x(), centerPt.y());
    box_t queryBox;
    myBloat(bloatMarkerRect, minWidth, queryBox);

    auto& workerRegionQuery = getWorkerRegionQuery();
    // Per-thread scratch reuse (cleared each call; appended via back_inserter;
    // not recursive; a distinct buffer from the other query buffers so no
    // aliasing). Bit-identical: deterministic rtree order, fully overwritten.
    auto& result = skip_same_net_result_;
    result.clear();
    workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
    // std::cout <<"3rd obj" <<std::endl;
    for (auto& [objBox, objPtr] : result) {
      if (objPtr == rect1 || objPtr == rect2) {
        continue;
      }
      if (objPtr->getNet() != net1) {
        continue;
      }
      if (!gtl::contains(*objPtr, markerRect)) {
        continue;
      }
      if (gtl::delta(*objPtr, gtl::HORIZONTAL) < minWidth
          || gtl::delta(*objPtr, gtl::VERTICAL) < minWidth) {
        continue;
      }
      // only check same net third object
      gtl::rectangle_data<frCoord> tmpRect1(*rect1);
      gtl::rectangle_data<frCoord> tmpRect2(*rect2);
      if (gtl::intersect(tmpRect1, *objPtr)
          && gtl::intersect(tmpRect2, *objPtr)) {
        auto xLen1 = gtl::delta(tmpRect1, gtl::HORIZONTAL);
        auto yLen1 = gtl::delta(tmpRect1, gtl::VERTICAL);
        auto xLen2 = gtl::delta(tmpRect2, gtl::HORIZONTAL);
        auto yLen2 = gtl::delta(tmpRect2, gtl::VERTICAL);
        if (xLen1 * xLen1 + yLen1 * yLen1 >= minWidth * minWidth
            && xLen2 * xLen2 + yLen2 * yLen2 >= minWidth * minWidth) {
          return true;
        }
      }
    }
  }
  return false;
}

void FlexGCWorker::Impl::checkMetalSpacing_short(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }

  // skip if marker area does not have route shape, must exclude touching
  if (checkMetalSpacing_short_skipFixed(rect1, rect2, markerRect)) {
    return;
  }
  // skip same-net sufficient metal
  if (checkMetalSpacing_short_skipSameNet(rect1, rect2, markerRect)) {
    return;
  }

  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  if (net1 == net2) {
    marker->setConstraint(
        getTech()->getLayer(layerNum)->getNonSufficientMetalConstraint());
  } else {
    marker->setConstraint(getTech()->getLayer(layerNum)->getShortConstraint());
  }
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkMetalSpacing_main(gcRect* rect1,
                                                gcRect* rect2,
                                                bool checkNDRs,
                                                bool isSpcRect)
{
  // NSMetal does not need self-intersection
  // Minimum width rule handled outside this function
  if (rect1 == rect2) {
    return;
  }
  gtl::rectangle_data<frCoord> markerRect(*rect1);
  auto distX = gtl::euclidean_distance(markerRect, *rect2, gtl::HORIZONTAL);
  auto distY = gtl::euclidean_distance(markerRect, *rect2, gtl::VERTICAL);

  gtl::generalized_intersect(markerRect, *rect2);
  auto prlX = gtl::delta(markerRect, gtl::HORIZONTAL);
  auto prlY = gtl::delta(markerRect, gtl::VERTICAL);

  if (distX) {
    prlX = -prlX;
  }
  if (distY) {
    prlY = -prlY;
  }

  // short, nsmetal
  if (distX == 0 && distY == 0) {
    // Zero width markers are not well handled by boost polygon as they
    // tend to disappear in boolean operations.  Give them a bit of extent
    // to avoid this.
    const bool rects_abut = (prlX == 0 || prlY == 0);
    if (prlX == 0) {
      gtl::bloat(markerRect, gtl::HORIZONTAL, 1);
    }
    if (prlY == 0) {
      gtl::bloat(markerRect, gtl::VERTICAL, 1);
    }
    if (rect1->getNet()->isBlockage() || rect2->getNet()->isBlockage()) {
      checkMetalSpacing_short_obs(rect1, rect2, markerRect, rects_abut);
    } else {
      checkMetalSpacing_short(rect1, rect2, markerRect);
    }
    // prl
  } else {
    checkMetalSpacing_prl(rect1,
                          rect2,
                          markerRect,
                          std::max(prlX, prlY),
                          distX,
                          distY,
                          checkNDRs,
                          !isSpcRect);
  }
}

void FlexGCWorker::Impl::checkMetalSpacing_main(gcRect* rect,
                                                bool checkNDRs,
                                                bool isSpcRect)
{
  auto layerNum = rect->getLayerNum();
  const box_t queryBox = metalSpacingBox(rect, checkNDRs);

  auto& workerRegionQuery = getWorkerRegionQuery();
  // Reuse per-thread scratch buffers for the region-query results instead of
  // allocating fresh vectors on every max-rectangle check. This 1-rect
  // overload is only called sequentially from checkMetalSpacing() (never
  // recursively / re-entrantly: the calls in consumeMetalSpacing use the
  // 2-rect overload which does not query), so a single reused buffer per
  // result type is safe. queryMaxRectangle/querySpcRectangle append via
  // back_inserter, so we clear() first; the buffer is then fully overwritten,
  // and the rtree query order is deterministic -> bit-identical. One GC worker
  // per worker keeps the reuse correct.
  auto& result = metal_spacing_result_;
  result.clear();
  workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  // Short, metSpc, NSMetal: the special-spacing rectangles first when
  // checkNDRs, then the max rectangles.
  consumeMetalSpacing(rect, checkNDRs, isSpcRect, queryBox, result);
}

const MetalSpacingFilter::Rule& FlexGCWorker::Impl::packMetalRule(
    frLayerNum layer)
{
  auto& rule = metal_rules_.at(layer);
  if (rule.initialized) {
    return rule;
  }
  rule.initialized = true;
  // The index metal rule has no OBS spacing field. Leave the whole layer to
  // FlexGC's unfiltered check when such an owner is present.
  for (const auto& net : getNets()) {
    if (net->getMinSpacing() != -1) {
      return rule;
    }
  }
  static_cast<MetalSpacingFilter::Table&>(rule)
      = DrcTileSession::prlTable(getTech()->getLayer(layer));
  // A table the filter cannot represent leaves the layer to FlexGC's
  // unfiltered check.
  rule.supported = rule.valid();
  return rule;
}

const MetalSpacingFilter::Rect& FlexGCWorker::Impl::packMetalRect(uint32_t id)
{
  const auto& handles = drc_session_->rectangle_handles;
  if (metal_rects_.size() != handles.size()) {
    metal_rects_.resize(handles.size());
    metal_rect_ready_.resize(handles.size());
  }
  if (metal_rect_ready_[id]) {
    return metal_rects_[id];
  }
  gcRect* rect = handles[id];
  auto* net = rect->getNet();
  auto* layer = getTech()->getLayer(rect->getLayerNum());
  auto width = rect->width();
  uint32_t flags = rect->isFixed() ? MetalSpacingFilter::kFixed : 0;
  if (net->isBlockage()) {
    flags |= MetalSpacingFilter::kBlockage;
    if (router_cfg_->USEMINSPACING_OBS) {
      width = layer->getWidth();
    }
    if (net->getDesignRuleWidth() != -1) {
      width = net->getDesignRuleWidth();
    }
  } else if (net->getOwner() && isPG(net->getOwner())) {
    flags |= MetalSpacingFilter::kPowerGround;
  }
  frCoord ndr_spacing = 0;
  if (!rect->isFixed() && net->isNondefault() && !rect->isTapered()) {
    ndr_spacing = net->getFrNet()->getNondefaultRule()->getSpacing(
        rect->getLayerNum() / 2 - 1);
  }
  metal_rects_[id] = {
      .xl = gtl::xl(*rect),
      .yl = gtl::yl(*rect),
      .xh = gtl::xh(*rect),
      .yh = gtl::yh(*rect),
      .width = width,
      .ndr_spacing = ndr_spacing,
      .net = static_cast<uint32_t>(net->getId()),
      .flags = flags,
  };
  metal_rect_ready_[id] = true;
  return metal_rects_[id];
}

box_t FlexGCWorker::Impl::metalSpacingBox(gcRect* rect, bool checkNDRs)
{
  auto layerNum = rect->getLayerNum();
  auto maxSpcVal = checkMetalSpacing_getMaxSpcVal(layerNum, checkNDRs);
  for (const auto& con :
       getTech()->getLayer(layerNum)->getSpacingRangeConstraints()) {
    if (con->inRange(rect->width())) {
      maxSpcVal = std::max(maxSpcVal, con->getMinSpacing());
    }
  }

  box_t queryBox;
  myBloat(*rect, maxSpcVal, queryBox);

  return queryBox;
}

void FlexGCWorker::Impl::consumeMetalSpacing(
    gcRect* rect,
    bool checkNDRs,
    bool special,
    const box_t& box,
    std::vector<rq_box_value_t<gcRect*>>& result)
{
  auto layerNum = rect->getLayerNum();
  auto& workerRegionQuery = getWorkerRegionQuery();
  // The caller already supplied rectangle hits. Reuse the separate worker-local
  // NDR scratch buffer; the two-rectangle checker does not recursively query.
  if (checkNDRs) {
    auto& resultS = metal_spacing_result_shapes_;
    resultS.clear();
    workerRegionQuery.querySpcRectangle(box, layerNum, resultS);
    for (auto& [objBox, ptr] : resultS) {
      checkMetalSpacing_main(rect, &ptr, checkNDRs, special);
    }
  }
  // Short, metSpc, NSMetal here
  for (auto& [objBox, ptr] : result) {
    checkMetalSpacing_main(rect, ptr, checkNDRs, special);
  }
}

// The rule a pair the index found violates.
static frConstraint* metalPairConstraint(frLayer* layer, MetalPairKind kind)
{
  switch (kind) {
    case MetalPairKind::kShort:
      return layer->getShortConstraint();
    case MetalPairKind::kInsufficientMetal:
      return layer->getNonSufficientMetalConstraint();
    default:
      return layer->getMinSpacing();
  }
}

static frConstraint* cutPairConstraint(frLayer* layer,
                                       CutPairKind kind,
                                       frConstraint* rule)
{
  if (kind == CutPairKind::kShort) {
    return layer->getShortConstraint();
  }
  return rule;
}

void FlexGCWorker::Impl::prepareIndexMetalLayer(
    frLayerNum layer,
    const MetalSpacingFilter::Rule& rule)
{
  using MetalAttributes = DrcGeometryIndex::MetalAttributes;
  using MetalRule = DrcGeometryIndex::MetalRule;
  auto& session = *drc_session_;
  if (!session.metal_ready.at(layer)) {
    MetalRule metal_rule = rule;
    std::vector<std::pair<uint32_t, MetalAttributes>> attributes;
    const auto& ids = session.layer_rectangle_ids.at(layer);
    attributes.reserve(ids.size());
    for (auto id : ids) {
      const auto& a = packMetalRect(id);
      attributes.push_back(
          {id,
           {.width = a.width, .ndr_spacing = a.ndr_spacing, .flags = a.flags}});
    }
    session.geometry_index.setMetalAttributes(
        static_cast<uint32_t>(layer), std::move(metal_rule), attributes);
    session.metal_ready[layer] = true;
  }
}

bool FlexGCWorker::Impl::indexMetalBatch(
    const std::vector<MetalQueryTask>& tasks,
    bool ndr,
    std::vector<std::vector<DrcGeometryIndex::MetalEvent>>& events)
{
  using MetalTask = DrcGeometryIndex::MetalTask;
  if (!getWorkerRegionQuery().indexQueriesActive()) {
    return false;
  }
  auto first = std::ranges::find_if(
      tasks, [](const auto& t) { return t.rect && !t.special; });
  if (first == tasks.end()) {
    return false;
  }
  const auto layer = first->rect->getLayerNum();
  const auto& rule = packMetalRule(layer);
  if (!rule.supported) {
    return false;
  }
  auto& session = *drc_session_;
  prepareIndexMetalLayer(layer, rule);
  std::vector<MetalTask> batch;
  std::vector<size_t> positions;
  for (size_t i = 0; i < tasks.size(); ++i) {
    const auto& t = tasks[i];
    if (t.rect && !t.special) {
      batch.push_back({
          .id = session.rectangle_ids.at(t.rect),
          .xl = static_cast<int32_t>(bg::get<0, 0>(t.box)),
          .yl = static_cast<int32_t>(bg::get<0, 1>(t.box)),
          .xh = static_cast<int32_t>(bg::get<1, 0>(t.box)),
          .yh = static_cast<int32_t>(bg::get<1, 1>(t.box)),
      });
      positions.push_back(i);
    }
  }
  auto result = session.geometry_index.metalBatch(
      static_cast<uint32_t>(layer), ndr, batch);
  for (size_t k = 0; k < positions.size(); ++k) {
    events[positions[k]] = std::move(result.events[k]);
  }
  return true;
}

FlexGCWorker::Impl::IndexMarkerSide FlexGCWorker::Impl::indexMarkerSide(
    gcRect* rect)
{
  return {
      .owner = rect->getNet()->getOwner(),
      .box = odb::Rect(
          gtl::xl(*rect), gtl::yl(*rect), gtl::xh(*rect), gtl::yh(*rect)),
      .fixed = rect->isFixed(),
  };
}

void FlexGCWorker::Impl::addIndexMarker(const odb::Rect& bbox,
                                        frLayerNum layer,
                                        frConstraint* con,
                                        const IndexMarkerSide& victim,
                                        const IndexMarkerSide& aggressor)
{
  auto marker = std::make_unique<frMarker>();
  marker->setBBox(bbox);
  marker->setLayerNum(layer);
  marker->setConstraint(con);
  marker->addSrc(victim.owner);
  marker->addVictim(victim.owner,
                    std::make_tuple(layer, victim.box, victim.fixed));
  marker->addSrc(aggressor.owner);
  marker->addAggressor(aggressor.owner,
                       std::make_tuple(layer, aggressor.box, aggressor.fixed));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::consumeIndexMetal(
    gcRect* a,
    bool ndr,
    const box_t& box,
    const std::vector<DrcGeometryIndex::MetalEvent>& events)
{
  // As in FlexGC, the special-spacing rectangles are checked before the
  // normal hits.
  std::vector<rq_box_value_t<gcRect*>> empty;
  consumeMetalSpacing(a, ndr, false, box, empty);
  for (const auto& event : events) {
    const auto kind = event.kind;
    const auto id = event.id;
    requireInvariant(id < drc_session_->rectangle_handles.size()
                         && drc_session_->rectangle_handles[id],
                     "metal event with an unknown rectangle");
    auto* b = drc_session_->rectangle_handles[id];
    if (kind == MetalPairKind::kUseExistingCheck) {
      checkMetalSpacing_main(a, b, ndr, false);
    } else {
      const auto layer = a->getLayerNum();
      frConstraint* constraint
          = metalPairConstraint(getTech()->getLayer(layer), kind);
      addIndexMarker(odb::Rect(event.xl, event.yl, event.xh, event.yh),
                     layer,
                     constraint,
                     indexMarkerSide(a),
                     indexMarkerSide(b));
    }
  }
}

void FlexGCWorker::Impl::checkIndexedMetalLayer(frLayerNum layer)
{
  requireInvariant(!getRouteContext(),
                   "indexed metal check in a routing worker");
  auto& session = *drc_session_;
  // Pair the rectangles the existing check pairs: its query reaches the
  // value checkMetalSpacing_main uses. An indexed layer has no spacing range
  // rules, so metalSpacingBox adds nothing to it.
  const bool checkNDRs = !router_cfg_->AUTO_TAPER_NDR_NETS;
  const auto reply = session.geometry_index.indexedMetalLayer(
      static_cast<uint32_t>(layer),
      checkMetalSpacing_getMaxSpcVal(layer, checkNDRs));
  for (const auto& e : reply.events) {
    requireInvariant(e.a.net < getNets().size() && e.b.net < getNets().size(),
                     "indexed metal event with an unknown net");
    auto* a = getNets()[e.a.net].get();
    auto* b = getNets()[e.b.net].get();
    if (e.kind == MetalPairKind::kUseExistingCheck) {
      gcRect ra, rb;
      ra.setRect(pairSideBox(e.a));
      rb.setRect(pairSideBox(e.b));
      ra.setLayerNum(layer);
      rb.setLayerNum(layer);
      ra.addToNet(a);
      rb.addToNet(b);
      ra.setFixed(e.a.fixed);
      rb.setFixed(e.b.fixed);
      // The existing spacing check needs only these two rectangles and the
      // nets' shape sets, not gcPins, edges or corners.
      checkMetalSpacing_main(&ra, &rb, false, false);
    } else {
      frConstraint* con
          = metalPairConstraint(getTech()->getLayer(layer), e.kind);
      addIndexMarker(
          odb::Rect(e.xl, e.yl, e.xh, e.yh),
          layer,
          con,
          {.owner = a->getOwner(), .box = pairSideBox(e.a), .fixed = e.a.fixed},
          {
              .owner = b->getOwner(),
              .box = pairSideBox(e.b),
              .fixed = e.b.fixed,
          });
    }
  }
}

void FlexGCWorker::Impl::flushMetalTasks(int layer,
                                         frLayer* currLayer,
                                         bool checkNDRs,
                                         std::vector<MetalQueryTask>& tasks)
{
  if (tasks.empty()) {
    return;
  }
  const auto checkForbiddenSpacing = [&](gcRect* rect) {
    if (currLayer->hasTwoWiresForbiddenSpacingConstraints()) {
      for (auto* con : currLayer->getTwoWiresForbiddenSpacingConstraints()) {
        checkTwoWiresForbiddenSpc_main(rect, con);
      }
    }
    if (currLayer->hasForbiddenSpacingConstraints()) {
      for (auto* con : currLayer->getForbiddenSpacingConstraints()) {
        checkForbiddenSpc_main(rect, con);
      }
    }
  };
  for (size_t begin = 0; begin < tasks.size();) {
    std::vector<std::vector<rq_box_value_t<gcRect*>>> results(tasks.size());
    std::vector<bool> ready(tasks.size(), false);
    std::vector<std::vector<DrcGeometryIndex::MetalEvent>> index_events(
        tasks.size());
    const bool received
        = begin == 0 && indexMetalBatch(tasks, checkNDRs, index_events);
    auto end = received ? tasks.size()
                        : getWorkerRegionQuery().queryMaxRectangles(
                              tasks, begin, layer, results, ready);
    requireInvariant(end > begin, "query batch made no progress");
    for (size_t i = begin; i < end; ++i) {
      auto& task = tasks[i];
      if (!task.rect) {
        checkMetalSpacing_wrongDir(task.pin, currLayer);
      } else if (received && !task.special) {
        consumeIndexMetal(task.rect, checkNDRs, task.box, index_events[i]);
      } else if (ready[i]) {
        consumeMetalSpacing(
            task.rect, checkNDRs, task.special, task.box, results[i]);
      } else {
        checkMetalSpacing_main(task.rect, checkNDRs, task.special);
      }
      if (task.rect && !task.special) {
        checkForbiddenSpacing(task.rect);
      }
    }
    begin = end;
  }
  tasks.clear();
}

void FlexGCWorker::Impl::enqueueMetalRect(int layer,
                                          frLayer* currLayer,
                                          bool checkNDRs,
                                          gcRect* rect,
                                          gcPin* pin,
                                          bool special,
                                          std::vector<MetalQueryTask>& tasks)
{
  if (rect && rect->getLayerNum() != layer) {
    flushMetalTasks(layer, currLayer, checkNDRs, tasks);
    checkMetalSpacing_main(rect, checkNDRs, special);
    return;
  }
  MetalQueryTask task;
  task.rect = rect;
  task.pin = pin;
  task.special = special;
  if (rect) {
    task.box = metalSpacingBox(rect, checkNDRs);
  }
  tasks.push_back(task);
  if (tasks.size() == kMetalQueryBatchTasks) {
    flushMetalTasks(layer, currLayer, checkNDRs, tasks);
  }
}

void FlexGCWorker::Impl::enqueueMetalNet(int layer,
                                         frLayer* currLayer,
                                         bool checkNDRs,
                                         gcNet* net,
                                         std::vector<MetalQueryTask>& tasks)
{
  for (auto& pin : net->getPins(layer)) {
    if (currLayer->hasLef58SpacingWrongDirConstraints()) {
      enqueueMetalRect(
          layer, currLayer, checkNDRs, nullptr, pin.get(), false, tasks);
    }
    for (auto& rect : pin->getMaxRectangles()) {
      enqueueMetalRect(
          layer, currLayer, checkNDRs, rect.get(), nullptr, false, tasks);
    }
  }
  // Same order as the existing FlexGC check, including its per-layer
  // special-rect loop.
  for (auto& rect : net->getSpecialSpcRects()) {
    enqueueMetalRect(
        layer, currLayer, checkNDRs, rect.get(), nullptr, true, tasks);
  }
}

void FlexGCWorker::Impl::checkMetalSpacingBatched()
{
  const bool checkNDRs = getRouteContext() || !router_cfg_->AUTO_TAPER_NDR_NETS;
  for (int layer = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
       layer <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
       ++layer) {
    auto* currLayer = getTech()->getLayer(layer);
    const bool routing = currLayer->getType() == dbTechLayerType::ROUTING;
    if (routing && drc_session_
        && drc_session_->indexed_metal_layers.contains(layer)) {
      checkIndexedMetalLayer(layer);
    } else if (routing) {
      std::vector<MetalQueryTask> tasks;
      tasks.reserve(kMetalQueryBatchTasks);
      for (auto& net : getNets()) {
        enqueueMetalNet(layer, currLayer, checkNDRs, net.get(), tasks);
      }
      flushMetalTasks(layer, currLayer, checkNDRs, tasks);
    }
  }
}

void FlexGCWorker::Impl::checkMetalSpacing()
{
  if (standalone_) {
    checkMetalSpacingBatched();
    return;
  }
  if (targetNet_) {
    // layer --> net --> polygon --> maxrect
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      for (auto& pin : targetNet_->getPins(i)) {
        if (currLayer->hasLef58SpacingWrongDirConstraints()) {
          checkMetalSpacing_wrongDir(pin.get(), currLayer);
        }
        for (auto& maxrect : pin->getMaxRectangles()) {
          checkMetalSpacing_main(
              maxrect.get(),
              getRouteContext() || !router_cfg_->AUTO_TAPER_NDR_NETS);
          if (currLayer->hasTwoWiresForbiddenSpacingConstraints()) {
            for (auto con :
                 currLayer->getTwoWiresForbiddenSpacingConstraints()) {
              checkTwoWiresForbiddenSpc_main(maxrect.get(), con);
            }
          }
          if (currLayer->hasForbiddenSpacingConstraints()) {
            for (auto con : currLayer->getForbiddenSpacingConstraints()) {
              checkForbiddenSpc_main(maxrect.get(), con);
            }
          }
        }
      }
      for (auto& sr : targetNet_->getSpecialSpcRects()) {
        checkMetalSpacing_main(
            sr.get(),
            getRouteContext() || !router_cfg_->AUTO_TAPER_NDR_NETS,
            true);
      }
    }
  } else {
    // layer --> net --> polygon --> maxrect
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      for (auto& net : getNets()) {
        for (auto& pin : net->getPins(i)) {
          if (currLayer->hasLef58SpacingWrongDirConstraints()) {
            checkMetalSpacing_wrongDir(pin.get(), currLayer);
          }
          for (auto& maxrect : pin->getMaxRectangles()) {
            // Short, NSMetal, metSpc
            checkMetalSpacing_main(
                maxrect.get(),
                getRouteContext() || !router_cfg_->AUTO_TAPER_NDR_NETS);
            if (currLayer->hasTwoWiresForbiddenSpacingConstraints()) {
              for (auto con :
                   currLayer->getTwoWiresForbiddenSpacingConstraints()) {
                checkTwoWiresForbiddenSpc_main(maxrect.get(), con);
              }
            }
            if (currLayer->hasForbiddenSpacingConstraints()) {
              for (auto con : currLayer->getForbiddenSpacingConstraints()) {
                checkForbiddenSpc_main(maxrect.get(), con);
              }
            }
          }
        }
        for (auto& sr : net->getSpecialSpcRects()) {
          checkMetalSpacing_main(
              sr.get(),
              getRouteContext() || !router_cfg_->AUTO_TAPER_NDR_NETS,
              true);
        }
      }
    }
  }
}

void FlexGCWorker::Impl::checkMetalSpacing_wrongDir_getQueryBox(gcSegment* edge,
                                                                frCoord spcVal,
                                                                box_t& queryBox)
{
  switch (edge->getDir()) {
    case frDirEnum::W:
      bg::set<bg::min_corner, 0>(queryBox, edge->high().x());
      bg::set<bg::min_corner, 1>(queryBox, edge->high().y());
      bg::set<bg::max_corner, 0>(queryBox, edge->low().x());
      bg::set<bg::max_corner, 1>(queryBox, edge->low().y() + spcVal);
      break;
    case frDirEnum::E:
      bg::set<bg::min_corner, 0>(queryBox, edge->low().x());
      bg::set<bg::min_corner, 1>(queryBox, edge->low().y() - spcVal);
      bg::set<bg::max_corner, 0>(queryBox, edge->high().x());
      bg::set<bg::max_corner, 1>(queryBox, edge->high().y());
      break;
    case frDirEnum::S:
      bg::set<bg::min_corner, 0>(queryBox, edge->high().x() - spcVal);
      bg::set<bg::min_corner, 1>(queryBox, edge->high().y());
      bg::set<bg::max_corner, 0>(queryBox, edge->low().x());
      bg::set<bg::max_corner, 1>(queryBox, edge->low().y());
      break;
    case frDirEnum::N:
      bg::set<bg::min_corner, 0>(queryBox, edge->low().x());
      bg::set<bg::min_corner, 1>(queryBox, edge->low().y());
      bg::set<bg::max_corner, 0>(queryBox, edge->high().x() + spcVal);
      bg::set<bg::max_corner, 1>(queryBox, edge->high().y());
      break;
    default:
      break;
  }
}

frCoord FlexGCWorker::Impl::getPrl(gcSegment* edge,
                                   gcSegment* ptr,
                                   const gtl::orientation_2d& orient) const
{
  const frCoord edge1_low = edge->low().get(orient);
  const frCoord edge1_high = edge->high().get(orient);
  const frCoord edge1_min = std::min(edge1_low, edge1_high);
  const frCoord edge1_max = std::max(edge1_low, edge1_high);

  const frCoord edge2_low = ptr->low().get(orient);
  const frCoord edge2_high = ptr->high().get(orient);
  const frCoord edge2_min = std::min(edge2_low, edge2_high);
  const frCoord edge2_max = std::max(edge2_low, edge2_high);
  return std::min(edge1_max, edge2_max) - std::max(edge1_min, edge2_min);
}

std::pair<frCoord, frCoord> FlexGCWorker::Impl::getRectsPrl(gcRect* rect1,
                                                            gcRect* rect2) const
{
  gtl::rectangle_data<frCoord> marker_rect(*rect1);
  gtl::generalized_intersect(marker_rect, *rect2);
  auto prl_x = gtl::delta(marker_rect, gtl::HORIZONTAL);
  auto prl_y = gtl::delta(marker_rect, gtl::VERTICAL);
  auto dist_x = gtl::euclidean_distance(*rect1, *rect2, gtl::HORIZONTAL);
  auto dist_y = gtl::euclidean_distance(*rect1, *rect2, gtl::VERTICAL);
  if (dist_x) {
    prl_x = -prl_x;
  }
  if (dist_y) {
    prl_y = -prl_y;
  }
  return {prl_x, prl_y};
}

void FlexGCWorker::Impl::checkMetalSpacing_wrongDir(gcPin* pin, frLayer* layer)
{
  auto lef58WrongDirCons = layer->getLef58SpacingWrongDirConstraints();
  auto layerNum = layer->getLayerNum();
  for (auto con : lef58WrongDirCons) {
    auto rule = con->getODBRule();
    auto spcVal = rule->getWrongdirSpace();
    // Loop over all edges of pin
    for (auto& edges : pin->getPolygonEdges()) {
      for (auto& edge : edges) {
        // Check wrongDir edge
        if (edge->isVertical() != layer->isVertical()) {
          // Check noneol flag
          if (rule->isNoneolValid()) {
            // Get edge length and compare
            auto edgeLength = gtl::length(*edge);
            auto noneolLength = rule->getNoneolWidth();
            if (edgeLength < noneolLength) {
              continue;
            }
          }
          gtl::rectangle_data<frCoord> rect1(edge->getLowCorner()->x(),
                                             edge->getLowCorner()->y(),
                                             edge->getHighCorner()->x(),
                                             edge->getHighCorner()->y());
          box_t queryBox;
          checkMetalSpacing_wrongDir_getQueryBox(edge.get(), spcVal, queryBox);
          std::vector<std::pair<segment_t, gcSegment*>> results;
          auto& workerRegionQuery = getWorkerRegionQuery();
          workerRegionQuery.queryPolygonEdge(queryBox, layerNum, results);
          for (auto& [boostSeg, ptr] : results) {
            // Check query edge wrongDir
            if (ptr->isVertical() != layer->isVertical()) {
              if (edge.get() == ptr) {
                continue;
              }

              // no violation if fixed shapes
              if (edge->isFixed() && ptr->isFixed()) {
                continue;
              }

              // Get edges prl
              const gtl::orientation_2d orient = edge->getOrientation();
              const frCoord prl = getPrl(edge.get(), ptr, orient);
              // Check PRL branch
              auto prlLength = rule->getPrlLength();
              if (prl <= prlLength) {
                continue;
              }

              // Check other edge noneol
              if (rule->isNoneolValid()) {
                // Get edge length and compare
                auto ptrLength = gtl::length(*ptr);
                auto noneolLength = rule->getNoneolWidth();
                if (ptrLength < noneolLength) {
                  continue;
                }
              }

              // Check wrongDir spacing
              gtl::rectangle_data<frCoord> rect2(ptr->getLowCorner()->x(),
                                                 ptr->getLowCorner()->y(),
                                                 ptr->getHighCorner()->x(),
                                                 ptr->getHighCorner()->y());
              frCoord dist = gtl::euclidean_distance(rect1, rect2);

              if (dist >= spcVal) {
                continue;
              }

              // Make marker
              auto net1 = edge->getNet();
              auto net2 = ptr->getNet();
              gtl::rectangle_data<frCoord> markerRect(rect1);
              gtl::generalized_intersect(markerRect, rect2);
              auto marker = std::make_unique<frMarker>();
              odb::Rect box(gtl::xl(markerRect),
                            gtl::yl(markerRect),
                            gtl::xh(markerRect),
                            gtl::yh(markerRect));
              marker->setBBox(box);
              marker->setLayerNum(layerNum);
              marker->setConstraint(con);
              marker->addSrc(net1->getOwner());
              frCoord llx = std::min(edge->getLowCorner()->x(),
                                     edge->getHighCorner()->x());
              frCoord lly = std::min(edge->getLowCorner()->y(),
                                     edge->getHighCorner()->y());
              frCoord urx = std::max(edge->getLowCorner()->x(),
                                     edge->getHighCorner()->x());
              frCoord ury = std::max(edge->getLowCorner()->y(),
                                     edge->getHighCorner()->y());
              marker->addVictim(net1->getOwner(),
                                std::make_tuple(edge->getLayerNum(),
                                                odb::Rect(llx, lly, urx, ury),
                                                edge->isFixed()));
              marker->addSrc(net2->getOwner());
              llx = std::min(ptr->getLowCorner()->x(),
                             ptr->getHighCorner()->x());
              lly = std::min(ptr->getLowCorner()->y(),
                             ptr->getHighCorner()->y());
              urx = std::max(ptr->getLowCorner()->x(),
                             ptr->getHighCorner()->x());
              ury = std::max(ptr->getLowCorner()->y(),
                             ptr->getHighCorner()->y());
              marker->addAggressor(
                  net2->getOwner(),
                  std::make_tuple(ptr->getLayerNum(),
                                  odb::Rect(llx, lly, urx, ury),
                                  ptr->isFixed()));
              addMarker(std::move(marker));
            }
          }
        }
      }
    }
  }
}

// (new) currently only support ISPD2019-related part
// check between the corner and the target rect
void FlexGCWorker::Impl::checkMetalCornerSpacing_main(
    gcCorner* corner,
    gcRect* rect,
    frLef58CornerSpacingConstraint* con)
{
  // skip if corner type mismatch
  if (corner->getType() != con->getCornerType()) {
    return;
  }
  // only trigger if the corner is not contained by the rect
  // TODO: check corner-touching case
  auto cornerPt = corner->getNextEdge()->low();
  if (gtl::contains(*rect, cornerPt)) {
    return;
  }
  frCoord cornerX = gtl::x(cornerPt);
  frCoord cornerY = gtl::y(cornerPt);
  frCoord candX = -1, candY = -1;
  // ensure this is a real corner to corner case
  if (con->getCornerType() == frCornerTypeEnum::CONVEX) {
    if (candX = gtl::xh(*rect); cornerX >= candX) {
      if (candY = gtl::yh(*rect); cornerY >= candY) {
        if (corner->getDir() != frCornerDirEnum::SW) {
          return;
        }
      } else if (candY = gtl::yl(*rect); cornerY <= candY) {
        if (corner->getDir() != frCornerDirEnum::NW) {
          return;
        }
      } else {
        return;
      }
    } else if (candX = gtl::xl(*rect); cornerX <= candX) {
      if (candY = gtl::yh(*rect); cornerY >= candY) {
        if (corner->getDir() != frCornerDirEnum::SE) {
          return;
        }
      } else if (candY = gtl::yl(*rect); cornerY <= candY) {
        if (corner->getDir() != frCornerDirEnum::NE) {
          return;
        }
      } else {
        return;
      }
    } else {
      return;
    }
    // The corner of the rect has to be convex
    // TODO: detect concave corners
    if (rect->getNet()
        && !rect->getNet()->hasPolyCornerAt(
            candX, candY, rect->getLayerNum())) {
      return;
    }
  }
  // skip for EXCEPTEOL eolWidth
  if (con->hasExceptEol()) {
    if (corner->getType() == frCornerTypeEnum::CONVEX) {
      if (corner->getNextCorner()->getType() == frCornerTypeEnum::CONVEX
          && gtl::length(*(corner->getNextEdge())) < con->getEolWidth()) {
        return;
      }
      if (corner->getPrevCorner()->getType() == frCornerTypeEnum::CONVEX
          && gtl::length(*(corner->getPrevEdge())) < con->getEolWidth()) {
        return;
      }
      // check for the rect corners
      if (rect->getNet()) {
        auto corner2 = rect->getNet()->getPolyCornerAt(
            candX, candY, rect->getLayerNum());
        if (corner2->getType() == frCornerTypeEnum::CONVEX) {
          if (corner2->getNextCorner()->getType() == frCornerTypeEnum::CONVEX
              && gtl::length(*(corner2->getNextEdge())) < con->getEolWidth()) {
            return;
          }
          if (corner2->getPrevCorner()->getType() == frCornerTypeEnum::CONVEX
              && gtl::length(*(corner2->getPrevEdge())) < con->getEolWidth()) {
            return;
          }
        }
      }
    }
  }

  // query and iterate only the rects that have the corner as its corner
  auto layerNum = corner->getNextEdge()->getLayerNum();
  auto net = corner->getNextEdge()->getNet();
  auto& workerRegionQuery = getWorkerRegionQuery();
  // Per-thread scratch reuse (cleared each call; appended via back_inserter;
  // the marker overload called in the loop below does not re-enter this
  // corner-query path). Bit-identical: deterministic rtree order, fully
  // overwritten each call.
  auto& result = corner_spacing_result_;
  result.clear();
  box_t queryBox(point_t(cornerX, cornerY), point_t(cornerX, cornerY));
  workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  for (auto& [objBox, objPtr] : result) {
    // skip if not same net
    if (objPtr->getNet() != net) {
      continue;
    }
    // skip if corner does not overlap with objBox
    if (!isCornerOverlap(corner, objBox)) {
      continue;
    }
    // get generalized rect between corner and rect
    gtl::rectangle_data<frCoord> markerRect(cornerX, cornerY, cornerX, cornerY);
    gtl::generalized_intersect(markerRect, *rect);
    frCoord maxXY = gtl::delta(markerRect, gtl::guess_orientation(markerRect));
    if (con->hasSameXY()) {
      frCoord reqSpcVal = con->find(objPtr->width());
      if (con->isCornerToCorner()) {
        // measure euclidean distance
        gtl::point_data<frCoord> point(cornerX, cornerY);
        frSquaredDistance distSquare
            = gtl::square_euclidean_distance(*rect, point);
        frSquaredDistance reqSpcValSquare
            = reqSpcVal * (frSquaredDistance) reqSpcVal;
        if (distSquare >= reqSpcValSquare) {
          continue;
        }
      } else if (maxXY >= reqSpcVal) {
        continue;
      }
      // no violation if fixed
      // if (corner->isFixed() && rect->isFixed() && objPtr->isFixed()) {
      if (rect->isFixed() && objPtr->isFixed()) {
        // if (corner->isFixed() && rect->isFixed()) {
        continue;
      }
      // no violation if width is not contributed by route obj
      bool hasRoute = false;
      if (!hasRoute) {
        // marker enlarged by width
        auto width = objPtr->width();
        gtl::rectangle_data<frCoord> enlargedMarkerRect(markerRect);
        gtl::bloat(enlargedMarkerRect, width);
        // widthrect
        gtl::polygon_90_set_data<frCoord> tmpPoly;
        using boost::polygon::operators::operator+=;
        using boost::polygon::operators::operator&=;
        tmpPoly += enlargedMarkerRect;
        tmpPoly &= *objPtr;  // tmpPoly now is widthrect
        auto targetArea = gtl::area(tmpPoly);
        // get fixed shapes
        tmpPoly &= net->getPolygons(layerNum, true);
        if (gtl::area(tmpPoly) < targetArea) {
          hasRoute = true;
        }
      }

      if (!hasRoute) {
        // marker enlarged by width
        auto width = rect->width();
        gtl::rectangle_data<frCoord> enlargedMarkerRect(markerRect);
        gtl::bloat(enlargedMarkerRect, width);
        // widthrect
        gtl::polygon_90_set_data<frCoord> tmpPoly;
        using boost::polygon::operators::operator+=;
        using boost::polygon::operators::operator&=;
        tmpPoly += enlargedMarkerRect;
        tmpPoly &= *rect;  // tmpPoly now is widthrect
        auto targetArea = gtl::area(tmpPoly);
        // get fixed shapes
        tmpPoly &= rect->getNet()->getPolygons(layerNum, true);
        if (gtl::area(tmpPoly) < targetArea) {
          hasRoute = true;
        }
      }

      if (!hasRoute) {
        continue;
      }

      // real violation
      auto marker = std::make_unique<frMarker>();
      odb::Rect box(gtl::xl(markerRect),
                    gtl::yl(markerRect),
                    gtl::xh(markerRect),
                    gtl::yh(markerRect));
      marker->setBBox(box);
      marker->setLayerNum(layerNum);
      marker->setConstraint(con);
      marker->addSrc(net->getOwner());
      marker->addVictim(
          net->getOwner(),
          std::make_tuple(
              layerNum,
              odb::Rect(corner->x(), corner->y(), corner->x(), corner->y()),
              corner->isFixed()));
      marker->addSrc(rect->getNet()->getOwner());
      marker->addAggressor(rect->getNet()->getOwner(),
                           std::make_tuple(rect->getLayerNum(),
                                           odb::Rect(gtl::xl(*rect),
                                                     gtl::yl(*rect),
                                                     gtl::xh(*rect),
                                                     gtl::yh(*rect)),
                                           rect->isFixed()));
      addMarker(std::move(marker));
      return;
    }
  }
}

void FlexGCWorker::Impl::checkMetalCornerSpacing_main(gcCorner* corner)
{
  auto layerNum = corner->getPrevEdge()->getLayerNum();
  frCoord maxSpcValX, maxSpcValY;
  checkMetalCornerSpacing_getMaxSpcVal(layerNum, maxSpcValX, maxSpcValY);
  box_t queryBox
      = checkMetalCornerSpacing_getQueryBox(corner, maxSpcValX, maxSpcValY);

  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  // LEF58CornerSpacing
  auto& cons
      = getTech()->getLayer(layerNum)->getLef58CornerSpacingConstraints();
  for (auto& [objBox, ptr] : result) {
    for (auto& con : cons) {
      checkMetalCornerSpacing_main(corner, ptr, con);
    }
  }
}

void FlexGCWorker::Impl::checkMetalCornerSpacing()
{
  if (ignoreCornerSpacing_) {
    return;
  }
  if (targetNet_) {
    // layer --> net --> polygon --> corner
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING
          || (!currLayer->hasLef58CornerSpacingConstraint()
              && currLayer->getWidthTblOrthCon() == nullptr)) {
        continue;
      }
      for (auto& pin : targetNet_->getPins(i)) {
        for (auto& corners : pin->getPolygonCorners()) {
          for (auto& corner : corners) {
            // LEF58 corner spacing
            if (currLayer->hasLef58CornerSpacingConstraint()) {
              checkMetalCornerSpacing_main(corner.get());
            }
            if (currLayer->getWidthTblOrthCon()) {
              checkWidthTableOrth(corner.get());
            }
          }
        }
      }
    }
  } else {
    // layer --> net --> polygon --> corner
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING
          || (!currLayer->hasLef58CornerSpacingConstraint()
              && currLayer->getWidthTblOrthCon() == nullptr)) {
        continue;
      }
      for (auto& net : getNets()) {
        for (auto& pin : net->getPins(i)) {
          for (auto& corners : pin->getPolygonCorners()) {
            for (auto& corner : corners) {
              // LEF58 corner spacing
              if (currLayer->hasLef58CornerSpacingConstraint()) {
                checkMetalCornerSpacing_main(corner.get());
              }
              if (currLayer->getWidthTblOrthCon()) {
                checkWidthTableOrth(corner.get());
              }
            }
          }
        }
      }
    }
  }
}

void FlexGCWorker::Impl::checkWidthTableOrth_main(gcCorner* corner1,
                                                  gcCorner* corner2)
{
  if (corner2 == nullptr) {
    return;
  }
  if (corner1 == corner2) {
    return;
  }
  if (corner2->getType() != frCornerTypeEnum::CONCAVE) {
    return;
  }
  if (corner1->isFixed() && corner2->isFixed()) {
    return;
  }
  const auto layer_num = corner1->getLayerNum();
  const auto layer = getTech()->getLayer(layer_num);
  const auto con = layer->getWidthTblOrthCon();
  const frCoord horz_spc = con->getHorzSpc();
  const frCoord vert_spc = con->getVertSpc();

  odb::Rect marker_rect(corner1->x(), corner1->y(), corner2->x(), corner2->y());
  if (marker_rect.dx() >= horz_spc || marker_rect.dy() >= vert_spc) {
    return;
  }
  const auto owner = corner1->getPin()->getNet()->getOwner();
  auto marker = std::make_unique<frMarker>();
  marker->setBBox(marker_rect);
  marker->setLayerNum(layer_num);
  marker->setConstraint(con);
  marker->addSrc(owner);
  marker->addVictim(
      owner,
      std::make_tuple(
          layer_num,
          odb::Rect(corner1->x(), corner1->y(), corner1->x(), corner1->y()),
          corner1->isFixed()));
  marker->addAggressor(
      owner,
      std::make_tuple(
          layer_num,
          odb::Rect(corner2->x(), corner2->y(), corner2->x(), corner2->y()),
          corner2->isFixed()));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkWidthTableOrth(gcCorner* corner)
{
  // applied only to inside corners (CONCAVE)
  if (corner->getType() != frCornerTypeEnum::CONCAVE) {
    return;
  }
  auto layer_num = corner->getLayerNum();
  auto layer = getTech()->getLayer(layer_num);
  auto con = layer->getWidthTblOrthCon();
  const frCoord horz_spc = con->getHorzSpc();
  const frCoord vert_spc = con->getVertSpc();
  odb::Rect query_rect(corner->x() - horz_spc,
                       corner->y() - vert_spc,
                       corner->x() + horz_spc,
                       corner->y() + vert_spc);
  std::vector<std::pair<segment_t, gcSegment*>> result;
  getWorkerRegionQuery().queryPolygonEdge(query_rect, layer_num, result);
  for (auto [_, edge] : result) {
    if (edge->getPin() != corner->getPin()) {
      continue;
    }
    checkWidthTableOrth_main(corner, edge->getLowCorner());
    checkWidthTableOrth_main(corner, edge->getHighCorner());
  }
}

void FlexGCWorker::Impl::checkMetalShape_minWidth(
    const gtl::rectangle_data<frCoord>& rect,
    frLayerNum layerNum,
    gcNet* net,
    bool isH)
{
  // skip enough width
  auto minWidth = getTech()->getLayer(layerNum)->getMinWidth();
  auto xLen = gtl::delta(rect, gtl::HORIZONTAL);
  auto yLen = gtl::delta(rect, gtl::VERTICAL);
  if (isH && xLen >= minWidth) {
    return;
  }
  if (!isH && yLen >= minWidth) {
    return;
  }
  // only show marker if fixed area < marker area
  {
    using boost::polygon::operators::operator&;
    auto& fixedPolys = net->getPolygons(layerNum, true);
    auto intersection_fixedPolys = fixedPolys & rect;
    if (gtl::area(intersection_fixedPolys) == gtl::area(rect)) {
      return;
    }
  }

  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  marker->setConstraint(getTech()->getLayer(layerNum)->getMinWidthConstraint());
  marker->addSrc(net->getOwner());
  marker->addVictim(net->getOwner(), std::make_tuple(layerNum, box, false));
  marker->addAggressor(net->getOwner(), std::make_tuple(layerNum, box, false));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkMetalShape_minStep_helper(
    const odb::Rect& markerBox,
    frLayerNum layerNum,
    gcNet* net,
    frMinStepConstraint* con,
    bool hasInsideCorner,
    bool hasOutsideCorner,
    int currEdges,
    frCoord currLength,
    bool hasRoute)
{
  // skip if no edge
  if (currEdges == 0) {
    return;
  }
  // skip if no route
  if (!hasRoute) {
    return;
  }

  if (con->hasMinstepType()) {
    // skip if no corner or step
    switch (con->getMinstepType()) {
      case frMinstepTypeEnum::INSIDECORNER:
        if (!hasInsideCorner) {
          return;
        }
        break;
      case frMinstepTypeEnum::OUTSIDECORNER:
        if (!hasOutsideCorner) {
          return;
        }
        break;
      default:;
    }
    // skip if <= maxlength
    if (currLength <= con->getMaxLength()) {
      return;
    }
  } else if (con->hasMaxEdges()) {
    // skip if <= maxedges
    if (currEdges <= con->getMaxEdges()) {
      return;
    }
  }

  // true marker
  auto marker = std::make_unique<frMarker>();
  marker->setBBox(markerBox);
  marker->setLayerNum(layerNum);
  marker->setConstraint(con);
  marker->addSrc(net->getOwner());
  marker->addVictim(net->getOwner(),
                    std::make_tuple(layerNum, markerBox, false));
  marker->addAggressor(net->getOwner(),
                       std::make_tuple(layerNum, markerBox, false));
  addMarker(std::move(marker));
}
bool isConvex(gcSegment* s)
{
  return s->getLowCorner()->getType() == frCornerTypeEnum::CONVEX
         && s->getHighCorner()->getType() == frCornerTypeEnum::CONVEX;
}
void FlexGCWorker::Impl::checkMetalShape_minArea(gcPin* pin,
                                                 bool allow_patching)
{
  if (ignoreMinArea_) {
    return;
  }
  if (allow_patching && !targetNet_) {
    return;
  }
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();

  auto con = getTech()->getLayer(layerNum)->getAreaConstraint();

  if (!con) {
    return;
  }

  auto reqArea = con->getMinArea();
  auto actArea = gtl::area(*poly);

  if (actArea >= reqArea) {
    return;
  }
  gtl::rectangle_data<frCoord> bbox;
  gtl::extents(bbox, *pin->getPolygon());
  odb::Rect bbox2(gtl::xl(bbox), gtl::yl(bbox), gtl::xh(bbox), gtl::yh(bbox));
  if (!getDrcBox(layerNum).contains(bbox2)) {
    return;
  }
  for (auto& edges : pin->getPolygonEdges()) {
    for (auto& edge : edges) {
      if (edge->isFixed()) {
        return;
      }
    }
  }

  if (allow_patching) {
    checkMetalShape_addPatch(pin, reqArea);
  } else {
    checkMetalShape_addMarker(pin, con, bbox2);
  }
}

void FlexGCWorker::Impl::checkMetalShape_lef58MinStep_noBetweenEol(
    gcPin* pin,
    frLef58MinStepConstraint* con)
{
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  auto net = poly->getNet();

  std::vector<gcSegment*> startEdges;
  frCoord llx = 0;
  frCoord lly = 0;
  frCoord urx = 0;
  frCoord ury = 0;
  auto minStepLength = con->getMinStepLength();
  auto eolWidth = con->getEolWidth();
  for (auto& edges : pin->getPolygonEdges()) {
    // get the first edge that is >= minstep length
    for (auto& e : edges) {
      if (gtl::length(*e) < minStepLength) {
        startEdges.push_back(e.get());
      }
    }
  }

  for (auto startEdge : startEdges) {
    // skip if next next edge is not less than minStepLength
    if (gtl::length(*(startEdge->getNextEdge()->getNextEdge()))
        >= minStepLength) {
      continue;
    }
    // skip if next edge is not EOL edge
    auto nextEdge = startEdge->getNextEdge();
    if (nextEdge->getLowCorner()->getType() != frCornerTypeEnum::CONVEX
        || nextEdge->getHighCorner()->getType() != frCornerTypeEnum::CONVEX) {
      continue;
    }
    if (gtl::length(*nextEdge) >= eolWidth) {
      continue;
    }

    // skip if all edges are fixed
    if (startEdge->isFixed() && startEdge->getNextEdge()->isFixed()
        && startEdge->getNextEdge()->getNextEdge()->isFixed()) {
      continue;
    }

    // real violation
    llx = startEdge->low().x();
    lly = startEdge->low().y();
    urx = startEdge->low().x();
    ury = startEdge->low().y();

    llx = std::min(llx, startEdge->high().x());
    lly = std::min(lly, startEdge->high().y());
    urx = std::max(urx, startEdge->high().x());
    ury = std::max(ury, startEdge->high().y());

    llx = std::min(llx, startEdge->getNextEdge()->high().x());
    lly = std::min(lly, startEdge->getNextEdge()->high().y());
    urx = std::max(urx, startEdge->getNextEdge()->high().x());
    ury = std::max(ury, startEdge->getNextEdge()->high().y());

    llx = std::min(llx, startEdge->getNextEdge()->getNextEdge()->high().x());
    lly = std::min(lly, startEdge->getNextEdge()->getNextEdge()->high().y());
    urx = std::max(urx, startEdge->getNextEdge()->getNextEdge()->high().x());
    ury = std::max(ury, startEdge->getNextEdge()->getNextEdge()->high().y());

    auto marker = std::make_unique<frMarker>();
    odb::Rect box(llx, lly, urx, ury);
    marker->setBBox(box);
    marker->setLayerNum(layerNum);
    marker->setConstraint(con);
    marker->addSrc(net->getOwner());
    marker->addVictim(net->getOwner(), std::make_tuple(layerNum, box, false));
    marker->addAggressor(net->getOwner(),
                         std::make_tuple(layerNum, box, false));
    addMarker(std::move(marker));
  }
}

inline void joinSegmentCoords(gcSegment* seg,
                              frCoord& llx,
                              frCoord& lly,
                              frCoord& urx,
                              frCoord& ury)
{
  llx = std::min(llx, seg->low().x());
  lly = std::min(lly, seg->low().y());
  urx = std::max(urx, seg->low().x());
  ury = std::max(ury, seg->low().y());

  llx = std::min(llx, seg->high().x());
  lly = std::min(lly, seg->high().y());
  urx = std::max(urx, seg->high().x());
  ury = std::max(ury, seg->high().y());
}

void FlexGCWorker::Impl::checkMetalShape_lef58MinStep_minAdjLength(
    gcPin* pin,
    frLef58MinStepConstraint* con)
{
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  auto net = poly->getNet();
  // On 4-edge rectangles without EXCEPTRECTANGLE, MINADJACENTLENGTH acts as a
  // 1D minimum-length rule; PA's short probes and bare pattern vias ignore it
  // like MINAREA, while stepped polygons (> 4 vertices) are still checked.
  if (poly->size() == 4 && poly->size_holes() == 0
      && (con->isExceptRectangle() || ignoreRectMinStep_)) {
    return;
  }

  std::vector<gcSegment*> startEdges;
  auto minStepLength = con->getMinStepLength();
  for (auto& edges : pin->getPolygonEdges()) {
    // get the first edge that is >= minstep length
    for (auto& e : edges) {
      if (gtl::length(*e) < minStepLength) {
        startEdges.push_back(e.get());
      }
    }
  }
  for (auto startEdge : startEdges) {
    bool violating = false;
    auto nextEdge = startEdge->getNextEdge();
    auto prevEdge = startEdge->getPrevEdge();
    const frCoord nextLen = gtl::length(*nextEdge);
    const frCoord prevLen = gtl::length(*prevEdge);
    if (con->getNoAdjEol() > -1) {
      auto isEolEdge = [&](gcSegment* edge) {
        return edge->getLowCorner()->getType() == frCornerTypeEnum::CONVEX
               && edge->getHighCorner()->getType() == frCornerTypeEnum::CONVEX
               && gtl::length(*edge) < con->getNoAdjEol();
      };
      if (isEolEdge(nextEdge)
          && startEdge->getLowCorner()->getType() == frCornerTypeEnum::CONCAVE
          && prevLen > con->getMinAdjacentLength()) {
        violating = true;
      }
      if (isEolEdge(prevEdge)
          && startEdge->getHighCorner()->getType() == frCornerTypeEnum::CONCAVE
          && nextLen > con->getMinAdjacentLength()) {
        violating = true;
      }
    } else if (con->hasMinAdjacentLength2()) {
      const frCoord reqMax
          = std::max(con->getMinAdjacentLength(), con->getMinAdjacentLength2());
      const frCoord reqMin
          = std::min(con->getMinAdjacentLength(), con->getMinAdjacentLength2());
      if (std::max(prevLen, nextLen) < reqMax
          || std::min(prevLen, nextLen) < reqMin) {
        violating = true;
      }
    } else {
      if (nextLen < con->getMinAdjacentLength()
          || prevLen < con->getMinAdjacentLength()) {
        violating = true;
      }
    }
    // skip if all edges are fixed
    if (startEdge->isFixed() && nextEdge->isFixed() && prevEdge->isFixed()) {
      continue;
    }
    if (!violating) {
      continue;
    }

    // real violation
    frCoord llx = startEdge->low().x();
    frCoord lly = startEdge->low().y();
    frCoord urx = startEdge->low().x();
    frCoord ury = startEdge->low().y();

    joinSegmentCoords(startEdge, llx, lly, urx, ury);
    joinSegmentCoords(nextEdge, llx, lly, urx, ury);
    joinSegmentCoords(prevEdge, llx, lly, urx, ury);

    auto marker = std::make_unique<frMarker>();
    odb::Rect box(llx, lly, urx, ury);
    marker->setBBox(box);
    marker->setLayerNum(layerNum);
    marker->setConstraint(con);
    marker->addSrc(net->getOwner());
    marker->addVictim(net->getOwner(), std::make_tuple(layerNum, box, false));
    marker->addAggressor(net->getOwner(),
                         std::make_tuple(layerNum, box, false));
    addMarker(std::move(marker));
  }
}

// currently only support nobetweeneol
void FlexGCWorker::Impl::checkMetalShape_lef58MinStep(gcPin* pin)
{
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  // auto net = poly->getNet();

  for (auto con : getTech()->getLayer(layerNum)->getLef58MinStepConstraints()) {
    if (con->hasEolWidth()) {
      checkMetalShape_lef58MinStep_noBetweenEol(pin, con);
    }
    if (con->hasMinAdjacentLength()) {
      checkMetalShape_lef58MinStep_minAdjLength(pin, con);
    }
  }
}

void FlexGCWorker::Impl::checkMetalShape_minStep(gcPin* pin)
{
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  auto net = poly->getNet();

  auto con = getTech()->getLayer(layerNum)->getMinStepConstraint();

  if (!con) {
    return;
  }

  gcSegment* be = nullptr;
  gcSegment* firste = nullptr;  // first edge to check
  int currEdges = 0;
  int currLength = 0;
  bool hasRoute = false;
  frCoord llx = 0;
  frCoord lly = 0;
  frCoord urx = 0;
  frCoord ury = 0;
  odb::Rect markerBox;
  bool hasInsideCorner = false;
  bool hasOutsideCorner = false;
  auto minStepLength = con->getMinStepLength();
  for (auto& edges : pin->getPolygonEdges()) {
    // get the first edge that is >= minstep length
    firste = nullptr;
    for (auto& e : edges) {
      if (gtl::length(*e) >= minStepLength) {
        firste = e.get();
        break;
      }
    }
    // skip if no first starting edge
    if (!firste) {
      continue;
    }
    // initialize all vars
    auto edge = firste;
    be = edge;
    currEdges = 0;
    currLength = 0;
    hasRoute = !edge->isFixed();
    hasInsideCorner = false;
    hasOutsideCorner = false;
    llx = edge->high().x();
    lly = edge->high().y();
    urx = edge->high().x();
    ury = edge->high().y();
    while (true) {
      edge = edge->getNextEdge();
      if (gtl::length(*edge) < minStepLength) {
        currEdges++;
        currLength += gtl::length(*edge);
        hasRoute = hasRoute || (!edge->isFixed());
        llx = std::min(llx, edge->high().x());
        lly = std::min(lly, edge->high().y());
        urx = std::max(urx, edge->high().x());
        ury = std::max(ury, edge->high().y());
      } else {
        // skip if begin end edges are the same
        if (edge == be) {
          break;
        }
        // be and ee found, check rule here
        hasRoute = hasRoute || (!edge->isFixed());
        markerBox.init(llx, lly, urx, ury);
        checkMetalShape_minStep_helper(markerBox,
                                       layerNum,
                                       net,
                                       con,
                                       hasInsideCorner,
                                       hasOutsideCorner,
                                       currEdges,
                                       currLength,
                                       hasRoute);
        be = edge;  // new begin edge
        // skip if new begin edge is the first begin edge
        if (be == firste) {
          break;
        }
        currEdges = 0;
        currLength = 0;
        hasRoute = !edge->isFixed();
        hasInsideCorner = false;
        hasOutsideCorner = false;
        llx = edge->high().x();
        lly = edge->high().y();
        urx = edge->high().x();
        ury = edge->high().y();
      }
    }
  }
}

void FlexGCWorker::Impl::checkMetalShape_rectOnly(gcPin* pin)
{
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  auto layerMinWidth = getTech()->getLayer(layerNum)->getMinWidth();
  auto net = poly->getNet();

  auto con = getTech()->getLayer(layerNum)->getLef58RectOnlyConstraint();

  if (!con) {
    return;
  }

  // not rectangle, potential violation
  std::vector<gtl::rectangle_data<frCoord>> rects;
  gtl::polygon_90_set_data<frCoord> polySet;
  {
    using boost::polygon::operators::operator+=;
    polySet += *poly;
  }
  gtl::get_max_rectangles(rects, polySet);
  // rect only is true
  if (rects.size() == 1) {
    return;
  }
  // only show marker if fixed area does not contain marker area
  std::vector<gtl::point_data<frCoord>> concaveCorners;
  // get concave corners of the polygon
  for (auto& edges : pin->getPolygonEdges()) {
    for (auto& edge : edges) {
      auto currEdge = edge.get();
      auto nextEdge = currEdge->getNextEdge();
      if (orientation(*currEdge, *nextEdge) == -1) {
        concaveCorners.push_back(boost::polygon::high(*currEdge));
      }
    }
  }
  // draw rect from concave corners and test intersection
  auto& fixedPolys = net->getPolygons(layerNum, true);
  for (auto& corner : concaveCorners) {
    gtl::rectangle_data<frCoord> rect(gtl::x(corner) - layerMinWidth,
                                      gtl::y(corner) - layerMinWidth,
                                      gtl::x(corner) + layerMinWidth,
                                      gtl::y(corner) + layerMinWidth);
    {
      using boost::polygon::operators::operator&;
      auto intersectionPolySet = polySet & rect;
      auto intersectionFixedPolySet = intersectionPolySet & fixedPolys;
      if (gtl::area(intersectionFixedPolySet)
          == gtl::area(intersectionPolySet)) {
        continue;
      }

      std::vector<gtl::rectangle_data<frCoord>> maxRects;
      gtl::get_max_rectangles(maxRects, intersectionPolySet);
      for (auto& markerRect : maxRects) {
        auto marker = std::make_unique<frMarker>();
        odb::Rect box(gtl::xl(markerRect),
                      gtl::yl(markerRect),
                      gtl::xh(markerRect),
                      gtl::yh(markerRect));
        marker->setBBox(box);
        marker->setLayerNum(layerNum);
        marker->setConstraint(con);
        marker->addSrc(net->getOwner());
        marker->addVictim(net->getOwner(),
                          std::make_tuple(layerNum, box, false));
        marker->addAggressor(net->getOwner(),
                             std::make_tuple(layerNum, box, false));
        addMarker(std::move(marker));
      }
    }
  }
}

void FlexGCWorker::Impl::checkMetalShape_offGrid(gcPin* pin)
{
  auto net = pin->getNet();
  // Needs to be signed to make modulo work correctly with
  // negative coordinates
  int mGrid = getTech()->getManufacturingGrid();
  for (auto& rect : pin->getMaxRectangles()) {
    auto maxRect = rect.get();
    auto layerNum = maxRect->getLayerNum();
    // off grid maxRect
    if (gtl::xl(*maxRect) % mGrid || gtl::xh(*maxRect) % mGrid
        || gtl::yl(*maxRect) % mGrid || gtl::yh(*maxRect) % mGrid) {
      // continue if the marker area does not have route shape
      auto& polys = net->getPolygons(layerNum, false);
      gtl::rectangle_data<frCoord> markerRect(*maxRect);
      using boost::polygon::operators::operator&;
      auto intersection_polys = polys & markerRect;
      if (gtl::empty(intersection_polys)) {
        continue;
      }
      auto marker = std::make_unique<frMarker>();
      odb::Rect box(gtl::xl(markerRect),
                    gtl::yl(markerRect),
                    gtl::xh(markerRect),
                    gtl::yh(markerRect));
      marker->setBBox(box);
      marker->setLayerNum(layerNum);
      marker->setConstraint(
          getTech()->getLayer(layerNum)->getOffGridConstraint());
      marker->addSrc(net->getOwner());
      marker->addVictim(net->getOwner(), std::make_tuple(layerNum, box, false));
      marker->addAggressor(net->getOwner(),
                           std::make_tuple(layerNum, box, false));
      addMarker(std::move(marker));
    }
  }
}

void FlexGCWorker::Impl::checkMetalShape_minEnclosedArea(gcPin* pin)
{
  auto net = pin->getNet();
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  if (getTech()->getLayer(layerNum)->hasMinEnclosedArea()) {
    for (auto holeIt = poly->begin_holes(); holeIt != poly->end_holes();
         holeIt++) {
      auto& hole_poly = *holeIt;
      for (auto con :
           getTech()->getLayer(layerNum)->getMinEnclosedAreaConstraints()) {
        auto reqArea = con->getArea();
        if (gtl::area(hole_poly) < reqArea) {
          auto& polys = net->getPolygons(layerNum, false);
          using boost::polygon::operators::operator&;
          auto intersection_polys = polys & (*poly);
          if (gtl::empty(intersection_polys)) {
            continue;
          }
          // create marker
          gtl::rectangle_data<frCoord> markerRect;
          gtl::extents(markerRect, hole_poly);

          auto marker = std::make_unique<frMarker>();
          odb::Rect box(gtl::xl(markerRect),
                        gtl::yl(markerRect),
                        gtl::xh(markerRect),
                        gtl::yh(markerRect));
          marker->setBBox(box);
          marker->setLayerNum(layerNum);
          marker->setConstraint(con);
          marker->addSrc(net->getOwner());
          marker->addVictim(net->getOwner(),
                            std::make_tuple(layerNum, box, false));
          marker->addAggressor(net->getOwner(),
                               std::make_tuple(layerNum, box, false));
          addMarker(std::move(marker));
        }
      }
    }
  }
}

void FlexGCWorker::Impl::checkMetalShape_lef58Area(gcPin* pin,
                                                   bool allow_patching)
{
  if (ignoreMinArea_) {
    return;
  }
  // Patching requires a target net (and an associated drWorker); marking does
  // not.
  if (allow_patching && !targetNet_) {
    return;
  }

  auto poly = pin->getPolygon();
  const auto layer_idx = poly->getLayerNum();
  auto layer = getTech()->getLayer(layer_idx);

  if (!layer->hasLef58AreaConstraint()) {
    return;
  }

  gtl::rectangle_data<frCoord> bbox;
  gtl::extents(bbox, *pin->getPolygon());
  const odb::Rect bbox2(
      gtl::xl(bbox), gtl::yl(bbox), gtl::xh(bbox), gtl::yh(bbox));
  if (!getDrcBox(layer_idx).contains(bbox2)) {
    return;
  }
  // Do not patch or mark shapes containing fixed geometry (e.g. a library pin
  // or macro metal); the router must not modify foundry-clean fixed shapes.
  // Mirrors the fixed-edge bail-out in checkMetalShape_minArea.
  for (auto& edges : pin->getPolygonEdges()) {
    for (auto& edge : edges) {
      if (edge->isFixed()) {
        return;
      }
    }
  }
  const bool is_rect = poly->size() == 4;
  const auto curr_area = gtl::area(*poly);
  if (is_rect) {  // iterate through rectwidth constraints first
    for (auto con : layer->getLef58AreaConstraintsRectWidth()) {
      odb::dbTechLayerAreaRule* db_rule = con->getODBRule();
      if (checkMetalShape_lef58Area_rectWidth(poly, db_rule)) {
        // we found a rectwidth constraint that is satisfied
        const auto min_area = db_rule->getArea();
        if (curr_area < min_area) {
          if (allow_patching) {
            checkMetalShape_addPatch(pin, min_area);
          } else {
            checkMetalShape_addMarker(pin, con, bbox2);
          }
        }
        return;
      }
    }
  }
  // Iterate through area constraints which are sorted by area in a descending
  // order
  for (auto con : layer->getLef58AreaConstraints()) {
    odb::dbTechLayerAreaRule* db_rule = con->getODBRule();
    const auto min_area = db_rule->getArea();

    if (curr_area >= min_area) {
      break;
    }
    if (!db_rule->isExceptRectangle()
        || checkMetalShape_lef58Area_exceptRectangle(poly, db_rule)) {
      if (allow_patching) {
        checkMetalShape_addPatch(pin, min_area);
      } else {
        checkMetalShape_addMarker(pin, con, bbox2);
      }
      break;
    }
  }
}

bool FlexGCWorker::Impl::checkMetalShape_lef58Area_exceptRectangle(
    gcPolygon* poly,
    odb::dbTechLayerAreaRule* db_rule)
{
  if (db_rule->isExceptRectangle()) {
    std::vector<gtl::rectangle_data<frCoord>> rects;
    gtl::polygon_90_set_data<frCoord> polySet;
    {
      using boost::polygon::operators::operator+=;
      polySet += *poly;
    }
    gtl::get_max_rectangles(rects, polySet);
    // rect only is true
    return rects.size() != 1;
  }

  return false;
}

bool FlexGCWorker::Impl::checkMetalShape_lef58Area_rectWidth(
    gcPolygon* poly,
    odb::dbTechLayerAreaRule* db_rule)
{
  if (db_rule->getRectWidth() > 0) {
    std::vector<gtl::rectangle_data<frCoord>> rects;
    gtl::polygon_90_set_data<frCoord> polySet;
    {
      using boost::polygon::operators::operator+=;
      polySet += *poly;
    }
    gtl::get_max_rectangles(rects, polySet);
    if (rects.size() == 1) {
      int min_width = db_rule->getRectWidth();
      const auto& rect = rects.back();
      auto xLen = gtl::delta(rect, gtl::HORIZONTAL);
      auto yLen = gtl::delta(rect, gtl::VERTICAL);
      return std::min(xLen, yLen) <= min_width;
    }
    return false;
  }

  return false;
}

namespace {
// Length of a patch that adds gap_area beyond an edge of edge_length, rounded
// up to the manufacturing grid.
frCoord patchLength(const frCoord gap_area,
                    const frCoord edge_length,
                    const frCoord mfg_grid)
{
  return ceil(static_cast<float>(gap_area) / edge_length / mfg_grid) * mfg_grid;
}

// Keepout {spacing, reach, within} of a patch: spacing is the min spacing
// beside it. For its line end, approximating the EOL query box of
// checkMetalEndOfLine_eol_hasEol_getQueryBox, reach is the largest min, EOL,
// end-prl, or end-to-end spacing ahead of the end, and within is the largest
// EOL window to either side of it. EOL rules count even for ends wider
// than their eolWidth, since a narrower facing end triggers them too
// (checkMetalEndOfLine_eol_TN).
std::tuple<frCoord, frCoord, frCoord> patchKeepout(frLayer* layer)
{
  const frCoord spacing = layer->getMinSpacingValue(
      layer->getWidth(), layer->getWidth(), 0, false);
  frCoord reach = spacing;
  frCoord within = 0;
  for (const auto* con : layer->getLef58SpacingEndOfLineConstraints()) {
    reach = std::max(reach, con->getEolSpace());
    if (!con->hasWithinConstraint()) {
      continue;
    }
    const auto within_con = con->getWithinConstraint();
    within = std::max(within, within_con->getEolWithin());
    if (within_con->hasEndPrlSpacing()) {
      reach = std::max(reach, within_con->getEndPrlSpacing());
    }
    if (within_con->hasEndToEndConstraint()) {
      const auto end_to_end = within_con->getEndToEndConstraint();
      reach = std::max(reach, end_to_end->getEndToEndSpace());
      if (end_to_end->hasExtension()) {
        within = std::max(within, 2 * end_to_end->getExtension());
      }
    }
  }
  for (const auto* con : layer->getEolSpacing()) {
    reach = std::max(reach, con->getMinSpacing());
    within = std::max(within, con->getEolWithin());
  }
  return {spacing, reach, within};
}
}  // namespace

namespace gc_patch {
// A patch is kept when it reaches into boundary_box or starts inside it.
static bool isPatchValid(const odb::Point& origin,
                         const odb::Rect& offset_box,
                         const odb::Rect& boundary_box)
{
  odb::Rect bbox = offset_box;
  bbox.moveDelta(origin.x(), origin.y());
  return bbox.intersects(boundary_box) || boundary_box.intersects(origin);
}

static bool isPatchValid(drPatchWire* pwire, const odb::Rect& boundary_box)
{
  return isPatchValid(pwire->getOrigin(), pwire->getOffsetBox(), boundary_box);
}

static bool intersectsOnLayer(const drConnFig* fig,
                              const odb::Rect& box,
                              const frLayerNum layer_num)
{
  if (fig->typeId() == drcVia) {
    const auto via = static_cast<const drVia*>(fig);
    const frViaDef* via_def = via->getViaDef();
    const std::vector<std::unique_ptr<frShape>>* via_figs = nullptr;
    if (via_def->getLayer1Num() == layer_num) {
      via_figs = &via_def->getLayer1Figs();
    } else if (via_def->getLayer2Num() == layer_num) {
      via_figs = &via_def->getLayer2Figs();
    } else {
      return false;
    }
    const odb::dbTransform xform = via->getTransform();
    for (const auto& via_fig : *via_figs) {
      odb::Rect fig_box = via_fig->getBBox();
      xform.apply(fig_box);
      if (box.intersects(fig_box)) {
        return true;
      }
    }
    return false;
  }
  const auto shape = static_cast<const drShape*>(fig);
  return shape->getLayerNum() == layer_num && box.intersects(shape->getBBox());
}

static bool intersectsPinOnLayer(const drPin* pin,
                                 const odb::Rect& box,
                                 const frLayerNum layer_num)
{
  frBlockObject* term = pin->getFrTerm();
  if (term == nullptr) {
    return false;
  }
  std::vector<frRect> shapes;
  if (term->typeId() == frcInstTerm) {
    static_cast<frInstTerm*>(term)->getShapes(shapes);
  } else if (term->typeId() == frcBTerm) {
    static_cast<frBTerm*>(term)->getShapes(shapes);
  }
  for (const frRect& shape : shapes) {
    if (shape.getLayerNum() == layer_num && box.intersects(shape.getBBox())) {
      return true;
    }
  }
  return false;
}
}  // namespace gc_patch

std::pair<odb::Point, odb::Rect>
FlexGCWorker::Impl::checkMetalShape_addPatch_getBox(gcSegment* edge,
                                                    const frCoord length)
{
  odb::Rect offset_box;
  odb::Point origin;  // the middle of edge
  if (!edge->isVertical()) {
    offset_box.set_xlo(-edge->length() / 2);
    offset_box.set_xhi(edge->length() / 2);
    origin.setX((edge->low().x() + edge->high().x()) / 2);
    origin.setY(edge->low().y());
    if (edge->getOuterDir() == frDirEnum::N) {
      offset_box.set_yhi(length);
    } else if (edge->getOuterDir() == frDirEnum::S) {
      offset_box.set_ylo(-length);
    } else {
      logger_->error(
          DRT, 4500, "Edge outer dir should be either North or South");
    }
  } else {
    offset_box.set_ylo(-edge->length() / 2);
    offset_box.set_yhi(edge->length() / 2);
    origin.setX(edge->low().x());
    origin.setY((edge->low().y() + edge->high().y()) / 2);
    if (edge->getOuterDir() == frDirEnum::E) {
      offset_box.set_xhi(length);
    } else if (edge->getOuterDir() == frDirEnum::W) {
      offset_box.set_xlo(-length);
    } else {
      logger_->error(DRT, 4501, "Edge outer dir should be either East or West");
    }
  }
  return {origin, offset_box};
}

bool FlexGCWorker::Impl::checkMetalShape_addPatch_isBlocked(
    gcPin* pin,
    gcSegment* edge,
    const frCoord length)
{
  const frLayerNum layer_idx = edge->getLayerNum();
  const auto [spacing, reach, within]
      = patchKeepout(getTech()->getLayer(layer_idx));
  // GC checks spacing between separate pins of the same net, so any shape
  // outside this pin can block a patch, including the patches of other pins
  // from this pass, which are not in the region query yet.
  const auto hits_other_shape = [&](const odb::Rect& box) {
    std::vector<rq_box_value_t<gcRect*>> results;
    getWorkerRegionQuery().queryMaxRectangle(box, layer_idx, results);
    if (std::ranges::any_of(results, [&](const auto& result) {
          return result.second->getPin() != pin;
        })) {
      return true;
    }
    return std::ranges::any_of(pwires_, [&](const auto& pwire) {
      const odb::Point origin = pwire->getOrigin();
      return pwire->getLayerNum() == layer_idx
             && pwire->getBBox().intersects(box)
             && !gtl::contains(
                 *pin->getPolygon(),
                 gtl::point_data<frCoord>(origin.x(), origin.y()));
    });
  };
  // A patch is blocked when another shape lies in its path (the patch plus
  // reach beyond it), within spacing of its sides, or in the side windows of
  // its new line end. The region query returns shapes that only touch a box,
  // which GC does not flag, so each box stops 1 short of its keepout and the
  // tip box starts 1 past the new line end.
  const odb::Rect edge_box(
      edge->low().x(), edge->low().y(), edge->high().x(), edge->high().y());
  const frCoord side_gap = std::max(spacing - 1, 0);
  const frCoord tip_gap = std::max(within - 1, 0);
  odb::Rect path = edge_box;
  odb::Rect sides = edge_box;
  odb::Rect tip = edge_box;
  switch (edge->getOuterDir()) {
    case frDirEnum::N:
      path.set_yhi(edge_box.yMax() + length + reach - 1);
      sides.init(edge_box.xMin() - side_gap,
                 edge_box.yMax(),
                 edge_box.xMax() + side_gap,
                 edge_box.yMax() + length);
      tip.init(edge_box.xMin() - tip_gap,
               edge_box.yMax() + length + 1,
               edge_box.xMax() + tip_gap,
               path.yMax());
      break;
    case frDirEnum::S:
      path.set_ylo(edge_box.yMin() - length - reach + 1);
      sides.init(edge_box.xMin() - side_gap,
                 edge_box.yMin() - length,
                 edge_box.xMax() + side_gap,
                 edge_box.yMin());
      tip.init(edge_box.xMin() - tip_gap,
               path.yMin(),
               edge_box.xMax() + tip_gap,
               edge_box.yMin() - length - 1);
      break;
    case frDirEnum::E:
      path.set_xhi(edge_box.xMax() + length + reach - 1);
      sides.init(edge_box.xMax(),
                 edge_box.yMin() - side_gap,
                 edge_box.xMax() + length,
                 edge_box.yMax() + side_gap);
      tip.init(edge_box.xMax() + length + 1,
               edge_box.yMin() - tip_gap,
               path.xMax(),
               edge_box.yMax() + tip_gap);
      break;
    case frDirEnum::W:
      path.set_xlo(edge_box.xMin() - length - reach + 1);
      sides.init(edge_box.xMin() - length,
                 edge_box.yMin() - side_gap,
                 edge_box.xMin(),
                 edge_box.yMax() + side_gap);
      tip.init(path.xMin(),
               edge_box.yMin() - tip_gap,
               edge_box.xMin() - length - 1,
               edge_box.yMax() + tip_gap);
      break;
    default:
      break;
  }
  // With no gap the tip box lies inside path, which was already queried.
  return hits_other_shape(path) || hits_other_shape(sides)
         || (tip_gap > 0 && hits_other_shape(tip));
}

gcSegment* FlexGCWorker::Impl::checkMetalShape_addPatch_chooseEdge(
    gcPin* pin,
    const frCoord gap_area)
{
  const frLayerNum layer_idx = pin->getPolygon()->getLayerNum();
  const bool pref_dir_is_vert
      = getRouteContext()->getDesign()->isVerticalLayer(layer_idx);
  const frCoord mfg_grid = getTech()->getManufacturingGrid();
  const odb::Rect& route_box = getRouteContext()->getRouteBox();
  gcSegment* chosen = nullptr;
  // convex, valid, clear of other shapes, and edge length, compared in order
  std::tuple<bool, bool, bool, frCoord> chosen_rank;
  for (auto& edges : pin->getPolygonEdges()) {
    for (auto& edge : edges) {
      gcSegment* const e = edge.get();
      if (e->isVertical() == pref_dir_is_vert) {
        continue;
      }
      const frCoord length = patchLength(gap_area, e->length(), mfg_grid);
      const auto [origin, offset_box]
          = checkMetalShape_addPatch_getBox(e, length);
      const bool convex = isConvex(e);
      const bool valid = gc_patch::isPatchValid(origin, offset_box, route_box);
      // skip the blockage query when the edge cannot win even if clear
      if (chosen
          && std::make_tuple(convex, valid, true, e->length()) <= chosen_rank) {
        continue;
      }
      const auto rank
          = std::make_tuple(convex,
                            valid,
                            !checkMetalShape_addPatch_isBlocked(pin, e, length),
                            e->length());
      if (!chosen || rank > chosen_rank) {
        chosen = e;
        chosen_rank = rank;
      }
    }
  }
  return chosen;
}

void FlexGCWorker::Impl::checkMetalShape_addPatch(gcPin* pin, int min_area)
{
  auto poly = pin->getPolygon();
  auto layer_idx = poly->getLayerNum();
  auto curr_area = gtl::area(*poly);

  // fix min area by adding patches
  frCoord gapArea = min_area - curr_area;
  gcSegment* const chosen_edge
      = checkMetalShape_addPatch_chooseEdge(pin, gapArea);
  const frCoord length = patchLength(
      gapArea, chosen_edge->length(), getTech()->getManufacturingGrid());
  const auto [origin, offset_box]
      = checkMetalShape_addPatch_getBox(chosen_edge, length);
  auto patch = std::make_unique<drPatchWire>();
  patch->setLayerNum(layer_idx);
  patch->setOrigin(origin);
  patch->setOffsetBox(offset_box);

  // get drNet for patch
  gcNet* gc_net = pin->getNet();
  frNet* fr_net = gc_net->getFrNet();
  if (fr_net == nullptr) {
    logger_->error(DRT, 410, "frNet not found.");
  }

  const std::vector<drNet*>* dr_nets = route_ctx_->getDRNets(fr_net);
  if (dr_nets == nullptr) {
    logger_->error(
        DRT, 411, "frNet {} does not have drNets.", fr_net->getName());
  }
  if (dr_nets->size() == 1) {
    patch->addToNet((*dr_nets)[0]);
  } else {
    // detect what drNet has objects overlapping with the patch
    checkMetalShape_patchOwner_helper(patch.get(), dr_nets);
  }
  if (!patch->hasNet()) {
    return;
  }

  if (!gc_patch::isPatchValid(patch.get(), getRouteContext()->getRouteBox())) {
    return;
  }
  pwires_.push_back(std::move(patch));
}

void FlexGCWorker::Impl::checkMetalShape_addMarker(gcPin* pin,
                                                   frConstraint* con,
                                                   const odb::Rect& bbox)
{
  auto poly = pin->getPolygon();
  auto layer_num = poly->getLayerNum();
  auto net = poly->getNet();
  auto marker = std::make_unique<frMarker>();
  marker->setBBox(bbox);
  marker->setLayerNum(layer_num);
  marker->setConstraint(con);
  marker->addSrc(net->getOwner());
  marker->addVictim(net->getOwner(), std::make_tuple(layer_num, bbox, false));
  marker->addAggressor(net->getOwner(),
                       std::make_tuple(layer_num, bbox, false));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkMetalShape_patchOwner_helper(
    drPatchWire* patch,
    const std::vector<drNet*>* dr_nets)
{
  odb::Rect patch_box = patch->getBBox();
  for (drNet* dr_net : *dr_nets) {
    for (auto&& conn_fig : dr_net->getExtConnFigs()) {
      if (gc_patch::intersectsOnLayer(
              conn_fig.get(), patch_box, patch->getLayerNum())) {
        patch->addToNet(dr_net);
        return;
      }
    }

    for (auto&& conn_fig : dr_net->getRouteConnFigs()) {
      if (gc_patch::intersectsOnLayer(
              conn_fig.get(), patch_box, patch->getLayerNum())) {
        patch->addToNet(dr_net);
        return;
      }
    }

    for (auto&& pin : dr_net->getPins()) {
      if (gc_patch::intersectsPinOnLayer(
              pin.get(), patch_box, patch->getLayerNum())) {
        patch->addToNet(dr_net);
        return;
      }
    }
  }
}

void FlexGCWorker::Impl::checkMetalShape_main(gcPin* pin, bool allow_patching)
{
  auto poly = pin->getPolygon();
  auto layerNum = poly->getLayerNum();
  auto net = poly->getNet();

  // min width
  std::vector<gtl::rectangle_data<frCoord>> rects;
  gtl::polygon_90_set_data<frCoord> polySet;
  {
    using boost::polygon::operators::operator+=;
    polySet += *poly;
  }
  polySet.get_rectangles(rects, gtl::HORIZONTAL);
  for (auto& rect : rects) {
    checkMetalShape_minWidth(rect, layerNum, net, true);
  }
  rects.clear();
  polySet.get_rectangles(rects, gtl::VERTICAL);
  for (auto& rect : rects) {
    checkMetalShape_minWidth(rect, layerNum, net, false);
  }

  // min area
  checkMetalShape_minArea(pin, allow_patching);

  // min step
  checkMetalShape_minStep(pin);

  // lef58 min step
  checkMetalShape_lef58MinStep(pin);

  // rect only
  checkMetalShape_rectOnly(pin);

  // off grid
  checkMetalShape_offGrid(pin);

  // min hole
  checkMetalShape_minEnclosedArea(pin);

  // lef58 area
  checkMetalShape_lef58Area(pin, allow_patching);
}

void FlexGCWorker::Impl::prepareIndexShapes(bool allow_patching)
{
  using ShapeRules = DrcGeometryIndex::ShapeRules;
  index_shape_events_.clear();
  if (allow_patching || !drc_session_) {
    return;
  }
  auto& session = *drc_session_;
  if (!session.index_valid || getTech()->getManufacturingGrid() <= 0) {
    return;
  }
  const auto eligible = [&](int i, frLayer* layer) {
    if (layer->getType() != dbTechLayerType::ROUTING
        || (session.rectangle_counts.at(i) == 0
            && !session.indexed_metal_layers.contains(i))) {
      return false;
    }
    // The index does not implement these rules; a layer that has any of them
    // keeps all its shape checks in FlexGC.
    if (layer->getMinStepConstraint()
        || !layer->getLef58MinStepConstraints().empty()
        || layer->hasLef58AreaConstraint()
        || layer->getLef58RectOnlyConstraint()
        || !layer->getMinWidthConstraint() || !layer->getOffGridConstraint()) {
      return false;
    }
    auto* area = layer->getAreaConstraint();
    if (area && area->getMinArea() < 0) {
      return false;
    }
    bool valid = true;
    for (auto* hole : layer->getMinEnclosedAreaConstraints()) {
      valid &= hole->getArea() >= 0;
    }
    return valid;
  };
  std::vector<ShapeRules> layers;
  for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
       i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
       ++i) {
    auto* layer = getTech()->getLayer(i);
    if (eligible(i, layer)) {
      auto* area = layer->getAreaConstraint();
      const auto drc_box = getDrcBox(i);
      ShapeRules rules{
          .layer = static_cast<uint32_t>(i),
          .width_rule
          = static_cast<uint32_t>(layer->getMinWidthConstraint()->getId()),
          .grid_rule
          = static_cast<uint32_t>(layer->getOffGridConstraint()->getId()),
          .area_rule = area ? static_cast<uint32_t>(area->getId())
                            : DrcGeometryIndex::kNone,
          .min_area = area ? static_cast<uint32_t>(area->getMinArea()) : 0,
          .xl = drc_box.xMin(),
          .yl = drc_box.yMin(),
          .xh = drc_box.xMax(),
          .yh = drc_box.yMax(),
          .holes = {},
      };
      for (auto* hole : layer->getMinEnclosedAreaConstraints()) {
        rules.holes.push_back({
            .rule = static_cast<uint32_t>(hole->getId()),
            .min_area = static_cast<uint32_t>(hole->getArea()),
        });
      }
      layers.push_back(std::move(rules));
    }
  }
  if (layers.empty()) {
    return;
  }
  auto replies = session.geometry_index.shapeBatch(
      DrcGeometryIndex::kNone, ignoreMinArea_, layers);
  for (auto& reply : replies) {
    requireInvariant(reply.layer < getTech()->getLayers().size()
                         && !index_shape_events_.contains(reply.layer),
                     "shape reply for an unknown or repeated layer");
    if (!reply.fallback) {
      index_shape_events_.emplace(reply.layer, std::move(reply.events));
    }
  }
}

bool FlexGCWorker::Impl::consumeIndexShapes(frLayerNum layer)
{
  const auto found = index_shape_events_.find(layer);
  if (found == index_shape_events_.end()) {
    return false;
  }
  for (const auto& event : found->second) {
    requireInvariant(event.net < getNets().size(),
                     "shape event with an unknown net");
    auto* owner = getNets()[event.net]->getOwner();
    auto* con = getTech()->getConstraint(event.rule);
    auto* tech_layer = getTech()->getLayer(layer);
    bool bound = con
                 && (con == tech_layer->getMinWidthConstraint()
                     || con == tech_layer->getOffGridConstraint()
                     || con == tech_layer->getAreaConstraint());
    for (auto* hole : tech_layer->getMinEnclosedAreaConstraints()) {
      bound |= con == hole;
    }
    requireInvariant(bound, "shape event without a matching rule");
    const odb::Rect box(event.xl, event.yl, event.xh, event.yh);
    addIndexMarker(box,
                   layer,
                   con,
                   {.owner = owner, .box = box, .fixed = false},
                   {.owner = owner, .box = box, .fixed = false});
  }
  return true;
}

void FlexGCWorker::Impl::checkMetalShape(bool allow_patching)
{
  if (standalone_) {
    prepareIndexShapes(allow_patching);
  }
  if (targetNet_) {
    // layer --> net --> polygon
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      for (auto& pin : targetNet_->getPins(i)) {
        checkMetalShape_main(pin.get(), allow_patching);
      }
    }
  } else {
    // layer --> net --> polygon
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      if (standalone_ && consumeIndexShapes(i)) {
        continue;
      }
      // An indexed routing layer has no gcPins, so the loop below would
      // check nothing on it.
      requireInvariant(
          !standalone_ || !drc_session_
              || !drc_session_->indexed_metal_layers.contains(
                  static_cast<uint32_t>(i)),
          "shape check of an indexed routing layer left to FlexGC");
      for (auto& net : getNets()) {
        for (auto& pin : net->getPins(i)) {
          checkMetalShape_main(pin.get(), allow_patching);
        }
      }
    }
  }
}

frCoord FlexGCWorker::Impl::checkCutSpacing_getMaxSpcVal(
    frCutSpacingConstraint* con)
{
  frCoord maxSpcVal = 0;
  if (con) {
    maxSpcVal = con->getCutSpacing();
    if (con->isAdjacentCuts()) {
      maxSpcVal = std::max(maxSpcVal, con->getCutWithin());
    }
  }
  return maxSpcVal;
}

frCoord FlexGCWorker::Impl::checkLef58CutSpacing_getMaxSpcVal(
    frLef58CutSpacingConstraint* con)
{
  frCoord maxSpcVal = 0;
  if (con) {
    maxSpcVal = con->getCutSpacing();
    if (con->hasAdjacentCuts()) {
      maxSpcVal = std::max(maxSpcVal, con->getCutWithin());
    }
  }
  return maxSpcVal;
}

void FlexGCWorker::Impl::checkCutSpacing_short(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  // skip if different layer
  if (rect1->getLayerNum() != rect2->getLayerNum()) {
    return;
  }
  // skip fixed shape
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }

  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  marker->setConstraint(getTech()->getLayer(layerNum)->getShortConstraint());
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));

  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkCutSpacing_spc(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    frCutSpacingConstraint* con,
    frCoord prl)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  // skip if adjcut && except samepgnet, note that adj cut handled given only
  // rect1 outside this function
  if (con->isAdjacentCuts() && con->hasExceptSamePGNet() && net1 == net2
      && net1->getOwner()) {
    auto owner = net1->getOwner();
    switch (owner->typeId()) {
      case frcNet: {
        if (static_cast<frNet*>(owner)->getType().isSupply()) {
          return;
        }
        break;
      }
      case frcBTerm: {
        if (static_cast<frBTerm*>(owner)->getType().isSupply()) {
          return;
        }
        break;
      }
      case frcInstTerm: {
        if (static_cast<frInstTerm*>(owner)->getTerm()->getType().isSupply()) {
          return;
        }
        break;
      }
      default:
        break;
    }
  }
  if (con->isParallelOverlap()) {
    // skip if no parallel overlap
    if (prl <= 0) {
      return;
      // skip if parallel overlap but shares the same above/below metal
    }
    box_t queryBox;
    myBloat(markerRect, 0, queryBox);
    auto& workerRegionQuery = getWorkerRegionQuery();
    std::vector<rq_box_value_t<gcRect*>> result;
    auto secondLayerNum = rect1->getLayerNum() - 1;
    if (secondLayerNum >= getTech()->getBottomLayerNum()
        && secondLayerNum <= getTech()->getTopLayerNum()) {
      workerRegionQuery.queryMaxRectangle(queryBox, secondLayerNum, result);
    }
    secondLayerNum = rect1->getLayerNum() + 1;
    if (secondLayerNum >= getTech()->getBottomLayerNum()
        && secondLayerNum <= getTech()->getTopLayerNum()) {
      workerRegionQuery.queryMaxRectangle(queryBox, secondLayerNum, result);
    }
    for (auto& [objBox, objPtr] : result) {
      // TODO why isn't this auto-converted from odb::Rect to box_t?
      odb::Rect queryRect(queryBox.min_corner().get<0>(),
                          queryBox.min_corner().get<1>(),
                          queryBox.max_corner().get<0>(),
                          queryBox.max_corner().get<1>());
      if ((objPtr->getNet() == net1 || objPtr->getNet() == net2)
          && objBox.contains(queryRect)) {
        return;
      }
    }
  }
  // skip if not reaching area
  if (con->isArea() && gtl::area(*rect1) < con->getCutArea()
      && gtl::area(*rect2) < con->getCutArea()) {
    return;
  }

  // no violation if spacing satisfied
  frSquaredDistance reqSpcValSquare = con->getCutSpacing();
  reqSpcValSquare *= reqSpcValSquare;

  gtl::point_data<frCoord> center1, center2;
  gtl::center(center1, *rect1);
  gtl::center(center2, *rect2);
  frSquaredDistance distSquare = 0;
  if (con->hasCenterToCenter()) {
    distSquare = gtl::distance_squared(center1, center2);
  } else {
    distSquare = gtl::square_euclidean_distance(*rect1, *rect2);
  }
  if (distSquare >= reqSpcValSquare) {
    return;
  }
  // no violation if fixed shapes
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }

  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  marker->setConstraint(con);
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkCutSpacing_spc_diff_layer(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    frCutSpacingConstraint* con)
{
  // no violation if fixed shapes
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }

  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  if (con->hasStack() && con->hasSameNet() && net1 == net2) {
    if (gtl::contains(*rect1, *rect2) || gtl::contains(*rect2, *rect1)) {
      return;
    }
  }

  // no violation if spacing satisfied
  frSquaredDistance reqSpcValSquare = con->getCutSpacing();
  reqSpcValSquare *= reqSpcValSquare;

  gtl::point_data<frCoord> center1, center2;
  gtl::center(center1, *rect1);
  gtl::center(center2, *rect2);
  frSquaredDistance distSquare = 0;

  if (con->hasCenterToCenter()) {
    distSquare = gtl::distance_squared(center1, center2);
  } else {
    // if overlap, still calculate c2c
    if (gtl::intersects(*rect1, *rect2, false)) {
      distSquare = gtl::distance_squared(center1, center2);
    } else {
      distSquare = gtl::square_euclidean_distance(*rect1, *rect2);
    }
  }
  if (distSquare >= reqSpcValSquare) {
    return;
  }

  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  marker->setConstraint(con);
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkLef58CutSpacing_spc_parallelOverlap(
    gcRect* rect1,
    gcRect* rect2,
    frLef58CutSpacingConstraint* con,
    const gtl::rectangle_data<frCoord>& markerRect)
{
  // no violation if fixed shapes
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }

  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();

  auto prlX = gtl::delta(markerRect, gtl::HORIZONTAL);
  auto prlY = gtl::delta(markerRect, gtl::VERTICAL);
  frCoord prl = std::max(prlX, prlY);

  // skip if no parallel overlap
  if (prl <= 0) {
    return;
  }

  box_t queryBox;
  myBloat(markerRect, 0, queryBox);
  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  auto secondLayerNum = rect1->getLayerNum() - 1;
  if (secondLayerNum >= getTech()->getBottomLayerNum()
      && secondLayerNum <= getTech()->getTopLayerNum()) {
    workerRegionQuery.queryMaxRectangle(queryBox, secondLayerNum, result);
  }
  secondLayerNum = rect1->getLayerNum() + 1;
  if (secondLayerNum >= getTech()->getBottomLayerNum()
      && secondLayerNum <= getTech()->getTopLayerNum()) {
    workerRegionQuery.queryMaxRectangle(queryBox, secondLayerNum, result);
  }
  for (auto& [objBox, objPtr] : result) {
    // TODO why isn't this auto-converted from odb::Rect to box_t?
    odb::Rect queryRect(queryBox.min_corner().get<0>(),
                        queryBox.min_corner().get<1>(),
                        queryBox.max_corner().get<0>(),
                        queryBox.max_corner().get<1>());
    // skip if parallel overlap but shares the same above/below metal
    if ((objPtr->getNet() == net1 || objPtr->getNet() == net2)
        && objBox.contains(queryRect)) {
      return;
    }
  }

  // no violation if spacing satisfied
  frSquaredDistance reqSpcValSquare = con->getCutSpacing();
  reqSpcValSquare *= reqSpcValSquare;

  frSquaredDistance distSquare = 0;
  if (con->isCenterToCenter()) {
    gtl::point_data<frCoord> center1, center2;
    gtl::center(center1, *rect1);
    gtl::center(center2, *rect2);
    distSquare = gtl::distance_squared(center1, center2);
  } else {
    distSquare = gtl::square_euclidean_distance(*rect1, *rect2);
  }
  if (distSquare >= reqSpcValSquare) {
    return;
  }

  auto marker = std::make_unique<frMarker>();
  auto layerNum = rect1->getLayerNum();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  marker->setConstraint(con);
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));
  addMarker(std::move(marker));
}

// check LEF58 SPACING constraint for cut layer
// rect1 ==  victim, rect2 == aggressor
void FlexGCWorker::Impl::checkLef58CutSpacing_main(
    gcRect* rect1,
    gcRect* rect2,
    frLef58CutSpacingConstraint* con)
{
  // skip if same obj
  if (rect1 == rect2) {
    return;
  }
  // skip if con is same net rule but the two objs are diff net
  if (con->isSameNet() && rect1->getNet() != rect2->getNet()) {
    return;
  }

  gtl::rectangle_data<frCoord> markerRect(*rect1);
  gtl::generalized_intersect(markerRect, *rect2);

  if (con->hasSecondLayer()) {
    checkLef58CutSpacing_spc_layer(rect1, rect2, markerRect, con);
  } else if (con->hasAdjacentCuts()) {
    checkLef58CutSpacing_spc_adjCut(rect1, rect2, markerRect, con);
  } else if (con->isParallelOverlap()) {
    checkLef58CutSpacing_spc_parallelOverlap(rect1, rect2, con, markerRect);
  } else {
    logger_->warn(
        DRT, 44, "Unsupported LEF58_SPACING rule for cut layer, skipped.");
  }
}

bool FlexGCWorker::Impl::checkLef58CutSpacing_spc_hasAdjCuts(
    gcRect* rect,
    frLef58CutSpacingConstraint* con)
{
  auto layerNum = rect->getLayerNum();
  auto layer = getTech()->getLayer(layerNum);

  auto conCutClassIdx = con->getCutClassIdx();

  frSquaredDistance cutWithinSquare = con->getCutWithin();
  box_t queryBox;
  myBloat(*rect, cutWithinSquare, queryBox);
  cutWithinSquare *= cutWithinSquare;
  frSquaredDistance cutWithin1Square = 0;
  if (con->hasTwoCutWithin()) {
    cutWithin1Square = con->getCutWithin1();
    cutWithin1Square *= cutWithin1Square;
  }
  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  int reqNumCut = con->getAdjacentCuts();
  int cnt = -1;
  gtl::point_data<frCoord> center1, center2;
  gtl::center(center1, *rect);
  // count adj cuts
  for (auto& [objBox, ptr] : result) {
    frSquaredDistance distSquare = 0;
    if (con->isCenterToCenter()) {
      gtl::center(center2, *ptr);
      distSquare = gtl::distance_squared(center1, center2);
    } else {
      distSquare = gtl::square_euclidean_distance(*rect, *ptr);
    }
    if (distSquare >= cutWithinSquare) {
      continue;
    }
    if (con->hasTwoCutWithin() && ptr != rect
        && distSquare < cutWithin1Square) {
      continue;
    }

    auto cutClassIdx = layer->getCutClassIdx(ptr->width(), ptr->length());
    if (cutClassIdx == conCutClassIdx) {
      if (con->isNoPrl()) {
        bool no_prl = (objBox.xMin() >= gtl::xh(*rect)
                       || objBox.xMax() <= gtl::xl(*rect))
                      && (objBox.yMin() >= gtl::yh(*rect)
                          || objBox.yMax() <= gtl::yl(*rect));
        // increment cnt when distSquare == 0 to account the current cut being
        // evaluated
        if (no_prl || distSquare == 0) {
          cnt++;
        }
      } else {
        cnt++;
      }
    }
  }
  return cnt >= reqNumCut;
}

bool FlexGCWorker::Impl::checkLef58CutSpacing_spc_hasTwoCuts(
    gcRect* rect1,
    gcRect* rect2,
    frLef58CutSpacingConstraint* con)
{
  return checkLef58CutSpacing_spc_hasTwoCuts_helper(rect1, con)
         && checkLef58CutSpacing_spc_hasTwoCuts_helper(rect2, con);
}

bool FlexGCWorker::Impl::checkLef58CutSpacing_spc_hasTwoCuts_helper(
    gcRect* rect,
    frLef58CutSpacingConstraint* con)
{
  auto layerNum = rect->getLayerNum();
  auto layer = getTech()->getLayer(layerNum);

  auto conCutClassIdx = con->getCutClassIdx();

  frSquaredDistance cutWithinSquare = con->getCutWithin();
  box_t queryBox;
  myBloat(*rect, cutWithinSquare, queryBox);
  cutWithinSquare *= cutWithinSquare;
  frSquaredDistance cutWithin1Square = 0;
  if (con->hasTwoCutWithin()) {
    cutWithin1Square = con->getCutWithin1();
    cutWithin1Square *= cutWithin1Square;
  }
  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  int reqNumCut = con->getTwoCuts();
  int cnt = -1;
  gtl::point_data<frCoord> center1, center2;
  gtl::center(center1, *rect);
  // count adj cuts
  for (auto& [objBox, ptr] : result) {
    frSquaredDistance distSquare = 0;
    if (con->isCenterToCenter()) {
      gtl::center(center2, *ptr);
      distSquare = gtl::distance_squared(center1, center2);
    } else {
      distSquare = gtl::square_euclidean_distance(*rect, *ptr);
    }
    if (distSquare >= cutWithinSquare) {
      continue;
    }
    if (con->hasTwoCutWithin() && ptr != rect
        && distSquare < cutWithin1Square) {
      continue;
    }

    auto cutClassIdx = layer->getCutClassIdx(ptr->width(), ptr->length());
    if (cutClassIdx == conCutClassIdx) {
      cnt++;
    }
  }

  return cnt >= reqNumCut;
}

// only supports the TWOCUTS syntax, not full rule support
void FlexGCWorker::Impl::checkLef58CutSpacing_spc_adjCut(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    frLef58CutSpacingConstraint* con)
{
  auto layerNum = rect1->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();

  bool isSkip = true;
  if (checkLef58CutSpacing_spc_hasAdjCuts(rect1, con)) {
    isSkip = false;
  }
  if (con->hasTwoCuts()
      && checkLef58CutSpacing_spc_hasTwoCuts(rect1, rect2, con)) {
    isSkip = false;
  }
  // skip only when neither adjCuts nor twoCuts is satisfied
  if (isSkip) {
    return;
  }

  frSquaredDistance reqSpcValSquare = con->getCutSpacing();
  reqSpcValSquare *= reqSpcValSquare;

  gtl::point_data<frCoord> center1, center2;
  gtl::center(center1, *rect1);
  gtl::center(center2, *rect2);
  frSquaredDistance distSquare = 0;
  if (con->isCenterToCenter()) {
    distSquare = gtl::distance_squared(center1, center2);
  } else {
    distSquare = gtl::square_euclidean_distance(*rect1, *rect2);
  }
  if (distSquare >= reqSpcValSquare) {
    return;
  }
  // no violation if fixed shapes
  if (rect1->isFixed() && rect2->isFixed()) {
    return;
  }

  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(layerNum);
  marker->setConstraint(con);
  marker->addSrc(net1->getOwner());
  marker->addVictim(net1->getOwner(),
                    std::make_tuple(rect1->getLayerNum(),
                                    odb::Rect(gtl::xl(*rect1),
                                              gtl::yl(*rect1),
                                              gtl::xh(*rect1),
                                              gtl::yh(*rect1)),
                                    rect1->isFixed()));
  marker->addSrc(net2->getOwner());
  marker->addAggressor(net2->getOwner(),
                       std::make_tuple(rect2->getLayerNum(),
                                       odb::Rect(gtl::xl(*rect2),
                                                 gtl::yl(*rect2),
                                                 gtl::xh(*rect2),
                                                 gtl::yh(*rect2)),
                                       rect2->isFixed()));
  addMarker(std::move(marker));
}

// only supports a subset of the rule syntax, not full rule support
void FlexGCWorker::Impl::checkLef58CutSpacing_spc_layer(
    gcRect* rect1,
    gcRect* rect2,
    const gtl::rectangle_data<frCoord>& markerRect,
    frLef58CutSpacingConstraint* con)
{
  auto layerNum = rect1->getLayerNum();
  auto secondLayerNum = rect2->getLayerNum();
  auto net1 = rect1->getNet();
  auto net2 = rect2->getNet();
  auto reqSpcVal = con->getCutSpacing();
  frSquaredDistance reqSpcValSquare = (frSquaredDistance) reqSpcVal * reqSpcVal;

  // start checking
  if (con->hasCutClass()) {
    auto conCutClassIdx = con->getCutClassIdx();
    auto cutClassIdx = getTech()->getLayer(layerNum)->getCutClassIdx(
        rect1->width(), rect1->length());
    if (cutClassIdx != conCutClassIdx) {
      return;
    }

    if (con->isConcaveCorner()) {
      // skip if rect2 does not contains rect1
      if (!gtl::contains(*rect2, *rect1)) {
        return;
      }
      // query segment corner using the rect, not efficient, but code is cleaner
      box_t queryBox(point_t(gtl::xl(*rect2), gtl::yl(*rect2)),
                     point_t(gtl::xh(*rect2), gtl::yh(*rect2)));
      std::vector<std::pair<segment_t, gcSegment*>> results;
      auto& workerRegionQuery = getWorkerRegionQuery();
      workerRegionQuery.queryPolygonEdge(queryBox, secondLayerNum, results);
      for (auto& [boostSeg, gcSeg] : results) {
        auto corner = gcSeg->getLowCorner();
        if (corner->getType() != frCornerTypeEnum::CONCAVE) {
          continue;
        }
        // exclude non-rect-boundary case
        if ((corner->x() != gtl::xl(*rect2) && corner->x() != gtl::xh(*rect2))
            && (corner->y() != gtl::yl(*rect2)
                && corner->y() != gtl::yh(*rect2))) {
          continue;
        }
        gtl::rectangle_data<frCoord> markerRect(
            corner->x(), corner->y(), corner->x(), corner->y());
        gtl::generalized_intersect(markerRect, *rect1);

        frSquaredDistance distSquare = 0;
        if (con->isCenterToCenter()) {
          gtl::point_data<frCoord> center1;
          gtl::center(center1, *rect1);
          distSquare
              = gtl::distance_squared(center1, corner->getNextEdge()->low());
        } else {
          distSquare = gtl::square_euclidean_distance(
              *rect1, corner->getNextEdge()->low());
        }
        if (distSquare >= reqSpcValSquare) {
          continue;
        }

        if (rect1->isFixed() && corner->isFixed()) {
          continue;
        }
        // this should only happen between samenet
        auto marker = std::make_unique<frMarker>();
        odb::Rect box(gtl::xl(markerRect),
                      gtl::yl(markerRect),
                      gtl::xh(markerRect),
                      gtl::yh(markerRect));
        marker->setBBox(box);
        marker->setLayerNum(layerNum);
        marker->setConstraint(con);
        marker->addSrc(net1->getOwner());
        marker->addVictim(net1->getOwner(),
                          std::make_tuple(layerNum,
                                          odb::Rect(gtl::xl(*rect1),
                                                    gtl::yl(*rect1),
                                                    gtl::xh(*rect1),
                                                    gtl::yh(*rect1)),
                                          rect1->isFixed()));
        marker->addSrc(net2->getOwner());
        marker->addAggressor(
            net2->getOwner(),
            std::make_tuple(
                secondLayerNum,
                odb::Rect(corner->x(), corner->y(), corner->x(), corner->y()),
                corner->isFixed()));
        addMarker(std::move(marker));
      }
    } else if (con->hasNonEolConvexCorner()) {
      // skip if rect2 does not contains rect1
      if (!gtl::contains(*rect2, *rect1)) {
        return;
      }
      // query segment corner using the rect, not efficient, but code is cleaner
      box_t queryBox(point_t(gtl::xl(*rect2), gtl::yl(*rect2)),
                     point_t(gtl::xh(*rect2), gtl::yh(*rect2)));
      std::vector<std::pair<segment_t, gcSegment*>> results;
      auto& workerRegionQuery = getWorkerRegionQuery();
      workerRegionQuery.queryPolygonEdge(queryBox, secondLayerNum, results);
      for (auto& [boostSeg, gcSeg] : results) {
        auto corner = gcSeg->getLowCorner();
        if (corner->getType() != frCornerTypeEnum::CONVEX) {
          continue;
        }

        // skip for EOL corner
        bool isPrevEdgeEOL = false;
        bool isNextEdgeEOL = false;

        // check curr and prev form an EOL edge
        if (corner->getPrevCorner()->getType() == frCornerTypeEnum::CONVEX) {
          if (con->hasMinLength()) {
            // not EOL if minLength is not satisfied
            isPrevEdgeEOL
                = gtl::length(*(corner->getNextEdge())) >= con->getMinLength()
                  && gtl::length(*(corner->getPrevCorner()->getPrevEdge()))
                         >= con->getMinLength();
          } else {
            isPrevEdgeEOL = true;
          }
        } else {
          isPrevEdgeEOL = false;
        }
        // check curr and next form an EOL edge
        if (corner->getNextCorner()->getType() == frCornerTypeEnum::CONVEX) {
          if (con->hasMinLength()) {
            // not EOL if minLength is not satisfied
            isNextEdgeEOL
                = gtl::length(*(corner->getPrevEdge())) >= con->getMinLength()
                  && gtl::length(*(corner->getNextCorner()->getNextEdge()))
                         >= con->getMinLength();
          } else {
            isNextEdgeEOL = true;
          }
        } else {
          isNextEdgeEOL = false;
        }

        if (isPrevEdgeEOL
            && gtl::length(*(corner->getPrevEdge())) < con->getEolWidth()) {
          continue;
        }
        if (isNextEdgeEOL
            && gtl::length(*(corner->getNextEdge())) < con->getEolWidth()) {
          continue;
        }

        // start checking
        gtl::rectangle_data<frCoord> markerRect(
            corner->x(), corner->y(), corner->x(), corner->y());
        gtl::generalized_intersect(markerRect, *rect1);

        auto dx = gtl::delta(markerRect, gtl::HORIZONTAL);
        auto dy = gtl::delta(markerRect, gtl::VERTICAL);

        auto edgeX = reqSpcVal;
        auto edgeY = reqSpcVal;
        if (corner->getNextEdge()->getDir() == frDirEnum::N
            || corner->getNextEdge()->getDir() == frDirEnum::S) {
          edgeX = std::min(edgeX, int(gtl::length(*(corner->getPrevEdge()))));
          edgeY = std::min(edgeY, int(gtl::length(*(corner->getNextEdge()))));
        } else {
          edgeX = std::min(edgeX, int(gtl::length(*(corner->getNextEdge()))));
          edgeY = std::min(edgeY, int(gtl::length(*(corner->getPrevEdge()))));
        }
        // outside of keepout zone
        if (edgeX * dy + edgeY * dx >= static_cast<uint64_t>(edgeX) * edgeY) {
          continue;
        }

        if (rect1->isFixed() && corner->isFixed()) {
          continue;
        }

        // this should only happen between samenet
        auto marker = std::make_unique<frMarker>();
        odb::Rect box(gtl::xl(markerRect),
                      gtl::yl(markerRect),
                      gtl::xh(markerRect),
                      gtl::yh(markerRect));
        marker->setBBox(box);
        marker->setLayerNum(layerNum);
        marker->setConstraint(con);
        marker->addSrc(net1->getOwner());
        marker->addVictim(net1->getOwner(),
                          std::make_tuple(layerNum,
                                          odb::Rect(gtl::xl(*rect1),
                                                    gtl::yl(*rect1),
                                                    gtl::xh(*rect1),
                                                    gtl::yh(*rect1)),
                                          rect1->isFixed()));
        marker->addSrc(net2->getOwner());
        marker->addAggressor(
            net2->getOwner(),
            std::make_tuple(
                secondLayerNum,
                odb::Rect(corner->x(), corner->y(), corner->x(), corner->y()),
                corner->isFixed()));
        addMarker(std::move(marker));
      }
    }
  }
}

// check short for every spacing rule except layer
void FlexGCWorker::Impl::checkCutSpacing_main(gcRect* ptr1,
                                              gcRect* ptr2,
                                              frCutSpacingConstraint* con)
{
  // skip if same obj
  if (ptr1 == ptr2) {
    return;
  }
  // skip if con is not same net rule, but layer has same net rule and are same
  // net
  // TODO: filter the rule upfront
  if (!con->hasSameNet() && ptr1->getNet() == ptr2->getNet()) {
    // same layer same net
    if (!(con->hasSecondLayer())) {
      if (getTech()->getLayer(ptr1->getLayerNum())->hasCutSpacing(true)) {
        return;
      }
      // diff layer same net
    } else {
      if (getTech()
              ->getLayer(ptr1->getLayerNum())
              ->hasInterLayerCutSpacing(con->getSecondLayerNum(), true)) {
        return;
      }
    }
  }

  gtl::rectangle_data<frCoord> markerRect(*ptr1);
  auto distX = gtl::euclidean_distance(markerRect, *ptr2, gtl::HORIZONTAL);
  auto distY = gtl::euclidean_distance(markerRect, *ptr2, gtl::VERTICAL);

  gtl::generalized_intersect(markerRect, *ptr2);
  auto prlX = gtl::delta(markerRect, gtl::HORIZONTAL);
  auto prlY = gtl::delta(markerRect, gtl::VERTICAL);

  if (distX) {
    prlX = -prlX;
  }
  if (distY) {
    prlY = -prlY;
  }

  if (ptr1->getLayerNum() == ptr2->getLayerNum()) {
    // CShort
    if (distX == 0 && distY == 0) {
      checkCutSpacing_short(ptr1, ptr2, markerRect);
      // same-layer CutSpc
    } else {
      checkCutSpacing_spc(ptr1, ptr2, markerRect, con, std::max(prlX, prlY));
    }
  } else {
    // diff-layer CutSpc
    checkCutSpacing_spc_diff_layer(ptr1, ptr2, markerRect, con);
  }
}

bool FlexGCWorker::Impl::checkCutSpacing_main_hasAdjCuts(
    gcRect* rect,
    frCutSpacingConstraint* con)
{
  // no adj cut rule, must proceed checking
  if (!con->isAdjacentCuts()) {
    return true;
  }
  auto layerNum = rect->getLayerNum();
  auto layer = getTech()->getLayer(layerNum);

  // rect is obs larger than min. size cut, must check against cutWithin
  if (rect->getNet()->isBlockage() && rect->width() > int(layer->getWidth())) {
    return true;
  }

  frSquaredDistance cutWithinSquare = con->getCutWithin();
  box_t queryBox;
  myBloat(*rect, cutWithinSquare, queryBox);
  cutWithinSquare *= cutWithinSquare;
  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  int reqNumCut = con->getAdjacentCuts();
  int cnt = -1;
  gtl::point_data<frCoord> center1, center2;
  gtl::center(center1, *rect);
  // count adj cuts
  for (auto& [objBox, ptr] : result) {
    frSquaredDistance distSquare = 0;
    if (con->hasCenterToCenter()) {
      gtl::center(center2, *ptr);
      distSquare = gtl::distance_squared(center1, center2);
    } else {
      distSquare = gtl::square_euclidean_distance(*rect, *ptr);
    }
    if (distSquare >= cutWithinSquare) {
      continue;
    }
    // if target is a cut blockage shape larger than min. size, assume it is a
    // blockage from MACRO
    if (ptr->getNet()->isBlockage() && ptr->width() > int(layer->getWidth())) {
      cnt += reqNumCut;
    } else {
      cnt++;
    }
  }
  return cnt >= reqNumCut;
}

void FlexGCWorker::Impl::checkLef58CutSpacing_main(
    gcRect* rect,
    frLef58CutSpacingConstraint* con,
    bool skipDiffNet)
{
  auto layerNum = rect->getLayerNum();
  auto maxSpcVal = checkLef58CutSpacing_getMaxSpcVal(con);
  box_t queryBox;
  myBloat(*rect, maxSpcVal, queryBox);

  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  if (con->hasSecondLayer()) {
    workerRegionQuery.queryMaxRectangle(
        queryBox, con->getSecondLayerNum(), result);
  } else {
    workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  }

  for (auto& [objBox, ptr] : result) {
    if (skipDiffNet && rect->getNet() != ptr->getNet()) {
      continue;
    }
    checkLef58CutSpacing_main(rect, ptr, con);
  }
}

void FlexGCWorker::Impl::checkCutSpacing_main(gcRect* rect,
                                              frCutSpacingConstraint* con)
{
  if (standalone_ && consumeIndexCut(rect, con)) {
    return;
  }
  auto layerNum = rect->getLayerNum();
  auto maxSpcVal = checkCutSpacing_getMaxSpcVal(con);
  box_t queryBox;
  myBloat(*rect, maxSpcVal, queryBox);

  // skip if adjcut not satisfied
  if (!checkCutSpacing_main_hasAdjCuts(rect, con)) {
    return;
  }

  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  if (con->hasSecondLayer()) {
    workerRegionQuery.queryMaxRectangle(
        queryBox, con->getSecondLayerNum(), result);
  } else {
    workerRegionQuery.queryMaxRectangle(queryBox, layerNum, result);
  }
  // Short, metSpc, NSMetal here
  for (auto& [objBox, ptr] : result) {
    if (con->hasSecondLayer()) {
      if (rect->getNet() != ptr->getNet()
          || con->getSameNetConstraint() == nullptr) {
        checkCutSpacing_main(rect, ptr, con);
      } else {
        if (con->getSameNetConstraint()) {
          checkCutSpacing_main(rect, ptr, con->getSameNetConstraint());
        }
      }
    } else {
      checkCutSpacing_main(rect, ptr, con);
    }
  }
}

void FlexGCWorker::Impl::checkCutSpacing_main(gcRect* rect)
{
  auto layerNum = rect->getLayerNum();
  auto layer = getTech()->getLayer(layerNum);
  // CShort
  // diff net same layer
  for (auto con : layer->getCutSpacing(false)) {
    checkCutSpacing_main(rect, con);
  }
  // same net same layer
  for (auto con : layer->getCutSpacing(true)) {
    checkCutSpacing_main(rect, con);
  }
  // diff net diff layer
  for (auto con : layer->getInterLayerCutSpacingConstraint(false)) {
    if (con) {
      checkCutSpacing_main(rect, con);
    }
  }

  // LEF58_SPACING for cut layer
  bool skipDiffNet = false;
  // samenet rule
  for (auto con : layer->getLef58CutSpacingConstraints(true)) {
    // skipSameNet if same-net rule exists
    skipDiffNet = true;
    checkLef58CutSpacing_main(rect, con, false);
  }
  // diffnet rule
  for (auto con : layer->getLef58CutSpacingConstraints(false)) {
    checkLef58CutSpacing_main(rect, con, skipDiffNet);
  }

  for (auto con : layer->getKeepOutZoneConstraints()) {
    checKeepOutZone_main(rect, con);
  }

  // LEF58_SPACINGTABLE
  if (layer->hasLef58SameMetalCutSpcTblConstraint()) {
    checkLef58CutSpacingTbl(rect,
                            layer->getLef58SameMetalCutSpcTblConstraint());
  }
  if (layer->hasLef58SameNetCutSpcTblConstraint()) {
    checkLef58CutSpacingTbl(rect, layer->getLef58SameNetCutSpcTblConstraint());
  }
  if (layer->hasLef58DiffNetCutSpcTblConstraint()) {
    checkLef58CutSpacingTbl(rect, layer->getLef58DiffNetCutSpcTblConstraint());
  }
  if (layer->hasLef58SameNetInterCutSpcTblConstraint()) {
    checkLef58CutSpacingTbl(rect,
                            layer->getLef58SameNetInterCutSpcTblConstraint());
  }
  if (layer->hasLef58SameMetalInterCutSpcTblConstraint()) {
    checkLef58CutSpacingTbl(rect,
                            layer->getLef58SameMetalInterCutSpcTblConstraint());
  }
  if (layer->hasLef58DefaultInterCutSpcTblConstraint()) {
    checkLef58CutSpacingTbl(rect,
                            layer->getLef58DefaultInterCutSpcTblConstraint());
  }
  if (layer->getLayerNum() + 2 < router_cfg_->TOP_ROUTING_LAYER
      && layer->getLayerNum() + 2 < getTech()->getLayers().size()) {
    auto aboveLayer = getTech()->getLayer(layer->getLayerNum() + 2);
    if (aboveLayer->hasLef58SameNetInterCutSpcTblConstraint()) {
      checkLef58CutSpacingTbl(
          rect, aboveLayer->getLef58SameNetInterCutSpcTblConstraint());
    }
    if (aboveLayer->hasLef58SameMetalInterCutSpcTblConstraint()) {
      checkLef58CutSpacingTbl(
          rect, aboveLayer->getLef58SameMetalInterCutSpcTblConstraint());
    }
    if (aboveLayer->hasLef58DefaultInterCutSpcTblConstraint()) {
      checkLef58CutSpacingTbl(
          rect, aboveLayer->getLef58DefaultInterCutSpcTblConstraint());
    }
  }
  if (layer->hasOrthSpacingTableConstraint()) {
    checkCutSpacingTableOrthogonal(rect);
  }
}

bool FlexGCWorker::Impl::consumeIndexCut(gcRect* a, frCutSpacingConstraint* con)
{
  if (!drc_session_ || !getWorkerRegionQuery().indexQueriesActive()) {
    return false;
  }
  auto& session = *drc_session_;
  const auto id = session.rectangle_ids.at(a);
  const auto found = session.cut_events.find({id, con});
  if (found == session.cut_events.end()) {
    return false;
  }
  for (const auto& event : found->second) {
    const auto kind = event.kind;
    const auto target = event.target;
    requireInvariant(target < session.rectangle_handles.size()
                         && session.rectangle_handles[target],
                     "cut event with an unknown rectangle");
    auto* b = session.rectangle_handles[target];
    if (kind == CutPairKind::kUseExistingCheck) {
      checkCutSpacing_main(a, b, con);
    } else {
      // The index already found the violation; build only its marker.
      gtl::rectangle_data<frCoord> box(*a);
      gtl::generalized_intersect(box, *b);
      const auto layer = a->getLayerNum();
      addIndexMarker(
          odb::Rect(gtl::xl(box), gtl::yl(box), gtl::xh(box), gtl::yh(box)),
          layer,
          cutPairConstraint(getTech()->getLayer(layer), kind, con),
          indexMarkerSide(a),
          indexMarkerSide(b));
    }
  }
  session.cut_events.erase(found);
  return true;
}

void FlexGCWorker::Impl::checkIndexedCutLayer(frLayerNum layer)
{
  using Rect = DrcGeometryIndex::Rect;
  auto& session = *drc_session_;
  const auto reply = session.geometry_index.indexedCutLayer(
      static_cast<uint32_t>(layer), DrcGeometryIndex::kNone);
  for (const auto& e : reply.events) {
    const auto rule = e.rule;
    const auto kind = e.kind;
    requireInvariant(
        (kind == CutPairKind::kShort || kind == CutPairKind::kSpacing)
            && e.a.net < getNets().size() && e.b.net < getNets().size(),
        "indexed cut event with an unknown kind or net");
    auto* con = getTech()->getConstraint(rule);
    requireInvariant(
        con && con->typeId() == frConstraintTypeEnum::frcCutSpacingConstraint,
        "indexed cut event without a cut spacing constraint");
    const auto& rules = session.indexed_cut_layers.at(layer);
    requireInvariant(std::ranges::find(rules, con) != rules.end(),
                     "indexed cut event with a rule not on the layer");
    Rect a(e.a.xl, e.a.yl, e.a.xh, e.a.yh);
    Rect b(e.b.xl, e.b.yl, e.b.xh, e.b.yh);
    auto* owner_a = getNets()[e.a.net]->getOwner();
    auto* owner_b = getNets()[e.b.net]->getOwner();
    Rect box(a);
    gtl::generalized_intersect(box, b);
    addIndexMarker(
        odb::Rect(gtl::xl(box), gtl::yl(box), gtl::xh(box), gtl::yh(box)),
        layer,
        cutPairConstraint(getTech()->getLayer(layer), kind, con),
        {.owner = owner_a, .box = pairSideBox(e.a), .fixed = e.a.fixed},
        {.owner = owner_b, .box = pairSideBox(e.b), .fixed = e.b.fixed});
  }
}

void FlexGCWorker::Impl::flushCutQueries(DrcTileSession& session,
                                         std::vector<gcRect*>& pending)
{
  if (pending.empty()) {
    return;
  }
  std::vector<DrcTileSession::QueryKey> queries;
  std::vector<DrcGeometryIndex::CutTask> cut_tasks;
  std::vector<DrcTileSession::CutKey> cut_keys;
  auto offer = [&](gcRect* rect, frLayerNum layer, frCoord spacing) {
    box_t box;
    myBloat(*rect, spacing, box);
    queries.push_back({
        layer,
        bg::get<0, 0>(box),
        bg::get<0, 1>(box),
        bg::get<1, 0>(box),
        bg::get<1, 1>(box),
    });
  };
  for (auto* rect : pending) {
    const auto layerNum = rect->getLayerNum();
    const auto* layer = getTech()->getLayer(layerNum);
    auto regular = [&](frCutSpacingConstraint* con) {
      if (!con) {
        return;
      }
      if (session.offerCut(rect, con, getTech(), cut_tasks, cut_keys)) {
        return;
      }
      if (con->isAdjacentCuts()
          && (!rect->getNet()->isBlockage()
              || rect->width() <= static_cast<int>(layer->getWidth()))) {
        offer(rect, layerNum, con->getCutWithin());
      }
      offer(rect,
            con->hasSecondLayer() ? con->getSecondLayerNum() : layerNum,
            checkCutSpacing_getMaxSpcVal(con));
    };
    for (bool same : {false, true}) {
      for (auto* con : layer->getCutSpacing(same)) {
        regular(con);
      }
    }
    for (auto* con : layer->getInterLayerCutSpacingConstraint(false)) {
      regular(con);
    }
    for (bool same : {true, false}) {
      for (auto* con : layer->getLef58CutSpacingConstraints(same)) {
        offer(rect,
              con->hasSecondLayer() ? con->getSecondLayerNum() : layerNum,
              checkLef58CutSpacing_getMaxSpcVal(con));
      }
    }
  }
  session.prepareCuts(cut_tasks, cut_keys);
  session.prefetchRectangles(queries);
  // Only query answers are prepared early. Rules and markers keep FlexGC's
  // order.
  for (auto* rect : pending) {
    checkCutSpacing_main(rect);
    checkLef58Enclosure_main(rect);
  }
  session.clearPrefetch();
  pending.clear();
}

void FlexGCWorker::Impl::enqueueCutNet(DrcTileSession& session,
                                       int layer,
                                       gcNet* net,
                                       std::vector<gcRect*>& pending)
{
  // Cut rectangles whose queries are prepared together, as for metal
  // spacing (kMetalQueryBatchTasks).
  constexpr size_t kCutQueryBatchRects = 64;
  for (const auto& pin : net->getPins(layer)) {
    for (const auto& rect : pin->getMaxRectangles()) {
      pending.push_back(rect.get());
      if (pending.size() == kCutQueryBatchRects) {
        flushCutQueries(session, pending);
      }
    }
  }
}

bool FlexGCWorker::Impl::checkCutSpacingBatched()
{
  if (!getWorkerRegionQuery().indexQueriesActive()) {
    return false;
  }
  auto& session = *drc_session_;
  std::vector<gcRect*> pending;
  for (int layer = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
       layer <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
       ++layer) {
    if (getTech()->getLayer(layer)->getType() == dbTechLayerType::CUT
        && !session.indexed_cut_layers.contains(layer)) {
      for (const auto& net : getNets()) {
        enqueueCutNet(session, layer, net.get(), pending);
      }
      flushCutQueries(session, pending);
    }
  }
  return true;
}

void FlexGCWorker::Impl::checkCutSpacing()
{
  if (standalone_ && drc_session_) {
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         ++i) {
      if (drc_session_->indexed_cut_layers.contains(i)) {
        checkIndexedCutLayer(i);
      }
    }
  }
  if (standalone_ && checkCutSpacingBatched()) {
    return;
  }
  if (targetNet_) {
    // layer --> net --> polygon --> maxrect
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::CUT) {
        continue;
      }
      for (auto& pin : targetNet_->getPins(i)) {
        for (auto& maxrect : pin->getMaxRectangles()) {
          checkCutSpacing_main(maxrect.get());
          checkLef58Enclosure_main(maxrect.get());
        }
      }
    }
  } else {
    // layer --> net --> polygon --> maxrect
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      if (standalone_ && drc_session_
          && drc_session_->indexed_cut_layers.contains(i)) {
        continue;
      }
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::CUT) {
        continue;
      }
      for (auto& net : getNets()) {
        for (auto& pin : net->getPins(i)) {
          for (auto& maxrect : pin->getMaxRectangles()) {
            checkCutSpacing_main(maxrect.get());
            checkLef58Enclosure_main(maxrect.get());
          }
        }
      }
    }
  }
}

void FlexGCWorker::Impl::patchMetalShape()
{
  patchMetalShape_minStep();

  checkMetalCornerSpacing();
  patchMetalShape_cornerSpacing();

  clearMarkers();
}

void FlexGCWorker::Impl::patchMetalShape_cornerSpacing()
{
  std::vector<drConnFig*> results;
  for (auto& marker : markers_) {
    results.clear();
    if (!marker->getConstraint()
        || marker->getConstraint()->typeId()
               != frConstraintTypeEnum::frcLef58CornerSpacingConstraint) {
      continue;
    }
    const auto lNum = marker->getLayerNum();
    const auto layer = tech_->getLayer(lNum);

    odb::Point origin;
    odb::Rect fig_bbox;
    drNet* net = nullptr;
    odb::Rect markerBBox = marker->getBBox();
    getRouteContext()->queryRouteObjs(markerBBox, lNum, results);
    auto& sourceNets = marker->getSrcs();
    const odb::Rect routeBox = getRouteContext()->getRouteBox();
    drConnFig* obj = nullptr;
    for (auto connFig : results) {
      net = connFig->getNet();
      if (sourceNets.find(net->getFrNet()) == sourceNets.end()) {
        continue;
      }
      if (targetNet_ && net->getFrNet() != targetNet_->getFrNet()) {
        continue;
      }
      if (targetDRNet_ && net != targetDRNet_) {
        continue;
      }
      if (connFig->typeId() == drcVia) {
        auto via = static_cast<drVia*>(connFig);
        if (routeBox.intersects(via->getOrigin())) {
          origin = via->getOrigin();
          if (via->getViaDef()->getLayer1Num() == lNum) {
            fig_bbox = via->getLayer1BBox();
          } else {
            fig_bbox = via->getLayer2BBox();
          }
          obj = connFig;
          break;
        }
      } else if (connFig->typeId() == drcPathSeg) {
        auto seg = static_cast<drPathSeg*>(connFig);
        // Pick nearest of begin/end points
        const auto [bp, ep] = seg->getPoints();
        auto dist_bp
            = odb::Point::manhattanDistance(markerBBox.closestPtInside(bp), bp);
        auto dist_ep
            = odb::Point::manhattanDistance(markerBBox.closestPtInside(ep), ep);
        auto tmpOrigin = (dist_bp < dist_ep) ? bp : ep;
        if (routeBox.intersects(tmpOrigin)) {
          origin = tmpOrigin;
          fig_bbox = seg->getBBox();
          obj = connFig;
          break;
        }
      } else if (connFig->typeId() == drcPatchWire) {
        auto patch = static_cast<drPatchWire*>(connFig);
        if (routeBox.intersects(patch->getOrigin())) {
          origin = patch->getOrigin();
          fig_bbox = patch->getBBox();
          obj = connFig;
        }
      }
    }

    if (!obj) {
      continue;
    }

    auto mgrid = tech_->getManufacturingGrid();
    if (layer->isHorizontal()) {
      markerBBox.set_ylo(fig_bbox.yMin());
      markerBBox.set_yhi(fig_bbox.yMax());
      if (fig_bbox.xMin() == markerBBox.xMax()) {
        markerBBox.set_xlo(markerBBox.xMin() - mgrid);
      } else {
        markerBBox.set_xhi(markerBBox.xMax() + mgrid);
      }
    } else {
      markerBBox.set_xlo(fig_bbox.xMin());
      markerBBox.set_xhi(fig_bbox.xMax());
      if (fig_bbox.yMin() == markerBBox.yMax()) {
        markerBBox.set_ylo(markerBBox.yMin() - mgrid);
      } else {
        markerBBox.set_yhi(markerBBox.yMax() + mgrid);
      }
    }
    net = obj->getNet();
    markerBBox.moveDelta(-origin.x(), -origin.y());
    auto patch = std::make_unique<drPatchWire>();
    patch->setLayerNum(lNum);
    patch->setOrigin(origin);
    patch->setOffsetBox(markerBBox);
    patch->addToNet(net);
    if (!gc_patch::isPatchValid(patch.get(),
                                getRouteContext()->getRouteBox())) {
      continue;
    }
    pwires_.push_back(std::move(patch));
  }
}

// Patch minStep markers for transition layers vias
void FlexGCWorker::Impl::patchMetalShape_minStep()
{
  std::vector<drConnFig*> results;
  for (auto& marker : markers_) {
    results.clear();
    if (!marker->getConstraint()
        || (marker->getConstraint()->typeId()
                != frConstraintTypeEnum::frcMinStepConstraint
            && marker->getConstraint()->typeId()
                   != frConstraintTypeEnum::frcLef58MinStepConstraint)) {
      continue;
    }
    auto lNum = marker->getLayerNum();
    auto layer = tech_->getLayer(lNum);
    if (!layer->hasVia2ViaMinStepViol()
        && !tech_->getLayer(lNum - 1)->hasLef58MaxSpacingConstraints()
        && (lNum + 1 >= tech_->getLayers().size()
            || !tech_->getLayer(lNum + 1)->hasLef58MaxSpacingConstraints())) {
      continue;
    }

    odb::Point origin;
    drNet* net = nullptr;
    odb::Rect markerBBox = marker->getBBox();
    if (markerBBox.maxDXDY() < (frCoord) layer->getWidth()) {
      continue;
    }
    getRouteContext()->queryRouteObjs(markerBBox, lNum, results);
    std::map<odb::Point, std::vector<drVia*>> vias;
    for (auto& connFig : results) {
      if (connFig->typeId() != drcVia) {
        continue;
      }
      auto obj = static_cast<drVia*>(connFig);
      if (obj->getNet()->getFrNet() != *(marker->getSrcs().begin())) {
        continue;
      }
      if (targetNet_ && obj->getNet()->getFrNet() != targetNet_->getFrNet()) {
        continue;
      }
      odb::Point tmpOrigin = obj->getOrigin();
      frLayerNum cutLayerNum = obj->getViaDef()->getCutLayerNum();
      if (cutLayerNum == lNum + 1 || cutLayerNum == lNum - 1) {
        vias[tmpOrigin].push_back(obj);
      }
    }
    for (auto& [tmpOrigin, objs] : vias) {
      bool upViaFound = false;
      bool downViaFound = false;
      for (auto obj : objs) {
        frLayerNum cutLayerNum = obj->getViaDef()->getCutLayerNum();
        if (cutLayerNum == lNum + 1) {
          upViaFound = true;
        } else {
          downViaFound = true;
        }
        if (upViaFound && downViaFound && layer->hasVia2ViaMinStepViol()) {
          net = obj->getNet();
          origin = tmpOrigin;
          break;
        }
        if (obj->isLonely() && getRouteContext()
            && getRouteContext()->getRipupMode() == RipUpMode::VIASWAP) {
          odb::Rect enc_box;
          if (obj->getViaDef()->getLayer1Num() == lNum) {
            enc_box = obj->getLayer1BBox();
          } else {
            enc_box = obj->getLayer2BBox();
          }
          int min_step_length = 0;
          if (layer->getMinStepConstraint()) {
            min_step_length = layer->getMinStepConstraint()->getMinStepLength();
          } else {
            continue;
          }
          if (enc_box.getDir() == odb::horizontal
              && markerBBox.yMin() == enc_box.yMin()
              && markerBBox.yMax() == enc_box.yMax()) {
            int bloating_dist = std::max(0, min_step_length - markerBBox.dx());
            if (markerBBox.xMin() >= enc_box.xMin()
                && markerBBox.xMax() == enc_box.xMax()) {
              markerBBox.set_xhi(markerBBox.xMax() + bloating_dist);
            } else if (markerBBox.xMin() == enc_box.xMin()
                       && markerBBox.xMax() <= enc_box.xMax()) {
              markerBBox.set_xlo(markerBBox.xMin() - bloating_dist);
            } else {
              continue;
            }
          } else if (enc_box.getDir() == odb::vertical
                     && markerBBox.xMin() == enc_box.xMin()
                     && markerBBox.xMax() == enc_box.xMax()) {
            int bloating_dist = std::max(0, min_step_length - markerBBox.dy());
            if (markerBBox.yMin() >= enc_box.yMin()
                && markerBBox.yMax() == enc_box.yMax()) {
              markerBBox.set_yhi(markerBBox.yMax() + bloating_dist);
            } else if (markerBBox.yMin() == enc_box.yMin()
                       && markerBBox.yMax() <= enc_box.yMax()) {
              markerBBox.set_ylo(markerBBox.yMin() - bloating_dist);
            } else {
              continue;
            }
          } else {
            continue;
          }
          origin = tmpOrigin;
          net = obj->getNet();
          break;
        }
      }
    }
    if (net == nullptr) {
      continue;
    }
    markerBBox.moveDelta(-origin.x(), -origin.y());
    auto patch = std::make_unique<drPatchWire>();
    patch->setLayerNum(lNum);
    patch->setOrigin(origin);
    patch->setOffsetBox(markerBBox);
    patch->addToNet(net);
    if (!gc_patch::isPatchValid(patch.get(),
                                getRouteContext()->getRouteBox())) {
      continue;
    }
    pwires_.push_back(std::move(patch));
  }
}

void FlexGCWorker::Impl::checkMinimumCut_marker(gcRect* wideRect,
                                                gcRect* viaRect,
                                                frMinimumcutConstraint* con)
{
  auto net = wideRect->getNet();
  gtl::rectangle_data<frCoord> markerRect(*wideRect);
  gtl::generalized_intersect(markerRect, *viaRect);
  auto marker = std::make_unique<frMarker>();
  odb::Rect box(gtl::xl(markerRect),
                gtl::yl(markerRect),
                gtl::xh(markerRect),
                gtl::yh(markerRect));
  marker->setBBox(box);
  marker->setLayerNum(wideRect->getLayerNum());
  marker->setConstraint(con);
  marker->addSrc(net->getOwner());
  marker->addVictim(net->getOwner(),
                    std::make_tuple(wideRect->getLayerNum(),
                                    odb::Rect(gtl::xl(*wideRect),
                                              gtl::yl(*wideRect),
                                              gtl::xh(*wideRect),
                                              gtl::yh(*wideRect)),
                                    wideRect->isFixed()));
  marker->addSrc(net->getOwner());
  marker->addAggressor(net->getOwner(),
                       std::make_tuple(viaRect->getLayerNum(),
                                       odb::Rect(gtl::xl(*viaRect),
                                                 gtl::yl(*viaRect),
                                                 gtl::xh(*viaRect),
                                                 gtl::yh(*viaRect)),
                                       viaRect->isFixed()));
  addMarker(std::move(marker));
}

void FlexGCWorker::Impl::checkMinimumCut_main(gcRect* rect)
{
  auto layerNum = rect->getLayerNum();
  auto layer = getTech()->getLayer(layerNum);
  auto width = rect->width();
  auto length = rect->length();
  for (auto con : layer->getMinimumcutConstraints()) {
    if (width < con->getWidth()) {
      continue;
    }
    if (con->hasLength() && length < con->getLength()) {
      continue;
    }
    auto& workerRegionQuery = getWorkerRegionQuery();
    gtl::rectangle_data<frCoord> queryBox = *rect;
    if (con->hasLength()) {
      gtl::bloat(queryBox, con->getDistance());
    }
    std::vector<rq_box_value_t<gcRect*>> result;
    if (con->getConnection() != frMinimumcutConnectionEnum::FROMABOVE
        && layerNum > getTech()->getBottomLayerNum()) {
      std::vector<rq_box_value_t<gcRect*>> below_result;
      workerRegionQuery.queryMaxRectangle(queryBox, layerNum - 1, below_result);
      result.insert(result.end(), below_result.begin(), below_result.end());
    }
    if (con->getConnection() != frMinimumcutConnectionEnum::FROMBELOW
        && layerNum < getTech()->getTopLayerNum()) {
      std::vector<rq_box_value_t<gcRect*>> above_result;
      workerRegionQuery.queryMaxRectangle(queryBox, layerNum + 1, result);
      result.insert(result.end(), above_result.begin(), above_result.end());
    }

    odb::Rect wideRect(
        gtl::xl(*rect), gtl::yl(*rect), gtl::xh(*rect), gtl::yh(*rect));
    for (auto [viaBox, via] : result) {
      if (via->getNet() != rect->getNet()) {
        continue;
      }
      if (via->isFixed() && rect->isFixed()) {
        continue;
      }
      if (con->hasLength() && wideRect.contains(viaBox)) {
        continue;
      }
      if (!con->hasLength()) {
        checkMinimumCut_marker(rect, via, con);
        continue;
      }
      std::vector<rq_box_value_t<gcRect*>> encResult;
      workerRegionQuery.queryMaxRectangle(viaBox, layerNum, encResult);
      bool viol = false;

      for (auto [encBox, encObj] : encResult) {
        if (encObj->getNet() != via->getNet()) {
          continue;
        }

        if (encBox.intersects(viaBox) && encBox.intersects(wideRect)) {
          viol = true;
          break;
        }
      }
      if (viol) {
        checkMinimumCut_marker(rect, via, con);
      }
    }
  }
}

void FlexGCWorker::Impl::checkMinimumCut()
{
  if (targetNet_) {
    // layer --> net --> polygon --> maxrect
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      if (!currLayer->hasMinimumcut()) {
        continue;
      }
      for (auto& pin : targetNet_->getPins(i)) {
        for (auto& maxrect : pin->getMaxRectangles()) {
          checkMinimumCut_main(maxrect.get());
        }
      }
    }
  } else {
    // layer --> net --> polygon --> maxrect
    for (int i = std::max(getTech()->getBottomLayerNum(), minLayerNum_);
         i <= std::min(getTech()->getTopLayerNum(), maxLayerNum_);
         i++) {
      auto currLayer = getTech()->getLayer(i);
      if (currLayer->getType() != dbTechLayerType::ROUTING) {
        continue;
      }
      if (!currLayer->hasMinimumcut()) {
        continue;
      }
      for (auto& net : getNets()) {
        for (auto& pin : net->getPins(i)) {
          for (auto& maxrect : pin->getMaxRectangles()) {
            checkMinimumCut_main(maxrect.get());
          }
        }
      }
    }
  }
}

void FlexGCWorker::Impl::checkTwoWiresForbiddenSpc_main(
    gcRect* rect,
    frLef58TwoWiresForbiddenSpcConstraint* con)
{
  bool isH = getTech()->getLayer(rect->getLayerNum())->getDir()
             == odb::dbTechLayerDir::HORIZONTAL;
  auto width1 = rect->width();
  bool validMinSpanLength1 = con->isValidForMinSpanLength(width1);
  bool validMaxSpanLength1 = con->isValidForMaxSpanLength(width1);
  if (!validMinSpanLength1 && !validMaxSpanLength1) {
    return;
  }
  box_t queryBox;
  myBloat(*rect, con->getODBRule()->getMaxSpacing(), queryBox);
  auto& workerRegionQuery = getWorkerRegionQuery();
  std::vector<rq_box_value_t<gcRect*>> result;
  workerRegionQuery.queryMaxRectangle(queryBox, rect->getLayerNum(), result);
  for (auto& [objBox, ptr] : result) {
    if (rect == ptr) {
      continue;
    }
    if (rect->isFixed() && ptr->isFixed()) {
      continue;
    }
    auto width2 = ptr->width();
    bool validMinSpanLength2 = con->isValidForMinSpanLength(width2);
    bool validMaxSpanLength2 = con->isValidForMaxSpanLength(width2);
    if (!(validMinSpanLength1 && validMaxSpanLength2)
        && !(validMaxSpanLength1 && validMinSpanLength2)) {
      continue;
    }
    gtl::rectangle_data<frCoord> markerRect(*rect);
    gtl::generalized_intersect(markerRect, *ptr);
    auto prlX = gtl::delta(markerRect, gtl::HORIZONTAL);
    auto prlY = gtl::delta(markerRect, gtl::VERTICAL);
    auto distX = gtl::euclidean_distance(*rect, *ptr, gtl::HORIZONTAL);
    auto distY = gtl::euclidean_distance(*rect, *ptr, gtl::VERTICAL);
    // skip short violations
    if (distX == 0 && distY == 0) {
      continue;
    }
    if (distX) {
      prlX = -prlX;
    }
    if (distY) {
      prlY = -prlY;
    }
    if (!con->isValidPrl(isH ? prlX : prlY)) {
      continue;
    }
    if (!con->isForbiddenSpacing(isH ? distY : distX)) {
      continue;
    }

    int type = 0;
    if (std::max(prlX, prlY) <= 0) {
      type = 2;
    } else {
      if (distX == 0) {
        type = 0;
      } else if (distY == 0) {
        type = 1;
      }
    }
    if (!checkMetalSpacing_prl_hasPolyEdge(
            rect, ptr, markerRect, type, std::max(prlX, prlY))) {
      continue;
      ;
    }
    if (!hasRoute(rect, markerRect) && !hasRoute(ptr, markerRect)) {
      continue;
    }
    // add violation
    auto marker = std::make_unique<frMarker>();
    odb::Rect box(gtl::xl(markerRect),
                  gtl::yl(markerRect),
                  gtl::xh(markerRect),
                  gtl::yh(markerRect));
    marker->setBBox(box);
    marker->setLayerNum(rect->getLayerNum());
    marker->setConstraint(con);
    marker->addSrc(rect->getNet()->getOwner());
    marker->addVictim(
        rect->getNet()->getOwner(),
        std::make_tuple(
            rect->getLayerNum(),
            odb::Rect(
                gtl::xl(*rect), gtl::yl(*rect), gtl::xh(*rect), gtl::yh(*rect)),
            rect->isFixed()));
    marker->addSrc(ptr->getNet()->getOwner());
    marker->addAggressor(
        ptr->getNet()->getOwner(),
        std::make_tuple(
            ptr->getLayerNum(),
            odb::Rect(
                gtl::xl(*ptr), gtl::yl(*ptr), gtl::xh(*ptr), gtl::yh(*ptr)),
            ptr->isFixed()));
    addMarker(std::move(marker));
  }
}

void FlexGCWorker::Impl::modifyMarkers()
{
  if (!surgicalFixEnabled_ || pwires_.empty()) {
    return;
  }
  for (auto& pwire : pwires_) {
    if (!pwire->hasNet()) {
      continue;
    }
    odb::Point origin = pwire->getOrigin();
    auto net = pwire->getNet()->getFrNet();
    for (auto& marker : markers_) {
      if (marker->getLayerNum() != pwire->getLayerNum()) {
        continue;
      }
      if (!marker->getBBox().intersects(pwire->getBBox())) {
        continue;
      }
      if (marker->getSrcs().find(net) == marker->getSrcs().end()) {
        continue;
      }
      if (marker->getBBox().intersects(origin)) {
        continue;
      }
      auto bbox = marker->getBBox();
      bbox.merge(odb::Rect(origin, origin));
      marker->setBBox(bbox);
    }
  }
}

int FlexGCWorker::Impl::main()
{
  if (standalone_) {
    // A standalone check_drc worker checks every net of its tile; the
    // standalone paths below do not handle a target net.
    requireInvariant(!targetNet_, "standalone check with a target net");
    metal_rects_.clear();
    metal_rect_ready_.clear();
    metal_rules_.clear();
    metal_rules_.resize(getTech()->getLayers().size());
  }

  // incremental updates
  pwires_.clear();
  clearMarkers();
  if (!modifiedDRNets_.empty()) {
    updateGCWorker();
  }
  if (surgicalFixEnabled_ && getRouteContext()) {
    checkMetalShape(true);
    // minStep patching
    if (tech_->hasVia2ViaMinStep() || tech_->hasMinStepConstraint()) {
      patchMetalShape();
    }
    if (!pwires_.empty()) {
      updateGCWorker();
    }
  }
  // clear existing markers
  clearMarkers();
  // check LEF58CornerSpacing and LEF58WidthTable ORTH
  checkMetalCornerSpacing();
  // check Short, NSMet, MetSpc based on max rectangles
  checkMetalSpacing();
  // check MinWid, MinStp, RectOnly based on polygon
  checkMetalShape(false);
  // check eolSpc based on polygon
  checkMetalEndOfLine();
  // check CShort, cutSpc, enclosure
  checkCutSpacing();
  // check SpacingTable Influence
  checkMetalSpacingTableInfluence();
  // check MINIMUMCUT
  checkMinimumCut();
  // check LEF58_METALWIDTHVIATABLE
  checkMetalWidthViaTable();
  // modify markers for pwires
  modifyMarkers();
  normalizeMarkerOrder();
  return 0;
}

}  // namespace drt
