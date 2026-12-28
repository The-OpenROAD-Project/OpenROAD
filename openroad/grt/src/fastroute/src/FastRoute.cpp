// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "FastRoute.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <queue>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AbstractFastRouteRenderer.h"
#include "DataType.h"
#include "grt/GRoute.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"
#include "utl/timer.h"

namespace grt {

using utl::DebugScopedTimer;
using utl::GRT;

namespace {

// Append segment to route unless net_segs already has it. Vias match in
// either layer order. Wires already match in either direction, because the
// GSegment constructor orders their x and y.
void addSegment(const GSegment& segment,
                std::unordered_set<GSegment, GSegmentHash>& net_segs,
                GRoute& route)
{
  GSegment key = segment;
  if (key.isVia() && key.init_layer > key.final_layer) {
    std::swap(key.init_layer, key.final_layer);
  }
  if (net_segs.insert(key).second) {
    route.push_back(segment);
  }
}

// Record `new_layer` as the latest pseudo-layer seen at (x, y). If a
// previously recorded layer there differs by exactly one cut layer, emit a
// bridging via segment (deduplicating against net_segs). Used by both
// getPlanarRoute and get3DRoute to close implicit-via gaps at Steiner
// branch points where two edges meet on different pseudo-layers. Wider
// gaps are intentionally skipped: the intermediate via stack is already
// in place from a previously processed edge, and a single multi-cut-layer
// GSegment would be rejected downstream by the route writer.
void recordLayerAndBridge(
    int x,
    int y,
    int new_layer,
    bool is_3d_route,
    std::map<std::pair<int, int>, int>& point_pseudo_layer,
    std::unordered_set<GSegment, GSegmentHash>& net_segs,
    GRoute& route)
{
  const auto pt = std::make_pair(x, y);
  auto it = point_pseudo_layer.find(pt);
  if (it != point_pseudo_layer.end() && std::abs(it->second - new_layer) == 1) {
    const int lo = std::min(it->second, new_layer);
    const int hi = std::max(it->second, new_layer);
    GSegment bridge_via(x, y, lo + 1, x, y, hi + 1);
    if (is_3d_route) {
      bridge_via.setIs3DRoute(true);
    }
    addSegment(bridge_via, net_segs, route);
  }
  point_pseudo_layer[pt] = new_layer;
}

}  // namespace

FastRouteCore::FastRouteCore(odb::dbDatabase* db,
                             utl::Logger* log,
                             utl::ServiceRegistry* service_registry,
                             stt::SteinerTreeBuilder* stt_builder,
                             sta::dbSta* sta)
    : max_degree_(0),
      db_(db),
      overflow_iterations_(0),
      congestion_report_iter_step_(0),
      num_threads_(1),
      owns_nets_(true),
      snapshot_batched_width_(0),
      x_range_(0),
      y_range_(0),
      worst_fanout_(0),
      num_adjust_(0),
      v_capacity_(0),
      h_capacity_(0),
      x_grid_(0),
      y_grid_(0),
      x_grid_max_(0),
      y_grid_max_(0),
      x_corner_(0),
      y_corner_(0),
      tile_size_(0),
      enlarge_(0),
      costheight_(0),
      ahth_(0),
      num_layers_(0),
      total_overflow_(0),
      has_2D_overflow_(false),
      grid_hv_(0),
      verbose_(false),
      critical_nets_percentage_(10),
      via_cost_(0),
      mazeedge_threshold_(0),
      v_capacity_lb_(0),
      h_capacity_lb_(0),
      regular_x_(false),
      regular_y_(false),
      service_registry_(service_registry),
      logger_(log),
      stt_builder_(stt_builder),
      sta_(sta),
      debug_(new DebugSetting()),
      detour_penalty_(0)
{
  graph2d_.setUsedGridCallbacks(
      [this](int x, int y, EdgeDirection direction, bool added) {
        updateUsedGrid3D(x, y, direction, added);
      },
      [this]() { invalidateOverflow3D(); });
}

FastRouteCore::~FastRouteCore()
{
  clearNets();
}

void FastRouteCore::clear()
{
  clearNets();

  num_adjust_ = 0;
  v_capacity_ = 0;
  h_capacity_ = 0;
  total_overflow_ = 0;
  has_2D_overflow_ = false;

  graph2d_.clear();

  gxs_.clear();
  gys_.clear();
  gs_.clear();

  tree_order_pv_.clear();
  tree_order_cong_.clear();

  h_edges_3D_.resize(boost::extents[0][0][0]);
  v_edges_3D_.resize(boost::extents[0][0][0]);

  parent_x1_.resize(boost::extents[0][0]);
  parent_y1_.resize(boost::extents[0][0]);
  parent_x3_.resize(boost::extents[0][0]);
  parent_y3_.resize(boost::extents[0][0]);

  xcor_.clear();
  ycor_.clear();
  dcor_.clear();

  hv_.resize(boost::extents[0][0]);
  hyper_v_.resize(boost::extents[0][0]);
  hyper_h_.resize(boost::extents[0][0]);
  corr_edge_.resize(boost::extents[0][0]);

  in_region_.resize(boost::extents[0][0]);
  pop_heap2_2D_.clear();

  v_capacity_3D_.clear();
  h_capacity_3D_.clear();

  cost_hvh_.clear();
  cost_vhv_.clear();
  cost_h_.clear();
  cost_v_.clear();
  cost_lr_.clear();
  cost_tb_.clear();
  cost_hvh_test_.clear();
  cost_v_test_.clear();
  cost_tb_test_.clear();

  vertical_blocked_intervals_.clear();
  horizontal_blocked_intervals_.clear();

  detour_penalty_ = 0;
  resetSnapshotBatchStats();
}

void FastRouteCore::resetSnapshotBatchStats()
{
  snapshot_batch_sync_time_ = 0.0;
  snapshot_batch_route_time_ = 0.0;
  snapshot_batch_apply_time_ = 0.0;
  snapshot_batch_count_ = 0;
  snapshot_batch_net_count_ = 0;
  snapshot_batch_wave_count_ = 0;
  snapshot_batch_disabled_for_run_ = false;
  snapshot_cleanup_active_ = false;
  has_non_soft_ndr_nets_ = false;
}

void FastRouteCore::reportRunMetrics(const RunTimings& timings,
                                     const int num_vias,
                                     const int final_length)
{
  if (verbose_) {
    logger_->info(GRT, 111, "Final number of vias: {}", num_vias);
    logger_->info(
        GRT, 112, "Final usage 3D: {}", (final_length + 3 * num_vias));
  }
  if (snapshot_batch_count_ > 0) {
    debugPrint(logger_,
               GRT,
               "timer",
               1,
               "Snapshot batch totals: sync {} route {} apply {} waves {} "
               "batches {} nets {}.",
               snapshot_batch_sync_time_,
               snapshot_batch_route_time_,
               snapshot_batch_apply_time_,
               snapshot_batch_wave_count_,
               snapshot_batch_count_,
               snapshot_batch_net_count_);
  }
  // An incremental run reroutes only the dirty nets, so its numbers do not
  // describe the design. The design via count is reported by GlobalRouter.
  if (is_incremental_grt_) {
    return;
  }
  logger_->metric("global_route__fastroute__run_s", timings.total);
  logger_->metric("global_route__fastroute__initial_rsmt_s",
                  timings.initial_rsmt);
  logger_->metric("global_route__fastroute__route_l_s", timings.route_l);
  logger_->metric("global_route__fastroute__congestion_rsmt_s",
                  timings.congestion_rsmt);
  logger_->metric("global_route__fastroute__new_route_l_s",
                  timings.new_route_l);
  logger_->metric("global_route__fastroute__spiral_s", timings.spiral);
  logger_->metric("global_route__fastroute__route_z_s", timings.route_z);
  logger_->metric("global_route__fastroute__monotonic_s", timings.monotonic);
  logger_->metric("global_route__fastroute__overflow_iterations_s",
                  timings.overflow_iterations);
  logger_->metric("global_route__fastroute__finalization_s",
                  timings.finalization);
  logger_->metric("global_route__fastroute__snapshot_batch_route_s",
                  snapshot_batch_route_time_);
  logger_->metric("global_route__fastroute__snapshot_batch_apply_s",
                  snapshot_batch_apply_time_);
  logger_->metric("global_route__fastroute__snapshot_batch_sync_s",
                  snapshot_batch_sync_time_);
  logger_->metric("global_route__fastroute__snapshot_batch_count",
                  snapshot_batch_count_);
  logger_->metric("global_route__fastroute__snapshot_batch_nets",
                  snapshot_batch_net_count_);
  logger_->metric("global_route__fastroute__snapshot_batch_wave_count",
                  snapshot_batch_wave_count_);
}

bool FastRouteCore::checkSnapshotConvergence(
    const int past_cong,
    int& bmfl,
    int& bwcnt,
    const int iter,
    const int snapshot_batch_count_before)
{
  snapshot_cleanup_active_
      = snapshot_cleanup_active_
        || snapshot_batch_count_ > snapshot_batch_count_before;

  if (snapshot_cleanup_active_ && past_cong < bmfl) {
    copyRS();
    bmfl = past_cong;
    bwcnt = 0;
  }

  if (snapshot_cleanup_active_
      && iter > resolveSnapshotBatchIterationLimit(net_ids_.size())) {
    if (past_cong >= bmfl) {
      bwcnt++;
    }
    return bwcnt > kSnapshotCleanupPatience;
  }

  return false;
}

void FastRouteCore::clearNets()
{
  if (!sttrees_.empty()) {
    sttrees_.clear();
  }

  if (owns_nets_) {
    for (FrNet* net : nets_) {
      delete net;
    }
  }
  nets_.clear();
  net_ids_.clear();
  db_net_id_map_.clear();
}

void FastRouteCore::setGridsAndLayers(int x, int y, int nLayers)
{
  x_grid_ = x;
  y_grid_ = y;
  num_layers_ = nLayers;
  layer_directions_.resize(num_layers_);
  x_range_ = x_grid_;
  y_range_ = y_grid_;

  v_capacity_3D_.resize(num_layers_);
  h_capacity_3D_.resize(num_layers_);
  last_col_v_capacity_3D_.resize(num_layers_);
  last_row_h_capacity_3D_.resize(num_layers_);

  for (int i = 0; i < num_layers_; i++) {
    v_capacity_3D_[i] = 0;
    h_capacity_3D_[i] = 0;
    last_col_v_capacity_3D_[i] = 0;
    last_row_h_capacity_3D_[i] = 0;
  }

  hv_.resize(boost::extents[y_range_][x_range_]);
  hyper_v_.resize(boost::extents[y_range_][x_range_]);
  hyper_h_.resize(boost::extents[y_range_][x_range_]);
  corr_edge_.resize(boost::extents[y_range_][x_range_]);

  in_region_.resize(boost::extents[y_range_][x_range_]);

  cost_hvh_.resize(x_range_);  // Horizontal first Z
  cost_vhv_.resize(y_range_);  // Vertical first Z
  cost_h_.resize(y_range_);    // Horizontal segment cost
  cost_v_.resize(x_range_);    // Vertical segment cost
  cost_lr_.resize(y_range_);   // Left and right boundary cost
  cost_tb_.resize(x_range_);   // Top and bottom boundary cost

  cost_hvh_test_.resize(x_range_);  // Horizontal first Z
  cost_v_test_.resize(x_range_);    // Vertical segment cost
  cost_tb_test_.resize(x_range_);   // Top and bottom boundary cost

  // maze2D variables
  int64 total_size = static_cast<int64>(y_grid_) * x_range_;
  pop_heap2_2D_.resize(total_size, false);

  // The heaps hold the search frontier only: setupHeap() clears them and
  // they grow as the maze needs, rather than to a GCell each up front.
  src_heap_2D_.clear();
  dest_heap_2D_.clear();

  d1_2D_.resize(boost::extents[y_range_][x_range_]);
  d2_2D_.resize(boost::extents[y_range_][x_range_]);

  // maze3D variables (scratch buffers are sized per-edge to the local routing
  // region inside mazeRouteMSMDOrder3D).
  grid_hv_ = x_grid_ * y_grid_;
  maze_3d_scratch_.num_layers = num_layers_;
}

void FastRouteCore::addVCapacity(int16_t verticalCapacity, int layer)
{
  v_capacity_3D_[layer - 1] = verticalCapacity;
  v_capacity_ += v_capacity_3D_[layer - 1];
}

void FastRouteCore::addHCapacity(int16_t horizontalCapacity, int layer)
{
  h_capacity_3D_[layer - 1] = horizontalCapacity;
  h_capacity_ += h_capacity_3D_[layer - 1];
}

void FastRouteCore::setLowerLeft(int x, int y)
{
  x_corner_ = x;
  y_corner_ = y;
}

void FastRouteCore::setTileSize(int size)
{
  tile_size_ = size;
}

void FastRouteCore::addLayerDirection(int layer_idx,
                                      const odb::dbTechLayerDir& direction)
{
  layer_directions_[layer_idx] = direction;
}

FrNet* FastRouteCore::addNet(odb::dbNet* db_net,
                             bool is_clock,
                             bool is_local,
                             int driver_idx,
                             int8_t cost,
                             int min_layer,
                             int max_layer,
                             float slack,
                             std::vector<int8_t>* edge_cost_per_layer,
                             bool routed)
{
  int netID;
  bool exists;
  FrNet* net;
  getNetId(db_net, netID, exists);
  if (exists) {
    net = nets_[netID];
    clearNetRoute(netID);
  } else {
    net = new FrNet;
    nets_.push_back(net);
    netID = nets_.size() - 1;
    db_net_id_map_[db_net] = netID;
    // At most (2*num_pins-2) nodes -> (2*num_pins-3) tree edges for a net.
    sttrees_.emplace_back();
    gxs_.emplace_back();
    gys_.emplace_back();
    gs_.emplace_back();
  }
  net->reset(db_net,
             is_clock,
             driver_idx,
             cost,
             min_layer,
             max_layer,
             slack,
             edge_cost_per_layer);
  // Don't add local nets to the list of ids that will be routed. It is only
  // necessary to add them to make mergeNet work with local nets.
  if (!is_local && !routed) {
    net_ids_.push_back(netID);
  }

  return net;
}

void FastRouteCore::deleteNet(odb::dbNet* db_net)
{
  const int net_id = db_net_id_map_[db_net];
  FrNet* delete_net = nets_[net_id];
  nets_[net_id] = nullptr;
  delete delete_net;
  db_net_id_map_.erase(db_net);
}

void FastRouteCore::removeNet(odb::dbNet* db_net)
{
  if (db_net_id_map_.find(db_net) != db_net_id_map_.end()) {
    const int net_id = db_net_id_map_[db_net];
    clearNetRoute(net_id);
    deleteNet(db_net);
  }
}

void FastRouteCore::mergeNet(odb::dbNet* removed_net, odb::dbNet* preserved_net)
{
  if (db_net_id_map_.find(removed_net) != db_net_id_map_.end()) {
    const int removed_net_id = db_net_id_map_[removed_net];
    auto& removed_nodes = sttrees_[removed_net_id].nodes;
    auto& removed_edges = sttrees_[removed_net_id].edges;

    if (db_net_id_map_.find(preserved_net) != db_net_id_map_.end()) {
      const int preserved_net_id = db_net_id_map_[preserved_net];
      sttrees_[preserved_net_id].num_terminals
          += sttrees_[removed_net_id].num_terminals;
      auto& preserved_nodes = sttrees_[preserved_net_id].nodes;
      auto& preserved_edges = sttrees_[preserved_net_id].edges;

      preserved_nodes.insert(
          preserved_nodes.end(), removed_nodes.begin(), removed_nodes.end());
      preserved_edges.insert(
          preserved_edges.end(), removed_edges.begin(), removed_edges.end());
    } else {
      logger_->error(
          utl::GRT,
          13,
          "Net {} is not present in FastRouteCore structures when trying to "
          "merge with net {}",
          preserved_net->getName(),
          removed_net->getName());
    }

    removed_nodes.clear();
    removed_edges.clear();
    deleteNet(removed_net);
  }
}

void FastRouteCore::clearNetRoute(odb::dbNet* db_net)
{
  if (db_net_id_map_.find(db_net) != db_net_id_map_.end()) {
    const int net_id = db_net_id_map_[db_net];
    clearNetRoute(net_id);
  }
}

void FastRouteCore::getNetId(odb::dbNet* db_net, int& net_id, bool& exists)
{
  auto itr = db_net_id_map_.find(db_net);
  exists = itr != db_net_id_map_.end();
  net_id = exists ? itr->second : 0;
}

void FastRouteCore::clearNetRoute(const int netID)
{
  // clear used resources for the net route
  releaseNetResources(netID);

  // clear stree
  sttrees_[netID].nodes.clear();
  sttrees_[netID].edges.clear();
}

void FastRouteCore::clearNDRnets()
{
  graph2d_.clearNDRnets();
}

void FastRouteCore::initEdges()
{
  // allocate memory and initialize for edges
  graph2d_.init(x_grid_, y_grid_, num_layers_, logger_);

  init3DEdges();
}

void FastRouteCore::init3DEdges()
{
  invalidateOverflow3D();
  v_edges_3D_.resize(boost::extents[num_layers_][y_grid_][x_grid_]);
  h_edges_3D_.resize(boost::extents[num_layers_][y_grid_][x_grid_]);

  const size_t per_layer = static_cast<size_t>(y_grid_) * x_grid_;
  if (per_layer == 0) {
    return;
  }
  const int threads = std::max(1, num_threads_);
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
  for (int k = 0; k < num_layers_; k++) {
    std::fill_n(&h_edges_3D_[k][0][0], per_layer, Edge3D{});
    std::fill_n(&v_edges_3D_[k][0][0], per_layer, Edge3D{});
  }
}

void FastRouteCore::initLayerCapacities(const int layer,
                                        const bool horizontal,
                                        const std::vector<int>& line_caps)
{
  const int k = layer - 1;
  const int threads = std::max(1, num_threads_);
  if (horizontal) {
    if (x_grid_ <= 1 || y_grid_ <= 0) {
      return;
    }
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
    for (int x = 0; x < x_grid_ - 1; x++) {
      for (int y = 0; y < y_grid_; y++) {
        graph2d_.addCapH(x, y, line_caps[y]);
      }
    }
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
    for (int y = 0; y < y_grid_; y++) {
      const uint16_t cap = static_cast<uint16_t>(line_caps[y]);
      Edge3D* row = &h_edges_3D_[k][y][0];
      for (int x = 0; x < x_grid_ - 1; x++) {
        row[x].cap = cap;
      }
    }
  } else {
    if (y_grid_ <= 1 || x_grid_ <= 0) {
      return;
    }
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
    for (int x = 0; x < x_grid_; x++) {
      for (int y = 0; y < y_grid_ - 1; y++) {
        graph2d_.addCapV(x, y, line_caps[x]);
      }
    }
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
    for (int y = 0; y < y_grid_ - 1; y++) {
      Edge3D* row = &v_edges_3D_[k][y][0];
      for (int x = 0; x < x_grid_; x++) {
        row[x].cap = static_cast<uint16_t>(line_caps[x]);
      }
    }
  }
}

void FastRouteCore::release3DEdges()
{
  invalidateOverflow3D();
  h_edges_3D_.resize(boost::extents[0][0][0]);
  v_edges_3D_.resize(boost::extents[0][0][0]);
}

void FastRouteCore::invalidateOverflow3D()
{
  overflow_3d_valid_ = false;
  h_overflow_3d_ = {};
  v_overflow_3d_ = {};
}

void FastRouteCore::rebuildOverflow3D()
{
  h_overflow_3d_ = {};
  v_overflow_3d_ = {};
  for (int layer = 0; layer < num_layers_; layer++) {
    for (const auto& [x, y] : graph2d_.getUsedGridsH()) {
      const auto& edge = h_edges_3D_[layer][y][x];
      h_overflow_3d_.add(edge.usage, edge.cap);
    }
    for (const auto& [x, y] : graph2d_.getUsedGridsV()) {
      const auto& edge = v_edges_3D_[layer][y][x];
      v_overflow_3d_.add(edge.usage, edge.cap);
    }
  }
  overflow_3d_valid_ = true;
}

void FastRouteCore::updateUsedGrid3D(int x,
                                     int y,
                                     EdgeDirection direction,
                                     bool added)
{
  if (!overflow_3d_valid_) {
    return;
  }
  const bool horizontal = direction == EdgeDirection::Horizontal;
  const auto& edges = horizontal ? h_edges_3D_ : v_edges_3D_;
  auto& totals = horizontal ? h_overflow_3d_ : v_overflow_3d_;
  for (int layer = 0; layer < num_layers_; layer++) {
    const auto& edge = edges[layer][y][x];
    if (added) {
      totals.add(edge.usage, edge.cap);
    } else {
      totals.remove(edge.usage, edge.cap);
    }
  }
}

void FastRouteCore::updateEdge3DUsage(int x,
                                      int y,
                                      int layer,
                                      EdgeDirection direction,
                                      int delta)
{
  const bool horizontal = direction == EdgeDirection::Horizontal;
  auto& edge = horizontal ? h_edges_3D_[layer][y][x] : v_edges_3D_[layer][y][x];
  const auto old_usage = edge.usage;
  edge.usage += delta;
  markCongestionTile(x, y);
  if (overflow_3d_valid_ && old_usage != edge.usage
      && graph2d_.isUsedGrid(x, y, direction)) {
    auto& totals = horizontal ? h_overflow_3d_ : v_overflow_3d_;
    totals.remove(old_usage, edge.cap);
    totals.add(edge.usage, edge.cap);
  }
}

void FastRouteCore::applyUsageUpdate(
    const int x,
    const int y,
    const int layer,
    const EdgeDirection direction,
    FrNet* net,
    const int sign,
    std::vector<PendingGraphUpdate>* pending_updates)
{
  const int delta_3d = sign * net->getLayerEdgeCost(layer);
  const int delta_2d = sign * net->getEdgeCost();
  if (pending_updates != nullptr) {
    const bool vertical = direction == EdgeDirection::Vertical;
    auto& edge = vertical ? v_edges_3D_[layer][y][x] : h_edges_3D_[layer][y][x];
    edge.usage += delta_3d;
    pending_updates->push_back(PendingGraphUpdate{
        .vertical = vertical,
        .layer = static_cast<int16_t>(layer),
        .delta_3d = static_cast<int16_t>(delta_3d),
        .delta = static_cast<int16_t>(delta_2d),
        .x = static_cast<int16_t>(x),
        .y = static_cast<int16_t>(y),
        .net = net,
    });
    return;
  }
  if (direction == EdgeDirection::Vertical) {
    graph2d_.updateUsageV(x, y, net, delta_2d);
  } else {
    graph2d_.updateUsageH(x, y, net, delta_2d);
  }
  updateEdge3DUsage(x, y, layer, direction, delta_3d);
}

void FastRouteCore::rollbackMaze3DUpdates(
    const std::span<const PendingGraphUpdate> updates)
{
  for (const PendingGraphUpdate& update : std::views::reverse(updates)) {
    auto& edge = update.vertical
                     ? v_edges_3D_[update.layer][update.y][update.x]
                     : h_edges_3D_[update.layer][update.y][update.x];
    edge.usage -= update.delta_3d;
  }
}

void FastRouteCore::applyPendingGraphUpdates(
    const std::span<const PendingGraphUpdate> updates)
{
  const bool track_overflow = overflow_3d_valid_;
  if (track_overflow) {
    rollbackMaze3DUpdates(updates);
  }
  for (const PendingGraphUpdate& update : updates) {
    if (update.vertical) {
      graph2d_.updateUsageV(update.x, update.y, update.net, update.delta);
    } else {
      graph2d_.updateUsageH(update.x, update.y, update.net, update.delta);
    }
    if (track_overflow) {
      const EdgeDirection dir = update.vertical ? EdgeDirection::Vertical
                                                : EdgeDirection::Horizontal;
      updateEdge3DUsage(update.x, update.y, update.layer, dir, update.delta_3d);
    } else {
      markCongestionTile(update.x, update.y);
    }
  }
}

void FastRouteCore::setEdge3DCapacity(int x,
                                      int y,
                                      int layer,
                                      EdgeDirection direction,
                                      int cap)
{
  const bool horizontal = direction == EdgeDirection::Horizontal;
  auto& edge = horizontal ? h_edges_3D_[layer][y][x] : v_edges_3D_[layer][y][x];
  const auto old_cap = edge.cap;
  edge.cap = cap;
  if (overflow_3d_valid_ && old_cap != edge.cap
      && graph2d_.isUsedGrid(x, y, direction)) {
    auto& totals = horizontal ? h_overflow_3d_ : v_overflow_3d_;
    totals.remove(edge.usage, old_cap);
    totals.add(edge.usage, edge.cap);
  }
}

void FastRouteCore::initLowerBoundCapacities()
{
  const float LB = 0.9;
  v_capacity_lb_ = LB * v_capacity_;
  h_capacity_lb_ = LB * h_capacity_;
}

void FastRouteCore::setEdgeCapacity(int x1,
                                    int y1,
                                    int x2,
                                    int y2,
                                    int layer,
                                    int capacity)
{
  const int k = layer - 1;

  if (y1 == y2) {
    graph2d_.addCapH(x1, y1, capacity);
    setEdge3DCapacity(x1, y1, k, EdgeDirection::Horizontal, capacity);
  } else if (x1 == x2) {
    graph2d_.addCapV(x1, y1, capacity);
    setEdge3DCapacity(x1, y1, k, EdgeDirection::Vertical, capacity);
  }
}

// Useful to prevent NDR nets to be assigned to 3D edges with insufficient
// capacity. Need to be initialized after all the adjustments
void FastRouteCore::initEdgesCapacityPerLayer()
{
  graph2d_.initCap3D();

  for (int y = 0; y < y_grid_; y++) {
    for (int x = 0; x < x_grid_; x++) {
      for (int l = 0; l < num_layers_; l++) {
        if (x < x_grid_ - 1) {
          graph2d_.updateCap3D(
              x, y, l, EdgeDirection::Horizontal, h_edges_3D_[l][y][x].cap);
        }
        if (y < y_grid_ - 1) {
          graph2d_.updateCap3D(
              x, y, l, EdgeDirection::Vertical, v_edges_3D_[l][y][x].cap);
        }
      }
    }
  }
}

void FastRouteCore::clearEdgesCapacityPerLayer()
{
  graph2d_.clearCap3D();
}

void FastRouteCore::setNumAdjustments(int nAdjustments)
{
  num_adjust_ = nAdjustments;
}

void FastRouteCore::setMaxNetDegree(int deg)
{
  max_degree_ = deg;
}

void FastRouteCore::addAdjustment(int x1,
                                  int y1,
                                  int x2,
                                  int y2,
                                  int layer,
                                  uint16_t reducedCap,
                                  bool isReduce)
{
  const int k = layer - 1;

  if (y1 == y2) {
    // horizontal edge
    const int cap = h_edges_3D_[k][y1][x1].cap;
    int reduce;

    if (cap - reducedCap < 0) {
      if (isReduce) {
        if (verbose_) {
          logger_->warn(GRT,
                        113,
                        "Underflow in reduce: cap, reducedCap: {}, {}",
                        cap,
                        reducedCap);
        }
      }
      reduce = 0;
    } else {
      reduce = cap - reducedCap;
    }

    setEdge3DCapacity(x1, y1, k, EdgeDirection::Horizontal, reducedCap);

    if (!isReduce) {
      const int increase = reducedCap - cap;
      if (x1 < x_grid_ - 1) {
        graph2d_.addCapH(x1, y1, increase);
        graph2d_.addRedH(x1, y1, -increase);
      }
      int new_red_3D = h_edges_3D_[k][y1][x1].red - increase;
      h_edges_3D_[k][y1][x1].red = std::max(new_red_3D, 0);
    } else {
      h_edges_3D_[k][y1][x1].red += reduce;
    }

    if (x1 < x_grid_ - 1) {
      graph2d_.addCapH(x1, y1, -reduce);
      graph2d_.addRedH(x1, y1, reduce);
    }

  } else if (x1 == x2) {  // vertical edge
    const int cap = v_edges_3D_[k][y1][x1].cap;
    int reduce;

    if (cap - reducedCap < 0) {
      if (isReduce) {
        if (verbose_) {
          logger_->warn(GRT,
                        114,
                        "Underflow in reduce: cap, reducedCap: {}, {}",
                        cap,
                        reducedCap);
        }
      }
      reduce = 0;
    } else {
      reduce = cap - reducedCap;
    }

    setEdge3DCapacity(x1, y1, k, EdgeDirection::Vertical, reducedCap);

    if (!isReduce) {
      int increase = reducedCap - cap;
      if (y1 < y_grid_ - 1) {
        graph2d_.addCapV(x1, y1, increase);
        graph2d_.addRedV(x1, y1, -increase);
      }
      int new_red_3D = v_edges_3D_[k][y1][x1].red - increase;
      v_edges_3D_[k][y1][x1].red = std::max(new_red_3D, 0);
    } else {
      v_edges_3D_[k][y1][x1].red += reduce;
    }

    if (y1 < y_grid_ - 1) {
      graph2d_.addCapV(x1, y1, -reduce);
      graph2d_.addRedV(x1, y1, reduce);
    }
  }
}

void FastRouteCore::saveResourcesBeforeAdjustments()
{
  const int threads = std::max(1, num_threads_);
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
  for (int x = 0; x < x_grid_ - 1; x++) {
    for (int y = 0; y < y_grid_; y++) {
      graph2d_.saveResources(x, y, true);
    }
  }
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
  for (int x = 0; x < x_grid_; x++) {
    for (int y = 0; y < y_grid_ - 1; y++) {
      graph2d_.saveResources(x, y, false);
    }
  }
  if (x_grid_ <= 0 || y_grid_ <= 0) {
    return;
  }
#pragma omp parallel for num_threads(threads) if (threads > 1) schedule(static)
  for (int l = 0; l < num_layers_; l++) {
    for (int y = 0; y < y_grid_; y++) {
      Edge3D* h_row = &h_edges_3D_[l][y][0];
      for (int x = 0; x < x_grid_ - 1; x++) {
        h_row[x].real_cap = h_row[x].cap;
      }
    }
    for (int y = 0; y < y_grid_ - 1; y++) {
      Edge3D* v_row = &v_edges_3D_[l][y][0];
      for (int x = 0; x < x_grid_; x++) {
        v_row[x].real_cap = v_row[x].cap;
      }
    }
  }
}

void FastRouteCore::releaseResourcesOnInterval(
    int x,
    int y,
    int layer,
    bool is_horizontal,
    const interval<int>::type& tile_reduce_interval,
    const std::vector<int>& track_space)
{
  int edge_cap;
  // Get capacity on the position
  if (is_horizontal) {
    edge_cap = getEdgeCapacity(x, y, x + 1, y, layer);
  } else {
    edge_cap = getEdgeCapacity(x, y, x, y + 1, layer);
  }
  // Get total of resources to release
  int increase = 0;
  if (layer > 0 && layer <= track_space.size()) {
    increase
        = std::ceil(static_cast<float>(std::abs(tile_reduce_interval.upper()
                                                - tile_reduce_interval.lower()))
                    / track_space[layer - 1]);
  }
  // increase resource
  edge_cap += increase;
  if (is_horizontal) {
    addAdjustment(x, y, x + 1, y, layer, edge_cap, false);
  } else {
    addAdjustment(x, y, x, y + 1, layer, edge_cap, false);
  }
}

void FastRouteCore::addVerticalAdjustments(
    const odb::Point& first_tile,
    const odb::Point& last_tile,
    const int layer,
    const interval<int>::type& first_tile_reduce_interval,
    const interval<int>::type& last_tile_reduce_interval,
    const std::vector<int>& track_space,
    bool release)
{
  // Add intervals to set or release resources for each tile
  for (int x = first_tile.getX(); x <= last_tile.getX(); x++) {
    for (int y = first_tile.getY(); y < last_tile.getY(); y++) {
      if (x == first_tile.getX()) {
        if (release) {
          releaseResourcesOnInterval(
              x, y, layer, false, first_tile_reduce_interval, track_space);
        } else {
          vertical_blocked_intervals_[std::make_tuple(x, y, layer)]
              += first_tile_reduce_interval;
        }
      } else if (x == last_tile.getX()) {
        if (release) {
          releaseResourcesOnInterval(
              x, y, layer, false, last_tile_reduce_interval, track_space);
        } else {
          vertical_blocked_intervals_[std::make_tuple(x, y, layer)]
              += last_tile_reduce_interval;
        }
      } else {
        // Restore capacity removed by blockage
        if (release) {
          int reduced = v_edges_3D_[layer - 1][y][x].red;
          addAdjustment(x, y, x, y + 1, layer, reduced, false);
        } else {
          addAdjustment(x, y, x, y + 1, layer, 0, true);
        }
      }
    }
  }
}

void FastRouteCore::addHorizontalAdjustments(
    const odb::Point& first_tile,
    const odb::Point& last_tile,
    const int layer,
    const interval<int>::type& first_tile_reduce_interval,
    const interval<int>::type& last_tile_reduce_interval,
    const std::vector<int>& track_space,
    bool release)
{
  // Add intervals to set or release resources for each tile
  for (int x = first_tile.getX(); x < last_tile.getX(); x++) {
    for (int y = first_tile.getY(); y <= last_tile.getY(); y++) {
      if (y == first_tile.getY()) {
        if (release) {
          releaseResourcesOnInterval(
              x, y, layer, true, first_tile_reduce_interval, track_space);
        } else {
          horizontal_blocked_intervals_[std::make_tuple(x, y, layer)]
              += first_tile_reduce_interval;
        }
      } else if (y == last_tile.getY()) {
        if (release) {
          releaseResourcesOnInterval(
              x, y, layer, true, last_tile_reduce_interval, track_space);
        } else {
          horizontal_blocked_intervals_[std::make_tuple(x, y, layer)]
              += last_tile_reduce_interval;
        }
      } else {
        // Restore capacity removed by blockage
        if (release) {
          int reduced = h_edges_3D_[layer - 1][y][x].red;
          addAdjustment(x, y, x + 1, y, layer, reduced, false);
        } else {
          addAdjustment(x, y, x + 1, y, layer, 0, true);
        }
      }
    }
  }
}

// Number of tracks to charge for the metal blocking one gcell edge.
//
// intervals holds disjoint intervals, so rounding each one up on its own would
// charge a full track per fragment, making the total depend on how the blocked
// region happens to be fragmented rather than on how much of it is covered.
// That is also not monotonic: deleting metal that bridged two fragments splits
// the span, each half is then rounded up separately, and the edge loses
// capacity even though less of it is blocked. Summing the covered length and
// rounding once keeps the charge a function of coverage alone.
static int blockedTrackCount(const interval_set<int>& intervals,
                             const int track_space)
{
  if (track_space <= 0) {
    return 0;
  }
  int64_t blocked_length = 0;
  for (const auto& interval_it : intervals) {
    blocked_length += std::abs(interval_it.upper() - interval_it.lower());
  }
  return static_cast<int>(
      std::ceil(static_cast<double>(blocked_length) / track_space));
}

void FastRouteCore::initBlockedIntervals(std::vector<int>& track_space)
{
  // Calculate reduce for vertical tiles
  for (const auto& [tile, intervals] : vertical_blocked_intervals_) {
    int x = std::get<0>(tile);
    int y = std::get<1>(tile);
    int layer = std::get<2>(tile);
    int edge_cap = getEdgeCapacity(x, y, x, y + 1, layer);
    if (edge_cap > 0) {
      int reduce = 0;
      if (layer > 0 && layer <= track_space.size()) {
        reduce = blockedTrackCount(intervals, track_space[layer - 1]);
      }
      edge_cap -= reduce;
      edge_cap = std::max(edge_cap, 0);
      addAdjustment(x, y, x, y + 1, layer, edge_cap, true);
    }
  }

  // Calculate reduce for horizontal tiles
  for (const auto& [tile, intervals] : horizontal_blocked_intervals_) {
    int x = std::get<0>(tile);
    int y = std::get<1>(tile);
    int layer = std::get<2>(tile);
    int edge_cap = getEdgeCapacity(x, y, x + 1, y, layer);
    if (edge_cap > 0) {
      int reduce = 0;
      if (layer > 0 && layer <= track_space.size()) {
        reduce = blockedTrackCount(intervals, track_space[layer - 1]);
      }
      edge_cap -= reduce;
      edge_cap = std::max(edge_cap, 0);
      addAdjustment(x, y, x + 1, y, layer, edge_cap, true);
    }
  }

  // The intervals are applied as the adjustments above and read nowhere
  // else; on a large die they hold an interval set per blocked edge.
  decltype(vertical_blocked_intervals_)().swap(vertical_blocked_intervals_);
  decltype(horizontal_blocked_intervals_)().swap(horizontal_blocked_intervals_);
}

int FastRouteCore::getAvailableResources(int x1,
                                         int y1,
                                         int x2,
                                         int y2,
                                         int layer)
{
  const int k = layer - 1;
  int available_cap = 0;
  if (y1 == y2) {  // horizontal edge
    available_cap = h_edges_3D_[k][y1][x1].cap - h_edges_3D_[k][y1][x1].usage;
  } else if (x1 == x2) {  // vertical edge
    available_cap = v_edges_3D_[k][y1][x1].cap - v_edges_3D_[k][y1][x1].usage;
  } else {
    logger_->error(
        GRT,
        213,
        "Cannot get available resources: edge is not vertical or horizontal.");
  }
  return available_cap;
}

int FastRouteCore::getEdgeCapacity(int x1, int y1, int x2, int y2, int layer)
{
  const int k = layer - 1;

  if (y1 == y2) {  // horizontal edge
    return h_edges_3D_[k][y1][x1].cap;
  }
  if (x1 == x2) {  // vertical edge
    return v_edges_3D_[k][y1][x1].cap;
  }
  logger_->error(
      GRT,
      214,
      "Cannot get edge capacity: edge is not vertical or horizontal.");
}

int FastRouteCore::getEdgeCapacity(FrNet* net,
                                   int x1,
                                   int y1,
                                   EdgeDirection direction)
{
  int cap = 0;

  // get 2D edge capacity respecting layer restrictions
  for (int l = net->getMinLayer(); l <= net->getMaxLayer(); l++) {
    if (direction == EdgeDirection::Horizontal) {
      cap += h_edges_3D_[l][y1][x1].cap;
    } else {
      cap += v_edges_3D_[l][y1][x1].cap;
    }
  }

  return cap;
}

void FastRouteCore::incrementEdge3DUsage(int x1,
                                         int y1,
                                         int x2,
                                         int y2,
                                         int layer)
{
  const int k = layer - 1;

  if (y1 == y2) {  // horizontal edge
    for (int x = x1; x < x2; x++) {
      updateEdge3DUsage(x, y1, k, EdgeDirection::Horizontal, 1);
    }
  } else if (x1 == x2) {  // vertical edge
    for (int y = y1; y < y2; y++) {
      updateEdge3DUsage(x1, y, k, EdgeDirection::Vertical, 1);
    }
  }
}

void FastRouteCore::updateEdge2DAnd3DUsage(int x1,
                                           int y1,
                                           int x2,
                                           int y2,
                                           int layer,
                                           int used,
                                           odb::dbNet* db_net)
{
  const int k = layer - 1;
  FrNet* net = nullptr;
  int net_id;
  bool exists;
  getNetId(db_net, net_id, exists);

  if (!exists) {
    logger_->error(
        GRT,
        127,
        "net_id for db_net {} not found while updating GRT resources usage.",
        db_net->getConstName());
  }

  net = nets_[net_id];

  int8_t layer_edge_cost = net->getLayerEdgeCost(k);
  int8_t edge_cost = net->getEdgeCost();

  if (y1 == y2) {  // horizontal edge
    for (int x = x1; x < x2; x++) {
      graph2d_.updateUsageH(x, y1, net, used * edge_cost);
      updateEdge3DUsage(
          x, y1, k, EdgeDirection::Horizontal, used * layer_edge_cost);
    }
  } else if (x1 == x2) {  // vertical edge
    for (int y = y1; y < y2; y++) {
      graph2d_.updateUsageV(x1, y, net, used * edge_cost);
      updateEdge3DUsage(
          x1, y, k, EdgeDirection::Vertical, used * layer_edge_cost);
    }
  }
}

void FastRouteCore::addTreeEdge(int x1,
                                int y1,
                                int x2,
                                int y2,
                                int layer,
                                odb::dbNet* db_net)
{
  int net_id;
  bool exists;
  getNetId(db_net, net_id, exists);
  if (!exists) {
    return;
  }

  FrNet* net = nets_[net_id];
  const int k = layer - 1;
  const int8_t layer_edge_cost = net->getLayerEdgeCost(k);
  const int8_t edge_cost = net->getEdgeCost();

  std::vector<TreeEdge>& treeedges = sttrees_[net_id].edges;
  TreeEdge new_edge;
  if (x1 == x2) {
    for (int y = y1; y < y2; y++) {
      graph2d_.updateUsageV(x1, y, net, edge_cost);
      updateEdge3DUsage(x1, y, k, EdgeDirection::Vertical, layer_edge_cost);
      new_edge.route.grids.push_back(GPoint3D(x1, y, k));
    }
    new_edge.route.grids.push_back(GPoint3D(x2, y2, k));
  } else if (y1 == y2) {
    for (int x = x1; x < x2; x++) {
      graph2d_.updateUsageH(x, y1, net, edge_cost);
      updateEdge3DUsage(x, y1, k, EdgeDirection::Horizontal, layer_edge_cost);
      new_edge.route.grids.push_back(GPoint3D(x, y1, k));
    }
    new_edge.route.grids.push_back(GPoint3D(x2, y1, k));
  } else {
    logger_->error(
        GRT, 216, "Cannot add tree edge: edge is not vertical or horizontal.");
  }

  new_edge.route.routelen = new_edge.route.grids.size() - 1;

  treeedges.push_back(std::move(new_edge));
}

bool FastRouteCore::hasAvailableResources(int x1,
                                          int y1,
                                          int x2,
                                          int y2,
                                          int layer,
                                          odb::dbNet* db_net)
{
  const int k = layer - 1;

  int net_id;
  bool exists;
  getNetId(db_net, net_id, exists);
  const int8_t layer_edge_cost
      = exists ? nets_[net_id]->getLayerEdgeCost(k) : 1;
  const int8_t edge_cost = exists ? nets_[net_id]->getEdgeCost() : 1;

  if (y1 == y2) {  // horizontal edge
    for (int x = x1; x < x2; x++) {
      if (h_edges_3D_[k][y1][x].cap - h_edges_3D_[k][y1][x].usage
              < layer_edge_cost
          || graph2d_.getCapH(x, y1) - graph2d_.getUsageH(x, y1) < edge_cost) {
        return false;
      }
    }
  } else if (x1 == x2) {  // vertical edge
    for (int y = y1; y < y2; y++) {
      if (v_edges_3D_[k][y][x1].cap - v_edges_3D_[k][y][x1].usage
              < layer_edge_cost
          || graph2d_.getCapV(x1, y) - graph2d_.getUsageV(x1, y) < edge_cost) {
        return false;
      }
    }
  }

  return true;
}

void FastRouteCore::initAuxVar()
{
  tree_order_cong_.clear();

  parent_x1_.resize(boost::extents[y_grid_][x_grid_]);
  parent_y1_.resize(boost::extents[y_grid_][x_grid_]);
  parent_x3_.resize(boost::extents[y_grid_][x_grid_]);
  parent_y3_.resize(boost::extents[y_grid_][x_grid_]);
}

std::vector<int> FastRouteCore::getMazeRouteNetOrder(const bool ordering,
                                                     float& slack_th)
{
  if (ordering) {
    if (critical_nets_percentage_) {
      slack_th = CalculatePartialSlack();
    }
    StNetOrder();

    std::vector<int> ordered_net_ids;
    ordered_net_ids.reserve(net_ids_.size());
    for (const auto& order_tree : tree_order_cong_) {
      ordered_net_ids.push_back(order_tree.treeIndex);
    }
    return ordered_net_ids;
  }

  return net_ids_;
}

double FastRouteCore::getUsageForNDRNet(FrNet* net,
                                        const int x,
                                        const int y,
                                        const EdgeDirection direction,
                                        const double usage) const
{
  assert(net->getEdgeCost() != 1);
  const int deficit = graph2d_.getNDRDeficitIfRouted(net, x, y, direction);
  if (deficit == 0) {
    return usage;
  }
  // Price the edge as one the net would overflow by kNdrDeficitCost tracks
  // per missing track. The cost functions take the usage before the net is
  // added, hence the track less.
  const int capacity = direction == EdgeDirection::Horizontal
                           ? graph2d_.getCapH(x, y)
                           : graph2d_.getCapV(x, y);
  return std::max(usage, capacity - 1.0 + kNdrDeficitCost * deficit);
}

// The 3D maze routing runs on a 2D routing without usage overflow. The NDR
// deficit in `overflow_2d` does not count: it comes from first-fit layer
// reservations in 2D, which layer assignment can improve on, and the NDR nets
// it leaves overflowing in 3D are demoted (see disableNDRForCongestedNets).
bool FastRouteCore::canRunMaze3D(const int overflow_2d) const
{
  return overflow_2d == graph2d_.getTotalNDRDeficit();
}

bool FastRouteCore::hasNonSoftNdrNets() const
{
  for (const int net_id : net_ids_) {
    FrNet* net = nets_[net_id];
    if (net == nullptr) {
      continue;
    }
    if (net->getDbNet()->getNonDefaultRule() != nullptr && !net->isSoftNDR()) {
      return true;
    }
  }
  return false;
}

int FastRouteCore::resolveSnapshotExecutionThreads(const int work_items) const
{
  const int requested_threads = snapshot_batched_width_ > 0 ? num_threads_ : 1;
  return std::min(work_items, std::max(1, requested_threads));
}

int FastRouteCore::resolveSnapshotWaveSize(
    const int available_batch_count) const
{
  return std::min(available_batch_count, snapshot_batched_width_);
}

int FastRouteCore::resolveSnapshotBaseBatchSize(const int net_count) const
{
  return std::min(net_count, 2 * snapshot_batched_width_);
}

bool FastRouteCore::useSnapshotBatchRouting(const int net_count) const
{
  return snapshot_batched_width_ > 0 && !snapshot_batch_disabled_for_run_
         && !debug_->isOn() && net_count > 2 * snapshot_batched_width_
         && !has_non_soft_ndr_nets_;
}

int FastRouteCore::resolveSnapshotBatchIterationLimit(const int net_count) const
{
  const int overflow_scaled_limit
      = std::max(4, std::min(overflow_iterations_ / 24, 8));
  const int net_scaled_limit = std::max(4, std::min(net_count / 128, 16));
  return std::max(overflow_scaled_limit, net_scaled_limit);
}

bool FastRouteCore::useSnapshotBatchRoutingForIteration(
    const int iter,
    const int net_count) const
{
  if (!useSnapshotBatchRouting(net_count)) {
    return false;
  }

  // Snapshot-batched routing is intentionally not exact-preserving, but late
  // cleanup is still sensitive to route-choice drift. Keep the aggressive
  // snapshot mode for the early/high-overflow phase and fall back to the
  // serial kernel later.
  return iter <= resolveSnapshotBatchIterationLimit(net_count);
}

int FastRouteCore::resolveSnapshotNetsForBatch(const int iter,
                                               const int net_count) const
{
  const int nets_for_batch = resolveSnapshotBaseBatchSize(net_count);

  const int early_iteration_limit
      = resolveSnapshotBatchIterationLimit(net_count);
  const int scaled_iter = iter * 100;
  // Thresholds on iteration progress (% of early_iteration_limit) that
  // progressively shrink the batch size for finer-grained convergence.
  constexpr int kBatchHalfThreshold = 25;
  constexpr int kBatchQuarterThreshold = 50;
  constexpr int kBatchSingleThreshold = 75;

  if (scaled_iter > kBatchSingleThreshold * early_iteration_limit) {
    return 1;
  }
  if (scaled_iter > kBatchQuarterThreshold * early_iteration_limit) {
    return std::max(1, nets_for_batch / 4);
  }
  if (scaled_iter > kBatchHalfThreshold * early_iteration_limit) {
    return std::max(1, nets_for_batch / 2);
  }
  return nets_for_batch;
}

// Build a lightweight worker that shares read-only config and net pointers
// with the parent but owns its own routing state (graph2d_, sttrees_, etc.).
// NOTE: new members added to FastRouteCore may need to be copied here;
// consider grouping routing config into a struct if this list keeps growing.
std::unique_ptr<FastRouteCore> FastRouteCore::buildSnapshotBatchWorker() const
{
  auto worker = std::make_unique<FastRouteCore>(
      db_, logger_, service_registry_, stt_builder_, sta_);

  worker->owns_nets_ = false;
  worker->snapshot_batched_width_ = 0;
  worker->num_threads_ = 1;

  worker->max_degree_ = max_degree_;
  worker->cap_per_layer_ = cap_per_layer_;
  worker->usage_per_layer_ = usage_per_layer_;
  worker->overflow_per_layer_ = overflow_per_layer_;
  worker->max_h_overflow_ = max_h_overflow_;
  worker->max_v_overflow_ = max_v_overflow_;
  worker->overflow_iterations_ = overflow_iterations_;
  worker->congestion_report_iter_step_ = congestion_report_iter_step_;
  worker->congestion_file_name_ = congestion_file_name_;
  worker->layer_directions_ = layer_directions_;
  worker->db_layers_ = db_layers_;
  worker->dbu_per_micron_ = dbu_per_micron_;
  worker->layer_res_per_micron_ = layer_res_per_micron_;
  worker->en_estimate_parasitics_ = en_estimate_parasitics_;
  worker->resistance_aware_ = resistance_aware_;
  worker->enable_resistance_aware_ = enable_resistance_aware_;
  worker->is_3d_step_ = is_3d_step_;
  worker->is_incremental_grt_ = is_incremental_grt_;
  worker->worst_slack_ = worst_slack_;
  worker->worst_net_resistance_ = worst_net_resistance_;
  worker->worst_net_length_ = worst_net_length_;
  worker->worst_fanout_ = worst_fanout_;
  worker->num_adjust_ = num_adjust_;
  worker->v_capacity_ = v_capacity_;
  worker->h_capacity_ = h_capacity_;
  worker->x_corner_ = x_corner_;
  worker->y_corner_ = y_corner_;
  worker->tile_size_ = tile_size_;
  worker->enlarge_ = enlarge_;
  worker->costheight_ = costheight_;
  worker->ahth_ = ahth_;
  worker->total_overflow_ = total_overflow_;
  worker->has_2D_overflow_ = has_2D_overflow_;
  worker->verbose_ = verbose_;
  worker->critical_nets_percentage_ = critical_nets_percentage_;
  worker->via_cost_ = via_cost_;
  worker->mazeedge_threshold_ = mazeedge_threshold_;
  worker->v_capacity_lb_ = v_capacity_lb_;
  worker->h_capacity_lb_ = h_capacity_lb_;
  worker->regular_x_ = regular_x_;
  worker->regular_y_ = regular_y_;
  worker->detour_penalty_ = detour_penalty_;

  worker->setGridsAndLayers(x_grid_, y_grid_, num_layers_);
  worker->setGridMax(x_grid_max_, y_grid_max_);
  worker->v_capacity_3D_ = v_capacity_3D_;
  worker->h_capacity_3D_ = h_capacity_3D_;
  worker->last_col_v_capacity_3D_ = last_col_v_capacity_3D_;
  worker->last_row_h_capacity_3D_ = last_row_h_capacity_3D_;
  worker->initAuxVar();

  worker->nets_ = nets_;
  worker->db_net_id_map_ = db_net_id_map_;
  worker->gxs_ = gxs_;
  worker->gys_ = gys_;
  worker->gs_ = gs_;
  worker->xcor_.resize(xcor_.size());
  worker->ycor_.resize(ycor_.size());
  worker->dcor_.resize(dcor_.size());
  worker->sttrees_.resize(sttrees_.size());

  return worker;
}

void FastRouteCore::syncSnapshotBatchWorker(
    const FastRouteCore& snapshot,
    const std::vector<int>& batch_net_ids)
{
  graph2d_.copyRoutingStateFrom(snapshot.graph2d_, false);
  total_overflow_ = snapshot.total_overflow_;
  has_2D_overflow_ = snapshot.has_2D_overflow_;
  net_ids_ = batch_net_ids;

  for (const int net_id : batch_net_ids) {
    sttrees_[net_id] = snapshot.sttrees_[net_id];
  }
}

void FastRouteCore::updatePlanarNetUsage(const StTree& sttree,
                                         FrNet* net,
                                         const int edge_cost)
{
  for (const TreeEdge& treeedge : sttree.edges) {
    if (treeedge.route.routelen <= 0 || treeedge.route.grids.empty()) {
      continue;
    }

    const auto& grids = treeedge.route.grids;
    for (int i = 0; i < treeedge.route.routelen; i++) {
      if (grids[i].x == grids[i + 1].x && grids[i].y == grids[i + 1].y) {
        continue;
      }

      if (grids[i].x == grids[i + 1].x) {
        const int min_y = std::min(grids[i].y, grids[i + 1].y);
        graph2d_.updateUsageV(grids[i].x, min_y, net, edge_cost);
      } else if (grids[i].y == grids[i + 1].y) {
        const int min_x = std::min(grids[i].x, grids[i + 1].x);
        graph2d_.updateUsageH(min_x, grids[i].y, net, edge_cost);
      }
    }
  }
}

void FastRouteCore::applySnapshotBatchRoute(const int net_id, StTree&& sttree)
{
  FrNet* net = nets_[net_id];
  const int edge_cost = static_cast<unsigned char>(net->getEdgeCost());
  updatePlanarNetUsage(sttrees_[net_id], net, -edge_cost);
  sttrees_[net_id] = std::move(sttree);
  updatePlanarNetUsage(sttrees_[net_id], net, edge_cost);
}

void FastRouteCore::extractNetRoute(const int netID, GRoute& route) const
{
  std::unordered_set<GSegment, GSegmentHash> net_segs;

  const auto& treeedges = sttrees_[netID].edges;
  const int num_edges = sttrees_[netID].num_edges();

  for (int edgeID = 0; edgeID < num_edges; edgeID++) {
    const TreeEdge* treeedge = &(treeedges[edgeID]);
    if (treeedge->len > 0 || treeedge->route.routelen > 0) {
      const int routeLen = treeedge->route.routelen;
      const std::vector<GPoint3D>& grids = treeedge->route.grids;
      int lastX = tile_size_ * (grids[0].x + 0.5) + x_corner_;
      int lastY = tile_size_ * (grids[0].y + 0.5) + y_corner_;
      int lastL = grids[0].layer;
      for (int i = 1; i <= routeLen; i++) {
        const int xreal = tile_size_ * (grids[i].x + 0.5) + x_corner_;
        const int yreal = tile_size_ * (grids[i].y + 0.5) + y_corner_;
        addSegment(
            GSegment(lastX, lastY, lastL + 1, xreal, yreal, grids[i].layer + 1),
            net_segs,
            route);
        lastX = xreal;
        lastY = yreal;
        lastL = grids[i].layer;
      }
    }
  }
}

void FastRouteCore::forEachRoute(const RouteConsumer& on_route) const
{
  GRoute route;
  for (const int netID : net_ids_) {
    route.clear();
    extractNetRoute(netID, route);
    on_route(nets_[netID]->getDbNet(), route);
  }
}

// Updates the layer assignment for specific route segments after repair
// antennas. This function is called after jumper insertion during antenna
// violation repair. When a jumper is inserted to fix an antenna violation,
// certain route segments need to be moved to a different layer. This function
// searches through all edges of the specified net and updates the layer
// assignment for any route points that fall within the specified region.
void FastRouteCore::updateRouteGridsLayer(int x1,
                                          int y1,
                                          int x2,
                                          int y2,
                                          int layer,
                                          int new_layer,
                                          odb::dbNet* db_net)
{
  // Get the internal net ID from the database net object
  int net_id;
  bool exists;
  getNetId(db_net, net_id, exists);

  // Access the routing tree edges for this net
  std::vector<TreeEdge>& treeedges = sttrees_[net_id].edges;
  const int num_edges = sttrees_[net_id].num_edges();

  // Iterate through all edges in the net's routing tree
  for (int edgeID = 0; edgeID < num_edges; edgeID++) {
    TreeEdge* treeedge = &(treeedges[edgeID]);
    // Only process edges that have actual routing
    if (treeedge->len > 0 || treeedge->route.routelen > 0) {
      const int routeLen = treeedge->route.routelen;
      const std::vector<GPoint3D>& grids = treeedge->route.grids;

      std::vector<GPoint3D> new_grids;
      new_grids.reserve(grids.size() + 4);
      bool modified = false;

      for (int i = 0; i <= routeLen; i++) {
        const bool in_region = grids[i].x >= x1 && grids[i].x <= x2
                               && grids[i].y >= y1 && grids[i].y <= y2
                               && grids[i].layer == layer;
        if (!in_region) {
          new_grids.push_back(grids[i]);
          continue;
        }
        modified = true;
        // Check whether the previous/next grid point is outside the promoted
        // region. When the first (or last) promoted point is adjacent to an
        // unpromoted point we insert a via-transition copy on the old layer so
        // that releaseNetResources sees a layer change (via) rather than a
        // same-layer horizontal/vertical edge at the boundary. Without this,
        // two back-to-back jumpers whose promoted endpoints are adjacent
        // (e.g. right endpoint of jumper A at x=107 and left endpoint of
        // jumper B at x=108) merge into a single same-layer chain and
        // releaseNetResources under-decrements the edge that was never
        // incremented.
        const bool prev_outside = (i == 0) || grids[i - 1].x < x1
                                  || grids[i - 1].x > x2 || grids[i - 1].y < y1
                                  || grids[i - 1].y > y2
                                  || grids[i - 1].layer != layer;
        const bool next_outside = (i == routeLen) || grids[i + 1].x < x1
                                  || grids[i + 1].x > x2 || grids[i + 1].y < y1
                                  || grids[i + 1].y > y2
                                  || grids[i + 1].layer != layer;

        // Insert old-layer via point before the first promoted point
        if (prev_outside && i > 0) {
          new_grids.push_back(
              {grids[i].x, grids[i].y, static_cast<int16_t>(layer)});
        }
        GPoint3D promoted = grids[i];
        promoted.layer = new_layer;
        new_grids.push_back(promoted);
        // Insert old-layer via point after the last promoted point
        if (next_outside && i < routeLen) {
          new_grids.push_back(
              {grids[i].x, grids[i].y, static_cast<int16_t>(layer)});
        }
      }

      if (modified) {
        treeedge->route.routelen = static_cast<int>(new_grids.size()) - 1;
        treeedge->route.grids = std::move(new_grids);
      }
    }
  }
}

int FastRouteCore::getDbNetLayerEdgeCost(odb::dbNet* db_net, int layer)
{
  int net_id;
  bool exists;
  getNetId(db_net, net_id, exists);

  return nets_[net_id]->getLayerEdgeCost(layer - 1);
}

void FastRouteCore::getPlanarRoute(odb::dbNet* db_net, GRoute& route)
{
  int netID;
  bool exists;
  getNetId(db_net, netID, exists);

  std::unordered_set<GSegment, GSegmentHash> net_segs;

  // Bridge implicit vias at Steiner branch points where two adjacent edges
  // arrive on different pseudo-layers; otherwise the parasitic graph for the
  // net is disconnected. Only bridge across a single cut layer -- multi-layer
  // gaps mean the intermediate via stack is already in place from a
  // previously processed edge.
  std::map<std::pair<int, int>, int> point_pseudo_layer;

  const auto& treeedges = sttrees_[netID].edges;
  const int num_edges = sttrees_[netID].num_edges();

  for (int edgeID = 0; edgeID < num_edges; edgeID++) {
    const TreeEdge* treeedge = &(treeedges[edgeID]);
    if (treeedge->len > 0) {
      int routeLen = treeedge->route.routelen;
      const std::vector<GPoint3D>& grids = treeedge->route.grids;
      int lastX = (tile_size_ * (grids[0].x + 0.5)) + x_corner_;
      int lastY = (tile_size_ * (grids[0].y + 0.5)) + y_corner_;

      // defines the layer used for vertical edges are still 2D
      int layer_h = 0;

      // defines the layer used for horizontal edges are still 2D
      int layer_v = 0;

      if (layer_directions_[nets_[netID]->getMinLayer()]
          == odb::dbTechLayerDir::VERTICAL) {
        layer_h = nets_[netID]->getMinLayer() + 1;
        layer_v = nets_[netID]->getMinLayer();
      } else {
        layer_h = nets_[netID]->getMinLayer();
        layer_v = nets_[netID]->getMinLayer() + 1;
      }
      int second_x = (tile_size_ * (grids[1].x + 0.5)) + x_corner_;
      int lastL = (lastX == second_x) ? layer_v : layer_h;

      // Edge entry: bridge if a prior edge left this XY on a different layer.
      recordLayerAndBridge(lastX,
                           lastY,
                           lastL,
                           /*is_3d_route=*/false,
                           point_pseudo_layer,
                           net_segs,
                           route);

      for (int i = 1; i <= routeLen; i++) {
        const int xreal = (tile_size_ * (grids[i].x + 0.5)) + x_corner_;
        const int yreal = (tile_size_ * (grids[i].y + 0.5)) + y_corner_;
        GSegment segment;
        if (lastX == xreal) {
          // if change direction add a via to change the layer
          if (lastL == layer_h) {
            addSegment(
                GSegment(lastX, lastY, lastL + 1, lastX, lastY, layer_v + 1),
                net_segs,
                route);
          }
          lastL = layer_v;
          segment = GSegment(lastX, lastY, lastL + 1, xreal, yreal, lastL + 1);
        } else {
          // if change direction add a via to change the layer
          if (lastL == layer_v) {
            addSegment(
                GSegment(lastX, lastY, lastL + 1, lastX, lastY, layer_h + 1),
                net_segs,
                route);
          }
          lastL = layer_h;
          segment = GSegment(lastX, lastY, lastL + 1, xreal, yreal, lastL + 1);
        }
        lastX = xreal;
        lastY = yreal;
        addSegment(segment, net_segs, route);
        // Per-hop commit: catches the case where *this* edge ends or passes
        // through an XY that a previously processed edge entered on a
        // different layer (edge-entry bridging alone misses this).
        recordLayerAndBridge(lastX,
                             lastY,
                             lastL,
                             /*is_3d_route=*/false,
                             point_pseudo_layer,
                             net_segs,
                             route);
      }
    }
  }
}

void FastRouteCore::convertGridsToSegments(
    const std::vector<GPoint3D>& grids,
    int grid_count,
    std::unordered_set<GSegment, GSegmentHash>& net_segs,
    GRoute& route)
{
  int lastX = (tile_size_ * (grids[0].x + 0.5)) + x_corner_;
  int lastY = (tile_size_ * (grids[0].y + 0.5)) + y_corner_;
  int lastL = grids[0].layer;

  for (int i = 1; i <= grid_count; i++) {
    const int xreal = (tile_size_ * (grids[i].x + 0.5)) + x_corner_;
    const int yreal = (tile_size_ * (grids[i].y + 0.5)) + y_corner_;
    const int currentL = grids[i].layer;

    if (lastX == xreal && lastY == yreal && lastL == currentL) {
      continue;
    }

    GSegment segment
        = GSegment(lastX, lastY, lastL + 1, xreal, yreal, currentL + 1);
    segment.setIs3DRoute(true);
    addSegment(segment, net_segs, route);

    lastX = xreal;
    lastY = yreal;
    lastL = currentL;
  }
}

void FastRouteCore::get3DRoute(odb::dbNet* db_net, GRoute& route)
{
  int netID;
  bool exists;
  getNetId(db_net, netID, exists);

  std::unordered_set<GSegment, GSegmentHash> net_segs;

  // Bridge real-3D layer transitions at Steiner edge boundaries that the
  // per-edge via-stack handling below does not cover. Only adjacent-layer
  // gaps need bridging; wider gaps are already covered by the existing
  // via stack at the shared XY.
  std::map<std::pair<int, int>, int> point_pseudo_layer;

  const auto& treeedges = sttrees_[netID].edges;
  const int num_edges = sttrees_[netID].num_edges();

  for (int edgeID = 0; edgeID < num_edges; edgeID++) {
    const TreeEdge* treeedge = &(treeedges[edgeID]);
    if (treeedge->len > 0) {
      int routeLen = treeedge->route.routelen;
      const std::vector<GPoint3D>& grids = treeedge->route.grids;
      const int num_terminals = sttrees_[netID].num_terminals;
      const auto& treenodes = sttrees_[netID].nodes;
      int node1_alias = treeedge->n1a;
      int node2_alias = treeedge->n2a;

      std::vector<GPoint3D> filled_grids;

      // Handle vias for node1_alias (start node)
      if (node1_alias < num_terminals || treenodes[node1_alias].hID == edgeID
          || (edgeID == treenodes[node1_alias].lID
              && treenodes[node1_alias].hID == BIG_INT)) {
        int16_t bottom_layer = treenodes[node1_alias].botL;
        int16_t top_layer = treenodes[node1_alias].topL;
        int16_t edge_init_layer = grids[0].layer;

        if (node1_alias < num_terminals) {
          int16_t pin_botL, pin_topL;
          getViaStackRange(netID, node1_alias, pin_botL, pin_topL);
          bottom_layer = std::min(pin_botL, bottom_layer);
          top_layer = std::max(pin_topL, top_layer);

          for (int16_t l = bottom_layer; l < top_layer; l++) {
            filled_grids.push_back({grids[0].x, grids[0].y, l});
          }

          for (int16_t l = top_layer; l > edge_init_layer; l--) {
            filled_grids.push_back({grids[0].x, grids[0].y, l});
          }
        } else {
          for (int16_t l = bottom_layer; l < edge_init_layer; l++) {
            filled_grids.push_back({grids[0].x, grids[0].y, l});
          }
        }
      }

      for (int j = 0; j <= routeLen; j++) {
        filled_grids.emplace_back(grids[j]);
      }

      // Handle vias for node2_alias (end node)
      if (node2_alias < num_terminals || treenodes[node2_alias].hID == edgeID
          || (edgeID == treenodes[node2_alias].lID
              && treenodes[node2_alias].hID == BIG_INT)) {
        int16_t bottom_layer = treenodes[node2_alias].botL;
        int16_t top_layer = treenodes[node2_alias].topL;
        if (node2_alias < num_terminals) {
          int16_t pin_botL, pin_topL;
          getViaStackRange(netID, node2_alias, pin_botL, pin_topL);
          bottom_layer = std::min(pin_botL, bottom_layer);
          top_layer = std::max(pin_topL, top_layer);

          // Adjust bottom_layer if it's the same as the last filled grid layer
          if (bottom_layer == filled_grids.back().layer) {
            bottom_layer++;
          }

          // Ensure the loop for descending vias is correct
          for (int16_t l = filled_grids.back().layer - 1; l > bottom_layer;
               l--) {
            filled_grids.push_back(
                {filled_grids.back().x, filled_grids.back().y, l});
          }

          for (int16_t l = bottom_layer; l <= top_layer; l++) {
            filled_grids.push_back(
                {filled_grids.back().x, filled_grids.back().y, l});
          }
        } else {
          for (int16_t l = top_layer - 1; l >= bottom_layer; l--) {
            filled_grids.push_back(
                {filled_grids.back().x, filled_grids.back().y, l});
          }
        }
      }

      convertGridsToSegments(
          filled_grids, filled_grids.size() - 1, net_segs, route);
      // Cross-edge layer continuity: record each filled_grid's layer at its
      // XY, bridging if a prior edge left this XY on a different layer.
      const int grid_count = static_cast<int>(filled_grids.size());
      for (int j = 0; j < grid_count; j++) {
        const auto& g = filled_grids[j];
        const int x_real = (tile_size_ * (g.x + 0.5)) + x_corner_;
        const int y_real = (tile_size_ * (g.y + 0.5)) + y_corner_;
        recordLayerAndBridge(x_real,
                             y_real,
                             g.layer,
                             /*is_3d_route=*/true,
                             point_pseudo_layer,
                             net_segs,
                             route);
      }
    } else if (treeedge->route.routelen > 0) {
      // Handle zero-length edges (len == 0) that carry via route grids.
      // These arise in two situations:
      //   (a) fillVIA created a via stack for co-located terminal pins on
      //       different layers (e.g. two pins in the same gcell on layers 2
      //       and 3).
      //   (b) ensurePinCoverage appended a new TreeEdge with a via route to
      //       reach an uncovered pin.
      // In both cases len is 0 and n1a/n2a are not set by layerAssignment
      // (which only processes len>0 edges), so the grids are converted
      // directly to GSegments without the pin-via-stack logic used above.
      // Without this branch the via is silently dropped, leaving RSZ unable
      // to build a connected tree (RSZ-0074).
      convertGridsToSegments(
          treeedge->route.grids, treeedge->route.routelen, net_segs, route);
      // Cross-edge layer continuity on the zero-length-via-edge branch too.
      const int grid_count = treeedge->route.routelen + 1;
      for (int j = 0; j < grid_count; j++) {
        const auto& g = treeedge->route.grids[j];
        const int x_real = (tile_size_ * (g.x + 0.5)) + x_corner_;
        const int y_real = (tile_size_ * (g.y + 0.5)) + y_corner_;
        recordLayerAndBridge(x_real,
                             y_real,
                             g.layer,
                             /*is_3d_route=*/true,
                             point_pseudo_layer,
                             net_segs,
                             route);
      }
    }
  }
}

NetRouteMap FastRouteCore::getPlanarRoutes()
{
  NetRouteMap routes;

  // Get routes before layer assignment
  if (!is_3d_step_) {
    for (const int& netID : net_ids_) {
      auto fr_net = nets_[netID];
      odb::dbNet* db_net = fr_net->getDbNet();
      GRoute& route = routes[db_net];
      getPlanarRoute(db_net, route);
    }
  } else {
    for (const int& netID : net_ids_) {
      auto fr_net = nets_[netID];
      odb::dbNet* db_net = fr_net->getDbNet();
      GRoute& route = routes[db_net];
      get3DRoute(db_net, route);
    }
  }

  return routes;
}

void FastRouteCore::getBlockage(odb::dbTechLayer* layer,
                                int x,
                                int y,
                                uint8_t& blockage_h,
                                uint8_t& blockage_v)
{
  int l = layer->getRoutingLevel() - 1;
  if (x == x_grid_ - 1 && y == y_grid_ - 1 && x_grid_ > 1 && y_grid_ > 1) {
    blockage_h = h_edges_3D_[l][y][x - 1].red;
    blockage_v = v_edges_3D_[l][y - 1][x].red;
  } else {
    blockage_h = h_edges_3D_[l][y][x].red;
    blockage_v = v_edges_3D_[l][y][x].red;
  }
}

// Every 3D edge usage change funnels through updateEdge3DUsage(), so marking
// the tile there catches rerouting, rip-up, wire-resource release and net
// removal alike -- anything that moves an edge, whether or not it leaves a
// route behind to infer it from.
void FastRouteCore::markCongestionTile(const int x, const int y)
{
  if (x < 0 || y < 0 || x >= x_grid_ || y >= y_grid_) {
    return;
  }
  if (congestion_tile_marked_.size()
      != static_cast<size_t>(x_grid_) * y_grid_) {
    congestion_tile_marked_.assign(static_cast<size_t>(x_grid_) * y_grid_,
                                   false);
    congestion_dirty_tiles_.clear();
  }
  const size_t index = static_cast<size_t>(x) * y_grid_ + y;
  if (!congestion_tile_marked_[index]) {
    congestion_tile_marked_[index] = true;
    congestion_dirty_tiles_.emplace_back(x, y);
  }
}

void FastRouteCore::clearCongestionDirtyTiles()
{
  for (const odb::Point& tile : congestion_dirty_tiles_) {
    congestion_tile_marked_[static_cast<size_t>(tile.x()) * y_grid_ + tile.y()]
        = false;
  }
  congestion_dirty_tiles_.clear();
}

void FastRouteCore::updateDbCongestion(int min_routing_layer,
                                       int max_routing_layer)
{
  if (h_edges_3D_.num_elements() == 0) {  // no information
    return;
  }
  auto block = db_->getChip()->getBlock();
  auto db_gcell = block->getGCellGrid();
  if (db_gcell) {
    db_gcell->resetGrid();
  } else {
    db_gcell = odb::dbGCellGrid::create(block);
  }

  db_gcell->addGridPatternX(x_corner_, x_grid_, tile_size_);
  db_gcell->addGridPatternY(y_corner_, y_grid_, tile_size_);
  auto db_tech = db_->getTech();
  for (int k = min_routing_layer - 1; k <= max_routing_layer - 1; k++) {
    auto layer = db_tech->findRoutingLayer(k + 1);
    if (layer == nullptr) {
      continue;
    }

    bool is_horizontal
        = layer_directions_[k] == odb::dbTechLayerDir::HORIZONTAL;
    if (is_horizontal) {
      int last_cell_cap_h = 0;
      for (int y = 0; y < y_grid_; y++) {
        for (int x = 0; x < x_grid_; x++) {
          const int capH = x == x_grid_ - 1 ? last_cell_cap_h
                                            : h_edges_3D_[k][y][x].cap
                                                  + h_edges_3D_[k][y][x].red;
          db_gcell->setCapacity(layer, x, y, capH);
          last_cell_cap_h = capH;
        }
      }
    } else {
      int last_cell_cap_v = 0;
      for (int x = 0; x < x_grid_; x++) {
        for (int y = 0; y < y_grid_; y++) {
          const int capV = y == y_grid_ - 1 ? last_cell_cap_v
                                            : v_edges_3D_[k][y][x].cap
                                                  + v_edges_3D_[k][y][x].red;
          db_gcell->setCapacity(layer, x, y, capV);
          last_cell_cap_v = capV;
        }
      }
    }

    for (int y = 0; y < y_grid_; y++) {
      for (int x = 0; x < x_grid_; x++) {
        db_gcell->setUsage(layer, x, y, gcellUsage(k, x, y));
      }
    }
  }
  clearCongestionDirtyTiles();
}

// The inverse of updateDbCongestion(): for each edge, the map holds the
// capacity plus the blockage (the tracks) and the usage plus the blockage.
// With the same routes in this engine's usage, the blockage the edge had when
// the map was written, and so its capacity, follow.
int FastRouteCore::restoreCapacitiesFromDb(const int min_routing_layer,
                                           const int max_routing_layer)
{
  if (h_edges_3D_.num_elements() == 0) {
    return 0;
  }
  odb::dbGCellGrid* db_gcell = db_->getChip()->getBlock()->getGCellGrid();
  if (db_gcell == nullptr || db_gcell->getNumGridPatternsX() != 1
      || db_gcell->getNumGridPatternsY() != 1) {
    return 0;
  }
  int origin_x, count_x, step_x, origin_y, count_y, step_y;
  db_gcell->getGridPatternX(0, origin_x, count_x, step_x);
  db_gcell->getGridPatternY(0, origin_y, count_y, step_y);
  if (origin_x != x_corner_ || count_x != x_grid_ || step_x != tile_size_
      || origin_y != y_corner_ || count_y != y_grid_ || step_y != tile_size_) {
    debugPrint(logger_,
               GRT,
               "incr",
               1,
               "The odb congestion map is on another grid; capacities kept.");
    return 0;
  }

  auto db_tech = db_->getTech();
  int changed = 0;
  int kept = 0;
  for (int k = min_routing_layer - 1; k <= max_routing_layer - 1; k++) {
    odb::dbTechLayer* layer = db_tech->findRoutingLayer(k + 1);
    if (layer == nullptr) {
      continue;
    }
    const bool horizontal
        = layer_directions_[k] == odb::dbTechLayerDir::HORIZONTAL;
    const EdgeDirection direction
        = horizontal ? EdgeDirection::Horizontal : EdgeDirection::Vertical;
    for (int y = 0; y < y_grid_; y++) {
      for (int x = 0; x < x_grid_; x++) {
        // The last column (row) only mirrors its neighbor.
        if ((horizontal && x == x_grid_ - 1)
            || (!horizontal && y == y_grid_ - 1)) {
          continue;
        }
        const Edge3D& edge
            = horizontal ? h_edges_3D_[k][y][x] : v_edges_3D_[k][y][x];
        const Edge3D& other
            = horizontal ? v_edges_3D_[k][y][x] : h_edges_3D_[k][y][x];
        const int tracks = std::lround(db_gcell->getCapacity(layer, x, y));
        const int blockage = std::lround(db_gcell->getUsage(layer, x, y))
                             - edge.usage - other.usage - other.red;
        // Other tracks, or other routes, than the map was written with.
        if (tracks != edge.cap + edge.red || blockage < 0
            || blockage > tracks) {
          kept++;
          continue;
        }
        const int cap = tracks - blockage;
        if (cap == edge.cap) {
          continue;
        }
        const int delta = cap - edge.cap;
        addAdjustment(x,
                      y,
                      horizontal ? x + 1 : x,
                      horizontal ? y : y + 1,
                      k + 1,
                      cap,
                      delta < 0);
        graph2d_.addCap3D(x, y, k, direction, delta);
        changed++;
      }
    }
  }
  debugPrint(logger_,
             GRT,
             "incr",
             1,
             "Capacities from the odb congestion map: {} edges changed, {} "
             "kept (map inconsistent with the routes).",
             changed,
             kept);
  return changed;
}

// The usage odb reports for one GCell on layer index `k`.  Shared by the full
// rebuild and the incremental refresh so the two cannot drift apart.
int FastRouteCore::gcellUsage(const int k, const int x, const int y) const
{
  // The top-right cell has no edge of its own and mirrors its diagonal
  // neighbour.
  if (x == x_grid_ - 1 && y == y_grid_ - 1 && x_grid_ > 1 && y_grid_ > 1) {
    const int blockageH = h_edges_3D_[k][y][x - 1].red;
    const int blockageV = v_edges_3D_[k][y - 1][x].red;
    const int usageH = h_edges_3D_[k][y - 1][x - 1].usage + blockageH;
    const int usageV = v_edges_3D_[k][y - 1][x - 1].usage + blockageV;
    return usageH + usageV;
  }
  const int blockageH = h_edges_3D_[k][y][x].red;
  const int blockageV = v_edges_3D_[k][y][x].red;
  const int usageH = h_edges_3D_[k][y][x].usage + blockageH;
  const int usageV = v_edges_3D_[k][y][x].usage + blockageV;
  return usageH + usageV;
}

void FastRouteCore::updateDbCongestionTiles(
    const int min_routing_layer,
    const int max_routing_layer,
    const std::vector<odb::Point>& tiles)
{
  if (h_edges_3D_.num_elements() == 0 || tiles.empty()) {
    return;
  }
  odb::dbGCellGrid* db_gcell = db_->getChip()->getBlock()->getGCellGrid();
  if (db_gcell == nullptr) {
    // Nothing to refresh into; the caller still owes a full rebuild.
    return;
  }
  auto db_tech = db_->getTech();
  for (int k = min_routing_layer - 1; k <= max_routing_layer - 1; k++) {
    auto layer = db_tech->findRoutingLayer(k + 1);
    if (layer == nullptr) {
      continue;
    }
    for (const odb::Point& tile : tiles) {
      const int x = tile.x();
      const int y = tile.y();
      if (x < 0 || y < 0 || x >= x_grid_ || y >= y_grid_) {
        continue;
      }
      db_gcell->setUsage(layer, x, y, gcellUsage(k, x, y));
    }
  }
}

void FastRouteCore::getCapacityReductionData(
    CapacityReductionData& cap_red_data)
{
  cap_red_data.resize(x_grid_);
  for (int x = 0; x < x_grid_; x++) {
    cap_red_data[x].resize(y_grid_);
  }

  for (int k = 0; k < num_layers_; k++) {
    bool is_horizontal
        = layer_directions_[k] == odb::dbTechLayerDir::HORIZONTAL;
    if (is_horizontal) {
      int last_cell_cap_h = 0;
      for (int y = 0; y < y_grid_; y++) {
        for (int x = 0; x < x_grid_; x++) {
          const uint8_t cap_h
              = x == x_grid_ - 1
                    ? last_cell_cap_h
                    : h_edges_3D_[k][y][x].cap + h_edges_3D_[k][y][x].red;
          cap_red_data[x][y].capacity += cap_h;
          last_cell_cap_h = cap_h;
        }
      }
    } else {
      int last_cell_cap_v = 0;
      for (int x = 0; x < x_grid_; x++) {
        for (int y = 0; y < y_grid_; y++) {
          const uint8_t cap_v
              = y == y_grid_ - 1
                    ? last_cell_cap_v
                    : v_edges_3D_[k][y][x].cap + v_edges_3D_[k][y][x].red;
          cap_red_data[x][y].capacity += cap_v;
          last_cell_cap_v = cap_v;
        }
      }
    }

    for (int x = 0; x < x_grid_; x++) {
      for (int y = 0; y < y_grid_; y++) {
        if (x == x_grid_ - 1 && y == y_grid_ - 1 && x_grid_ > 1
            && y_grid_ > 1) {
          uint8_t blockageH = h_edges_3D_[k][y][x - 1].red;
          uint8_t blockageV = v_edges_3D_[k][y - 1][x].red;
          cap_red_data[x][y].reduction += blockageH + blockageV;
        } else {
          uint8_t blockageH = h_edges_3D_[k][y][x].red;
          uint8_t blockageV = v_edges_3D_[k][y][x].red;
          cap_red_data[x][y].reduction += blockageH + blockageV;
        }
      }
    }
  }
}

NetRouteMap FastRouteCore::run()
{
  NetRouteMap routes;
  run([&routes](odb::dbNet* db_net, GRoute& route) {
    routes[db_net] = GRoute(route.begin(), route.end());
  });
  return routes;
}

void FastRouteCore::run(const RouteConsumer& on_route)
{
  if (netCount() == 0) {
    forEachRoute(on_route);
    return;
  }

  resetSnapshotBatchStats();
  has_non_soft_ndr_nets_ = hasNonSoftNdrNets();

  RunTimings timings;
  const DebugScopedTimer total_timer(
      timings.total, logger_, GRT, "timer", 1, "FastRoute run: {}");

  // Reconcile used grids during incremental GRT to account for segments
  // created during merge nets, preserving within-run congestion history.
  if (is_incremental_grt_) {
    graph2d_.prepareForIncrementalRun();
  } else {
    graph2d_.clearUsed();
  }
  preProcessTechLayers();

  int tUsage;
  int cost_step;
  int maxOverflow = 0;
  int minoflrnd = 0;
  int bwcnt = 0;

  // Init grid variables when debug mode is actived
  if (debug_->isOn()) {
    fastrouteRender()->setGridVariables(tile_size_, x_corner_, y_corner_);
  }

  // TODO: check this size
  int max_degree2 = 2 * max_degree_;
  xcor_.resize(max_degree2);
  ycor_.resize(max_degree2);
  dcor_.resize(max_degree2);

  int THRESH_M = 20;
  const int ENLARGE = 15;  // 5
  const int ESTEP1 = 10;   // 10
  const int ESTEP2 = 5;    // 5
  const int ESTEP3 = 5;    // 5
  int CSTEP1 = 2;          // 5
  const int CSTEP2 = 2;    // 3
  const int CSTEP3 = 5;    // 15
  const int COSHEIGHT = 4;
  int L = 0;
  int VIA = 2;
  const int Ripvalue = -1;
  const bool noADJ = false;
  const int thStep1 = 10;
  const int thStep2 = 4;
  const int LVIter = 3;
  const int mazeRound = 500;
  int bmfl = BIG_INT;
  int minofl = BIG_INT;
  float logistic_coef = 0;
  int slope;
  int max_adj;
  int long_edge_len = 40;
  int short_edge_len = 12;

  // call FLUTE to generate RSMT and break the nets into segments (2-pin nets)
  via_cost_ = 0;
  {
    const DebugScopedTimer timer(
        timings.initial_rsmt, logger_, GRT, "timer", 1, "Initial RSMT: {}");
    gen_brk_RSMT(false, false, noADJ);
  }
  if (logger_->debugCheck(GRT, "grtSteps", 1)) {
    logger_->report("After RSMT");
  }

  // First time L routing
  {
    const DebugScopedTimer timer(
        timings.route_l, logger_, GRT, "timer", 1, "Initial L routing: {}");
    initialRouteLAll();
  }
  if (logger_->debugCheck(GRT, "grtSteps", 1)) {
    logger_->report("After initial L routing");
  }

  // Congestion-driven rip-up and reroute L
  {
    const DebugScopedTimer timer(timings.congestion_rsmt,
                                 logger_,
                                 GRT,
                                 "timer",
                                 1,
                                 "Congestion-driven RSMT: {}");
    gen_brk_RSMT(true, true, noADJ);
  }
  getOverflow2D(&maxOverflow);
  if (logger_->debugCheck(GRT, "grtSteps", 1)) {
    logger_->report("After congestion-driven RSMT");
  }

  // New rip-up and reroute L via-guided
  {
    const DebugScopedTimer timer(timings.new_route_l,
                                 logger_,
                                 GRT,
                                 "timer",
                                 1,
                                 "Via-guided routeLAll: {}");
    newrouteLAll(false, true);
  }
  getOverflow2D(&maxOverflow);
  if (logger_->debugCheck(GRT, "grtSteps", 1)) {
    logger_->report("After newRouteLAll");
  }

  if (congestion_only_) {
    graph2d_.addEstUsageToUsage();
    graph2d_.InitEstUsage();
    check2DEdgesUsage();
    getOverflow2Dmaze(&maxOverflow, &tUsage);
    has_2D_overflow_ = total_overflow_ > 0;
    reportRunMetrics(timings, 0, 0);
    net_ids_.clear();
    return;
  }

  // Rip-up and reroute using spiral route
  {
    const DebugScopedTimer timer(
        timings.spiral, logger_, GRT, "timer", 1, "Spiral routing: {}");
    spiralRouteAll();
  }
  if (logger_->debugCheck(GRT, "grtSteps", 1)) {
    logger_->report("After spiralRouteAll");
  }

  // Rip-up a tree edge according to its ripup type and Z-route it
  {
    const DebugScopedTimer timer(
        timings.route_z, logger_, GRT, "timer", 1, "Initial routeZAll: {}");
    newrouteZAll(10);
  }
  int past_cong = getOverflow2D(&maxOverflow);

  if (logger_->debugCheck(GRT, "grtSteps", 1)) {
    logger_->report("After newRouteZAll");
  }

  convertToMazeroute();

  int enlarge_ = 10;
  int newTH = 10;
  bool stopDEC = false;
  int upType = 1;

  costheight_ = COSHEIGHT;
  if (maxOverflow > 700) {
    costheight_ = 8;
    logistic_coef = 1.33;
    VIA = 0;
    THRESH_M = 0;
    CSTEP1 = 30;
  }

  for (int i = 0; i < LVIter; i++) {
    const DebugScopedTimer timer(
        timings.monotonic, logger_, GRT, "timer", 1, "Monotonic routing: {}");
    logistic_coef = 2.0 / (1 + log(maxOverflow));
    debugPrint(logger_,
               GRT,
               "patternRouting",
               1,
               "LV routing round {}, enlarge {}.",
               i,
               enlarge_);
    routeMonotonicAll(newTH, enlarge_, logistic_coef);

    past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);

    enlarge_ += 5;
    newTH -= 5;
    newTH = std::max(newTH, 1);
  }

