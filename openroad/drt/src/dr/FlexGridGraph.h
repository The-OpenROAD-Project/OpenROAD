// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <bit>
#include <bitset>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "boost/container/flat_map.hpp"
#include "boost/container/flat_set.hpp"
#include "db/drObj/drPin.h"
#include "db/infra/frBox.h"
#include "db/obj/frTrackPattern.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "dr/FlexMazeTypes.h"
#include "dr/FlexWavefront.h"
#include "dr/WatermarkCost.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "odb/dbTypes.h"
#include "utl/Logger.h"

namespace drt {

using frLayerCoordTrackPatternMap = boost::container::
    flat_map<frLayerNum, boost::container::flat_map<frCoord, frTrackPattern*>>;
using frLayerDirMap
    = boost::container::flat_map<frLayerNum, odb::dbTechLayerDir>;

class FlexDRWorker;
class AbstractDRGraphics;
class FlexGridGraph
{
 public:
  // constructors
  FlexGridGraph(frTechObject* techIn,
                utl::Logger* loggerIn,
                FlexDRWorker* workerIn,
                RouterConfiguration* router_cfg)
      : tech_(techIn),
        logger_(loggerIn),
        drWorker_(workerIn),
        router_cfg_(router_cfg),
        ap_locs_(techIn->getTopLayerNum() + 1)
  {
  }
  // getters
  frTechObject* getTech() const { return tech_; }
  FlexDRWorker* getDRWorker() const { return drWorker_; }

