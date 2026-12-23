// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

#include "DataType.h"
#include "FastRoute.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/MinMax.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace grt {

using utl::GRT;

void Maze3DHeuristic::initForNet(
    const int min_layer,
    const int max_layer,
    const std::span<const odb::dbTechLayerDir> layer_directions,
    const std::span<const int> wire_step_cost,
    const std::span<const int> up_via_cost,
    const std::span<const int> down_via_cost)
{
  const int num_layers = static_cast<int>(wire_step_cost.size());
  min_h_cost_ = big_int_;
  min_v_cost_ = big_int_;
  const int lo_layer = std::max(0, min_layer);
  const int hi_layer = std::min(num_layers - 1, max_layer);
  for (int l = lo_layer; l <= hi_layer; l++) {
    const int step_cost = std::clamp(wire_step_cost[l], 0, big_int_);
    if (layer_directions[l] == odb::dbTechLayerDir::HORIZONTAL) {
      min_h_cost_ = std::min(min_h_cost_, step_cost);
    } else {
      min_v_cost_ = std::min(min_v_cost_, step_cost);
    }
  }

  up_via_pref_.assign(num_layers, 0);
  down_via_pref_.assign(num_layers, 0);
  via_h_.assign(num_layers, 0);
  for (int l = 1; l < num_layers; l++) {
    up_via_pref_[l]
        = up_via_pref_[l - 1] + std::clamp(up_via_cost[l - 1], 0, big_int_);
    down_via_pref_[l]
        = down_via_pref_[l - 1] + std::clamp(down_via_cost[l], 0, big_int_);
  }
}

void Maze3DHeuristic::setDestBounds(const odb::Rect& dest_xy,
                                    const int dest_llo,
                                    const int dest_lhi)
{
  dest_xlo_ = dest_xy.xMin();
  dest_xhi_ = dest_xy.xMax();
  dest_ylo_ = dest_xy.yMin();
  dest_yhi_ = dest_xy.yMax();

  const int num_layers = static_cast<int>(via_h_.size());
  if (num_layers == 0) {
    return;
  }
  const int llo = std::clamp(dest_llo, 0, num_layers - 1);
  const int lhi = std::clamp(dest_lhi, 0, num_layers - 1);
  if (llo > lhi) {
    std::ranges::fill(via_h_, 0);
    return;
  }
  for (int l = 0; l < num_layers; l++) {
    if (l < llo) {
      via_h_[l] = up_via_pref_[llo] - up_via_pref_[l];
    } else if (l > lhi) {
      via_h_[l] = down_via_pref_[l] - down_via_pref_[lhi];
    } else {
      via_h_[l] = 0;
    }
  }
}

void Maze3DHeuristic::initForEdge(const std::span<const int> dest_indices,
                                  const int region_x1,
                                  const int region_y1,
                                  const int reg_w,
                                  const int reg_hv)
{
  if (dest_indices.empty()) {
    dest_xlo_ = std::numeric_limits<int>::min();
    dest_xhi_ = std::numeric_limits<int>::max();
    dest_ylo_ = std::numeric_limits<int>::min();
    dest_yhi_ = std::numeric_limits<int>::max();
    std::ranges::fill(via_h_, 0);
    return;
  }

  int dest_xlo = std::numeric_limits<int>::max();
  int dest_xhi = std::numeric_limits<int>::min();
  int dest_ylo = std::numeric_limits<int>::max();
  int dest_yhi = std::numeric_limits<int>::min();
  int dest_llo = std::numeric_limits<int>::max();
  int dest_lhi = std::numeric_limits<int>::min();
  for (const int i : dest_indices) {
    const int rem = i % reg_hv;
    const int px = region_x1 + rem % reg_w;
    const int py = region_y1 + rem / reg_w;
    const int pl = i / reg_hv;
    dest_xlo = std::min(dest_xlo, px);
    dest_xhi = std::max(dest_xhi, px);
    dest_ylo = std::min(dest_ylo, py);
    dest_yhi = std::max(dest_yhi, py);
    dest_llo = std::min(dest_llo, pl);
    dest_lhi = std::max(dest_lhi, pl);
  }
  setDestBounds(
      odb::Rect(dest_xlo, dest_ylo, dest_xhi, dest_yhi), dest_llo, dest_lhi);
}

void Maze3DScratch::resetRegion(const int x1,
                                const int x2,
                                const int y1,
                                const int y2)
{
  region_x1 = x1;
  region_x2 = x2;
  region_y1 = y1;
  region_y2 = y2;
  region_width = x2 - x1 + 1;
  region_area = region_width * (y2 - y1 + 1);
  const int total = region_area * num_layers;
  if (nodes.size() < static_cast<size_t>(total)) {
    nodes.resize(total);
    corr_edge.resize(total);
  }
  if (++cur_stamp == 0) {
    cur_stamp = 1;
    for (Maze3DNode& node : nodes) {
      node.stamp = 0;
    }
  }
  src_heap.clear();
  dest_heap.clear();
}

namespace {

int clampedViaCost(const int via_cost,
                   const int via_resistance_cost,
                   const int big_int)
{
  const int64_t total = static_cast<int64_t>(via_cost) + via_resistance_cost;
  return static_cast<int>(std::clamp<int64_t>(total, 0, big_int));
}

inline void seedMaze3DNode(const int idx,
                           const uint16_t cur_stamp,
                           Maze3DNode* const nodes,
                           MinHeap3D& src_heap)
{
  Maze3DNode& node = nodes[idx];
  node.stamp = cur_stamp;
  node.d1 = 0;
  node.path_len = 0;
  node.dir = Direction::Origin;
  src_heap.pushSeed(idx, nodes);
}

[[gnu::always_inline]]
inline void relaxNeighbor3D(const int nbr_idx,
                            const int nbr_l,
                            const int nbr_x,
                            const int nbr_y,
                            const int64_t tmp,
                            const int path_len,
                            const Direction dir,
                            const int big_int,
                            const uint16_t cur_stamp,
                            Maze3DNode* const nodes,
                            MinHeap3D& src_heap,
                            const Maze3DHeuristic& heuristic)
{
  if (tmp >= big_int) {
    return;
  }
  const int tmp_int = static_cast<int>(tmp);
  Maze3DNode& node = nodes[nbr_idx];
  const bool is_new = node.stamp != cur_stamp;
  if (!is_new && node.d1 <= tmp_int) {
    return;
  }
  node.stamp = cur_stamp;
  node.d1 = tmp_int;
  node.path_len = path_len;
  node.dir = dir;
  const uint64_t key = heuristic.key(tmp_int, nbr_l, nbr_x, nbr_y);
  if (is_new) {
    src_heap.insert(nbr_idx, key, nodes);
  } else {
    src_heap.decreaseKey(nbr_idx, key, nodes);
  }
}

}  // namespace

void FastRouteCore::addNeighborPoints(const int netID,
                                      const int n1,
                                      const int n2,
                                      const bool is_src,
                                      Maze3DScratch& scratch)
{
  const auto& treeedges = sttrees_[netID].edges;
  const auto& treenodes = sttrees_[netID].nodes;

  const int x1 = treenodes[n1].x;
  const int y1 = treenodes[n1].y;

  Maze3DNode* const nodes = scratch.nodes.data();
  const uint16_t cur_stamp = scratch.cur_stamp;
  int* corr_edge_base = scratch.corr_edge.data();
  MinHeap3D& src_heap = scratch.src_heap;
  std::vector<int>& dest_heap = scratch.dest_heap;

  const int numNodes = sttrees_[netID].num_nodes();
  // Reuse scratch buffers instead of allocating per call (mirrors the
  // maze2D visited_2D_/queue_2D_ pattern). heapVisited must start all-false;
  // heapQueue is written before read so only its size matters.
  scratch.visited.assign(numNodes, false);
  scratch.queue.resize(numNodes);
  std::vector<bool>& heapVisited = scratch.visited;
  std::vector<int>& heapQueue = scratch.queue;

  int queuehead = 0;
  int queuetail = 0;

  int nt = treenodes[n1].stackAlias;

  // add n1 into heap
  for (int l = treenodes[nt].botL; l <= treenodes[nt].topL; l++) {
    const int idx = scratch.localIndex(l, y1, x1);
    if (is_src) {
      seedMaze3DNode(idx, cur_stamp, nodes, src_heap);
    } else {
      dest_heap.push_back(idx);
    }
    heapVisited[n1] = true;
  }

  // add n1 into the heapQueue
  heapQueue[queuetail] = n1;
  queuetail++;

  // loop to find all the edges in subtree
  while (queuetail > queuehead) {
    // get cur node from the queuehead
    const int cur = heapQueue[queuehead];
    queuehead++;
    heapVisited[cur] = true;
    const int nbrCount = treenodes[cur].nbr_count;
    for (int i = 0; i < nbrCount; i++) {
      const int nbr = treenodes[cur].nbr[i];
      const int edge = treenodes[cur].edge[i];
      if (nbr == n2) {
        continue;
      }
      if (heapVisited[nbr]) {
        continue;
      }
      // put all the grids of the adjacent tree edges into heap
      if (treeedges[edge].route.routelen > 0) {
        // not a degraded edge
        // put nbr into heap if in enlarged region
        const int nbrX = treenodes[nbr].x;
        const int nbrY = treenodes[nbr].y;
        if (scratch.inRegion(nbrX, nbrY)) {
          nt = treenodes[nbr].stackAlias;
          for (int l = treenodes[nt].botL; l <= treenodes[nt].topL; l++) {
            const int idx = scratch.localIndex(l, nbrY, nbrX);
            if (is_src) {
              seedMaze3DNode(idx, cur_stamp, nodes, src_heap);
            } else {
              dest_heap.push_back(idx);
            }
            corr_edge_base[idx] = edge;
          }
        }

        // the coordinates of two end nodes of the edge

        const Route* route = &(treeedges[edge].route);
        if (route->type == RouteType::MazeRoute) {
          for (int j = 1; j < route->routelen; j++) {
            // don't put edge_n1 and edge_n2 into heap
            const GPoint3D& pt = route->grids[j];

            if (scratch.inRegion(pt.x, pt.y)) {
              const int idx = scratch.localIndex(pt.layer, pt.y, pt.x);
              if (is_src) {
                seedMaze3DNode(idx, cur_stamp, nodes, src_heap);
              } else {
                dest_heap.push_back(idx);
              }
              corr_edge_base[idx] = edge;
            }
          }

        }  // if MazeRoute
      }  // if not a degraded edge (len>0)

      // add the neighbor of cur node into heapQueue
      heapQueue[queuetail] = nbr;
      queuetail++;

    }  // loop i (neigbors for cur node)
  }  // while heapQueue is not empty
}