  if (routeAroundBlockedEdges()) {
    past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);
  }

  graph2d_.InitEstUsage();

  int i = 1;
  costheight_ = COSHEIGHT;
  enlarge_ = ENLARGE;
  int ripup_threshold = Ripvalue;

  minofl = total_overflow_;
  stopDEC = false;

  slope = 20;
  L = 1;

  graph2d_.InitLastUsage(upType);
  if (total_overflow_ > 0 && overflow_iterations_ > 0 && verbose_) {
    logger_->info(GRT, 101, "Running extra iterations to remove congestion.");
  }

  if (useSnapshotBatchRouting(net_ids_.size())
      && ((total_overflow_ < kSnapshotLowOverflowForSerialCleanup
           && maxOverflow < kSnapshotLowMaxOverflowForSerialCleanup)
          || total_overflow_ < net_ids_.size())) {
    snapshot_batch_disabled_for_run_ = true;
  }

  // debug mode Rectilinear Steiner Tree before overflow iterations
  if (debug_->isOn() && debug_->rectilinearSTree) {
    for (const int& netID : net_ids_) {
      if (nets_[netID]->getDbNet() == debug_->net) {
        logger_->report("RST Tree before congestion iterations");
        StTreeVisualization(sttrees_[netID], nets_[netID], false);
      }
    }
  }

  SaveLastRouteLen();

  const int max_overflow_increases = 25;

  float slack_th = std::numeric_limits<float>::lowest();

  // set overflow_increases as -1 since the first iteration always sum 1
  int overflow_increases = -1;
  int last_total_overflow = 0;
  // Soft-NDR demotion. When the overflow iterations fail to make progress --
  // the minimum overflow stagnates for more than kSoftNdrStagnantTh iterations,
  // or the loop runs past kSoftNdrMaxIter iterations -- demote every congested
  // NDR net to soft-NDR and restart the overflow loop.
  constexpr int kSoftNdrStagnantTh = 10;
  constexpr int kSoftNdrMaxIter = 15;
  float overflow_reduction_percent = -1;
  // Iterations since the minimum overflow last improved.
  int minofl_stagnant = 0;
  const int initial_thresh_m = THRESH_M;
  const int initial_via = VIA;
  const float initial_logistic_coef = logistic_coef;
  {
    const DebugScopedTimer timer(timings.overflow_iterations,
                                 logger_,
                                 GRT,
                                 "timer",
                                 1,
                                 "Congestion iterations: {}");
    // Restored by the first soft-NDR demotion, discarding the detours found
    // while the NDR nets were congested
    std::vector<StTree> initial_sttrees;
    if (has_non_soft_ndr_nets_ && total_overflow_ > 0
        && overflow_iterations_ > 0) {
      initial_sttrees = saveInitialRoutes();
    }
    while (total_overflow_ > 0 && i <= overflow_iterations_
           && overflow_increases <= max_overflow_increases) {
      if (verbose_) {
        logger_->info(
            GRT, 102, "Start extra iteration {}/{}", i, overflow_iterations_);
      }

      if (THRESH_M > 15) {
        THRESH_M -= thStep1;
      } else if (THRESH_M >= 2) {
        THRESH_M -= thStep2;
      } else {
        THRESH_M = 0;
      }
      THRESH_M = std::max(THRESH_M, 0);

      if (total_overflow_ > 2000) {
        enlarge_ += ESTEP1;  // ENLARGE+(i-1)*ESTEP;
        cost_step = CSTEP1;
      } else if (total_overflow_ < 500) {
        cost_step = CSTEP3;
        enlarge_ += ESTEP3;
        ripup_threshold = -1;
      } else {
        cost_step = CSTEP2;
        enlarge_ += ESTEP2;
      }
      graph2d_.updateCongestionHistory(upType, ahth_, stopDEC, max_adj);

      if (total_overflow_ > 15000 && maxOverflow > 400) {
        enlarge_ = std::max(x_grid_, y_grid_) / 30;
        slope = BIG_INT;
        if (i == 5) {
          VIA = 0;
          logistic_coef = 1.33;
          ripup_threshold = -1;
        } else if (i > 6) {
          if (i % 2 == 0) {
            logistic_coef += 0.5;
          }
        }
        if (i > 10) {
          ripup_threshold = 0;
        }
      }

      enlarge_ = std::min(enlarge_, x_grid_ / 2);
      costheight_ += cost_step;
      mazeedge_threshold_ = THRESH_M;

      if (upType == 3) {
        logistic_coef = std::max<float>(2.0 / (1 + log(maxOverflow + max_adj)),
                                        logistic_coef);
      } else {
        logistic_coef
            = std::max<float>(2.0 / (1 + log(maxOverflow)), logistic_coef);
      }

      if (i == 8) {
        L = 0;
        upType = 2;
        graph2d_.InitLastUsage(upType);
      }

      if (maxOverflow == 1) {
        ripup_threshold = -1;
        slope = 5;
      }

      if (maxOverflow > 300 && past_cong > 15000) {
        L = 0;
      }

      const int snapshot_batch_count_before = snapshot_batch_count_;
      auto cost_params = CostParams(logistic_coef, costheight_, slope);
      mazeRouteMSMD(i,
                    enlarge_,
                    ripup_threshold,
                    mazeedge_threshold_,
                    !(i % 3),
                    VIA,
                    L,
                    cost_params,
                    slack_th);

      int last_cong = past_cong;
      past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);

      if (minofl > past_cong) {
        minofl = past_cong;
        minoflrnd = i;
        minofl_stagnant = 0;
      } else {
        minofl_stagnant++;
      }

      if (i == 8) {
        L = 1;
      }

      i++;

      if (past_cong < 200 && i > 30 && upType == 2 && max_adj <= 20) {
        upType = 4;
        stopDEC = true;
      }

      if (maxOverflow < 150) {
        if (i == 20 && past_cong > 200) {
          L = 0;
          slope = 5;
          auto cost_params = CostParams(logistic_coef, costheight_, slope);
          mazeRouteMSMD(i,
                        enlarge_,
                        ripup_threshold,
                        mazeedge_threshold_,
                        !(i % 3),
                        VIA,
                        L,
                        cost_params,
                        slack_th);
          last_cong = past_cong;
          past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);

          graph2d_.str_accu(12);
          L = 1;
          stopDEC = false;
          slope = 3;
          upType = 2;
        }
        if (i == 35 && tUsage > 800000) {
          graph2d_.str_accu(25);
        }
        if (i == 50 && tUsage > 800000) {
          graph2d_.str_accu(40);
        }
      }

      if (i > 50) {
        upType = 4;
        if (i > 70) {
          stopDEC = true;
        }
      }

      if (past_cong > 0.7 * last_cong) {
        costheight_ += CSTEP3;
      }

      if (past_cong >= last_cong) {
        VIA = 0;
      }

      if (checkSnapshotConvergence(
              past_cong, bmfl, bwcnt, i, snapshot_batch_count_before)) {
        break;
      }

      if (!snapshot_cleanup_active_) {
        if (past_cong < bmfl) {
          bwcnt = 0;
          if (i > 140 || (i > 80 && past_cong < 20)) {
            copyRS();
            bmfl = past_cong;

            L = 0;
            auto cost_params = CostParams(logistic_coef, costheight_, slope);
            mazeRouteMSMD(i,
                          enlarge_,
                          ripup_threshold,
                          mazeedge_threshold_,
                          !(i % 3),
                          VIA,
                          L,
                          cost_params,
                          slack_th);
            last_cong = past_cong;
            past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);
            if (past_cong < last_cong) {
              copyRS();
              bmfl = past_cong;
            }
            L = 1;
            if (minofl > past_cong) {
              minofl = past_cong;
              minoflrnd = i;
              minofl_stagnant = 0;
            }
          }
        } else {
          bwcnt++;
        }

        if (bmfl > 10) {
          if (bmfl > 30 && bmfl < 72 && bwcnt > 50) {
            break;
          }
          if (bmfl < 30 && bwcnt > 50) {
            break;
          }
        }
      }

      if (i >= mazeRound) {
        getOverflow2Dmaze(&maxOverflow, &tUsage);
        break;
      }

      if (total_overflow_ > last_total_overflow) {
        overflow_increases++;
      }
      if (last_total_overflow > 0) {
        overflow_reduction_percent
            = std::max(overflow_reduction_percent,
                       1 - ((float) total_overflow_ / last_total_overflow));
      }

      last_total_overflow = total_overflow_;

      if (logger_->debugCheck(GRT, "congestionIterations", 1)) {
        logger_->report(
            "=== Congestion Iteration {} - TotalCongestion {} - "
            "CongestionIter {} - CongestionIncreases {} - MaxCongIncr {} ===",
            i,
            total_overflow_,
            overflow_iterations_,
            overflow_increases,
            max_overflow_increases);
      }

      // When the overflow iterations fail to make progress (the minimum
      // overflow stagnates, or the loop runs past kSoftNdrMaxIter) demote every
      // congested NDR net to soft-NDR and restart the loop.
      if (total_overflow_ > 0
          && (minofl_stagnant > kSoftNdrStagnantTh || i > kSoftNdrMaxIter)) {
        // Recompute the NDR nets currently involved in congestion (nets already
        // demoted to soft-NDR are skipped).
        computeCongestedNDRnets();

        std::vector<int> net_ids = graph2d_.getCongestedNDRnetsByFraction(1.0);

        // Only apply soft NDR if there are NDR nets involved in congestion
        if (!net_ids.empty()) {
          // Apply the soft NDR to the selected list of nets
          applySoftNDR(net_ids);

          // Reset loop parameters
          minofl_stagnant = 0;
          i = 1;
          costheight_ = COSHEIGHT;
          enlarge_ = ENLARGE;
          ripup_threshold = Ripvalue;
          stopDEC = false;

          slope = 20;
          L = 1;

          if (!initial_sttrees.empty()) {
            // Only the first demotion restores the initial routing, so later
            // demotions keep the progress made since the first one
            restoreInitialRoutes(std::move(initial_sttrees));
            past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);
            debugPrint(logger_,
                       GRT,
                       "softNDR",
                       1,
                       "Overflow iterations restarted from the initial "
                       "routing. Total overflow: {} before the restart, {} "
                       "after.",
                       last_total_overflow,
                       total_overflow_);

            // The best routing saved by copyRS predates the restart
            freeRR();

            THRESH_M = initial_thresh_m;
            VIA = initial_via;
            logistic_coef = initial_logistic_coef;
            upType = 1;
            minofl = total_overflow_;
            minoflrnd = 0;
            bmfl = BIG_INT;
            bwcnt = 0;
            slack_th = std::numeric_limits<float>::lowest();
            overflow_increases = -1;
            last_total_overflow = 0;
          } else {
            overflow_increases = 0;
            minofl = total_overflow_;
            bmfl = minofl;
          }

          // Increase maze route 3D threshold to fix bad routes
          long_edge_len = BIG_INT;
        }
      }

      // generate DRC report each interval
      if (congestion_report_iter_step_
          && i % congestion_report_iter_step_ == 0) {
        saveCongestion(i);
      }
    }  // end overflow iterations
  }

  // Debug mode Tree 2D after overflow iterations
  if (debug_->isOn() && debug_->tree2D) {
    for (const int& netID : net_ids_) {
      if (nets_[netID]->getDbNet() == debug_->net) {
        logger_->report("Tree 2D after congestion iterations");
        StTreeVisualization(sttrees_[netID], nets_[netID], false);
      }
    }
  }

  has_2D_overflow_ = total_overflow_ > 0;

  if (minofl > 0) {
    debugPrint(logger_,
               GRT,
               "congestionIterations",
               1,
               "Minimal congestion {} occurring at round {}.",
               minofl,
               minoflrnd);
    copyBR();
  }

  if (overflow_increases > max_overflow_increases) {
    if (verbose_) {
      logger_->warn(
          GRT,
          230,
          "Congestion iterations cannot increase congestion, reached the "
          "maximum number of times the total congestion can be increased.");
    }
  }

  int finallength = 0;
  int numVia = 0;
  {
    const DebugScopedTimer timer(
        timings.finalization, logger_, GRT, "timer", 1, "Finalization: {}");
    freeRR();

    removeLoops();

    past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);

    layerAssignment();

    getOverflow3D();

    if (logger_->debugCheck(GRT, "grtSteps", 1)) {
      logger_->report("After LayerAssignment - 2D/3D cong: {}/{}",
                      past_cong,
                      total_overflow_);
    }

    // Mismatch between 2D and 3D congestion related to NDR nets. An NDR
    // deficit left in 2D may or may not become 3D overflow, as layer
    // assignment can fit nets the first-fit 2D reservations could not, so it
    // is checked even when the totals happen to match.
    if (past_cong != total_overflow_ || graph2d_.getTotalNDRDeficit() > 0) {
      disableNDRForCongestedNets(net_ids_);
      long_edge_len = BIG_INT;
      past_cong = getOverflow2Dmaze(&maxOverflow, &tUsage);
      getOverflow3D();
    }

    costheight_ = 3;
    via_cost_ = 1;

    if (canRunMaze3D(past_cong)) {
      // Increase ripup threshold if res-aware is enabled
      if (enable_resistance_aware_) {
        long_edge_len = BIG_INT;
        short_edge_len = BIG_INT;
      }

      mazeRouteMSMDOrder3D(enlarge_, 0, long_edge_len);
      mazeRouteMSMDOrder3D(enlarge_, 0, short_edge_len);
    }

    // Disable estimate parasitics for grt incremental steps with
    // resistance-aware strategy to prevent issues during repair design and
    // repair timing
    en_estimate_parasitics_ = false;

    if (logger_->debugCheck(GRT, "grtSteps", 1)) {
      getOverflow3D();
      logger_->report("After MazeRoute3D - 3Dcong: {}", total_overflow_);
    }

    fillVIA();
    finallength = getOverflow3D();
    numVia = threeDVIA();
    checkRoute3D();
    ensurePinCoverage();
  }

  reportRunMetrics(timings, numVia, finallength);

  // Debug mode Tree 3D after layer assignament
  if (debug_->isOn() && debug_->tree3D) {
    for (const int& netID : net_ids_) {
      if (nets_[netID]->getDbNet() == debug_->net) {
        logger_->report("Tree 3D after maze route 3D");
        StTreeVisualization(sttrees_[netID], nets_[netID], true);
      }
    }
  }

  forEachRoute(on_route);
  net_ids_.clear();
}

