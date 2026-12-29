// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DataType.h"
#include "Graph2D.h"
#include "Overflow.h"
#include "boost/functional/hash.hpp"
#include "boost/icl/interval.hpp"
#include "boost/icl/interval_set.hpp"
#include "boost/multi_array.hpp"
#include "grt/GRoute.h"
#include "odb/PtrSetMap.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"

namespace utl {
class Logger;
class ServiceRegistry;
}  // namespace utl

namespace odb {
class dbDatabase;
class dbTechLayerDir;
class dbTechLayer;
}  // namespace odb

namespace stt {
class SteinerTreeBuilder;
}

namespace web {
class Gui;
}

namespace sta {
class dbSta;
}

namespace grt {

using boost::multi_array;
using boost::icl::interval;
using boost::icl::interval_set;

class AbstractFastRouteRenderer;
// Debug mode settings
struct DebugSetting
{
  const odb::dbNet* net = nullptr;
  bool steinerTree = false;
  bool rectilinearSTree = false;
  bool tree2D = false;
  bool tree3D = false;
  bool edges3D = false;
  std::unique_ptr<AbstractFastRouteRenderer> renderer;
  std::string sttInputFileName;

  bool isOn() const { return renderer != nullptr; }
};

struct Maze3DNode
{
  int32_t d1 = 0;
  int32_t heap_pos = -1;
  int32_t path_len = 0;
  uint16_t stamp = 0;
  Direction dir = Direction::Origin;
  uint8_t is_dest = 0;
};
static_assert(sizeof(Maze3DNode) == 16);

class MinHeap3D
{
 public:
  void clear() { size_ = 0; }

  bool empty() const { return size_ == 0; }

  int topIdx() const { return entries_.data()[0].idx; }

  // Seeds share the global minimum key (0) and are pushed before any calls to
  // insert(), preserving heap property without sifting.
  void pushSeed(const int idx, Maze3DNode* const nodes)
  {
    const int i = size_++;
    if (i >= static_cast<int>(entries_.size())) [[unlikely]] {
      entries_.resize(static_cast<size_t>(i) * 2 + 16);
    }
    nodes[idx].heap_pos = i;
    entries_.data()[i] = {0, idx};
  }

  [[gnu::always_inline]] void insert(const int idx,
                                     const uint64_t key,
                                     Maze3DNode* const nodes)
  {
    const int i = size_++;
    if (i >= static_cast<int>(entries_.size())) [[unlikely]] {
      entries_.resize(static_cast<size_t>(i) * 2 + 16);
    }
    entries_.data()[i] = {key, idx};
    siftUp(i, nodes);
  }

  void decreaseKey(const int idx, const uint64_t key, Maze3DNode* const nodes)
  {
    const int i = nodes[idx].heap_pos;
    entries_.data()[i].key = key;
    siftUp(i, nodes);
  }

  void removeMin(Maze3DNode* const nodes)
  {
    const int heap_size = --size_;
    if (heap_size == 0) {
      return;
    }
    Entry* const entries = entries_.data();
    const Entry tmp = entries[heap_size];
    int i = 0;
    while (true) {
      const int l = 2 * i + 1;
      if (l >= heap_size) {
        break;
      }
      const int smallest
          = (l + 1 < heap_size && entries[l + 1].key < entries[l].key) ? l + 1
                                                                       : l;
      if (entries[smallest].key >= tmp.key) {
        break;
      }
      entries[i] = entries[smallest];
      nodes[entries[i].idx].heap_pos = i;
      i = smallest;
    }
    entries[i] = tmp;
    nodes[tmp.idx].heap_pos = i;
  }

 private:
  struct Entry
  {
    uint64_t key;
    int idx;
  };

  void siftUp(int i, Maze3DNode* const nodes)
  {
    Entry* const entries = entries_.data();
    const Entry tmp = entries[i];
    while (i > 0) {
      const int parent = (i - 1) >> 1;
      if (entries[parent].key <= tmp.key) {
        break;
      }
      entries[i] = entries[parent];
      nodes[entries[i].idx].heap_pos = i;
      i = parent;
    }
    entries[i] = tmp;
    nodes[tmp.idx].heap_pos = i;
  }

  std::vector<Entry> entries_;
  int size_ = 0;
};

// Admissible, consistent 3D A* heuristic for FastRoute 3D maze routing.
// Precomputes per-net wire/via lower bounds and per-edge destination 3D bbox
// so the hot relaxation loop evaluates f = g + h in O(1) with zero allocations.
class Maze3DHeuristic
{
 public:
  Maze3DHeuristic() = default;
  explicit Maze3DHeuristic(const int big_int) : big_int_(big_int) {}

  void setBigInt(const int big_int) { big_int_ = big_int; }

  void initForNet(int min_layer,
                  int max_layer,
                  std::span<const odb::dbTechLayerDir> layer_directions,
                  std::span<const int> wire_step_cost,
                  std::span<const int> up_via_cost,
                  std::span<const int> down_via_cost);

  void setDestBounds(const odb::Rect& dest_xy, int dest_llo, int dest_lhi);

  void initForEdge(std::span<const int> dest_indices,
                   int region_x1,
                   int region_y1,
                   int reg_w,
                   int reg_hv);

  int64_t heuristic(const int l, const int x, const int y) const
  {
    const int64_t dx = x < dest_xlo_   ? static_cast<int64_t>(dest_xlo_) - x
                       : x > dest_xhi_ ? static_cast<int64_t>(x) - dest_xhi_
                                       : 0;
    const int64_t dy = y < dest_ylo_   ? static_cast<int64_t>(dest_ylo_) - y
                       : y > dest_yhi_ ? static_cast<int64_t>(y) - dest_yhi_
                                       : 0;
    return std::min(via_h_[l] + dx * min_h_cost_ + dy * min_v_cost_,
                    static_cast<int64_t>(big_int_));
  }

  // Packed heap key: f = g + h, ties broken by smaller h. Clamping h to
  // big_int_ keeps f < 2 * big_int_ < UINT32_MAX for every valid g < big_int_.
  uint64_t key(const int g, const int l, const int x, const int y) const
  {
    const int64_t h = heuristic(l, x, y);
    const int64_t f = static_cast<int64_t>(g) + h;
    return (static_cast<uint64_t>(f) << 32) | static_cast<uint64_t>(h);
  }

