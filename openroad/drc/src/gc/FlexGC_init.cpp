// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "db/drObj/drFig.h"
#include "db/drObj/drNet.h"
#include "db/drObj/drShape.h"
#include "db/drObj/drVia.h"
#include "db/gcObj/gcNet.h"
#include "db/gcObj/gcPin.h"
#include "db/gcObj/gcShape.h"
#include "db/obj/frBTerm.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frFig.h"
#include "db/obj/frInstBlockage.h"
#include "db/obj/frInstTerm.h"
#include "db/obj/frShape.h"
#include "db/obj/frTerm.h"
#include "db/obj/frVia.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "frProfileTask.h"
#include "frRegionQuery.h"
#include "gc/DrcDesignSource.h"
#include "gc/DrcTileSession.h"
#include "gc/FixedShapeIndex.h"  // IWYU pragma: keep
#include "gc/FlexGC_impl.h"
#include "gc/NetGeometryBatch.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

using odb::dbTechLayerType;

namespace drt {

gcNet* FlexGCWorker::Impl::getNet(frBlockObject* obj)
{
  bool isFloatingVDD = false;
  bool isFloatingVSS = false;
  frBlockObject* owner = nullptr;
  switch (obj->typeId()) {
    case frcBTerm: {
      auto bterm = static_cast<frBTerm*>(obj);
      if (bterm->hasNet()) {
        owner = bterm->getNet();
      } else {
        odb::dbSigType sigType = bterm->getType();
        isFloatingVDD = (sigType == odb::dbSigType::POWER);
        isFloatingVSS = (sigType == odb::dbSigType::GROUND);
        owner = obj;
      }
      break;
    }
    case frcInstTerm: {
      auto instTerm = static_cast<frInstTerm*>(obj);
      if (instTerm->hasNet()) {
        owner = instTerm->getNet();
      } else {
        odb::dbSigType sigType = instTerm->getTerm()->getType();
        isFloatingVDD = (sigType == odb::dbSigType::POWER);
        isFloatingVSS = (sigType == odb::dbSigType::GROUND);
        owner = obj;
      }
      break;
    }
    case frcInstBlockage: {
      auto iblkg = static_cast<frInstBlockage*>(obj);
      if (iblkg->getBlockage()->getDesignRuleWidth() != -1
          || iblkg->getBlockage()->getMinSpacing() != -1) {
        owner = iblkg;
      } else {
        owner = iblkg->getInst();
      }
      break;
    }
    case frcBlockage: {
      owner = obj;
      break;
    }
    case frcPathSeg:
    case frcVia:
    case frcPatchWire: {
      auto shape = static_cast<frPinFig*>(obj);
      if (shape->hasNet()) {
        owner = shape->getNet();
      } else {
        logger_->error(DRT, 37, "init_design_helper shape does not have net.");
      }
      break;
    }
    case drcPathSeg:
    case drcVia:
    case drcPatchWire: {
      auto fig = static_cast<drConnFig*>(obj);
      if (fig->hasNet()) {
        owner = fig->getNet()->getFrNet();
      } else {
        logger_->error(
            DRT, 38, "init_design_helper shape does not have dr net.");
      }
      break;
    }
    default:
      logger_->error(DRT, 39, "init_design_helper unsupported type.");
  }

  if (isFloatingVSS) {
    return nets_[0].get();
  }
  if (isFloatingVDD) {
    return nets_[1].get();
  }
  auto it = owner2nets_.find(owner);
  gcNet* currNet = nullptr;
  if (it == owner2nets_.end()) {
    currNet = addNet(owner);
  } else {
    currNet = it->second;
  }
  return currNet;
}
gcNet* FlexGCWorker::Impl::getNet(frNet* net)
{
  auto it = owner2nets_.find(net);
  if (it == owner2nets_.end()) {
    return nullptr;
  }
  return it->second;
}

void FlexGCWorker::Impl::initObj(const odb::Rect& box,
                                 frLayerNum layerNum,
                                 frBlockObject* obj,
                                 bool isFixed)
{
  auto currNet = getNet(obj);
  if (getTech()->getLayer(layerNum)->getType() == dbTechLayerType::CUT) {
    currNet->addRectangle(box, layerNum, isFixed);
  } else {
    currNet->addPolygon(box, layerNum, isFixed);
  }
}

bool FlexGCWorker::Impl::initDesign_skipObj(frBlockObject* obj)
{
  if (targetObjs_.empty()) {
    return false;
  }

  auto type = obj->typeId();
  switch (type) {
    case frcInstTerm: {
      auto inst = static_cast<frInstTerm*>(obj)->getInst();
      return targetObjs_.find(inst) == targetObjs_.end();
    }
    case frcInstBlockage: {
      auto inst = static_cast<frInstBlockage*>(obj)->getInst();
      return targetObjs_.find(inst) == targetObjs_.end();
    }
    case frcBTerm: {
      auto term = static_cast<frTerm*>(obj);
      return targetObjs_.find(term) == targetObjs_.end();
    }
    default:
      return true;
  }

  return true;
}

void FlexGCWorker::Impl::initDesign(const frDesign* design, bool skipDR)
{
  if (ignoreDB_) {
    return;
  }

  if (design->getTech() != tech_) {
    logger_->error(DRT, 253, "Design and tech mismatch.");
  }

  auto regionQuery = design->getRegionQuery();
  frRegionQuery::Objects<frBlockObject> queryResult;
  // init all non-dr objs from design
  for (auto i = 0; i <= getTech()->getTopLayerNum(); i++) {
    const odb::Rect extBox = getExtBox(i);
    const box_t queryBox(point_t(extBox.xMin(), extBox.yMin()),
                         point_t(extBox.xMax(), extBox.yMax()));
    queryResult.clear();
    const auto shared
        = standalone_ ? regionQuery->sharedFixedSource() : nullptr;
    if (shared) {
      const auto ids = shared->query(queryBox, i);
      shared->decode(ids, queryResult);
      for (size_t j = 0; j < ids.size(); ++j) {
        const auto& [box, obj] = queryResult[j];
        if (!initDesign_skipObj(obj)) {
          initObj(box, i, obj, true);
          getNet(obj)->getDrcShapes().reference(shared->source, ids[j]);
        }
      }
    } else {
      regionQuery->query(queryBox, i, queryResult);
      for (auto& [box, obj] : queryResult) {
        if (initDesign_skipObj(obj)) {
          continue;
        }
        initObj(box, i, obj, true);
      }
    }
  }
  // init all dr objs from design
  if (getRouteContext() || skipDR) {
    return;
  }
  for (auto i = getTech()->getBottomLayerNum();
       i <= getTech()->getTopLayerNum();
       i++) {
    queryResult.clear();
    regionQuery->queryDRObj(getExtBox(), i, queryResult);
    for (auto& [box, obj] : queryResult) {
      if (initDesign_skipObj(obj)) {
        continue;
      }
      initObj(box, i, obj, false);
    }
  }
}

void FlexGCWorker::Impl::addPAObj(frConnFig* obj, frBlockObject* owner)
{
  auto it = owner2nets_.find(owner);
  gcNet* currNet = nullptr;
  if (it == owner2nets_.end()) {
    currNet = addNet(owner);
  } else {
    currNet = it->second;
  }

  frLayerNum layerNum;
  if (obj->typeId() == frcPathSeg) {
    auto pathSeg = static_cast<frPathSeg*>(obj);
    currNet->addPolygon(pathSeg->getBBox(), pathSeg->getLayerNum(), false);
  } else if (obj->typeId() == frcVia) {
    auto via = static_cast<frVia*>(obj);
    layerNum = via->getViaDef()->getLayer1Num();
    odb::dbTransform xform = via->getTransform();
    for (auto& fig : via->getViaDef()->getLayer1Figs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      currNet->addPolygon(box, layerNum, false);
    }
    // push cut layer rect
    layerNum = via->getViaDef()->getCutLayerNum();
    for (auto& fig : via->getViaDef()->getCutFigs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      currNet->addRectangle(box, layerNum, false);
    }
    // push layer2 rect
    layerNum = via->getViaDef()->getLayer2Num();
    for (auto& fig : via->getViaDef()->getLayer2Figs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      currNet->addPolygon(box, layerNum, false);
    }
  } else if (obj->typeId() == frcPatchWire) {
    auto pwire = static_cast<frPatchWire*>(obj);
    currNet->addPolygon(pwire->getBBox(), pwire->getLayerNum(), false);
  }
}
void addNonTaperedPatches(gcNet* gNet,
                          const std::vector<std::unique_ptr<drConnFig>>& figs)
{
  for (auto& obj : figs) {
    if (obj->typeId() == drcPatchWire) {
      auto pwire = static_cast<drPatchWire*>(obj.get());
      odb::Rect box = pwire->getBBox();
      int z = pwire->getLayerNum() / 2 - 1;
      for (auto& nt : gNet->getNonTaperedRects(z)) {
        if (nt.intersects(box)) {
          gNet->addNonTaperedRect(box, z);
          break;
        }
      }
    }
  }
}
void addNonTaperedPatches(gcNet* gNet, drNet* dNet)
{
  addNonTaperedPatches(gNet, dNet->getExtConnFigs());
  addNonTaperedPatches(gNet, dNet->getRouteConnFigs());
}

gcNet* FlexGCWorker::Impl::initDRObj(drConnFig* obj, gcNet* currNet)
{
  if (currNet == nullptr) {
    currNet = getNet(obj);
  }
  frLayerNum layerNum;
  if (obj->typeId() == drcPathSeg) {
    auto pathSeg = static_cast<drPathSeg*>(obj);
    odb::Rect box = pathSeg->getBBox();
    currNet->addPolygon(
        box, pathSeg->getLayerNum(), pathSeg->getNet()->isFixed());
    if (pathSeg->isTapered()) {
      currNet->addTaperedRect(box, pathSeg->getLayerNum() / 2 - 1);
    } else if (pathSeg->hasNet() && pathSeg->getNet()->hasNDR()
               && router_cfg_->AUTO_TAPER_NDR_NETS) {
      currNet->addNonTaperedRect(box, pathSeg->getLayerNum() / 2 - 1);
    }
  } else if (obj->typeId() == drcVia) {
    auto via = static_cast<drVia*>(obj);
    layerNum = via->getViaDef()->getLayer1Num();
    odb::dbTransform xform = via->getTransform();
    for (auto& fig : via->getViaDef()->getLayer1Figs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      if (via->isTapered()) {
        currNet->addTaperedRect(box, layerNum / 2 - 1);
      } else if (via->hasNet() && via->getNet()->hasNDR()
                 && router_cfg_->AUTO_TAPER_NDR_NETS) {
        currNet->addNonTaperedRect(box, layerNum / 2 - 1);
      }
      currNet->addPolygon(box, layerNum, via->getNet()->isFixed());
    }
    // push cut layer rect
    layerNum = via->getViaDef()->getCutLayerNum();
    for (auto& fig : via->getViaDef()->getCutFigs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      currNet->addRectangle(box, layerNum, via->getNet()->isFixed());
    }
    // push layer2 rect
    layerNum = via->getViaDef()->getLayer2Num();
    for (auto& fig : via->getViaDef()->getLayer2Figs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      if (via->isTapered()) {
        currNet->addTaperedRect(box, layerNum / 2 - 1);
      } else if (via->hasNet() && via->getNet()->hasNDR()
                 && router_cfg_->AUTO_TAPER_NDR_NETS) {
        currNet->addNonTaperedRect(box, layerNum / 2 - 1);
      }
      currNet->addPolygon(box, layerNum, via->getNet()->isFixed());
    }
  } else if (obj->typeId() == drcPatchWire) {
    auto pwire = static_cast<drPatchWire*>(obj);
    currNet->addPolygon(
        pwire->getBBox(), pwire->getLayerNum(), pwire->getNet()->isFixed());
  }
  return currNet;
}
gcNet* FlexGCWorker::Impl::initRouteObj(frBlockObject* obj, gcNet* currNet)
{
  if (currNet == nullptr) {
    currNet = getNet(obj);
  }
  frLayerNum layerNum;
  if (obj->typeId() == frcPathSeg) {
    auto pathSeg = static_cast<frPathSeg*>(obj);
    odb::Rect box = pathSeg->getBBox();
    currNet->addPolygon(box, pathSeg->getLayerNum());
    if (pathSeg->isTapered()) {
      currNet->addTaperedRect(box, pathSeg->getLayerNum() / 2 - 1);
    } else if (pathSeg->hasNet() && pathSeg->getNet()->hasNDR()
               && router_cfg_->AUTO_TAPER_NDR_NETS) {
      currNet->addNonTaperedRect(box, pathSeg->getLayerNum() / 2 - 1);
    }
  } else if (obj->typeId() == frcVia) {
    auto via = static_cast<frVia*>(obj);
    // The region query returns whole vias. Import only figures that intersect
    // this worker's context, as for the other shapes in the query.
    layerNum = via->getViaDef()->getLayer1Num();
    const odb::Rect via_ext_box = getExtBox(via->getViaDef());
    odb::dbTransform xform = via->getTransform();
    for (auto& fig : via->getViaDef()->getLayer1Figs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      if (!box.intersects(via_ext_box)) {
        continue;
      }
      if (via->isTapered()) {
        currNet->addTaperedRect(box, layerNum / 2 - 1);
      } else if (via->hasNet() && via->getNet()->hasNDR()
                 && router_cfg_->AUTO_TAPER_NDR_NETS) {
        currNet->addNonTaperedRect(box, layerNum / 2 - 1);
      }
      currNet->addPolygon(box, layerNum);
    }
    // push cut layer rect
    layerNum = via->getViaDef()->getCutLayerNum();
    for (auto& fig : via->getViaDef()->getCutFigs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      if (!box.intersects(via_ext_box)) {
        continue;
      }
      currNet->addRectangle(box, layerNum);
    }
    // push layer2 rect
    layerNum = via->getViaDef()->getLayer2Num();
    for (auto& fig : via->getViaDef()->getLayer2Figs()) {
      odb::Rect box = fig->getBBox();
      xform.apply(box);
      if (!box.intersects(via_ext_box)) {
        continue;
      }
      if (via->isTapered()) {
        currNet->addTaperedRect(box, layerNum / 2 - 1);
      } else if (via->hasNet() && via->getNet()->hasNDR()
                 && router_cfg_->AUTO_TAPER_NDR_NETS) {
        currNet->addNonTaperedRect(box, layerNum / 2 - 1);
      }
      currNet->addPolygon(box, layerNum);
    }
  } else if (obj->typeId() == frcPatchWire) {
    auto pwire = static_cast<frPatchWire*>(obj);
    currNet->addPolygon(pwire->getBBox(), pwire->getLayerNum());
  }
  return currNet;
}
// creates net polygons based on the net shapes
void FlexGCWorker::Impl::initDRWorker()
{
  if (!getRouteContext()) {
    return;
  }
  for (auto& uDRNet : getRouteContext()->getNets()) {
    // always first generate gcnet in case owner does not have any object
    auto it = owner2nets_.find(uDRNet->getFrNet());
    if (it == owner2nets_.end()) {
      addNet(uDRNet->getFrNet());
    }
    gcNet* gNet = nullptr;
    // auto net = uDRNet->getFrNet();
    for (auto& uConnFig : uDRNet->getExtConnFigs()) {
      gNet = initDRObj(uConnFig.get());
    }
    for (auto& uConnFig : uDRNet->getRouteConnFigs()) {
      gNet = initDRObj(uConnFig.get());
    }
    addNonTaperedPatches(gNet, uDRNet.get());
  }
}
void FlexGCWorker::Impl::initNetsFromDesign(const frDesign* design)
{
  std::vector<frBlockObject*> result;
  std::map<gcNet*, std::vector<frPatchWire*>> pwires;
  design->getRegionQuery()->queryDRObj(getExtBox(), result);
  for (auto rptr : result) {
    if (rptr->typeId() == frcPathSeg) {
      auto cptr = static_cast<frPathSeg*>(rptr);
      if (cptr->hasNet()
          && cptr->getBBox().intersects(getExtBox(cptr->getLayerNum()))) {
        initRouteObj(cptr);
      }
    } else if (rptr->typeId() == frcVia) {
      auto cptr = static_cast<frVia*>(rptr);
      if (cptr->hasNet()) {
        initRouteObj(cptr);
      }
    } else if (rptr->typeId() == frcPatchWire) {
      auto cptr = static_cast<frPatchWire*>(rptr);
      if (cptr->hasNet()
          && cptr->getBBox().intersects(getExtBox(cptr->getLayerNum()))) {
        auto gNet = initRouteObj(cptr);
        pwires[gNet].push_back(cptr);
      }
    }
  }
  const DrcDesignSource* design_source = design->getDrcDesignSource();
  if (standalone_ && design_source) {
    std::vector<std::tuple<gcNet*, odb::Rect, int>> packed_patches;
    design_source->forEachShapeIn(
        getExtBox(),
        [&](frNet* owner,
            DrcDesignSource::RowKind kind,
            const odb::Rect& box,
            uint32_t layer,
            uint32_t flags,
            const frViaDef* via_def) {
          // A via uses one context for all its figures. Paths and patches
          // must intersect their own layer's context before creating a net.
          if (!via_def && !box.intersects(getExtBox(layer))) {
            return;
          }
          auto net = getNet(owner);
          if (!net) {
            net = addNet(owner);
          }
          if (via_def && !box.intersects(getExtBox(via_def))) {
            return;
          }
          const int z = static_cast<int>(layer) / 2 - 1;
          if (flags & DrcDesignSource::kCutRow) {
            net->addRectangle(box, layer);
          } else {
            net->addPolygon(box, layer);
            if (kind == DrcDesignSource::RowKind::kPatch) {
              packed_patches.emplace_back(net, box, z);
            } else if (flags & DrcDesignSource::kTaperedRow) {
              net->addTaperedRect(box, z);
            } else if (owner->hasNDR() && router_cfg_->AUTO_TAPER_NDR_NETS) {
              net->addNonTaperedRect(box, z);
            }
          }
        });
    for (const auto& [net, box, z] : packed_patches) {
      for (const auto& other : net->getNonTaperedRects(z)) {
        if (other.intersects(box)) {
          net->addNonTaperedRect(box, z);
          break;
        }
      }
    }
  }
  for (const auto& [gNet, patches] : pwires) {
    for (auto pwire : patches) {
      odb::Rect box = pwire->getBBox();
      int z = pwire->getLayerNum() / 2 - 1;
      for (auto& nt : gNet->getNonTaperedRects(z)) {
        if (nt.intersects(box)) {
          gNet->addNonTaperedRect(box, z);
          break;
        }
      }
    }
  }
}

// True when net has no routed polygon or rectangle on layer.
static bool fixedOnly(const gcNet* net, frLayerNum layer)
{
  const auto& routed = net->getPolygons(layer, false);
  return routed.begin() == routed.end()
         && net->getRectangles(layer, false).empty();
}

void FlexGCWorker::Impl::initNet_pins_polygon(gcNet* net)
{
  if (standalone_) {
    drc_session_->polygons(net);
    return;
  }
  int numLayers = getTech()->getLayers().size();
  // init pin from polygons
  std::vector<gtl::polygon_90_set_data<frCoord>> layerPolys(numLayers);
  std::vector<gtl::polygon_90_with_holes_data<frCoord>> polys;
  for (int i = 0; i < numLayers; i++) {
    polys.clear();
    using gtl::operators::operator+=;
    layerPolys[i] += net->getPolygons(i, false);
    layerPolys[i] += net->getPolygons(i, true);
    layerPolys[i].get(polys);
    for (auto& poly : polys) {
      net->addPin(poly, i);
    }
  }
  // init pin from rectangles
  for (int i = 0; i < numLayers; i++) {
    for (auto& rect : net->getRectangles(i, false)) {
      net->addPin(rect, i);
    }
    for (auto& rect : net->getRectangles(i, true)) {
      net->addPin(rect, i);
    }
  }
}

void FlexGCWorker::Impl::initNet_pins_polygonEdges_getFixedPolygonEdges(
    gcNet* net,
    std::vector<std::set<std::pair<odb::Point, odb::Point>>>& fixedPolygonEdges)
{
  int numLayers = getTech()->getLayers().size();
  std::vector<gtl::polygon_90_with_holes_data<frCoord>> polys;
  odb::Point bp, ep, firstPt;
  // get fixed polygon edges from polygons
  for (int i = 0; i < numLayers; i++) {
    if (standalone_ && net->getIndexOmittedLayers().contains(i)) {
      continue;
    }
    polys.clear();
    net->getPolygons(i, true).get(polys);
    for (auto& poly : polys) {
      // skip the first pt
      auto outerIt = poly.begin();
      bp = {(*outerIt).x(), (*outerIt).y()};
      firstPt = {(*outerIt).x(), (*outerIt).y()};
      outerIt++;
      // loop from second to last pt (n-1) edges
      for (; outerIt != poly.end(); outerIt++) {
        ep = {(*outerIt).x(), (*outerIt).y()};
        fixedPolygonEdges[i].insert(std::make_pair(bp, ep));
        bp = ep;
      }
      // insert last edge
      fixedPolygonEdges[i].insert(std::make_pair(bp, firstPt));
      for (auto holeIt = poly.begin_holes(); holeIt != poly.end_holes();
           holeIt++) {
        auto& hole_poly = *holeIt;
        // skip the first pt
        auto innerIt = hole_poly.begin();
        bp = {(*innerIt).x(), (*innerIt).y()};
        firstPt = {(*innerIt).x(), (*innerIt).y()};
        innerIt++;
        // loop from second to last pt (n-1) edges
        for (; innerIt != hole_poly.end(); innerIt++) {
          ep = {(*innerIt).x(), (*innerIt).y()};
          fixedPolygonEdges[i].insert(std::make_pair(bp, ep));
          bp = ep;
        }
        // insert last edge
        fixedPolygonEdges[i].insert(std::make_pair(bp, firstPt));
      }
    }
  }
  // for rectangles input --> non-merge scenario
  for (int i = 0; i < numLayers; i++) {
    if (standalone_ && net->getIndexOmittedLayers().contains(i)) {
      continue;
    }
    for (auto& rect : net->getRectangles(i, true)) {
      fixedPolygonEdges[i].insert(
          std::make_pair(odb::Point(gtl::xl(rect), gtl::yl(rect)),
                         odb::Point(gtl::xh(rect), gtl::yl(rect))));
      fixedPolygonEdges[i].insert(
          std::make_pair(odb::Point(gtl::xh(rect), gtl::yl(rect)),
                         odb::Point(gtl::xh(rect), gtl::yh(rect))));
      fixedPolygonEdges[i].insert(
          std::make_pair(odb::Point(gtl::xh(rect), gtl::yh(rect)),
                         odb::Point(gtl::xl(rect), gtl::yh(rect))));
      fixedPolygonEdges[i].insert(
          std::make_pair(odb::Point(gtl::xl(rect), gtl::yh(rect)),
                         odb::Point(gtl::xl(rect), gtl::yl(rect))));
    }
  }
}

void FlexGCWorker::Impl::initNet_pins_polygonEdges_helper_outer(
    gcNet* net,
    gcPin* pin,
    gcPolygon* poly,
    frLayerNum i,
    const std::vector<std::set<std::pair<odb::Point, odb::Point>>>&
        fixedPolygonEdges)
{
  odb::Point bp, ep, firstPt;
  gtl::point_data<frCoord> bp1, ep1, firstPt1;
  std::vector<std::unique_ptr<gcSegment>> tmpEdges;
  // skip the first pt
  auto outerIt = poly->begin();
  bp = {(*outerIt).x(), (*outerIt).y()};
  bp1 = *outerIt;
  firstPt = {(*outerIt).x(), (*outerIt).y()};
  firstPt1 = *outerIt;
  outerIt++;
  // loop from second to last pt (n-1) edges
  for (; outerIt != poly->end(); outerIt++) {
    ep = {(*outerIt).x(), (*outerIt).y()};
    ep1 = *outerIt;
    auto edge = std::make_unique<gcSegment>();
    edge->setLayerNum(i);
    edge->addToPin(pin);
    edge->addToNet(net);
    // edge->setPoints(bp, ep);
    edge->setSegment(bp1, ep1);
    if (fixedPolygonEdges[i].find(std::make_pair(bp, ep))
        != fixedPolygonEdges[i].end()) {
      // fixed edge
      edge->setFixed(true);
      // cntFixed++;
    } else {
      // route edge;
      edge->setFixed(false);
      // cntRoute++;
    }
    if (!tmpEdges.empty()) {
      edge->setPrevEdge(tmpEdges.back().get());
      tmpEdges.back()->setNextEdge(edge.get());
    }
    tmpEdges.push_back(std::move(edge));
    bp = ep;
    bp1 = ep1;
    // cntOuter++;
  }
  // last edge
  auto edge = std::make_unique<gcSegment>();
  edge->setLayerNum(i);
  edge->addToPin(pin);
  edge->addToNet(net);
  // edge->setPoints(bp, firstPt);
  edge->setSegment(bp1, firstPt1);
  if (fixedPolygonEdges[i].find(std::make_pair(bp, firstPt))
      != fixedPolygonEdges[i].end()) {
    // fixed edge
    edge->setFixed(true);
    // cntFixed++;
  } else {
    // route edge;
    edge->setFixed(false);
    // cntRoute++;
  }
  edge->setPrevEdge(tmpEdges.back().get());
  tmpEdges.back()->setNextEdge(edge.get());
  // set first edge
  tmpEdges.front()->setPrevEdge(edge.get());
  edge->setNextEdge(tmpEdges.front().get());

  tmpEdges.push_back(std::move(edge));
  // add to polygon edges
  pin->addPolygonEdges(tmpEdges);
}

void FlexGCWorker::Impl::initNet_pins_polygonEdges_helper_inner(
    gcNet* net,
    gcPin* pin,
    const gtl::polygon_90_data<frCoord>& hole_poly,
    frLayerNum i,
    const std::vector<std::set<std::pair<odb::Point, odb::Point>>>&
        fixedPolygonEdges)
{
  odb::Point bp, ep, firstPt;
  gtl::point_data<frCoord> bp1, ep1, firstPt1;
  std::vector<std::unique_ptr<gcSegment>> tmpEdges;
  // skip the first pt
  auto innerIt = hole_poly.begin();
  bp = {(*innerIt).x(), (*innerIt).y()};
  bp1 = *innerIt;
  firstPt = {(*innerIt).x(), (*innerIt).y()};
  firstPt1 = *innerIt;
  innerIt++;
  // loop from second to last pt (n-1) edges
  for (; innerIt != hole_poly.end(); innerIt++) {
    ep = {(*innerIt).x(), (*innerIt).y()};
    ep1 = *innerIt;
    auto edge = std::make_unique<gcSegment>();
    edge->setLayerNum(i);
    edge->addToPin(pin);
    edge->addToNet(net);
    // edge->setPoints(bp, ep);
    edge->setSegment(bp1, ep1);
    if (fixedPolygonEdges[i].find(std::make_pair(bp, ep))
        != fixedPolygonEdges[i].end()) {
      // fixed edge
      edge->setFixed(true);
      // cntFixed++;
    } else {
      // route edge;
      edge->setFixed(false);
      // cntRoute++;
    }
    if (!tmpEdges.empty()) {
      edge->setPrevEdge(tmpEdges.back().get());
      tmpEdges.back()->setNextEdge(edge.get());
    }
    tmpEdges.push_back(std::move(edge));
    bp = ep;
    bp1 = ep1;
    // cntInner++;
  }
  auto edge = std::make_unique<gcSegment>();
  edge->setLayerNum(i);
  edge->addToPin(pin);
  edge->addToNet(net);
  // edge->setPoints(bp, firstPt);
  edge->setSegment(bp1, firstPt1);
  // last edge
  if (fixedPolygonEdges[i].find(std::make_pair(bp, firstPt))
      != fixedPolygonEdges[i].end()) {
    // fixed edge
    edge->setFixed(true);
    // cntFixed++;
  } else {
    // route edge;
    edge->setFixed(false);
    // cntRoute++;
  }
  edge->setPrevEdge(tmpEdges.back().get());
  tmpEdges.back()->setNextEdge(edge.get());
  // set first edge
  tmpEdges.front()->setPrevEdge(edge.get());
  edge->setNextEdge(tmpEdges.front().get());

  tmpEdges.push_back(std::move(edge));
  // add to polygon edges
  pin->addPolygonEdges(tmpEdges);
}

void FlexGCWorker::Impl::initNet_pins_polygonEdges(gcNet* net)
{
  int numLayers = getTech()->getLayers().size();
  std::vector<std::set<std::pair<odb::Point, odb::Point>>> fixedPolygonEdges(
      numLayers);
  // get all fixed polygon edges
  initNet_pins_polygonEdges_getFixedPolygonEdges(net, fixedPolygonEdges);

  // loop through all merged polygons and build mark edges
  for (int i = 0; i < numLayers; i++) {
    for (auto& pin : net->getPins(i)) {
      auto poly = pin->getPolygon();
      initNet_pins_polygonEdges_helper_outer(
          net, pin.get(), poly, i, fixedPolygonEdges);
      // pending
      for (auto holeIt = poly->begin_holes(); holeIt != poly->end_holes();
           holeIt++) {
        auto& hole_poly = *holeIt;
        initNet_pins_polygonEdges_helper_inner(
            net, pin.get(), hole_poly, i, fixedPolygonEdges);
      }
    }
  }
}
namespace {
// Collect every (x, y) vertex (outer boundary + holes) of a fixed polygon set
// into a hash set. This materializes the polygon set exactly once so that
// repeated corner membership tests become O(1) hash lookups instead of
// re-running poly_set.get() (a full boost::polygon scanline reconstruction)
// for every corner. Behaviour is identical to calling isPolygonCorner() per
// corner: a point is a polygon corner iff it equals some boundary/hole vertex.
void collectPolygonCorners(const gtl::polygon_90_set_data<frCoord>& poly_set,
                           std::unordered_set<odb::Point>& corners)
{
  // Called at most once per (net, layer) because the caller caches the result,
  // so a plain local buffer is fine here.
  std::vector<gtl::polygon_90_with_holes_data<frCoord>> polygons;
  poly_set.get(polygons);
  for (const auto& polygon : polygons) {
    for (const auto& pt : polygon) {
      corners.emplace(pt.x(), pt.y());
    }
    for (auto hole_itr = polygon.begin_holes(); hole_itr != polygon.end_holes();
         ++hole_itr) {
      for (const auto& pt : (*hole_itr)) {
        corners.emplace(pt.x(), pt.y());
      }
    }
  }
}
}  // namespace
void FlexGCWorker::Impl::initNet_pins_polygonCorners_helper(
    gcNet* net,
    gcPin* pin,
    std::map<frLayerNum, std::unordered_set<odb::Point>>& fixed_corner_cache)
{
  // For metal layers, isPolygonCorner() membership is tested once per corner
  // against the net's fixed polygon set on the corner's layer. Materializing
  // that set (poly_set.get()) per corner is the dominant GC-init cost, so the
  // caller keeps a per-layer cache of that vertex set, shared across the net's
  // pins, and we populate it lazily here.
  for (auto& edges : pin->getPolygonEdges()) {
    std::vector<std::unique_ptr<gcCorner>> tmpCorners;
    auto prevEdge = edges.back().get();
    auto layerNum = prevEdge->getLayerNum();
    gcCorner* prevCorner = nullptr;
    for (auto& nextEdge : edges) {
      auto uCurrCorner = std::make_unique<gcCorner>();
      auto currCorner = uCurrCorner.get();
      tmpCorners.push_back(std::move(uCurrCorner));
      // set edge attributes
      prevEdge->setHighCorner(currCorner);
      nextEdge->setLowCorner(currCorner);
      // set currCorner attributes
      currCorner->addToPin(pin);
      currCorner->setPrevEdge(prevEdge);
      currCorner->setNextEdge(nextEdge.get());
      currCorner->setLayerNum(layerNum);
      currCorner->x(prevEdge->high().x());
      currCorner->y(prevEdge->high().y());
      int orient = gtl::orientation(*prevEdge, *nextEdge);
      if (orient == 1) {
        currCorner->setType(frCornerTypeEnum::CONVEX);
      } else if (orient == -1) {
        currCorner->setType(frCornerTypeEnum::CONCAVE);
      } else {
        currCorner->setType(frCornerTypeEnum::UNKNOWN);
      }

      if ((prevEdge->getDir() == frDirEnum::N
           && nextEdge->getDir() == frDirEnum::W)
          || (prevEdge->getDir() == frDirEnum::W
              && nextEdge->getDir() == frDirEnum::N)) {
        currCorner->setDir(frCornerDirEnum::NE);
      } else if ((prevEdge->getDir() == frDirEnum::W
                  && nextEdge->getDir() == frDirEnum::S)
                 || (prevEdge->getDir() == frDirEnum::S
                     && nextEdge->getDir() == frDirEnum::W)) {
        currCorner->setDir(frCornerDirEnum::NW);
      } else if ((prevEdge->getDir() == frDirEnum::S
                  && nextEdge->getDir() == frDirEnum::E)
                 || (prevEdge->getDir() == frDirEnum::E
                     && nextEdge->getDir() == frDirEnum::S)) {
        currCorner->setDir(frCornerDirEnum::SW);
      } else if ((prevEdge->getDir() == frDirEnum::E
                  && nextEdge->getDir() == frDirEnum::N)
                 || (prevEdge->getDir() == frDirEnum::N
                     && nextEdge->getDir() == frDirEnum::E)) {
        currCorner->setDir(frCornerDirEnum::SE);
      }
      if (getTech()->getLayer(layerNum)->getType()
          == odb::dbTechLayerType::CUT) {
        if (currCorner->getType() == frCornerTypeEnum::CONVEX) {
          currCorner->setFixed(false);
          for (auto& rect : net->getRectangles(true)[layerNum]) {
            if (isCornerOverlap(currCorner, rect)) {
              currCorner->setFixed(true);
              break;
            }
          }
        } else if (currCorner->getType() == frCornerTypeEnum::CONCAVE) {
          currCorner->setFixed(true);
          auto cornerPt = currCorner->getNextEdge()->low();
          for (auto& rect : net->getRectangles(false)[layerNum]) {
            if (gtl::contains(rect, cornerPt, true)
                && !gtl::contains(rect, cornerPt, false)) {
              currCorner->setFixed(false);
              break;
            }
          }
        }

      } else {
        auto it = fixed_corner_cache.find(layerNum);
        if (it == fixed_corner_cache.end()) {
          it = fixed_corner_cache
                   .emplace(layerNum, std::unordered_set<odb::Point>())
                   .first;
          collectPolygonCorners(net->getPolygons(true)[layerNum], it->second);
        }
        currCorner->setFixed(
            it->second.count({currCorner->x(), currCorner->y()}) != 0);
      }
      // currCorner->setFixed(prevEdge->isFixed() && nextEdge->isFixed());

      if (prevCorner) {
        prevCorner->setNextCorner(currCorner);
        currCorner->setPrevCorner(prevCorner);
      }
      prevCorner = currCorner;
      prevEdge = nextEdge.get();
    }
    // update attributes between first and last corners
    auto currCorner = tmpCorners.front().get();
    prevCorner->setNextCorner(currCorner);
    currCorner->setPrevCorner(prevCorner);
    // add to polygon corners
    pin->addPolygonCorners(tmpCorners);
  }
}

void FlexGCWorker::Impl::initNet_pins_polygonCorners(gcNet* net)
{
  // Materialized fixed-polygon vertex set per layer, shared across this net's
  // pins so poly_set.get() runs at most once per layer instead of per corner.
  std::map<frLayerNum, std::unordered_set<odb::Point>> fixed_corner_cache;
  int numLayers = getTech()->getLayers().size();
  for (int i = 0; i < numLayers; i++) {
    for (auto& pin : net->getPins(i)) {
      initNet_pins_polygonCorners_helper(net, pin.get(), fixed_corner_cache);
    }
  }
}

void FlexGCWorker::Impl::initNet_pins_maxRectangles_getFixedMaxRectangles(
    gcNet* net,
    std::vector<std::set<std::pair<odb::Point, odb::Point>>>&
        fixedMaxRectangles)
{
  int numLayers = getTech()->getLayers().size();
  std::vector<gtl::rectangle_data<frCoord>> rects;
  for (int i = 0; i < numLayers; i++) {
    if (standalone_
        && (fixedOnly(net, i) || net->getIndexMemberships().contains(i)
            || net->getIndexOmittedLayers().contains(i))) {
      continue;
    }
    rects.clear();
    if (standalone_ && net->getIndexFixedRectangles().contains(i)) {
      rects = net->getIndexFixedRectangles().at(i);
    } else {
      gtl::get_max_rectangles(rects, net->getPolygons(i, true));
    }
    for (auto& rect : rects) {
      fixedMaxRectangles[i].insert(
          std::make_pair(odb::Point(gtl::xl(rect), gtl::yl(rect)),
                         odb::Point(gtl::xh(rect), gtl::yh(rect))));
    }
    // for rectangles input --> non-merge scenario
    for (auto& rect : net->getRectangles(i, true)) {
      fixedMaxRectangles[i].insert(
          std::make_pair(odb::Point(gtl::xl(rect), gtl::yl(rect)),
                         odb::Point(gtl::xh(rect), gtl::yh(rect))));
    }
  }
}

void FlexGCWorker::Impl::initNet_pins_maxRectangles_helper(
    gcNet* net,
    gcPin* pin,
    const gtl::rectangle_data<frCoord>& rect,
    frLayerNum i,
    const std::vector<std::set<std::pair<odb::Point, odb::Point>>>&
        fixedMaxRectangles)
{
  auto rectangle = std::make_unique<gcRect>();
  rectangle->setRect(rect);
  rectangle->setLayerNum(i);
  rectangle->addToPin(pin);
  rectangle->addToNet(net);
  bool fixed = false;
  if (standalone_ && net->getIndexMemberships().contains(i)) {
    // The index classified this pin's rectangles on this layer.
    fixed = net->getIndexMemberships()
                .at(i)
                .at(pin->getId())
                .rectangles.at(pin->getMaxRectangles().size());
  } else {
    fixed = (standalone_ && fixedOnly(net, i))
            || fixedMaxRectangles[i].contains(
                std::make_pair(odb::Point(gtl::xl(rect), gtl::yl(rect)),
                               odb::Point(gtl::xh(rect), gtl::yh(rect))));
  }
  if (fixed) {
    // fixed max rectangles
    rectangle->setFixed(true);
    // cntFixed++;
  } else {
    // route max rectangles
    rectangle->setFixed(false);
    // cntRoute++;
    int k = i / 2 - 1;
    for (auto& r : net->getTaperedRects(k)) {
      if (rectangle->intersects(r)) {
        rectangle->setTapered(true);
        for (auto& nt : net->getNonTaperedRects(k)) {
          if (rectangle->intersects(nt)) {
            net->addSpecialSpcRect(
                nt, i, rectangle->getPin(), rectangle->getNet());
          }
        }
        break;
      }
    }
  }
  pin->addMaxRectangle(std::move(rectangle));
}

void FlexGCWorker::Impl::initNet_pins_maxRectangles(gcNet* net)
{
  int numLayers = getTech()->getLayers().size();
  std::vector<std::set<std::pair<odb::Point, odb::Point>>> fixedMaxRectangles(
      numLayers);
  // get all fixed max rectangles
  initNet_pins_maxRectangles_getFixedMaxRectangles(net, fixedMaxRectangles);

  // gen all max rectangles
  std::vector<gtl::rectangle_data<frCoord>> rects;
  for (int i = 0; i < numLayers; i++) {
    for (auto& pin : net->getPins(i)) {
      rects.clear();
      if (standalone_) {
        drc_session_->rectangles(i, pin->getId(), rects);
      } else {
        gtl::get_max_rectangles(rects, *pin->getPolygon());
      }
      for (auto& rect : rects) {
        initNet_pins_maxRectangles_helper(
            net, pin.get(), rect, i, fixedMaxRectangles);
      }
    }
  }
}

void FlexGCWorker::Impl::initNet(gcNet* net)
{
  if (standalone_) {
    DrcTileSession::prepareNet(net, getTech(), drc_session_);
    initNet_pins_polygon(net);
    if (!NetGeometryBatch::initialize(net, getTech())) {
      initNet_pins_polygonEdges(net);
      initNet_pins_polygonCorners(net);
    }
    initNet_pins_maxRectangles(net);
    net->getIndexFixedPolygons().clear();
    net->getIndexFixedRectangles().clear();
    net->getIndexMemberships().clear();
    return;
  }
  initNet_pins_polygon(net);
  initNet_pins_polygonEdges(net);
  initNet_pins_polygonCorners(net);
  initNet_pins_maxRectangles(net);
}

void FlexGCWorker::Impl::initNets()
{
  if (standalone_) {
    std::vector<gcNet*> nets;
    for (const auto& net : getNets()) {
      nets.push_back(net.get());
    }
    DrcTileSession::initialize(
        nets,
        getTech(),
        drc_session_,
        [this](gcNet* net) { initNet(net); },
        router_cfg_->USEMINSPACING_OBS,
        standalone_limits_);
    return;
  }
  for (auto& uNet : getNets()) {
    auto net = uNet.get();
    initNet(net);
  }
}

void FlexGCWorker::Impl::initRegionQuery()
{
  if (standalone_ && drc_session_) {
    drc_session_->buildIndex(getNets());
    // buildIndex assigns the index entry ids; attributes packed under the
    // previous ids no longer apply.
    metal_rects_.clear();
    metal_rect_ready_.clear();
  }
  getWorkerRegionQuery().init(getTech()->getLayers().size(), drc_session_);
}

// init initializes all nets from frDesign if no drWorker is provided
void FlexGCWorker::Impl::init(const frDesign* design)
{
  // ProfileTask profile("GC:init");
  addNet(design->getTopBlock()->getFakeVSSNet());  //[0] floating VSS
  addNet(design->getTopBlock()->getFakeVDDNet());  //[1] floating VDD
  initDesign(design, true);
  initDRWorker();
  if (getRouteContext() == nullptr) {
    initNetsFromDesign(design);
  }
  initNets();
  initRegionQuery();
}

// init initializes all nets from frDesign if no drWorker is provided
void FlexGCWorker::Impl::initPA0(const frDesign* design)
{
  addNet(design->getTopBlock()->getFakeVSSNet());  //[0] floating VSS
  addNet(design->getTopBlock()->getFakeVDDNet());  //[1] floating VDD
  initDesign(design);
  initDRWorker();
}

void FlexGCWorker::Impl::initPA1()
{
  initNets();
  initRegionQuery();
}

void FlexGCWorker::Impl::updateGCWorker()
{
  if (!getRouteContext()) {
    std::cout << "Error: updateGCWorker expects a valid DRWorker\n";
    exit(1);
  }

  // get all frNets, must be sorted by id
  frOrderedIdSet<frNet*> fnets;
  for (auto dnet : modifiedDRNets_) {
    fnets.insert(dnet->getFrNet());
  }
  modifiedDRNets_.clear();

  // get GC patched net as well
  for (auto& patch : pwires_) {
    if (patch->hasNet() && patch->getNet()->getFrNet()) {
      fnets.insert(patch->getNet()->getFrNet());
    }
  }

  // start init from dr objs
  for (auto fnet : fnets) {
    auto net = owner2nets_[fnet];
    getWorkerRegionQuery().removeFromRegionQuery(
        net);      // delete all region queries
    net->clear();  // delete all pins and routeXXX
    // re-init gcnet from drobjs
    auto vecptr = getRouteContext()->getDRNets(fnet);
    if (vecptr) {
      for (auto dnet : *vecptr) {
        // initialize according to drnets
        for (auto& uConnFig : dnet->getExtConnFigs()) {
          initDRObj(uConnFig.get(), net);
        }
        for (auto& uConnFig : dnet->getRouteConnFigs()) {
          initDRObj(uConnFig.get(), net);
        }
        addNonTaperedPatches(net, dnet);
      }
    } else {
      logger_->error(DRT, 53, "updateGCWorker cannot find frNet in DRWorker.");
    }
  }

  // start init from GC patches
  for (auto& patch : pwires_) {
    if (patch->hasNet() && patch->getNet()->getFrNet()) {
      auto fnet = patch->getNet()->getFrNet();
      auto net = owner2nets_[fnet];
      initDRObj(patch.get(), net);
    }
  }

  // init
  for (auto fnet : fnets) {
    auto net = owner2nets_[fnet];
    // init gc net
    initNet(net);
    getWorkerRegionQuery().addToRegionQuery(net);
  }
}

void FlexGCWorker::updateDRNet(drNet* net)
{
  impl_->modifiedDRNets_.push_back(net);
}

}  // namespace drt