void FastRouteCore::applySoftNDR(const std::vector<int>& net_ids)
{
  for (auto net_id : net_ids) {
    logger_->warn(GRT,
                  273,
                  "Disabled NDR (to reduce congestion) for net: {}",
                  nets_[net_id]->getName());

    // Remove the usage of all the edges involved with this net
    updateSoftNDRNetUsage(net_id, -nets_[net_id]->getEdgeCost());

    // Reset the edge cost and layer edge cost to 1
    setSoftNDR(net_id);

    // Update the usage of all the edges involved with this net considering
    // the new edge cost
    updateSoftNDRNetUsage(net_id, nets_[net_id]->getEdgeCost());
  }
}

void FastRouteCore::setSoftNDR(const int net_id)
{
  nets_[net_id]->setIsSoftNDR(true);
  nets_[net_id]->setEdgeCost(1);
}

std::vector<StTree> FastRouteCore::saveInitialRoutes() const
{
  std::vector<StTree> initial_sttrees;
  initial_sttrees.reserve(net_ids_.size());
  for (const int net_id : net_ids_) {
    initial_sttrees.push_back(sttrees_[net_id]);
  }
  return initial_sttrees;
}

void FastRouteCore::restoreInitialRoutes(std::vector<StTree> initial_sttrees)
{
  // Remove the usage of every net before re-adding any, so the NDR nets
  // reserve capacity against the restored routes only
  for (const int net_id : net_ids_) {
    updatePlanarNetUsage(
        sttrees_[net_id], nets_[net_id], -nets_[net_id]->getEdgeCost());
  }

  for (size_t idx = 0; idx < net_ids_.size(); idx++) {
    const int net_id = net_ids_[idx];
    sttrees_[net_id] = std::move(initial_sttrees[idx]);
    updatePlanarNetUsage(
        sttrees_[net_id], nets_[net_id], nets_[net_id]->getEdgeCost());
    nets_[net_id]->setIsCritical(false);
  }

  graph2d_.InitLastUsage(1);
}