 private:
  int big_int_ = 0;
  int min_h_cost_ = 0;
  int min_v_cost_ = 0;
  int dest_xlo_ = 0;
  int dest_xhi_ = 0;
  int dest_ylo_ = 0;
  int dest_yhi_ = 0;
  std::vector<int64_t> up_via_pref_;
  std::vector<int64_t> down_via_pref_;
  std::vector<int64_t> via_h_;
};

// Deferred 2D congestion update (plus 3D layer/delta) for 3D maze replay.
struct PendingGraphUpdate
{
  bool vertical = false;
  int16_t layer = 0;
  int16_t delta_3d = 0;
  int16_t delta = 0;
  int16_t x = 0;
  int16_t y = 0;
  FrNet* net = nullptr;
};

// Bounds the 2D grid edges a net may touch in mazeRouteNet3D so callers can
// detect net overlap and roll back if the search leaves the box.
struct Maze3DNetEnvelope
{
  int x1 = 0;
  int x2 = -1;
  int y1 = 0;
  int y2 = -1;
  bool active = false;
};

// Orders nets with overlapping envelopes on a coarse 64x64 grid so future
// parallel windowed 3D maze routing keeps serial order between conflicts.
struct Maze3DDag
{
  std::vector<std::atomic<int>> in_degree;
  std::priority_queue<int, std::vector<int>, std::greater<int>> ready;
  std::vector<int> adj_head;
  std::vector<int> adj_targets;
  std::vector<Maze3DNetEnvelope> envelopes;
};

// Via costs depend only on layer and resistance awareness, so one pass
// reuses these tables and the reference wire resistance for every net.
struct Maze3DViaCosts
{
  std::vector<int> down_default;
  std::vector<int> up_default;
  std::vector<int> down_res_aware;
  std::vector<int> up_res_aware;
  double default_wire_res = 0.0;
};

// Reusable scratch buffers for 2D maze routing, sized to the active edge's
// local routing region [region_x1, region_x2] x [region_y1, region_y2].
struct Maze2DScratch
{
  int region_x1 = 0;
  int region_x2 = 0;
  int region_y1 = 0;
  int region_y2 = 0;
  int region_width = 0;
  int region_height = 0;
  size_t region_area = 0;
  double big_int = 0.0;
  std::vector<double> d1;
  std::vector<int> corr_edge;
  std::vector<int16_t> parent_x1;
  std::vector<int16_t> parent_y1;
  std::vector<int16_t> parent_x3;
  std::vector<int16_t> parent_y3;
  std::vector<uint8_t> hv;
  std::vector<uint8_t> hyper_v;
  std::vector<uint8_t> hyper_h;
  std::vector<uint8_t> pop_heap2;
  std::vector<double*> src_heap;
  std::vector<size_t> dest_heap;
  std::vector<bool> visited;
  std::vector<int> queue;

  bool inRegion(int x, int y) const
  {
    return x >= region_x1 && x <= region_x2 && y >= region_y1 && y <= region_y2;
  }

  size_t localIndex(int y, int x) const
  {
    assert(inRegion(x, y));
    return static_cast<size_t>(y - region_y1)
               * static_cast<size_t>(region_width)
           + static_cast<size_t>(x - region_x1);
  }

  void resetRegion(int x1, int x2, int y1, int y2);
};

// Reusable scratch buffers for 3D maze routing, sized to the active edge's
// local routing region [region_x1, region_x2] x [region_y1, region_y2].
struct Maze3DScratch
{
  int region_x1 = 0;
  int region_x2 = 0;
  int region_y1 = 0;
  int region_y2 = 0;
  int region_width = 0;
  int region_area = 0;
  int num_layers = 0;
  uint16_t cur_stamp = 0;
  std::vector<Maze3DNode> nodes;
  std::vector<int> corr_edge;
  std::vector<int> dest_heap;
  std::vector<int> queue;
  std::vector<bool> visited;
  std::vector<int> wire_step_cost;
  std::unordered_map<uint32_t, int> coord_dedup_map;
  MinHeap3D src_heap;
  Maze3DHeuristic heuristic;
  // Optional buffer deferring 2D graph updates for deterministic replay.
  std::vector<PendingGraphUpdate>* pending_updates = nullptr;
  // When set, abort before a search leaves guard_* so the caller can roll back
  // and keep edge updates inside this net's envelope.
  bool check_guard_env = false;
  bool envelope_escaped = false;
  int guard_x1 = 0;
  int guard_x2 = -1;
  int guard_y1 = 0;
  int guard_y2 = -1;

  bool inRegion(int x, int y) const
  {
    return x >= region_x1 && x <= region_x2 && y >= region_y1 && y <= region_y2;
  }

  int localIndex(int l, int y, int x) const
  {
    return l * region_area + (y - region_y1) * region_width + (x - region_x1);
  }

  void resetRegion(int x1, int x2, int y1, int y2);
};

// Reusable scratch buffers for FastRouteCore::findOpenPath, indexed by
// (gcell, direction of arrival). An entry is valid only while its seen
// value equals stamp, so a new search only increments stamp.
struct OpenPathScratch
{
  std::vector<int32_t> cost;
  std::vector<uint32_t> seen;
  std::vector<uint8_t> from;
  uint32_t stamp = 0;
};

struct CostParams
{
  const float logistic_coef;
  const float cost_height;
  const int slope;

  CostParams(float logistic_coef, float cost_height, int slope)
      : logistic_coef(logistic_coef), cost_height(cost_height), slope(slope)
  {
  }
};

class FastRouteCore
{
 public:
  FastRouteCore(odb::dbDatabase* db,
                utl::Logger* log,
                utl::ServiceRegistry* service_registry,
                stt::SteinerTreeBuilder* stt_builder,
                sta::dbSta* sta);
  ~FastRouteCore();