void FastRouteCore::setupHeap3D(int netID, int edgeID, Maze3DScratch& scratch)
{
  const auto& treeedges = sttrees_[netID].edges;
  const auto& treenodes = sttrees_[netID].nodes;

  const int num_terminals = sttrees_[netID].num_terminals;

  const int n1 = treeedges[edgeID].n1;
  const int n2 = treeedges[edgeID].n2;
  const int x1 = treenodes[n1].x;
  const int y1 = treenodes[n1].y;
  const int x2 = treenodes[n2].x;
  const int y2 = treenodes[n2].y;

  scratch.src_heap.clear();
  scratch.dest_heap.clear();

  if (num_terminals == 2) {  // 2-pin net
    const int node1_alias = treenodes[n1].stackAlias;
    const int node2_alias = treenodes[n2].stackAlias;

    const int pin_idx1 = sttrees_[netID].node_to_pin_idx[node1_alias];
    const int pin_idx2 = sttrees_[netID].node_to_pin_idx[node2_alias];

    const int node1_access_layer = nets_[netID]->getPinL()[pin_idx1];
    const int node2_access_layer = nets_[netID]->getPinL()[pin_idx2];

    const int idx1 = scratch.localIndex(node1_access_layer, y1, x1);
    const int idx2 = scratch.localIndex(node2_access_layer, y2, x2);

    seedMaze3DNode(
        idx1, scratch.cur_stamp, scratch.nodes.data(), scratch.src_heap);
    scratch.dest_heap.push_back(idx2);
  } else {  // net with more than 2 pins
    // find all the grids on tree edges in subtree t1 (connecting to n1) and put
    // them into src_heap
    addNeighborPoints(netID, n1, n2, /*is_src=*/true, scratch);

    // find all the grids on tree edges in subtree t2 (connecting
    // to n2) and put them into dest_heap
    addNeighborPoints(netID, n2, n1, /*is_src=*/false, scratch);
  }  // net with more than two pins
}

void FastRouteCore::newUpdateNodeLayers(std::vector<TreeNode>& treenodes,
                                        const int edgeID,
                                        const int n1,
                                        const int lastL)
{
  const int con = treenodes[n1].conCNT;

  treenodes[n1].heights[con] = lastL;
  treenodes[n1].eID[con] = edgeID;
  treenodes[n1].conCNT++;
  if (treenodes[n1].topL < lastL) {
    treenodes[n1].topL = lastL;
    treenodes[n1].hID = edgeID;
  }
  if (treenodes[n1].botL > lastL) {
    treenodes[n1].botL = lastL;
    treenodes[n1].lID = edgeID;
  }
}

int FastRouteCore::copyGrids3D(std::vector<TreeNode>& treenodes,
                               int n1,
                               int n2,
                               std::vector<TreeEdge>& treeedges,
                               int edge_n1n2,
                               std::vector<GPoint3D>& grids_n1n2)
{
  const int16_t n1x = treenodes[n1].x;
  const int16_t n1y = treenodes[n1].y;
  const int16_t n1l = treenodes[n1].botL;
  const int routelen = treeedges[edge_n1n2].route.routelen;

  if (routelen > 0) {
    grids_n1n2.reserve(routelen + 1);
  }

  int cnt = 0;
  if (treeedges[edge_n1n2].n1 == n1) {  // n1 is the first node of (n1, n2)
    if (treeedges[edge_n1n2].route.routelen > 0) {
      for (int i = 0; i <= treeedges[edge_n1n2].route.routelen; i++) {
        grids_n1n2.push_back({treeedges[edge_n1n2].route.grids[i].x,
                              treeedges[edge_n1n2].route.grids[i].y,
                              treeedges[edge_n1n2].route.grids[i].layer});
        cnt++;
      }
    }  // MazeRoute
    else
    // NoRoute
    {
      grids_n1n2.push_back({n1x, n1y, n1l});
      cnt++;
    }
  }  // if n1 is the first node of (n1, n2)
  else  // n2 is the first node of (n1, n2)
  {
    if (treeedges[edge_n1n2].route.routelen > 0) {
      for (int i = treeedges[edge_n1n2].route.routelen; i >= 0; i--) {
        grids_n1n2.push_back({treeedges[edge_n1n2].route.grids[i].x,
                              treeedges[edge_n1n2].route.grids[i].y,
                              treeedges[edge_n1n2].route.grids[i].layer});
        cnt++;
      }
    }  // MazeRoute
    else  // NoRoute
    {
      grids_n1n2.push_back({n1x, n1y, n1l});
      cnt++;
    }  // MazeRoute
  }

  return cnt;
}

void FastRouteCore::updateRouteType13D(int netID,
                                       std::vector<TreeNode>& treenodes,
                                       int n1,
                                       int A1,
                                       int A2,
                                       int E1x,
                                       int E1y,
                                       std::vector<TreeEdge>& treeedges,
                                       int edge_n1A1,
                                       int edge_n1A2)
{
  std::vector<GPoint3D> grids_n1A1;
  std::vector<GPoint3D> grids_n1A2;

  // copy all the grids on (n1, A1) and (n2, A2) to tmp arrays, and keep the
  // grids order A1->n1->A2 copy (n1, A1)
  const int cnt_n1A1
      = copyGrids3D(treenodes, A1, n1, treeedges, edge_n1A1, grids_n1A1);

  // copy (n1, A2)
  const int cnt_n1A2
      = copyGrids3D(treenodes, n1, A2, treeedges, edge_n1A2, grids_n1A2);

  if (cnt_n1A1 == 1) {
    logger_->error(
        GRT, 187, "In 3D maze routing, type 1 node shift, cnt_n1A1 is 1.");
  }

  int E1_pos1 = -1;
  for (int i = 0; i < cnt_n1A1; i++) {
    if (grids_n1A1[i].x == E1x && grids_n1A1[i].y == E1y)  // reach the E1
    {
      E1_pos1 = i;
      break;
    }
  }

  if (E1_pos1 == -1) {
    logger_->error(GRT, 171, "Invalid index for position ({}, {}).", E1x, E1y);
  }

  int E1_pos2 = 0;
  for (int i = cnt_n1A1 - 1; i >= 0; i--) {
    if (grids_n1A1[i].x == E1x && grids_n1A1[i].y == E1y)  // reach the E1
    {
      E1_pos2 = i;
      break;
    }
  }

  // reallocate memory for route.gridsX and route.gridsY
  if (treeedges[edge_n1A1].route.type == RouteType::MazeRoute
      && treeedges[edge_n1A1].route.routelen > 0) {
    treeedges[edge_n1A1].route.grids.clear();
  }
  treeedges[edge_n1A1].route.grids.resize(E1_pos1 + 1);

  const int A1x = treenodes[A1].x;
  const int A1y = treenodes[A1].y;
  const int A2x = treenodes[A2].x;
  const int A2y = treenodes[A2].y;

  if (A1x <= E1x) {
    int cnt = 0;
    for (int i = 0; i <= E1_pos1; i++) {
      treeedges[edge_n1A1].route.grids[cnt] = grids_n1A1[i];
      cnt++;
    }
    treeedges[edge_n1A1].n1 = A1;
    treeedges[edge_n1A1].n2 = n1;
  } else {
    int cnt = 0;
    for (int i = E1_pos1; i >= 0; i--) {
      treeedges[edge_n1A1].route.grids[cnt] = grids_n1A1[i];
      cnt++;
    }
    treeedges[edge_n1A1].n1 = n1;
    treeedges[edge_n1A1].n2 = A1;
  }
  treeedges[edge_n1A1].len = abs(A1x - E1x) + abs(A1y - E1y);

  treeedges[edge_n1A1].route.type = RouteType::MazeRoute;
  treeedges[edge_n1A1].route.routelen = E1_pos1;

  // reallocate memory for route.gridsX and route.gridsY
  if (treeedges[edge_n1A2].route.type == RouteType::MazeRoute
      && treeedges[edge_n1A2].route.routelen > 0) {
    treeedges[edge_n1A2].route.grids.clear();
  }

  if (cnt_n1A2 > 1) {
    treeedges[edge_n1A2].route.grids.resize(
        cnt_n1A1 + cnt_n1A2 - E1_pos2 - 1
        + abs(grids_n1A1[cnt_n1A1 - 1].layer - grids_n1A2[0].layer));
  } else {
    treeedges[edge_n1A2].route.grids.resize(cnt_n1A1 + cnt_n1A2 - E1_pos2 - 1);
  }

  int cnt;
  if (E1x <= A2x) {
    cnt = 0;
    for (int i = E1_pos2; i < cnt_n1A1; i++) {
      treeedges[edge_n1A2].route.grids[cnt] = grids_n1A1[i];
      cnt++;
    }
    if (cnt_n1A2 > 1) {
      if (grids_n1A1[cnt_n1A1 - 1].layer > grids_n1A2[0].layer) {
        for (int16_t l = grids_n1A1[cnt_n1A1 - 1].layer - 1;
             l >= grids_n1A2[0].layer;
             l--) {
          treeedges[edge_n1A2].route.grids[cnt]
              = {grids_n1A2[0].x, grids_n1A2[0].y, l};
          cnt++;
        }
      } else if (grids_n1A1[cnt_n1A1 - 1].layer < grids_n1A2[0].layer) {
        for (int16_t l = grids_n1A1[cnt_n1A1 - 1].layer + 1;
             l <= grids_n1A2[0].layer;
             l++) {
          treeedges[edge_n1A2].route.grids[cnt]
              = {grids_n1A2[0].x, grids_n1A2[0].y, l};
          cnt++;
        }
      }
    }

    for (int i = 1; i < cnt_n1A2; i++)  // 0 is n1 again, so no repeat
    {
      treeedges[edge_n1A2].route.grids[cnt] = grids_n1A2[i];
      cnt++;
    }
    treeedges[edge_n1A2].n1 = n1;
    treeedges[edge_n1A2].n2 = A2;
  } else {
    cnt = 0;
    for (int i = cnt_n1A2 - 1; i >= 1; i--)  // 0 is n1 again, so no repeat
    {
      treeedges[edge_n1A2].route.grids[cnt] = grids_n1A2[i];
      cnt++;
    }

    if (cnt_n1A2 > 1) {
      if (grids_n1A1[cnt_n1A1 - 1].layer > grids_n1A2[0].layer) {
        for (int16_t l = grids_n1A2[0].layer;
             l < grids_n1A1[cnt_n1A1 - 1].layer;
             l++) {
          treeedges[edge_n1A2].route.grids[cnt]
              = {grids_n1A2[0].x, grids_n1A2[0].y, l};
          cnt++;
        }
      } else if (grids_n1A1[cnt_n1A1 - 1].layer < grids_n1A2[0].layer) {
        for (int16_t l = grids_n1A2[0].layer;
             l > grids_n1A1[cnt_n1A1 - 1].layer;
             l--) {
          treeedges[edge_n1A2].route.grids[cnt]
              = {grids_n1A2[0].x, grids_n1A2[0].y, l};
          cnt++;
        }
      }
    }
    for (int i = cnt_n1A1 - 1; i >= E1_pos2; i--) {
      treeedges[edge_n1A2].route.grids[cnt] = grids_n1A1[i];
      cnt++;
    }
    treeedges[edge_n1A2].n1 = A2;
    treeedges[edge_n1A2].n2 = n1;
  }
  treeedges[edge_n1A2].route.type = RouteType::MazeRoute;
  treeedges[edge_n1A2].route.routelen = cnt - 1;
  treeedges[edge_n1A2].len = abs(A2x - E1x) + abs(A2y - E1y);

  treenodes[n1].x = E1x;
  treenodes[n1].y = E1y;
}