void FastRouteCore::computeCongestedNDRnets()
{
  // Clear the old list first
  graph2d_.clearCongestedNDRnets();

  // Compute all NDR nets to identify those in congestion
  for (auto net_id : net_ids_) {
    FrNet* net = nets_[net_id];

    // Ignore non-NDR and soft-NDR nets
    if (net->getDbNet()->getNonDefaultRule() == nullptr || net->isSoftNDR()) {
      continue;
    }

    // Access the routing tree edges for this net
    std::vector<TreeEdge>& treeedges = sttrees_[net_id].edges;
    const int num_edges = sttrees_[net_id].num_edges();

    uint16_t num_congested_edges = 0;

    // Iterate through all edges in the net's routing tree
    for (int edgeID = 0; edgeID < num_edges; edgeID++) {
      TreeEdge* treeedge = &(treeedges[edgeID]);
      // Only process edges that have actual routing
      if (treeedge->len > 0 || treeedge->route.routelen > 0) {
        int routeLen = treeedge->route.routelen;
        std::vector<GPoint3D>& grids = treeedge->route.grids;

        // Check route
        for (int i = 0; i < routeLen; i++) {
          if (grids[i].x == grids[i + 1].x) {  // vertical
            const int min_y = std::min(grids[i].y, grids[i + 1].y);
            // Increment congested edges if have overflow, or if the net
            // fits no single layer there
            if (graph2d_.getOverflowV(grids[i].x, min_y) > 0
                || graph2d_.getNDRDeficit(
                       net, grids[i].x, min_y, EdgeDirection::Vertical)
                       > 0) {
              num_congested_edges++;
            }
          } else {  // horizontal
            const int min_x = std::min(grids[i].x, grids[i + 1].x);
            if (graph2d_.getOverflowH(min_x, grids[i].y) > 0
                || graph2d_.getNDRDeficit(
                       net, min_x, grids[i].y, EdgeDirection::Horizontal)
                       > 0) {
              num_congested_edges++;
            }
          }
        }
      }
    }
    if (num_congested_edges > 0) {
      // Include the NDR net in the list
      graph2d_.addCongestedNDRnet(net_id, num_congested_edges);
      if (logger_->debugCheck(GRT, "softNDR", 1)) {
        logger_->report("Congested NDR net: {} Edges: {}",
                        net->getName(),
                        num_congested_edges);
      }
    }
  }

  // Sort the congested NDR nets according to the priorities
  graph2d_.sortCongestedNDRnets();
}