  void clear();
  void saveCongestion(int iter = -1);
  void setGridsAndLayers(int x, int y, int nLayers);
  void addVCapacity(int16_t verticalCapacity, int layer);
  void addHCapacity(int16_t horizontalCapacity, int layer);
  void setLowerLeft(int x, int y);
  void setTileSize(int size);
  void setResistanceAware(bool resistance_aware);
  void addLayerDirection(int layer_idx, const odb::dbTechLayerDir& direction);
  FrNet* addNet(odb::dbNet* db_net,
                bool is_clock,
                bool is_local,
                int driver_idx,
                int8_t cost,
                int min_layer,
                int max_layer,
                float slack,
                std::vector<int8_t>* edge_cost_per_layer,
                bool routed = false);
  void deleteNet(odb::dbNet* db_net);
  void removeNet(odb::dbNet* db_net);
  void mergeNet(odb::dbNet* removed_net, odb::dbNet* preserved_net);
  void clearNetRoute(odb::dbNet* db_net);
  void clearNetsToRoute() { net_ids_.clear(); }
  void initEdges();
  void init3DEdges();
  void release3DEdges();
  void initLayerCapacities(int layer,
                           bool horizontal,
                           const std::vector<int>& line_caps);
  void initLowerBoundCapacities();
  void setEdgeCapacity(int x1, int y1, int x2, int y2, int layer, int capacity);
  int getDbNetLayerEdgeCost(odb::dbNet* db_net, int layer);
  void initEdgesCapacityPerLayer();
  void clearEdgesCapacityPerLayer();
  bool hasEdgesCapacityPerLayer() const { return graph2d_.hasCap3D(); }
  void setNumAdjustments(int nAdjustments);
  void addAdjustment(int x1,
                     int y1,
                     int x2,
                     int y2,
                     int layer,
                     uint16_t reducedCap,
                     bool isReduce);
  void releaseResourcesOnInterval(
      int x,
      int y,
      int layer,
      bool is_horizontal,
      const interval<int>::type& tile_reduce_interval,
      const std::vector<int>& track_space);
  void addVerticalAdjustments(
      const odb::Point& first_tile,
      const odb::Point& last_tile,
      int layer,
      const interval<int>::type& first_tile_reduce_interval,
      const interval<int>::type& last_tile_reduce_interval,
      const std::vector<int>& track_space,
      bool release = false);
  void addHorizontalAdjustments(
      const odb::Point& first_tile,
      const odb::Point& last_tile,
      int layer,
      const interval<int>::type& first_tile_reduce_interval,
      const interval<int>::type& last_tile_reduce_interval,
      const std::vector<int>& track_space,
      bool release = false);
  void saveResourcesBeforeAdjustments();
  bool computeSuggestedAdjustment(int& suggested_adjustment);
  void getPrecisionAdjustment(int x,
                              int y,
                              bool is_horizontal,
                              int& adjustment);
  void initBlockedIntervals(std::vector<int>& track_space);
  using RouteConsumer = std::function<void(odb::dbNet*, GRoute&)>;

  void initAuxVar();
  NetRouteMap run();
  // Streams each routed net's segments through `on_route` into a reused
  // scratch buffer so callers can merge segments net by net without holding
  // all unmerged segments in memory at once.
  void run(const RouteConsumer& on_route);
  int totalOverflow() const { return total_overflow_; }
  // Recomputes totalOverflow() from the edge usage, also from demand added
  // without a run.
  void updateTotalOverflow();
  bool has2Doverflow() const { return has_2D_overflow_; }
  void setCongestionOnly(bool congestion_only)
  {
    congestion_only_ = congestion_only;
  }
  std::array<OverflowStatistics, 2> overflowStatistics2D()
  {
    return graph2d_.overflowStatistics(false);
  }
  int getSnapshotBatchCount() const { return snapshot_batch_count_; }
  void getBlockage(odb::dbTechLayer* layer,
                   int x,
                   int y,
                   uint8_t& blockage_h,
                   uint8_t& blockage_v);
  void updateDbCongestion(int min_routing_layer, int max_routing_layer);
  // Sets the capacities back to those the odb congestion map was written
  // with, once the routes it was written with are in the usage. Returns the
  // number of edges whose capacity changed.
  int restoreCapacitiesFromDb(int min_routing_layer, int max_routing_layer);
  // Rewrite the usage of just `tiles` (GCell indices).
  void updateDbCongestionTiles(int min_routing_layer,
                               int max_routing_layer,
                               const std::vector<odb::Point>& tiles);
  // GCells whose reported usage changed since the last refresh, recorded at
  // the point the edges were written.
  const std::vector<odb::Point>& getCongestionDirtyTiles() const
  {
    return congestion_dirty_tiles_;
  }
  void clearCongestionDirtyTiles();
  void getCapacityReductionData(CapacityReductionData& cap_red_data);
  void findCongestedEdgesNets(NetsPerCongestedArea& nets_in_congested_edges,
                              bool vertical);
  void getCongestionGrid(std::vector<CongestionInformation>& congestionGridV,
                         std::vector<CongestionInformation>& congestionGridH);