void FastRouteCore::updateRouteType23D(int netID,
                                       std::vector<TreeNode>& treenodes,
                                       int n1,
                                       int A1,
                                       int A2,
                                       int C1,
                                       int C2,
                                       int E1x,
                                       int E1y,
                                       std::vector<TreeEdge>& treeedges,
                                       int edge_n1A1,
                                       int edge_n1A2,
                                       int edge_C1C2)
{
  int cnt;
  std::vector<GPoint3D> grids_n1A1;
  std::vector<GPoint3D> grids_n1A2;
  std::vector<GPoint3D> grids_C1C2;

  const int A1x = treenodes[A1].x;
  const int A1y = treenodes[A1].y;
  const int A2x = treenodes[A2].x;
  const int A2y = treenodes[A2].y;
  const int C1x = treenodes[C1].x;
  const int C1y = treenodes[C1].y;
  const int C2x = treenodes[C2].x;
  const int C2y = treenodes[C2].y;

  const int edge_n1C1 = edge_n1A1;
  const int edge_n1C2 = edge_n1A2;
  const int edge_A1A2 = edge_C1C2;

  // copy (A1, n1)
  const int cnt_n1A1
      = copyGrids3D(treenodes, A1, n1, treeedges, edge_n1A1, grids_n1A1);

  // copy (n1, A2)
  const int cnt_n1A2
      = copyGrids3D(treenodes, n1, A2, treeedges, edge_n1A2, grids_n1A2);

  // copy all the grids on (C1, C2) to gridsX_C1C2[] and gridsY_C1C2[]
  const int cnt_C1C2
      = copyGrids3D(treenodes, C1, C2, treeedges, edge_C1C2, grids_C1C2);

  // combine grids on original (A1, n1) and (n1, A2) to new (A1, A2)
  // allocate memory for gridsX[] and gridsY[] of edge_A1A2
  if (treeedges[edge_A1A2].route.type == RouteType::MazeRoute) {
    treeedges[edge_A1A2].route.grids.clear();
  }
  int len_A1A2 = cnt_n1A1 + cnt_n1A2 - 1;

  if (len_A1A2 == 1) {
    treeedges[edge_A1A2].route.routelen = len_A1A2 - 1;
    treeedges[edge_A1A2].len = abs(A1x - A2x) + abs(A1y - A2y);
  } else {
    int extraLen = 0;
    if (cnt_n1A1 > 1 && cnt_n1A2 > 1) {
      extraLen = abs(grids_n1A1[cnt_n1A1 - 1].layer - grids_n1A2[0].layer);
      len_A1A2 += extraLen;
    }
    treeedges[edge_A1A2].route.grids.resize(len_A1A2);
    treeedges[edge_A1A2].route.routelen = len_A1A2 - 1;
    treeedges[edge_A1A2].len = abs(A1x - A2x) + abs(A1y - A2y);

    cnt = 0;
    int startIND = 0;

    if (cnt_n1A1 > 1) {
      startIND = 1;
      for (int i = 0; i < cnt_n1A1; i++) {
        treeedges[edge_A1A2].route.grids[cnt] = grids_n1A1[i];
        cnt++;
      }
    }

    if (extraLen > 0) {
      if (grids_n1A1[cnt_n1A1 - 1].layer < grids_n1A2[0].layer) {
        for (int16_t i = grids_n1A1[cnt_n1A1 - 1].layer + 1;
             i <= grids_n1A2[0].layer;
             i++) {
          treeedges[edge_A1A2].route.grids[cnt]
              = {grids_n1A2[0].x, grids_n1A2[0].y, i};
          cnt++;
        }
      } else {
        for (int16_t i = grids_n1A1[cnt_n1A1 - 1].layer - 1;
             i >= grids_n1A2[1].layer;
             i--) {
          treeedges[edge_A1A2].route.grids[cnt]
              = {grids_n1A2[0].x, grids_n1A2[0].y, i};
          cnt++;
        }
      }
    }

    for (int i = startIND; i < cnt_n1A2; i++)  // do not repeat point n1
    {
      treeedges[edge_A1A2].route.grids[cnt] = grids_n1A2[i];
      cnt++;
    }
  }

  if (cnt_C1C2 == 1) {
    debugPrint(
        logger_, utl::GRT, "maze_3d", 1, "Shift to 0 length edge, type2.");
  }

  // find the index of E1 in (C1, C2)
  int E1_pos1 = -1;
  for (int i = 0; i < cnt_C1C2; i++) {
    if (grids_C1C2[i].x == E1x && grids_C1C2[i].y == E1y) {
      E1_pos1 = i;
      break;
    }
  }

  int E1_pos2 = -1;

  for (int i = cnt_C1C2 - 1; i >= 0; i--) {
    if (grids_C1C2[i].x == E1x && grids_C1C2[i].y == E1y) {
      E1_pos2 = i;
      break;
    }
  }

  if (E1_pos2 == -1) {
    logger_->error(GRT, 172, "Invalid index for position ({}, {}).", E1x, E1y);
  }

  // allocate memory for gridsX[] and gridsY[] of edge_n1C1 and edge_n1C2
  if (treeedges[edge_n1C1].route.type == RouteType::MazeRoute
      && treeedges[edge_n1C1].route.routelen > 0) {
    treeedges[edge_n1C1].route.grids.clear();
  }
  const int len_n1C1 = E1_pos1 + 1;

  treeedges[edge_n1C1].route.grids.resize(len_n1C1);
  treeedges[edge_n1C1].route.routelen = len_n1C1 - 1;
  treeedges[edge_n1C1].len = abs(C1x - E1x) + abs(C1y - E1y);

  if (treeedges[edge_n1C2].route.type == RouteType::MazeRoute
      && treeedges[edge_n1C2].route.routelen > 0) {
    treeedges[edge_n1C2].route.grids.clear();
  }
  const int len_n1C2 = cnt_C1C2 - E1_pos2;

  treeedges[edge_n1C2].route.grids.resize(len_n1C2);
  treeedges[edge_n1C2].route.routelen = len_n1C2 - 1;
  treeedges[edge_n1C2].len = abs(C2x - E1x) + abs(C2y - E1y);

  // split original (C1, C2) to (C1, n1) and (n1, C2)
  for (int i = 0; i <= E1_pos1; i++) {
    treeedges[edge_n1C1].route.grids[i] = grids_C1C2[i];
  }

  cnt = 0;
  for (int i = E1_pos2; i < cnt_C1C2; i++) {
    treeedges[edge_n1C2].route.grids[cnt] = grids_C1C2[i];
    cnt++;
  }
}

// Resistance-aware cost calculation
int FastRouteCore::getMazeRouteCost3D(const int net_id,
                                      const int from_layer,
                                      const int to_layer,
                                      const int from_x,
                                      const int from_y,
                                      const int to_x,
                                      const int to_y,
                                      const bool is_via)
{
  FrNet* net = nets_[net_id];

  if (is_via) {
    // Via transition cost
    return clampedViaCost(via_cost_, getViaCost(from_layer, to_layer), BIG_INT);
  }

  // Wire segment cost
  const int length = abs(to_x - from_x) + abs(to_y - from_y);
  const int64_t total = 1
                        + static_cast<int64_t>(
                            getWireCost(from_layer, length * tile_size_, net));
  return static_cast<int>(std::clamp<int64_t>(total, 0, BIG_INT));
}

Maze3DNetEnvelope FastRouteCore::computeMaze3DNetEnvelope(
    const StTree& tree,
    const int expand,
    const int ripupTHlb,
    const int ripupTHub) const
{
  Maze3DNetEnvelope envelope;
  if (x_grid_ <= 0 || y_grid_ <= 0) {
    return envelope;
  }
  int max_expand = 0;
  for (const TreeEdge& edge : tree.edges) {
    if (edge.len > ripupTHlb && edge.len < ripupTHub) {
      envelope.active = true;
      max_expand = std::max(max_expand, std::min(expand, edge.route.routelen));
    }
  }
  if (!envelope.active) {
    return envelope;
  }
  int min_x = x_grid_;
  int max_x = -1;
  int min_y = y_grid_;
  int max_y = -1;
  for (const auto& node : tree.nodes) {
    min_x = std::min<int>(min_x, node.x);
    max_x = std::max<int>(max_x, node.x);
    min_y = std::min<int>(min_y, node.y);
    max_y = std::max<int>(max_y, node.y);
  }
  for (const auto& edge : tree.edges) {
    for (const auto& pt : edge.route.grids) {
      min_x = std::min<int>(min_x, pt.x);
      max_x = std::max<int>(max_x, pt.x);
      min_y = std::min<int>(min_y, pt.y);
      max_y = std::max<int>(max_y, pt.y);
    }
  }
  if (min_x > max_x) {
    envelope.active = false;
    return envelope;
  }
  // Two-pin single-edge nets use exact max_expand; multi-pin nets cap the
  // optimistic pad at max_expand + 4 + 1 so escapes roll back to replay.
  const bool two_pin_single_edge
      = tree.num_terminals == 2 && tree.edges.size() == 1;
  const int64_t max_dim = std::max(x_grid_, y_grid_);
  const int64_t raw_pad
      = two_pin_single_edge
            ? static_cast<int64_t>(max_expand)
            : std::min<int64_t>(expand, static_cast<int64_t>(max_expand) + 4)
                  + 1;
  const int pad = static_cast<int>(std::min<int64_t>(max_dim, raw_pad));
  envelope.x1 = std::max(0, min_x - pad);
  envelope.x2 = std::min(x_grid_ - 1, max_x + pad);
  envelope.y1 = std::max(0, min_y - pad);
  envelope.y2 = std::min(y_grid_ - 1, max_y + pad);
  return envelope;
}

