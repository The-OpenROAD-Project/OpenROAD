// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dr/FlexGridGraph.h"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

#include "db/obj/frTrackPattern.h"
#include "db/tech/frViaDef.h"
#include "dr/FlexDR.h"
#include "dr/FlexMazeTypes.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

using odb::dbTechLayerDir;
using odb::dbTechLayerType;

namespace drt {
void FlexGridGraph::addAccessPointLocation(frLayerNum layer_num,
                                           frCoord x_coord,
                                           frCoord y_coord)
{
  ap_locs_[layer_num].insert(odb::Point(x_coord, y_coord));
}

void initCoords(const frLayerCoordTrackPatternMap& map,
                std::vector<frCoord>& coords)
{
  coords.clear();
  for (auto& [l, m] : map) {
    coords.reserve(m.size());
    if (coords.empty()) {
      std::ranges::transform(m, std::back_inserter(coords), [](const auto& kv) {
        return kv.first;
      });
    } else {
      auto it = coords.begin();
      for (auto& [k, _] : m) {
        it = std::lower_bound(it, coords.end(), k);
        if (it == coords.end() || *it != k) {
          it = coords.insert(it, k);
        }
      }
    }
  }
}

// Returns the index range of the coordinates in [lo, hi], widened by one index
// on each side where there is one. Both ends are included.
static std::pair<frMIdx, frMIdx> nodeIndexRange(const frVector<frCoord>& coords,
                                                const frCoord lo,
                                                const frCoord hi)
{
  const frMIdx first = std::ranges::lower_bound(coords, lo) - coords.begin();
  const frMIdx last = std::ranges::upper_bound(coords, hi) - coords.begin() - 1;
  return {std::max(first - 1, 0),
          std::min(last + 1, static_cast<frMIdx>(coords.size()) - 1)};
}

bool FlexGridGraph::clipToNodes(frMIdx& x1,
                                frMIdx& y1,
                                frMIdx& x2,
                                frMIdx& y2) const
{
  x1 = std::max(x1, node_x_lo_);
  y1 = std::max(y1, node_y_lo_);
  x2 = std::min(x2, node_x_hi_);
  y2 = std::min(y2, node_y_hi_);
  return x1 <= x2 && y1 <= y2;
}

void FlexGridGraph::getNodeIdxBox(
    FlexMazeIdx& mIdx1,
    FlexMazeIdx& mIdx2,
    const odb::Rect& box,
    const getIdxBox_EnclosureType enclosureOption) const
{
  getIdxBox(mIdx1, mIdx2, box, enclosureOption);
  frMIdx x1 = mIdx1.x();
  frMIdx y1 = mIdx1.y();
  frMIdx x2 = mIdx2.x();
  frMIdx y2 = mIdx2.y();
  clipToNodes(x1, y1, x2, y2);
  mIdx1.set(x1, y1, mIdx1.z());
  mIdx2.set(x2, y2, mIdx2.z());
}

void FlexGridGraph::getNodeRange(FlexMazeIdx& mIdx1, FlexMazeIdx& mIdx2) const
{
  mIdx1.set(node_x_lo_, node_y_lo_, mIdx1.z());
  mIdx2.set(node_x_hi_, node_y_hi_, mIdx2.z());
}

bool FlexGridGraph::isAccessPointLocation(frLayerNum layer_num,
                                          frCoord x_coord,
                                          frCoord y_coord) const
{
  if (ap_locs_.size() <= layer_num) {
    return false;
  }
  const auto& layer_maze_locs = ap_locs_[layer_num];
  return layer_maze_locs.find(odb::Point(x_coord, y_coord))
         != layer_maze_locs.end();
}
void FlexGridGraph::initGrids(const frLayerCoordTrackPatternMap& xMap,
                              const frLayerCoordTrackPatternMap& yMap,
                              const frLayerDirMap& zMap,
                              const odb::Rect& routeBBox)
{
  // initialize coord vectors
  initCoords(xMap, xCoords_);
  initCoords(yMap, yCoords_);
  zCoords_.clear();
  zHeights_.clear();
  layerRouteDirections_.clear();

  frCoord zHeight = 0;
  // std::vector<frCoord> via2viaMinLenTmp(4, 0);
  zCoords_.reserve(zMap.size());
  for (auto& [k, v] : zMap) {
    zCoords_.push_back(k);
    zHeight += getTech()->getLayer(k)->getPitch() * router_cfg_->VIACOST;
    zHeights_.push_back(zHeight);
    layerRouteDirections_.push_back(v);
  }
  // Nodes get state in the route box and one index beyond it on each side.
  std::tie(node_x_lo_, node_x_hi_)
      = nodeIndexRange(xCoords_, routeBBox.xMin(), routeBBox.xMax());
  std::tie(node_y_lo_, node_y_hi_)
      = nodeIndexRange(yCoords_, routeBBox.yMin(), routeBBox.yMax());
}

void FlexGridGraph::initLineTables()
{
  const frMIdx x_size = node_x_hi_ - node_x_lo_ + 1;
  const frMIdx y_size = node_y_hi_ - node_y_lo_ + 1;
  const frMIdx z_dim = zCoords_.size();
  line_base_.assign(z_dim, 0);
  frMIdx num_lines = 0;
  for (frMIdx z = 0; z < z_dim; z++) {
    line_base_[z] = num_lines;
    num_lines += getZDir(z) == dbTechLayerDir::HORIZONTAL ? y_size : x_size;
  }
  line_start_.assign(num_lines, -1);
}

void FlexGridGraph::markLineStored(const frMIdx x,
                                   const frMIdx y,
                                   const frMIdx z)
{
  const bool horz = getZDir(z) == dbTechLayerDir::HORIZONTAL;
  line_start_[line_base_[z] + (horz ? y - node_y_lo_ : x - node_x_lo_)] = 0;
}

void FlexGridGraph::markStoredLines(const frLayerCoordTrackPatternMap& xMap,
                                    const frLayerCoordTrackPatternMap& yMap,
                                    const frLayerDirMap& zMap)
{
  frMIdx z = 0;
  frLayerNum below_num = -1;
  for (const auto& [layer_num, dir] : zMap) {
    const frLayer* layer = getTech()->getLayer(layer_num);
    const bool horz = dir == dbTechLayerDir::HORIZONTAL;
    const frMIdx lo = horz ? node_y_lo_ : node_x_lo_;
    const frMIdx hi = horz ? node_y_hi_ : node_x_hi_;
    const frVector<frCoord>& coords = horz ? yCoords_ : xCoords_;
    const frLayerCoordTrackPatternMap& line_map = horz ? yMap : xMap;
    // Wrong-way edges cross every line of the layer.
    const bool all_lines = router_cfg_->USENONPREFTRACKS
                           && !layer->isUnidirectional()
                           && layer_num >= router_cfg_->BOTTOM_ROUTING_LAYER
                           && layer_num <= router_cfg_->TOP_ROUTING_LAYER;
    // Planar and up edges lie on the layer's own tracks; a via edge from the
    // layer below ends on one of that layer's tracks in this orientation.
    const auto own_it = line_map.find(layer_num);
    const auto below_it = line_map.find(below_num);
    for (frMIdx line = lo; line <= hi; line++) {
      const frCoord coord = coords[line];
      const bool stored
          = all_lines
            || (own_it != line_map.end() && own_it->second.contains(coord))
            || (below_it != line_map.end() && below_it->second.contains(coord));
      if (stored) {
        line_start_[line_base_[z] + line - lo] = 0;
      }
    }
    below_num = layer_num;
    ++z;
  }
}

void FlexGridGraph::initNodes(const frDesign* design,
                              const frLayerCoordTrackPatternMap& xMap,
                              const frLayerCoordTrackPatternMap& yMap,
                              const frLayerDirMap& zMap,
                              const odb::Rect& routeBBox,
                              const bool initDR,
                              const bool followGuide)
{
  initLineTables();
  markStoredLines(xMap, yMap, zMap);
  if (!drWorker_->getSpecialAccessAPs().empty()) {
    // initSpecialAccessEdges adds track entries, so it runs on copies here.
    auto x_map = xMap;
    auto y_map = yMap;
    marking_lines_ = true;
    initSpecialAccessEdges(design, x_map, y_map, routeBBox, initDR);
    marking_lines_ = false;
  }

  const frMIdx x_size = node_x_hi_ - node_x_lo_ + 1;
  const frMIdx y_size = node_y_hi_ - node_y_lo_ + 1;
  const frMIdx z_dim = zCoords_.size();
  frMIdx capacity = 0;
  for (frMIdx z = 0; z < z_dim; z++) {
    const bool horz = getZDir(z) == dbTechLayerDir::HORIZONTAL;
    const frMIdx num_lines = horz ? y_size : x_size;
    const frMIdx line_size = horz ? x_size : y_size;
    for (frMIdx line = 0; line < num_lines; line++) {
      frMIdx& start = line_start_[line_base_[z] + line];
      if (start == 0 || kStoreAllLines) {
        start = capacity;
        capacity += line_size;
      }
    }
  }
  spare_line_start_ = capacity;
  capacity += std::max(x_size, y_size);
  for (frMIdx& start : line_start_) {
    if (start < 0) {
      start = spare_line_start_;
    }
  }

  nodes_.clear();
  nodes_.resize(capacity, Node());
  prevDirs_.clear();
  srcs_.clear();
  dsts_.clear();
  prevDirs_.resize(static_cast<std::size_t>(capacity) * 3, false);
  srcs_.resize(capacity, false);
  dsts_.resize(capacity, false);
  guides_.clear();
  guides_.resize(capacity, !followGuide);
}

bool FlexGridGraph::outOfDieVia(frMIdx x,
                                frMIdx y,
                                frMIdx z,
                                const odb::Rect& dieBox)
{
  frLayerNum lNum = getLayerNum(z) + 1;
  if (lNum > getTech()->getTopLayerNum()) {
    return false;
  }
  const frViaDef* via = getTech()->getLayer(lNum)->getDefaultViaDef();
  if (!via) {
    return true;
  }
  odb::Rect viaBox(via->getLayer1ShapeBox());
  viaBox.merge(via->getLayer2ShapeBox());
  viaBox.moveDelta(xCoords_[x], yCoords_[y]);
  return !dieBox.contains(viaBox);
}
bool FlexGridGraph::hasOutOfDieViol(frMIdx x, frMIdx y, frMIdx z)
{
  const frLayerNum lNum = getLayerNum(z);
  if (!getTech()->getLayer(lNum)->isUnidirectional()) {
    return false;
  }
  odb::Rect testBoxUp;
  if (lNum + 1 <= getTech()->getTopLayerNum()) {
    const frViaDef* via = getTech()->getLayer(lNum + 1)->getDefaultViaDef();
    if (via) {
      testBoxUp = via->getLayer1ShapeBox();
      testBoxUp.merge(via->getLayer2ShapeBox());
      testBoxUp.moveDelta(xCoords_[x], yCoords_[y]);
    } else {
      // artificial value to indicate no via in test below
      dieBox_.bloat(1, testBoxUp);
    }
  }
  odb::Rect testBoxDown;
  if (lNum - 1 >= getTech()->getBottomLayerNum()) {
    const frViaDef* via = getTech()->getLayer(lNum - 1)->getDefaultViaDef();
    if (via) {
      testBoxDown = via->getLayer1ShapeBox();
      testBoxDown.merge(via->getLayer2ShapeBox());
      testBoxDown.moveDelta(xCoords_[x], yCoords_[y]);
    } else {
      // artificial value to indicate no via in test below
      dieBox_.bloat(1, testBoxDown);
    }
  }
  if (getTech()->getLayer(lNum)->isVertical()) {
    return (testBoxUp.xMax() > dieBox_.xMax()
            || testBoxUp.xMin() < dieBox_.xMin())
           && (testBoxDown.xMax() > dieBox_.xMax()
               || testBoxDown.xMin() < dieBox_.xMin());
  }
  // layer is horizontal
  return (testBoxUp.yMax() > dieBox_.yMax()
          || testBoxUp.yMin() < dieBox_.yMin())
         && (testBoxDown.yMax() > dieBox_.yMax()
             || testBoxDown.yMin() < dieBox_.yMin());
}

bool FlexGridGraph::isWorkerBorder(frMIdx v, bool isVert)
{
  if (isVert) {
    return xCoords_[v] == drWorker_->getRouteBox().xMin()
           || xCoords_[v] == drWorker_->getRouteBox().xMax();
  }
  return yCoords_[v] == drWorker_->getRouteBox().yMin()
         || yCoords_[v] == drWorker_->getRouteBox().yMax();
}
bool FlexGridGraph::hasAlignedUpDefTrack(
    frLayerNum layerNum,
    const std::map<frLayerNum, frTrackPattern*>& xSubMap,
    const std::map<frLayerNum, frTrackPattern*>& ySubMap) const
{
  for (frLayerNum lNum = layerNum + 2;
       lNum < (int) getTech()->getLayers().size();
       lNum += 2) {
    auto it = xSubMap.find(lNum);
    if (it != xSubMap.end()) {  // has x track in lNum
      if (it->second) {         // has track pattern, i.e., the track is default
        return true;
      }
    }
    it = ySubMap.find(lNum);
    if (it != ySubMap.end()) {  // has y track in lNum
      if (it->second) {         // has track pattern, i.e., the track is default
        return true;
      }
    }
  }
  return false;
}

void FlexGridGraph::initEdges(const frDesign* design,
                              frLayerCoordTrackPatternMap& xMap,
                              frLayerCoordTrackPatternMap& yMap,
                              const frLayerDirMap& zMap,
                              const odb::Rect& bbox,
                              bool initDR)
{
  frMIdx xDim, yDim, zDim;
  getDim(xDim, yDim, zDim);
  // initialize grid graph
  frMIdx zIdx = 0;
  dieBox_ = design->getTopBlock()->getDieBox();
  for (const auto& [layerNum, dir] : zMap) {
    frLayerNum nonPrefLayerNum;
    const auto layer = getTech()->getLayer(layerNum);
    if (layerNum + 2 <= router_cfg_->TOP_ROUTING_LAYER) {
      nonPrefLayerNum = layerNum + 2;
    } else if (layerNum - 2 >= getTech()->getBottomLayerNum()) {
      nonPrefLayerNum = layerNum - 2;
    } else {
      nonPrefLayerNum = layerNum;
    }
    // Finish flat-map insertions before borrowing references to layer maps.
    for (const auto layer_num : {layerNum, layerNum + 2, nonPrefLayerNum}) {
      xMap.try_emplace(layer_num);
      yMap.try_emplace(layer_num);
    }
    const auto& yLayerMap = yMap.at(layerNum);
    const auto& yLayer2Map = yMap.at(layerNum + 2);
    const auto& yNonPrefLayerMap = yMap.at(nonPrefLayerNum);
    const auto& xLayerMap = xMap.at(layerNum);
    const auto& xLayer2Map = xMap.at(layerNum + 2);
    const auto& xNonPrefLayerMap = xMap.at(nonPrefLayerNum);
    if (dir == dbTechLayerDir::HORIZONTAL) {
      for (frMIdx yIdx = node_y_lo_; yIdx <= node_y_hi_; yIdx++) {
        auto yCoord = yCoords_[yIdx];
        auto yIt = yLayerMap.find(yCoord);
        if (yIt == yLayerMap.end()) {
          continue;
        }
        for (frMIdx xIdx = node_x_lo_; xIdx <= node_x_hi_; xIdx++) {
          // add cost to out-of-die edge
          bool isOutOfDieVia = outOfDieVia(xIdx, yIdx, zIdx, dieBox_);
          // add edge for preferred direction
          if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER
              && layerNum <= router_cfg_->TOP_ROUTING_LAYER) {
            if ((!isOutOfDieVia || !hasOutOfDieViol(xIdx, yIdx, zIdx))
                && (layer->getLef58RightWayOnGridOnlyConstraint() == nullptr
                    || yIt->second != nullptr)) {
              addEdge(xIdx, yIdx, zIdx, frDirEnum::E, bbox, initDR);
              if (yIt->second == nullptr || isWorkerBorder(yIdx, false)) {
                setGridCostE(xIdx, yIdx, zIdx);
              }
            }
          }
          if (isOutOfDieVia) {
            continue;
          }
          auto xCoord = xCoords_[xIdx];
          auto xIt2 = xLayer2Map.find(xCoord);
          if (xIt2 == xLayer2Map.end()) {
            continue;
          }
          // via to upper layer
          const bool is_on_grid
              = yIt->second != nullptr && xIt2->second != nullptr;
          const bool allow_off_grid
              = layer->getLef58RightWayOnGridOnlyConstraint() == nullptr
                || isAccessPointLocation(layerNum, xCoord, yCoord);
          if (is_on_grid || allow_off_grid) {
            addEdge(xIdx, yIdx, zIdx, frDirEnum::U, bbox, initDR);
            if (!is_on_grid) {
              setGridCostU(xIdx, yIdx, zIdx);
            }
          }
        }
      }
      // get non pref track layer --> use upper layer pref dir track if
      // possible
      if (router_cfg_->USENONPREFTRACKS && !layer->isUnidirectional()) {
        for (frMIdx xIdx = node_x_lo_; xIdx <= node_x_hi_; xIdx++) {
          auto xCoord = xCoords_[xIdx];
          auto xIt3 = xNonPrefLayerMap.find(xCoord);
          if (xIt3 == xNonPrefLayerMap.end()) {
            continue;
          }
          for (frMIdx yIdx = node_y_lo_; yIdx <= node_y_hi_; yIdx++) {
            // add edge for non-preferred direction
            // vertical non-pref track
            if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER
                && layerNum <= router_cfg_->TOP_ROUTING_LAYER) {
              addEdge(xIdx, yIdx, zIdx, frDirEnum::N, bbox, initDR);
              setGridCostN(xIdx, yIdx, zIdx);
            }
            // horizontal non-pref track
          }
        }
      }
    } else if (dir == dbTechLayerDir::VERTICAL) {
      for (frMIdx xIdx = node_x_lo_; xIdx <= node_x_hi_; xIdx++) {
        auto xCoord = xCoords_[xIdx];
        auto xIt = xLayerMap.find(xCoord);
        if (xIt == xLayerMap.end()) {
          continue;
        }
        for (frMIdx yIdx = node_y_lo_; yIdx <= node_y_hi_; yIdx++) {
          // add cost to out-of-die edge
          bool isOutOfDieVia = outOfDieVia(xIdx, yIdx, zIdx, dieBox_);
          // add edge for preferred direction
          if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER
              && layerNum <= router_cfg_->TOP_ROUTING_LAYER) {
            if ((!isOutOfDieVia || !hasOutOfDieViol(xIdx, yIdx, zIdx))
                && (layer->getLef58RightWayOnGridOnlyConstraint() == nullptr
                    || xIt->second != nullptr)) {
              addEdge(xIdx, yIdx, zIdx, frDirEnum::N, bbox, initDR);
              if (xIt->second == nullptr || isWorkerBorder(xIdx, true)) {
                setGridCostN(xIdx, yIdx, zIdx);
              }
            }
          }
          if (isOutOfDieVia) {
            continue;
          }
          auto yCoord = yCoords_[yIdx];
          auto yIt2 = yLayer2Map.find(yCoord);
          if (yIt2 == yLayer2Map.end()) {
            continue;
          }
          // via to upper layer
          const bool is_on_grid
              = xIt->second != nullptr && yIt2->second != nullptr;
          const bool allow_off_grid
              = layer->getLef58RightWayOnGridOnlyConstraint() == nullptr
                || isAccessPointLocation(layerNum, xCoord, yCoord);

          if (is_on_grid || allow_off_grid) {
            addEdge(xIdx, yIdx, zIdx, frDirEnum::U, bbox, initDR);
            if (!is_on_grid) {
              setGridCostU(xIdx, yIdx, zIdx);
            }
          }
        }
      }
      // get non pref track layer --> use upper layer pref dir track if
      // possible
      if (router_cfg_->USENONPREFTRACKS && !layer->isUnidirectional()) {
        for (frMIdx yIdx = node_y_lo_; yIdx <= node_y_hi_; yIdx++) {
          auto yCoord = yCoords_[yIdx];
          auto yIt3 = yNonPrefLayerMap.find(yCoord);
          if (yIt3 == yNonPrefLayerMap.end()) {
            continue;
          }
          for (frMIdx xIdx = node_x_lo_; xIdx <= node_x_hi_; xIdx++) {
            // add edge for non-preferred direction
            // vertical non-pref track
            if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER
                && layerNum <= router_cfg_->TOP_ROUTING_LAYER) {
              addEdge(xIdx, yIdx, zIdx, frDirEnum::E, bbox, initDR);
              setGridCostE(xIdx, yIdx, zIdx);
            }
          }
        }
      }
    }
    ++zIdx;
  }
  initSpecialAccessEdges(design, xMap, yMap, bbox, initDR);
}