  const std::vector<int16_t>& getVerticalCapacities() { return v_capacity_3D_; }
  const std::vector<int16_t>& getHorizontalCapacities()
  {
    return h_capacity_3D_;
  }
  int getAvailableResources(int x1, int y1, int x2, int y2, int layer);
  int getEdgeCapacity(int x1, int y1, int x2, int y2, int layer);
  const multi_array<Edge3D, 3>& getHorizontalEdges3D() { return h_edges_3D_; }
  const multi_array<Edge3D, 3>& getVerticalEdges3D() { return v_edges_3D_; }
  void setLastColVCapacity(int16_t cap, int layer)
  {
    last_col_v_capacity_3D_[layer] = cap;
  }
  void setLastRowHCapacity(int16_t cap, int layer)
  {
    last_row_h_capacity_3D_[layer] = cap;
  }
  const std::vector<int16_t>& getLastColumnVerticalCapacities()
  {
    return last_col_v_capacity_3D_;
  }
  const std::vector<int16_t>& getLastRowHorizontalCapacities()
  {
    return last_row_h_capacity_3D_;
  }
  void setRegularX(bool regular_x) { regular_x_ = regular_x; }
  void setRegularY(bool regular_y) { regular_y_ = regular_y; }
  void incrementEdge3DUsage(int x1, int y1, int x2, int y2, int layer);
  void updateEdge2DAnd3DUsage(int x1,
                              int y1,
                              int x2,
                              int y2,
                              int layer,
                              int used,
                              odb::dbNet* db_net);
  void setMaxNetDegree(int);
  void updateRouteGridsLayer(int x1,
                             int y1,
                             int x2,
                             int y2,
                             int layer,
                             int new_layer,
                             odb::dbNet* db_net);
  void addTreeEdge(int x1,
                   int y1,
                   int x2,
                   int y2,
                   int layer,
                   odb::dbNet* db_net);
  bool hasAvailableResources(int x1,
                             int y1,
                             int x2,
                             int y2,
                             int layer,
                             odb::dbNet* db_net);
  void setVerbose(bool v);
  void setAllowCongestion(bool allow_congestion);
  void setCriticalNetsPercentage(float u);
  float getCriticalNetsPercentage() { return critical_nets_percentage_; };
  void setResAwareNetsPercentage(float percentage);
  float getResAwareNetsPercentage() { return res_aware_nets_percentage_; };
  void setOverflowIterations(int iterations);
  void setCongestionReportIterStep(int congestion_report_iter_step);
  void setCongestionReportFile(const char* congestion_file_name);
  void setGridMax(int x_max, int y_max);
  void setDetourPenalty(int penalty);
  void setNumThreads(int num_threads) { num_threads_ = num_threads; }
  void setSnapshotBatchedWidth(int snapshot_batched_width)
  {
    snapshot_batched_width_ = snapshot_batched_width;
  }
  int getSnapshotBatchedWidth() const { return snapshot_batched_width_; }
  void getCongestionNets(odb::PtrSet<odb::dbNet>& congestion_nets);
  void computeCongestionInformation();
  std::vector<int> getOriginalResources();
  const std::vector<int>& getTotalCapacityPerLayer() { return cap_per_layer_; }
  const std::vector<int>& getTotalUsagePerLayer() { return usage_per_layer_; }
  const std::vector<int>& getTotalOverflowPerLayer()
  {
    return overflow_per_layer_;
  }
  const std::vector<int>& getMaxHorizontalOverflows()
  {
    return max_h_overflow_;
  }
  const std::vector<int>& getMaxVerticalOverflows() { return max_v_overflow_; }

  // debug mode functions
  void setDebugOn(std::unique_ptr<AbstractFastRouteRenderer> renderer);
  void setDebugNet(const odb::dbNet* net);
  void setDebugSteinerTree(bool steinerTree);
  void setDebugRectilinearSTree(bool rectiliniarSTree);
  void setDebugTree2D(bool tree2D);
  void setDebugTree3D(bool tree3D);
  void setDebugEdges3D(bool edges3D);
  void setSttInputFilename(const char* file_name);
  std::string getSttInputFileName();
  const odb::dbNet* getDebugNet();
  bool hasSaveSttInput();

  // NDR related functions
  void clearNDRnets();
  void computeCongestedNDRnets();
  void updateSoftNDRNetUsage(int net_id, int edge_cost);
  void updateNet3DUsage(int net_id, int cost);
  void setSoftNDR(int net_id);
  void applySoftNDR(const std::vector<int>& net_ids);
  std::vector<StTree> saveInitialRoutes() const;
  void restoreInitialRoutes(std::vector<StTree> initial_sttrees);
  void disableNDRForCongestedNets(const std::vector<int>& net_ids);
  // Variant that works from pre-converted grid segments (x0,y0,x1,y1,layer)
  // instead of sttrees, for use when sttrees are not yet populated.
  void disableNDRNetsFromGridRoutes(
      const std::vector<std::pair<int, std::vector<std::array<int, 5>>>>&
          net_segs);

  int x_corner() const { return x_corner_; }
  int y_corner() const { return y_corner_; }
  int tile_size() const { return tile_size_; }

  AbstractFastRouteRenderer* fastrouteRender()
  {
    return debug_->renderer.get();
  }
  void getOverflowPositions(
      std::vector<std::pair<odb::Point, bool>>& overflow_pos);

  NetRouteMap getPlanarRoutes();
  void getPlanarRoute(odb::dbNet* db_net, GRoute& route);
  void get3DRoute(odb::dbNet* db_net, GRoute& route);
  void setIncrementalGrt(bool is_incremental);

  void writeCongestionMap(const std::string& filename);

  float getNetResistance(odb::dbNet* db_net);
  float getNetResistanceOnLayer(odb::dbNet* db_net, int layer);
  void getNetId(odb::dbNet* db_net, int& net_id, bool& exists);

 private:
  friend class Maze3DTestPeer;
  friend class OverflowTestPeer;
  friend class ResistanceModeTestPeer;

  void convertGridsToSegments(
      const std::vector<GPoint3D>& grids,
      int grid_count,
      std::unordered_set<GSegment, GSegmentHash>& net_segs,
      GRoute& route);
  // Usage odb should report for one GCell on layer index `k`.
  int gcellUsage(int k, int x, int y) const;
  void markCongestionTile(int x, int y);
  int getEdgeCapacity(FrNet* net, int x1, int y1, EdgeDirection direction);
  void clearNetRoute(int netID);
  void clearNets();
  double dbuToMicrons(int dbu);
  odb::Rect globalRoutingToBox(const GSegment& route);
  void extractNetRoute(int netID, GRoute& route) const;
  void forEachRoute(const RouteConsumer& on_route) const;
  void updateSlacks();
  void preProcessTechLayers();
  odb::dbTechLayer* getTechLayer(int layer, bool is_via);

  // Usage of an edge as `net` sees it when choosing its route: an NDR net
  // also pays for the NDR deficit of the edge (see
  // Graph2D::getNDRDeficitIfRouted), the other nets see `usage` unchanged.
  double getUsageNDRAware(FrNet* net,
                          int x,
                          int y,
                          EdgeDirection direction,
                          double usage) const
  {
    if (net->getEdgeCost() == 1) {
      return usage;
    }
    return getUsageForNDRNet(net, x, y, direction, usage);
  }
  double getUsageForNDRNet(FrNet* net,
                           int x,
                           int y,
                           EdgeDirection direction,
                           double usage) const;
  double getEstUsageRedH(FrNet* net, int x, int y) const
  {
    return getUsageNDRAware(
        net, x, y, EdgeDirection::Horizontal, graph2d_.getEstUsageRedH(x, y));
  }
  double getEstUsageRedV(FrNet* net, int x, int y) const
  {
    return getUsageNDRAware(
        net, x, y, EdgeDirection::Vertical, graph2d_.getEstUsageRedV(x, y));
  }

