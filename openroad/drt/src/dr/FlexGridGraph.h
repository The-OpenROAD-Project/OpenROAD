// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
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
  bool hasUpEdge(frMIdx idx) const { return nodes_[idx].hasUpEdge; }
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
  // Inlined into the maze search, where it is on the hottest path.
  [[gnu::always_inline]] bool hasEdge(frMIdx x,
                                      frMIdx y,
                                      frMIdx z,
                                      frDirEnum dir) const
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      const Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          return node.hasEastEdge;
        case frDirEnum::N:
          return node.hasNorthEdge;
        case frDirEnum::U:
          return node.hasUpEdge;
        default:
          return false;
      }
    } else {
      return false;
    }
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
      const Node& node = nodes_[getIdx(x, y, z)];
      if (dir == frDirEnum::W || dir == frDirEnum::E) {
        if (consider_ndr) {
          sol = std::max(node.fixedShapeCostPlanarHorz,
                         node.fixedShapeCostPlanarHorzNDR);
        } else {
          sol = node.fixedShapeCostPlanarHorz;
        }
      } else {
        if (consider_ndr) {
          sol = std::max(node.fixedShapeCostPlanarVert,
                         node.fixedShapeCostPlanarVertNDR);
        } else {
          sol = node.fixedShapeCostPlanarVert;
        }
      }
    } else {
      correct(x, y, z, dir);
      const Node& node = nodes_[getIdx(x, y, z)];
      if (isOverrideShapeCost(x, y, z, dir)) {
        sol = 0;
      } else {
        if (consider_ndr) {
          sol = std::max(node.fixedShapeCostVia, node.fixedShapeCostViaNDR);
        } else {
          sol = node.fixedShapeCostVia;
        }
      }
    }
    return (sol);
  }
  bool hasFixedShapeCostAdj(frMIdx x,
                            frMIdx y,
                            frMIdx z,
                            frDirEnum dir,
                            bool consider_ndr = false) const
  {
    return getFixedShapeCostAdj(x, y, z, dir, consider_ndr);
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
      auto idx = getIdx(x, y, z);
      if (consider_ndr) {
        sol = std::max(nodes_[idx].routeShapeCostPlanar,
                       nodes_[idx].routeShapeCostPlanarNDR);
      } else {
        sol = nodes_[idx].routeShapeCostPlanar;
      }
    } else {
      correct(x, y, z, dir);
      auto idx = getIdx(x, y, z);
      if (consider_ndr) {
        sol = std::max(nodes_[idx].routeShapeCostVia,
                       nodes_[idx].routeShapeCostViaNDR);
      } else {
        sol = nodes_[idx].routeShapeCostVia;
      }
    }
    return (sol);
  }
  bool hasRouteShapeCostAdj(frMIdx x,
                            frMIdx y,
                            frMIdx z,
                            frDirEnum dir,
                            bool consider_ndr = false) const
  {
    return getRouteShapeCostAdj(x, y, z, dir, consider_ndr);
  }
  // gets marker cost in the adjacent node following dir
  frUInt4 getMarkerCostAdj(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    frUInt4 sol = 0;
    // old
    if (dir != frDirEnum::D && dir != frDirEnum::U) {
      reverse(x, y, z, dir);
      auto idx = getIdx(x, y, z);
      sol += nodes_[idx].markerCostPlanar;
    } else {
      correct(x, y, z, dir);
      auto idx = getIdx(x, y, z);
      sol += nodes_[idx].markerCostVia;
    }
    return (sol);
  }
  bool hasMarkerCostAdj(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    return getMarkerCostAdj(x, y, z, dir);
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
            node.hasEastEdge = true;
            sol = true;
            break;
          case frDirEnum::N:
            node.hasNorthEdge = true;
            sol = true;
            break;
          case frDirEnum::U:
            node.hasUpEdge = true;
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
          node.hasEastEdge = false;
          sol = true;
          break;
        case frDirEnum::N:
          node.hasNorthEdge = false;
          sol = true;
          break;
        case frDirEnum::U:
          node.hasUpEdge = false;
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
    auto& node = nodes_[idx];
    if (ndr) {
      node.routeShapeCostPlanarNDR = addToByte(node.routeShapeCostPlanarNDR, 1);
    } else {
      node.routeShapeCostPlanar = addToByte(node.routeShapeCostPlanar, 1);
    }
  }
  void addRouteShapeCostVia(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.routeShapeCostViaNDR = addToByte(node.routeShapeCostViaNDR, 1);
    } else {
      node.routeShapeCostVia = addToByte(node.routeShapeCostVia, 1);
    }
  }
  void subRouteShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.routeShapeCostPlanarNDR
          = subFromByte(node.routeShapeCostPlanarNDR, 1);
    } else {
      node.routeShapeCostPlanar = subFromByte(node.routeShapeCostPlanar, 1);
    }
  }
  void subRouteShapeCostVia(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.routeShapeCostViaNDR = subFromByte(node.routeShapeCostViaNDR, 1);
    } else {
      node.routeShapeCostVia = subFromByte(node.routeShapeCostVia, 1);
    }
  }
  void resetRouteShapeCostVia(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.routeShapeCostViaNDR = 0;
    } else {
      node.routeShapeCostVia = 0;
    }
  }
  void addMarkerCostPlanar(frMIdx x, frMIdx y, frMIdx z)
  {
    if (!isValid(x, y, z)) {
      return;
    }
    auto& node = nodes_[getIdx(x, y, z)];
    node.markerCostPlanar = addToByte(node.markerCostPlanar, 10);
  }
  void addMarkerCostVia(frMIdx x, frMIdx y, frMIdx z)
  {
    if (!isValid(x, y, z)) {
      return;
    }
    auto& node = nodes_[getIdx(x, y, z)];
    node.markerCostVia = addToByte(node.markerCostVia, 10);
  }
  void addMarkerCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir)
  {
    correct(x, y, z, dir);
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
        case frDirEnum::N:
          node.markerCostPlanar = addToByte(node.markerCostPlanar, 10);
          break;
        case frDirEnum::U:
          node.markerCostVia = addToByte(node.markerCostVia, 10);
          break;
        default:;
      }
    }
  }
  bool decayMarkerCostPlanar(frMIdx x, frMIdx y, frMIdx z, float d)
  {
    if (!isValid(x, y, z)) {
      return true;
    }
    auto idx = getIdx(x, y, z);
    Node& node = nodes_[idx];
    int currCost = node.markerCostPlanar;
    currCost *= d;
    currCost = std::max(0, currCost);
    node.markerCostPlanar = currCost;
    return (currCost == 0);
  }
  bool decayMarkerCostVia(frMIdx x, frMIdx y, frMIdx z, float d)
  {
    if (!isValid(x, y, z)) {
      return true;
    }
    auto idx = getIdx(x, y, z);
    Node& node = nodes_[idx];
    int currCost = node.markerCostVia;
    currCost *= d;
    currCost = std::max(0, currCost);
    node.markerCostVia = currCost;
    return (currCost == 0);
  }
  bool decayMarkerCostPlanar(frMIdx x, frMIdx y, frMIdx z)
  {
    if (!isValid(x, y, z)) {
      return true;
    }
    auto idx = getIdx(x, y, z);
    Node& node = nodes_[idx];
    int currCost = node.markerCostPlanar;
    currCost--;
    currCost = std::max(0, currCost);
    node.markerCostPlanar = currCost;
    return (currCost == 0);
  }
  bool decayMarkerCostVia(frMIdx x, frMIdx y, frMIdx z)
  {
    if (!isValid(x, y, z)) {
      return true;
    }
    auto idx = getIdx(x, y, z);
    Node& node = nodes_[idx];
    int currCost = node.markerCostVia;
    currCost--;
    currCost = std::max(0, currCost);
    node.markerCostVia = currCost;
    return (currCost == 0);
  }
  bool decayMarkerCost(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir, float d)
  {
    correct(x, y, z, dir);
    int currCost = 0;
    if (isValid(x, y, z)) {
      Node& node = nodes_[getIdx(x, y, z)];
      switch (dir) {
        case frDirEnum::E:
          currCost = node.markerCostPlanar;
          currCost *= d;
          currCost = std::max(0, currCost);
          node.markerCostPlanar = currCost;
          break;
        case frDirEnum::N:
          currCost = node.markerCostPlanar;
          currCost *= d;
          currCost = std::max(0, currCost);
          node.markerCostPlanar = currCost;
          break;
        case frDirEnum::U:
          currCost = node.markerCostVia;
          currCost *= d;
          currCost = std::max(0, currCost);
          node.markerCostVia = currCost;
          break;
        default:;
      }
    }
    return (currCost == 0);
  }
  void addFixedShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostPlanarHorzNDR
          = addToByte(node.fixedShapeCostPlanarHorzNDR, 1);
      node.fixedShapeCostPlanarVertNDR
          = addToByte(node.fixedShapeCostPlanarVertNDR, 1);
    } else {
      node.fixedShapeCostPlanarHorz
          = addToByte(node.fixedShapeCostPlanarHorz, 1);
      node.fixedShapeCostPlanarVert
          = addToByte(node.fixedShapeCostPlanarVert, 1);
    }
  }
  void setFixedShapeCostPlanarVert(frMIdx idx, frUInt4 c, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostPlanarVertNDR = c;
    } else {
      node.fixedShapeCostPlanarVert = c;
    }
  }
  void setFixedShapeCostPlanarHorz(frMIdx idx, frUInt4 c, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostPlanarHorzNDR = c;
    } else {
      node.fixedShapeCostPlanarHorz = c;
    }
  }
  void addFixedShapeCostVia(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostViaNDR = addToByte(node.fixedShapeCostViaNDR, 1);
    } else {
      node.fixedShapeCostVia = addToByte(node.fixedShapeCostVia, 1);
    }
  }
  void setFixedShapeCostVia(frMIdx idx, frUInt4 c, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostViaNDR = c;
    } else {
      node.fixedShapeCostVia = c;
    }
  }
  void subFixedShapeCostPlanar(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostPlanarHorzNDR
          = subFromByte(node.fixedShapeCostPlanarHorzNDR, 1);
      node.fixedShapeCostPlanarVertNDR
          = subFromByte(node.fixedShapeCostPlanarVertNDR, 1);
    } else {
      node.fixedShapeCostPlanarHorz
          = subFromByte(node.fixedShapeCostPlanarHorz, 1);
      node.fixedShapeCostPlanarVert
          = subFromByte(node.fixedShapeCostPlanarVert, 1);
    }
  }
  void subFixedShapeCostVia(frMIdx idx, bool ndr = false)
  {
    auto& node = nodes_[idx];
    if (ndr) {
      node.fixedShapeCostViaNDR = subFromByte(node.fixedShapeCostViaNDR, 1);
    } else {
      node.fixedShapeCostVia = subFromByte(node.fixedShapeCostVia, 1);
    }
  }

  // unsafe access, no idx check
  void setSrc(frMIdx x, frMIdx y, frMIdx z) { srcs_[getIdx(x, y, z)] = true; }
  void setSrc(const FlexMazeIdx& mi)
  {
    srcs_[getIdx(mi.x(), mi.y(), mi.z())] = true;
  }
  // unsafe access, no idx check
  void setDst(frMIdx x, frMIdx y, frMIdx z) { dsts_[getIdx(x, y, z)] = true; }
  void setDst(const FlexMazeIdx& mi)
  {
    dsts_[getIdx(mi.x(), mi.y(), mi.z())] = true;
  }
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
    srcs_[getIdx(x, y, z)] = false;
  }
  void resetSrc(const FlexMazeIdx& mi)
  {
    srcs_[getIdx(mi.x(), mi.y(), mi.z())] = false;
  }
  // unsafe access, no idx check
  void resetDst(frMIdx x, frMIdx y, frMIdx z)
  {
    dsts_[getIdx(x, y, z)] = false;
  }
  void resetDst(const FlexMazeIdx& mi)
  {
    dsts_[getIdx(mi.x(), mi.y(), mi.z())] = false;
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
    auto idx = getIdx(x, y, z);
    return guides_[idx];
  }
  // must be safe access because idx1 and idx2 may be invalid
  void setGuide(frMIdx x1, frMIdx y1, frMIdx x2, frMIdx y2, frMIdx z)
  {
    if (!clipToNodes(x1, y1, x2, y2)) {
      return;
    }
    switch (getZDir(z).getValue()) {
      case odb::dbTechLayerDir::HORIZONTAL:
        for (int i = y1; i <= y2; i++) {
          auto idx1 = getIdx(x1, i, z);
          auto idx2 = getIdx(x2, i, z);
          std::fill(guides_.begin() + idx1, guides_.begin() + idx2 + 1, 1);
        }
        break;
      case odb::dbTechLayerDir::VERTICAL:
        for (int i = x1; i <= x2; i++) {
          auto idx1 = getIdx(i, y1, z);
          auto idx2 = getIdx(i, y2, z);
          std::fill(guides_.begin() + idx1, guides_.begin() + idx2 + 1, 1);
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
    switch (getZDir(z).getValue()) {
      case odb::dbTechLayerDir::HORIZONTAL:
        for (int i = y1; i <= y2; i++) {
          auto idx1 = getIdx(x1, i, z);
          auto idx2 = getIdx(x2, i, z);
          std::fill(guides_.begin() + idx1, guides_.begin() + idx2 + 1, 0);
        }
        break;
      case odb::dbTechLayerDir::VERTICAL:
        for (int i = x1; i <= x2; i++) {
          auto idx1 = getIdx(i, y1, z);
          auto idx2 = getIdx(i, y2, z);
          std::fill(guides_.begin() + idx1, guides_.begin() + idx2 + 1, 0);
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

  // The ordinary cost functions and their routing-watermark variants.  The
  // ordinary ones are the router's original 32-bit arithmetic, untouched;
  // the watermark ones accumulate in 64 bits and saturate, since an inflated
  // wrong-way edge can exceed what a 32-bit path can hold.
  template <bool kWatermark>
  frCost getNextPathCostImpl(const FlexWavefrontGrid& currGrid,
                             const frDirEnum& dir,
                             const FlexMazeIdx& next,
                             bool route_with_jumpers) const;
  template <bool kWatermark>
  frCost getCostsImpl(frMIdx gridX,
                      frMIdx gridY,
                      frMIdx gridZ,
                      frDirEnum dir,
                      frLayer* layer,
                      bool considerNDR,
                      bool route_with_jumpers) const;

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
    line_base_.clear();
    line_base_.shrink_to_fit();
    line_start_.clear();
    line_start_.shrink_to_fit();
    prevDirs_.clear();
    prevDirs_.shrink_to_fit();
    srcs_.clear();
    srcs_.shrink_to_fit();
    dsts_.clear();
    dsts_.shrink_to_fit();
    guides_.clear();
    guides_.shrink_to_fit();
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
    Node& n = nodes_[getIdx(x, y, z)];
    std::cout << "\nNode ( " << x << " " << y << " " << z << " ) (idx) / "
              << " ( " << xCoords_[x] << " " << yCoords_[y] << " ) (coords)\n";
    std::cout << "hasEastEdge " << n.hasEastEdge << "\n";
    std::cout << "hasNorthEdge " << n.hasNorthEdge << "\n";
    std::cout << "hasUpEdge " << n.hasUpEdge << "\n";
    std::cout << "isBlockedEast " << n.isBlockedEast << "\n";
    std::cout << "isBlockedNorth " << n.isBlockedNorth << "\n";
    std::cout << "isBlockedUp " << n.isBlockedUp << "\n";
    std::cout << "hasSpecialVia " << n.hasSpecialVia << "\n";
    std::cout << "overrideShapeCostVia " << n.overrideShapeCostVia << "\n";
    std::cout << "hasGridCostEast " << n.hasGridCostEast << "\n";
    std::cout << "hasGridCostNorth " << n.hasGridCostNorth << "\n";
    std::cout << "hasGridCostUp " << n.hasGridCostUp << "\n";
    std::cout << "routeShapeCostPlanar " << n.routeShapeCostPlanar << "\n";
    std::cout << "routeShapeCostVia " << n.routeShapeCostVia << "\n";
    std::cout << "markerCostPlanar " << n.markerCostPlanar << "\n";
    std::cout << "markerCostVia " << n.markerCostVia << "\n";
    std::cout << "fixedShapeCostVia " << n.fixedShapeCostVia << "\n";
    std::cout << "fixedShapeCostPlanarHorz " << n.fixedShapeCostPlanarHorz
              << "\n";
    std::cout << "fixedShapeCostPlanarVert " << n.fixedShapeCostPlanarVert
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
  // Unstored lines share one spare line, which pools their cost counts, so
  // the underflow checks need every line stored.
  static constexpr bool kStoreAllLines = true;
#else
  static constexpr int cost_bits = 8;
  static constexpr bool kStoreAllLines = false;
#endif

  struct Node
  {
    Node() { std::memset(this, 0, sizeof(Node)); }
    // Byte 0
    frUInt4 hasEastEdge : 1;
    frUInt4 hasNorthEdge : 1;
    frUInt4 hasUpEdge : 1;
    frUInt4 isBlockedEast : 1;
    frUInt4 isBlockedNorth : 1;
    frUInt4 isBlockedUp : 1;
    // Exactly two collinear planar edges and no via edge.
    frUInt4 isPassThrough : 1;
    frUInt4 unused2 : 1;
    // Byte 1
    frUInt4 hasSpecialVia : 1;
    frUInt4 overrideShapeCostVia : 1;
    frUInt4 hasGridCostEast : 1;
    frUInt4 hasGridCostNorth : 1;
    frUInt4 hasGridCostUp : 1;
    frUInt4 hasApCostEast : 1;
    frUInt4 hasApCostNorth : 1;
    frUInt4 hasApCostUp : 1;
    // Byte 2
    frUInt4 routeShapeCostPlanar : cost_bits;
    // Byte 3
    frUInt4 routeShapeCostVia : cost_bits;
    // Byte4
    frUInt4 markerCostPlanar : cost_bits;
    // Byte5
    frUInt4 markerCostVia : cost_bits;
    // Byte6
    frUInt4 fixedShapeCostVia : cost_bits;
    // Byte7
    frUInt4 fixedShapeCostPlanarHorz : cost_bits;
    // Byte8
    frUInt4 fixedShapeCostPlanarVert : cost_bits;
    // Byte9
    frUInt4 routeShapeCostPlanarNDR : cost_bits;
    // Byte10
    frUInt4 routeShapeCostViaNDR : cost_bits;
    // Byte 11
    frUInt4 fixedShapeCostViaNDR : cost_bits;
    // Byte 12
    frUInt4 fixedShapeCostPlanarHorzNDR : cost_bits;
    // Byte 13
    frUInt4 fixedShapeCostPlanarVertNDR : cost_bits;
  };
#ifndef DEBUG_DRT_UNDERFLOW
  static_assert(sizeof(Node) == 16);
#endif
  // The per-node arrays hold the nodes of the route box and one more on each
  // side in x and y, which is as far as a read from a route-box node reaches.
  // The coordinate vectors span the ext box, so maze indices outside this range
  // name a location that has no node.
  frVector<Node> nodes_;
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
  std::vector<bool> prevDirs_;
  std::vector<bool> srcs_;
  std::vector<bool> dsts_;
  std::vector<bool> guides_;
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
    auto baseIdx = static_cast<std::size_t>(getIdx(x, y, z)) * 3;
    prevDirs_[baseIdx] = ((uint16_t) dir >> 2) & 1;
    prevDirs_[baseIdx + 1] = ((uint16_t) dir >> 1) & 1;
    prevDirs_[baseIdx + 2] = ((uint16_t) dir) & 1;
  }

  // unsafe access, no check
  frDirEnum getPrevAstarNodeDir(const FlexMazeIdx& idx) const
  {
    auto baseIdx
        = static_cast<std::size_t>(getIdx(idx.x(), idx.y(), idx.z())) * 3;
    return (frDirEnum) (((uint16_t) (prevDirs_[baseIdx]) << 2)
                        + ((uint16_t) (prevDirs_[baseIdx + 1]) << 1)
                        + ((uint16_t) (prevDirs_[baseIdx + 2]) << 0));
  }

  // unsafe access, no check
  bool isSrc(frMIdx x, frMIdx y, frMIdx z) const
  {
    return srcs_[getIdx(x, y, z)];
  }
  // unsafe access, no check
  bool isDst(frMIdx x, frMIdx y, frMIdx z) const
  {
    return dsts_[getIdx(x, y, z)];
  }
  bool isDst(frMIdx x, frMIdx y, frMIdx z, frDirEnum dir) const
  {
    getNextGrid(x, y, z, dir);
    bool b = dsts_[getIdx(x, y, z)];
    getPrevGrid(x, y, z, dir);
    return b;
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
  bool isSearchStop(frMIdx x, frMIdx y, frMIdx z) const
  {
    const frMIdx idx = getIdx(x, y, z);
    return !nodes_[idx].isPassThrough || srcs_[idx] || dsts_[idx];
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
  // next is the node a step from src in dir reaches.
  frCost getEstCost(const FlexMazeIdx& src,
                    const FlexMazeIdx& next,
                    const FlexMazeIdx& dstMazeIdx1,
                    const FlexMazeIdx& dstMazeIdx2,
                    const frDirEnum& dir) const;
  frCost getNextPathCost(const FlexWavefrontGrid& currGrid,
                         const frDirEnum& dir,
                         const FlexMazeIdx& next,
                         bool route_with_jumpers) const;
  frDirEnum getLastDir(const std::bitset<WAVEFRONTBITSIZE>& buffer) const;
  void traceBackPath(const FlexWavefrontGrid& currGrid,
                     std::vector<FlexMazeIdx>& path,
                     std::vector<FlexMazeIdx>& root,
                     FlexMazeIdx& ccMazeIdx1,
                     FlexMazeIdx& ccMazeIdx2) const;
  // Expands currGrid and queues its successors. Returns the best successor
  // instead of queuing it when it would be the next one popped.
  std::optional<FlexWavefrontGrid> expandWavefront(
      FlexWavefrontGrid& currGrid,
      const FlexMazeIdx& dstMazeIdx1,
      const FlexMazeIdx& dstMazeIdx2,
      const odb::Point& centerPt,
      bool route_with_jumpers);
  // Returns the node to process next and removes it from where it came:
  // the bypassing successor if there is one, otherwise the queue top.
  FlexWavefrontGrid takeNext(std::optional<FlexWavefrontGrid>& bypass);
  // Returns whether currGrid may step in dir, and sets next to the node the
  // step reaches.
  bool isExpandable(const FlexWavefrontGrid& currGrid,
                    frDirEnum dir,
                    FlexMazeIdx& next) const;
  FlexMazeIdx getTailIdx(const FlexMazeIdx& currIdx,
                         const FlexWavefrontGrid& currGrid) const;
  // Returns the successor of currGrid in direction dir, or nothing when the
  // back-trace tail it would commit is already claimed by another path.
  std::optional<FlexWavefrontGrid> expand(FlexWavefrontGrid& currGrid,
                                          const frDirEnum& dir,
                                          const FlexMazeIdx& nextIdx,
                                          const FlexMazeIdx& dstMazeIdx1,
                                          const FlexMazeIdx& dstMazeIdx2,
                                          const odb::Point& centerPt,
                                          bool route_with_jumpers);
  bool hasAlignedUpDefTrack(
      frLayerNum layerNum,
      const std::map<frLayerNum, frTrackPattern*>& xSubMap,
      const std::map<frLayerNum, frTrackPattern*>& ySubMap) const;

 private:
  bool outOfDieVia(frMIdx x, frMIdx y, frMIdx z, const odb::Rect& dieBox);
  bool hasOutOfDieViol(frMIdx x, frMIdx y, frMIdx z);
  bool isWorkerBorder(frMIdx v, bool isVert);

  friend class FlexDRWorker;
};

}  // namespace drt