void FlexGridGraph::initSpecialAccessEdges(const frDesign* design,
                                           frLayerCoordTrackPatternMap& xMap,
                                           frLayerCoordTrackPatternMap& yMap,
                                           const odb::Rect& bbox,
                                           const bool initDR)
{
  // this creates via edges over each ap until reaching a default track or a
  // layer with normal routing; in this case it creates jogs connections to the
  // neighboring tracks
  for (const odb::Point3D& apPt : drWorker_->getSpecialAccessAPs()) {
    for (int i = 0; i < 2; i++) {  // down and up
      bool up = (bool) i;
      int inc = up ? 1 : -1;
      frMIdx startZ = getMazeZIdx(apPt.z());
      frLayerNum nextLNum = getLayerNum(startZ) + 2 * inc;
      if (!up) {
        startZ--;
      }
      frMIdx xIdx = getMazeXIdx(apPt.x());
      frMIdx yIdx = getMazeYIdx(apPt.y());
      // create the edges
      for (int zIdx = startZ; zIdx >= 0 && zIdx < (int) zCoords_.size() - 1;
           zIdx += inc, nextLNum += inc * 2) {
        addEdge(xIdx, yIdx, zIdx, frDirEnum::U, bbox, initDR);
        frLayer* nextLayer = getTech()->getLayer(nextLNum);
        const bool restrictedRouting
            = nextLayer->isUnidirectional()
              || nextLNum < router_cfg_->BOTTOM_ROUTING_LAYER
              || nextLNum > router_cfg_->TOP_ROUTING_LAYER;
        if (!restrictedRouting || nextLayer->isVertical()) {
          auto& xSubMap = xMap[nextLNum];
          auto xTrack = xSubMap.find(apPt.x());
          if (xTrack != xSubMap.end() && xTrack->second != nullptr) {
            break;
          }
        }
        if (!restrictedRouting || nextLayer->isHorizontal()) {
          auto& ySubMap = yMap[nextLNum];
          auto yTrack = ySubMap.find(apPt.y());
          if (yTrack != ySubMap.end() && yTrack->second != nullptr) {
            break;
          }
        }
        // didn't find default track, then create tracks if possible
        if (!restrictedRouting
            && nextLNum >= router_cfg_->VIA_ACCESS_LAYERNUM) {
          dbTechLayerDir prefDir
              = design->getTech()->getLayer(nextLNum)->getDir();
          xMap[nextLNum][apPt.x()] = nullptr;  // to keep coherence
          yMap[nextLNum][apPt.y()] = nullptr;
          frMIdx nextZ = up ? zIdx + 1 : zIdx;
          // This is a value to make sure the edges we are adding will
          // reach a track on the layer of interest.  It is simpler to
          // be conservative than trying to figure out how many edges
          // to add to hit it precisely.  I intend to obviate the need
          // for this whole approach next.  Note that addEdge checks
          // for bounds so I don't.
          const int max_offset = 20;
          if (prefDir == dbTechLayerDir::HORIZONTAL) {
            for (int offset = 0; offset < max_offset; ++offset) {
              addEdge(xIdx, yIdx + offset, nextZ, frDirEnum::N, bbox, initDR);
              addEdge(xIdx, yIdx - offset, nextZ, frDirEnum::S, bbox, initDR);
            }
          } else {
            for (int offset = 0; offset < max_offset; ++offset) {
              addEdge(xIdx + offset, yIdx, nextZ, frDirEnum::E, bbox, initDR);
              addEdge(xIdx - offset, yIdx, nextZ, frDirEnum::W, bbox, initDR);
            }
          }
          break;
        }
      }
    }
  }
}