void FastRouteCore::updateSoftNDRNetUsage(const int net_id, const int edge_cost)
{
  updatePlanarNetUsage(sttrees_[net_id], nets_[net_id], edge_cost);
}

// Update 3D edge usage for a net by multiplying each segment's layer_edge_cost
// by `cost` (use +1 to add, -1 to subtract). Via transitions are skipped.
void FastRouteCore::updateNet3DUsage(const int net_id, const int cost)
{
  FrNet* net = nets_[net_id];
  const auto& treeedges = sttrees_[net_id].edges;
  const int num_edges = sttrees_[net_id].num_edges();

  for (int edgeID = 0; edgeID < num_edges; edgeID++) {
    const TreeEdge& treeedge = treeedges[edgeID];
    if (treeedge.route.routelen <= 0 || treeedge.route.grids.empty()) {
      continue;
    }
    const std::vector<GPoint3D>& grids = treeedge.route.grids;
    for (int i = 0; i < treeedge.route.routelen; i++) {
      // Skip via transitions (layer changes)
      if (grids[i].layer != grids[i + 1].layer) {
        continue;
      }
      const int8_t layer_cost = net->getLayerEdgeCost(grids[i].layer);
      if (grids[i].x == grids[i + 1].x) {  // vertical segment
        const int min_y = std::min(grids[i].y, grids[i + 1].y);
        updateEdge3DUsage(grids[i].x,
                          min_y,
                          grids[i].layer,
                          EdgeDirection::Vertical,
                          cost * layer_cost);
      } else if (grids[i].y == grids[i + 1].y) {  // horizontal segment
        const int min_x = std::min(grids[i].x, grids[i + 1].x);
        updateEdge3DUsage(min_x,
                          grids[i].y,
                          grids[i].layer,
                          EdgeDirection::Horizontal,
                          cost * layer_cost);
      }
    }
  }
}