  // unsafe access, no check
  bool isBlocked(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      const Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          return node.isBlockedEast;
        case frDirEnum::N:
          return node.isBlockedNorth;
        case frDirEnum::U:
          return node.isBlockedUp;
        default:
          return false;
      }
    } else {
      return false;
    }
  }
  // unsafe access, no check
  bool isSVia(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasSpecialVia;
  }
  bool isSVia(frMIdx idx) const { return nodes_[idx].hasSpecialVia; }
  // True when a via edge leaves the node upward: via costs are read only at
  // such nodes.
  bool hasUpEdge(frMIdx idx) const
  {
    return (nodes_[idx].adjEdgeMask & kEdgeU) != 0;
  }
  // unsafe access, no check
  bool hasGridCostE(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasGridCostEast;
  }
  // unsafe access, no check
  bool hasGridCostN(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasGridCostNorth;
  }
  // unsafe access, no check
  bool hasGridCostU(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasGridCostUp;
  }

  // unsafe access, no check
  bool hasApCostE(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasApCostEast;
  }
  // unsafe access, no check
  bool hasApCostN(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasApCostNorth;
  }
  // unsafe access, no check
  bool hasApCostU(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].hasApCostUp;
  }

  void getBBox(odb::Rect& in) const
  {
    if (!xCoords_.empty() && !yCoords_.empty()) {
      in.init(
          xCoords_.front(), yCoords_.front(), xCoords_.back(), yCoords_.back());
    }
  }
  void getDim(frMIdx& xDim, frMIdx& yDim, frMIdx& zDim) const
  {
    xDim = xCoords_.size();
    yDim = yCoords_.size();
    zDim = zCoords_.size();
  }
  // unsafe access
  odb::Point& getPoint(odb::Point& in, frMIdx x, frMIdx y) const
  {
    in = {xCoords_[x], yCoords_[y]};
    return in;
  }
  // unsafe access
  frLayerNum getLayerNum(frMIdx z) const { return zCoords_[z]; }

  // unsafe access
  frLayerNum getMinLayerNum() const { return zCoords_.front(); }
  frLayerNum getMaxLayerNum() const { return zCoords_.back(); }

  bool hasMazeXIdx(frCoord in) const
  {
    return std::ranges::binary_search(xCoords_, in);
  }
  bool hasMazeYIdx(frCoord in) const
  {
    return std::ranges::binary_search(yCoords_, in);
  }
  bool hasMazeZIdx(frLayerNum in) const
  {
    return std::ranges::binary_search(zCoords_, in);
  }
  bool hasIdx(const odb::Point& p, frLayerNum lNum) const
  {
    return (hasMazeXIdx(p.x()) && hasMazeYIdx(p.y()) && hasMazeZIdx(lNum));
  }
  bool hasMazeIdx(const odb::Point& p, frLayerNum lNum) const
  {
    return (hasMazeXIdx(p.x()) && hasMazeYIdx(p.y()) && hasMazeZIdx(lNum));
  }
  frMIdx getMazeXIdx(frCoord in) const
  {
    auto it = std::ranges::lower_bound(xCoords_, in);
    return it - xCoords_.begin();
  }
  frMIdx getMazeYIdx(frCoord in) const
  {
    auto it = std::ranges::lower_bound(yCoords_, in);
    return it - yCoords_.begin();
  }
  frMIdx getMazeZIdx(frLayerNum in) const
  {
    auto it = std::ranges::lower_bound(zCoords_, in);
    return it - zCoords_.begin();
  }
  FlexMazeIdx& getMazeIdx(FlexMazeIdx& mIdx,
                          const odb::Point& p,
                          frLayerNum layerNum) const
  {
    mIdx.set(getMazeXIdx(p.x()), getMazeYIdx(p.y()), getMazeZIdx(layerNum));
    return mIdx;
  }

  enum getIdxBox_EnclosureType
  {
    uncertain,  // output box may enclose or be enclosed by box (uncertain
                // behavior). (output box == imaginary box (in frCoords) created
                // by mIdx1 and mIdx2)
    enclose,    // ensures output box encloses box
    isEnclosed  // ensures output box is enclosed by box
  };

  void getIdxBox(FlexMazeIdx& mIdx1,
                 FlexMazeIdx& mIdx2,
                 const odb::Rect& box,
                 getIdxBox_EnclosureType enclosureOption = uncertain) const
  {
    mIdx1.set(std::ranges::lower_bound(xCoords_, box.xMin()) - xCoords_.begin(),
              std::ranges::lower_bound(yCoords_, box.yMin()) - yCoords_.begin(),
              mIdx1.z());
    if (enclosureOption == 1) {
      if (xCoords_[mIdx1.x()] > box.xMin()) {
        mIdx1.setX(std::max(0, mIdx1.x() - 1));
      }
      if (yCoords_[mIdx1.y()] > box.yMin()) {
        mIdx1.setY(std::max(0, mIdx1.y() - 1));
      }
    }
    const int ux
        = std::ranges::upper_bound(xCoords_, box.xMax()) - xCoords_.begin();
    const int uy
        = std::ranges::upper_bound(yCoords_, box.yMax()) - yCoords_.begin();
    mIdx2.set(
        frMIdx(std::max(0, ux - 1)), frMIdx(std::max(0, uy - 1)), mIdx2.z());
    if (enclosureOption == 2) {
      if (xCoords_[mIdx2.x()] > box.xMax()) {
        mIdx2.setX(std::max(0, mIdx2.x() - 1));
      }
      if (yCoords_[mIdx2.y()] > box.yMax()) {
        mIdx2.setY(std::max(0, mIdx2.y() - 1));
      }
    }
  }
  std::pair<frMIdx, frMIdx> getIdxRangeX(frCoord x_min, frCoord x_max) const
  {
    const frMIdx lo
        = std::ranges::lower_bound(xCoords_, x_min) - xCoords_.begin();
    const int hi = std::ranges::upper_bound(xCoords_, x_max) - xCoords_.begin();
    return {lo, static_cast<frMIdx>(std::max(0, hi - 1))};
  }
  std::pair<frMIdx, frMIdx> getIdxRangeY(frCoord y_min, frCoord y_max) const
  {
    const frMIdx lo
        = std::ranges::lower_bound(yCoords_, y_min) - yCoords_.begin();
    const int hi = std::ranges::upper_bound(yCoords_, y_max) - yCoords_.begin();
    return {lo, static_cast<frMIdx>(std::max(0, hi - 1))};
  }
  // Like getIdxBox, but narrowed to the nodes that have state. The result is
  // empty (mIdx2 below mIdx1) when the box covers none of them.
  void getNodeIdxBox(FlexMazeIdx& mIdx1,
                     FlexMazeIdx& mIdx2,
                     const odb::Rect& box,
                     getIdxBox_EnclosureType enclosureOption = uncertain) const;
  // Gets the x and y index range of the nodes that have state, both ends
  // included. The z members are left alone.
  void getNodeRange(FlexMazeIdx& mIdx1, FlexMazeIdx& mIdx2) const;
  frCoord getZHeight(frMIdx in) const { return zHeights_[in]; }
  odb::dbTechLayerDir getZDir(frMIdx in) const
  {
    return layerRouteDirections_[in];
  }
  int getLayerCount() { return zCoords_.size(); }
  bool hasEdge(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    if (dir == frDirEnum::UNKNOWN || !isValid(x, y, z)) {
      return false;
    }
    return (nodes_[getIdx(x, y, z)].adjEdgeMask
            & (uint8_t{1} << (static_cast<int>(dir) - 1)))
           != 0;
  }
  bool hasGridCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    bool sol = false;
    correct(x, y, z, dir);
    switch (dir) {
      case frDirEnum::E:
        sol = hasGridCostE(x, y, z);
        break;
      case frDirEnum::N:
        sol = hasGridCostN(x, y, z);
        break;
      default:
        sol = hasGridCostU(x, y, z);
    }
    return sol;
  }
  bool hasApCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    bool sol = false;
    correct(x, y, z, dir);
    switch (dir) {
      case frDirEnum::E:
        sol = hasApCostE(x, y, z);
        break;
      case frDirEnum::N:
        sol = hasApCostN(x, y, z);
        break;
      default:
        sol = hasApCostU(x, y, z);
    }
    return sol;
  }
  // gets fixed shape cost in the adjacent node following dir
  frUInt4 getFixedShapeCostAdj(frMIdx x,
                               frMIdx y,
                               frMIdx z,
                               frDirEnum dir,
                               bool consider_ndr) const
  {
    frUInt4 sol = 0;
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      const frMIdx idx = getIdx(x, y, z);
      const NodeCounts& cnt = counts_[idx];
      if (dir == frDirEnum::W || dir == frDirEnum::E) {
        sol = cnt.fixedShapePlanarHorz;
        if (consider_ndr && nodes_[idx].hasAnyNdr != 0) {
          sol = std::max<frUInt4>(sol, ndrCounts_[idx].fixedShapePlanarHorz);
        }
      } else {
        sol = cnt.fixedShapePlanarVert;
        if (consider_ndr && nodes_[idx].hasAnyNdr != 0) {
          sol = std::max<frUInt4>(sol, ndrCounts_[idx].fixedShapePlanarVert);
        }
      }
    } else {
      correct(x, y, z, dir);
      const frMIdx idx = getIdx(x, y, z);
      if (nodes_[idx].overrideShapeCostVia != 0) {
        sol = 0;
      } else {
        sol = counts_[idx].fixedShapeVia;
        if (consider_ndr && nodes_[idx].hasAnyNdr != 0) {
          sol = std::max<frUInt4>(sol, ndrCounts_[idx].fixedShapeVia);
        }
      }
    }
    return sol;
  }
  bool hasFixedShapeCostAdj(frMIdx x,
                            frMIdx y,
                            frMIdx z,
                            frDirEnum dir,
                            bool consider_ndr = false) const
  {
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      const frMIdx idx = getIdx(x, y, z);
      const Node& node = nodes_[idx];
      if (dir == frDirEnum::W || dir == frDirEnum::E) {
        return node.hasFixedShapePlanarHorz != 0
               || (consider_ndr && node.hasAnyNdr != 0
                   && ndrCounts_[idx].fixedShapePlanarHorz != 0);
      }
      return node.hasFixedShapePlanarVert != 0
             || (consider_ndr && node.hasAnyNdr != 0
                 && ndrCounts_[idx].fixedShapePlanarVert != 0);
    }
    correct(x, y, z, dir);
    const frMIdx idx = getIdx(x, y, z);
    const Node& node = nodes_[idx];
    if (node.overrideShapeCostVia != 0) {
      return false;
    }
    return node.hasFixedShapeVia != 0
           || (consider_ndr && node.hasAnyNdr != 0
               && ndrCounts_[idx].fixedShapeVia != 0);
  }
  bool isOverrideShapeCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      return false;
    }
    correct(x, y, z, dir);
    auto idx = getIdx(x, y, z);
    return nodes_[idx].overrideShapeCostVia;
  }
  // gets route shape cost in the adjacent node following dir
  frUInt4 getRouteShapeCostAdj(frMIdx x,
                               frMIdx y,
                               frMIdx z,
                               frDirEnum dir,
                               bool consider_ndr) const
  {
    frUInt4 sol = 0;
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      const frMIdx idx = getIdx(x, y, z);
      sol = counts_[idx].routeShapePlanar;
      if (consider_ndr && nodes_[idx].hasAnyNdr != 0) {
        sol = std::max<frUInt4>(sol, ndrCounts_[idx].routeShapePlanar);
      }
    } else {
      correct(x, y, z, dir);
      const frMIdx idx = getIdx(x, y, z);
      sol = counts_[idx].routeShapeVia;
      if (consider_ndr && nodes_[idx].hasAnyNdr != 0) {
        sol = std::max<frUInt4>(sol, ndrCounts_[idx].routeShapeVia);
      }
    }
    return sol;
  }
  bool hasRouteShapeCostAdj(frMIdx x,
                            frMIdx y,
                            frMIdx z,
                            frDirEnum dir,
                            bool consider_ndr = false) const
  {
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      const frMIdx idx = getIdx(x, y, z);
      const Node& node = nodes_[idx];
      return node.hasRouteShapePlanar != 0
             || (consider_ndr && node.hasAnyNdr != 0
                 && ndrCounts_[idx].routeShapePlanar != 0);
    }
    correct(x, y, z, dir);
    const frMIdx idx = getIdx(x, y, z);
    const Node& node = nodes_[idx];
    return node.hasRouteShapeVia != 0
           || (consider_ndr && node.hasAnyNdr != 0
               && ndrCounts_[idx].routeShapeVia != 0);
  }
  // gets marker cost in the adjacent node following dir
  frUInt4 getMarkerCostAdj(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      return counts_[getIdx(x, y, z)].markerPlanar;
    }
    correct(x, y, z, dir);
    return counts_[getIdx(x, y, z)].markerVia;
  }
  bool hasMarkerCostAdj(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      return nodes_[getIdx(x, y, z)].hasMarkerPlanar != 0;
    }
    correct(x, y, z, dir);
    return nodes_[getIdx(x, y, z)].hasMarkerVia != 0;
  }
  frCoord xCoord(frMIdx x) const { return xCoords_[x]; }
  frCoord yCoord(frMIdx y) const { return yCoords_[y]; }
  // unsafe access
  frCoord getEdgeLength(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    frCoord sol = 0;
    correct(x, y, z, dir);
    // if (isValid(x, y, z, dir)) {
    switch (dir) {
      case frDirEnum::E:
        sol = xCoords_[x + 1] - xCoords_[x];
        break;
      case frDirEnum::N:
        sol = yCoords_[y + 1] - yCoords_[y];
        break;
      case frDirEnum::U:
        sol = zHeights_[z + 1] - zHeights_[z];
        break;
      default:;
    }
    //}
    return sol;
  }
  bool isEdgeInBox(frMIdx x,
                   frMIdx y,
                   frMIdx z,
                   frDirEnum dir,
                   const odb::Rect& box,
                   bool initDR) const
  {
    bool sol = false;
    correct(x, y, z, dir);
    if (isValid(x, y, z, dir)) {
      auto x1 = x;
      auto y1 = y;
      auto z1 = z;
      reverse(x1, y1, z1, dir);
      odb::Point pt, pt1;
      getPoint(pt, x, y);
      getPoint(pt1, x1, y1);
      sol = box.intersects(pt) && box.intersects(pt1);
    } else {
      sol = false;
    }
    return sol;
  }
  // setters
  void setLogger(utl::Logger* loggerIn) { logger_ = loggerIn; }
  bool addEdge(frMIdx x,
               frMIdx y,
               frMIdx z,
               frDirEnum dir,
               const odb::Rect& box,
               bool initDR)
  {
    bool sol = false;
    if (!isEdgeInBox(x, y, z, dir, box, initDR)) {
      sol = false;
    } else {
      correct(x, y, z, dir);
      if (isValid(x, y, z, dir) && marking_lines_) {
        markLineStored(x, y, z);
        reverse(x, y, z, dir);
        markLineStored(x, y, z);
        sol = true;
      } else if (isValid(x, y, z, dir)) {
        Node& node = nodes_[getIdx(x, y, z)];
        switch (dir) {
          case frDirEnum::E:
            node.adjEdgeMask |= kEdgeE;
            nodes_[getIdx(x + 1, y, z)].adjEdgeMask |= kEdgeW;
            sol = true;
            break;
          case frDirEnum::N:
            node.adjEdgeMask |= kEdgeN;
            nodes_[getIdx(x, y + 1, z)].adjEdgeMask |= kEdgeS;
            sol = true;
            break;
          case frDirEnum::U:
            node.adjEdgeMask |= kEdgeU;
            nodes_[getIdx(x, y, z + 1)].adjEdgeMask |= kEdgeD;
            sol = true;
            break;
          default:;
        }
      } else {
        // std::cout <<"not valid edge";
      }
    }
    return sol;
  }
  bool removeEdge(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    bool sol = false;
    correct(x, y, z, dir);
    if (isValid(x, y, z, dir)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.adjEdgeMask &= ~kEdgeE;
          nodes_[getIdx(x + 1, y, z)].adjEdgeMask &= ~kEdgeW;
          sol = true;
          break;
        case frDirEnum::N:
          node.adjEdgeMask &= ~kEdgeN;
          nodes_[getIdx(x, y + 1, z)].adjEdgeMask &= ~kEdgeS;
          sol = true;
          break;
        case frDirEnum::U:
          node.adjEdgeMask &= ~kEdgeU;
          nodes_[getIdx(x, y, z + 1)].adjEdgeMask &= ~kEdgeD;
          sol = true;
          break;
        default:;
      }
    }
    return sol;
  }
  void setBlocked(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.isBlockedEast = true;
          break;
        case frDirEnum::N:
          node.isBlockedNorth = true;
          break;
        case frDirEnum::U:
          node.isBlockedUp = true;
          break;
        default:;
      }
    }
  }
  void resetBlocked(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.isBlockedEast = false;
          break;
        case frDirEnum::N:
          node.isBlockedNorth = false;
          break;
        case frDirEnum::U:
          node.isBlockedUp = false;
          break;
        default:;
      }
    }
  }
  void addRouteShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      addNdrCount(idx, &NdrCounts::routeShapePlanar);
    } else if (incByte(counts_[idx].routeShapePlanar)) {
      nodes_[idx].hasRouteShapePlanar = 1;
    }
  }
  void addRouteShapeCostVia(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      addNdrCount(idx, &NdrCounts::routeShapeVia);
    } else if (incByte(counts_[idx].routeShapeVia)) {
      nodes_[idx].hasRouteShapeVia = 1;
    }
  }
  void subRouteShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      subNdrCount(idx, &NdrCounts::routeShapePlanar);
    } else if (decByte(counts_[idx].routeShapePlanar)) {
      nodes_[idx].hasRouteShapePlanar = 0;
    }
  }
  void subRouteShapeCostVia(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      subNdrCount(idx, &NdrCounts::routeShapeVia);
    } else if (decByte(counts_[idx].routeShapeVia)) {
      nodes_[idx].hasRouteShapeVia = 0;
    }
  }
  void resetRouteShapeCostVia(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      setNdrCount(idx, &NdrCounts::routeShapeVia, 0);
    } else {
      counts_[idx].routeShapeVia = 0;
      nodes_[idx].hasRouteShapeVia = 0;
    }
  }
  void addMarkerCostPlanarTrack(frMIdx x,
                                frMIdx y,
                                frMIdx z,
                                std::vector<frMIdx>& newly_marked)
  {
    if (!isValid(x, y, z)) {
      return;
    }
    const frMIdx idx = getIdx(x, y, z);
    if (idx < spare_line_start_) {
      addMarkerCostPlanarByIdx(idx, newly_marked);
    }
  }
  void addMarkerCostPlanarRangeX(frMIdx x_lo,
                                 frMIdx x_hi,
                                 frMIdx y,
                                 frMIdx z,
                                 std::vector<frMIdx>& newly_marked)
  {
    if (y < node_y_lo_ || y > node_y_hi_ || z < 0
        || z >= static_cast<frMIdx>(zCoords_.size())) {
      return;
    }
    const frMIdx lo = std::max(x_lo, node_x_lo_);
    const frMIdx hi = std::min(x_hi, node_x_hi_);
    if (lo > hi) {
      return;
    }
    const frMIdx base = line_base_[z];
    if (getZDir(z) == odb::dbTechLayerDir::HORIZONTAL) {
      const frMIdx line_start = line_start_[base + (y - node_y_lo_)];
      if (line_start == spare_line_start_) {
        return;
      }
      addMarkerCostPlanarContiguous(
          line_start + (lo - node_x_lo_), hi - lo + 1, newly_marked);
    } else {
      const frMIdx y_off = y - node_y_lo_;
      for (frMIdx x = lo; x <= hi; ++x) {
        const frMIdx line_start = line_start_[base + (x - node_x_lo_)];
        if (line_start != spare_line_start_) {
          addMarkerCostPlanarByIdx(line_start + y_off, newly_marked);
        }
      }
    }
  }
  void addMarkerCostPlanarRangeY(frMIdx x,
                                 frMIdx y_lo,
                                 frMIdx y_hi,
                                 frMIdx z,
                                 std::vector<frMIdx>& newly_marked)
  {
    if (x < node_x_lo_ || x > node_x_hi_ || z < 0
        || z >= static_cast<frMIdx>(zCoords_.size())) {
      return;
    }
    const frMIdx lo = std::max(y_lo, node_y_lo_);
    const frMIdx hi = std::min(y_hi, node_y_hi_);
    if (lo > hi) {
      return;
    }
    const frMIdx base = line_base_[z];
    if (getZDir(z) != odb::dbTechLayerDir::HORIZONTAL) {
      const frMIdx line_start = line_start_[base + (x - node_x_lo_)];
      if (line_start == spare_line_start_) {
        return;
      }
      addMarkerCostPlanarContiguous(
          line_start + (lo - node_y_lo_), hi - lo + 1, newly_marked);
    } else {
      const frMIdx x_off = x - node_x_lo_;
      for (frMIdx y = lo; y <= hi; ++y) {
        const frMIdx line_start = line_start_[base + (y - node_y_lo_)];
        if (line_start != spare_line_start_) {
          addMarkerCostPlanarByIdx(line_start + x_off, newly_marked);
        }
      }
    }
  }
  bool getValidIdx(frMIdx x, frMIdx y, frMIdx z, frMIdx& idx) const
  {
    if (!isValid(x, y, z)) {
      return false;
    }
    const frMIdx candidate = getIdx(x, y, z);
    if (candidate >= spare_line_start_) {
      return false;
    }
    idx = candidate;
    return true;
  }
  bool addMarkerCostViaByIdx(frMIdx idx, std::vector<frMIdx>& newly_marked)
  {
    NodeCounts& cnt = counts_[idx];
    if (cnt.inViaHistory != 0) {
      return false;
    }
    cnt.inViaHistory = 1;
    if (incByte(cnt.markerVia, 10)) {
      nodes_[idx].hasMarkerVia = 1;
    }
    newly_marked.push_back(idx);
    return true;
  }
  bool decayMarkerCostPlanarByIdx(frMIdx idx, float d)
  {
    if (decayByte(counts_[idx].markerPlanar, d)) {
      nodes_[idx].hasMarkerPlanar = 0;
      return true;
    }
    return false;
  }
  bool decayMarkerCostViaByIdx(frMIdx idx, float d)
  {
    NodeCounts& cnt = counts_[idx];
    if (decayByte(cnt.markerVia, d)) {
      nodes_[idx].hasMarkerVia = 0;
      cnt.inViaHistory = 0;
      return true;
    }
    return false;
  }
  void addMarkerCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (!isValid(x, y, z)) {
      return;
    }
    const frMIdx idx = getIdx(x, y, z);
    if (dir == frDirEnum::E || dir == frDirEnum::N) {
      if (incByte(counts_[idx].markerPlanar, 10)) {
        nodes_[idx].hasMarkerPlanar = 1;
      }
    } else if (dir == frDirEnum::U && incByte(counts_[idx].markerVia, 10)) {
      nodes_[idx].hasMarkerVia = 1;
    }
  }
  bool decayMarkerCostPlanar(frMIdx x, frMIdx y, frMIdx z)
  {
    if (!isValid(x, y, z)) {
      return true;
    }
    const frMIdx idx = getIdx(x, y, z);
    CostByte& c = counts_[idx].markerPlanar;
    if (c > 0) {
      --c;
    }
    if (c == 0) {
      nodes_[idx].hasMarkerPlanar = 0;
      return true;
    }
    return false;
  }
  bool decayMarkerCostVia(frMIdx x, frMIdx y, frMIdx z)
  {
    if (!isValid(x, y, z)) {
      return true;
    }
    const frMIdx idx = getIdx(x, y, z);
    CostByte& c = counts_[idx].markerVia;
    if (c > 0) {
      --c;
    }
    if (c == 0) {
      nodes_[idx].hasMarkerVia = 0;
      return true;
    }
    return false;
  }
  bool decayMarkerCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir, float d)
  {
    correct(x, y, z, dir);
    if (!isValid(x, y, z)) {
      return true;
    }
    const frMIdx idx = getIdx(x, y, z);
    if (dir == frDirEnum::E || dir == frDirEnum::N) {
      if (decayByte(counts_[idx].markerPlanar, d)) {
        nodes_[idx].hasMarkerPlanar = 0;
        return true;
      }
      return false;
    }
    if (dir == frDirEnum::U) {
      if (decayByte(counts_[idx].markerVia, d)) {
        nodes_[idx].hasMarkerVia = 0;
        return true;
      }
      return false;
    }
    return true;
  }
  void addFixedShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      addNdrCount(idx, &NdrCounts::fixedShapePlanarHorz);
      addNdrCount(idx, &NdrCounts::fixedShapePlanarVert);
      return;
    }
    NodeCounts& cnt = counts_[idx];
    if (incByte(cnt.fixedShapePlanarHorz)) {
      nodes_[idx].hasFixedShapePlanarHorz = 1;
    }
    if (incByte(cnt.fixedShapePlanarVert)) {
      nodes_[idx].hasFixedShapePlanarVert = 1;
    }
  }
  void setFixedShapeCostPlanarVert(frMIdx idx, frUInt4 c, bool ndr = false)
  {
    if (ndr) {
      setNdrCount(idx, &NdrCounts::fixedShapePlanarVert, c);
    } else {
      const CostByte val = static_cast<CostByte>(c);
      counts_[idx].fixedShapePlanarVert = val;
      nodes_[idx].hasFixedShapePlanarVert = (val != 0);
    }
  }
  void setFixedShapeCostPlanarHorz(frMIdx idx, frUInt4 c, bool ndr = false)
  {
    if (ndr) {
      setNdrCount(idx, &NdrCounts::fixedShapePlanarHorz, c);
    } else {
      const CostByte val = static_cast<CostByte>(c);
      counts_[idx].fixedShapePlanarHorz = val;
      nodes_[idx].hasFixedShapePlanarHorz = (val != 0);
    }
  }
  void addFixedShapeCostVia(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      addNdrCount(idx, &NdrCounts::fixedShapeVia);
    } else if (incByte(counts_[idx].fixedShapeVia)) {
      nodes_[idx].hasFixedShapeVia = 1;
    }
  }
  void setFixedShapeCostVia(frMIdx idx, frUInt4 c, bool ndr = false)
  {
    if (ndr) {
      setNdrCount(idx, &NdrCounts::fixedShapeVia, c);
    } else {
      const CostByte val = static_cast<CostByte>(c);
      counts_[idx].fixedShapeVia = val;
      nodes_[idx].hasFixedShapeVia = (val != 0);
    }
  }
  void subFixedShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      subNdrCount(idx, &NdrCounts::fixedShapePlanarHorz);
      subNdrCount(idx, &NdrCounts::fixedShapePlanarVert);
      return;
    }
    NodeCounts& cnt = counts_[idx];
    if (decByte(cnt.fixedShapePlanarHorz)) {
      nodes_[idx].hasFixedShapePlanarHorz = 0;
    }
    if (decByte(cnt.fixedShapePlanarVert)) {
      nodes_[idx].hasFixedShapePlanarVert = 0;
    }
  }
  void subFixedShapeCostVia(frMIdx idx, bool ndr = false)
  {
    if (ndr) {
      subNdrCount(idx, &NdrCounts::fixedShapeVia);
    } else if (decByte(counts_[idx].fixedShapeVia)) {
      nodes_[idx].hasFixedShapeVia = 0;
    }
  }

  // unsafe access, no idx check
  void setSrc(frMIdx x, frMIdx y, frMIdx z)
  {
    const frMIdx idx = getIdx(x, y, z);
    if (!nodes_[idx].isSrc) {
      nodes_[idx].isSrc = 1;
      dirtySrcs_.push_back(idx);
    }
  }
  void setSrc(const FlexMazeIdx& mi) { setSrc(mi.x(), mi.y(), mi.z()); }
  // unsafe access, no idx check
  void setDst(frMIdx x, frMIdx y, frMIdx z)
  {
    const frMIdx idx = getIdx(x, y, z);
    if (!nodes_[idx].isDst) {
      nodes_[idx].isDst = 1;
      dirtyDsts_.push_back(idx);
    }
  }
  void setDst(const FlexMazeIdx& mi) { setDst(mi.x(), mi.y(), mi.z()); }
  // unsafe access
  void setSVia(frMIdx x, frMIdx y, frMIdx z)
  {
    nodes_[getIdx(x, y, z)].hasSpecialVia = true;
  }
  void setOverrideShapeCostVia(frMIdx x, frMIdx y, frMIdx z)
  {
    nodes_[getIdx(x, y, z)].overrideShapeCostVia = true;
  }
  void resetOverrideShapeCostVia(frMIdx x, frMIdx y, frMIdx z)
  {
    nodes_[getIdx(x, y, z)].overrideShapeCostVia = false;
  }
  void setGridCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.hasGridCostEast = true;
          break;
        case frDirEnum::N:
          node.hasGridCostNorth = true;
          break;
        case frDirEnum::U:
          node.hasGridCostUp = true;
          break;
        default:;
      }
    }
  }
  void setApCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.hasApCostEast = true;
          break;
        case frDirEnum::N:
          node.hasApCostNorth = true;
          break;
        case frDirEnum::U:
          node.hasApCostUp = true;
          break;
        default:;
      }
    }
  }
  void setGridCostE(frMIdx x, frMIdx y, frMIdx z)
  {
    if (marking_lines_) {
      return;
    }
    nodes_[getIdx(x, y, z)].hasGridCostEast = true;
  }
  void setGridCostN(frMIdx x, frMIdx y, frMIdx z)
  {
    if (marking_lines_) {
      return;
    }
    nodes_[getIdx(x, y, z)].hasGridCostNorth = true;
  }
  void setGridCostU(frMIdx x, frMIdx y, frMIdx z)
  {
    if (marking_lines_) {
      return;
    }
    nodes_[getIdx(x, y, z)].hasGridCostUp = true;
  }
  // unsafe access, no idx check
  void resetSrc(frMIdx x, frMIdx y, frMIdx z)
  {
    nodes_[getIdx(x, y, z)].isSrc = 0;
  }
  void resetSrc(const FlexMazeIdx& mi)
  {
    nodes_[getIdx(mi.x(), mi.y(), mi.z())].isSrc = 0;
  }
  // unsafe access, no idx check
  void resetDst(frMIdx x, frMIdx y, frMIdx z)
  {
    nodes_[getIdx(x, y, z)].isDst = 0;
  }
  void resetDst(const FlexMazeIdx& mi)
  {
    nodes_[getIdx(mi.x(), mi.y(), mi.z())].isDst = 0;
  }
  void resetGridCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.hasGridCostEast = false;
          break;
        case frDirEnum::N:
          node.hasGridCostNorth = false;
          break;
        case frDirEnum::U:
          node.hasGridCostUp = false;
          break;
        default:;
      }
    }
  }
  void resetApCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          node.hasApCostEast = false;
          break;
        case frDirEnum::N:
          node.hasApCostNorth = false;
          break;
        case frDirEnum::U:
          node.hasApCostUp = false;
          break;
        default:;
      }
    }
  }

  bool hasGuide(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    reverse(x, y, z, dir);
    return nodeHasGuide(nodes_[getIdx(x, y, z)]);
  }
  // must be safe access because idx1 and idx2 may be invalid
  void setGuide(frMIdx x1, frMIdx y1, frMIdx x2, frMIdx y2, frMIdx z)
  {
    if (!clipToNodes(x1, y1, x2, y2)) {
      return;
    }
    const uint8_t val = defaultGuide_ ? 0 : 1;
    switch (getZDir(z).getValue()) {
      case odb::dbTechLayerDir::HORIZONTAL:
        for (int i = y1; i <= y2; i++) {
          const frMIdx idx1 = getIdx(x1, i, z);
          const frMIdx idx2 = getIdx(x2, i, z);
          for (frMIdx idx = idx1; idx <= idx2; ++idx) {
            nodes_[idx].guideDiffersFromDefault = val;
          }
        }
        break;
      case odb::dbTechLayerDir::VERTICAL:
        for (int i = x1; i <= x2; i++) {
          const frMIdx idx1 = getIdx(i, y1, z);
          const frMIdx idx2 = getIdx(i, y2, z);
          for (frMIdx idx = idx1; idx <= idx2; ++idx) {
            nodes_[idx].guideDiffersFromDefault = val;
          }
        }
        break;
      case odb::dbTechLayerDir::NONE:
        std::cout << "Error: Invalid preferred direction on layer " << z << ".";
        break;
    }
  }
  void resetGuide(frMIdx x1, frMIdx y1, frMIdx x2, frMIdx y2, frMIdx z)
  {
    if (!clipToNodes(x1, y1, x2, y2)) {
      return;
    }
    const uint8_t val = defaultGuide_ ? 1 : 0;
    switch (getZDir(z).getValue()) {
      case odb::dbTechLayerDir::HORIZONTAL:
        for (int i = y1; i <= y2; i++) {
          const frMIdx idx1 = getIdx(x1, i, z);
          const frMIdx idx2 = getIdx(x2, i, z);
          for (frMIdx idx = idx1; idx <= idx2; ++idx) {
            nodes_[idx].guideDiffersFromDefault = val;
          }
        }
        break;
      case odb::dbTechLayerDir::VERTICAL:
        for (int i = x1; i <= x2; i++) {
          const frMIdx idx1 = getIdx(i, y1, z);
          const frMIdx idx2 = getIdx(i, y2, z);
          for (frMIdx idx = idx1; idx <= idx2; ++idx) {
            nodes_[idx].guideDiffersFromDefault = val;
          }
        }
        break;
      case odb::dbTechLayerDir::NONE:
        std::cout << "Error: Invalid preferred direction on layer " << z << ".";
        break;
    }
  }
  void setGraphics(AbstractDRGraphics* g) { graphics_ = g; }

  void setNDR(frNonDefaultRule* ndr) { ndr_ = ndr; }

  // Per-net multiplier on the cost of wiring against a layer's preferred
  // direction, used to implement the routing watermark of Kahng et al.,
  // "Robust IP Watermarking Methodologies for Physical Design" (ISPD'98):
  // watermark nets pay a strongly inflated grid cost on wrong-way edges, which
  // approximates the IC Craftsman "limit way = 1" rule.  A value of 1.0 (the
  // default) leaves the router's behavior unchanged.
  void setWrongWayWatermarkMultiplier(float m)
  {
    if (!isValidWatermarkStrength(m)) {
      logger_->error(
          utl::DRT, 803, "Invalid routing watermark multiplier: {}.", m);
    }
    wrong_way_watermark_multiplier_ = m;
  }
  float getWrongWayWatermarkMultiplier() const
  {
    return wrong_way_watermark_multiplier_;
  }

  // Is a move in ``dir`` on layer ``z`` against the layer's preferred
  // direction?  That is the wiring the routing watermark penalizes, and the
  // wiring its detector measures.
  bool isWrongWayEdge(frMIdx z, frDirEnum dir) const
  {
    switch (dir) {
      case frDirEnum::E:
      case frDirEnum::W:
        return getZDir(z) == odb::dbTechLayerDir::VERTICAL;
      case frDirEnum::N:
      case frDirEnum::S:
        return getZDir(z) == odb::dbTechLayerDir::HORIZONTAL;
      default:
        return false;
    }
  }

  void setDstTaperBox(frBox3D* t) { dstTaperBox_ = t; }

  frCost getCosts(frMIdx gridX,
                  frMIdx gridY,
                  frMIdx gridZ,
                  frDirEnum dir,
                  frLayer* layer,
                  bool considerNDR,
                  bool route_with_jumpers) const;
  bool useNDRCosts(const FlexWavefrontGrid& p) const;

  frNonDefaultRule* getNDR() const { return ndr_; }
  const frBox3D* getDstTaperBox() const { return dstTaperBox_; }
  // functions
  void init(const frDesign* design,
            const odb::Rect& routeBBox,
            const odb::Rect& extBBox,
            frLayerCoordTrackPatternMap& xMap,
            frLayerCoordTrackPatternMap& yMap,
            bool initDR,
            bool followGuide);
  void print() const;
  void resetStatus();
  void resetPrevNodeDir();
  void resetSrc();
  void resetDst();
  bool search(std::vector<FlexMazeIdx>& connComps,
              drPin* nextPin,
              std::vector<FlexMazeIdx>& path,
              FlexMazeIdx& ccMazeIdx1,
              FlexMazeIdx& ccMazeIdx2,
              const odb::Point& centerPt,
              std::map<FlexMazeIdx, frBox3D*>& mazeIdx2TaperBox,
              bool route_with_jumpers);
  void setCost(frUInt4 drcCostIn,
               frUInt4 markerCostIn,
               frUInt4 FixedShapeCostIn)
  {
    ggDRCCost_ = drcCostIn;
    ggMarkerCost_ = markerCostIn;
    ggFixedShapeCost_ = FixedShapeCostIn;
  }
  frCoord getHalfViaEncArea(frMIdx z, bool isLayer1) const
  {
    return (isLayer1 ? (*halfViaEncArea_)[z].first
                     : (*halfViaEncArea_)[z].second);
  }
  int nTracksX() { return xCoords_.size(); }
  int nTracksY() { return yCoords_.size(); }
  void cleanup()
  {
    nodes_.clear();
    nodes_.shrink_to_fit();
    counts_.clear();
    counts_.shrink_to_fit();
    ndrCounts_.clear();
    ndrCounts_.shrink_to_fit();
    line_base_.clear();
    line_base_.shrink_to_fit();
    line_start_.clear();
    line_start_.shrink_to_fit();
    dirtyPrevDirs_.clear();
    dirtyPrevDirs_.shrink_to_fit();
    dirtySrcs_.clear();
    dirtySrcs_.shrink_to_fit();
    dirtyDsts_.clear();
    dirtyDsts_.shrink_to_fit();
    defaultGuide_ = false;
    node_x_lo_ = 0;
    node_x_hi_ = -1;
    node_y_lo_ = 0;
    node_y_hi_ = -1;
    xCoords_.clear();
    xCoords_.shrink_to_fit();
    yCoords_.clear();
    yCoords_.shrink_to_fit();
    zCoords_.clear();
    zCoords_.shrink_to_fit();
    zHeights_.clear();
    zHeights_.shrink_to_fit();
    layerRouteDirections_.clear();
    layerRouteDirections_.shrink_to_fit();
    ap_locs_.clear();
    ap_locs_.shrink_to_fit();
    wavefront_.cleanup();
    wavefront_.fit();
  }

  void printNode(frMIdx x, frMIdx y, frMIdx z)
  {
    const frMIdx idx = getIdx(x, y, z);
    const Node& n = nodes_[idx];
    const NodeCounts& cnt = counts_[idx];
    std::cout << "\nNode ( " << x << " " << y << " " << z << " ) (idx) / "
              << " ( " << xCoords_[x] << " " << yCoords_[y] << " ) (coords)\n";
    std::cout << "hasEastEdge " << ((n.adjEdgeMask & kEdgeE) != 0) << "\n";
    std::cout << "hasNorthEdge " << ((n.adjEdgeMask & kEdgeN) != 0) << "\n";
    std::cout << "hasUpEdge " << ((n.adjEdgeMask & kEdgeU) != 0) << "\n";
    std::cout << "isBlockedEast " << +n.isBlockedEast << "\n";
    std::cout << "isBlockedNorth " << +n.isBlockedNorth << "\n";
    std::cout << "isBlockedUp " << +n.isBlockedUp << "\n";
    std::cout << "hasSpecialVia " << +n.hasSpecialVia << "\n";
    std::cout << "overrideShapeCostVia " << +n.overrideShapeCostVia << "\n";
    std::cout << "hasGridCostEast " << +n.hasGridCostEast << "\n";
    std::cout << "hasGridCostNorth " << +n.hasGridCostNorth << "\n";
    std::cout << "hasGridCostUp " << +n.hasGridCostUp << "\n";
    std::cout << "routeShapeCostPlanar " << +cnt.routeShapePlanar << "\n";
    std::cout << "routeShapeCostVia " << +cnt.routeShapeVia << "\n";
    std::cout << "markerCostPlanar " << +cnt.markerPlanar << "\n";
    std::cout << "markerCostVia " << +cnt.markerVia << "\n";
    std::cout << "fixedShapeCostVia " << +cnt.fixedShapeVia << "\n";
    std::cout << "fixedShapeCostPlanarHorz " << +cnt.fixedShapePlanarHorz
              << "\n";
    std::cout << "fixedShapeCostPlanarVert " << +cnt.fixedShapePlanarVert
              << "\n";
  }

  void addAccessPointLocation(frLayerNum layer_num,
                              frCoord x_coord,
                              frCoord y_coord);

  bool isAccessPointLocation(frLayerNum layer_num,
                             frCoord x_coord,
                             frCoord y_coord) const;

 private:
  frTechObject* tech_ = nullptr;
  utl::Logger* logger_ = nullptr;
  FlexDRWorker* drWorker_ = nullptr;
  RouterConfiguration* router_cfg_ = nullptr;
  AbstractDRGraphics* graphics_ = nullptr;  // owned by FlexDR