// initialization: update grid graph topology, does not assign edge cost
void FlexGridGraph::init(const frDesign* design,
                         const odb::Rect& routeBBox,
                         const odb::Rect& extBBox,
                         frLayerCoordTrackPatternMap& xMap,
                         frLayerCoordTrackPatternMap& yMap,
                         bool initDR,
                         bool followGuide)
{
  auto* via_data = getDRWorker()->getViaData();
  halfViaEncArea_ = &via_data->halfViaEncArea;

  // get tracks intersecting with the Maze bbox
  frLayerDirMap zMap;
  size_t layerCount = design->getTech()->getLayers().size();
  zMap.reserve(layerCount);

  initTracks(design, xMap, yMap, zMap, extBBox);
  initGrids(xMap, yMap, zMap, routeBBox);  // buildGridGraph
  initNodes(design, xMap, yMap, zMap, routeBBox, initDR, followGuide);
  initEdges(
      design, xMap, yMap, zMap, routeBBox, initDR);  // add edges and edgeCost
  initPassThrough();
  ap_locs_.clear();
}

void FlexGridGraph::initPassThrough()
{
  const frMIdx z_dim = zCoords_.size();
  for (frMIdx z = 0; z < z_dim; z++) {
    const bool horz = getZDir(z) == dbTechLayerDir::HORIZONTAL;
    const frMIdx line_lo = horz ? node_y_lo_ : node_x_lo_;
    const frMIdx line_hi = horz ? node_y_hi_ : node_x_hi_;
    const frMIdx pos_lo = horz ? node_x_lo_ : node_y_lo_;
    const frMIdx pos_hi = horz ? node_x_hi_ : node_y_hi_;
    for (frMIdx line = line_lo; line <= line_hi; line++) {
      const frMIdx start = line_start_[line_base_[z] + line - line_lo];
      if (start == spare_line_start_) {
        continue;
      }
      const frMIdx prev_start
          = line > line_lo ? line_start_[line_base_[z] + line - 1 - line_lo]
                           : spare_line_start_;
      for (frMIdx pos = pos_lo; pos <= pos_hi; pos++) {
        const frMIdx offset = pos - pos_lo;
        Node& node = nodes_[start + offset];
        // Edges along the line and from the previous line.
        const bool along_next = horz ? node.hasEastEdge : node.hasNorthEdge;
        const bool cross_next = horz ? node.hasNorthEdge : node.hasEastEdge;
        const bool along_prev
            = pos > pos_lo
              && (horz ? nodes_[start + offset - 1].hasEastEdge
                       : nodes_[start + offset - 1].hasNorthEdge);
        const bool cross_prev
            = prev_start != spare_line_start_
              && (horz ? nodes_[prev_start + offset].hasNorthEdge
                       : nodes_[prev_start + offset].hasEastEdge);
        const frMIdx x = horz ? pos : line;
        const frMIdx y = horz ? line : pos;
        const bool via = node.hasUpEdge
                         || (z > 0 && nodes_[getIdx(x, y, z - 1)].hasUpEdge);
        node.isPassThrough
            = !via
              && ((along_next && along_prev && !cross_next && !cross_prev)
                  || (cross_next && cross_prev && !along_next && !along_prev));
      }
    }
  }
}