Maze3DDag FastRouteCore::buildMaze3DDag(const std::vector<int>& active,
                                        const int w_start,
                                        const int w_len,
                                        const int expand,
                                        const int ripupTHlb,
                                        const int ripupTHub) const
{
  constexpr int kMaze3DCoarseGrid = 64;
  constexpr int kEstimatedDagEdgesPerNet = 4;

  Maze3DDag dag;
  dag.in_degree = std::vector<std::atomic<int>>(w_len);
  dag.adj_head.assign(w_len + 1, 0);
  dag.envelopes.resize(w_len);
  if (w_len == 0) {
    return dag;
  }

  const int gx = std::clamp(x_grid_, 0, kMaze3DCoarseGrid);
  const int gy = std::clamp(y_grid_, 0, kMaze3DCoarseGrid);
  std::vector<int> last_owner(static_cast<size_t>(gx) * gy, -1);
  std::vector<int> seen_stamp(w_len, -1);
  std::vector<int> out_count(w_len, 0);
  std::vector<std::pair<int, int>> raw_edges;
  raw_edges.reserve(static_cast<size_t>(w_len) * kEstimatedDagEdgesPerNet);

  for (int i = 0; i < w_len; i++) {
    const Maze3DNetEnvelope env = computeMaze3DNetEnvelope(
        sttrees_[active[w_start + i]], expand, ripupTHlb, ripupTHub);
    dag.envelopes[i] = env;
    int in_degree = 0;
    if (env.active) {
      const int cx1
          = static_cast<int>(static_cast<int64_t>(env.x1) * gx / x_grid_);
      const int cx2
          = static_cast<int>(static_cast<int64_t>(env.x2) * gx / x_grid_);
      const int cy1
          = static_cast<int>(static_cast<int64_t>(env.y1) * gy / y_grid_);
      const int cy2
          = static_cast<int>(static_cast<int64_t>(env.y2) * gy / y_grid_);
      for (int cy = cy1; cy <= cy2; cy++) {
        const int row_base = cy * gx;
        for (int cx = cx1; cx <= cx2; cx++) {
          const int parent = last_owner[row_base + cx];
          if (parent >= 0 && seen_stamp[parent] != i) {
            seen_stamp[parent] = i;
            raw_edges.emplace_back(parent, i);
            in_degree++;
            out_count[parent]++;
          }
          last_owner[row_base + cx] = i;
        }
      }
    }
    dag.in_degree[i].store(in_degree, std::memory_order_relaxed);
    if (in_degree == 0) {
      dag.ready.push(i);
    }
  }
  for (int i = 0; i < w_len; i++) {
    dag.adj_head[i + 1] = dag.adj_head[i] + out_count[i];
  }
  std::vector<int> adj_cursor(dag.adj_head.begin(),
                              dag.adj_head.begin() + w_len);
  dag.adj_targets.resize(raw_edges.size());
  for (const auto& [parent, child] : raw_edges) {
    dag.adj_targets[adj_cursor[parent]++] = child;
  }
  return dag;
}

Maze3DViaCosts FastRouteCore::computeMaze3DViaCosts()
{
  Maze3DViaCosts costs;
  costs.down_default.assign(num_layers_, via_cost_);
  costs.up_default.assign(num_layers_, via_cost_);
  if (num_layers_ > 0) {
    costs.down_default.front() = 0;
    costs.up_default.back() = 0;
  }
  costs.down_res_aware = costs.down_default;
  costs.up_res_aware = costs.up_default;
  if (enable_resistance_aware_ && !db_layers_.empty()) {
    const bool saved_res_aware = resistance_aware_;
    resistance_aware_ = true;
    for (int l = 0; l < num_layers_; l++) {
      if (l > 0) {
        costs.down_res_aware[l]
            = clampedViaCost(via_cost_, getViaCost(l, l - 1), BIG_INT);
      }
      if (l < num_layers_ - 1) {
        costs.up_res_aware[l]
            = clampedViaCost(via_cost_, getViaCost(l, l + 1), BIG_INT);
      }
    }
    resistance_aware_ = saved_res_aware;
    if (num_layers_ > 0) {
      costs.default_wire_res = getTechLayer(0, false)->getResistance();
    }
  }
  return costs;
}

namespace {

struct NetUpdateSpan
{
  int worker_id = 0;
  size_t offset = 0;
  size_t count = 0;
};

struct Maze3DSchedulerState
{
  std::mutex mutex;
  std::condition_variable cv;
  int done_nets = 0;
  int waiters = 0;
  std::atomic<bool> escaped{false};
  std::atomic<int> first_escaped{std::numeric_limits<int>::max()};
};

void resetScratchGuards(Maze3DScratch& scratch)
{
  scratch.check_guard_env = false;
  scratch.envelope_escaped = false;
  scratch.pending_updates = nullptr;
}

void trimOversizedScratch(Maze3DScratch& scratch, const size_t max_cells)
{
  if (scratch.nodes.capacity() <= max_cells) {
    return;
  }
  Maze3DScratch fresh;
  fresh.num_layers = scratch.num_layers;
  fresh.wire_step_cost = std::move(scratch.wire_step_cost);
  fresh.pending_updates = scratch.pending_updates;
  fresh.check_guard_env = scratch.check_guard_env;
  fresh.envelope_escaped = scratch.envelope_escaped;
  scratch = std::move(fresh);
}

void signalEscape(Maze3DSchedulerState& sched)
{
  sched.escaped.store(true, std::memory_order_release);
  std::scoped_lock lock(sched.mutex);
  sched.cv.notify_all();
}

template <typename RouteFn>
void runMaze3DWorker(const int worker_id,
                     const int num_active,
                     Maze3DDag& dag,
                     Maze3DSchedulerState& sched,
                     Maze3DScratch& scratch,
                     std::vector<PendingGraphUpdate>& my_buf,
                     std::vector<NetUpdateSpan>& update_spans,
                     std::vector<uint8_t>& net_completed,
                     std::vector<uint8_t>& net_recovered,
                     const RouteFn& route_net)
{
  scratch.pending_updates = &my_buf;
  scratch.check_guard_env = true;
  int done_idx = -1;
  std::vector<int> local_ready;
  try {
    while (true) {
      local_ready.clear();
      if (done_idx >= 0 && !sched.escaped.load(std::memory_order_acquire)) {
        for (int e = dag.adj_head[done_idx]; e < dag.adj_head[done_idx + 1];
             e++) {
          const int child = dag.adj_targets[e];
          if (dag.in_degree[child].fetch_sub(1, std::memory_order_acq_rel)
              == 1) {
            local_ready.push_back(child);
          }
        }
      }
      int next_idx = -1;
      {
        std::unique_lock<std::mutex> lock(sched.mutex);
        if (done_idx >= 0) {
          sched.done_nets++;
          const bool escaped = sched.escaped.load(std::memory_order_relaxed);
          if (!escaped) {
            for (const int child : local_ready) {
              dag.ready.push(child);
            }
          }
          if (sched.waiters > 0 && (sched.done_nets == num_active || escaped)) {
            sched.cv.notify_all();
          } else if (sched.waiters > 0 && !local_ready.empty()) {
            const int wake = std::min<int>(sched.waiters, local_ready.size());
            for (int w = 0; w < wake; w++) {
              sched.cv.notify_one();
            }
          }
        }
        while (dag.ready.empty() && sched.done_nets < num_active
               && !sched.escaped.load(std::memory_order_relaxed)) {
          sched.waiters++;
          sched.cv.wait(lock);
          sched.waiters--;
        }
        if (sched.done_nets == num_active
            || sched.escaped.load(std::memory_order_relaxed)) {
          sched.cv.notify_all();
          break;
        }
        next_idx = dag.ready.top();
        dag.ready.pop();
      }
      done_idx = next_idx;
      const size_t offset = my_buf.size();
      scratch.envelope_escaped = false;
      const bool recovered = route_net(done_idx, scratch);
      update_spans[done_idx] = NetUpdateSpan{
          .worker_id = worker_id,
          .offset = offset,
          .count = my_buf.size() - offset,
      };
      if (scratch.envelope_escaped) {
        int prev = sched.first_escaped.load(std::memory_order_relaxed);
        while (done_idx < prev
               && !sched.first_escaped.compare_exchange_weak(
                   prev, done_idx, std::memory_order_relaxed)) {
        }
        signalEscape(sched);
        break;
      }
      if (recovered) {
        net_recovered[done_idx] = 1;
      }
      net_completed[done_idx] = 1;
    }
  } catch (...) {
    signalEscape(sched);
    resetScratchGuards(scratch);
    throw;
  }
  resetScratchGuards(scratch);
}

template <typename RunWorkerFn>
std::exception_ptr dispatchMaze3DWorkers(
    const int workers,
    utl::ThreadPool& pool,
    std::vector<utl::ThreadPoolFuture<void>>& futures,
    Maze3DSchedulerState& sched,
    const RunWorkerFn& run_worker)
{
  futures.clear();
  std::exception_ptr first_exception;
  try {
    for (int t = 0; t < workers - 1; t++) {
      futures.push_back(pool.submit([&, t] { run_worker(t); }));
    }
    run_worker(workers - 1);
  } catch (...) {
    signalEscape(sched);
    first_exception = std::current_exception();
  }
  for (utl::ThreadPoolFuture<void>& future : futures) {
    try {
      future.get();
    } catch (...) {
      if (first_exception == nullptr) {
        first_exception = std::current_exception();
      }
    }
  }
  return first_exception;
}

}  // namespace

