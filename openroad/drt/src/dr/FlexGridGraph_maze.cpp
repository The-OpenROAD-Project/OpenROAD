// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <bit>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "db/drObj/drPin.h"
#include "db/tech/frLayer.h"
#include "dr/FlexDR.h"
#include "dr/FlexGridGraph.h"
#include "dr/FlexMazeTypes.h"
#include "dr/FlexWavefront.h"
#include "dr/WatermarkCost.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

using odb::dbTechLayerDir;

namespace drt {
const int debugMazeIter = std::numeric_limits<int>::max();

void FlexGridGraph::printExpansion(const FlexWavefrontGrid& currGrid,
                                   const std::string& keyword)
{
  auto dir = currGrid.getLastDir();
  auto gridX = currGrid.x();
  auto gridY = currGrid.y();
  auto gridZ = currGrid.z();
  dir = (frDirEnum) (OPPOSITEDIR - (int) dir);
  bool gridCost = hasGridCost(gridX, gridY, gridZ, dir);
  bool apCost = hasApCost(gridX, gridY, gridZ, dir);
  bool drcCost = hasRouteShapeCostAdj(gridX, gridY, gridZ, dir, false);
  bool markerCost = hasMarkerCostAdj(gridX, gridY, gridZ, dir);
  bool shapeCost = hasFixedShapeCostAdj(gridX, gridY, gridZ, dir, false);
  bool blockCost = isBlocked(gridX, gridY, gridZ, dir);
  bool guideCost = hasGuide(gridX, gridY, gridZ, dir);
  frCoord edgeLength = getEdgeLength(gridX, gridY, gridZ, dir);
  odb::Point pt;
  getPoint(pt, currGrid.x(), currGrid.y());
  dump_file_ << fmt::format(
      "{} {} pt {} cost {} pathCost {} lastDir {} estCost {} gridX {} gridY "
      "{} ",
      keyword,
      currGrid.z(),
      pt,
      currGrid.getCost(),
      currGrid.getPathCost(),
      currGrid.getLastDir(),
      currGrid.getCost() - currGrid.getPathCost(),
      gridX,
      gridY);
  dump_file_ << fmt::format(
      "gridCost {} apCost {} drcCost {} markerCost {} shapeCost {} blockCost "
      "{} "
      "guideCost {} edgeLength {} ",
      gridCost,
      apCost,
      drcCost,
      markerCost,
      shapeCost,
      blockCost,
      guideCost,
      edgeLength);
  dump_file_ << fmt::format(
      "id {} parent_id {}\n", currGrid.getId(), currGrid.getParentId());
  dump_file_.flush();
}
std::optional<FlexWavefrontGrid> FlexGridGraph::expand(
    FlexWavefrontGrid& currGrid,
    const Node& currNode,
    const Node& nextNode,
    frMIdx gridX,
    frMIdx gridY,
    frMIdx gridZ,
    frCoord edgeLength,
    frLayer* layer,
    const frDirEnum& dir,
    const FlexMazeIdx& dstMazeIdx1,
    const FlexMazeIdx& dstMazeIdx2,
    const odb::Point& centerPt,
    bool route_with_jumpers)
{
  FlexMazeIdx nextIdx(gridX, gridY, gridZ);
  // A planar step may cross pass-through nodes: stepLength spans the whole
  // step and lastEdgeLength is the length of its last edge.
  frCoord stepLength = edgeLength;
  frCoord lastEdgeLength = edgeLength;
  if (dir == frDirEnum::E || dir == frDirEnum::W) {
    stepLength = std::abs(xCoords_[gridX] - xCoords_[currGrid.x()]);
    lastEdgeLength = dir == frDirEnum::E
                         ? xCoords_[gridX] - xCoords_[gridX - 1]
                         : xCoords_[gridX + 1] - xCoords_[gridX];
  } else if (dir == frDirEnum::N || dir == frDirEnum::S) {
    stepLength = std::abs(yCoords_[gridY] - yCoords_[currGrid.y()]);
    lastEdgeLength = dir == frDirEnum::N
                         ? yCoords_[gridY] - yCoords_[gridY - 1]
                         : yCoords_[gridY + 1] - yCoords_[gridY];
  }
  // get cost
  const frCost nextEstCost
      = getEstCost(nextIdx, dstMazeIdx1, dstMazeIdx2, dir, lastEdgeLength);
  const frCost nextPathCost = getNextPathCost(currGrid,
                                              currNode,
                                              nextNode,
                                              dir,
                                              nextIdx,
                                              edgeLength,
                                              layer,
                                              route_with_jumpers);
  odb::Point currPt;
  getPoint(currPt, gridX, gridY);
  frCoord currDist = odb::Point::manhattanDistance(currPt, centerPt);

  // vlength calculation
  frCoord currVLengthX = 0;
  frCoord currVLengthY = 0;
  currGrid.getVLength(currVLengthX, currVLengthY);
  auto nextVLengthX = currVLengthX;
  auto nextVLengthY = currVLengthY;
  bool nextIsPrevViaUp = currGrid.isPrevViaUp();
  if (dir == frDirEnum::U || dir == frDirEnum::D) {
    nextVLengthX = 0;
    nextVLengthY = 0;
    nextIsPrevViaUp
        = (dir == frDirEnum::D);  // up via if current path goes down
  } else {
    if (currVLengthX != std::numeric_limits<frCoord>::max()
        && currVLengthY != std::numeric_limits<frCoord>::max()) {
      if (dir == frDirEnum::W || dir == frDirEnum::E) {
        nextVLengthX += stepLength;
      } else {
        nextVLengthY += stepLength;
      }
    }
  }

  // tlength calculation
  auto currTLength = currGrid.getTLength();
  auto nextTLength = currTLength;
  // if there was a turn, then add tlength
  if (currTLength != std::numeric_limits<frCoord>::max()) {
    nextTLength += stepLength;
  }
  // if current is a turn, then reset tlength
  if (currGrid.getLastDir() != frDirEnum::UNKNOWN
      && currGrid.getLastDir() != dir) {
    nextTLength = stepLength;
  }
  // if current is a via, then reset tlength
  if (dir == frDirEnum::U || dir == frDirEnum::D) {
    nextTLength = std::numeric_limits<frCoord>::max();
  }

  FlexWavefrontGrid nextWavefrontGrid(
      gridX,
      gridY,
      gridZ,
      nextVLengthX,
      nextVLengthY,
      nextIsPrevViaUp,
      nextTLength,
      currDist,
      nextPathCost,
      wrong_way_watermark_multiplier_ != 1.0f
          ? addWatermarkCosts(nextPathCost, nextEstCost)
          : nextPathCost + nextEstCost,
      currGrid.getBackTraceBuffer());
  if (dir == frDirEnum::U || dir == frDirEnum::D) {
    nextWavefrontGrid.resetLength();
    if (dir == frDirEnum::U) {
      nextWavefrontGrid.setPrevViaUp(false);
    } else {
      nextWavefrontGrid.setPrevViaUp(true);
    }
  }
  if (currGrid.getSrcTaperBox()
      && currGrid.getSrcTaperBox()->contains(nextWavefrontGrid.x(),
                                             nextWavefrontGrid.y(),
                                             nextWavefrontGrid.z())) {
    nextWavefrontGrid.setSrcTaperBox(currGrid.getSrcTaperBox());
  }
  // update wavefront buffer
  auto tailDir = nextWavefrontGrid.shiftAddBuffer(dir);
  // non-buffer enablement is faster for ripup all
  // commit grid prev direction if needed
  bool accepted = true;
  if (tailDir != frDirEnum::UNKNOWN) {
    const auto tailIdx = getTailIdx(nextIdx, nextWavefrontGrid);
    const frMIdx tailNodeIdx = getIdx(tailIdx.x(), tailIdx.y(), tailIdx.z());
    const frDirEnum existing
        = static_cast<frDirEnum>(nodes_[tailNodeIdx].prevDir);
    if (existing == frDirEnum::UNKNOWN) {
      nodes_[tailNodeIdx].prevDir = static_cast<uint8_t>(tailDir);
      dirtyPrevDirs_.push_back(tailNodeIdx);
    } else if (existing != tailDir) {
      accepted = false;
    }
  }
  if (accepted && debug_) {
    nextWavefrontGrid.setId(curr_id_++);
    nextWavefrontGrid.setParentId(currGrid.getId());
    printExpansion(nextWavefrontGrid, "Pushing");
  }
  if (drWorker_->getDRIter() >= debugMazeIter) {
    std::cout << "Creating " << nextWavefrontGrid.x() << " "
              << nextWavefrontGrid.y() << " " << nextWavefrontGrid.z()
              << " coords: " << xCoords_[nextWavefrontGrid.x()] << " "
              << yCoords_[nextWavefrontGrid.y()] << " cost "
              << nextWavefrontGrid.getCost() << " g "
              << nextWavefrontGrid.getPathCost() << "\n";
  }
  if (!accepted) {
    return std::nullopt;
  }
  return nextWavefrontGrid;
}

std::optional<FlexWavefrontGrid> FlexGridGraph::expandWavefront(
    FlexWavefrontGrid& currGrid,
    frMIdx currNodeIdx,
    const FlexMazeIdx& dstMazeIdx1,
    const FlexMazeIdx& dstMazeIdx2,
    const odb::Point& centerPt,
    bool route_with_jumpers)
{
  const frMIdx currX = currGrid.x();
  const frMIdx currY = currGrid.y();
  const frMIdx currZ = currGrid.z();
  const Node& currNode = nodes_[currNodeIdx];
  uint8_t dirs = currNode.adjEdgeMask;
  const frDirEnum lastDir = currGrid.getLastDir();
  if (lastDir != frDirEnum::UNKNOWN) {
    const unsigned int oppBit
        = 1u << (static_cast<unsigned int>(oppositeDir(lastDir)) - 1u);
    dirs = static_cast<uint8_t>(dirs & ~oppBit);
  }
  if (dirs == 0) {
    return std::nullopt;
  }

  const bool isHorz = (getZDir(currZ) == dbTechLayerDir::HORIZONTAL);
  frLayer* const layer = getTech()->getLayer(getLayerNum(currZ));
  const bool wideNdr
      = ndr_ != nullptr
        && ndr_->getWidth(currZ) > static_cast<frCoord>(layer->getWidth());
  const frCoord ndrHalfWidth = wideNdr ? ndr_->getWidth(currZ) / 2 : 0;

  // The highest-ranked successor so far; the others are queued.
  std::optional<FlexWavefrontGrid> best;
  while (dirs != 0) {
    const int bit = std::countr_zero(dirs);
    dirs = static_cast<uint8_t>(static_cast<unsigned int>(dirs)
                                & (static_cast<unsigned int>(dirs) - 1u));
    const frDirEnum dir = static_cast<frDirEnum>(bit + 1);

    frMIdx nextX = currX;
    frMIdx nextY = currY;
    frMIdx nextZ = currZ;
    frMIdx nextNodeIdx = currNodeIdx;
    frCoord edgeLength = 0;
    switch (dir) {
      case frDirEnum::D:
        nextZ = currZ - 1;
        nextNodeIdx = getIdx(currX, currY, nextZ);
        edgeLength = zHeights_[currZ] - zHeights_[nextZ];
        break;
      // A neighbor along the layer's line is the adjacent index; one on
      // another line is looked up, since lines are stored apart.
      case frDirEnum::S:
        nextY = currY - 1;
        nextNodeIdx = isHorz ? getIdx(currX, nextY, currZ) : currNodeIdx - 1;
        edgeLength = yCoords_[currY] - yCoords_[nextY];
        break;
      case frDirEnum::W:
        nextX = currX - 1;
        nextNodeIdx = isHorz ? currNodeIdx - 1 : getIdx(nextX, currY, currZ);
        edgeLength = xCoords_[currX] - xCoords_[nextX];
        break;
      case frDirEnum::E:
        nextX = currX + 1;
        nextNodeIdx = isHorz ? currNodeIdx + 1 : getIdx(nextX, currY, currZ);
        edgeLength = xCoords_[nextX] - xCoords_[currX];
        break;
      case frDirEnum::N:
        nextY = currY + 1;
        nextNodeIdx = isHorz ? getIdx(currX, nextY, currZ) : currNodeIdx + 1;
        edgeLength = yCoords_[nextY] - yCoords_[currY];
        break;
      case frDirEnum::U:
        nextZ = currZ + 1;
        nextNodeIdx = getIdx(currX, currY, nextZ);
        edgeLength = zHeights_[nextZ] - zHeights_[currZ];
        break;
      default:
        continue;
    }

    const Node& nextNode = nodes_[nextNodeIdx];
    // A planar step crosses pass-through nodes up to the next search stop.
    frMIdx stopX = nextX;
    frMIdx stopY = nextY;
    const Node* stopNode = &nextNode;
    if (!isSearchStop(nextNode)) {
      getNextSearchGrid(stopX, stopY, nextZ, dir);
      stopNode = &nodes_[getIdx(stopX, stopY, nextZ)];
    }
    if (stopNode->isSrc || stopNode->prevDir != 0) {
      continue;
    }
    // A step that crosses pass-through nodes leaves a source on the same
    // track, so it gets the same check as a step from a non-source node.
    const bool crossed = stopNode != &nextNode;
    if (wideNdr && (crossed || !currNode.isSrc)) {
      if ((dir == frDirEnum::N || dir == frDirEnum::S)
          && (xCoords_[currX] - ndrHalfWidth < dieBox_.xMin()
              || xCoords_[currX] + ndrHalfWidth > dieBox_.xMax())) {
        continue;
      }
      if ((dir == frDirEnum::E || dir == frDirEnum::W)
          && (yCoords_[currY] - ndrHalfWidth < dieBox_.yMin()
              || yCoords_[currY] + ndrHalfWidth > dieBox_.yMax())) {
        continue;
      }
    }

    const std::optional<FlexWavefrontGrid> next = expand(currGrid,
                                                         currNode,
                                                         nextNode,
                                                         stopX,
                                                         stopY,
                                                         nextZ,
                                                         edgeLength,
                                                         layer,
                                                         dir,
                                                         dstMazeIdx1,
                                                         dstMazeIdx2,
                                                         centerPt,
                                                         route_with_jumpers);
    if (!next) {
      continue;
    }
    if (best && *next < *best) {
      wavefront_.push(*next);
    } else {
      if (best) {
        wavefront_.push(*best);
      }
      best = next;
    }
  }
  // Queuing the best successor would only have it popped next when it
  // outranks the queue top. On a tie it is queued, so the queue decides.
  if (best && !wavefront_.empty() && !(wavefront_.top() < *best)) {
    wavefront_.push(*best);
    best.reset();
  }
  return best;
}

frCost FlexGridGraph::getEstCost(const FlexMazeIdx& next,
                                 const FlexMazeIdx& dstMazeIdx1,
                                 const FlexMazeIdx& dstMazeIdx2,
                                 const frDirEnum& dir,
                                 frCoord edgeLength) const
{
  const int gridX = next.x();
  const int gridY = next.y();
  const int gridZ = next.z();
  // bend cost
  int bendCnt = 0;
  int forbiddenPenalty = 0;
  odb::Point srcPoint, dstPoint1, dstPoint2;
  getPoint(srcPoint, gridX, gridY);
  getPoint(dstPoint1, dstMazeIdx1.x(), dstMazeIdx1.y());
  getPoint(dstPoint2, dstMazeIdx2.x(), dstMazeIdx2.y());
  frCoord minCostX = std::max(
      {dstPoint1.x() - srcPoint.x(), srcPoint.x() - dstPoint2.x(), 0});
  frCoord minCostY = std::max(
      {dstPoint1.y() - srcPoint.y(), srcPoint.y() - dstPoint2.y(), 0});
  frCoord minCostZ = std::max({getZHeight(dstMazeIdx1.z()) - getZHeight(gridZ),
                               getZHeight(gridZ) - getZHeight(dstMazeIdx2.z()),
                               0});

  bendCnt += (minCostX && dir != frDirEnum::UNKNOWN && dir != frDirEnum::E
              && dir != frDirEnum::W)
                 ? 1
                 : 0;
  bendCnt += (minCostY && dir != frDirEnum::UNKNOWN && dir != frDirEnum::S
              && dir != frDirEnum::N)
                 ? 1
                 : 0;
  bendCnt += (minCostZ && dir != frDirEnum::UNKNOWN && dir != frDirEnum::U
              && dir != frDirEnum::D)
                 ? 1
                 : 0;

  // If we are on the destination layer we will have to wrong way jog or
  // via up/down or down/up so add the cheapest of those to the estimate
  if (gridZ == dstMazeIdx1.z() && dstMazeIdx1.z() == dstMazeIdx2.z()) {
  }

  odb::Point nextPoint;
  getPoint(nextPoint, gridX, gridY);
  // avoid propagating to location that will cause forbidden via spacing to
  // boundary pin
  bool isForbidden = false;
  if (dstMazeIdx1.z() == dstMazeIdx2.z() && gridZ == dstMazeIdx1.z()) {
    auto layerNum = (gridZ + 1) * 2;
    auto layer = getTech()->getLayer(layerNum);
    if (!router_cfg_->USENONPREFTRACKS || layer->isUnidirectional()) {
      bool isH = layer->isHorizontal();
      if (isH && dstMazeIdx1.y() == dstMazeIdx2.y()) {
        auto gap = abs(nextPoint.y() - dstPoint1.y());
        if (gap
            && (layerNum - 2 < router_cfg_->BOTTOM_ROUTING_LAYER
                || getTech()->isVia2ViaForbiddenLen(
                    gridZ - 1, false, false, false, gap, ndr_))
            && (layerNum + 2 > getTech()->getTopLayerNum()
                || getTech()->isVia2ViaForbiddenLen(
                    gridZ + 1, true, true, false, gap, ndr_))) {
          isForbidden = true;
        }
      } else if (!isH && dstMazeIdx1.x() == dstMazeIdx2.x()) {
        auto gap = abs(nextPoint.x() - dstPoint1.x());
        if (gap
            && (layerNum - 2 < router_cfg_->BOTTOM_ROUTING_LAYER
                || getTech()->isVia2ViaForbiddenLen(
                    gridZ - 1, false, false, true, gap, ndr_))
            && (layerNum + 2 > getTech()->getTopLayerNum()
                || getTech()->isVia2ViaForbiddenLen(
                    gridZ + 1, true, true, true, gap, ndr_))) {
          isForbidden = true;
        }
      }
    }
  }
  if (isForbidden) {
    if (drWorker_->getDRIter() >= 3) {
      forbiddenPenalty = 2 * ggMarkerCost_ * edgeLength;
    } else {
      forbiddenPenalty = 2 * ggDRCCost_ * edgeLength;
    }
  }
  return (minCostX + minCostY + minCostZ + bendCnt + forbiddenPenalty);
}

frDirEnum FlexGridGraph::getLastDir(
    const std::bitset<WAVEFRONTBITSIZE>& buffer) const
{
  auto currDirVal = buffer.to_ulong() & 0b111u;
  return static_cast<frDirEnum>(currDirVal);
}

void FlexGridGraph::getNextGrid(frMIdx& gridX,
                                frMIdx& gridY,
                                frMIdx& gridZ,
                                const frDirEnum dir) const
{
  gridX += (dir == frDirEnum::E) - (dir == frDirEnum::W);
  gridY += (dir == frDirEnum::N) - (dir == frDirEnum::S);
  gridZ += (dir == frDirEnum::U) - (dir == frDirEnum::D);
}

void FlexGridGraph::getPrevGrid(frMIdx& gridX,
                                frMIdx& gridY,
                                frMIdx& gridZ,
                                const frDirEnum dir) const
{
  gridX -= (dir == frDirEnum::E) - (dir == frDirEnum::W);
  gridY -= (dir == frDirEnum::N) - (dir == frDirEnum::S);
  gridZ -= (dir == frDirEnum::U) - (dir == frDirEnum::D);
}

void FlexGridGraph::getNextSearchGrid(frMIdx& gridX,
                                      frMIdx& gridY,
                                      frMIdx& gridZ,
                                      const frDirEnum dir) const
{
  getNextGrid(gridX, gridY, gridZ, dir);
  if (dir == frDirEnum::U || dir == frDirEnum::D || dir == frDirEnum::UNKNOWN) {
    return;
  }
  while (!isSearchStop(gridX, gridY, gridZ)) {
    getNextGrid(gridX, gridY, gridZ, dir);
  }
}

void FlexGridGraph::getPrevSearchGrid(frMIdx& gridX,
                                      frMIdx& gridY,
                                      frMIdx& gridZ,
                                      const frDirEnum dir) const
{
  getPrevGrid(gridX, gridY, gridZ, dir);
  if (dir == frDirEnum::U || dir == frDirEnum::D || dir == frDirEnum::UNKNOWN) {
    return;
  }
  while (!isSearchStop(gridX, gridY, gridZ)) {
    getPrevGrid(gridX, gridY, gridZ, dir);
  }
}

frCost FlexGridGraph::getNextPathCost(const FlexWavefrontGrid& currGrid,
                                      const Node& currNode,
                                      const Node& nextNode,
                                      const frDirEnum& dir,
                                      const FlexMazeIdx& stop,
                                      frCoord edgeLength,
                                      frLayer* layer,
                                      bool route_with_jumpers) const
{
  // One test per expansion decides which arithmetic the whole step uses.
  if (wrong_way_watermark_multiplier_ != 1.0f) {
    return getNextPathCostImpl<true>(currGrid,
                                     currNode,
                                     nextNode,
                                     dir,
                                     stop,
                                     edgeLength,
                                     layer,
                                     route_with_jumpers);
  }
  return getNextPathCostImpl<false>(currGrid,
                                    currNode,
                                    nextNode,
                                    dir,
                                    stop,
                                    edgeLength,
                                    layer,
                                    route_with_jumpers);
}

template <bool kWatermark>
frCost FlexGridGraph::getNextPathCostImpl(const FlexWavefrontGrid& currGrid,
                                          const Node& currNode,
                                          const Node& nextNode,
                                          const frDirEnum& dir,
                                          const FlexMazeIdx& stop,
                                          frCoord edgeLength,
                                          frLayer* layer,
                                          bool route_with_jumpers) const
{
  // The ordinary path keeps the router's 32-bit unsigned arithmetic exactly;
  // the watermark path widens so a saturated edge cannot wrap the total.
  using Cost = std::conditional_t<kWatermark, uint64_t, frCost>;
  frMIdx gridZ = currGrid.z();
  Cost nextPathCost = currGrid.getPathCost();
  // bending cost
  auto currDir = currGrid.getLastDir();

  if (currDir != dir && currDir != frDirEnum::UNKNOWN) {
    // original
    ++nextPathCost;
  }

  // via2viaForbiddenLen enablement
  if (dir == frDirEnum::U || dir == frDirEnum::D) {
    frCoord currVLengthX = 0;
    frCoord currVLengthY = 0;
    currGrid.getVLength(currVLengthX, currVLengthY);
    bool isCurrViaUp = (dir == frDirEnum::U);
    bool isForbiddenVia2Via = false;
    // check only y
    if (currVLengthX == 0 && currVLengthY > 0) {
      isForbiddenVia2Via
          = getTech()->isVia2ViaForbiddenLen(gridZ,
                                             !(currGrid.isPrevViaUp()),
                                             !isCurrViaUp,
                                             false,
                                             currVLengthY,
                                             ndr_);
      // check only x
    } else if (currVLengthX > 0 && currVLengthY == 0) {
      isForbiddenVia2Via
          = getTech()->isVia2ViaForbiddenLen(gridZ,
                                             !(currGrid.isPrevViaUp()),
                                             !isCurrViaUp,
                                             true,
                                             currVLengthX,
                                             ndr_);
      // check both x and y
    } else {
      if (getTech()->isVia2ViaPRL(gridZ,
                                  !(currGrid.isPrevViaUp()),
                                  !isCurrViaUp,
                                  false,
                                  currVLengthY)
          || getTech()->isVia2ViaPRL(gridZ,
                                     !(currGrid.isPrevViaUp()),
                                     !isCurrViaUp,
                                     true,
                                     currVLengthX)) {
        isForbiddenVia2Via
            = getTech()->isVia2ViaForbiddenLen(gridZ,
                                               !(currGrid.isPrevViaUp()),
                                               !isCurrViaUp,
                                               false,
                                               currVLengthY,
                                               ndr_)
              || getTech()->isVia2ViaForbiddenLen(gridZ,
                                                  !(currGrid.isPrevViaUp()),
                                                  !isCurrViaUp,
                                                  true,
                                                  currVLengthX,
                                                  ndr_);
      } else {
        isForbiddenVia2Via
            = getTech()->isVia2ViaForbiddenLen(gridZ,
                                               !(currGrid.isPrevViaUp()),
                                               !isCurrViaUp,
                                               false,
                                               currVLengthY,
                                               ndr_)
              && getTech()->isVia2ViaForbiddenLen(gridZ,
                                                  !(currGrid.isPrevViaUp()),
                                                  !isCurrViaUp,
                                                  true,
                                                  currVLengthX,
                                                  ndr_);
      }
    }

    if (isForbiddenVia2Via) {
      if (drWorker_) {
        if (drWorker_->getDRIter() >= debugMazeIter) {
          std::cout << "isForbiddenVia2Via\n";
        }
        if (drWorker_->getDRIter() >= 3) {
          nextPathCost += Cost{2} * ggMarkerCost_ * edgeLength;
        } else {
          nextPathCost += Cost{2} * ggDRCCost_ * edgeLength;
        }
      }
    }
  }

  // via2turn forbidden len enablement
  frCoord tLength = std::numeric_limits<frCoord>::max();
  frCoord tLengthDummy = 0;
  bool isTLengthViaUp = false;
  bool isForbiddenTLen = false;
  if (currDir != frDirEnum::UNKNOWN && currDir != dir) {
    // next dir is a via
    if (dir == frDirEnum::U || dir == frDirEnum::D) {
      isTLengthViaUp = (dir == frDirEnum::U);
      // if there was a turn before
      if (currDir == frDirEnum::W || currDir == frDirEnum::E) {
        tLength = currGrid.getTLength();
        if (getTech()->isViaForbiddenTurnLen(
                gridZ, !isTLengthViaUp, true, tLength, ndr_)) {
          isForbiddenTLen = true;
        }
      } else if (currDir == frDirEnum::S || currDir == frDirEnum::N) {
        tLength = currGrid.getTLength();
        if (getTech()->isViaForbiddenTurnLen(
                gridZ, !isTLengthViaUp, false, tLength, ndr_)) {
          isForbiddenTLen = true;
        }
      }
      // curr is a planar turn
    } else {
      isTLengthViaUp = currGrid.isPrevViaUp();
      if (currDir == frDirEnum::W || currDir == frDirEnum::E) {
        currGrid.getVLength(tLength, tLengthDummy);
        if (getTech()->isViaForbiddenTurnLen(
                gridZ, !isTLengthViaUp, true, tLength, ndr_)) {
          isForbiddenTLen = true;
        }
      } else if (currDir == frDirEnum::S || currDir == frDirEnum::N) {
        currGrid.getVLength(tLengthDummy, tLength);
        if (getTech()->isViaForbiddenTurnLen(
                gridZ, !isTLengthViaUp, false, tLength, ndr_)) {
          isForbiddenTLen = true;
        }
      }
    }
    if (isForbiddenTLen) {
      if (drWorker_) {
        if (drWorker_->getDRIter() >= debugMazeIter) {
          std::cout << "isForbiddenTLen\n";
        }
        if (drWorker_->getDRIter() >= 3) {
          nextPathCost += Cost{2} * ggDRCCost_ * edgeLength;
        } else {
          nextPathCost += Cost{2} * ggMarkerCost_ * edgeLength;
        }
      }
    }
  }
  nextPathCost += getNodeEdgeCost<kWatermark>(currNode,
                                              nextNode,
                                              dir,
                                              gridZ,
                                              edgeLength,
                                              layer,
                                              useNDRCosts(currGrid),
                                              route_with_jumpers);
  if (dir != frDirEnum::U && dir != frDirEnum::D) {
    addPassThroughCosts<kWatermark>(
        nextPathCost, currGrid, dir, stop, layer, route_with_jumpers);
  }

  if constexpr (kWatermark) {
    // A saturated watermark edge must not wrap when added to the path.
    return saturateWatermarkCost(nextPathCost);
  } else {
    return nextPathCost;
  }
}

template <bool kWatermark>
void FlexGridGraph::addPassThroughCosts(
    std::conditional_t<kWatermark, uint64_t, frCost>& pathCost,
    const FlexWavefrontGrid& currGrid,
    const frDirEnum dir,
    const FlexMazeIdx& stop,
    frLayer* layer,
    const bool route_with_jumpers) const
{
  const frBox3D* src_taper = currGrid.getSrcTaperBox();
  frMIdx x = currGrid.x();
  frMIdx y = currGrid.y();
  frMIdx z = currGrid.z();
  getNextGrid(x, y, z, dir);
  while (x != stop.x() || y != stop.y()) {
    const Node& node = nodes_[getIdx(x, y, z)];
    const bool use_ndr = ndr_ != nullptr
                         && !(src_taper && src_taper->contains(x, y, z))
                         && !(dstTaperBox_ && dstTaperBox_->contains(x, y, z));
    const frMIdx prev_x = x;
    const frMIdx prev_y = y;
    getNextGrid(x, y, z, dir);
    const frCoord length = std::abs(xCoords_[x] - xCoords_[prev_x])
                           + std::abs(yCoords_[y] - yCoords_[prev_y]);
    if constexpr (kWatermark) {
      pathCost = saturateWatermarkCost(pathCost);
    }
    pathCost += getNodeEdgeCost<kWatermark>(node,
                                            nodes_[getIdx(x, y, z)],
                                            dir,
                                            z,
                                            length,
                                            layer,
                                            use_ndr,
                                            route_with_jumpers);
  }
}

template <bool kWatermark>
frCost FlexGridGraph::getNodeEdgeCost(const Node& currNode,
                                      const Node& nextNode,
                                      frDirEnum dir,
                                      frMIdx gridZ,
                                      frCoord edgeLength,
                                      frLayer* layer,
                                      bool considerNDR,
                                      bool route_with_jumpers) const
{
  const Node& edgeNode
      = (dir == frDirEnum::E || dir == frDirEnum::N || dir == frDirEnum::U)
            ? currNode
            : nextNode;
  bool gridCost = false;
  bool apCost = false;
  bool blockCost = false;
  bool drcCost = false;
  bool markerCost = false;
  bool shapeCost = false;
  if (dir == frDirEnum::E || dir == frDirEnum::W) {
    gridCost = edgeNode.hasGridCostEast != 0;
    apCost = edgeNode.hasApCostEast != 0;
    blockCost = edgeNode.isBlockedEast != 0;
    drcCost = considerNDR ? (nextNode.routeShapeCostPlanar
                             | nextNode.routeShapeCostPlanarNDR)
                                != 0
                          : nextNode.routeShapeCostPlanar != 0;
    markerCost = nextNode.markerCostPlanar != 0;
    shapeCost = considerNDR ? (nextNode.fixedShapeCostPlanarHorz
                               | nextNode.fixedShapeCostPlanarHorzNDR)
                                  != 0
                            : nextNode.fixedShapeCostPlanarHorz != 0;
  } else if (dir == frDirEnum::N || dir == frDirEnum::S) {
    gridCost = edgeNode.hasGridCostNorth != 0;
    apCost = edgeNode.hasApCostNorth != 0;
    blockCost = edgeNode.isBlockedNorth != 0;
    drcCost = considerNDR ? (nextNode.routeShapeCostPlanar
                             | nextNode.routeShapeCostPlanarNDR)
                                != 0
                          : nextNode.routeShapeCostPlanar != 0;
    markerCost = nextNode.markerCostPlanar != 0;
    shapeCost = considerNDR ? (nextNode.fixedShapeCostPlanarVert
                               | nextNode.fixedShapeCostPlanarVertNDR)
                                  != 0
                            : nextNode.fixedShapeCostPlanarVert != 0;
  } else {
    gridCost = edgeNode.hasGridCostUp != 0;
    apCost = edgeNode.hasApCostUp != 0;
    blockCost = edgeNode.isBlockedUp != 0;
    drcCost = considerNDR
                  ? (edgeNode.routeShapeCostVia | edgeNode.routeShapeCostViaNDR)
                        != 0
                  : edgeNode.routeShapeCostVia != 0;
    markerCost = edgeNode.markerCostVia != 0;
    if (edgeNode.overrideShapeCostVia) {
      shapeCost = false;
    } else if (considerNDR) {
      shapeCost
          = (edgeNode.fixedShapeCostVia | edgeNode.fixedShapeCostViaNDR) != 0;
    } else {
      shapeCost = edgeNode.fixedShapeCostVia != 0;
    }
  }
  const bool guideCost = nodeHasGuide(nextNode);
  const frUInt4 jumper_cost = route_with_jumpers ? 10 : 1;

  if constexpr (!kWatermark) {
    return edgeLength
           + (gridCost || apCost ? router_cfg_->GRIDCOST * edgeLength : 0)
           + (drcCost ? ggDRCCost_ * edgeLength : 0)
           + (markerCost ? ggMarkerCost_ * edgeLength : 0)
           + (shapeCost ? ggFixedShapeCost_ * edgeLength : 0)
           + (blockCost ? router_cfg_->BLOCKCOST * layer->getMinWidth() * 20
                        : 0)
           + (!guideCost ? (router_cfg_->GUIDECOST * jumper_cost) * edgeLength
                         : 0);
  } else {
    uint64_t gridCostVal = (gridCost || apCost)
                               ? uint64_t{router_cfg_->GRIDCOST} * edgeLength
                               : 0;
    if (isWrongWayEdge(gridZ, dir)) {
      gridCostVal
          = scaledWatermarkCost(uint64_t{router_cfg_->GRIDCOST} * edgeLength,
                                wrong_way_watermark_multiplier_);
    }
    const uint64_t cost
        = static_cast<uint64_t>(edgeLength) + gridCostVal
          + (drcCost ? uint64_t{ggDRCCost_} * edgeLength : 0)
          + (markerCost ? uint64_t{ggMarkerCost_} * edgeLength : 0)
          + (shapeCost ? uint64_t{ggFixedShapeCost_} * edgeLength : 0)
          + (blockCost
                 ? uint64_t{router_cfg_->BLOCKCOST} * layer->getMinWidth() * 20
                 : 0)
          + (!guideCost
                 ? uint64_t{router_cfg_->GUIDECOST} * jumper_cost * edgeLength
                 : 0);
    return saturateWatermarkCost(cost);
  }
}

frCost FlexGridGraph::getCosts(frMIdx gridX,
                               frMIdx gridY,
                               frMIdx gridZ,
                               frDirEnum dir,
                               frLayer* layer,
                               bool considerNDR,
                               bool route_with_jumpers) const
{
  const frMIdx currIdx = getIdx(gridX, gridY, gridZ);
  frMIdx nextX = gridX;
  frMIdx nextY = gridY;
  frMIdx nextZ = gridZ;
  getNextGrid(nextX, nextY, nextZ, dir);
  const frMIdx nextIdx = getIdx(nextX, nextY, nextZ);
  const frCoord edgeLength = getEdgeLength(gridX, gridY, gridZ, dir);
  if (wrong_way_watermark_multiplier_ != 1.0f) {
    return getNodeEdgeCost<true>(nodes_[currIdx],
                                 nodes_[nextIdx],
                                 dir,
                                 gridZ,
                                 edgeLength,
                                 layer,
                                 considerNDR,
                                 route_with_jumpers);
  }
  return getNodeEdgeCost<false>(nodes_[currIdx],
                                nodes_[nextIdx],
                                dir,
                                gridZ,
                                edgeLength,
                                layer,
                                considerNDR,
                                route_with_jumpers);
}

bool FlexGridGraph::useNDRCosts(const FlexWavefrontGrid& p) const
{
  if (ndr_) {
    if (p.getSrcTaperBox()
        && p.getSrcTaperBox()->contains(p.x(), p.y(), p.z())) {
      return false;
    }
    if (dstTaperBox_ && dstTaperBox_->contains(p.x(), p.y(), p.z())) {
      return false;
    }
    return true;
  }
  return false;
}

frMIdx FlexGridGraph::getLowerBoundIndex(const frVector<frCoord>& tracks,
                                         frCoord v) const
{
  return std::ranges::lower_bound(tracks, v) - tracks.begin();
}

frMIdx FlexGridGraph::getUpperBoundIndex(const frVector<frCoord>& tracks,
                                         frCoord v) const
{
  auto it = std::ranges::upper_bound(tracks, v);
  if (it == tracks.end()) {
    it = std::prev(it);
  }
  return it - tracks.begin();
}

FlexMazeIdx FlexGridGraph::getTailIdx(const FlexMazeIdx& currIdx,
                                      const FlexWavefrontGrid& currGrid) const
{
  int gridX = currIdx.x();
  int gridY = currIdx.y();
  int gridZ = currIdx.z();
  auto backTraceBuffer = currGrid.getBackTraceBuffer();
  for (int i = 0; i < WAVEFRONTBUFFERSIZE; ++i) {
    int currDirVal
        = backTraceBuffer.to_ulong()
          - ((backTraceBuffer.to_ulong() >> DIRBITSIZE) << DIRBITSIZE);
    frDirEnum currDir = static_cast<frDirEnum>(currDirVal);
    backTraceBuffer >>= DIRBITSIZE;
    getPrevSearchGrid(gridX, gridY, gridZ, currDir);
  }
  return FlexMazeIdx(gridX, gridY, gridZ);
}

void FlexGridGraph::traceBackPath(const FlexWavefrontGrid& currGrid,
                                  std::vector<FlexMazeIdx>& path,
                                  std::vector<FlexMazeIdx>& root,
                                  FlexMazeIdx& ccMazeIdx1,
                                  FlexMazeIdx& ccMazeIdx2) const
{
  frDirEnum prevDir = frDirEnum::UNKNOWN, currDir = frDirEnum::UNKNOWN;
  int currX = currGrid.x(), currY = currGrid.y(), currZ = currGrid.z();
  // pop content in buffer
  auto backTraceBuffer = currGrid.getBackTraceBuffer();
  for (int i = 0; i < WAVEFRONTBUFFERSIZE; ++i) {
    // current grid is src
    if (isSrc(currX, currY, currZ)) {
      break;
    }
    // get last direction
    currDir = getLastDir(backTraceBuffer);
    backTraceBuffer >>= DIRBITSIZE;
    if (currDir == frDirEnum::UNKNOWN) {
      std::cout << "Warning: unexpected direction in tracBackPath\n";
      break;
    }
    root.emplace_back(currX, currY, currZ);
    // push point to path
    if (currDir != prevDir) {
      path.emplace_back(currX, currY, currZ);
    }
    getPrevSearchGrid(currX, currY, currZ, currDir);
    prevDir = currDir;
  }
  // trace back according to grid prev dir
  while (!isSrc(currX, currY, currZ)) {
    // get last direction
    currDir = getPrevAstarNodeDir({currX, currY, currZ});
    root.emplace_back(currX, currY, currZ);
    if (currDir == frDirEnum::UNKNOWN) {
      std::cout << "Warning: unexpected direction in tracBackPath\n";
      break;
    }
    if (currDir != prevDir) {
      path.emplace_back(currX, currY, currZ);
    }
    getPrevSearchGrid(currX, currY, currZ, currDir);
    prevDir = currDir;
  }
  // add final path to src, only add when path exists; no path exists (src =
  // dst)
  if (!path.empty()) {
    path.emplace_back(currX, currY, currZ);
  }
  for (auto& mi : path) {
    ccMazeIdx1.set(std::min(ccMazeIdx1.x(), mi.x()),
                   std::min(ccMazeIdx1.y(), mi.y()),
                   std::min(ccMazeIdx1.z(), mi.z()));
    ccMazeIdx2.set(std::max(ccMazeIdx2.x(), mi.x()),
                   std::max(ccMazeIdx2.y(), mi.y()),
                   std::max(ccMazeIdx2.z(), mi.z()));
  }
}

FlexWavefrontGrid FlexGridGraph::takeNext(
    std::optional<FlexWavefrontGrid>& bypass)
{
  if (bypass) {
    const FlexWavefrontGrid next = *bypass;
    bypass.reset();
    return next;
  }
  const FlexWavefrontGrid next = wavefront_.top();
  wavefront_.pop();
  return next;
}

bool FlexGridGraph::search(std::vector<FlexMazeIdx>& connComps,
                           drPin* nextPin,
                           std::vector<FlexMazeIdx>& path,
                           FlexMazeIdx& ccMazeIdx1,
                           FlexMazeIdx& ccMazeIdx2,
                           const odb::Point& centerPt,
                           std::map<FlexMazeIdx, frBox3D*>& mazeIdx2TaperBox,
                           bool route_with_jumpers)
{
  if (debug_) {
    dump_file_.open("expansions.dump");
  }
  curr_id_ = 1;
  if (drWorker_->getDRIter() >= debugMazeIter) {
    std::cout << "INIT search: target pin " << nextPin->getName()
              << "\nsource points:\n";
    for (auto& idx : connComps) {
      std::cout << idx.x() << " " << idx.y() << " " << idx.z()
                << " coords: " << xCoords_[idx.x()] << " " << yCoords_[idx.y()]
                << "\n";
    }
  }
  // prep nextPinBox
  frMIdx xDim, yDim, zDim;
  getDim(xDim, yDim, zDim);
  FlexMazeIdx dstMazeIdx1(xDim - 1, yDim - 1, zDim - 1);
  FlexMazeIdx dstMazeIdx2(0, 0, 0);
  for (auto& ap : nextPin->getAccessPatterns()) {
    FlexMazeIdx mi = ap->getMazeIdx();
    dstMazeIdx1.set(std::min(dstMazeIdx1.x(), mi.x()),
                    std::min(dstMazeIdx1.y(), mi.y()),
                    std::min(dstMazeIdx1.z(), mi.z()));
    dstMazeIdx2.set(std::max(dstMazeIdx2.x(), mi.x()),
                    std::max(dstMazeIdx2.y(), mi.y()),
                    std::max(dstMazeIdx2.z(), mi.z()));
  }

  wavefront_.cleanup();
  // init wavefront
  odb::Point currPt;
  for (auto& idx : connComps) {
    if (isDst(idx.x(), idx.y(), idx.z())) {
      path.emplace_back(idx.x(), idx.y(), idx.z());
      return true;
    }
    getPoint(currPt, idx.x(), idx.y());
    frCoord currDist = odb::Point::manhattanDistance(currPt, centerPt);
    FlexWavefrontGrid currGrid(
        idx.x(),
        idx.y(),
        idx.z(),
        std::numeric_limits<frCoord>::max(),
        std::numeric_limits<frCoord>::max(),
        true,
        std::numeric_limits<frCoord>::max(),
        currDist,
        0,
        getEstCost(idx, dstMazeIdx1, dstMazeIdx2, frDirEnum::UNKNOWN, 0));
    if (ndr_ && router_cfg_->AUTO_TAPER_NDR_NETS) {
      auto it = mazeIdx2TaperBox.find(idx);
      if (it != mazeIdx2TaperBox.end()) {
        currGrid.setSrcTaperBox(it->second);
      }
    }
    if (debug_) {
      currGrid.setId(curr_id_++);
      printExpansion(currGrid, "Pushing");
    }
    wavefront_.push(currGrid);
  }
  // The successor to process next when it bypasses the queue.
  std::optional<FlexWavefrontGrid> bypass;
  while (bypass || !wavefront_.empty()) {
    auto currGrid = takeNext(bypass);
    if (debug_) {
      printExpansion(currGrid, "Popping");
    }
    const frMIdx currNodeIdx = getIdx(currGrid.x(), currGrid.y(), currGrid.z());
    const Node& currNode = nodes_[currNodeIdx];
    if (currNode.prevDir != 0) {
      continue;
    }
    if (graphics_) {
      graphics_->searchNode(this, currGrid);
    }
    if (drWorker_->getDRIter() >= debugMazeIter) {
      std::cout << "Expanding " << currGrid.x() << " " << currGrid.y() << " "
                << currGrid.z() << " coords: " << xCoords_[currGrid.x()] << " "
                << yCoords_[currGrid.y()] << " cost " << currGrid.getCost()
                << " g " << currGrid.getPathCost() << "\n";
    }
    if (currNode.isDst) {
      traceBackPath(currGrid, path, connComps, ccMazeIdx1, ccMazeIdx2);
      return true;
    }
    // expand and update wavefront
    bypass = expandWavefront(currGrid,
                             currNodeIdx,
                             dstMazeIdx1,
                             dstMazeIdx2,
                             centerPt,
                             route_with_jumpers);
  }
  return false;
}

}  // namespace drt