// initialization helpers
// get all tracks intersecting with the Maze bbox, left/bottom are inclusive
void FlexGridGraph::initTracks(
    const frDesign* design,
    frLayerCoordTrackPatternMap& horLoc2TrackPatterns,
    frLayerCoordTrackPatternMap& vertLoc2TrackPatterns,
    frLayerDirMap& layerNum2PreRouteDir,
    const odb::Rect& bbox)
{
  for (auto& layer : getTech()->getLayers()) {
    if (layer->getType() != dbTechLayerType::ROUTING) {
      continue;
    }
    frLayerNum currLayerNum = layer->getLayerNum();
    // Layers above TOP_ROUTING_LAYER carry no routing edges or access vias
    // (initEdges and the special-access via loop already cap work at
    // TOP_ROUTING_LAYER), yet they were still added to the grid here, sizing
    // nodes_, the per-node arrays, and the maze search bounds across the full
    // layer stack. Skip them so the grid graph spans only the routing range,
    // cutting detailed-route memory and runtime when the design's top routing
    // layer is below the technology top. Default TOP_ROUTING_LAYER is INT_MAX,
    // so this is a no-op unless the top routing layer is explicitly lowered.
    if (currLayerNum > router_cfg_->TOP_ROUTING_LAYER) {
      continue;
    }
    dbTechLayerDir currPrefRouteDir = layer->getDir();
    for (auto& tp : design->getTopBlock()->getTrackPatterns(currLayerNum)) {
      // Load only preferred-direction tracks when wrong-way routing uses
      // adjacent layers (USENONPREFTRACKS) or is forbidden (unidirectional).
      bool flag
          = (router_cfg_->USENONPREFTRACKS || layer->isUnidirectional())
                ? (tp->isHorizontal()
                   && currPrefRouteDir == dbTechLayerDir::VERTICAL)
                      || (!tp->isHorizontal()
                          && currPrefRouteDir == dbTechLayerDir::HORIZONTAL)
                : true;
      if (flag) {
        int trackNum = ((tp->isHorizontal() ? bbox.xMin() : bbox.yMin())
                        - tp->getStartCoord())
                       / (int) tp->getTrackSpacing();
        trackNum = std::max(trackNum, 0);
        if (trackNum * (int) tp->getTrackSpacing() + tp->getStartCoord()
            < (tp->isHorizontal() ? bbox.xMin() : bbox.yMin())) {
          ++trackNum;
        }
        for (; trackNum < (int) tp->getNumTracks()
               && trackNum * (int) tp->getTrackSpacing() + tp->getStartCoord()
                      < (tp->isHorizontal() ? bbox.xMax() : bbox.yMax());
             ++trackNum) {
          frCoord trackLoc
              = trackNum * tp->getTrackSpacing() + tp->getStartCoord();
          if (tp->isHorizontal()) {
            horLoc2TrackPatterns[currLayerNum][trackLoc] = tp.get();
          } else {
            vertLoc2TrackPatterns[currLayerNum][trackLoc] = tp.get();
          }
        }
      }
    }
    layerNum2PreRouteDir[currLayerNum] = currPrefRouteDir;
  }
}