struct FastRouteCore::Maze3DParallelContext
{
  Maze3DParallelContext(const int expand_in,
                        const int ripup_th_lb,
                        const int ripup_th_ub,
                        const int max_reroute_iter_in,
                        const Maze3DViaCosts& via_costs_in,
                        std::vector<Maze3DScratch>& scratches_in,
                        const int window_size_in)
      : expand(expand_in),
        ripupTHlb(ripup_th_lb),
        ripupTHub(ripup_th_ub),
        max_reroute_iter(max_reroute_iter_in),
        window_size(window_size_in),
        cur_window_limit(window_size_in),
        via_costs(via_costs_in),
        scratches(scratches_in),
        thread_pending(scratches_in.size()),
        pool(scratches_in.size() - 1)
  {
    futures.reserve(scratches_in.size() - 1);
  }

  int expand;
  int ripupTHlb;
  int ripupTHub;
  int max_reroute_iter;
  int window_size;
  int w_start = 0;
  int cur_window_limit;
  bool force_serial_single = false;
  bool serial_after_window = false;
  const Maze3DViaCosts& via_costs;
  std::vector<Maze3DScratch>& scratches;
  std::vector<std::vector<PendingGraphUpdate>> thread_pending;
  std::vector<NetUpdateSpan> update_spans;
  utl::ThreadPool pool;
  std::vector<utl::ThreadPoolFuture<void>> futures;
};

void FastRouteCore::initMaze3DScratch(Maze3DScratch& scratch) const
{
  scratch.num_layers = num_layers_;
  scratch.wire_step_cost.resize(num_layers_);
}

bool FastRouteCore::shouldSkipMaze3DNet(const FrNet* net) const
{
  if (!enable_resistance_aware_) {
    return false;
  }
  // Skip unconstrained non-clock nets (also excluded from res-aware in
  // updateSlacks) and, in initial GRT, nets with non-negative slack.
  const bool is_unconstrained_net
      = net->getSlack() == sta::INF && !net->isClock();
  return is_unconstrained_net || (!is_incremental_grt_ && net->getSlack() >= 0);
}

void FastRouteCore::rollbackMaze3DWindow(
    const std::vector<int>& active,
    const int w_start,
    const int w_len,
    const Maze3DParallelContext& ctx,
    std::vector<StTree>& saved_trees,
    const std::vector<uint8_t>& net_started)
{
  for (const auto& buf : ctx.thread_pending) {
    rollbackMaze3DUpdates(buf);
  }
  for (int i = 0; i < w_len; i++) {
    if (net_started[i] != 0) {
      sttrees_[active[w_start + i]] = std::move(saved_trees[i]);
    }
  }
}

void FastRouteCore::rollbackMaze3DFrom(const std::vector<int>& active,
                                       const int w_start,
                                       const int from_idx,
                                       const int w_len,
                                       const Maze3DParallelContext& ctx,
                                       std::vector<StTree>& saved_trees,
                                       const std::vector<uint8_t>& net_started)
{
  for (int i = w_len - 1; i >= from_idx; i--) {
    if (net_started[i] != 0) {
      const NetUpdateSpan& span = ctx.update_spans[i];
      if (span.count > 0) {
        rollbackMaze3DUpdates(std::span<const PendingGraphUpdate>(
                                  ctx.thread_pending[span.worker_id])
                                  .subspan(span.offset, span.count));
      }
      sttrees_[active[w_start + i]] = std::move(saved_trees[i]);
    }
  }
}

int FastRouteCore::commitMaze3DPrefix(const int count,
                                      const Maze3DParallelContext& ctx,
                                      const std::vector<uint8_t>& net_recovered)
{
  int recovered = 0;
  for (int i = 0; i < count; i++) {
    const NetUpdateSpan& span = ctx.update_spans[i];
    if (span.count > 0) {
      applyPendingGraphUpdates(std::span<const PendingGraphUpdate>(
                                   ctx.thread_pending[span.worker_id])
                                   .subspan(span.offset, span.count));
    }
    if (net_recovered[i] != 0) {
      recovered++;
    }
  }
  return recovered;
}

int FastRouteCore::runMaze3DWindow(const std::vector<int>& active,
                                   Maze3DParallelContext& ctx)
{
  const int w_start = ctx.w_start;
  const int w_len = std::min(ctx.cur_window_limit,
                             static_cast<int>(active.size()) - w_start);
  const int workers = static_cast<int>(ctx.scratches.size());
  Maze3DDag dag = buildMaze3DDag(
      active, w_start, w_len, ctx.expand, ctx.ripupTHlb, ctx.ripupTHub);

  for (auto& buf : ctx.thread_pending) {
    buf.clear();
  }
  ctx.update_spans.assign(w_len, NetUpdateSpan{});
  std::vector<StTree> saved_trees(w_len);
  std::vector<uint8_t> net_started(w_len, 0);
  std::vector<uint8_t> net_completed(w_len, 0);
  std::vector<uint8_t> net_recovered(w_len, 0);
  Maze3DSchedulerState sched;

  auto route_net = [&](const int local_idx, Maze3DScratch& scratch) {
    const Maze3DNetEnvelope& env = dag.envelopes[local_idx];
    if (!env.active) {
      return false;
    }
    const int net_id = active[w_start + local_idx];
    saved_trees[local_idx] = sttrees_[net_id];
    net_started[local_idx] = 1;
    scratch.guard_x1 = env.x1;
    scratch.guard_x2 = env.x2;
    scratch.guard_y1 = env.y1;
    scratch.guard_y2 = env.y2;
    const bool recovered = mazeRouteNet3D(net_id,
                                          ctx.expand,
                                          ctx.ripupTHlb,
                                          ctx.ripupTHub,
                                          ctx.max_reroute_iter,
                                          ctx.via_costs,
                                          scratch);
    trimOversizedScratch(scratch, kMaxRetainedScratchCells);
    return recovered;
  };

  const std::exception_ptr first_exception = dispatchMaze3DWorkers(
      workers, ctx.pool, ctx.futures, sched, [&](const int t) {
        runMaze3DWorker(t,
                        w_len,
                        dag,
                        sched,
                        ctx.scratches[t],
                        ctx.thread_pending[t],
                        ctx.update_spans,
                        net_completed,
                        net_recovered,
                        route_net);
      });
  if (first_exception != nullptr) {
    rollbackMaze3DWindow(active, w_start, w_len, ctx, saved_trees, net_started);
    std::rethrow_exception(first_exception);
  }

  if (sched.escaped.load(std::memory_order_relaxed)) {
    last_maze3d_rollbacks_++;
    const int esc
        = std::min(w_len, sched.first_escaped.load(std::memory_order_relaxed));
    int keep_prefix = 0;
    while (keep_prefix < esc && net_completed[keep_prefix] != 0) {
      keep_prefix++;
    }
    rollbackMaze3DFrom(
        active, w_start, keep_prefix, w_len, ctx, saved_trees, net_started);
    const int recovered = commitMaze3DPrefix(keep_prefix, ctx, net_recovered);
    ctx.w_start += keep_prefix;
    if (keep_prefix < esc) {
      ctx.cur_window_limit = esc - keep_prefix;
      ctx.serial_after_window = true;
    } else {
      ctx.force_serial_single = true;
      ctx.serial_after_window = false;
      ctx.cur_window_limit = ctx.window_size;
    }
    return recovered;
  }

  const int recovered = commitMaze3DPrefix(w_len, ctx, net_recovered);
  ctx.w_start += w_len;
  ctx.cur_window_limit = ctx.window_size;
  if (ctx.serial_after_window) {
    ctx.serial_after_window = false;
    ctx.force_serial_single = true;
  }
  return recovered;
}

int FastRouteCore::runMaze3DParallel(const std::vector<int>& active,
                                     const int expand,
                                     const int ripupTHlb,
                                     const int ripupTHub,
                                     const int max_reroute_iter,
                                     const Maze3DViaCosts& via_costs,
                                     std::vector<Maze3DScratch>& scratches,
                                     const int window_size)
{
  const int num_active = static_cast<int>(active.size());
  const int step = std::max(1, window_size);
  Maze3DParallelContext ctx(expand,
                            ripupTHlb,
                            ripupTHub,
                            max_reroute_iter,
                            via_costs,
                            scratches,
                            step);
  int total_recovered = 0;
  last_maze3d_rollbacks_ = 0;

  while (ctx.w_start < num_active) {
    if (ctx.force_serial_single) {
      ctx.force_serial_single = false;
      ctx.serial_after_window = false;
      ctx.cur_window_limit = step;
      resetScratchGuards(ctx.scratches[0]);
      if (mazeRouteNet3D(active[ctx.w_start],
                         expand,
                         ripupTHlb,
                         ripupTHub,
                         max_reroute_iter,
                         via_costs,
                         ctx.scratches[0])) {
        total_recovered++;
      }
      trimOversizedScratch(ctx.scratches[0], kMaxRetainedScratchCells);
      ctx.w_start++;
      continue;
    }
    total_recovered += runMaze3DWindow(active, ctx);
  }

  return total_recovered;
}

bool FastRouteCore::tryMazeRoute3DParallel(const int endIND,
                                           const int expand,
                                           const int ripupTHlb,
                                           const int ripupTHub,
                                           const int max_reroute_iter,
                                           const Maze3DViaCosts& via_costs,
                                           int& recovered_nets)
{
  if (debug_->isOn() || debug_->net != nullptr
      || maze_3d_scratch_.pending_updates != nullptr || num_threads_ <= 1
      || endIND < kMinParallelMaze3DNets) {
    return false;
  }
  std::vector<int> active;
  active.reserve(endIND);
  for (int orderIndex = 0; orderIndex < endIND; orderIndex++) {
    const int netID = tree_order_pv_[orderIndex].treeIndex;
    if (!shouldSkipMaze3DNet(nets_[netID])) {
      active.push_back(netID);
    }
  }
  if (static_cast<int>(active.size()) < kMinParallelMaze3DNets) {
    return false;
  }
  invalidateOverflow3D();
  const int workers
      = std::min<int>(num_threads_, static_cast<int>(active.size()));
  std::vector<Maze3DScratch> scratches(workers);
  for (Maze3DScratch& scratch : scratches) {
    initMaze3DScratch(scratch);
  }
  recovered_nets = runMaze3DParallel(active,
                                     expand,
                                     ripupTHlb,
                                     ripupTHub,
                                     max_reroute_iter,
                                     via_costs,
                                     scratches);
  return true;
}