#ifdef DEBUG_DRT_UNDERFLOW
  static constexpr int cost_bits = 16;
  using CostByte = uint16_t;
  // Unstored lines share one spare line, which pools their cost counts, so
  // the underflow checks need every line stored.
  static constexpr bool kStoreAllLines = true;
#else
  static constexpr int cost_bits = 8;
  using CostByte = uint8_t;
  static constexpr bool kStoreAllLines = false;
#endif
  static constexpr uint8_t kEdgeD = 1u << (static_cast<int>(frDirEnum::D) - 1);
  static constexpr uint8_t kEdgeS = 1u << (static_cast<int>(frDirEnum::S) - 1);
  static constexpr uint8_t kEdgeW = 1u << (static_cast<int>(frDirEnum::W) - 1);
  static constexpr uint8_t kEdgeE = 1u << (static_cast<int>(frDirEnum::E) - 1);
  static constexpr uint8_t kEdgeN = 1u << (static_cast<int>(frDirEnum::N) - 1);
  static constexpr uint8_t kEdgeU = 1u << (static_cast<int>(frDirEnum::U) - 1);

  struct Node
  {
    Node() { std::memset(this, 0, sizeof(Node)); }
    uint32_t adjEdgeMask : 6;
    uint32_t isBlockedEast : 1;
    uint32_t isBlockedNorth : 1;
    uint32_t isBlockedUp : 1;
    uint32_t isSrc : 1;
    uint32_t isDst : 1;
    uint32_t hasSpecialVia : 1;
    uint32_t overrideShapeCostVia : 1;
    uint32_t hasGridCostEast : 1;
    uint32_t hasGridCostNorth : 1;
    uint32_t hasGridCostUp : 1;
    uint32_t hasApCostEast : 1;
    uint32_t hasApCostNorth : 1;
    uint32_t hasApCostUp : 1;
    uint32_t prevDir : 3;
    // XORed with defaultGuide_ so zero-initialized nodes match the default
    // without a pass over nodes_. 0 means no guide when followGuide is
    // true, or in guide when false. Read via nodeHasGuide().
    uint32_t guideDiffersFromDefault : 1;
    // Exactly two collinear planar edges and no via edge.
    uint32_t isPassThrough : 1;
    uint32_t hasRouteShapePlanar : 1;
    uint32_t hasRouteShapeVia : 1;
    uint32_t hasMarkerPlanar : 1;
    uint32_t hasMarkerVia : 1;
    uint32_t hasFixedShapeVia : 1;
    uint32_t hasFixedShapePlanarHorz : 1;
    uint32_t hasFixedShapePlanarVert : 1;
    uint32_t hasAnyNdr : 1;
  };
  static_assert(sizeof(Node) == 4);

  struct NodeCounts
  {
    CostByte routeShapePlanar = 0;
    CostByte routeShapeVia = 0;
    CostByte markerPlanar = 0;
    CostByte markerVia = 0;
    CostByte fixedShapeVia = 0;
    CostByte fixedShapePlanarHorz = 0;
    CostByte fixedShapePlanarVert = 0;
    // Node is currently tracked in FlexDRWorker::viaHistoryIdxs_.
    uint8_t inViaHistory = 0;
  };