  // maze functions
  // Maze-routing in different orders
  double getCost(int index, bool is_horizontal, const CostParams& cost_params);
  void mazeRouteMSMD(int iter,
                     int expand,
                     int ripup_threshold,
                     int maze_edge_threshold,
                     bool ordering,
                     int via,
                     int L,
                     const CostParams& cost_params,
                     float& slack_th);
  void mazeRouteMSMDSequential(int iter,
                               int expand,
                               int ripup_threshold,
                               int maze_edge_threshold,
                               bool ordering,
                               int via,
                               int L,
                               const CostParams& cost_params,
                               float& slack_th);
  bool runSnapshotBatchedMazeRoute(int iter,
                                   int expand,
                                   int ripup_threshold,
                                   int maze_edge_threshold,
                                   bool ordering,
                                   int via,
                                   int L,
                                   const CostParams& cost_params,
                                   float& slack_th);
  void convertToMazeroute();
  // The pattern routes stay inside a tree edge's bounding box, so one between
  // two points on either side of a region that every layer blocks (a cut-out
  // of a polygon die, a fully blocked macro) crosses it; only the overflow
  // iterations would take it around, and there may be none. Each tree edge
  // that uses a 2D edge with no capacity takes the shortest path, then the
  // fewest bends, through edges that have capacity, whatever their usage; one
  // with no such path keeps its route. Returns whether any tree edge was
  // rerouted.
  bool routeAroundBlockedEdges();
  // The (net id, tree edge id) of each maze-routed tree edge that uses a 2D
  // edge with no capacity.
  std::vector<std::pair<int, int>> treeEdgesCrossingBlockedEdges() const;
  // Labels each gcell, at y * x_grid_ + x, with its connected component
  // through 2D edges that have capacity.
  std::vector<int> labelOpenComponents() const;
  // A* over (gcell, direction of arrival) from source to target, each step
  // costing kStep and each bend 1, through 2D edges with capacity. Returns
  // the gcells of the path, empty when there is none.
  std::vector<GPoint3D> findOpenPath(const GPoint3D& source,
                                     const GPoint3D& target,
                                     OpenPathScratch& scratch) const;
  int getOverflow2D(int* maxOverflow);
  int getOverflow2Dmaze(int* maxOverflow, int* tUsage);
  int scanOverflow2D(int* maxOverflow);
  int scanOverflow2Dmaze(int* maxOverflow, int* tUsage);
  int getOverflow3D();
  std::array<OverflowStatistics, 2> scanOverflow3D() const;
  void invalidateOverflow3D();
  void rebuildOverflow3D();
  void updateUsedGrid3D(int x, int y, EdgeDirection direction, bool added);
  void updateEdge3DUsage(int x,
                         int y,
                         int layer,
                         EdgeDirection direction,
                         int delta);
  void applyUsageUpdate(int x,
                        int y,
                        int layer,
                        EdgeDirection direction,
                        FrNet* net,
                        int sign,
                        std::vector<PendingGraphUpdate>* pending_updates
                        = nullptr);
  // Replays deferred 2D usage, dirty tiles, and (when valid) 3D overflow.
  // When overflow_3d_valid_, other unapplied buffers must be (x, y)-disjoint.
  void applyPendingGraphUpdates(std::span<const PendingGraphUpdate> updates);
  void setEdge3DCapacity(int x,
                         int y,
                         int layer,
                         EdgeDirection direction,
                         int cap);
  void SaveLastRouteLen();
  void checkAndFixEmbeddedTree(int net_id);
  bool areEdgesOverlapping(int net_id,
                           int edge_id,
                           const std::vector<int>& edges);
  void fixOverlappingEdge(
      int net_id,
      int edge,
      std::vector<std::pair<int16_t, int16_t>>& blocked_positions);
  void routeLShape(const TreeNode& startpoint,
                   const TreeNode& endpoint,
                   std::vector<std::pair<int16_t, int16_t>>& blocked_positions,
                   std::vector<GPoint3D>& new_route);
  void convertToMazerouteNet(int netID);
  void setupHeap(int netID, int edgeID, Maze2DScratch& scratch);
  int copyGrids(const std::vector<TreeNode>& treenodes,
                int n1,
                int n2,
                const std::vector<TreeEdge>& treeedges,
                int edge_n1n2,
                std::vector<int>& gridsX_n1n2,
                std::vector<int>& gridsY_n1n2);
  bool updateRouteType1(int net_id,
                        const std::vector<TreeNode>& treenodes,
                        int n1,
                        int A1,
                        int A2,
                        int E1x,
                        int E1y,
                        std::vector<TreeEdge>& treeedges,
                        int edge_n1A1,
                        int edge_n1A2);
  bool updateRouteType2(int net_id,
                        const std::vector<TreeNode>& treenodes,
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
                        int edge_C1C2);
  void reInitTree(int netID);