void FastRouteCore::mazeRouteMSMDOrder3D(int expand,
                                         int ripupTHlb,
                                         int ripupTHub)
{
  last_maze3d_rollbacks_ = 0;
  const int kLowDetourPenalty = 5;
  const int kHighDetourPenalty = 15;

  if (enable_resistance_aware_) {
    updateSlacks();
    // Final maze route 3D call will increase nets percentage
    if (!is_fixed_nets_percentage_) {
      res_aware_nets_percentage_ = kFinalResAwareNetsPercentage;
    }
    netpinOrderInc();
    // More flexible during repair stages
    setDetourPenalty(is_incremental_grt_ ? kLowDetourPenalty
                                         : kHighDetourPenalty);
  }

  // Don't need to reroute every net during first GRT run, let it for the
  // incremental optimizations
  const int endIND = enable_resistance_aware_ ? tree_order_pv_.size()
                                              : tree_order_pv_.size() * 0.9;
  if (endIND <= 0) {
    return;
  }
  const int max_reroute_iter
      = (is_incremental_grt_ && enable_resistance_aware_) ? 5 : 0;
  int recovered_nets = 0;

  const Maze3DViaCosts via_costs = computeMaze3DViaCosts();
  // Nothing in the loop reads resistance_aware_, so set its post-loop value
  // from the final net entry upfront rather than mutate it inside the loop.
  resistance_aware_
      = enable_resistance_aware_
        && nets_[tree_order_pv_[endIND - 1].treeIndex]->isResAware();

  if (!tryMazeRoute3DParallel(endIND,
                              expand,
                              ripupTHlb,
                              ripupTHub,
                              max_reroute_iter,
                              via_costs,
                              recovered_nets)) {
    Maze3DScratch& scratch = maze_3d_scratch_;
    initMaze3DScratch(scratch);

    for (int orderIndex = 0; orderIndex < endIND; orderIndex++) {
      const int netID = tree_order_pv_[orderIndex].treeIndex;
      FrNet* net = nets_[netID];

      // Debug mode Tree 3D during maze
      if (debug_->isOn() && debug_->tree3D && net->getDbNet() == debug_->net) {
        logger_->report("Tree 3D during maze route 3D");
        StTreeVisualization(sttrees_[netID], net, true);
      }

      if (shouldSkipMaze3DNet(net)) {
        continue;
      }

      if (mazeRouteNet3D(netID,
                         expand,
                         ripupTHlb,
                         ripupTHub,
                         max_reroute_iter,
                         via_costs,
                         scratch)) {
        recovered_nets++;
      }
    }  // nets loop
  }

  if (recovered_nets > 0) {
    logger_->warn(GRT,
                  183,
                  "Kept original routes for edges of {} nets because the 3D "
                  "maze router found no legal path.",
                  recovered_nets);
  }
}