// Disable NDR for any net in `net_ids` that has an active NDR rule and is
// found to occupy at least one congested edge. 3D edge usage in
// h_edges_3D_ / v_edges_3D_ is also updated when running in incremental GRT
// mode or after layer assignment (3D stage).
void FastRouteCore::disableNDRForCongestedNets(const std::vector<int>& net_ids)
{
  // Collect NDR nets from the supplied list that sit on a congested 2D edge
  std::vector<int> congested_ndr_ids;
  for (const int net_id : net_ids) {
    FrNet* net = nets_[net_id];

    // Skip non-NDR nets and nets already demoted to soft-NDR
    if (net->getDbNet()->getNonDefaultRule() == nullptr || net->isSoftNDR()) {
      continue;
    }

    const int num_edges = sttrees_[net_id].num_edges();
    bool is_congested = false;

    for (int edgeID = 0; edgeID < num_edges && !is_congested; edgeID++) {
      const TreeEdge& treeedge = sttrees_[net_id].edges[edgeID];
      if (treeedge.route.routelen <= 0 || treeedge.route.grids.empty()) {
        continue;
      }
      const std::vector<GPoint3D>& grids = treeedge.route.grids;
      for (int i = 0; i < treeedge.route.routelen && !is_congested; i++) {
        // Skip via transitions (layer changes)
        if (grids[i].layer != grids[i + 1].layer) {
          continue;
        }
        if (grids[i].x == grids[i + 1].x) {  // vertical segment
          const int min_y = std::min(grids[i].y, grids[i + 1].y);
          bool overflow_3d
              = (v_edges_3D_[grids[i].layer][min_y][grids[i].x].cap
                 - v_edges_3D_[grids[i].layer][min_y][grids[i].x].usage)
                < 0;
          is_congested
              = graph2d_.getOverflowV(grids[i].x, min_y) > 0 || overflow_3d;
        } else {  // horizontal segment
          const int min_x = std::min(grids[i].x, grids[i + 1].x);
          bool overflow_3d
              = (h_edges_3D_[grids[i].layer][grids[i].y][min_x].cap
                 - h_edges_3D_[grids[i].layer][grids[i].y][min_x].usage)
                < 0;
          is_congested
              = graph2d_.getOverflowH(min_x, grids[i].y) > 0 || overflow_3d;
        }
      }
    }

    if (is_congested) {
      congested_ndr_ids.push_back(net_id);
    }
  }

  if (congested_ndr_ids.empty()) {
    return;
  }

  logger_->warn(GRT,
                297,
                "Disabling NDR for {} congested nets",
                congested_ndr_ids.size());

  // Whether to also correct 3D edge usage (true once 3D routes exist)
  const bool update_3d = is_incremental_grt_ || is_3d_step_;

  for (const int net_id : congested_ndr_ids) {
    if (update_3d) {
      // Remove old per-layer NDR cost from 3D edges before edge cost changes
      updateNet3DUsage(net_id, -1);
    }

    // Update 2D usage, reset edge cost to 1, and emit the warning
    applySoftNDR({net_id});

    if (update_3d) {
      // Re-add 3D usage with the new unit cost (getLayerEdgeCost now returns 1)
      updateNet3DUsage(net_id, 1);
    }
  }
}