#ifndef DEBUG_DRT_UNDERFLOW
  static_assert(sizeof(NodeCounts) == 8);
#endif

  struct NdrCounts
  {
    CostByte routeShapePlanar = 0;
    CostByte routeShapeVia = 0;
    CostByte fixedShapeVia = 0;
    CostByte fixedShapePlanarHorz = 0;
    CostByte fixedShapePlanarVert = 0;
  };
#ifndef DEBUG_DRT_UNDERFLOW
  static_assert(sizeof(NdrCounts) == 5);
#endif

  bool incByte(CostByte& c, CostByte delta = 1)
  {
    const bool was_zero = (c == 0);
    c = addToByte(c, delta);
    return was_zero;
  }
  bool decByte(CostByte& c)
  {
    c = subFromByte(c, 1);
    return c == 0;
  }
  static bool decayByte(CostByte& c, float d)
  {
    int currCost = c;
    currCost *= d;
    currCost = std::max(0, currCost);
    c = currCost;
    return c == 0;
  }
  frVector<NdrCounts>& ensureNdrCounts()
  {
    if (ndrCounts_.empty()) {
      ndrCounts_.resize(nodes_.size(), NdrCounts());
    }
    return ndrCounts_;
  }
  // Requires `node` to be an element of `nodes_`.
  const NdrCounts& ndrCountsFor(const Node& node) const
  {
    assert(&node >= nodes_.data() && &node < nodes_.data() + nodes_.size());
    return ndrCounts_[static_cast<size_t>(&node - nodes_.data())];
  }
  void updateNdrFlag(frMIdx idx, const NdrCounts& nc)
  {
    nodes_[idx].hasAnyNdr = nc.routeShapePlanar != 0 || nc.routeShapeVia != 0
                            || nc.fixedShapeVia != 0
                            || nc.fixedShapePlanarHorz != 0
                            || nc.fixedShapePlanarVert != 0;
  }
  void addNdrCount(frMIdx idx, CostByte NdrCounts::* field)
  {
    NdrCounts& nc = ensureNdrCounts()[idx];
    nc.*field = addToByte(nc.*field, 1);
    nodes_[idx].hasAnyNdr = 1;
  }
  void subNdrCount(frMIdx idx, CostByte NdrCounts::* field)
  {
    if (ndrCounts_.empty()) {
      (void) subFromByte(0, 1);
      return;
    }
    NdrCounts& nc = ndrCounts_[idx];
    if (decByte(nc.*field)) {
      updateNdrFlag(idx, nc);
    }
  }
  void setNdrCount(frMIdx idx, CostByte NdrCounts::* field, frUInt4 c)
  {
    const CostByte val = static_cast<CostByte>(c);
    if (val == 0 && ndrCounts_.empty()) {
      return;
    }
    NdrCounts& nc = ensureNdrCounts()[idx];
    nc.*field = val;
    updateNdrFlag(idx, nc);
  }
  bool nodeHasGuide(const Node& node) const
  {
    return static_cast<bool>(node.guideDiffersFromDefault) ^ defaultGuide_;
  }
  // The per-node arrays hold the nodes of the route box and one more on each
  // side in x and y, which is as far as a read from a route-box node reaches.
  // The coordinate vectors span the ext box, so maze indices outside this range
  // name a location that has no node.
  frVector<Node> nodes_;
  frVector<NodeCounts> counts_;
  frVector<NdrCounts> ndrCounts_;
  // The nodes of a layer lie on lines along its preferred direction: rows on a
  // horizontal layer and columns on a vertical one. Only lines that have an
  // edge store state, unless kStoreAllLines. line_start_[line_base_[z] + line]
  // is the index of the line's first node. Every unstored line shares the spare
  // line at spare_line_start_, whose state is never read for a node with an
  // edge.
  std::vector<frMIdx> line_base_;
  std::vector<frMIdx> line_start_;
  frMIdx spare_line_start_ = 0;
  // While true, addEdge only records the lines its edge touches.
  bool marking_lines_ = false;
  bool defaultGuide_ = false;
  std::vector<frMIdx> dirtyPrevDirs_;
  std::vector<frMIdx> dirtySrcs_;
  std::vector<frMIdx> dirtyDsts_;
  // The x and y index range of the nodes, both ends included.
  frMIdx node_x_lo_ = 0;
  frMIdx node_x_hi_ = -1;
  frMIdx node_y_lo_ = 0;
  frMIdx node_y_hi_ = -1;
  frVector<frCoord> xCoords_;
  frVector<frCoord> yCoords_;
  frVector<frLayerNum> zCoords_;
  frVector<frCoord> zHeights_;  // accumulated Z diff
  std::vector<odb::dbTechLayerDir> layerRouteDirections_;
  odb::Rect dieBox_;
  frUInt4 ggDRCCost_ = 0;
  frUInt4 ggMarkerCost_ = 0;
  frUInt4 ggFixedShapeCost_ = 0;
  // Watermark: multiplier on wrong-way edges of the net currently being
  // routed.  1.0 = no change.  See setWrongWayWatermarkMultiplier().
  float wrong_way_watermark_multiplier_ = 1.0f;
  // temporary variables
  FlexWavefront wavefront_;
  const std::vector<std::pair<frCoord, frCoord>>* halfViaEncArea_
      = nullptr;  // std::pair<layer1area, layer2area>
  // ndr related
  frNonDefaultRule* ndr_ = nullptr;
  const frBox3D* dstTaperBox_
      = nullptr;  // taper box for the current dest pin in the search

  // locations of access points. The vector is indexed by layer number.
  frVector<std::set<odb::Point>> ap_locs_;
  std::ofstream dump_file_;
  bool debug_{false};
  frUInt4 curr_id_{1};

  void printExpansion(const FlexWavefrontGrid& currGrid,
                      const std::string& keyword);
  // unsafe access, no idx check
  void setPrevAstarNodeDir(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    const frMIdx idx = getIdx(x, y, z);
    if (nodes_[idx].prevDir == 0 && dir != frDirEnum::UNKNOWN) {
      dirtyPrevDirs_.push_back(idx);
    }
    nodes_[idx].prevDir = static_cast<uint8_t>(dir);
  }

  // unsafe access, no check
  frDirEnum getPrevAstarNodeDir(const FlexMazeIdx& idx) const
  {
    return static_cast<frDirEnum>(
        nodes_[getIdx(idx.x(), idx.y(), idx.z())].prevDir);
  }

  // unsafe access, no check
  bool isSrc(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].isSrc != 0;
  }
  // unsafe access, no check
  bool isDst(frMIdx x, frMIdx y, frMIdx z) const
  {
    return nodes_[getIdx(x, y, z)].isDst != 0;
  }
  bool isDst(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    getNextGrid(x, y, z, dir);
    return nodes_[getIdx(x, y, z)].isDst != 0;
  }

  // internal getters
  // unsafe access, the node must exist (see isValid)
  // Nodes on lines without stored state share the nodes of the spare line.
  frMIdx getIdx(frMIdx xIdx, frMIdx yIdx, frMIdx zIdx) const
  {
    const frMIdx x = xIdx - node_x_lo_;
    const frMIdx y = yIdx - node_y_lo_;
    const bool horz = getZDir(zIdx) == odb::dbTechLayerDir::HORIZONTAL;
    return line_start_[line_base_[zIdx] + (horz ? y : x)] + (horz ? x : y);
  }
  // Records that the line through (x, y, z) along the layer's preferred
  // direction needs stored state.
  void markLineStored(frMIdx x, frMIdx y, frMIdx z);
  // Sets line_base_ and clears line_start_ for the current node range.
  void initLineTables();
  // Narrows an x and y index range to the nodes that have state. Returns false
  // when none are left.
  bool clipToNodes(frMIdx& x1, frMIdx& y1, frMIdx& x2, frMIdx& y2) const;

  frUInt4 addToByte(frUInt4 augend, frUInt4 summand)
  {
    frUInt4 result = augend + summand;
    constexpr frUInt4 limit = (1u << cost_bits) - 1;
#ifdef DEBUG_DRT_UNDERFLOW
    if (result > limit) {
      logger_->error(utl::DRT, 550, "addToByte overflow");
    }
#else
    result = std::min(result, limit);
#endif
    return result;
  }

  frUInt4 subFromByte(frUInt4 minuend, frUInt4 subtrahend)
  {
#ifdef DEBUG_DRT_UNDERFLOW
    if (subtrahend > minuend) {
      logger_->error(utl::DRT, 551, "subFromByte underflow");
    }
#endif
    return std::max((int) (minuend - subtrahend), 0);
  }

  // internal utility
  static frDirEnum oppositeDir(frDirEnum dir)
  {
    static_assert(int(frDirEnum::D) + int(frDirEnum::U) == 7
                  && int(frDirEnum::S) + int(frDirEnum::N) == 7
                  && int(frDirEnum::W) + int(frDirEnum::E) == 7);
    return dir == frDirEnum::UNKNOWN ? dir
                                     : static_cast<frDirEnum>(7 - int(dir));
  }

  void correct(frMIdx& x, frMIdx& y, frMIdx& z, frDirEnum& dir) const
  {
    bool is_w = (dir == frDirEnum::W);
    bool is_s = (dir == frDirEnum::S);
    bool is_d = (dir == frDirEnum::D);
    x -= is_w;
    y -= is_s;
    z -= is_d;
    dir = (is_w | is_s | is_d) ? oppositeDir(dir) : dir;
  }

  void reverse(frMIdx& x, frMIdx& y, frMIdx& z, frDirEnum& dir) const
  {
    x += (dir == frDirEnum::E) - (dir == frDirEnum::W);
    y += (dir == frDirEnum::N) - (dir == frDirEnum::S);
    z += (dir == frDirEnum::U) - (dir == frDirEnum::D);
    dir = oppositeDir(dir);
  }
  // True when a search step ends at the node: every node but a pass-through
  // node that is neither a source nor a destination.
  static bool isSearchStop(const Node& node)
  {
    return !node.isPassThrough || node.isSrc || node.isDst;
  }
  bool isSearchStop(frMIdx x, frMIdx y, frMIdx z) const
  {
    return isSearchStop(nodes_[getIdx(x, y, z)]);
  }
  // A search step moves one edge in z, or in x or y on to the next search
  // stop, crossing any pass-through nodes on the way.
  void getNextSearchGrid(frMIdx& gridX,
                         frMIdx& gridY,
                         frMIdx& gridZ,
                         frDirEnum dir) const;
  void getPrevSearchGrid(frMIdx& gridX,
                         frMIdx& gridY,
                         frMIdx& gridZ,
                         frDirEnum dir) const;
  // Sets isPassThrough on every node from its edges.
  void initPassThrough();
  frMIdx getLowerBoundIndex(const frVector<frCoord>& tracks, frCoord v) const;
  frMIdx getUpperBoundIndex(const frVector<frCoord>& tracks, frCoord v) const;

  void getPrevGrid(frMIdx& gridX,
                   frMIdx& gridY,
                   frMIdx& gridZ,
                   frDirEnum dir) const;
  void getNextGrid(frMIdx& gridX,
                   frMIdx& gridY,
                   frMIdx& gridZ,
                   frDirEnum dir) const;
  // True when the node has state.
  bool isValid(frMIdx x, frMIdx y, frMIdx z) const
  {
    return x >= node_x_lo_ && x <= node_x_hi_ && y >= node_y_lo_
           && y <= node_y_hi_ && z >= 0
           && z < static_cast<frMIdx>(zCoords_.size());
  }
  bool isValid(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    auto sol = isValid(x, y, z);
    reverse(x, y, z, dir);
    return sol && isValid(x, y, z);
  }
  // internal init utility
  void initTracks(const frDesign* design,
                  frLayerCoordTrackPatternMap& horLoc2TrackPatterns,
                  frLayerCoordTrackPatternMap& vertLoc2TrackPatterns,
                  frLayerDirMap& layerNum2PreRouteDir,
                  const odb::Rect& bbox);
  void initGrids(const frLayerCoordTrackPatternMap& xMap,
                 const frLayerCoordTrackPatternMap& yMap,
                 const frLayerDirMap& zMap,
                 const odb::Rect& routeBBox);
  // Finds the lines that can have an edge, then allocates the per-node arrays
  // for those lines.
  void initNodes(const frDesign* design,
                 const frLayerCoordTrackPatternMap& xMap,
                 const frLayerCoordTrackPatternMap& yMap,
                 const frLayerDirMap& zMap,
                 const odb::Rect& routeBBox,
                 bool initDR,
                 bool followGuide);
  // Marks every line that initEdges can give an edge, other than the edges
  // of special access points.
  void markStoredLines(const frLayerCoordTrackPatternMap& xMap,
                       const frLayerCoordTrackPatternMap& yMap,
                       const frLayerDirMap& zMap);
  // Adds via edges over each special access point, and jogs to nearby tracks
  // where a layer has no track at the point.
  void initSpecialAccessEdges(const frDesign* design,
                              frLayerCoordTrackPatternMap& xMap,
                              frLayerCoordTrackPatternMap& yMap,
                              const odb::Rect& bbox,
                              bool initDR);
  void initEdges(const frDesign* design,
                 frLayerCoordTrackPatternMap& xMap,
                 frLayerCoordTrackPatternMap& yMap,
                 const frLayerDirMap& zMap,
                 const odb::Rect& bbox,
                 bool initDR);
  struct EstCostContext
  {
    frCoord dstX1 = 0;
    frCoord dstY1 = 0;
    frCoord dstX2 = 0;
    frCoord dstY2 = 0;
    frCoord dstZHeight1 = 0;
    frCoord dstZHeight2 = 0;
    frMIdx forbiddenZ = -1;
    bool forbiddenIsH = false;
    frCoord forbiddenDstCoord = 0;
    bool checkLowerVia = false;
    bool checkUpperVia = false;
    frCost forbiddenMult = 0;
  };
  // (nextX, nextY, nextZ) is the node a step in dir reaches, and edgeLength the
  // length of the step's last edge.
  frCost getEstCost(frMIdx nextX,
                    frMIdx nextY,
                    frMIdx nextZ,
                    frDirEnum dir,
                    frCoord edgeLength,
                    const EstCostContext& estCtx) const;
  frCost getNextPathCost(const FlexWavefrontGrid& currGrid,
                         const Node& currNode,
                         const Node& nextNode,
                         const frDirEnum& dir,
                         const FlexMazeIdx& stop,
                         frCoord edgeLength,
                         frLayer* layer,
                         bool route_with_jumpers) const;
  // nextNode is the node one edge from currGrid, and stop the node the step
  // ends on.
  template <bool kWatermark>
  frCost getNextPathCostImpl(const FlexWavefrontGrid& currGrid,
                             const Node& currNode,
                             const Node& nextNode,
                             const frDirEnum& dir,
                             const FlexMazeIdx& stop,
                             frCoord edgeLength,
                             frLayer* layer,
                             bool route_with_jumpers) const;
  // Adds the costs of the planar edges from the node one edge past currGrid
  // in dir up to stop, as if each were its own step.
  template <bool kWatermark>
  void addPassThroughCosts(
      std::conditional_t<kWatermark, uint64_t, frCost>& pathCost,
      const FlexWavefrontGrid& currGrid,
      frDirEnum dir,
      const FlexMazeIdx& stop,
      frLayer* layer,
      bool route_with_jumpers) const;
  template <bool kWatermark>
  frCost getNodeEdgeCost(const Node& currNode,
                         const Node& nextNode,
                         frDirEnum dir,
                         frMIdx gridZ,
                         frCoord edgeLength,
                         frLayer* layer,
                         bool considerNDR,
                         bool route_with_jumpers) const;
  frDirEnum getLastDir(uint8_t buffer) const;
  void traceBackPath(const FlexWavefrontGrid& currGrid,
                     std::vector<FlexMazeIdx>& path,
                     std::vector<FlexMazeIdx>& root,
                     FlexMazeIdx& ccMazeIdx1,
                     FlexMazeIdx& ccMazeIdx2) const;
  // Expands currGrid and queues its successors. Returns true and writes nextOut
  // when the best successor bypasses the queue or replaces the queue top.
  bool expandWavefront(const FlexWavefrontGrid& currGrid,
                       frMIdx currNodeIdx,
                       const EstCostContext& estCtx,
                       const odb::Point& centerPt,
                       bool route_with_jumpers,
                       FlexWavefrontGrid& nextOut);
  // Returns the successor of currGrid in direction dir.
  // nextNode is the node one edge away, (gridX, gridY, gridZ) the node the
  // step ends on, and edgeLength the length of the step's first edge.
  FlexWavefrontGrid expand(const FlexWavefrontGrid& currGrid,
                           const Node& currNode,
                           const Node& nextNode,
                           frMIdx gridX,
                           frMIdx gridY,
                           frMIdx gridZ,
                           frCoord edgeLength,
                           frLayer* layer,
                           const frDirEnum& dir,
                           const EstCostContext& estCtx,
                           const odb::Point& centerPt,
                           bool route_with_jumpers);
  bool hasAlignedUpDefTrack(
      frLayerNum layerNum,
      const std::map<frLayerNum, frTrackPattern*>& xSubMap,
      const std::map<frLayerNum, frTrackPattern*>& ySubMap) const;

  void addMarkerCostPlanarByIdx(frMIdx idx, std::vector<frMIdx>& newly_marked)
  {
    if (incByte(counts_[idx].markerPlanar, 10)) {
      nodes_[idx].hasMarkerPlanar = 1;
      newly_marked.push_back(idx);
    }
  }
  void addMarkerCostPlanarContiguous(frMIdx idx,
                                     int count,
                                     std::vector<frMIdx>& newly_marked)
  {
    for (int k = 0; k < count; ++k) {
      addMarkerCostPlanarByIdx(idx + k, newly_marked);
    }
  }
  bool outOfDieVia(frMIdx x, frMIdx y, frMIdx z, const odb::Rect& dieBox);
  bool hasOutOfDieViol(frMIdx x, frMIdx y, frMIdx z);
  bool isWorkerBorder(frMIdx v, bool isVert);

  friend class FlexDRWorker;
  friend class SplitNodeCountTest;
};

}  // namespace drt