bool FastRouteCore::mazeRouteNet3D(const int netID,
                                   const int expand,
                                   const int ripupTHlb,
                                   const int ripupTHub,
                                   const int max_reroute_iter,
                                   const Maze3DViaCosts& via_costs,
                                   Maze3DScratch& scratch)
{
  const Edge3D* h_edges_base = h_edges_3D_.data();
  const Edge3D* v_edges_base = v_edges_3D_.data();
  const int x_grid = x_grid_;
  const int layer_stride = grid_hv_;
  std::vector<int>& wire_step_cost = scratch.wire_step_cost;

  FrNet* net = nets_[netID];
  int8_t edge_cost = 0;

  // Enable resistance aware routing only if the net needs it
  const bool net_res_aware = enable_resistance_aware_ && net->isResAware();

  const std::vector<int>& down_via_cost
      = net_res_aware ? via_costs.down_res_aware : via_costs.down_default;
  const std::vector<int>& up_via_cost
      = net_res_aware ? via_costs.up_res_aware : via_costs.up_default;
  for (int l = 0; l < num_layers_; l++) {
    int wcost = 0;
    if (net_res_aware && via_costs.default_wire_res > 0.0) {
      const double cost = std::ceil(getWireResistance(l, tile_size_, net)
                                    / via_costs.default_wire_res);
      wcost = static_cast<int>(std::min<double>(cost, BIG_INT));
    }
    wire_step_cost[l] = static_cast<int>(
        std::min<int64_t>(1 + static_cast<int64_t>(wcost), BIG_INT));
  }

  int enlarge = expand;
  const int num_terminals = sttrees_[netID].num_terminals;
  auto& treeedges = sttrees_[netID].edges;
  auto& treenodes = sttrees_[netID].nodes;
  const int origEng = enlarge;
  scratch.envelope_escaped = false;
  const int min_layer = net->getMinLayer();
  const int max_layer = net->getMaxLayer();

  Maze3DHeuristic& heuristic = scratch.heuristic;
  heuristic.setBigInt(BIG_INT);
  heuristic.initForNet(min_layer,
                       max_layer,
                       layer_directions_,
                       wire_step_cost,
                       up_via_cost,
                       down_via_cost);

  // First pass processes all edges; subsequent passes retry only the edges
  // whose content was overwritten by a node shift (updateRouteType1/2).
  std::vector<int> edges_to_process(sttrees_[netID].num_edges());
  std::iota(edges_to_process.begin(), edges_to_process.end(), 0);
  int reroute_iter = 0;
  bool recovered_edge = false;

  if (net->getDbNet() == debug_->net) {
    logger_->report("Edges: {}", edges_to_process.size());
  }

  while (!edges_to_process.empty()) {
    std::vector<int> next_retry;

    for (int edgeID : edges_to_process) {
      TreeEdge* treeedge = &treeedges[edgeID];

      if (treeedge->len >= ripupTHub || treeedge->len <= ripupTHlb) {
        continue;
      }

      int n1 = treeedge->n1;
      int n2 = treeedge->n2;
      const int n1x = treenodes[n1].x;
      const int n1y = treenodes[n1].y;
      const int n2x = treenodes[n2].x;
      const int n2y = treenodes[n2].y;

      const auto [ymin, ymax] = std::minmax(n1y, n2y);
      const auto [xmin, xmax] = std::minmax(n1x, n2x);

      int original_len = treeedge->len;

      // Debug mode edges 3D
      if (debug_->isOn() && debug_->edges3D && net->getDbNet() == debug_->net) {
        logger_->report(
            "Edge {} 3D during maze route 3D ({},{}) -> ({},{}) - M{}",
            edgeID,
            n1x * tile_size_,
            n1y * tile_size_,
            n2x * tile_size_,
            n2y * tile_size_,
            treeedge->route.grids.back().layer);
        StTreeVisualization(sttrees_[netID], net, true);
      }

      // ripup the routing for the edge
      if (!newRipup3DType3(netID, edgeID, scratch.pending_updates)) {
        continue;
      }

      enlarge = std::min(origEng, treeedge->route.routelen);

      const int regionX1 = std::max(0, xmin - enlarge);
      const int regionX2 = std::min(x_grid - 1, xmax + enlarge);
      const int regionY1 = std::max(0, ymin - enlarge);
      const int regionY2 = std::min(y_grid_ - 1, ymax + enlarge);
      if (scratch.check_guard_env
          && (regionX1 < scratch.guard_x1 || regionX2 > scratch.guard_x2
              || regionY1 < scratch.guard_y1 || regionY2 > scratch.guard_y2)) {
        scratch.envelope_escaped = true;
        return false;
      }

      bool n1Shift = false;
      bool n2Shift = false;
      int n1a = treeedge->n1a;
      int n2a = treeedge->n2a;

      // Reinitialize local-region scratch buffers for this edge.
      scratch.resetRegion(regionX1, regionX2, regionY1, regionY2);
      const int reg_w = scratch.region_width;
      const int reg_hv = scratch.region_area;
      Maze3DNode* const nodes = scratch.nodes.data();
      const uint16_t cur_stamp = scratch.cur_stamp;
      MinHeap3D& src_heap = scratch.src_heap;

      // setup src_heap, dest_heap and initialize d1 for all the
      // grids on the two subtrees
      setupHeap3D(netID, edgeID, scratch);

      // while loop to find shortest path
      int ind1 = src_heap.topIdx();

      for (const int i : scratch.dest_heap) {
        nodes[i].is_dest = 1;
      }
      heuristic.initForEdge(
          scratch.dest_heap, regionX1, regionY1, reg_w, reg_hv);

      // Track searches that cannot reach the destination subtree.
      bool heap_underflow = false;

      while (!nodes[ind1].is_dest)  // stop until the grid position been
                                    // popped out from both src_heap and
                                    // dest_heap
      {
        const Maze3DNode cur = nodes[ind1];
        src_heap.removeMin(nodes);

        // relax all the adjacent grids within the enlarged region for
        // source subtree
        const int curL = ind1 / reg_hv;
        const int remd = ind1 % reg_hv;
        const int curX = regionX1 + remd % reg_w;
        const int curY = regionY1 + remd / reg_w;
        const int g_idx = curL * layer_stride + curY * x_grid + curX;

        const int cur_d1 = cur.d1;
        const int cur_path_len = cur.path_len;
        const Direction cur_dir = cur.dir;

        // If the net has more than 1 cost, use its cost as extra cost when
        // trying to find a new route
        edge_cost = net->getLayerEdgeCost(curL);

        if (min_layer <= curL && curL <= max_layer) {
          const int new_len = cur_path_len + 1;
          const int penalty
              = (new_len > original_len && net_res_aware) ? detour_penalty_ : 0;
          const int64_t tmp
              = static_cast<int64_t>(cur_d1) + wire_step_cost[curL] + penalty;

          const bool horizontal
              = layer_directions_[curL] == odb::dbTechLayerDir::HORIZONTAL;
          const int coord = horizontal ? curX : curY;
          const int min_coord = horizontal ? regionX1 : regionY1;
          const int max_coord = horizontal ? regionX2 : regionY2;
          const int idx_step = horizontal ? 1 : reg_w;
          const int edge_step = horizontal ? 1 : x_grid;
          const Edge3D* const edges_base
              = horizontal ? h_edges_base : v_edges_base;
          const Direction neg_dir
              = horizontal ? Direction::West : Direction::North;
          const Direction pos_dir
              = horizontal ? Direction::East : Direction::South;

          if (coord > min_coord && cur_dir != pos_dir
              && edges_base[g_idx - edge_step].usage + edge_cost
                     <= edges_base[g_idx - edge_step].cap) {
            relaxNeighbor3D(ind1 - idx_step,
                            curL,
                            horizontal ? curX - 1 : curX,
                            horizontal ? curY : curY - 1,
                            tmp,
                            new_len,
                            neg_dir,
                            BIG_INT,
                            cur_stamp,
                            nodes,
                            src_heap,
                            heuristic);
          }
          if (coord < max_coord && cur_dir != neg_dir
              && edges_base[g_idx].usage + edge_cost <= edges_base[g_idx].cap) {
            relaxNeighbor3D(ind1 + idx_step,
                            curL,
                            horizontal ? curX + 1 : curX,
                            horizontal ? curY : curY + 1,
                            tmp,
                            new_len,
                            pos_dir,
                            BIG_INT,
                            cur_stamp,
                            nodes,
                            src_heap,
                            heuristic);
          }
        }

        if (curL > 0 && cur_dir != Direction::Up) {
          const int64_t tmp
              = static_cast<int64_t>(cur_d1) + down_via_cost[curL];
          relaxNeighbor3D(ind1 - reg_hv,
                          curL - 1,
                          curX,
                          curY,
                          tmp,
                          cur_path_len,
                          Direction::Down,
                          BIG_INT,
                          cur_stamp,
                          nodes,
                          src_heap,
                          heuristic);
        }

        if (curL < num_layers_ - 1 && cur_dir != Direction::Down) {
          const int64_t tmp = static_cast<int64_t>(cur_d1) + up_via_cost[curL];
          relaxNeighbor3D(ind1 + reg_hv,
                          curL + 1,
                          curX,
                          curY,
                          tmp,
                          cur_path_len,
                          Direction::Up,
                          BIG_INT,
                          cur_stamp,
                          nodes,
                          src_heap,
                          heuristic);
        }

        if (src_heap.empty()) {
          // Recover the original route below instead of aborting.
          heap_underflow = true;
          break;
        }
        // update ind1 for next loop
        ind1 = src_heap.topIdx();
      }  // while loop

      for (const int i : scratch.dest_heap) {
        nodes[i].is_dest = 0;
      }

      if (heap_underflow) {
        debugPrint(logger_,
                   GRT,
                   "maze_3d",
                   1,
                   "Net {}: no 3D maze path found for edge {}; "
                   "recovering original route.",
                   nets_[netID]->getName(),
                   edgeID);
        recoverEdge(netID, edgeID, scratch.pending_updates);
        recovered_edge = true;
        continue;
      }
      // get the new route for the edge and store it in gridsX[] and
      // gridsY[] temporarily

      const int16_t crossL = ind1 / reg_hv;
      const int remd_cross = ind1 % reg_hv;
      const int16_t crossX = regionX1 + remd_cross % reg_w;
      const int16_t crossY = regionY1 + remd_cross / reg_w;

      int cnt = 0;
      int16_t curX = crossX;
      int16_t curY = crossY;
      int16_t curL = crossL;

      if (nodes[ind1].d1 == 0) {
        recoverEdge(netID, edgeID, scratch.pending_updates);
        continue;
      }

      std::vector<GPoint3D> tmp_grids;

      constexpr std::array<int8_t, 7> kStepX{0, -1, 0, 1, 0, 0, 0};
      constexpr std::array<int8_t, 7> kStepY{1, 0, -1, 0, 0, 0, 0};
      constexpr std::array<int8_t, 7> kStepL{0, 0, 0, 0, 0, -1, 1};
      static_assert(static_cast<int>(Direction::North) == 0
                    && static_cast<int>(Direction::East) == 1
                    && static_cast<int>(Direction::South) == 2
                    && static_cast<int>(Direction::West) == 3
                    && static_cast<int>(Direction::Origin) == 4
                    && static_cast<int>(Direction::Up) == 5
                    && static_cast<int>(Direction::Down) == 6);

      int trace_idx = ind1;
      while (nodes[trace_idx].d1 != 0) {
        const int d = static_cast<int>(nodes[trace_idx].dir);
        curX += kStepX[d];
        curY += kStepY[d];
        curL += kStepL[d];
        trace_idx += kStepL[d] * reg_hv + kStepY[d] * reg_w + kStepX[d];
        tmp_grids.push_back(GPoint3D{.x = curX, .y = curY, .layer = curL});
        cnt++;
      }

      std::vector<GPoint3D> grids(tmp_grids.rbegin(), tmp_grids.rend());

      // add the connection point (crossX, crossY)
      grids.push_back(GPoint3D{.x = crossX, .y = crossY, .layer = crossL});
      cnt++;

      const int cnt_n1n2 = cnt;

      const int E1x = grids[0].x;
      const int E1y = grids[0].y;
      const int E2x = grids.back().x;
      const int E2y = grids.back().y;

      int headRoom = 0;
      int origL = grids[0].layer;

      while (headRoom < grids.size() && grids[headRoom].x == E1x
             && grids[headRoom].y == E1y) {
        headRoom++;
      }
      if (headRoom > 0) {
        headRoom--;
      }

      int lastL = grids[headRoom].layer;

      // change the tree structure according to the new routing for the tree
      // edge find E1 and E2, and the endpoints of the edges they are on

      const int edge_n1n2 = edgeID;
      // (1) consider subtree1
      if (n1 < num_terminals && (E1x != n1x || E1y != n1y)) {
        // split neighbor edge and return id new node
        n1 = splitEdge(treeedges, treenodes, n2, n1, edgeID);
        // calculate TreeNode variables for new node
        setTreeNodesVariables(netID, scratch.coord_dedup_map);
      }
      if (n1 >= num_terminals && (E1x != n1x || E1y != n1y))
      // n1 is not a pin and E1!=n1, then make change to subtree1,
      // otherwise, no change to subtree1
      {
        n1Shift = true;
        const int corE1
            = scratch.corr_edge[scratch.localIndex(origL, E1y, E1x)];

        const int endpt1 = treeedges[corE1].n1;
        const int endpt2 = treeedges[corE1].n2;

        // find A1, A2 and edge_n1A1, edge_n1A2
        int edge_n1A1, edge_n1A2;
        int A1, A2;
        if (treenodes[n1].nbr[0] == n2) {
          A1 = treenodes[n1].nbr[1];
          A2 = treenodes[n1].nbr[2];
          edge_n1A1 = treenodes[n1].edge[1];
          edge_n1A2 = treenodes[n1].edge[2];
        } else if (treenodes[n1].nbr[1] == n2) {
          A1 = treenodes[n1].nbr[0];
          A2 = treenodes[n1].nbr[2];
          edge_n1A1 = treenodes[n1].edge[0];
          edge_n1A2 = treenodes[n1].edge[2];
        } else {
          A1 = treenodes[n1].nbr[0];
          A2 = treenodes[n1].nbr[1];
          edge_n1A1 = treenodes[n1].edge[0];
          edge_n1A2 = treenodes[n1].edge[1];
        }

        if (endpt1 == n1 || endpt2 == n1)  // E1 is on (n1, A1) or (n1, A2)
        {
          // if E1 is on (n1, A2), switch A1 and A2 so that E1 is always on
          // (n1, A1)
          if (endpt1 == A2 || endpt2 == A2) {
            std::swap(A1, A2);
            std::swap(edge_n1A1, edge_n1A2);
          }

          // update route for edge (n1, A1), (n1, A2)
          updateRouteType13D(netID,
                             treenodes,
                             n1,
                             A1,
                             A2,
                             E1x,
                             E1y,
                             treeedges,
                             edge_n1A1,
                             edge_n1A2);

          // Both edges had their grids overwritten; schedule for retry.
          next_retry.push_back(edge_n1A1);
          next_retry.push_back(edge_n1A2);

          // update position for n1

          // treenodes[n1].l = E1l;
          treenodes[n1].assigned = true;
        }  // if E1 is on (n1, A1) or (n1, A2)
        else  // E1 is not on (n1, A1) or (n1, A2), but on (C1, C2)
        {
          const int C1 = endpt1;
          const int C2 = endpt2;
          const int edge_C1C2
              = scratch.corr_edge[scratch.localIndex(origL, E1y, E1x)];

          // update route for edge (n1, C1), (n1, C2) and (A1, A2)
          updateRouteType23D(netID,
                             treenodes,
                             n1,
                             A1,
                             A2,
                             C1,
                             C2,
                             E1x,
                             E1y,
                             treeedges,
                             edge_n1A1,
                             edge_n1A2,
                             edge_C1C2);
          // All three edges had their grids overwritten; schedule for retry.
          next_retry.push_back(edge_n1A1);
          next_retry.push_back(edge_n1A2);
          next_retry.push_back(edge_C1C2);
          // update position for n1
          treenodes[n1].x = E1x;
          treenodes[n1].y = E1y;
          treenodes[n1].assigned = true;
          // update 3 edges (n1, A1)->(C1, n1), (n1, A2)->(n1, C2), (C1,
          // C2)->(A1, A2)
          const int edge_n1C1 = edge_n1A1;
          treeedges[edge_n1C1].n1 = C1;
          treeedges[edge_n1C1].n2 = n1;
          const int edge_n1C2 = edge_n1A2;
          treeedges[edge_n1C2].n1 = n1;
          treeedges[edge_n1C2].n2 = C2;
          const int edge_A1A2 = edge_C1C2;
          treeedges[edge_A1A2].n1 = A1;
          treeedges[edge_A1A2].n2 = A2;
          // update nbr and edge for 5 nodes n1, A1, A2, C1, C2
          // n1's nbr (n2, A1, A2)->(n2, C1, C2)
          treenodes[n1].nbr[0] = n2;
          treenodes[n1].edge[0] = edge_n1n2;
          treenodes[n1].nbr[1] = C1;
          treenodes[n1].edge[1] = edge_n1C1;
          treenodes[n1].nbr[2] = C2;
          treenodes[n1].edge[2] = edge_n1C2;
          // A1's nbr n1->A2
          for (int i = 0; i < 3; i++) {
            if (treenodes[A1].nbr[i] == n1) {
              treenodes[A1].nbr[i] = A2;
              treenodes[A1].edge[i] = edge_A1A2;
              break;
            }
          }
          // A2's nbr n1->A1
          for (int i = 0; i < 3; i++) {
            if (treenodes[A2].nbr[i] == n1) {
              treenodes[A2].nbr[i] = A1;
              treenodes[A2].edge[i] = edge_A1A2;
              break;
            }
          }
          // C1's nbr C2->n1
          for (int i = 0; i < 3; i++) {
            if (treenodes[C1].nbr[i] == C2) {
              treenodes[C1].nbr[i] = n1;
              treenodes[C1].edge[i] = edge_n1C1;
              break;
            }
          }
          // C2's nbr C1->n1
          for (int i = 0; i < 3; i++) {
            if (treenodes[C2].nbr[i] == C1) {
              treenodes[C2].nbr[i] = n1;
              treenodes[C2].edge[i] = edge_n1C2;
              break;
            }
          }
        }  // else E1 is not on (n1, A1) or (n1, A2), but on (C1, C2)
      }  // n1 is not a pin and E1!=n1
      else {
        newUpdateNodeLayers(treenodes, edge_n1n2, n1a, lastL);
      }

      origL = grids[cnt_n1n2 - 1].layer;
      int tailRoom = cnt_n1n2 - 1;

      while (tailRoom > 0 && grids[tailRoom].x == E2x
             && grids[tailRoom].y == E2y) {
        tailRoom--;
      }
      if (tailRoom < cnt_n1n2 - 1) {
        tailRoom++;
      }

      lastL = grids[tailRoom].layer;

      // (2) consider subtree2
      if (n2 < num_terminals && (E2x != n2x || E2y != n2y)) {
        // split neighbor edge and return id new node
        n2 = splitEdge(treeedges, treenodes, n1, n2, edgeID);
        // calculate TreeNode variables for new node
        setTreeNodesVariables(netID, scratch.coord_dedup_map);
      }
      if (n2 >= num_terminals && (E2x != n2x || E2y != n2y))
      // n2 is not a pin and E2!=n2, then make change to subtree2,
      // otherwise, no change to subtree2
      {
        // find the endpoints of the edge E1 is on

        n2Shift = true;
        const int corE2
            = scratch.corr_edge[scratch.localIndex(origL, E2y, E2x)];
        const int endpt1 = treeedges[corE2].n1;
        const int endpt2 = treeedges[corE2].n2;

        // find B1, B2
        int edge_n2B1, edge_n2B2;
        int B1, B2;
        if (treenodes[n2].nbr[0] == n1) {
          B1 = treenodes[n2].nbr[1];
          B2 = treenodes[n2].nbr[2];
          edge_n2B1 = treenodes[n2].edge[1];
          edge_n2B2 = treenodes[n2].edge[2];
        } else if (treenodes[n2].nbr[1] == n1) {
          B1 = treenodes[n2].nbr[0];
          B2 = treenodes[n2].nbr[2];
          edge_n2B1 = treenodes[n2].edge[0];
          edge_n2B2 = treenodes[n2].edge[2];
        } else {
          B1 = treenodes[n2].nbr[0];
          B2 = treenodes[n2].nbr[1];
          edge_n2B1 = treenodes[n2].edge[0];
          edge_n2B2 = treenodes[n2].edge[1];
        }

        if (endpt1 == n2 || endpt2 == n2)  // E2 is on (n2, B1) or (n2, B2)
        {
          // if E2 is on (n2, B2), switch B1 and B2 so that E2 is always on
          // (n2, B1)
          if (endpt1 == B2 || endpt2 == B2) {
            std::swap(B1, B2);
            std::swap(edge_n2B1, edge_n2B2);
          }

          // update route for edge (n2, B1), (n2, B2)
          updateRouteType13D(netID,
                             treenodes,
                             n2,
                             B1,
                             B2,
                             E2x,
                             E2y,
                             treeedges,
                             edge_n2B1,
                             edge_n2B2);

          // Both edges had their grids overwritten; schedule for retry.
          next_retry.push_back(edge_n2B1);
          next_retry.push_back(edge_n2B2);

          // update position for n2
          treenodes[n2].assigned = true;
        }  // if E2 is on (n2, B1) or (n2, B2)
        else  // E2 is not on (n2, B1) or (n2, B2), but on (d1_3D, d2_3D)
        {
          const int D1 = endpt1;
          const int D2 = endpt2;
          const int edge_D1D2
              = scratch.corr_edge[scratch.localIndex(origL, E2y, E2x)];

          // update route for edge (n2, d1_3D), (n2, d2_3D) and (B1, B2)
          updateRouteType23D(netID,
                             treenodes,
                             n2,
                             B1,
                             B2,
                             D1,
                             D2,
                             E2x,
                             E2y,
                             treeedges,
                             edge_n2B1,
                             edge_n2B2,
                             edge_D1D2);
          // All three edges had their grids overwritten; schedule for retry.
          next_retry.push_back(edge_n2B1);
          next_retry.push_back(edge_n2B2);
          next_retry.push_back(edge_D1D2);
          // update position for n2
          treenodes[n2].x = E2x;
          treenodes[n2].y = E2y;
          treenodes[n2].assigned = true;
          // update 3 edges (n2, B1)->(d1_3D, n2), (n2, B2)->(n2, d2_3D),
          // (d1_3D, d2_3D)->(B1, B2)
          const int edge_n2D1 = edge_n2B1;
          treeedges[edge_n2D1].n1 = D1;
          treeedges[edge_n2D1].n2 = n2;
          const int edge_n2D2 = edge_n2B2;
          treeedges[edge_n2D2].n1 = n2;
          treeedges[edge_n2D2].n2 = D2;
          const int edge_B1B2 = edge_D1D2;
          treeedges[edge_B1B2].n1 = B1;
          treeedges[edge_B1B2].n2 = B2;
          // update nbr and edge for 5 nodes n2, B1, B2, d1_3D, d2_3D
          // n1's nbr (n1, B1, B2)->(n1, d1_3D, d2_3D)
          treenodes[n2].nbr[0] = n1;
          treenodes[n2].edge[0] = edge_n1n2;
          treenodes[n2].nbr[1] = D1;
          treenodes[n2].edge[1] = edge_n2D1;
          treenodes[n2].nbr[2] = D2;
          treenodes[n2].edge[2] = edge_n2D2;
          // B1's nbr n2->B2
          for (int i = 0; i < 3; i++) {
            if (treenodes[B1].nbr[i] == n2) {
              treenodes[B1].nbr[i] = B2;
              treenodes[B1].edge[i] = edge_B1B2;
              break;
            }
          }
          // B2's nbr n2->B1
          for (int i = 0; i < 3; i++) {
            if (treenodes[B2].nbr[i] == n2) {
              treenodes[B2].nbr[i] = B1;
              treenodes[B2].edge[i] = edge_B1B2;
              break;
            }
          }
          // D1's nbr D2->n2
          for (int i = 0; i < 3; i++) {
            if (treenodes[D1].nbr[i] == D2) {
              treenodes[D1].nbr[i] = n2;
              treenodes[D1].edge[i] = edge_n2D1;
              break;
            }
          }
          // D2's nbr D1->n2
          for (int i = 0; i < 3; i++) {
            if (treenodes[D2].nbr[i] == D1) {
              treenodes[D2].nbr[i] = n2;
              treenodes[D2].edge[i] = edge_n2D2;
              break;
            }
          }
        }  // else E2 is not on (n2, B1) or (n2, B2), but on (d1_3D,
           // d2_3D)
      } else  // n2 is not a pin and E2!=n2
      {
        newUpdateNodeLayers(treenodes, edge_n1n2, n2a, lastL);
      }

      const int newcnt_n1n2 = tailRoom - headRoom + 1;

      // update route for edge (n1, n2) and edge usage
      if (treeedges[edge_n1n2].route.type == RouteType::MazeRoute) {
        treeedges[edge_n1n2].route.grids.clear();
      }

      // avoid resizing vector with negative value.
      // this may happen when all elements of gridsX and gridsY are the
      // same.
      if (newcnt_n1n2 > 0) {
        treeedges[edge_n1n2].route.grids.resize(newcnt_n1n2);
      }
      treeedges[edge_n1n2].route.type = RouteType::MazeRoute;
      treeedges[edge_n1n2].route.routelen = newcnt_n1n2 - 1;
      treeedges[edge_n1n2].len = abs(E1x - E2x) + abs(E1y - E2y);

      int j = headRoom;
      for (int i = 0; i < newcnt_n1n2; i++) {
        treeedges[edge_n1n2].route.grids[i] = grids[j];
        j++;
      }

      // update edge usage
      for (int i = headRoom; i < tailRoom; i++) {
        if (grids[i].layer == grids[i + 1].layer) {
          if (grids[i].x == grids[i + 1].x)  // a vertical edge
          {
            const int min_y = std::min(grids[i].y, grids[i + 1].y);
            applyUsageUpdate(grids[i].x,
                             min_y,
                             grids[i].layer,
                             EdgeDirection::Vertical,
                             net,
                             1,
                             scratch.pending_updates);
          } else  // a horizontal edge
          {
            const int min_x = std::min(grids[i].x, grids[i + 1].x);
            applyUsageUpdate(min_x,
                             grids[i].y,
                             grids[i].layer,
                             EdgeDirection::Horizontal,
                             net,
                             1,
                             scratch.pending_updates);
          }
        }
      }

      if (!n1Shift && !n2Shift) {
        continue;
      }
      setTreeNodesVariables(netID, scratch.coord_dedup_map);
    }  // edges loop

    // Deduplicate the retry set.
    std::ranges::sort(next_retry);
    next_retry.erase(std::ranges::unique(next_retry).begin(), next_retry.end());

    // Stop if nothing shifted, or the iteration cap is reached.
    if (next_retry.empty() || reroute_iter >= max_reroute_iter) {
      break;
    }
    edges_to_process = std::move(next_retry);
    reroute_iter++;
  }  // while edges_to_process
  return recovered_edge;
}

}  // namespace grt