// Variant of disableNDRNets that uses pre-converted grid segments
// (x0,y0,x1,y1,layer) instead of sttrees. Used when sttrees are not yet
// populated (e.g., repairAntennas starting from an uninitialized state).
void FastRouteCore::disableNDRNetsFromGridRoutes(
    const std::vector<std::pair<int, std::vector<std::array<int, 5>>>>&
        net_segs)
{
  for (const auto& [net_id, segs] : net_segs) {
    FrNet* net = nets_[net_id];

    // Skip nets already demoted to soft-NDR
    if (net->isSoftNDR()) {
      continue;
    }

    // Check if any grid segment occupies a congested 2D edge
    bool is_congested = false;
    for (const auto& seg : segs) {
      const int x0 = seg[0], y0 = seg[1], x1 = seg[2], y1 = seg[3];
      if (y0 == y1) {  // horizontal segment
        for (int x = x0; x < x1 && !is_congested; x++) {
          is_congested = graph2d_.getOverflowH(x, y0) > 0;
        }
      } else {  // vertical segment
        for (int y = y0; y < y1 && !is_congested; y++) {
          is_congested = graph2d_.getOverflowV(x0, y) > 0;
        }
      }
    }

    if (!is_congested) {
      continue;
    }

    logger_->warn(GRT,
                  296,
                  "Disabled NDR (to reduce congestion) for net: {}",
                  net->getName());

    // Remove old 2D+3D usage with the current (NDR) edge cost
    for (const auto& seg : segs) {
      updateEdge2DAnd3DUsage(
          seg[0], seg[1], seg[2], seg[3], seg[4], -1, net->getDbNet());
    }

    // Demote to soft-NDR (edge_cost → 1, is_soft_ndr → true)
    setSoftNDR(net_id);

    // Re-add 2D+3D usage with the new unit edge cost
    for (const auto& seg : segs) {
      updateEdge2DAnd3DUsage(
          seg[0], seg[1], seg[2], seg[3], seg[4], 1, net->getDbNet());
    }
  }
}

void FastRouteCore::setVerbose(bool v)
{
  verbose_ = v;
}

void FastRouteCore::setAllowCongestion(bool allow_congestion)
{
  allow_congestion_ = allow_congestion;
}

void FastRouteCore::setCriticalNetsPercentage(float u)
{
  critical_nets_percentage_ = u;
}

void FastRouteCore::setResAwareNetsPercentage(float percentage)
{
  res_aware_nets_percentage_ = percentage;
  is_fixed_nets_percentage_ = true;
}

void FastRouteCore::setOverflowIterations(int iterations)
{
  overflow_iterations_ = iterations;
}

void FastRouteCore::setCongestionReportIterStep(int congestion_report_iter_step)
{
  congestion_report_iter_step_ = congestion_report_iter_step;
}

void FastRouteCore::setResistanceAware(bool resistance_aware)
{
  enable_resistance_aware_ = resistance_aware;
  if (!resistance_aware) {
    resistance_aware_ = false;
  }
  en_estimate_parasitics_ = true;
}

void FastRouteCore::setCongestionReportFile(const char* congestion_file_name)
{
  congestion_file_name_ = congestion_file_name;
}

void FastRouteCore::setGridMax(int x_max, int y_max)
{
  x_grid_max_ = x_max;
  y_grid_max_ = y_max;
}

void FastRouteCore::setDetourPenalty(int penalty)
{
  detour_penalty_ = penalty;
}