  // maze3D functions
  int getMazeRouteCost3D(int net_id,
                         int from_layer,
                         int to_layer,
                         int from_x,
                         int from_y,
                         int to_x,
                         int to_y,
                         bool is_via);
  void mazeRouteMSMDOrder3D(int expand, int ripupTHlb, int ripupTHub);
  Maze3DNetEnvelope computeMaze3DNetEnvelope(const StTree& tree,
                                             int expand,
                                             int ripupTHlb,
                                             int ripupTHub) const;
  Maze3DDag buildMaze3DDag(const std::vector<int>& active,
                           int w_start,
                           int w_len,
                           int expand,
                           int ripupTHlb,
                           int ripupTHub) const;
  static constexpr int kMaze3DWindowSize = 16384;
  // Each parallel call invalidates 3D overflow totals and forces a full
  // rebuild, so small incremental repair calls stay serial below this count.
  static constexpr int kMinParallelMaze3DNets = 512;
  static constexpr size_t kMaxRetainedScratchCells = 65536;
  struct Maze3DParallelContext;
  void initMaze3DScratch(Maze3DScratch& scratch) const;
  bool shouldSkipMaze3DNet(const FrNet* net) const;
  bool tryMazeRoute3DParallel(int endIND,
                              int expand,
                              int ripupTHlb,
                              int ripupTHub,
                              int max_reroute_iter,
                              const Maze3DViaCosts& via_costs,
                              int& recovered_nets);
  void rollbackMaze3DWindow(const std::vector<int>& active,
                            int w_start,
                            int w_len,
                            const Maze3DParallelContext& ctx,
                            std::vector<StTree>& saved_trees,
                            const std::vector<uint8_t>& net_started);
  void rollbackMaze3DFrom(const std::vector<int>& active,
                          int w_start,
                          int from_idx,
                          int w_len,
                          const Maze3DParallelContext& ctx,
                          std::vector<StTree>& saved_trees,
                          const std::vector<uint8_t>& net_started);
  int commitMaze3DPrefix(int count,
                         const Maze3DParallelContext& ctx,
                         const std::vector<uint8_t>& net_recovered);
  int runMaze3DWindow(const std::vector<int>& active,
                      Maze3DParallelContext& ctx);
  // Routes windows via a spatial dependency DAG and replays 2D updates in net
  // order. Commits completed prefixes on escape and rethrows worker errors.
  int runMaze3DParallel(const std::vector<int>& active,
                        int expand,
                        int ripupTHlb,
                        int ripupTHub,
                        int max_reroute_iter,
                        const Maze3DViaCosts& via_costs,
                        std::vector<Maze3DScratch>& scratches,
                        int window_size = kMaze3DWindowSize);
  void rollbackMaze3DUpdates(std::span<const PendingGraphUpdate> updates);
  Maze3DViaCosts computeMaze3DViaCosts();
  bool mazeRouteNet3D(int netID,
                      int expand,
                      int ripupTHlb,
                      int ripupTHub,
                      int max_reroute_iter,
                      const Maze3DViaCosts& via_costs,
                      Maze3DScratch& scratch);
  bool canRunMaze3D(int overflow_2d) const;
  void addNeighborPoints(int netID,
                         int n1,
                         int n2,
                         bool is_src,
                         Maze3DScratch& scratch);
  void setupHeap3D(int netID, int edgeID, Maze3DScratch& scratch);
  void newUpdateNodeLayers(std::vector<TreeNode>& treenodes,
                           int edgeID,
                           int n1,
                           int lastL);
  int copyGrids3D(std::vector<TreeNode>& treenodes,
                  int n1,
                  int n2,
                  std::vector<TreeEdge>& treeedges,
                  int edge_n1n2,
                  std::vector<GPoint3D>& grids_n1n2);
  void updateRouteType13D(int netID,
                          std::vector<TreeNode>& treenodes,
                          int n1,
                          int A1,
                          int A2,
                          int E1x,
                          int E1y,
                          std::vector<TreeEdge>& treeedges,
                          int edge_n1A1,
                          int edge_n1A2);
  void updateRouteType23D(int netID,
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
                          int edge_C1C2);

  // rsmt functions
  void copyStTree(int ind, const stt::Tree& rsmt);
  void gen_brk_RSMT(bool congestionDriven, bool reRoute, bool noADJ);
  void buildFluteTree(int netID,
                      bool congestionDriven,
                      bool noADJ,
                      stt::Tree& tree);
  void fluteNormal(int netID,
                   const std::vector<int>& x,
                   const std::vector<int>& y,
                   int acc,
                   float coeffV,
                   stt::Tree& t);
  void fluteCongest(int netID,
                    const std::vector<int>& x,
                    const std::vector<int>& y,
                    int acc,
                    float coeffV,
                    stt::Tree& t);
  float coeffADJ(int netID);
  bool HTreeSuite(int netID);
  bool VTreeSuite(int netID);
  bool netCongestion(int netID);

  // route functions
  // Initial L routing estimates all nets before choosing any paths.
  // These helpers and netCongestion() run before topology changes, on edges
  // ordered by copyStTree() so that nodes[n1].x <= nodes[n2].x.
  void initialRouteLAll();
  void estimateOneEdge(int netID, const TreeEdge& treeedge);
  void routeEdgeLFirstTime(int netID, TreeEdge& treeedge);

  void newrouteL(int netID, RouteType ripuptype, bool viaGuided);
  void newrouteZ(int netID, int threshold);
  void newrouteZ_edge(int netID, int edgeID);
  void newrouteLAll(bool firstTime, bool viaGuided);
  void newrouteZAll(int threshold);
  void routeMonotonicAll(int threshold, int expand, float logis_cof);
  void spiralRouteAll();
  void newrouteLInMaze(int netID);
  void spiralRoute(int netID, int edgeID);
  void routeMonotonic(int netID,
                      int edgeID,
                      multi_array<double, 2>& d1,
                      multi_array<double, 2>& d2,
                      int threshold,
                      int enlarge);

  // ripup functions
  void newRipup(const TreeEdge* treeedge,
                int x1,
                int y1,
                int x2,
                int y2,
                int netID);

  bool newRipupCheck(const TreeEdge* treeedge,
                     int x1,
                     int y1,
                     int x2,
                     int y2,
                     int ripup_threshold,
                     float critical_slack,
                     int netID,
                     int edgeID);

  bool newRipupCongestedL(const TreeEdge* treeedge,
                          std::vector<TreeNode>& treenodes,
                          int x1,
                          int y1,
                          int x2,
                          int y2,
                          int deg,
                          int netID);
  bool newRipup3DType3(int netID,
                       int edgeID,
                       std::vector<PendingGraphUpdate>* pending_updates
                       = nullptr);
  void newRipupNet(int netID);
  void releaseNetResources(int netID);