void FlexGridGraph::resetStatus()
{
  resetSrc();
  resetDst();
  resetPrevNodeDir();
}

void FlexGridGraph::resetSrc()
{
  srcs_.assign(srcs_.size(), false);
}

void FlexGridGraph::resetDst()
{
  dsts_.assign(dsts_.size(), false);
}

void FlexGridGraph::resetPrevNodeDir()
{
  prevDirs_.assign(prevDirs_.size(), false);
}

// print the grid graph with edge and vertex for debug purpose
void FlexGridGraph::print() const
{
  std::ofstream mazeLog(router_cfg_->OUT_MAZE_FILE.c_str());
  if (mazeLog.is_open()) {
    // print edges
    odb::Rect gridBBox;
    getBBox(gridBBox);
    mazeLog << "printing Maze grid (" << gridBBox.xMin() << ", "
            << gridBBox.yMin() << ") -- (" << gridBBox.xMax() << ", "
            << gridBBox.yMax() << ")\n";
    frMIdx xDim, yDim, zDim;
    getDim(xDim, yDim, zDim);

    if (xDim == 0 || yDim == 0 || zDim == 0) {
      std::cout << "Error: dimension == 0\n";
      return;
    }
    std::cout << "extBBox (xDim, yDim, zDim) = (" << xDim << ", " << yDim
              << ", " << zDim << ")\n";

    odb::Point p;
    for (frMIdx xIdx = 0; xIdx < xDim; ++xIdx) {
      for (frMIdx yIdx = 0; yIdx < yDim; ++yIdx) {
        for (frMIdx zIdx = 0; zIdx < zDim; ++zIdx) {
          if (hasEdge(xIdx, yIdx, zIdx, frDirEnum::N)) {
            if (yIdx + 1 >= yDim) {
              std::cout << "Error: no edge (" << xIdx << ", " << yIdx << ", "
                        << zIdx << ", N) " << yDim << '\n';
              continue;
            }
            mazeLog << "Edge: " << getPoint(p, xIdx, yIdx).x() << " "
                    << getPoint(p, xIdx, yIdx).y() << " " << zIdx << " "
                    << getPoint(p, xIdx, yIdx + 1).x() << " "
                    << getPoint(p, xIdx, yIdx + 1).y() << " " << zIdx << "\n";
          }
          if (hasEdge(xIdx, yIdx, zIdx, frDirEnum::E)) {
            if (xIdx + 1 >= xDim) {
              std::cout << "Error: no edge (" << xIdx << ", " << yIdx << ", "
                        << zIdx << ", E) " << xDim << '\n';
              continue;
            }
            mazeLog << "Edge: " << getPoint(p, xIdx, yIdx).x() << " "
                    << getPoint(p, xIdx, yIdx).y() << " " << zIdx << " "
                    << getPoint(p, xIdx + 1, yIdx).x() << " "
                    << getPoint(p, xIdx + 1, yIdx).y() << " " << zIdx << "\n";
          }
          if (hasEdge(xIdx, yIdx, zIdx, frDirEnum::U)) {
            if (zIdx + 1 >= zDim) {
              std::cout << "Error: no edge (" << xIdx << ", " << yIdx << ", "
                        << zIdx << ", U) " << zDim << '\n';
              continue;
            }
            mazeLog << "Edge: " << getPoint(p, xIdx, yIdx).x() << " "
                    << getPoint(p, xIdx, yIdx).y() << " " << zIdx << " "
                    << getPoint(p, xIdx, yIdx).x() << " "
                    << getPoint(p, xIdx, yIdx).y() << " " << zIdx + 1 << "\n";
          }
        }
      }
    }
  } else {
    std::cout << "Error: Fail to open maze log\n";
  }
}

}  // namespace drt