std::vector<int> FastRouteCore::getOriginalResources()
{
  std::vector<int> original_resources(num_layers_);
#pragma omp parallel for num_threads(num_threads_)
  for (int l = 0; l < num_layers_; l++) {
    int original_resource = 0;
    bool is_horizontal
        = layer_directions_[l] == odb::dbTechLayerDir::HORIZONTAL;
    if (is_horizontal) {
      for (int i = 0; i < y_grid_; i++) {
        for (int j = 0; j < x_grid_ - 1; j++) {
          original_resource += h_edges_3D_[l][i][j].real_cap;
        }
      }
    } else {
      for (int i = 0; i < y_grid_ - 1; i++) {
        for (int j = 0; j < x_grid_; j++) {
          original_resource += v_edges_3D_[l][i][j].real_cap;
        }
      }
    }
    original_resources[l] = original_resource;
  }

  return original_resources;
}

void FastRouteCore::computeCongestionInformation()
{
  cap_per_layer_.resize(num_layers_);
  usage_per_layer_.resize(num_layers_);
  overflow_per_layer_.resize(num_layers_);
  max_h_overflow_.resize(num_layers_);
  max_v_overflow_.resize(num_layers_);

#pragma omp parallel for num_threads(num_threads_)
  for (int l = 0; l < num_layers_; l++) {
    int cap_per_layer = 0;
    int usage_per_layer = 0;
    int overflow_per_layer = 0;
    int max_h_overflow = 0;
    int max_v_overflow = 0;

    for (int i = 0; i < y_grid_; i++) {
      for (int j = 0; j < x_grid_ - 1; j++) {
        cap_per_layer += h_edges_3D_[l][i][j].cap;
        usage_per_layer += h_edges_3D_[l][i][j].usage;

        const int overflow
            = h_edges_3D_[l][i][j].usage - h_edges_3D_[l][i][j].cap;
        if (overflow > 0) {
          overflow_per_layer += overflow;
          max_h_overflow = std::max(max_h_overflow, overflow);
        }
      }
    }
    for (int i = 0; i < y_grid_ - 1; i++) {
      for (int j = 0; j < x_grid_; j++) {
        cap_per_layer += v_edges_3D_[l][i][j].cap;
        usage_per_layer += v_edges_3D_[l][i][j].usage;

        const int overflow
            = v_edges_3D_[l][i][j].usage - v_edges_3D_[l][i][j].cap;
        if (overflow > 0) {
          overflow_per_layer += overflow;
          max_v_overflow = std::max(max_v_overflow, overflow);
        }
      }
    }

    cap_per_layer_[l] = cap_per_layer;
    usage_per_layer_[l] = usage_per_layer;
    overflow_per_layer_[l] = overflow_per_layer;
    max_h_overflow_[l] = max_h_overflow;
    max_v_overflow_[l] = max_v_overflow;
  }
}

////////////////////////////////////////////////////////////////

const char* FrNet::getName() const
{
  return getNetName(getDbNet());
}

////////////////////////////////////////////////////////////////
void FastRouteCore::setDebugOn(
    std::unique_ptr<AbstractFastRouteRenderer> renderer)
{
  debug_->renderer = std::move(renderer);
}
void FastRouteCore::setDebugSteinerTree(bool steinerTree)
{
  debug_->steinerTree = steinerTree;
}
void FastRouteCore::setDebugTree2D(bool tree2D)
{
  debug_->tree2D = tree2D;
}
void FastRouteCore::setDebugTree3D(bool tree3D)
{
  debug_->tree3D = tree3D;
}
void FastRouteCore::setDebugEdges3D(bool edges3D)
{
  debug_->edges3D = edges3D;
}
void FastRouteCore::setDebugNet(const odb::dbNet* net)
{
  debug_->net = net;
}
void FastRouteCore::setDebugRectilinearSTree(bool rectiliniarSTree)
{
  debug_->rectilinearSTree = rectiliniarSTree;
}
void FastRouteCore::setSttInputFilename(const char* file_name)
{
  debug_->sttInputFileName = std::string(file_name);
}
bool FastRouteCore::hasSaveSttInput()
{
  return !debug_->sttInputFileName.empty();
}
std::string FastRouteCore::getSttInputFileName()
{
  return debug_->sttInputFileName;
}
const odb::dbNet* FastRouteCore::getDebugNet()
{
  return debug_->net;
}

void FastRouteCore::steinerTreeVisualization(const stt::Tree& stree, FrNet* net)
{
  if (!debug_->isOn()) {
    return;
  }
  fastrouteRender()->highlight(net);
  fastrouteRender()->setIs3DVisualization(
      false);  //()isnt 3D because is steiner tree generated by stt
  fastrouteRender()->setSteinerTree(stree);
  fastrouteRender()->setTreeStructure(TreeStructure::steinerTreeByStt);
  fastrouteRender()->redrawAndPause();
}

void FastRouteCore::StTreeVisualization(const StTree& stree,
                                        FrNet* net,
                                        bool is3DVisualization)
{
  if (!debug_->isOn()) {
    return;
  }
  fastrouteRender()->highlight(net);
  fastrouteRender()->setIs3DVisualization(is3DVisualization);
  fastrouteRender()->setStTreeValues(stree);
  fastrouteRender()->setTreeStructure(TreeStructure::steinerTreeByFastroute);
  fastrouteRender()->redrawAndPause();
}

void FastRouteCore::writeCongestionMap(const std::string& filename)
{
  std::ofstream cong_file;
  cong_file.open(filename);
  cong_file << "x,y,l,capacity,reduction,usage,congestion\n";
  int total_overflow = 0;
  for (int l = 0; l < num_layers_; l++) {
    for (int x = 0; x < x_grid_; x++) {
      for (int y = 0; y < y_grid_; y++) {
        const int cap
            = h_edges_3D_[l][y][x].real_cap + v_edges_3D_[l][y][x].real_cap;
        const int red = h_edges_3D_[l][y][x].red + v_edges_3D_[l][y][x].red;
        const int usage
            = h_edges_3D_[l][y][x].usage + v_edges_3D_[l][y][x].usage;
        const int overflow = std::max(0, usage - (cap - red));
        total_overflow += overflow;

        cong_file << x << "," << y << "," << l << "," << (int) cap << ","
                  << (int) red << "," << usage << "," << overflow << "\n";
      }
    }
  }
  cong_file << "Total congestion: " << total_overflow << "\n";
  cong_file.close();
}

////////////////////////////////////////////////////////////////

int8_t FrNet::getLayerEdgeCost(int layer) const
{
  if (edge_cost_per_layer_ && !is_soft_ndr_) {
    return (*edge_cost_per_layer_)[layer];
  }

  return 1;
}

int FrNet::getPinIdxFromPosition(int x, int y, int count)
{
  int cnt = 1;
  for (int idx = 0; idx < pin_x_.size(); idx++) {
    const int pin_x = pin_x_[idx];
    const int pin_y = pin_y_[idx];

    if (x == pin_x && y == pin_y) {
      if (cnt == count) {
        return idx;
      }
      cnt++;
    }
  }

  return -1;
}

void FrNet::addPin(int x, int y, int layer)
{
  pin_x_.push_back(x);
  pin_y_.push_back(y);
  pin_l_.push_back(layer);
}

void FrNet::reset(odb::dbNet* db_net,
                  bool is_clock,
                  int driver_idx,
                  int8_t edge_cost,
                  int min_layer,
                  int max_layer,
                  float slack,
                  std::vector<int8_t>* edge_cost_per_layer)
{
  db_net_ = db_net;
  is_critical_ = false;
  is_clock_ = is_clock;
  driver_idx_ = driver_idx;
  edge_cost_ = edge_cost;
  min_layer_ = min_layer;
  max_layer_ = max_layer;
  slack_ = slack;
  edge_cost_per_layer_.reset(edge_cost_per_layer);
  pin_x_.clear();
  pin_y_.clear();
  pin_l_.clear();
}

std::vector<std::pair<int, int>> FastRouteCore::treeEdgesCrossingBlockedEdges()
    const
{
  auto blocked = [&](const GPoint3D& a, const GPoint3D& b) {
    if (a.x == b.x) {
      return a.y != b.y && graph2d_.getCapV(a.x, std::min(a.y, b.y)) == 0;
    }
    return graph2d_.getCapH(std::min(a.x, b.x), a.y) == 0;
  };
  std::vector<std::pair<int, int>> jobs;
  for (const int net_id : net_ids_) {
    const auto& edges = sttrees_[net_id].edges;
    for (int edge_id = 0; edge_id < sttrees_[net_id].num_edges(); edge_id++) {
      const Route& route = edges[edge_id].route;
      if (edges[edge_id].len == 0 || route.type != RouteType::MazeRoute) {
        continue;
      }
      for (int k = 0; k < route.routelen; k++) {
        if (blocked(route.grids[k], route.grids[k + 1])) {
          jobs.emplace_back(net_id, edge_id);
          break;
        }
      }
    }
  }
  return jobs;
}

bool FastRouteCore::routeAroundBlockedEdges()
{
  const std::vector<std::pair<int, int>> jobs = treeEdgesCrossingBlockedEdges();
  if (jobs.empty()) {
    return false;
  }
  // A search between gcells in different components could only end by
  // visiting every gcell it can reach, so those jobs keep their route.
  const std::vector<int> component = labelOpenComponents();
  auto label = [&](const GPoint3D& p) {
    return component[static_cast<size_t>(p.y) * x_grid_ + p.x];
  };
  auto endpoints = [&](const std::pair<int, int>& job) {
    const Route& route = sttrees_[job.first].edges[job.second].route;
    return std::pair<const GPoint3D&, const GPoint3D&>(
        route.grids[0], route.grids[route.routelen]);
  };
  std::vector<size_t> searches;
  for (size_t j = 0; j < jobs.size(); j++) {
    const auto [source, target] = endpoints(jobs[j]);
    if (label(source) == label(target)) {
      searches.push_back(j);
    }
  }
  if (searches.empty()) {
    return false;
  }
  std::vector<std::vector<GPoint3D>> paths(jobs.size());
  const int num_searches = static_cast<int>(searches.size());
#pragma omp parallel num_threads( \
        std::clamp(num_threads_, 1, std::min(4, num_searches)))
  {
    const size_t states = 2 * static_cast<size_t>(x_grid_) * y_grid_;
    OpenPathScratch scratch;
    scratch.cost.resize(states);
    scratch.seen.resize(states, 0);
    scratch.from.resize(states);
#pragma omp for schedule(dynamic)
    for (int k = 0; k < num_searches; k++) {
      const size_t j = searches[k];
      const auto [source, target] = endpoints(jobs[j]);
      paths[j] = findOpenPath(source, target, scratch);
    }
  }
  int rerouted = 0;
  for (size_t j = 0; j < jobs.size(); j++) {
    std::vector<GPoint3D>& path = paths[j];
    if (path.empty()) {
      continue;
    }
    FrNet* net = nets_[jobs[j].first];
    const int8_t edge_cost = net->getEdgeCost();
    Route& route = sttrees_[jobs[j].first].edges[jobs[j].second].route;
    auto use = [&](const std::vector<GPoint3D>& grids, int usage) {
      for (size_t k = 0; k + 1 < grids.size(); k++) {
        if (grids[k].x == grids[k + 1].x) {
          if (grids[k].y != grids[k + 1].y) {
            graph2d_.updateUsageV(
                grids[k].x, std::min(grids[k].y, grids[k + 1].y), net, usage);
          }
        } else {
          graph2d_.updateUsageH(
              std::min(grids[k].x, grids[k + 1].x), grids[k].y, net, usage);
        }
      }
    };
    route.grids.resize(route.routelen + 1);
    use(route.grids, -edge_cost);
    use(path, edge_cost);
    route.routelen = path.size() - 1;
    route.grids = std::move(path);
    rerouted++;
  }
  if (rerouted > 0 && verbose_) {
    logger_->info(GRT,
                  1300,
                  "Rerouted {} of {} tree edges that crossed a fully blocked "
                  "edge.",
                  rerouted,
                  jobs.size());
  }
  return rerouted > 0;
}

std::vector<int> FastRouteCore::labelOpenComponents() const
{
  const int nx = x_grid_;
  std::vector<int> component(static_cast<size_t>(nx) * y_grid_, -1);
  std::vector<int> stack;
  int next_label = 0;
  for (size_t start = 0; start < component.size(); start++) {
    if (component[start] != -1) {
      continue;
    }
    component[start] = next_label;
    stack.push_back(static_cast<int>(start));
    while (!stack.empty()) {
      const int cell = stack.back();
      stack.pop_back();
      const int x = cell % nx;
      const int y = cell / nx;
      auto visit = [&](const int neighbor) {
        if (component[neighbor] == -1) {
          component[neighbor] = next_label;
          stack.push_back(neighbor);
        }
      };
      if (x > 0 && graph2d_.getCapH(x - 1, y) > 0) {
        visit(cell - 1);
      }
      if (x < nx - 1 && graph2d_.getCapH(x, y) > 0) {
        visit(cell + 1);
      }
      if (y > 0 && graph2d_.getCapV(x, y - 1) > 0) {
        visit(cell - nx);
      }
      if (y < y_grid_ - 1 && graph2d_.getCapV(x, y) > 0) {
        visit(cell + nx);
      }
    }
    next_label++;
  }
  return component;
}

std::vector<GPoint3D> FastRouteCore::findOpenPath(
    const GPoint3D& source,
    const GPoint3D& target,
    OpenPathScratch& scratch) const
{
  std::vector<int32_t>& cost = scratch.cost;
  std::vector<uint32_t>& seen = scratch.seen;
  std::vector<uint8_t>& from = scratch.from;
  const uint32_t stamp = ++scratch.stamp;
  constexpr int32_t kStep = 1 << 10;
  const int nx = x_grid_;
  auto state = [nx](int x, int y, int vertical) {
    return 2 * (static_cast<size_t>(y) * nx + x) + vertical;
  };
  auto estimate = [&](int x, int y) {
    return kStep * (std::abs(x - target.x) + std::abs(y - target.y));
  };
  // (f, -g, state): the lowest f, then the deepest, then the lowest state
  using Entry = std::tuple<int64_t, int64_t, size_t>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> frontier;
  for (int vertical = 0; vertical < 2; vertical++) {
    const size_t s = state(source.x, source.y, vertical);
    seen[s] = stamp;
    cost[s] = 0;
    from[s] = 0xff;
    frontier.emplace(estimate(source.x, source.y), 0, s);
  }
  constexpr int kDx[4] = {1, -1, 0, 0};
  constexpr int kDy[4] = {0, 0, 1, -1};
  size_t goal = std::numeric_limits<size_t>::max();
  while (!frontier.empty()) {
    const auto [f, neg_g, s] = frontier.top();
    frontier.pop();
    if (-neg_g != cost[s]) {
      continue;
    }
    const int vertical = s & 1;
    const int x = (s / 2) % nx;
    const int y = (s / 2) / nx;
    if (x == target.x && y == target.y) {
      goal = s;
      break;
    }
    for (int d = 0; d < 4; d++) {
      const int qx = x + kDx[d];
      const int qy = y + kDy[d];
      if (qx < 0 || qy < 0 || qx >= x_grid_ || qy >= y_grid_) {
        continue;
      }
      const int q_vertical = d >= 2;
      const bool open_edge = q_vertical
                                 ? graph2d_.getCapV(x, std::min(y, qy)) > 0
                                 : graph2d_.getCapH(std::min(x, qx), y) > 0;
      if (!open_edge) {
        continue;
      }
      const int32_t g = cost[s] + kStep
                        + (from[s] != 0xff && q_vertical != vertical ? 1 : 0);
      const size_t q = state(qx, qy, q_vertical);
      if (seen[q] == stamp && cost[q] <= g) {
        continue;
      }
      seen[q] = stamp;
      cost[q] = g;
      from[q] = static_cast<uint8_t>(static_cast<unsigned>(d)
                                     | (static_cast<unsigned>(vertical) << 2U));
      frontier.emplace(g + estimate(qx, qy), -static_cast<int64_t>(g), q);
    }
  }
  std::vector<GPoint3D> path;
  if (goal == std::numeric_limits<size_t>::max()) {
    return path;
  }
  for (size_t s = goal;;) {
    const int x = (s / 2) % nx;
    const int y = (s / 2) / nx;
    path.push_back({
        .x = static_cast<int16_t>(x),
        .y = static_cast<int16_t>(y),
        .layer = -1,
    });
    if (from[s] == 0xff) {
      break;
    }
    const unsigned packed = from[s];
    const int d = static_cast<int>(packed & 3U);
    s = state(x - kDx[d], y - kDy[d], static_cast<int>((packed >> 2U) & 1U));
  }
  std::ranges::reverse(path);
  return path;
}

}  // namespace grt