  // utility functions
  void setTreeNodesVariables(int netID,
                             std::unordered_map<uint32_t, int>& coord_map);
  int splitEdge(std::vector<TreeEdge>& treeedges,
                std::vector<TreeNode>& treenodes,
                int n1,
                int n2,
                int edge_n1n2);
  void printEdge(int netID, int edgeID);
  void ConvertToFull3DType2();
  void fillVIA();
  void ensurePinCoverage();
  void getViaStackRange(int netID,
                        int nodeID,
                        int16_t& bot_pin_l,
                        int16_t& top_pin_l);
  int threeDVIA();
  struct LayerAssignScratch
  {
    std::vector<int64_t> grid_d;
    std::vector<int> via_link;
    std::vector<int> layer_grid;
    std::vector<int> wire_cost;
    std::array<std::vector<int>, 3> res_via_cost;
    int res_via_layers = 0;
  };
  static void propagateViaLinear(int n_layers, int step, int64_t* d, int* vl);
  void initResViaTables(LayerAssignScratch& scratch);
  void fixEdgeAssignment(int& net_layer,
                         const multi_array<Edge3D, 3>& edges_3D,
                         int x,
                         int y,
                         int k,
                         int l,
                         bool horizontal,
                         int& best_cost,
                         std::vector<int>& layer_grid,
                         int net_cost);
  void assignEdge(int netID,
                  int edgeID,
                  bool processDIR,
                  LayerAssignScratch* s = nullptr);
  void recoverEdge(int netID,
                   int edgeID,
                   std::vector<PendingGraphUpdate>* pending_updates = nullptr);
  void layerAssignmentV4();
  void netpinOrderInc();
  void checkRoute3D();
  void StNetOrder();
  float CalculatePartialSlack();
  float getNetSlack(odb::dbNet* net);

  // Resistance-aware related functions
  float getWireResistance(int layer, int length, FrNet* net);
  float getViaResistance(int from_layer, int to_layer);
  int getWireCost(int layer, int length, FrNet* net);
  int getViaCost(int from_layer, int to_layer);
  float getResAwareScore(FrNet* net);
  void updateWorstMetrics(FrNet* net);
  void resetWorstMetrics();

  /**
   * @brief Validates the routing of edges for a specified net.
   *
   * Checks various aspects of the routing, including edge lengths,
   * grid positions, and the distances between routing points. Warnings are
   * logged if verbose_ is set.
   *
   * @param netID The ID of the net to be validated.
   *
   * @returns true if any issues are detected in the routing. Else, false.
   */
  bool checkRoute2DTree(int netID);
  void removeLoops();
  void netedgeOrderDec(int netID, std::vector<OrderNetEdge>& net_eo);
  void printTree2D(int netID);
  void printEdge2D(int netID, int edgeID);
  void printEdge3D(int netID, int edgeID);
  void printTree3D(int netID);
  void check2DEdgesUsage();
  /**
   * @brief Compares edges used by routing and usage in h/v edges of the routing
   * graph.
   *
   * Performs a full comparison between edges used by routing and
   * usage in the h/v edges of the routing graph.
   * Somewhat expensive but helpful for finding usage errors.
   */
  void verify2DEdgesUsage();
  /**
   * @brief Compares edges used by routing and usage in h/v edges of the routing
   * graph.
   *
   * Perfmorms a full comparison between edges used by routing and
   * usage in the h/v edges of the routing graph.
   * Somewhat expensive but helpful for finding usage errors.
   */
  void verify3DEdgesUsage();
  void layerAssignment();
  void copyBR();
  void copyRS();
  void freeRR();
  std::vector<int> getMazeRouteNetOrder(bool ordering, float& slack_th);
  bool hasNonSoftNdrNets() const;
  int resolveSnapshotExecutionThreads(int work_items) const;
  int resolveSnapshotWaveSize(int available_batch_count) const;
  int resolveSnapshotBaseBatchSize(int net_count) const;
  bool useSnapshotBatchRouting(int net_count) const;
  int resolveSnapshotBatchIterationLimit(int net_count) const;
  bool useSnapshotBatchRoutingForIteration(int iter, int net_count) const;
  int resolveSnapshotNetsForBatch(int iter, int net_count) const;
  std::unique_ptr<FastRouteCore> buildSnapshotBatchWorker() const;
  void syncSnapshotBatchWorker(const FastRouteCore& snapshot,
                               const std::vector<int>& batch_net_ids);
  void applySnapshotBatchRoute(int net_id, StTree&& sttree);
  void updatePlanarNetUsage(const StTree& sttree, FrNet* net, int edge_cost);
  void resetSnapshotBatchStats();

  // Timing data collected during run(), reported via reportRunMetrics().
  struct RunTimings
  {
    double total = 0.0;
    double initial_rsmt = 0.0;
    double route_l = 0.0;
    double congestion_rsmt = 0.0;
    double new_route_l = 0.0;
    double spiral = 0.0;
    double route_z = 0.0;
    double monotonic = 0.0;
    double overflow_iterations = 0.0;
    double finalization = 0.0;
  };
  void reportRunMetrics(const RunTimings& timings,
                        int num_vias,
                        int final_length);

  // Returns true if the overflow loop should break due to snapshot
  // convergence patience being exhausted.
  bool checkSnapshotConvergence(int past_cong,
                                int& bmfl,
                                int& bwcnt,
                                int iter,
                                int snapshot_batch_count_before);
  int edgeShift(stt::Tree& t, int net);
  int edgeShiftNew(stt::Tree& t, int net);

  void steinerTreeVisualization(const stt::Tree& stree, FrNet* net);
  void StTreeVisualization(const StTree& stree,
                           FrNet* net,
                           bool is3DVisualization);
  int netCount() const { return nets_.size(); }

  using Tile = std::tuple<int, int, int>;

  static constexpr int BIG_INT = 1e9;  // big integer used as infinity
  static const int HCOST = 5000;
  // Overflow an NDR net is charged, in its routing cost, per track it would
  // miss on an edge where it fits no single layer.
  static constexpr int kNdrDeficitCost = 100;

  // Snapshot-batched routing constants.
  // Nets are partitioned into batches and routed in parallel waves against
  // a frozen graph snapshot.  The user-supplied snapshot_batched_width_
  // controls the maximum batches per wave (independent of thread count) and
  // gates the minimum routable net count (2 * width) needed to attempt
  // batching.
  //
  // kSnapshotLowOverflowForSerialCleanup /
  // kSnapshotLowMaxOverflowForSerialCleanup:
  //   overflow thresholds below which batching is disabled for the run,
  //   because the design is already near-converged.
  // kSnapshotCleanupPatience: how many non-improving iterations to tolerate
  //   in the snapshot cleanup phase before breaking.
  static constexpr int kSnapshotLowOverflowForSerialCleanup = 1500;
  static constexpr int kSnapshotLowMaxOverflowForSerialCleanup = 32;
  static constexpr int kSnapshotCleanupPatience = 12;

