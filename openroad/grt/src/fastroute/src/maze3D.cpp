// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

#include "DataType.h"
#include "FastRoute.h"
#include "odb/db.h"
#include "sta/MinMax.hh"
#include "utl/Logger.h"

namespace grt {

using utl::GRT;

namespace {

template <typename KeyFn>
inline void relaxNeighbor3D(const int nbr_idx,
                            const int nbr_l,
                            const int nbr_x,
                            const int nbr_y,
                            const parent3D& parent,
                            const float tmp,
                            const int tmp_int,
                            const int path_len,
                            const Direction dir,
                            const int big_int,
                            int* const d1_base,
                            int* const path_len_base,
                            parent3D* const pr_base,
                            Direction* const directions_base,
                            MinHeap3D& src_heap,
                            const KeyFn& astar_key)
{
  const int prev = d1_base[nbr_idx];
  if (prev >= big_int) {
    d1_base[nbr_idx] = tmp_int;
    path_len_base[nbr_idx] = path_len;
    pr_base[nbr_idx] = parent;
    directions_base[nbr_idx] = dir;
    src_heap.insert(nbr_idx, astar_key(tmp_int, nbr_l, nbr_x, nbr_y));
  } else if (prev > tmp) {
    d1_base[nbr_idx] = tmp_int;
    path_len_base[nbr_idx] = path_len;
    pr_base[nbr_idx] = parent;
    directions_base[nbr_idx] = dir;
    src_heap.decreaseKey(nbr_idx, astar_key(tmp_int, nbr_l, nbr_x, nbr_y));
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
  const int x_grid = x_grid_;
  const int layer_stride = grid_hv_;

  int* d1_base = scratch.d1.data();
  int* path_len_base = scratch.path_len.data();
  Direction* directions_base = scratch.directions.data();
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
  const int n1_xy = y1 * x_grid + x1;
  for (int l = treenodes[nt].botL; l <= treenodes[nt].topL; l++) {
    const int idx = l * layer_stride + n1_xy;
    if (is_src) {
      d1_base[idx] = 0;
      path_len_base[idx] = 0;
      directions_base[idx] = Direction::Origin;
      src_heap.pushSeed(idx);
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
        if (in_region_[treenodes[nbr].y][treenodes[nbr].x]) {
          const int nbrX = treenodes[nbr].x;
          const int nbrY = treenodes[nbr].y;
          const int nbr_xy = nbrY * x_grid + nbrX;
          nt = treenodes[nbr].stackAlias;
          for (int l = treenodes[nt].botL; l <= treenodes[nt].topL; l++) {
            const int idx = l * layer_stride + nbr_xy;
            if (is_src) {
              d1_base[idx] = 0;
              path_len_base[idx] = 0;
              directions_base[idx] = Direction::Origin;
              src_heap.pushSeed(idx);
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

            if (in_region_[pt.y][pt.x]) {
              const int idx = pt.layer * layer_stride + pt.y * x_grid + pt.x;
              if (is_src) {
                d1_base[idx] = 0;
                path_len_base[idx] = 0;
                src_heap.pushSeed(idx);
                directions_base[idx] = Direction::Origin;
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

void FastRouteCore::setupHeap3D(int netID,
                                int edgeID,
                                int regionX1,
                                int regionX2,
                                int regionY1,
                                int regionY2,
                                Maze3DScratch& scratch)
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

    int* const d1_base = scratch.d1.data();
    int* const path_len_base = scratch.path_len.data();
    Direction* const directions_base = scratch.directions.data();
    d1_base[idx1] = 0;
    path_len_base[idx1] = 0;
    directions_base[idx1] = Direction::Origin;
    scratch.src_heap.pushSeed(idx1);
    scratch.dest_heap.push_back(idx2);
  } else {  // net with more than 2 pins
    for (int i = regionY1; i <= regionY2; i++) {
      for (int j = regionX1; j <= regionX2; j++) {
        in_region_[i][j] = true;
      }
    }
    // find all the grids on tree edges in subtree t1 (connecting to n1) and put
    // them into src_heap
    addNeighborPoints(netID, n1, n2, /*is_src=*/true, scratch);

    // find all the grids on tree edges in subtree t2 (connecting
    // to n2) and put them into dest_heap
    addNeighborPoints(netID, n2, n1, /*is_src=*/false, scratch);

    for (int i = regionY1; i <= regionY2; i++) {
      for (int j = regionX1; j <= regionX2; j++) {
        in_region_[i][j] = false;
      }
    }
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
float FastRouteCore::getMazeRouteCost3D(const int net_id,
                                        const int from_layer,
                                        const int to_layer,
                                        const int from_x,
                                        const int from_y,
                                        const int to_x,
                                        const int to_y,
                                        const bool is_via)
{
  FrNet* net = nets_[net_id];
  float base_cost = 1.0;

  if (is_via) {
    // Via transition cost
    base_cost = via_cost_;
    const int via_resistance_cost = getViaCost(from_layer, to_layer);

    return base_cost + via_resistance_cost;
  }

  // Wire segment cost
  const float length = abs(to_x - from_x) + abs(to_y - from_y);
  const float wire_resistance_cost
      = getWireCost(from_layer, length * tile_size_, net);

  return base_cost + wire_resistance_cost;
}

void FastRouteCore::mazeRouteMSMDOrder3D(int expand,
                                         int ripupTHlb,
                                         int ripupTHub)
{
  for (int i = 0; i < y_grid_; i++) {
    for (int j = 0; j < x_grid_; j++) {
      in_region_[i][j] = false;
    }
  }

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
  const int max_reroute_iter
      = (is_incremental_grt_ && enable_resistance_aware_) ? 5 : 0;
  int recovered_nets = 0;

  Maze3DScratch& scratch = maze_3d_scratch_;
  int* d1_base = scratch.d1.data();
  int* path_len_base = scratch.path_len.data();
  Direction* directions_base = scratch.directions.data();
  parent3D* pr_base = scratch.pr.data();
  const Edge3D* h_edges_base = h_edges_3D_.data();
  const Edge3D* v_edges_base = v_edges_3D_.data();
  uint8_t* pop_heap2_base = scratch.pop_heap2.data();
  const int x_grid = x_grid_;
  const int layer_stride = grid_hv_;

  std::vector<float> wire_step_cost(num_layers_);
  std::vector<float> down_via_cost(num_layers_, 0.0f);
  std::vector<float> up_via_cost(num_layers_, 0.0f);
  std::vector<int64_t> up_via_pref(num_layers_, 0);
  std::vector<int64_t> down_via_pref(num_layers_, 0);
  std::vector<int64_t> via_h(num_layers_, 0);

  for (int orderIndex = 0; orderIndex < endIND; orderIndex++) {
    const int netID = tree_order_pv_[orderIndex].treeIndex;

    FrNet* net = nets_[netID];
    int8_t edge_cost = 0;

    // Debug mode Tree 3D during maze
    if (debug_->isOn() && debug_->tree3D) {
      if (net->getDbNet() == debug_->net) {
        logger_->report("Tree 3D during maze route 3D");
        StTreeVisualization(sttrees_[netID], net, true);
      }
    }

    // Enable resistance aware routing only if the net needs it
    resistance_aware_ = enable_resistance_aware_ && net->isResAware();
    if (enable_resistance_aware_) {
      // Skip unconstrained non-clock nets (also excluded from res-aware in
      // updateSlacks) and, in initial GRT, nets with non-negative slack.
      const bool is_unconstrained_net
          = net->getSlack() == sta::INF && !net->isClock();
      if (is_unconstrained_net
          || (!is_incremental_grt_ && net->getSlack() >= 0)) {
        continue;
      }
    }

    // Precompute per-layer step costs for this net. (0,0)-(1,0) represents a
    // unit-length wire step (|Δx|+|Δy| = 1); via costs ignore coordinates.
    for (int l = 0; l < num_layers_; l++) {
      wire_step_cost[l] = getMazeRouteCost3D(netID, l, l, 0, 0, 1, 0, false);
      if (l > 0) {
        down_via_cost[l]
            = getMazeRouteCost3D(netID, l, l - 1, 0, 0, 0, 0, true);
      }
      if (l < num_layers_ - 1) {
        up_via_cost[l] = getMazeRouteCost3D(netID, l, l + 1, 0, 0, 0, 0, true);
      }
    }

    int enlarge = expand;
    const int num_terminals = sttrees_[netID].num_terminals;
    auto& treeedges = sttrees_[netID].edges;
    auto& treenodes = sttrees_[netID].nodes;
    const int origEng = enlarge;
    const int min_layer = net->getMinLayer();
    const int max_layer = net->getMaxLayer();

    // A* lower-bound terms: cheapest H/V wire step on the net's layers and
    // prefix sums of via costs. Costs are floored to match integer d1 updates,
    // keeping h admissible and consistent.
    int min_h_cost = BIG_INT;
    int min_v_cost = BIG_INT;
    for (int l = min_layer; l <= max_layer; l++) {
      const int c = static_cast<int>(
          std::clamp<float>(wire_step_cost[l], 0.0f, BIG_INT));
      if (layer_directions_[l] == odb::dbTechLayerDir::HORIZONTAL) {
        min_h_cost = std::min(min_h_cost, c);
      } else {
        min_v_cost = std::min(min_v_cost, c);
      }
    }
    for (int l = 1; l < num_layers_; l++) {
      up_via_pref[l] = up_via_pref[l - 1]
                       + static_cast<int64_t>(std::clamp<float>(
                           up_via_cost[l - 1], 0.0f, BIG_INT));
      down_via_pref[l] = down_via_pref[l - 1]
                         + static_cast<int64_t>(std::clamp<float>(
                             down_via_cost[l], 0.0f, BIG_INT));
    }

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
        TreeEdge* treeedge = &(treeedges[edgeID]);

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
        if (debug_->isOn() && debug_->edges3D) {
          if (net->getDbNet() == debug_->net) {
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
        }

        // ripup the routing for the edge
        if (!newRipup3DType3(netID, edgeID)) {
          continue;
        }

        enlarge = std::min(origEng, treeedge->route.routelen);

        const int regionX1 = std::max(0, xmin - enlarge);
        const int regionX2 = std::min(x_grid - 1, xmax + enlarge);
        const int regionY1 = std::max(0, ymin - enlarge);
        const int regionY2 = std::min(y_grid_ - 1, ymax + enlarge);

        bool n1Shift = false;
        bool n2Shift = false;
        int n1a = treeedge->n1a;
        int n2a = treeedge->n2a;

        // Reinitialize d1_3D_ distance grid within search region to BIG_INT.
        // path_len_3D_, directions_3D_, and pr_3D_ are write-before-read during
        // exploration and do not require clearing.
        const int region_width = regionX2 - regionX1 + 1;
        for (int k = 0; k < num_layers_; k++) {
          int* d1_layer = d1_base + k * layer_stride;
          for (int i = regionY1; i <= regionY2; i++) {
            std::fill_n(
                d1_layer + i * x_grid + regionX1, region_width, BIG_INT);
          }
        }

        // setup src_heap, dest_heap and initialize d1 for all the
        // grids on the two subtrees
        setupHeap3D(
            netID, edgeID, regionX1, regionX2, regionY1, regionY2, scratch);

        // while loop to find shortest path
        int ind1 = scratch.src_heap.topIdx();

        int dest_x1 = x_grid;
        int dest_x2 = -1;
        int dest_y1 = y_grid_;
        int dest_y2 = -1;
        int dest_l1 = num_layers_;
        int dest_l2 = -1;
        for (const int i : scratch.dest_heap) {
          pop_heap2_base[i] = 1;
          const int rem = i % layer_stride;
          dest_x1 = std::min(dest_x1, rem % x_grid);
          dest_x2 = std::max(dest_x2, rem % x_grid);
          dest_y1 = std::min(dest_y1, rem / x_grid);
          dest_y2 = std::max(dest_y2, rem / x_grid);
          dest_l1 = std::min(dest_l1, i / layer_stride);
          dest_l2 = std::max(dest_l2, i / layer_stride);
        }
        for (int l = 0; l < num_layers_ && dest_l2 >= 0; l++) {
          if (l < dest_l1) {
            via_h[l] = up_via_pref[dest_l1] - up_via_pref[l];
          } else if (l > dest_l2) {
            via_h[l] = down_via_pref[l] - down_via_pref[dest_l2];
          } else {
            via_h[l] = 0;
          }
        }
        // Heap key: f = g + h, ties broken by smaller h.
        auto astar_key
            = [&](const int g, const int l, const int x, const int y) {
                const int64_t dx = std::max({dest_x1 - x, x - dest_x2, 0});
                const int64_t dy = std::max({dest_y1 - y, y - dest_y2, 0});
                const int64_t max_u32 = std::numeric_limits<uint32_t>::max();
                const int64_t h = std::min(
                    via_h[l] + dx * min_h_cost + dy * min_v_cost, max_u32);
                const int64_t f = std::min(g + h, max_u32);
                return (static_cast<uint64_t>(f) << 32)
                       | static_cast<uint64_t>(h);
              };

        // Track searches that cannot reach the destination subtree.
        bool heap_underflow = false;

        while (!pop_heap2_base[ind1])  // stop until the grid position been
                                       // popped out from both src_heap and
                                       // dest_heap
        {
          // relax all the adjacent grids within the enlarged region for
          // source subtree
          const int curL = ind1 / layer_stride;
          const int remd = ind1 % layer_stride;
          const int curX = remd % x_grid;
          const int curY = remd / x_grid;
          scratch.src_heap.removeMin();

          const int cur_d1 = d1_base[ind1];
          const int cur_path_len = path_len_base[ind1];
          const Direction cur_dir = directions_base[ind1];

          // If the net has more than 1 cost, use its cost as extra cost when
          // trying to find a new route
          edge_cost = net->getLayerEdgeCost(curL);
          const parent3D parent_pt{
              .layer = static_cast<int16_t>(curL),
              .x = static_cast<int16_t>(curX),
              .y = static_cast<int16_t>(curY),
          };

          if (min_layer <= curL && curL <= max_layer) {
            const int new_len = cur_path_len + 1;
            const float penalty = (new_len > original_len && resistance_aware_)
                                      ? detour_penalty_
                                      : 0;
            const float tmp = cur_d1 + wire_step_cost[curL] + penalty;
            const int tmp_int = static_cast<int>(tmp);

            const bool Horizontal
                = layer_directions_[curL] == odb::dbTechLayerDir::HORIZONTAL;

            if (Horizontal) {
              if (curX > regionX1 && cur_dir != Direction::East
                  && h_edges_base[ind1 - 1].usage + edge_cost
                         <= h_edges_base[ind1 - 1].cap) {
                relaxNeighbor3D(ind1 - 1,
                                curL,
                                curX - 1,
                                curY,
                                parent_pt,
                                tmp,
                                tmp_int,
                                new_len,
                                Direction::West,
                                BIG_INT,
                                d1_base,
                                path_len_base,
                                pr_base,
                                directions_base,
                                scratch.src_heap,
                                astar_key);
              }
              if (curX < regionX2 && cur_dir != Direction::West
                  && h_edges_base[ind1].usage + edge_cost
                         <= h_edges_base[ind1].cap) {
                relaxNeighbor3D(ind1 + 1,
                                curL,
                                curX + 1,
                                curY,
                                parent_pt,
                                tmp,
                                tmp_int,
                                new_len,
                                Direction::East,
                                BIG_INT,
                                d1_base,
                                path_len_base,
                                pr_base,
                                directions_base,
                                scratch.src_heap,
                                astar_key);
              }
            } else {
              if (curY > regionY1 && cur_dir != Direction::South
                  && v_edges_base[ind1 - x_grid].usage + edge_cost
                         <= v_edges_base[ind1 - x_grid].cap) {
                relaxNeighbor3D(ind1 - x_grid,
                                curL,
                                curX,
                                curY - 1,
                                parent_pt,
                                tmp,
                                tmp_int,
                                new_len,
                                Direction::North,
                                BIG_INT,
                                d1_base,
                                path_len_base,
                                pr_base,
                                directions_base,
                                scratch.src_heap,
                                astar_key);
              }
              if (curY < regionY2 && cur_dir != Direction::North
                  && v_edges_base[ind1].usage + edge_cost
                         <= v_edges_base[ind1].cap) {
                relaxNeighbor3D(ind1 + x_grid,
                                curL,
                                curX,
                                curY + 1,
                                parent_pt,
                                tmp,
                                tmp_int,
                                new_len,
                                Direction::South,
                                BIG_INT,
                                d1_base,
                                path_len_base,
                                pr_base,
                                directions_base,
                                scratch.src_heap,
                                astar_key);
              }
            }
          }

          if (curL > 0 && cur_dir != Direction::Up) {
            const float tmp = cur_d1 + down_via_cost[curL];
            relaxNeighbor3D(ind1 - layer_stride,
                            curL - 1,
                            curX,
                            curY,
                            parent_pt,
                            tmp,
                            static_cast<int>(tmp),
                            cur_path_len,
                            Direction::Down,
                            BIG_INT,
                            d1_base,
                            path_len_base,
                            pr_base,
                            directions_base,
                            scratch.src_heap,
                            astar_key);
          }

          if (curL < num_layers_ - 1 && cur_dir != Direction::Down) {
            const float tmp = cur_d1 + up_via_cost[curL];
            relaxNeighbor3D(ind1 + layer_stride,
                            curL + 1,
                            curX,
                            curY,
                            parent_pt,
                            tmp,
                            static_cast<int>(tmp),
                            cur_path_len,
                            Direction::Up,
                            BIG_INT,
                            d1_base,
                            path_len_base,
                            pr_base,
                            directions_base,
                            scratch.src_heap,
                            astar_key);
          }

          if (scratch.src_heap.empty()) {
            // Recover the original route below instead of aborting.
            heap_underflow = true;
            break;
          }
          // update ind1 for next loop
          ind1 = scratch.src_heap.topIdx();
        }  // while loop

        for (const int i : scratch.dest_heap) {
          pop_heap2_base[i] = 0;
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
          recoverEdge(netID, edgeID);
          recovered_edge = true;
          continue;
        }
        // get the new route for the edge and store it in gridsX[] and
        // gridsY[] temporarily

        const int16_t crossL = ind1 / layer_stride;
        const int16_t crossX = (ind1 % layer_stride) % x_grid;
        const int16_t crossY = (ind1 % layer_stride) / x_grid;

        int cnt = 0;
        int16_t curX = crossX;
        int16_t curY = crossY;
        int16_t curL = crossL;

        if (d1_base[scratch.localIndex(curL, curY, curX)] == 0) {
          recoverEdge(netID, edgeID);
          continue;
        }

        std::vector<GPoint3D> tmp_grids;

        while (d1_base[scratch.localIndex(curL, curY, curX)]
               != 0)  // loop until reach subtree1
        {
          const parent3D& parent
              = pr_base[scratch.localIndex(curL, curY, curX)];
          curX = parent.x;
          curY = parent.y;
          curL = parent.layer;
          tmp_grids.push_back({curX, curY, curL});
          cnt++;
        }

        std::vector<GPoint3D> grids(tmp_grids.rbegin(), tmp_grids.rend());

        // add the connection point (crossX, crossY)
        grids.push_back({crossX, crossY, crossL});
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
          setTreeNodesVariables(netID);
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
          setTreeNodesVariables(netID);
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
              graph2d_.updateUsageV(grids[i].x, min_y, net, net->getEdgeCost());
              updateEdge3DUsage(grids[i].x,
                                min_y,
                                grids[i].layer,
                                EdgeDirection::Vertical,
                                net->getLayerEdgeCost(grids[i].layer));
            } else  // a horizontal edge
            {
              const int min_x = std::min(grids[i].x, grids[i + 1].x);
              graph2d_.updateUsageH(min_x, grids[i].y, net, net->getEdgeCost());
              updateEdge3DUsage(min_x,
                                grids[i].y,
                                grids[i].layer,
                                EdgeDirection::Horizontal,
                                net->getLayerEdgeCost(grids[i].layer));
            }
          }
        }

        if (!n1Shift && !n2Shift) {
          continue;
        }
        setTreeNodesVariables(netID);
      }  // edges loop

      // Deduplicate the retry set.
      std::ranges::sort(next_retry);
      next_retry.erase(std::ranges::unique(next_retry).begin(),
                       next_retry.end());

      // Stop if nothing shifted, or the iteration cap is reached.
      if (next_retry.empty() || reroute_iter >= max_reroute_iter) {
        break;
      }
      edges_to_process = std::move(next_retry);
      reroute_iter++;
    }  // while edges_to_process
    if (recovered_edge) {
      recovered_nets++;
    }
  }  // nets loop

  if (recovered_nets > 0) {
    logger_->warn(GRT,
                  183,
                  "Kept original routes for edges of {} nets because the 3D "
                  "maze router found no legal path.",
                  recovered_nets);
  }
}

}  // namespace grt