  int max_degree_;
  std::vector<int> cap_per_layer_;
  std::vector<int> usage_per_layer_;
  std::vector<int> overflow_per_layer_;
  std::vector<int> max_h_overflow_;
  std::vector<int> max_v_overflow_;
  odb::dbDatabase* db_;
  int overflow_iterations_;
  int congestion_report_iter_step_;
  std::string congestion_file_name_;
  std::vector<odb::dbTechLayerDir> layer_directions_;
  std::vector<odb::dbTechLayer*> db_layers_;
  double dbu_per_micron_ = 0.0;
  std::vector<float> layer_res_per_micron_;
  int num_threads_;
  // When false, nets_ contains borrowed pointers from a parent
  // FastRouteCore (snapshot-batch workers).  Workers must not outlive
  // the parent's nets_ lifetime.
  bool owns_nets_;
  int snapshot_batched_width_;
  int x_range_;
  int y_range_;

  bool en_estimate_parasitics_ = false;
  bool resistance_aware_ = false;
  bool enable_resistance_aware_ = false;
  // Dump the res-aware priority list (debug GRT resAware) only once per run.
  bool res_aware_logged_ = false;
  bool is_3d_step_ = false;
  bool is_incremental_grt_ = false;
  float worst_slack_ = std::numeric_limits<float>::max();
  float worst_net_resistance_ = 0;
  int worst_net_length_ = 0;
  int worst_fanout_ = 0;
  int num_adjust_;
  int v_capacity_;
  int h_capacity_;
  int x_grid_;
  int y_grid_;
  // GCells whose reported usage changed since the last odb refresh, with a
  // per-tile flag alongside so the list dedupes without a hash lookup.
  std::vector<odb::Point> congestion_dirty_tiles_;
  std::vector<bool> congestion_tile_marked_;
  int x_grid_max_;
  int y_grid_max_;
  int x_corner_;
  int y_corner_;
  int tile_size_;
  int enlarge_;
  int costheight_;
  int ahth_;
  int num_layers_;
  int total_overflow_;  // total # overflow
  bool has_2D_overflow_;
  int grid_hv_;
  bool verbose_;
  bool allow_congestion_ = false;
  bool congestion_only_ = false;
  float critical_nets_percentage_;
  float res_aware_nets_percentage_ = 15;
  bool is_fixed_nets_percentage_ = false;
  static constexpr float kInitialResAwareNetsPercentage = 15.0f;
  static constexpr float kMidResAwareNetsPercentage = 30.0f;
  static constexpr float kFinalResAwareNetsPercentage = 100.0f;
  int via_cost_;
  int mazeedge_threshold_;
  float v_capacity_lb_;
  float h_capacity_lb_;
  bool regular_x_;
  bool regular_y_;

  std::vector<int16_t> v_capacity_3D_;
  std::vector<int16_t> h_capacity_3D_;
  std::vector<int16_t> last_col_v_capacity_3D_;
  std::vector<int16_t> last_row_h_capacity_3D_;
  std::vector<double> cost_hvh_;       // Horizontal first Z
  std::vector<double> cost_vhv_;       // Vertical first Z
  std::vector<double> cost_h_;         // Horizontal segment cost
  std::vector<double> cost_v_;         // Vertical segment cost
  std::vector<double> cost_lr_;        // Left and right boundary cost
  std::vector<double> cost_tb_;        // Top and bottom boundary cost
  std::vector<double> cost_hvh_test_;  // Vertical first Z
  std::vector<double> cost_v_test_;    // Vertical segment cost
  std::vector<double> cost_tb_test_;   // Top and bottom boundary cost
  std::vector<double> h_cost_table_;
  std::vector<double> v_cost_table_;
  std::vector<int> xcor_;
  std::vector<int> ycor_;
  std::vector<int> dcor_;

  std::vector<FrNet*> nets_;
  std::unordered_map<odb::dbNet*, int> db_net_id_map_;  // db net -> net id
  // the copy of xs for nets, used for second FLUTE
  std::vector<std::vector<int>> gxs_;
  // the copy of xs for nets, used for second FLUTE
  std::vector<std::vector<int>> gys_;
  // the copy of vertical sequence for nets, used for second FLUTE
  std::vector<std::vector<int>> gs_;
  std::vector<OrderNetPin> tree_order_pv_;
  std::vector<OrderTree> tree_order_cong_;

  Graph2D graph2d_;
  multi_array<Edge3D, 3> h_edges_3D_;  // The way it is indexed is (Layer, Y, X)
  multi_array<Edge3D, 3> v_edges_3D_;  // The way it is indexed is (Layer, Y, X)
  bool overflow_3d_valid_ = false;
  OverflowAccumulator h_overflow_3d_;
  OverflowAccumulator v_overflow_3d_;

  std::vector<StTree> sttrees_;  // the Steiner trees
  std::vector<StTree> sttrees_bk_;

  utl::ServiceRegistry* service_registry_;
  utl::Logger* logger_;
  stt::SteinerTreeBuilder* stt_builder_;
  sta::dbSta* sta_;

  std::unique_ptr<DebugSetting> debug_;

  std::unordered_map<Tile, interval_set<int>, boost::hash<Tile>>
      vertical_blocked_intervals_;
  std::unordered_map<Tile, interval_set<int>, boost::hash<Tile>>
      horizontal_blocked_intervals_;

  std::vector<int> net_ids_;

  // Maze 3D scratch buffers (bundled so worker-local instances can be created
  // for parallel 3D maze routing).
  Maze3DScratch maze_3d_scratch_;
  double snapshot_batch_sync_time_ = 0.0;
  double snapshot_batch_route_time_ = 0.0;
  double snapshot_batch_apply_time_ = 0.0;
  int snapshot_batch_count_ = 0;
  int snapshot_batch_net_count_ = 0;
  int snapshot_batch_wave_count_ = 0;
  bool snapshot_batch_disabled_for_run_ = false;
  bool snapshot_cleanup_active_ = false;
  bool has_non_soft_ndr_nets_ = false;
  int detour_penalty_;
  int last_maze3d_rollbacks_ = 0;
};

extern const char* getNetName(odb::dbNet* db_net);

}  // namespace grt
