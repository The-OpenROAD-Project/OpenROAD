// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DataType.h"
#include "FastRoute.h"
#include "grt/GRoute.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/MinMax.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "utl/Logger.h"
#include "utl/ServiceRegistry.h"

namespace grt {

class Maze3DTestPeer
{
 public:
  static constexpr int kWindowSize = FastRouteCore::kMaze3DWindowSize;
  static constexpr int kMinParallelNets = FastRouteCore::kMinParallelMaze3DNets;
  static constexpr size_t kMaxScratchCells
      = FastRouteCore::kMaxRetainedScratchCells;

  static int lastMaze3DRollbacks(const FastRouteCore& router)
  {
    return router.last_maze3d_rollbacks_;
  }

  static void setDebugNet(FastRouteCore& router, odb::dbNet* net)
  {
    router.debug_->net = net;
  }

  static int runParallelWithWindow(FastRouteCore& router,
                                   const std::vector<int>& net_ids,
                                   int workers,
                                   int window_size
                                   = FastRouteCore::kMaze3DWindowSize,
                                   int expand = 3,
                                   int ripup_ub = 10,
                                   size_t* max_scratch_cap = nullptr)
  {
    router.getOverflow3D();
    router.clearCongestionDirtyTiles();
    router.invalidateOverflow3D();
    const Maze3DViaCosts via_costs = router.computeMaze3DViaCosts();
    std::vector<Maze3DScratch> scratches(workers);
    for (Maze3DScratch& scratch : scratches) {
      scratch.num_layers = router.num_layers_;
      scratch.wire_step_cost.resize(router.num_layers_);
    }
    const int rec = router.runMaze3DParallel(net_ids,
                                             expand,
                                             /*ripupTHlb=*/0,
                                             ripup_ub,
                                             /*max_reroute_iter=*/0,
                                             via_costs,
                                             scratches,
                                             window_size);
    if (max_scratch_cap != nullptr) {
      size_t cap = 0;
      for (const Maze3DScratch& scratch : scratches) {
        cap = std::max(cap, scratch.nodes.capacity());
      }
      *max_scratch_cap = cap;
    }
    router.getOverflow3D();
    return rec;
  }

  static int getOverflow3D(FastRouteCore& router)
  {
    return router.getOverflow3D();
  }

  static void setViaCost(FastRouteCore& router, int cost)
  {
    router.via_cost_ = cost;
  }

  static void setTree(FastRouteCore& router, int net_id, StTree tree)
  {
    router.sttrees_[net_id] = std::move(tree);
  }

  static StTree getTree(const FastRouteCore& router, int net_id)
  {
    return router.sttrees_[net_id];
  }

  static void initializeResistanceAware(FastRouteCore& router)
  {
    router.preProcessTechLayers();
  }

  static FrNet* getNet(const FastRouteCore& router, int net_id)
  {
    return router.nets_[net_id];
  }

  static void routeResistanceAware(FastRouteCore& router)
  {
    router.mazeRouteMSMDOrder3D(
        /*expand=*/3, /*ripupTHlb=*/0, /*ripupTHub=*/10);
  }

  static void route(FastRouteCore& router,
                    const std::vector<int>& net_ids,
                    int expand = 3,
                    int ripup_ub = 10,
                    std::vector<PendingGraphUpdate>* pending = nullptr,
                    int ripup_lb = 0)
  {
    router.getOverflow3D();
    router.clearCongestionDirtyTiles();
    router.tree_order_pv_.clear();
    for (int net_id : net_ids) {
      OrderNetPin order{};
      order.treeIndex = net_id;
      router.tree_order_pv_.push_back(order);
    }
    router.maze_3d_scratch_.pending_updates = pending;
    router.mazeRouteMSMDOrder3D(expand, ripup_lb, ripup_ub);
    router.maze_3d_scratch_.pending_updates = nullptr;
    if (pending == nullptr) {
      router.getOverflow3D();
    }
  }

  static std::set<std::pair<int, int>> dirtyTiles(FastRouteCore& router)
  {
    std::set<std::pair<int, int>> tiles;
    for (const odb::Point& pt : router.congestion_dirty_tiles_) {
      tiles.emplace(pt.x(), pt.y());
    }
    return tiles;
  }

  static void flushPending(FastRouteCore& router,
                           std::span<const PendingGraphUpdate> updates,
                           bool inv)
  {
    if (inv) {
      router.invalidateOverflow3D();
    }
    router.applyPendingGraphUpdates(updates);
    router.getOverflow3D();
  }

  static std::pair<int, int> edgeUsage(const FastRouteCore& router,
                                       int x,
                                       int y,
                                       int layer,
                                       bool vertical)
  {
    return vertical ? std::pair{router.graph2d_.getUsageV(x, y),
                                router.v_edges_3D_[layer][y][x].usage}
                    : std::pair{router.graph2d_.getUsageH(x, y),
                                router.h_edges_3D_[layer][y][x].usage};
  }

  static std::vector<int> getUsage(const FastRouteCore& router,
                                   bool include_3d = true)
  {
    std::vector<int> result;
    for (int y = 0; y < router.y_grid_; y++) {
      for (int x = 0; x < router.x_grid_ - 1; x++) {
        result.push_back(router.graph2d_.getUsageH(x, y));
        for (int layer = 0; include_3d && layer < router.num_layers_; layer++) {
          result.push_back(router.h_edges_3D_[layer][y][x].usage);
        }
      }
    }
    for (int y = 0; y < router.y_grid_ - 1; y++) {
      for (int x = 0; x < router.x_grid_; x++) {
        result.push_back(router.graph2d_.getUsageV(x, y));
        for (int layer = 0; include_3d && layer < router.num_layers_; layer++) {
          result.push_back(router.v_edges_3D_[layer][y][x].usage);
        }
      }
    }
    return result;
  }

  struct SearchState
  {
    bool source_empty;
    bool destination_marks_clear;
    bool region_clear;
  };

  static SearchState getSearchState(const FastRouteCore& router)
  {
    const auto marked = [](bool value) { return value; };
    const auto dest_marked
        = [](const Maze3DNode& node) { return node.is_dest != 0; };
    return {
        .source_empty = router.maze_3d_scratch_.src_heap.empty(),
        .destination_marks_clear
        = !std::ranges::any_of(router.maze_3d_scratch_.nodes, dest_marked),
        .region_clear = !std::any_of(
            router.in_region_.data(),
            router.in_region_.data() + router.in_region_.num_elements(),
            marked),
    };
  }

  static void fillCorArrays(FastRouteCore& router,
                            int value,
                            std::size_t size = 8)
  {
    router.xcor_.assign(size, value);
    router.ycor_.assign(size, value);
    router.dcor_.assign(size, value);
  }

  static bool allCorEqual(const FastRouteCore& router, int value)
  {
    auto eq = [value](int v) { return v == value; };
    return !router.xcor_.empty() && !router.ycor_.empty()
           && !router.dcor_.empty() && std::ranges::all_of(router.xcor_, eq)
           && std::ranges::all_of(router.ycor_, eq)
           && std::ranges::all_of(router.dcor_, eq);
  }

  static void setTreeNodesVariables(FastRouteCore& router,
                                    int net_id,
                                    std::unordered_map<uint32_t, int>& map)
  {
    router.setTreeNodesVariables(net_id, map);
  }

  static void setGridDims(FastRouteCore& router, int x_grid, int y_grid)
  {
    router.x_grid_ = x_grid;
    router.y_grid_ = y_grid;
  }

  static std::pair<int, int> gridDims(const FastRouteCore& router)
  {
    return {router.x_grid_, router.y_grid_};
  }

  static Maze3DNetEnvelope computeEnvelope(const FastRouteCore& router,
                                           int net_id,
                                           int expand,
                                           int ripup_lb,
                                           int ripup_ub)
  {
    return router.computeMaze3DNetEnvelope(
        router.sttrees_[net_id], expand, ripup_lb, ripup_ub);
  }

  static Maze3DNetEnvelope computeEnvelopeForTree(const FastRouteCore& router,
                                                  const StTree& tree,
                                                  int expand,
                                                  int ripup_lb,
                                                  int ripup_ub)
  {
    return router.computeMaze3DNetEnvelope(tree, expand, ripup_lb, ripup_ub);
  }

  static Maze3DDag buildDag(const FastRouteCore& router,
                            const std::vector<int>& active,
                            int w_start,
                            int w_len,
                            int expand,
                            int ripup_lb,
                            int ripup_ub)
  {
    return router.buildMaze3DDag(
        active, w_start, w_len, expand, ripup_lb, ripup_ub);
  }

  static void rollback(FastRouteCore& router,
                       std::span<const PendingGraphUpdate> updates)
  {
    router.rollbackMaze3DUpdates(updates);
  }

  static bool routeNetWithGuard(FastRouteCore& router,
                                int net_id,
                                int expand,
                                int ripup_lb,
                                int ripup_ub,
                                bool check_guard,
                                const Maze3DNetEnvelope& guard,
                                std::vector<PendingGraphUpdate>& updates,
                                bool preset_escaped = false)
  {
    const Maze3DViaCosts via_costs = router.computeMaze3DViaCosts();
    Maze3DScratch scratch;
    scratch.num_layers = router.num_layers_;
    scratch.wire_step_cost.resize(router.num_layers_);
    scratch.pending_updates = &updates;
    scratch.check_guard_env = check_guard;
    scratch.envelope_escaped = preset_escaped;
    scratch.guard_x1 = guard.x1;
    scratch.guard_x2 = guard.x2;
    scratch.guard_y1 = guard.y1;
    scratch.guard_y2 = guard.y2;
    router.mazeRouteNet3D(net_id,
                          expand,
                          ripup_lb,
                          ripup_ub,
                          /*max_reroute_iter=*/0,
                          via_costs,
                          scratch);
    return scratch.envelope_escaped;
  }
};

namespace {

struct RoutedEdge
{
  int n1;
  int n2;
  std::vector<GPoint3D> grids;
};

// Exercise the 3D search directly with synthetic routed trees.
class Maze3DTest : public tst::Fixture
{
 protected:
  static constexpr int kXGrid = 3;
  static constexpr int kYGrid = 4;
  static constexpr int kNumLayers = 2;

  void SetUp() override { setupGrid(kXGrid, kYGrid, kNumLayers); }

  void setupGrid(int x_grid, int y_grid, int num_layers)
  {
    logger_.setDebugLevel(utl::GRT, "overflowcheck", 1);
    tech_ = odb::dbTech::create(db_.get(), "tech");
    auto* chip = odb::dbChip::create(db_.get(), tech_);
    block_ = odb::dbBlock::create(chip, "top");
    initGrid(x_grid, y_grid, nullptr, num_layers);
  }

  void initGrid(int x_grid,
                int y_grid,
                const char* sub_block = nullptr,
                int num_layers = kNumLayers)
  {
    if (sub_block != nullptr) {
      block_ = odb::dbBlock::create(block_, sub_block);
    }
    router_ = std::make_unique<FastRouteCore>(
        db_.get(), &logger_, &registry_, &stt_builder_, getSta());
    router_->setTileSize(100);
    router_->setGridsAndLayers(x_grid, y_grid, num_layers);
    for (int l = 0; l < num_layers; l++) {
      router_->addLayerDirection(l,
                                 l % 2 == 0 ? odb::dbTechLayerDir::HORIZONTAL
                                            : odb::dbTechLayerDir::VERTICAL);
    }
    router_->initEdges();
    router_->initAuxVar();
    router_->setIncrementalGrt(true);
    Maze3DTestPeer::setViaCost(*router_, 1);
    for (int l = 0; l < num_layers; l++) {
      if (l % 2 == 0) {
        for (int y = 0; y < y_grid; y++) {
          for (int x = 0; x < x_grid - 1; x++) {
            router_->setEdgeCapacity(x, y, x + 1, y, l + 1, 10);
          }
        }
      } else {
        for (int y = 0; y < y_grid - 1; y++) {
          for (int x = 0; x < x_grid; x++) {
            router_->setEdgeCapacity(x, y, x, y + 1, l + 1, 10);
          }
        }
      }
    }
    num_layers_ = num_layers;
    skipped_net_ = addNet("skipped", {});
  }

  int addNet(const char* name,
             const std::vector<GPoint3D>& grids,
             bool is_clock = false)
  {
    if (grids.empty()) {
      return addTreeNet(name, {}, {}, {}, is_clock);
    }
    return addTreeNet(name,
                      {grids.front(), grids.back()},
                      {},
                      {{.n1 = 0, .n2 = 1, .grids = grids}},
                      is_clock);
  }

  int addTreeNet(const char* name,
                 const std::vector<GPoint3D>& pins,
                 const std::vector<GPoint3D>& steiner_points,
                 const std::vector<RoutedEdge>& edges,
                 bool is_clock = false,
                 int8_t cost = 1,
                 const std::vector<int8_t>& layer_costs = {},
                 int min_layer = 0,
                 int max_layer = -1)
  {
    if (max_layer < 0) {
      max_layer = num_layers_ - 1;
    }
    auto* db_net = odb::dbNet::create(block_, name);
    auto* per_layer
        = layer_costs.empty()
              ? nullptr
              : std::make_unique<std::vector<int8_t>>(layer_costs).release();
    FrNet* net = router_->addNet(db_net,
                                 is_clock,
                                 /*is_local=*/pins.empty(),
                                 /*driver_idx=*/0,
                                 cost,
                                 min_layer,
                                 max_layer,
                                 /*slack=*/0,
                                 per_layer);
    int net_id;
    bool exists;
    router_->getNetId(db_net, net_id, exists);
    EXPECT_TRUE(exists);
    for (const auto& pin : pins) {
      net->addPin(pin.x, pin.y, pin.layer);
    }

    StTree tree;
    tree.num_terminals = pins.size();
    std::vector<GPoint3D> points = pins;
    points.insert(points.end(), steiner_points.begin(), steiner_points.end());
    const int num_points = static_cast<int>(points.size());
    for (int i = 0; i < num_points; i++) {
      const auto& point = points[i];
      if (i < tree.num_terminals) {
        tree.node_to_pin_idx[i] = i;
      }
      TreeNode node{};
      node.x = point.x;
      node.y = point.y;
      node.stackAlias = i;
      node.assigned = true;
      std::ranges::fill(node.nbr, -1);
      std::ranges::fill(node.edge, -1);
      node.botL = node.topL = point.layer;
      tree.nodes.push_back(node);
    }
    for (const auto& routed_edge : edges) {
      const auto& grids = routed_edge.grids;
      const int edge_id = tree.edges.size();
      TreeEdge edge;
      edge.n1 = edge.n1a = routed_edge.n1;
      edge.n2 = edge.n2a = routed_edge.n2;
      edge.assigned = true;
      edge.len = std::abs(grids.front().x - grids.back().x)
                 + std::abs(grids.front().y - grids.back().y);
      edge.route.type = RouteType::MazeRoute;
      edge.route.grids = grids;
      edge.route.routelen = grids.size() - 1;
      for (int node_id : {edge.n1, edge.n2}) {
        auto& node = tree.nodes[node_id];
        const int layer
            = node_id == edge.n1 ? grids.front().layer : grids.back().layer;
        node.nbr[node.nbr_count] = node_id == edge.n1 ? edge.n2 : edge.n1;
        node.edge[node.nbr_count++] = edge_id;
        node.eID[node.conCNT] = edge_id;
        node.heights[node.conCNT++] = layer;
        node.botL = std::min<int>(node.botL, layer);
        node.topL = std::max<int>(node.topL, layer);
      }
      for (int i = 0; i < edge.route.routelen; i++) {
        const auto& from = grids[i];
        const auto& to = grids[i + 1];
        if (from.layer == to.layer) {
          router_->updateEdge2DAnd3DUsage(std::min(from.x, to.x),
                                          std::min(from.y, to.y),
                                          std::max(from.x, to.x),
                                          std::max(from.y, to.y),
                                          from.layer + 1,
                                          1,
                                          db_net);
        }
      }
      tree.edges.push_back(std::move(edge));
    }
    Maze3DTestPeer::setTree(*router_, net_id, std::move(tree));
    return net_id;
  }

  int addBlockedNet(const char* name = "blocked")
  {
    const int net_id = addNet(name,
                              {
                                  {.x = 0, .y = 0, .layer = 0},
                                  {.x = 1, .y = 0, .layer = 0},
                                  {.x = 1, .y = 0, .layer = 1},
                                  {.x = 1, .y = 1, .layer = 1},
                                  {.x = 1, .y = 2, .layer = 1},
                                  {.x = 1, .y = 2, .layer = 0},
                                  {.x = 2, .y = 2, .layer = 0},
                              });
    // Block both planar exits while allowing layer changes at the source.
    router_->addAdjustment(0, 0, 1, 0, 1, 0, true);
    router_->addAdjustment(0, 0, 0, 1, 2, 0, true);
    return net_id;
  }

  void route(const std::vector<int>& net_ids)
  {
    // The non-resistance-aware pass processes only the first 90% of nets.
    auto order = net_ids;
    order.push_back(skipped_net_);
    Maze3DTestPeer::route(*router_, order);
  }

  StTree tree(int net_id) const
  {
    return Maze3DTestPeer::getTree(*router_, net_id);
  }

  std::vector<int> usage() const { return Maze3DTestPeer::getUsage(*router_); }

  void expectRoute(int net_id,
                   const std::vector<GPoint3D>& expected,
                   int edge_id = 0) const
  {
    const auto actual = tree(net_id);
    const auto& edge = actual.edges[edge_id];
    EXPECT_EQ(edge.route.type, RouteType::MazeRoute);
    EXPECT_EQ(edge.route.routelen, expected.size() - 1);
    ASSERT_EQ(edge.route.grids.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); i++) {
      SCOPED_TRACE(i);
      EXPECT_EQ(edge.route.grids[i].x, expected[i].x);
      EXPECT_EQ(edge.route.grids[i].y, expected[i].y);
      EXPECT_EQ(edge.route.grids[i].layer, expected[i].layer);
    }
  }

  void expectNodeConnections(int net_id, const StTree& expected) const
  {
    const auto actual = tree(net_id);
    ASSERT_EQ(actual.nodes.size(), expected.nodes.size());
    for (std::size_t i = 0; i < actual.nodes.size(); i++) {
      SCOPED_TRACE(i);
      const auto& node = actual.nodes[i];
      const auto& original = expected.nodes[i];
      EXPECT_TRUE(node.assigned);
      EXPECT_EQ(node.x, original.x);
      EXPECT_EQ(node.y, original.y);
      EXPECT_EQ(node.stackAlias, original.stackAlias);
      EXPECT_EQ(node.nbr_count, original.nbr_count);
      ASSERT_EQ(node.conCNT, original.conCNT);
      EXPECT_EQ(node.botL, original.botL);
      EXPECT_EQ(node.topL, original.topL);
      for (int j = 0; j < 3; j++) {
        EXPECT_EQ(node.nbr[j], original.nbr[j]);
        EXPECT_EQ(node.edge[j], original.edge[j]);
      }
      std::vector<std::pair<int, int>> connections;
      connections.reserve(node.conCNT);
      std::vector<std::pair<int, int>> original_connections;
      original_connections.reserve(original.conCNT);
      for (int j = 0; j < node.conCNT; j++) {
        connections.emplace_back(node.eID[j], node.heights[j]);
      }
      for (int j = 0; j < original.conCNT; j++) {
        original_connections.emplace_back(original.eID[j], original.heights[j]);
      }
      std::ranges::sort(connections);
      std::ranges::sort(original_connections);
      EXPECT_EQ(connections, original_connections);
    }
  }

  void expectSearchExhausted() const
  {
    const auto state = Maze3DTestPeer::getSearchState(*router_);
    EXPECT_TRUE(state.source_empty);
    EXPECT_TRUE(state.destination_marks_clear);
    EXPECT_TRUE(state.region_clear);
  }

  void enableResistanceAware()
  {
    auto* m1
        = odb::dbTechLayer::create(tech_, "M1", odb::dbTechLayerType::ROUTING);
    m1->setDirection(odb::dbTechLayerDir::HORIZONTAL);
    m1->setWidth(100);
    m1->setResistance(10.0);
    auto* v1 = odb::dbTechLayer::create(tech_, "V1", odb::dbTechLayerType::CUT);
    v1->setResistance(10.0);
    auto* m2
        = odb::dbTechLayer::create(tech_, "M2", odb::dbTechLayerType::ROUTING);
    m2->setDirection(odb::dbTechLayerDir::VERTICAL);
    m2->setWidth(100);
    m2->setResistance(10.0);
    Maze3DTestPeer::initializeResistanceAware(*router_);
    router_->setResistanceAware(true);
  }

  int addDetourNet(const char* name, float slack, bool is_clock = false)
  {
    const int net_id = addNet(name,
                              {
                                  {.x = 0, .y = 2, .layer = 0},
                                  {.x = 0, .y = 2, .layer = 1},
                                  {.x = 0, .y = 1, .layer = 1},
                                  {.x = 0, .y = 1, .layer = 0},
                                  {.x = 1, .y = 1, .layer = 0},
                                  {.x = 2, .y = 1, .layer = 0},
                                  {.x = 2, .y = 1, .layer = 1},
                                  {.x = 2, .y = 2, .layer = 1},
                                  {.x = 2, .y = 2, .layer = 0},
                              },
                              is_clock);
    FrNet* net = Maze3DTestPeer::getNet(*router_, net_id);
    net->setSlack(slack);
    return net_id;
  }

  odb::dbTech* tech_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  utl::ServiceRegistry registry_{&logger_};
  stt::SteinerTreeBuilder stt_builder_{&logger_};
  std::unique_ptr<FastRouteCore> router_;
  int num_layers_ = kNumLayers;
  int skipped_net_ = -1;
};

TEST_F(Maze3DTest, RestoresRouteAndUsageAfterHeapUnderflow)
{
  const int blocked_net = addBlockedNet();
  const auto original_tree = tree(blocked_net);
  const auto original_usage = usage();

  // Retry to detect usage leaks and duplicate node connections.
  for (int attempt = 0; attempt < 2; attempt++) {
    SCOPED_TRACE(attempt);
    ASSERT_NO_THROW(route({blocked_net}));
    expectSearchExhausted();
    expectRoute(blocked_net, original_tree.edges[0].route.grids);
    expectNodeConnections(blocked_net, original_tree);
    EXPECT_EQ(usage(), original_usage);
    EXPECT_EQ(logger_.getWarningCount(), attempt + 1);
  }
}

TEST_F(Maze3DTest, ContinuesRoutingAfterHeapUnderflow)
{
  const int blocked_net = addBlockedNet();
  const auto blocked_tree = tree(blocked_net);
  const int next_net = addNet("next",
                              {
                                  {.x = 0, .y = 2, .layer = 0},
                                  {.x = 0, .y = 2, .layer = 1},
                                  {.x = 0, .y = 1, .layer = 1},
                                  {.x = 0, .y = 1, .layer = 0},
                                  {.x = 1, .y = 1, .layer = 0},
                                  {.x = 2, .y = 1, .layer = 0},
                                  {.x = 2, .y = 1, .layer = 1},
                                  {.x = 2, .y = 2, .layer = 1},
                                  {.x = 2, .y = 2, .layer = 0},
                              });
  const auto next_tree = tree(next_net);

  ASSERT_NO_THROW(route({blocked_net, next_net}));

  expectRoute(blocked_net, blocked_tree.edges[0].route.grids);
  expectNodeConnections(blocked_net, blocked_tree);
  expectRoute(next_net,
              {
                  {.x = 0, .y = 2, .layer = 0},
                  {.x = 1, .y = 2, .layer = 0},
                  {.x = 2, .y = 2, .layer = 0},
              });
  expectNodeConnections(next_net, next_tree);
}

TEST_F(Maze3DTest, WarnsOnceWithRecoveredNetCount)
{
  const int first_net = addBlockedNet("first");
  const int second_net = addBlockedNet("second");

  logger_.redirectStringBegin();
  EXPECT_NO_THROW(route({first_net, second_net}));
  const std::string output = logger_.redirectStringEnd();

  EXPECT_EQ(logger_.getWarningCount(), 1);
  EXPECT_NE(output.find("[WARNING GRT-0183]"), std::string::npos);
  EXPECT_NE(output.find("edges of 2 nets"), std::string::npos);
}

TEST_F(Maze3DTest, DoesNotWarnWhenNoRecoveryIsNeeded)
{
  const std::vector<GPoint3D> grids{
      {.x = 0, .y = 0, .layer = 0},
      {.x = 1, .y = 0, .layer = 0},
      {.x = 2, .y = 0, .layer = 0},
  };
  const int net = addNet("routable", grids);
  const auto original_tree = tree(net);

  ASSERT_NO_THROW(route({net}));

  expectRoute(net, grids);
  expectNodeConnections(net, original_tree);
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(Maze3DTest, RestoresUpperLayerPinConnectionsAfterHeapUnderflow)
{
  const std::vector<GPoint3D> grids{
      {.x = 0, .y = 0, .layer = 1},
      {.x = 0, .y = 1, .layer = 1},
      {.x = 0, .y = 2, .layer = 1},
  };
  const int net = addNet("upper_layer", grids);
  const auto original_tree = tree(net);
  const auto original_usage = usage();
  router_->addAdjustment(0, 0, 1, 0, 1, 0, true);
  router_->addAdjustment(0, 0, 0, 1, 2, 0, true);

  ASSERT_NO_THROW(route({net}));

  expectSearchExhausted();
  expectRoute(net, grids);
  expectNodeConnections(net, original_tree);
  EXPECT_EQ(usage(), original_usage);
  EXPECT_EQ(logger_.getWarningCount(), 1);
}

TEST_F(Maze3DTest, RecoversMultipleEdgesOfOneMultiPinNet)
{
  const int net = addTreeNet(
      "three_pin",
      {
          {.x = 0, .y = 1, .layer = 1},
          {.x = 2, .y = 0, .layer = 1},
          {.x = 2, .y = 3, .layer = 1},
      },
      {{.x = 1, .y = 2, .layer = 0}},
      {
          {
              .n1 = 0,
              .n2 = 3,
              .grids = {
                  {.x = 0, .y = 1, .layer = 1},
                  {.x = 0, .y = 2, .layer = 1},
                  {.x = 0, .y = 2, .layer = 0},
                  {.x = 1, .y = 2, .layer = 0},
              },
          },
          {
              .n1 = 3,
              .n2 = 1,
              .grids = {
                  {.x = 1, .y = 2, .layer = 0},
                  {.x = 2, .y = 2, .layer = 0},
                  {.x = 2, .y = 2, .layer = 1},
                  {.x = 2, .y = 1, .layer = 1},
                  {.x = 2, .y = 0, .layer = 1},
              },
          },
          {
              .n1 = 3,
              .n2 = 2,
              .grids = {
                  {.x = 1, .y = 2, .layer = 0},
                  {.x = 1, .y = 2, .layer = 1},
                  {.x = 1, .y = 3, .layer = 1},
                  {.x = 1, .y = 3, .layer = 0},
                  {.x = 2, .y = 3, .layer = 0},
                  {.x = 2, .y = 3, .layer = 1},
              },
          },
      });
  const auto original_tree = tree(net);
  const auto original_usage = usage();
  for (int y = 0; y < kYGrid; y++) {
    for (int x = 0; x < kXGrid - 1; x++) {
      router_->addAdjustment(x, y, x + 1, y, 1, 0, true);
    }
  }
  for (int y = 0; y < kYGrid - 1; y++) {
    for (int x = 0; x < kXGrid; x++) {
      router_->addAdjustment(x, y, x, y + 1, 2, 0, true);
    }
  }

  logger_.setDebugLevel(utl::GRT, "maze_3d", 1);
  logger_.redirectStringBegin();
  EXPECT_NO_THROW(route({net}));
  const std::string output = logger_.redirectStringEnd();

  expectSearchExhausted();
  const int num_edges = static_cast<int>(original_tree.edges.size());
  for (int edge_id = 0; edge_id < num_edges; edge_id++) {
    SCOPED_TRACE(edge_id);
    expectRoute(net, original_tree.edges[edge_id].route.grids, edge_id);
    const std::string diagnostic
        = "no 3D maze path found for edge " + std::to_string(edge_id) + ";";
    EXPECT_NE(output.find(diagnostic), std::string::npos);
  }
  expectNodeConnections(net, original_tree);
  EXPECT_EQ(usage(), original_usage);
  EXPECT_EQ(logger_.getWarningCount(), 1);
  EXPECT_NE(output.find("[WARNING GRT-0183]"), std::string::npos);
  EXPECT_NE(output.find("edges of 1 nets"), std::string::npos);
}

using Via = std::tuple<int, int, int, int>;

// Lists the vias of a route by position and layer pair, whichever way each
// via points. A via listed twice is a parallel resistor in the parasitics.
std::multiset<Via> getVias(const GRoute& route)
{
  std::multiset<Via> vias;
  for (const GSegment& segment : route) {
    if (segment.isVia() && segment.init_layer != segment.final_layer) {
      vias.emplace(segment.init_x,
                   segment.init_y,
                   std::min(segment.init_layer, segment.final_layer),
                   std::max(segment.init_layer, segment.final_layer));
    }
  }
  return vias;
}

TEST_F(Maze3DTest, Get3DRouteAddsSinkPinViaOnce)
{
  // The sink pin is below the edge, so its via stack is walked down to the
  // pin and back up.
  addTreeNet("sink_below_edge",
             {
                 {.x = 1, .y = 0, .layer = 0},
                 {.x = 1, .y = 2, .layer = 0},
             },
             {},
             {
                 {
                     .n1 = 0,
                     .n2 = 1,
                     .grids = {
                         {.x = 1, .y = 0, .layer = 1},
                         {.x = 1, .y = 1, .layer = 1},
                         {.x = 1, .y = 2, .layer = 1},
                     },
                 },
             });

  GRoute route;
  router_->get3DRoute(block_->findNet("sink_below_edge"), route);

  const std::multiset<Via> expected{{150, 50, 1, 2}, {150, 250, 1, 2}};
  EXPECT_EQ(getVias(route), expected);
  EXPECT_EQ(route.size(), 4);
}

TEST_F(Maze3DTest, Get3DRouteAddsColocatedPinViaOnce)
{
  // Two sink pins share a gcell on different layers. The routed edge climbs
  // to the upper pin, and the zero-length edge between the pins walks the
  // same via back down.
  addTreeNet("colocated_sinks",
             {
                 {.x = 0, .y = 1, .layer = 0},
                 {.x = 2, .y = 1, .layer = 1},
                 {.x = 2, .y = 1, .layer = 0},
             },
             {},
             {
                 {
                     .n1 = 0,
                     .n2 = 1,
                     .grids = {
                         {.x = 0, .y = 1, .layer = 0},
                         {.x = 1, .y = 1, .layer = 0},
                         {.x = 2, .y = 1, .layer = 0},
                     },
                 },
                 {
                     .n1 = 1,
                     .n2 = 2,
                     .grids = {
                         {.x = 2, .y = 1, .layer = 1},
                         {.x = 2, .y = 1, .layer = 0},
                     },
                 },
             });

  GRoute route;
  router_->get3DRoute(block_->findNet("colocated_sinks"), route);

  const std::multiset<Via> expected{{250, 150, 1, 2}};
  EXPECT_EQ(getVias(route), expected);
  EXPECT_EQ(route.size(), 3);
}

TEST_F(Maze3DTest, PlanarRouteAddsCrossingViaOnce)
{
  // The edges cross at (1, 1) with opposite turns: the first turns from the
  // vertical to the horizontal layer, the second arrives horizontally and is
  // bridged up before it turns.
  addTreeNet("crossing_edges",
             {
                 {.x = 1, .y = 0, .layer = 1},
                 {.x = 2, .y = 1, .layer = 0},
                 {.x = 0, .y = 1, .layer = 0},
                 {.x = 1, .y = 2, .layer = 1},
             },
             {},
             {
                 {
                     .n1 = 0,
                     .n2 = 1,
                     .grids = {
                         {.x = 1, .y = 0, .layer = 1},
                         {.x = 1, .y = 1, .layer = 1},
                         {.x = 2, .y = 1, .layer = 0},
                     },
                 },
                 {
                     .n1 = 2,
                     .n2 = 3,
                     .grids = {
                         {.x = 0, .y = 1, .layer = 0},
                         {.x = 1, .y = 1, .layer = 0},
                         {.x = 1, .y = 2, .layer = 1},
                     },
                 },
             });

  GRoute route;
  router_->getPlanarRoute(block_->findNet("crossing_edges"), route);

  const std::multiset<Via> expected{{150, 150, 1, 2}};
  EXPECT_EQ(getVias(route), expected);
  EXPECT_EQ(route.size(), 5);
}

TEST_F(Maze3DTest, IncrementalResistanceAwareSkipsOnlyUnconstrainedNonClockNets)
{
  enableResistanceAware();
  const int uncon_net = addDetourNet("unconstrained", sta::INF);
  const int clock_net
      = addDetourNet("unconstrained_clock", sta::INF, /*is_clock=*/true);
  const int pos_net = addDetourNet("pos_slack", 1.0f);
  const int zero_net = addDetourNet("zero_slack", 0.0f);
  const int neg_net = addDetourNet("neg_slack", -1.0f);
  const auto uncon_tree = tree(uncon_net);

  ASSERT_NO_THROW(Maze3DTestPeer::routeResistanceAware(*router_));

  const std::vector<GPoint3D> direct{
      {.x = 0, .y = 2, .layer = 0},
      {.x = 1, .y = 2, .layer = 0},
      {.x = 2, .y = 2, .layer = 0},
  };
  expectRoute(uncon_net, uncon_tree.edges[0].route.grids);
  expectRoute(clock_net, direct);
  expectRoute(pos_net, direct);
  expectRoute(zero_net, direct);
  expectRoute(neg_net, direct);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, InitialResistanceAwareSkipsNonNegativeSlackAndUnconstrained)
{
  router_->setIncrementalGrt(false);
  enableResistanceAware();
  const int uncon_net = addDetourNet("unconstrained", sta::INF);
  const int pos_net = addDetourNet("pos_slack", 1.0f);
  const int zero_net = addDetourNet("zero_slack", 0.0f);
  const int neg_net = addDetourNet("neg_slack", -1.0f);
  const auto uncon_tree = tree(uncon_net);
  const auto pos_tree = tree(pos_net);
  const auto zero_tree = tree(zero_net);

  ASSERT_NO_THROW(Maze3DTestPeer::routeResistanceAware(*router_));

  const std::vector<GPoint3D> direct{
      {.x = 0, .y = 2, .layer = 0},
      {.x = 1, .y = 2, .layer = 0},
      {.x = 2, .y = 2, .layer = 0},
  };
  expectRoute(uncon_net, uncon_tree.edges[0].route.grids);
  expectRoute(pos_net, pos_tree.edges[0].route.grids);
  expectRoute(zero_net, zero_tree.edges[0].route.grids);
  expectRoute(neg_net, direct);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, NonResistanceAwareRoutesUnconstrainedNets)
{
  const int uncon_net = addDetourNet("unconstrained", sta::INF);

  ASSERT_NO_THROW(route({uncon_net}));

  const std::vector<GPoint3D> direct{
      {.x = 0, .y = 2, .layer = 0},
      {.x = 1, .y = 2, .layer = 0},
      {.x = 2, .y = 2, .layer = 0},
  };
  expectRoute(uncon_net, direct);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, LargeRegionDecodeExceedsInt16)
{
  // Exercise a 200x200 local region (area 40,000 > INT16_MAX) so cross-point
  // decoding (ind1 % reg_hv) is tested beyond 16-bit signed range.
  initGrid(200, 200, "large_region");
  auto make_l_path = [](int x2, int y2) {
    std::vector<GPoint3D> pts;
    for (int x = 0; x <= x2; x++) {
      pts.push_back({.x = static_cast<int16_t>(x), .y = 0, .layer = 0});
    }
    for (int y = 0; y <= y2; y++) {
      pts.push_back({
          .x = static_cast<int16_t>(x2),
          .y = static_cast<int16_t>(y),
          .layer = 1,
      });
    }
    pts.push_back({
        .x = static_cast<int16_t>(x2),
        .y = static_cast<int16_t>(y2),
        .layer = 0,
    });
    return pts;
  };
  const int net2 = addNet("big_two_pin", make_l_path(199, 199));
  const int net3 = addTreeNet(
      "big_three_pin",
      {
          {.x = 0, .y = 0, .layer = 0},
          {.x = 199, .y = 198, .layer = 0},
          {.x = 199, .y = 199, .layer = 0},
      },
      {},
      {
          {.n1 = 0, .n2 = 1, .grids = make_l_path(199, 198)},
          {
              .n1 = 1,
              .n2 = 2,
              .grids = {
                  {.x = 199, .y = 198, .layer = 0},
                  {.x = 199, .y = 198, .layer = 1},
                  {.x = 199, .y = 199, .layer = 1},
                  {.x = 199, .y = 199, .layer = 0},
              },
          },
      });

  // Block a shared initial edge so both nets must rip up and reroute.
  router_->addAdjustment(100, 0, 101, 0, 1, 0, true);
  ASSERT_NO_THROW(Maze3DTestPeer::route(
      *router_, {net2, net3, skipped_net_}, /*expand=*/1, /*ripup_ub=*/500));

  auto detoured = [](const std::vector<GPoint3D>& pts) {
    return std::ranges::any_of(
        pts, [](const GPoint3D& p) { return p.x < 199 && p.y > 0; });
  };
  const StTree routed2 = tree(net2);
  ASSERT_EQ(routed2.edges.size(), 1);
  EXPECT_TRUE(detoured(routed2.edges[0].route.grids));
  EXPECT_EQ(routed2.edges[0].len, 398);

  const StTree routed3 = tree(net3);
  ASSERT_GE(routed3.edges.size(), 2);
  EXPECT_TRUE(detoured(routed3.edges[0].route.grids));
  EXPECT_EQ(routed3.edges[0].route.grids.back().x, 199);
  EXPECT_GE(routed3.edges[0].route.grids.back().y, 198);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, DeferredUsageUpdatesMatchImmediate)
{
  const std::vector<GPoint3D> weighted_grids{
      {.x = 0, .y = 3, .layer = 0},
      {.x = 0, .y = 3, .layer = 1},
      {.x = 0, .y = 2, .layer = 1},
      {.x = 0, .y = 2, .layer = 0},
      {.x = 1, .y = 2, .layer = 0},
      {.x = 2, .y = 2, .layer = 0},
      {.x = 2, .y = 2, .layer = 1},
      {.x = 2, .y = 3, .layer = 1},
      {.x = 2, .y = 3, .layer = 0},
  };
  auto build = [&](const char* sub) {
    initGrid(kXGrid, kYGrid, sub);
    router_->initEdgesCapacityPerLayer();
    const int weighted = addTreeNet(
        "weighted",
        {{.x = 0, .y = 3, .layer = 0}, {.x = 2, .y = 3, .layer = 0}},
        {},
        {{.n1 = 0, .n2 = 1, .grids = weighted_grids}},
        false,
        /*cost=*/2,
        /*layer_costs=*/{3, 4});
    return std::vector<int>{
        addBlockedNet("blocked"),
        addDetourNet("detour", -1.0f),
        weighted,
        skipped_net_,
    };
  };
  const auto imm_nets = build("imm");
  ASSERT_NO_THROW(Maze3DTestPeer::route(*router_, imm_nets));
  const auto imm_usage = usage();
  const auto imm_dirty = Maze3DTestPeer::dirtyTiles(*router_);
  const int imm_overflow = router_->totalOverflow();
  EXPECT_EQ(Maze3DTestPeer::edgeUsage(*router_, 0, 3, 0, false),
            (std::pair{2, 3}));
  EXPECT_EQ(Maze3DTestPeer::edgeUsage(*router_, 0, 2, 1, true),
            (std::pair{0, 0}));

  for (const bool inv : {false, true}) {
    SCOPED_TRACE(inv);
    const auto nets = build(inv ? "def_uncached" : "def_cached");
    const auto before_2d = Maze3DTestPeer::getUsage(*router_, false);
    std::vector<PendingGraphUpdate> updates;
    ASSERT_NO_THROW(Maze3DTestPeer::route(*router_, nets, 3, 10, &updates));
    EXPECT_FALSE(updates.empty());
    EXPECT_EQ(Maze3DTestPeer::getUsage(*router_, false), before_2d);
    ASSERT_NO_THROW(Maze3DTestPeer::flushPending(*router_, updates, inv));
    EXPECT_EQ(usage(), imm_usage);
    EXPECT_EQ(Maze3DTestPeer::dirtyTiles(*router_), imm_dirty);
    EXPECT_EQ(router_->totalOverflow(), imm_overflow);
  }
}

TEST(MinHeap3DTest, OrdersPackedAStarKeysAndDecreaseKey)
{
  MinHeap3D heap;
  std::vector<Maze3DNode> nodes(8);

  auto pack = [](uint32_t f, uint32_t h) {
    return (static_cast<uint64_t>(f) << 32) | h;
  };

  heap.pushSeed(0, nodes.data());
  heap.insert(1, pack(10, 5), nodes.data());
  heap.insert(2, pack(10, 2), nodes.data());
  heap.insert(3, pack(12, 1), nodes.data());
  heap.decreaseKey(3, pack(9, 4), nodes.data());

  std::vector<int> order;
  while (!heap.empty()) {
    order.push_back(heap.topIdx());
    heap.removeMin(nodes.data());
  }
  EXPECT_EQ(order, (std::vector<int>{0, 3, 2, 1}));
}

TEST(MinHeap3DTest, GrowsDynamicallyAndMaintainsHeapPositions)
{
  MinHeap3D heap;
  constexpr int kCount = 40;
  std::vector<Maze3DNode> nodes(kCount);
  heap.pushSeed(0, nodes.data());
  for (int i = 1; i < kCount; i++) {
    heap.insert(i, static_cast<uint64_t>(kCount - i) * 10, nodes.data());
  }
  heap.decreaseKey(1, 5, nodes.data());
  heap.decreaseKey(2, 15, nodes.data());

  EXPECT_EQ(heap.topIdx(), 0);
  heap.removeMin(nodes.data());
  EXPECT_EQ(heap.topIdx(), 1);
  heap.removeMin(nodes.data());
  heap.decreaseKey(39, 1, nodes.data());
  heap.decreaseKey(3, 2, nodes.data());

  std::vector<int> order;
  while (!heap.empty()) {
    order.push_back(heap.topIdx());
    heap.removeMin(nodes.data());
  }
  ASSERT_EQ(order.size(), static_cast<size_t>(kCount - 2));
  EXPECT_EQ(order[0], 39);
  EXPECT_EQ(order[1], 3);
  EXPECT_EQ(order[2], 2);
  EXPECT_EQ(order.back(), 4);
}

TEST(Maze3DScratchTest, StampWraparoundClearsStaleNodes)
{
  Maze3DScratch scratch;
  scratch.num_layers = 2;
  scratch.resetRegion(0, 3, 0, 3);
  EXPECT_EQ(scratch.cur_stamp, 1);
  scratch.nodes[5].stamp = 1;
  scratch.nodes[5].d1 = 7;

  scratch.cur_stamp = std::numeric_limits<uint16_t>::max();
  scratch.nodes[0].stamp = scratch.cur_stamp;
  scratch.nodes[10].stamp = 1;
  scratch.resetRegion(0, 1, 0, 1);
  EXPECT_EQ(scratch.cur_stamp, 1);
  for (const Maze3DNode& node : scratch.nodes) {
    EXPECT_EQ(node.stamp, 0);
  }
}

TEST(Maze3DHeuristicTest, IsAdmissibleAndConsistent)
{
  constexpr int kBigInt = 1'000'000'000;
  const std::vector<odb::dbTechLayerDir> dirs{
      odb::dbTechLayerDir::HORIZONTAL,
      odb::dbTechLayerDir::VERTICAL,
      odb::dbTechLayerDir::HORIZONTAL,
      odb::dbTechLayerDir::VERTICAL,
  };

  struct Case
  {
    int min_layer;
    int max_layer;
    std::vector<int> wire_cost;
    std::vector<int> up_via;
    std::vector<int> down_via;
    odb::Rect dest_xy;
    int dest_llo;
    int dest_lhi;
  };

  const std::vector<Case> cases{
      // Uniform cost
      {
          .min_layer = 0,
          .max_layer = 3,
          .wire_cost = {1, 1, 1, 1},
          .up_via = {1, 1, 1, 0},
          .down_via = {0, 1, 1, 1},
          .dest_xy = odb::Rect(2, 1, 3, 2),
          .dest_llo = 1,
          .dest_lhi = 2,
      },
      // Non-uniform resistance & asymmetric up/down via costs
      {
          .min_layer = 0,
          .max_layer = 3,
          .wire_cost = {11, 13, 2, 5},
          .up_via = {3, 4, 2, 0},
          .down_via = {0, 2, 5, 3},
          .dest_xy = odb::Rect(1, 2, 2, 3),
          .dest_llo = 0,
          .dest_lhi = 1,
      },
      // Single-direction layer range (min_v_cost == BIG_INT)
      {
          .min_layer = 0,
          .max_layer = 0,
          .wire_cost = {1, 1, 1, 1},
          .up_via = {1, 1, 1, 0},
          .down_via = {0, 1, 1, 1},
          .dest_xy = odb::Rect(2, 0, 2, 0),
          .dest_llo = 0,
          .dest_lhi = 0,
      },
      // Large resistance cost above 2^24 float precision
      {
          .min_layer = 0,
          .max_layer = 3,
          .wire_cost = {2, 33554432, 2, 2},
          .up_via = {2, 2, 2, 0},
          .down_via = {0, 2, 2, 2},
          .dest_xy = odb::Rect(3, 3, 3, 3),
          .dest_llo = 2,
          .dest_lhi = 2,
      },
      // Inverted layer range (min_layer > max_layer: both min costs BIG_INT)
      {
          .min_layer = 2,
          .max_layer = 1,
          .wire_cost = {1, 1, 1, 1},
          .up_via = {1, 1, 1, 0},
          .down_via = {0, 1, 1, 1},
          .dest_xy = odb::Rect(2, 2, 2, 2),
          .dest_llo = 1,
          .dest_lhi = 1,
      },
  };

  Maze3DHeuristic heuristic(kBigInt);
  constexpr int kGrid = 5;
  for (const auto& tc : cases) {
    heuristic.initForNet(
        tc.min_layer, tc.max_layer, dirs, tc.wire_cost, tc.up_via, tc.down_via);
    heuristic.setDestBounds(tc.dest_xy, tc.dest_llo, tc.dest_lhi);

    auto check_edge
        = [&](int l1, int x1, int y1, int l2, int x2, int y2, int cost) {
            const int64_t h1 = heuristic.heuristic(l1, x1, y1);
            const int64_t h2 = heuristic.heuristic(l2, x2, y2);
            EXPECT_GE(h1, 0);
            EXPECT_LE(h1 - h2, cost);
            for (const int g : {0, 33554432}) {
              if (static_cast<int64_t>(g) + cost < kBigInt) {
                const uint64_t k1 = heuristic.key(g, l1, x1, y1);
                const uint64_t k2 = heuristic.key(g + cost, l2, x2, y2);
                EXPECT_GE(k2 >> 32, k1 >> 32);
              }
            }
          };

    for (int l = 0; l < 4; l++) {
      for (int y = 0; y < kGrid; y++) {
        for (int x = 0; x < kGrid; x++) {
          if (x >= tc.dest_xy.xMin() && x <= tc.dest_xy.xMax()
              && y >= tc.dest_xy.yMin() && y <= tc.dest_xy.yMax()
              && l >= tc.dest_llo && l <= tc.dest_lhi) {
            EXPECT_EQ(heuristic.heuristic(l, x, y), 0);
          }
          if (l >= tc.min_layer && l <= tc.max_layer) {
            if (dirs[l] == odb::dbTechLayerDir::HORIZONTAL) {
              if (x > 0) {
                check_edge(l, x, y, l, x - 1, y, tc.wire_cost[l]);
              }
              if (x + 1 < kGrid) {
                check_edge(l, x, y, l, x + 1, y, tc.wire_cost[l]);
              }
            } else {
              if (y > 0) {
                check_edge(l, x, y, l, x, y - 1, tc.wire_cost[l]);
              }
              if (y + 1 < kGrid) {
                check_edge(l, x, y, l, x, y + 1, tc.wire_cost[l]);
              }
            }
          }
          if (l > 0) {
            check_edge(l, x, y, l - 1, x, y, tc.down_via[l]);
          }
          if (l + 1 < 4) {
            check_edge(l, x, y, l + 1, x, y, tc.up_via[l]);
          }
        }
      }
    }
  }

  // Empty dest_indices resets heuristic to zero everywhere.
  heuristic.initForEdge({}, /*region_x1=*/0, /*region_y1=*/0, 4, 16);
  EXPECT_EQ(heuristic.heuristic(0, 3, 3), 0);
  EXPECT_EQ(heuristic.heuristic(3, -5, -5), 0);
}

TEST_F(Maze3DTest, AStarRoutesAroundBlockedDirectPath)
{
  // Direct edge (0,2)->(1,2)->(2,2) on layer 0 is blocked at (1,2)-(2,2).
  // A* must detour cleanly via y=1 or y=3 with optimal cost (4 wire + 3 via).
  const int net_id = addNet("obstacle_detour",
                            {
                                {.x = 0, .y = 2, .layer = 0},
                                {.x = 0, .y = 2, .layer = 1},
                                {.x = 0, .y = 1, .layer = 1},
                                {.x = 0, .y = 0, .layer = 1},
                                {.x = 0, .y = 0, .layer = 0},
                                {.x = 1, .y = 0, .layer = 0},
                                {.x = 2, .y = 0, .layer = 0},
                                {.x = 2, .y = 0, .layer = 1},
                                {.x = 2, .y = 1, .layer = 1},
                                {.x = 2, .y = 2, .layer = 1},
                                {.x = 2, .y = 2, .layer = 0},
                            });
  router_->addAdjustment(1, 2, 2, 2, 1, 0, true);

  ASSERT_NO_THROW(route({net_id}));

  const auto routed = tree(net_id);
  const auto& grids = routed.edges[0].route.grids;
  ASSERT_GE(grids.size(), 2u);
  EXPECT_EQ(grids.front().x, 0);
  EXPECT_EQ(grids.front().y, 2);
  EXPECT_EQ(grids.back().x, 2);
  EXPECT_EQ(grids.back().y, 2);
  // Optimal detour around one blocked H edge takes 4 wire steps + 3 vias = 7
  // transitions (8 grid points, reaching the destination via stack).
  EXPECT_EQ(routed.edges[0].route.routelen, 7);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, AStarHandlesSingleDirectionLayerRange)
{
  // Net restricted to horizontal layer 0 only (min_v_cost stays BIG_INT).
  const int net_id = addTreeNet(
      "h_only",
      {{.x = 0, .y = 1, .layer = 0}, {.x = 2, .y = 1, .layer = 0}},
      {},
      {
          {
              .n1 = 0,
              .n2 = 1,
              .grids = {
                  {.x = 0, .y = 1, .layer = 0},
                  {.x = 0, .y = 1, .layer = 1},
                  {.x = 0, .y = 2, .layer = 1},
                  {.x = 0, .y = 2, .layer = 0},
                  {.x = 1, .y = 2, .layer = 0},
                  {.x = 2, .y = 2, .layer = 0},
                  {.x = 2, .y = 2, .layer = 1},
                  {.x = 2, .y = 1, .layer = 1},
                  {.x = 2, .y = 1, .layer = 0},
              },
          },
      },
      /*is_clock=*/false,
      /*cost=*/1,
      /*layer_costs=*/{},
      /*min_layer=*/0,
      /*max_layer=*/0);

  ASSERT_NO_THROW(route({net_id}));

  expectRoute(net_id,
              {
                  {.x = 0, .y = 1, .layer = 0},
                  {.x = 1, .y = 1, .layer = 0},
                  {.x = 2, .y = 1, .layer = 0},
              });
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, AStarSingleDirectionLargeDyDoesNotCorruptHeap)
{
  // Horizontal-only net (min_v_cost == BIG_INT) with dy == 5 and multiple
  // source seeds. Clamping h to BIG_INT keeps f = g + h below UINT32_MAX so
  // g-ordering holds and decreaseKey() is never called on a popped node.
  initGrid(/*x_grid=*/9, /*y_grid=*/7, "h_only_large_dy", /*num_layers=*/2);

  // Edge 0 connects (0,5,0) and (5,5,0) via y=6 so only its endpoints fall
  // inside edge 1's [0..8] x [0..5] search region, creating two source seeds.
  const std::vector<GPoint3D> edge0_grids{
      {.x = 0, .y = 5, .layer = 0},
      {.x = 0, .y = 5, .layer = 1},
      {.x = 0, .y = 6, .layer = 1},
      {.x = 0, .y = 6, .layer = 0},
      {.x = 1, .y = 6, .layer = 0},
      {.x = 2, .y = 6, .layer = 0},
      {.x = 3, .y = 6, .layer = 0},
      {.x = 4, .y = 6, .layer = 0},
      {.x = 5, .y = 6, .layer = 0},
      {.x = 5, .y = 6, .layer = 1},
      {.x = 5, .y = 5, .layer = 1},
      {.x = 5, .y = 5, .layer = 0},
  };
  const std::vector<GPoint3D> edge1_grids{
      {.x = 0, .y = 5, .layer = 0},
      {.x = 0, .y = 5, .layer = 1},
      {.x = 0, .y = 4, .layer = 1},
      {.x = 0, .y = 3, .layer = 1},
      {.x = 0, .y = 2, .layer = 1},
      {.x = 0, .y = 1, .layer = 1},
      {.x = 0, .y = 0, .layer = 1},
      {.x = 0, .y = 0, .layer = 0},
      {.x = 1, .y = 0, .layer = 0},
      {.x = 2, .y = 0, .layer = 0},
      {.x = 3, .y = 0, .layer = 0},
      {.x = 4, .y = 0, .layer = 0},
      {.x = 5, .y = 0, .layer = 0},
      {.x = 6, .y = 0, .layer = 0},
      {.x = 7, .y = 0, .layer = 0},
      {.x = 8, .y = 0, .layer = 0},
  };
  const int net_id = addTreeNet("h_only_dy5",
                                {
                                    {.x = 0, .y = 5, .layer = 0},
                                    {.x = 5, .y = 5, .layer = 0},
                                    {.x = 8, .y = 0, .layer = 0},
                                },
                                {},
                                {
                                    {.n1 = 0, .n2 = 2, .grids = edge1_grids},
                                    {.n1 = 0, .n2 = 1, .grids = edge0_grids},
                                },
                                /*is_clock=*/false,
                                /*cost=*/1,
                                /*layer_costs=*/{},
                                /*min_layer=*/0,
                                /*max_layer=*/0);
  // Force ripup of edge 0 (unroutable on H-only layer 0 -> heap_underflow).
  router_->addAdjustment(0, 4, 0, 5, 2, 0, true);

  ASSERT_NO_THROW(Maze3DTestPeer::route(
      *router_, {net_id, skipped_net_}, /*expand=*/0, /*ripup_ub=*/20));

  expectRoute(net_id, edge1_grids, /*edge_id=*/0);
  expectRoute(net_id,
              {
                  {.x = 0, .y = 5, .layer = 0},
                  {.x = 1, .y = 5, .layer = 0},
                  {.x = 2, .y = 5, .layer = 0},
                  {.x = 3, .y = 5, .layer = 0},
                  {.x = 4, .y = 5, .layer = 0},
                  {.x = 5, .y = 5, .layer = 0},
              },
              /*edge_id=*/1);
}

class MultiLayerMaze3DTest : public Maze3DTest
{
 protected:
  void SetUp() override
  {
    setupGrid(/*x_grid=*/8, /*y_grid=*/4, /*num_layers=*/4);
  }

  void enableNonUniformResistance()
  {
    db_->setDbuPerMicron(1000);
    auto add_metal
        = [&](const char* name, odb::dbTechLayerDir dir, double res) {
            auto* layer = odb::dbTechLayer::create(
                tech_, name, odb::dbTechLayerType::ROUTING);
            layer->setDirection(dir);
            // tile_size = 100, width = 10 -> 10 squares per tile so M1 (100
            // ohm/sq) has wire cost 11 while M3 (5 ohm/sq) has wire cost 2.
            layer->setWidth(10);
            layer->setResistance(res);
          };
    auto add_via = [&](const char* name, double res) {
      auto* layer
          = odb::dbTechLayer::create(tech_, name, odb::dbTechLayerType::CUT);
      layer->setResistance(res);
    };
    // M1/M2 high resistance, M3/M4 much lower resistance so long H routes
    // should climb to M3 (layer 2) instead of staying on M1 (layer 0).
    add_metal("M1", odb::dbTechLayerDir::HORIZONTAL, 100.0);
    add_via("V1", 10.0);
    add_metal("M2", odb::dbTechLayerDir::VERTICAL, 100.0);
    add_via("V2", 10.0);
    add_metal("M3", odb::dbTechLayerDir::HORIZONTAL, 5.0);
    add_via("V3", 10.0);
    add_metal("M4", odb::dbTechLayerDir::VERTICAL, 5.0);
    Maze3DTestPeer::initializeResistanceAware(*router_);
    router_->setResistanceAware(true);
  }
};

TEST_F(MultiLayerMaze3DTest, AStarPromotesLongNetToLowerResistanceUpperLayer)
{
  enableNonUniformResistance();
  // Initial route stays on high-resistance M1 across x = 0..7.
  std::vector<GPoint3D> m1_route;
  for (int16_t x = 0; x <= 7; x++) {
    m1_route.push_back({.x = x, .y = 1, .layer = 0});
  }
  const int net_id = addNet("res_promote", m1_route, /*is_clock=*/true);
  FrNet* net = Maze3DTestPeer::getNet(*router_, net_id);
  net->setSlack(-1.0f);
  net->setIsResAware(true);

  ASSERT_NO_THROW(Maze3DTestPeer::routeResistanceAware(*router_));

  const auto routed = tree(net_id);
  const auto& grids = routed.edges[0].route.grids;
  bool used_m3 = false;
  for (const auto& pt : grids) {
    if (pt.layer == 2) {
      used_m3 = true;
      break;
    }
  }
  EXPECT_TRUE(used_m3);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(MultiLayerMaze3DTest, AStarHandlesLargeResistanceCostAboveFloatPrecision)
{
  // Reproduces float precision loss at g >= 2^25 (33554432): M1 has wire step
  // cost 5 (width 25), M3 has wire step cost 2 (width 100), M2 has wire step
  // cost 33554432, and vias cost 2. With M4 vertical edges and y=0 horizontal
  // edges blocked, every path crosses M2 (pushing g above 2^25) before moving
  // across x=0..2 on y=1. Under exact integer accumulation, M3 (cost +10) beats
  // M1 (cost +12); under float32 accumulation, 33554432+5 rounds twice to
  // 33554440 and flips to the suboptimal M1 path.
  initGrid(/*x_grid=*/3, /*y_grid=*/2, "large_res_cost", /*num_layers=*/4);
  db_->setDbuPerMicron(1000);
  auto add_metal
      = [&](const char* name, odb::dbTechLayerDir dir, int width, double res) {
          auto* layer = odb::dbTechLayer::create(
              tech_, name, odb::dbTechLayerType::ROUTING);
          layer->setDirection(dir);
          layer->setWidth(width);
          layer->setResistance(res);
        };
  auto add_via = [&](const char* name, double res) {
    auto* layer
        = odb::dbTechLayer::create(tech_, name, odb::dbTechLayerType::CUT);
    layer->setResistance(res);
  };
  add_metal("M1", odb::dbTechLayerDir::HORIZONTAL, 25, 1.0);
  add_via("V1", 1.0);
  add_metal("M2", odb::dbTechLayerDir::VERTICAL, 100, 33554431.0);
  add_via("V2", 1.0);
  add_metal("M3", odb::dbTechLayerDir::HORIZONTAL, 100, 1.0);
  add_via("V3", 1.0);
  add_metal("M4", odb::dbTechLayerDir::VERTICAL, 100, 1.0);
  Maze3DTestPeer::initializeResistanceAware(*router_);
  router_->setResistanceAware(true);

  // Block all M4 vertical edges and y=0 horizontal edges so the route must
  // climb to M2 at x=0, cross y=0->1 (g >= 2^25), then choose M1 vs M3 on y=1.
  for (int x = 0; x < 3; x++) {
    router_->addAdjustment(x, 0, x, 1, 4, 0, true);
  }
  for (int x = 0; x < 2; x++) {
    router_->addAdjustment(x, 0, x + 1, 0, 1, 0, true);
    router_->addAdjustment(x, 0, x + 1, 0, 3, 0, true);
  }

  // Initial route uses the suboptimal M1 path along y=1; A* must switch to M3.
  const int net_id = addNet("huge_m2_cost",
                            {
                                {.x = 0, .y = 0, .layer = 0},
                                {.x = 0, .y = 0, .layer = 1},
                                {.x = 0, .y = 1, .layer = 1},
                                {.x = 0, .y = 1, .layer = 0},
                                {.x = 1, .y = 1, .layer = 0},
                                {.x = 2, .y = 1, .layer = 0},
                            },
                            /*is_clock=*/true);
  FrNet* net = Maze3DTestPeer::getNet(*router_, net_id);
  net->setSlack(-1.0f);
  net->setIsResAware(true);

  ASSERT_NO_THROW(Maze3DTestPeer::routeResistanceAware(*router_));

  const auto routed = tree(net_id);
  const auto& grids = routed.edges[0].route.grids;
  ASSERT_GE(grids.size(), 2u);
  EXPECT_EQ(grids.front().x, 0);
  EXPECT_EQ(grids.front().y, 0);
  EXPECT_EQ(grids.back().x, 2);
  EXPECT_EQ(grids.back().y, 1);
  const bool used_m3 = std::ranges::any_of(
      grids, [](const GPoint3D& pt) { return pt.layer == 2; });
  EXPECT_TRUE(used_m3);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST_F(Maze3DTest, SetTreeNodesVariablesUsesCallerCoordMap)
{
  const GPoint3D p0{.x = 0, .y = 0, .layer = 0};
  const GPoint3D p1{.x = 1, .y = 0, .layer = 0};
  const GPoint3D p2{.x = 2, .y = 0, .layer = 0};
  const int net_id
      = addTreeNet("dup_steiner",
                   {p0, p2},
                   {p1, p0, p1},
                   {
                       RoutedEdge{.n1 = 0, .n2 = 2, .grids = {p0, p1}},
                       RoutedEdge{.n1 = 2, .n2 = 1, .grids = {p1, p2}},
                   });
  Maze3DTestPeer::fillCorArrays(*router_, -1);
  std::unordered_map<uint32_t, int> coord_map;
  Maze3DTestPeer::setTreeNodesVariables(*router_, net_id, coord_map);

  const StTree updated = tree(net_id);
  ASSERT_EQ(updated.nodes.size(), 5);
  EXPECT_EQ(updated.nodes[0].stackAlias, 0);
  EXPECT_EQ(updated.nodes[1].stackAlias, 1);
  EXPECT_EQ(updated.nodes[2].stackAlias, 2);
  EXPECT_EQ(updated.nodes[3].stackAlias, 0);
  EXPECT_EQ(updated.nodes[4].stackAlias, 2);
  EXPECT_EQ(coord_map.size(), 3);
  EXPECT_TRUE(Maze3DTestPeer::allCorEqual(*router_, -1));
}

TEST_F(Maze3DTest, ComputeMaze3DNetEnvelopeBoundsAndGuards)
{
  // Zero-dimension guards on an uninitialized router.
  FastRouteCore empty_router(
      db_.get(), &logger_, &registry_, &stt_builder_, getSta());
  StTree stub;
  stub.num_terminals = 2;
  TreeEdge stub_edge;
  stub_edge.len = 2;
  stub_edge.route.routelen = 1;
  stub.edges.push_back(stub_edge);
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 2, 0, 10)
          .active);
  Maze3DTestPeer::setGridDims(empty_router, 4, 0);
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 2, 0, 10)
          .active);
  Maze3DTestPeer::setGridDims(empty_router, 0, 4);
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 2, 0, 10)
          .active);

  // Active-length edge with empty nodes and grids on a 1x1 grid stays inactive.
  Maze3DTestPeer::setGridDims(empty_router, 1, 1);
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 2, 0, 10)
          .active);

  // Node-only tree (no route.grids) still derives its bounds from tree.nodes,
  // and stays inactive whenever either grid dimension is zero.
  TreeNode stub_node{};
  stub_node.x = 7;
  stub_node.y = 9;
  stub.nodes.push_back(stub_node);
  Maze3DTestPeer::setGridDims(empty_router, 20, 0);
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 1, 0, 10)
          .active);
  Maze3DTestPeer::setGridDims(empty_router, 0, 20);
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 1, 0, 10)
          .active);
  Maze3DTestPeer::setGridDims(empty_router, 20, 20);
  const auto env_node
      = Maze3DTestPeer::computeEnvelopeForTree(empty_router, stub, 1, 0, 10);
  ASSERT_TRUE(env_node.active);
  EXPECT_EQ(std::tuple(env_node.x1, env_node.x2, env_node.y1, env_node.y2),
            std::tuple(6, 8, 8, 10));

  // A 3-terminal tree with 1 edge uses min(expand, max_expand + 4) + 1.
  StTree three_term_one_edge = stub;
  three_term_one_edge.num_terminals = 3;
  const auto env_3t1e = Maze3DTestPeer::computeEnvelopeForTree(
      empty_router, three_term_one_edge, 20, 0, 10);
  ASSERT_TRUE(env_3t1e.active);
  EXPECT_EQ(std::tuple(env_3t1e.x1, env_3t1e.x2, env_3t1e.y1, env_3t1e.y2),
            std::tuple(1, 13, 3, 15));

  initGrid(20, 20, "env20");
  const int net_short = addNet("short",
                               {
                                   {.x = 10, .y = 10, .layer = 0},
                                   {.x = 11, .y = 10, .layer = 0},
                               });
  // Strict inequality on (ripupTHlb, ripupTHub) for edge.len == 1 leaves
  // inactive bounds untouched.
  const auto env_lb
      = Maze3DTestPeer::computeEnvelope(*router_, net_short, 5, 1, 10);
  EXPECT_FALSE(env_lb.active);
  EXPECT_EQ(std::tuple(env_lb.x1, env_lb.x2, env_lb.y1, env_lb.y2),
            std::tuple(0, -1, 0, -1));
  EXPECT_FALSE(
      Maze3DTestPeer::computeEnvelope(*router_, net_short, 5, 0, 1).active);
  // 2-pin single-edge uses exact min(expand, routelen) = min(5, 1) = 1.
  const auto env_short
      = Maze3DTestPeer::computeEnvelope(*router_, net_short, 5, 0, 2);
  ASSERT_TRUE(env_short.active);
  EXPECT_EQ(std::tuple(env_short.x1, env_short.x2, env_short.y1, env_short.y2),
            std::tuple(9, 12, 9, 11));

  // Detoured route expands the box to cover route.grids and clamps expand.
  const int net_detour = addNet("detour",
                                {
                                    {.x = 10, .y = 10, .layer = 0},
                                    {.x = 9, .y = 10, .layer = 0},
                                    {.x = 9, .y = 10, .layer = 1},
                                    {.x = 9, .y = 11, .layer = 1},
                                    {.x = 9, .y = 12, .layer = 1},
                                    {.x = 9, .y = 12, .layer = 0},
                                    {.x = 10, .y = 12, .layer = 0},
                                    {.x = 11, .y = 12, .layer = 0},
                                    {.x = 11, .y = 12, .layer = 1},
                                    {.x = 11, .y = 11, .layer = 1},
                                    {.x = 11, .y = 10, .layer = 1},
                                    {.x = 11, .y = 10, .layer = 0},
                                });
  // Grids span [9, 11] x [10, 12], routelen = 11, expand = 2 -> pad = 2.
  const auto env_detour
      = Maze3DTestPeer::computeEnvelope(*router_, net_detour, 2, 0, 10);
  ASSERT_TRUE(env_detour.active);
  EXPECT_EQ(
      std::tuple(env_detour.x1, env_detour.x2, env_detour.y1, env_detour.y2),
      std::tuple(7, 13, 8, 14));

  // Multi-pin (3 terminals) caps pad at min(expand, max_expand + 4) + 1 = 6.
  const GPoint3D p0{.x = 10, .y = 10, .layer = 0};
  const GPoint3D p1{.x = 11, .y = 10, .layer = 0};
  const GPoint3D p2{.x = 10, .y = 11, .layer = 0};
  const int net_3pin
      = addTreeNet("three_pin",
                   {p0, p1, p2},
                   {},
                   {
                       RoutedEdge{.n1 = 0, .n2 = 1, .grids = {p0, p1}},
                       RoutedEdge{.n1 = 0, .n2 = 2, .grids = {p0, p2}},
                   });
  const auto env_3pin
      = Maze3DTestPeer::computeEnvelope(*router_, net_3pin, 20, 0, 10);
  ASSERT_TRUE(env_3pin.active);
  EXPECT_EQ(std::tuple(env_3pin.x1, env_3pin.x2, env_3pin.y1, env_3pin.y2),
            std::tuple(4, 17, 4, 17));

  // 2-pin net with 2 edges (1 Steiner node) also uses min(expand, max_expand +
  // 4) + 1 = 6.
  const int net_2pin2edge
      = addTreeNet("two_pin_two_edge",
                   {p1, p2},
                   {p0},
                   {
                       RoutedEdge{.n1 = 0, .n2 = 2, .grids = {p1, p0}},
                       RoutedEdge{.n1 = 2, .n2 = 1, .grids = {p0, p2}},
                   });
  const auto env_2pin2edge
      = Maze3DTestPeer::computeEnvelope(*router_, net_2pin2edge, 20, 0, 10);
  ASSERT_TRUE(env_2pin2edge.active);
  EXPECT_EQ(std::tuple(env_2pin2edge.x1,
                       env_2pin2edge.x2,
                       env_2pin2edge.y1,
                       env_2pin2edge.y2),
            std::tuple(4, 17, 4, 17));

  // INT_MAX expand + INT_MAX routelen clamps to [0, 19] x [0, 19] without
  // signed overflow.
  StTree huge_route = three_term_one_edge;
  huge_route.edges[0].route.routelen = std::numeric_limits<int>::max();
  const auto env_max = Maze3DTestPeer::computeEnvelopeForTree(
      empty_router, huge_route, std::numeric_limits<int>::max(), 0, 10);
  ASSERT_TRUE(env_max.active);
  EXPECT_EQ(std::tuple(env_max.x1, env_max.x2, env_max.y1, env_max.y2),
            std::tuple(0, 19, 0, 19));

  // Border clamping near the lower-left and upper-right edges.
  const int net_corner = addNet("corner",
                                {
                                    {.x = 1, .y = 1, .layer = 0},
                                    {.x = 1, .y = 1, .layer = 1},
                                    {.x = 1, .y = 2, .layer = 1},
                                });
  const auto env_corner
      = Maze3DTestPeer::computeEnvelope(*router_, net_corner, 5, 0, 10);
  EXPECT_EQ(
      std::tuple(env_corner.x1, env_corner.x2, env_corner.y1, env_corner.y2),
      std::tuple(0, 3, 0, 4));

  const int net_hi = addNet("hi_corner",
                            {
                                {.x = 18, .y = 18, .layer = 0},
                                {.x = 18, .y = 18, .layer = 1},
                                {.x = 18, .y = 17, .layer = 1},
                            });
  const auto env_hi
      = Maze3DTestPeer::computeEnvelope(*router_, net_hi, 5, 0, 10);
  EXPECT_EQ(std::tuple(env_hi.x1, env_hi.x2, env_hi.y1, env_hi.y2),
            std::tuple(16, 19, 15, 19));
}

TEST_F(Maze3DTest, MazeRouteNet3DGuardEscapeAndRollback)
{
  initGrid(20, 20, "guard20");
  // Pins (8, 10) and (12, 10), len=4, routelen=10, expand=2 -> [6,14]x[8,12].
  const int net = addNet("guard_net",
                         {
                             {.x = 8, .y = 10, .layer = 0},
                             {.x = 8, .y = 10, .layer = 1},
                             {.x = 8, .y = 9, .layer = 1},
                             {.x = 8, .y = 9, .layer = 0},
                             {.x = 9, .y = 9, .layer = 0},
                             {.x = 10, .y = 9, .layer = 0},
                             {.x = 11, .y = 9, .layer = 0},
                             {.x = 12, .y = 9, .layer = 0},
                             {.x = 12, .y = 9, .layer = 1},
                             {.x = 12, .y = 10, .layer = 1},
                             {.x = 12, .y = 10, .layer = 0},
                         });
  const auto usage_before = Maze3DTestPeer::getUsage(*router_);
  const StTree tree_before = tree(net);

  // Shrinking any of the 4 sides by 1 triggers escape and clean rollback.
  const std::vector<Maze3DNetEnvelope> tight_guards = {
      {.x1 = 7, .x2 = 14, .y1 = 8, .y2 = 12, .active = true},
      {.x1 = 6, .x2 = 13, .y1 = 8, .y2 = 12, .active = true},
      {.x1 = 6, .x2 = 14, .y1 = 9, .y2 = 12, .active = true},
      {.x1 = 6, .x2 = 14, .y1 = 8, .y2 = 11, .active = true},
  };
  for (const auto& guard : tight_guards) {
    std::vector<PendingGraphUpdate> updates;
    EXPECT_TRUE(Maze3DTestPeer::routeNetWithGuard(
        *router_, net, 2, 0, 10, /*check_guard=*/true, guard, updates));
    // Ripup ran before abort, so both H and V updates exist and usage changed.
    ASSERT_FALSE(updates.empty());
    EXPECT_TRUE(std::ranges::any_of(
        updates, [](const auto& u) { return !u.vertical && u.delta_3d != 0; }));
    EXPECT_TRUE(std::ranges::any_of(
        updates, [](const auto& u) { return u.vertical && u.delta_3d != 0; }));
    EXPECT_NE(Maze3DTestPeer::getUsage(*router_), usage_before);
    Maze3DTestPeer::rollback(*router_, updates);
    Maze3DTestPeer::setTree(*router_, net, tree_before);
    EXPECT_EQ(Maze3DTestPeer::getUsage(*router_), usage_before);
  }

  // Exact-fit guard succeeds and clears a stale envelope_escaped flag.
  {
    std::vector<PendingGraphUpdate> updates;
    const Maze3DNetEnvelope exact_guard{
        .x1 = 6,
        .x2 = 14,
        .y1 = 8,
        .y2 = 12,
        .active = true,
    };
    EXPECT_FALSE(Maze3DTestPeer::routeNetWithGuard(*router_,
                                                   net,
                                                   2,
                                                   0,
                                                   10,
                                                   /*check_guard=*/true,
                                                   exact_guard,
                                                   updates,
                                                   /*preset_escaped=*/true));
    Maze3DTestPeer::rollback(*router_, updates);
    Maze3DTestPeer::setTree(*router_, net, tree_before);
    EXPECT_EQ(Maze3DTestPeer::getUsage(*router_), usage_before);
  }

  // check_guard_env == false ignores a tight guard box.
  {
    std::vector<PendingGraphUpdate> updates;
    EXPECT_FALSE(Maze3DTestPeer::routeNetWithGuard(*router_,
                                                   net,
                                                   2,
                                                   0,
                                                   10,
                                                   /*check_guard=*/false,
                                                   tight_guards[0],
                                                   updates,
                                                   /*preset_escaped=*/true));
    Maze3DTestPeer::rollback(*router_, updates);
    Maze3DTestPeer::setTree(*router_, net, tree_before);
    EXPECT_EQ(Maze3DTestPeer::getUsage(*router_), usage_before);
  }
}

TEST_F(Maze3DTest, BuildMaze3DDagDependenciesAndBoundaries)
{
  auto add_h_net = [this](const char* name, int x1, int x2, int y) {
    std::vector<GPoint3D> grids;
    for (int x = x1; x <= x2; x++) {
      grids.push_back(GPoint3D{
          .x = static_cast<int16_t>(x),
          .y = static_cast<int16_t>(y),
          .layer = 0,
      });
    }
    return addNet(name, grids);
  };
  auto sorted_children = [](const Maze3DDag& dag, int u) {
    std::vector<int> out(dag.adj_targets.begin() + dag.adj_head[u],
                         dag.adj_targets.begin() + dag.adj_head[u + 1]);
    std::ranges::sort(out);
    return out;
  };
  auto drain_ready = [](Maze3DDag& dag) {
    std::vector<int> out;
    while (!dag.ready.empty()) {
      out.push_back(dag.ready.top());
      dag.ready.pop();
    }
    return out;
  };

  initGrid(128, 128, "dag128");
  const auto empty_dag = Maze3DTestPeer::buildDag(*router_, {}, 0, 0, 1, 0, 10);
  EXPECT_TRUE(empty_dag.in_degree.empty());
  EXPECT_EQ(empty_dag.adj_head, std::vector<int>({0}));
  EXPECT_TRUE(empty_dag.adj_targets.empty());
  EXPECT_TRUE(empty_dag.ready.empty());

  // 128x128 maps to 64x64 coarse cells (2x2 GCells per coarse cell).
  const int n0 = add_h_net("n0", 10, 14, 10);
  const int n1 = add_h_net("n1", 16, 20, 10);
  const int n_far = add_h_net("n_far", 124, 126, 126);
  const int n_inactive = add_h_net("n_inactive", 10, 11, 10);
  const int n3 = add_h_net("n3", 10, 18, 12);
  const std::vector<int> active = {n0, n1, n_far, n_inactive, n3};

  // expand=1 -> pad=1 for 2-pin single-edge, ripup_lb=1 skips n_inactive.
  auto dag = Maze3DTestPeer::buildDag(*router_, active, 0, 5, 1, 1, 20);
  ASSERT_EQ(dag.in_degree.size(), 5U);
  EXPECT_FALSE(dag.envelopes[3].active);
  EXPECT_EQ(dag.envelopes[2].x2, 127);
  EXPECT_EQ(dag.envelopes[2].y2, 127);
  EXPECT_EQ(dag.in_degree[0].load(), 0);
  EXPECT_EQ(dag.in_degree[1].load(), 1);
  EXPECT_EQ(dag.in_degree[2].load(), 0);
  EXPECT_EQ(dag.in_degree[3].load(), 0);
  EXPECT_EQ(dag.in_degree[4].load(), 2);
  // Multi-cell overlap between n0 and n1 deduplicates to one edge.
  EXPECT_EQ(sorted_children(dag, 0), (std::vector<int>{1, 4}));
  EXPECT_EQ(sorted_children(dag, 1), (std::vector<int>{4}));
  EXPECT_TRUE(sorted_children(dag, 2).empty());
  EXPECT_TRUE(sorted_children(dag, 3).empty());
  EXPECT_TRUE(sorted_children(dag, 4).empty());
  EXPECT_EQ(drain_ready(dag), (std::vector<int>{0, 2, 3}));

  // Non-zero w_start slice sees only {n1, n_far}.
  auto slice = Maze3DTestPeer::buildDag(*router_, active, 1, 2, 1, 1, 20);
  ASSERT_EQ(slice.in_degree.size(), 2U);
  EXPECT_EQ(slice.in_degree[0].load(), 0);
  EXPECT_EQ(slice.in_degree[1].load(), 0);
  EXPECT_TRUE(slice.adj_targets.empty());
  EXPECT_EQ(drain_ready(slice), (std::vector<int>{0, 1}));

  // X and Y coarse-bucket scaling boundaries (expand=0 -> pad=0).
  // n_xa env.x2=40 and n_xb env.x1=41 share coarse bucket 20 despite
  // disjoint GCells, while n_xc env.x1=48 is in bucket 24.
  const int n_xa = add_h_net("n_xa", 37, 40, 60);
  const int n_xb = add_h_net("n_xb", 41, 44, 60);
  const int n_xc = add_h_net("n_xc", 48, 51, 60);
  auto x_dag
      = Maze3DTestPeer::buildDag(*router_, {n_xa, n_xb, n_xc}, 0, 3, 0, 1, 20);
  EXPECT_EQ(sorted_children(x_dag, 0), (std::vector<int>{1}));
  EXPECT_TRUE(sorted_children(x_dag, 1).empty());
  EXPECT_EQ(drain_ready(x_dag), (std::vector<int>{0, 2}));

  // n_ya env.y2=40 and n_yb env.y1=41 share coarse row 20, while n_yc
  // env.y1=42 sits in coarse row 21.
  const int n_ya = add_h_net("n_ya", 80, 83, 40);
  const int n_yb = add_h_net("n_yb", 80, 83, 41);
  const int n_yc = add_h_net("n_yc", 80, 83, 42);
  auto y_dag
      = Maze3DTestPeer::buildDag(*router_, {n_ya, n_yb, n_yc}, 0, 3, 0, 1, 20);
  EXPECT_EQ(sorted_children(y_dag, 0), (std::vector<int>{1}));
  EXPECT_TRUE(sorted_children(y_dag, 1).empty());
  EXPECT_EQ(drain_ready(y_dag), (std::vector<int>{0, 2}));

  // Zero-dimension grid marks all envelopes inactive without dividing by zero.
  const auto [saved_x, saved_y] = Maze3DTestPeer::gridDims(*router_);
  Maze3DTestPeer::setGridDims(*router_, 0, 0);
  auto zero_dag = Maze3DTestPeer::buildDag(*router_, {n0, n1}, 0, 2, 1, 1, 20);
  Maze3DTestPeer::setGridDims(*router_, saved_x, saved_y);
  EXPECT_FALSE(zero_dag.envelopes[0].active);
  EXPECT_FALSE(zero_dag.envelopes[1].active);
  EXPECT_TRUE(zero_dag.adj_targets.empty());
  EXPECT_EQ(drain_ready(zero_dag), (std::vector<int>{0, 1}));
}

GPoint3D makeGridPt(const int x, const int y, const int layer)
{
  return {
      .x = static_cast<int16_t>(x),
      .y = static_cast<int16_t>(y),
      .layer = static_cast<int16_t>(layer),
  };
}

std::unique_ptr<FastRouteCore> makeParallelRouter(
    odb::dbDatabase* db,
    utl::Logger* logger,
    utl::ServiceRegistry* registry,
    stt::SteinerTreeBuilder* stt_builder,
    const int grid,
    const int threads,
    const int num_layers = 2)
{
  auto router = std::make_unique<FastRouteCore>(
      db, logger, registry, stt_builder, nullptr);
  router->setTileSize(100);
  router->setGridsAndLayers(grid, grid, num_layers);
  for (int layer = 0; layer < num_layers; layer++) {
    router->addLayerDirection(layer,
                              (layer % 2 == 0) ? odb::dbTechLayerDir::HORIZONTAL
                                               : odb::dbTechLayerDir::VERTICAL);
  }
  router->initEdges();
  router->initAuxVar();
  router->setIncrementalGrt(true);
  router->setNumThreads(threads);
  Maze3DTestPeer::setViaCost(*router, 1);
  for (int layer = 0; layer < num_layers; layer++) {
    if (layer % 2 == 0) {
      for (int y = 0; y < grid; y++) {
        for (int x = 0; x < grid - 1; x++) {
          router->setEdgeCapacity(x, y, x + 1, y, layer + 1, 10);
        }
      }
    } else {
      for (int y = 0; y < grid - 1; y++) {
        for (int x = 0; x < grid; x++) {
          router->setEdgeCapacity(x, y, x, y + 1, layer + 1, 10);
        }
      }
    }
  }
  return router;
}

int addCustomNet(FastRouteCore& router,
                 odb::dbBlock* block,
                 const char* name,
                 const std::vector<GPoint3D>& pins,
                 const std::vector<GPoint3D>& pts,
                 const std::vector<RoutedEdge>& edges,
                 const int max_layer = 1)
{
  auto* db_net = odb::dbNet::create(block, name);
  FrNet* fr_net
      = router.addNet(db_net, false, false, 0, 1, 0, max_layer, 0, nullptr);
  int net_id = 0;
  bool exists = false;
  router.getNetId(db_net, net_id, exists);
  for (const auto& pin : pins) {
    fr_net->addPin(pin.x, pin.y, pin.layer);
  }
  StTree tree;
  tree.num_terminals = static_cast<int>(pins.size());
  for (size_t i = 0; i < pts.size(); i++) {
    const int idx = static_cast<int>(i);
    if (idx < tree.num_terminals) {
      tree.node_to_pin_idx[idx] = idx;
    }
    TreeNode node{};
    node.x = pts[i].x;
    node.y = pts[i].y;
    node.stackAlias = idx;
    node.assigned = true;
    std::ranges::fill(node.nbr, -1);
    std::ranges::fill(node.edge, -1);
    node.botL = pts[i].layer;
    node.topL = pts[i].layer;
    tree.nodes.push_back(node);
  }
  for (const auto& routed_edge : edges) {
    const int edge_id = static_cast<int>(tree.edges.size());
    TreeEdge edge;
    edge.n1 = routed_edge.n1;
    edge.n1a = routed_edge.n1;
    edge.n2 = routed_edge.n2;
    edge.n2a = routed_edge.n2;
    edge.assigned = true;
    edge.len
        = std::abs(routed_edge.grids.front().x - routed_edge.grids.back().x)
          + std::abs(routed_edge.grids.front().y - routed_edge.grids.back().y);
    edge.route.type = RouteType::MazeRoute;
    edge.route.grids = routed_edge.grids;
    edge.route.routelen = static_cast<int>(routed_edge.grids.size()) - 1;
    for (const int vertex_id : {edge.n1, edge.n2}) {
      auto& node = tree.nodes[vertex_id];
      const int layer = vertex_id == edge.n1 ? routed_edge.grids.front().layer
                                             : routed_edge.grids.back().layer;
      node.nbr[node.nbr_count] = vertex_id == edge.n1 ? edge.n2 : edge.n1;
      node.edge[node.nbr_count++] = edge_id;
      node.eID[node.conCNT] = edge_id;
      node.heights[node.conCNT++] = layer;
    }
    for (int i = 0; i < edge.route.routelen; i++) {
      const auto& pt_a = routed_edge.grids[i];
      const auto& pt_b = routed_edge.grids[i + 1];
      if (pt_a.layer == pt_b.layer) {
        router.updateEdge2DAnd3DUsage(std::min(pt_a.x, pt_b.x),
                                      std::min(pt_a.y, pt_b.y),
                                      std::max(pt_a.x, pt_b.x),
                                      std::max(pt_a.y, pt_b.y),
                                      pt_a.layer + 1,
                                      1,
                                      db_net);
      }
    }
    tree.edges.push_back(std::move(edge));
  }
  Maze3DTestPeer::setTree(router, net_id, std::move(tree));
  return net_id;
}

int addTwoPinNet(FastRouteCore& router,
                 odb::dbBlock* block,
                 const char* name,
                 const int x1,
                 const int y1,
                 const int x2,
                 const int y2)
{
  std::vector<GPoint3D> g{makeGridPt(x1, y1, 0)};
  for (int x = x1 + 1; x <= x2; x++) {
    g.push_back(makeGridPt(x, y1, 0));
  }
  g.push_back(makeGridPt(x2, y1, 1));
  for (int y = y1 + 1; y <= y2; y++) {
    g.push_back(makeGridPt(x2, y, 1));
  }
  g.push_back(makeGridPt(x2, y2, 0));
  return addCustomNet(router,
                      block,
                      name,
                      {makeGridPt(x1, y1, 0), makeGridPt(x2, y2, 0)},
                      {makeGridPt(x1, y1, 0), makeGridPt(x2, y2, 0)},
                      {{.n1 = 0, .n2 = 1, .grids = g}});
}

struct ParallelRunResult
{
  std::vector<int> usage;
  std::set<std::pair<int, int>> dirty;
  int overflow = 0;
  std::vector<std::vector<GPoint3D>> routes;
  int rollbacks = 0;
};

void expectSameResult(const ParallelRunResult& got,
                      const ParallelRunResult& want)
{
  EXPECT_EQ(got.usage, want.usage);
  EXPECT_EQ(got.dirty, want.dirty);
  EXPECT_EQ(got.overflow, want.overflow);
  ASSERT_EQ(got.routes.size(), want.routes.size());
  for (size_t i = 0; i < want.routes.size(); i++) {
    ASSERT_EQ(got.routes[i].size(), want.routes[i].size());
    for (size_t j = 0; j < want.routes[i].size(); j++) {
      EXPECT_EQ(got.routes[i][j].x, want.routes[i][j].x);
      EXPECT_EQ(got.routes[i][j].y, want.routes[i][j].y);
      EXPECT_EQ(got.routes[i][j].layer, want.routes[i][j].layer);
    }
  }
}

TEST_F(Maze3DTest, ParallelMultiPinSteinerShiftMatchesSingleThread)
{
  auto run = [&](const int threads, const int window_size = 0) {
    auto* block = odb::dbBlock::create(block_, "par_blk");
    auto router = makeParallelRouter(
        db_.get(), &logger_, &registry_, &stt_builder_, 16, threads);
    std::vector<int> net_ids;
    auto add_quad = [&](const char* name, const int ox, const int oy) {
      const std::vector<GPoint3D> pins{
          makeGridPt(ox, oy + 1, 0),
          makeGridPt(ox + 2, oy, 0),
          makeGridPt(ox + 2, oy + 2, 0),
      };
      const std::vector<GPoint3D> pts{
          pins[0],
          pins[1],
          pins[2],
          makeGridPt(ox + 1, oy + 1, 0),
      };
      const std::vector<RoutedEdge> edges{
          {
              .n1 = 0,
              .n2 = 3,
              .grids
              = {makeGridPt(ox, oy + 1, 0), makeGridPt(ox + 1, oy + 1, 0)},
          },
          {
              .n1 = 3,
              .n2 = 1,
              .grids = {
                  makeGridPt(ox + 1, oy + 1, 0),
                  makeGridPt(ox + 2, oy + 1, 0),
                  makeGridPt(ox + 2, oy + 1, 1),
                  makeGridPt(ox + 2, oy, 1),
                  makeGridPt(ox + 2, oy, 0),
              },
          },
          {
              .n1 = 3,
              .n2 = 2,
              .grids = {
                  makeGridPt(ox + 1, oy + 1, 0),
                  makeGridPt(ox + 1, oy + 1, 1),
                  makeGridPt(ox + 1, oy + 2, 1),
                  makeGridPt(ox + 1, oy + 2, 0),
                  makeGridPt(ox + 2, oy + 2, 0),
              },
          },
      };
      const int id = addCustomNet(*router, block, name, pins, pts, edges);
      router->addAdjustment(ox + 1, oy + 1, ox + 2, oy + 1, 1, 0, true);
      net_ids.push_back(id);
    };
    add_quad("q0", 0, 0);
    add_quad("q1", 12, 0);
    add_quad("q2", 0, 12);
    add_quad("q3", 12, 12);
    add_quad("q4", 6, 6);
    add_quad("q5", 6, 6);
    add_quad("q6", 0, 0);
    add_quad("q7", 12, 12);
    add_quad("skip0", 0, 6);
    if (threads > 1) {
      std::vector<int> active(net_ids.begin(), net_ids.begin() + 8);
      Maze3DTestPeer::runParallelWithWindow(
          *router,
          active,
          threads,
          window_size > 0 ? window_size : Maze3DTestPeer::kWindowSize);
    } else {
      Maze3DTestPeer::route(*router, net_ids);
    }
    ParallelRunResult res;
    for (int k = 0; k < 8; k++) {
      for (const auto& edge :
           Maze3DTestPeer::getTree(*router, net_ids[k]).edges) {
        res.routes.push_back(edge.route.grids);
      }
    }
    res.usage = Maze3DTestPeer::getUsage(*router);
    res.dirty = Maze3DTestPeer::dirtyTiles(*router);
    res.overflow = Maze3DTestPeer::getOverflow3D(*router);
    res.rollbacks = Maze3DTestPeer::lastMaze3DRollbacks(*router);
    odb::dbBlock::destroy(block);
    return res;
  };
  const ParallelRunResult ref = run(1);
  EXPECT_EQ(ref.rollbacks, 0);
  for (const int threads : {3, 5, 7, 8, 16}) {
    const ParallelRunResult got = run(threads);
    EXPECT_EQ(got.rollbacks, 0);
    expectSameResult(got, ref);
  }
  const ParallelRunResult multi_win = run(4, /*window_size=*/3);
  EXPECT_EQ(multi_win.rollbacks, 0);
  expectSameResult(multi_win, ref);
}

int addEscapingMultiNetAt(FastRouteCore& router,
                          odb::dbBlock* block,
                          const char* name,
                          const int dx,
                          const int dy)
{
  const std::vector<GPoint3D> m_pins{
      makeGridPt(10 + dx, 10 + dy, 0),
      makeGridPt(10 + dx, 12 + dy, 0),
      makeGridPt(11 + dx, 11 + dy, 0),
  };
  const std::vector<GPoint3D> m_pts{
      m_pins[0],
      m_pins[1],
      m_pins[2],
      makeGridPt(10 + dx, 11 + dy, 0),
  };
  const std::vector<RoutedEdge> m_edges{
      {
          .n1 = 0,
          .n2 = 3,
          .grids = {
              makeGridPt(10 + dx, 10 + dy, 0),
              makeGridPt(10 + dx, 10 + dy, 1),
              makeGridPt(10 + dx, 11 + dy, 1),
              makeGridPt(10 + dx, 11 + dy, 0),
          },
      },
      {
          .n1 = 3,
          .n2 = 1,
          .grids = {
              makeGridPt(10 + dx, 11 + dy, 0),
              makeGridPt(10 + dx, 11 + dy, 1),
              makeGridPt(10 + dx, 12 + dy, 1),
              makeGridPt(10 + dx, 12 + dy, 0),
          },
      },
      {
          .n1 = 3,
          .n2 = 2,
          .grids = {
              makeGridPt(10 + dx, 11 + dy, 0),
              makeGridPt(11 + dx, 11 + dy, 0),
          },
      },
  };
  const int net_id = addCustomNet(router, block, name, m_pins, m_pts, m_edges);
  for (int x = 8 + dx; x <= 14 + dx; x++) {
    router.addAdjustment(x, 10 + dy, x, 11 + dy, 2, 0, true);
    router.addAdjustment(x, 11 + dy, x, 12 + dy, 2, 0, true);
  }
  return net_id;
}

int addEscapingMultiNet(FastRouteCore& router, odb::dbBlock* block)
{
  return addEscapingMultiNetAt(router, block, "multi", 0, 0);
}

TEST_F(Maze3DTest, ParallelEnvelopeEscapeRollbackMatchesSingleThread)
{
  auto run = [&](const int threads,
                 const int window_size = 0,
                 const bool multi_later = false) {
    auto* block = odb::dbBlock::create(block_, "rollback_blk");
    auto router = makeParallelRouter(
        db_.get(), &logger_, &registry_, &stt_builder_, 24, threads);
    const int n_multi = addEscapingMultiNet(*router, block);
    const int far1 = addTwoPinNet(*router, block, "far1", 0, 0, 2, 2);
    const int far2 = addTwoPinNet(*router, block, "far2", 18, 18, 21, 21);
    const int far3 = addTwoPinNet(*router, block, "far3", 18, 0, 21, 2);
    const int near = addTwoPinNet(*router, block, "near", 4, 10, 6, 12);
    const int pad = addTwoPinNet(*router, block, "pad", 0, 18, 2, 20);
    router->addAdjustment(0, 0, 1, 0, 1, 0, true);
    router->addAdjustment(18, 18, 19, 18, 1, 0, true);
    router->addAdjustment(18, 0, 19, 0, 1, 0, true);
    const std::vector<int> net_ids
        = multi_later ? std::vector<int>{far1, far2, far3, n_multi, near, pad}
                      : std::vector<int>{n_multi, far1, far2, far3, near, pad};
    if (threads > 1) {
      std::vector<int> active(net_ids.begin(), net_ids.begin() + 5);
      Maze3DTestPeer::runParallelWithWindow(
          *router,
          active,
          threads,
          window_size > 0 ? window_size : Maze3DTestPeer::kWindowSize);
    } else {
      Maze3DTestPeer::route(*router, net_ids);
    }
    ParallelRunResult res;
    for (const int id : net_ids) {
      for (const auto& edge : Maze3DTestPeer::getTree(*router, id).edges) {
        res.routes.push_back(edge.route.grids);
      }
    }
    res.usage = Maze3DTestPeer::getUsage(*router);
    res.dirty = Maze3DTestPeer::dirtyTiles(*router);
    res.overflow = Maze3DTestPeer::getOverflow3D(*router);
    res.rollbacks = Maze3DTestPeer::lastMaze3DRollbacks(*router);
    odb::dbBlock::destroy(block);
    return res;
  };
  const ParallelRunResult ref = run(1);
  EXPECT_EQ(ref.rollbacks, 0);
  for (const int threads : {3, 5, 7, 8, 16}) {
    const ParallelRunResult got = run(threads);
    EXPECT_GE(got.rollbacks, 1);
    expectSameResult(got, ref);
  }
  const ParallelRunResult multi_win = run(4, /*window_size=*/2);
  EXPECT_EQ(multi_win.rollbacks, 1);
  expectSameResult(multi_win, ref);

  const ParallelRunResult ref_later
      = run(1, /*window_size=*/0, /*multi_later=*/true);
  for (const int window_size : {0, 2}) {
    const ParallelRunResult got_later
        = run(4, window_size, /*multi_later=*/true);
    EXPECT_EQ(got_later.rollbacks, 1);
    expectSameResult(got_later, ref_later);
  }
}

TEST_F(Maze3DTest, ParallelDispatchGateAndGuards)
{
  auto make_batch = [&](FastRouteCore& router,
                        odb::dbBlock* block,
                        const int active_count,
                        const bool with_escape) {
    // mazeRouteMSMDOrder3D processes floor(N * 0.9) nets in non-res-aware mode.
    const int total_count = ((active_count * 10) + 8) / 9;
    std::vector<int> ids;
    ids.reserve(total_count);
    if (with_escape) {
      ids.push_back(addEscapingMultiNet(router, block));
    }
    router.addAdjustment(0, 0, 1, 0, 1, 0, true);
    for (int i = static_cast<int>(ids.size()); i < total_count; i++) {
      const std::string name = "g" + std::to_string(i);
      const int x = (i % 5) * 4;
      const int y = ((i / 5) % 4) * 5;
      ids.push_back(
          addTwoPinNet(router, block, name.c_str(), x, y, x + 2, y + 1));
    }
    return ids;
  };

  constexpr int kMin = Maze3DTestPeer::kMinParallelNets;

  // Below threshold (kMin - 1) stays serial even with an escaping net.
  {
    auto* block = odb::dbBlock::create(block_, "below_thresh_blk");
    auto router = makeParallelRouter(
        db_.get(), &logger_, &registry_, &stt_builder_, 24, 4);
    const std::vector<int> ids = make_batch(*router, block, kMin - 1, true);
    Maze3DTestPeer::route(*router, ids);
    EXPECT_EQ(Maze3DTestPeer::lastMaze3DRollbacks(*router), 0);
    odb::dbBlock::destroy(block);
  }

  // At threshold (kMin) without escape: parallel matches serial (incl.
  // overflow).
  {
    auto run_det = [&](const int threads) {
      auto* block = odb::dbBlock::create(block_, "at_thresh_det_blk");
      auto router = makeParallelRouter(
          db_.get(), &logger_, &registry_, &stt_builder_, 24, threads);
      const std::vector<int> ids = make_batch(*router, block, kMin, false);
      Maze3DTestPeer::route(*router, ids);
      ParallelRunResult res;
      res.usage = Maze3DTestPeer::getUsage(*router);
      res.dirty = Maze3DTestPeer::dirtyTiles(*router);
      res.overflow = Maze3DTestPeer::getOverflow3D(*router);
      res.rollbacks = Maze3DTestPeer::lastMaze3DRollbacks(*router);
      odb::dbBlock::destroy(block);
      return res;
    };
    const ParallelRunResult ref = run_det(1);
    const ParallelRunResult got = run_det(4);
    EXPECT_EQ(got.rollbacks, 0);
    expectSameResult(got, ref);
  }

  // At the dispatch threshold, an escaped window must still match serial
  // routing while pending_updates and debug_->net stay on the serial path.
  {
    auto run_esc = [&](const int threads) {
      auto* block = odb::dbBlock::create(block_, "at_thresh_esc_blk");
      auto router = makeParallelRouter(
          db_.get(), &logger_, &registry_, &stt_builder_, 24, threads);
      const std::vector<int> ids = make_batch(*router, block, kMin, true);
      Maze3DTestPeer::route(*router, ids);
      ParallelRunResult res;
      for (const int id : ids) {
        for (const auto& edge : Maze3DTestPeer::getTree(*router, id).edges) {
          res.routes.push_back(edge.route.grids);
        }
      }
      res.usage = Maze3DTestPeer::getUsage(*router);
      res.dirty = Maze3DTestPeer::dirtyTiles(*router);
      res.overflow = Maze3DTestPeer::getOverflow3D(*router);
      res.rollbacks = Maze3DTestPeer::lastMaze3DRollbacks(*router);
      odb::dbBlock::destroy(block);
      return res;
    };
    const ParallelRunResult ref = run_esc(1);
    EXPECT_EQ(ref.rollbacks, 0);
    for (const int threads : {2, 4, 8}) {
      const ParallelRunResult got = run_esc(threads);
      EXPECT_GE(got.rollbacks, 1);
      expectSameResult(got, ref);
    }
  }
  {
    auto* block = odb::dbBlock::create(block_, "pending_guard_blk");
    auto router = makeParallelRouter(
        db_.get(), &logger_, &registry_, &stt_builder_, 24, 4);
    const std::vector<int> ids = make_batch(*router, block, kMin, true);
    std::vector<PendingGraphUpdate> pending;
    Maze3DTestPeer::route(*router, ids, 3, 10, &pending);
    EXPECT_FALSE(pending.empty());
    EXPECT_EQ(Maze3DTestPeer::lastMaze3DRollbacks(*router), 0);
    odb::dbBlock::destroy(block);
  }
  {
    auto* block = odb::dbBlock::create(block_, "debug_guard_blk");
    auto router = makeParallelRouter(
        db_.get(), &logger_, &registry_, &stt_builder_, 24, 4);
    const std::vector<int> ids = make_batch(*router, block, kMin, true);
    Maze3DTestPeer::setDebugNet(*router, block->findNet("g1"));
    Maze3DTestPeer::route(*router, ids);
    EXPECT_EQ(Maze3DTestPeer::lastMaze3DRollbacks(*router), 0);
    odb::dbBlock::destroy(block);
  }
}

TEST_F(Maze3DTest, ParallelTrimsOversizedWorkerScratch)
{
  // 200x200x2 = 80,000 cells > kMaxRetainedScratchCells (65,536).
  auto* block = odb::dbBlock::create(block_, "trim_scratch_blk");
  auto router = makeParallelRouter(
      db_.get(), &logger_, &registry_, &stt_builder_, 200, 2);
  const int big0 = addTwoPinNet(*router, block, "big0", 0, 0, 199, 199);
  const int small0 = addTwoPinNet(*router, block, "small0", 0, 0, 2, 2);
  router->addAdjustment(0, 0, 1, 0, 1, 0, true);
  size_t max_cap = 0;
  Maze3DTestPeer::runParallelWithWindow(
      *router,
      {big0, small0},
      /*workers=*/2,
      /*window_size=*/Maze3DTestPeer::kWindowSize,
      /*expand=*/1,
      /*ripup_ub=*/500,
      &max_cap);
  EXPECT_LE(max_cap, Maze3DTestPeer::kMaxScratchCells);
  odb::dbBlock::destroy(block);
}

TEST_F(Maze3DTest, ParallelWorkerExceptionRollsBackAndRethrows)
{
  auto* block = odb::dbBlock::create(block_, "exc_rollback_blk");
  auto router = makeParallelRouter(
      db_.get(), &logger_, &registry_, &stt_builder_, 24, 4);
  const int ok0 = addTwoPinNet(*router, block, "ok0", 10, 10, 12, 11);
  const int ok1 = addTwoPinNet(*router, block, "ok1", 0, 0, 2, 2);
  const int ok2 = addTwoPinNet(*router, block, "ok2", 18, 0, 20, 2);
  const int ok3 = addTwoPinNet(*router, block, "ok3", 18, 18, 20, 20);
  const int ok4 = addTwoPinNet(*router, block, "ok4", 0, 18, 2, 20);
  const int bad = addCustomNet(*router,
                               block,
                               "bad_diag",
                               {makeGridPt(10, 10, 0), makeGridPt(12, 11, 0)},
                               {makeGridPt(10, 10, 0), makeGridPt(12, 11, 0)},
                               {
                                   {
                                       .n1 = 0,
                                       .n2 = 1,
                                       .grids = {
                                           makeGridPt(10, 10, 0),
                                           makeGridPt(11, 10, 0),
                                           makeGridPt(12, 11, 0),
                                       },
                                   },
                               });
  router->addAdjustment(10, 10, 11, 10, 1, 0, true);
  router->addAdjustment(0, 0, 1, 0, 1, 0, true);
  router->addAdjustment(18, 0, 19, 0, 1, 0, true);
  router->addAdjustment(18, 18, 19, 18, 1, 0, true);

  const std::vector<int> ids{ok0, ok1, ok2, ok3, bad, ok4};
  const std::vector<int> pre_usage = Maze3DTestPeer::getUsage(*router);
  std::vector<StTree> pre_trees;
  pre_trees.reserve(ids.size());
  for (const int id : ids) {
    pre_trees.push_back(Maze3DTestPeer::getTree(*router, id));
  }

  bool caught = false;
  try {
    Maze3DTestPeer::runParallelWithWindow(*router, ids, /*workers=*/4);
  } catch (const std::runtime_error& err) {
    caught = true;
    EXPECT_NE(std::string(err.what()).find("GRT-0122"), std::string::npos);
  }
  EXPECT_TRUE(caught);
  EXPECT_EQ(Maze3DTestPeer::getUsage(*router), pre_usage);
  EXPECT_TRUE(Maze3DTestPeer::dirtyTiles(*router).empty());
  for (size_t i = 0; i < ids.size(); i++) {
    const StTree got = Maze3DTestPeer::getTree(*router, ids[i]);
    ASSERT_EQ(got.nodes.size(), pre_trees[i].nodes.size());
    for (size_t n = 0; n < pre_trees[i].nodes.size(); n++) {
      EXPECT_EQ(got.nodes[n].conCNT, pre_trees[i].nodes[n].conCNT);
      EXPECT_EQ(got.nodes[n].botL, pre_trees[i].nodes[n].botL);
      EXPECT_EQ(got.nodes[n].topL, pre_trees[i].nodes[n].topL);
    }
    ASSERT_EQ(got.edges.size(), pre_trees[i].edges.size());
    for (size_t e = 0; e < pre_trees[i].edges.size(); e++) {
      ASSERT_EQ(got.edges[e].route.grids.size(),
                pre_trees[i].edges[e].route.grids.size());
      for (size_t g = 0; g < pre_trees[i].edges[e].route.grids.size(); g++) {
        EXPECT_EQ(got.edges[e].route.grids[g].x,
                  pre_trees[i].edges[e].route.grids[g].x);
        EXPECT_EQ(got.edges[e].route.grids[g].y,
                  pre_trees[i].edges[e].route.grids[g].y);
        EXPECT_EQ(got.edges[e].route.grids[g].layer,
                  pre_trees[i].edges[e].route.grids[g].layer);
      }
    }
  }
  odb::dbBlock::destroy(block);
}

TEST_F(Maze3DTest, ParallelPrefixRollbackAcrossMultipleEscapes)
{
  auto run = [&](const int threads) {
    auto* block = odb::dbBlock::create(block_, "multi_esc_blk");
    auto router = makeParallelRouter(
        db_.get(), &logger_, &registry_, &stt_builder_, 48, threads);
    // Prefix nets before first escaper, including a blocked net that recovers.
    const int pre0 = addTwoPinNet(*router, block, "pre0", 0, 0, 2, 2);
    const int pre_blk = addTwoPinNet(*router, block, "pre_blk", 45, 0, 47, 2);
    router->addAdjustment(46, 2, 47, 2, 1, 0, true);
    router->addAdjustment(47, 1, 47, 2, 2, 0, true);
    router->addAdjustment(47, 2, 47, 3, 2, 0, true);
    const int pre1 = addTwoPinNet(*router, block, "pre1", 0, 40, 2, 42);
    const int esc0 = addEscapingMultiNetAt(*router, block, "esc0", 0, 0);
    // Middle nets between the two escapers, overlapping esc0 and independent.
    const int mid0 = addTwoPinNet(*router, block, "mid0", 4, 10, 6, 12);
    const int mid1 = addTwoPinNet(*router, block, "mid1", 20, 40, 22, 42);
    const int esc1 = addEscapingMultiNetAt(*router, block, "esc1", 22, 20);
    // Trailing net after the second escaper, plus a blocked net that recovers.
    const int post0 = addTwoPinNet(*router, block, "post0", 26, 30, 28, 32);
    const int post_blk
        = addTwoPinNet(*router, block, "post_blk", 45, 45, 47, 47);
    router->addAdjustment(46, 47, 47, 47, 1, 0, true);
    router->addAdjustment(47, 46, 47, 47, 2, 0, true);
    const int pad = addTwoPinNet(*router, block, "pad", 20, 0, 22, 2);
    router->addAdjustment(0, 0, 1, 0, 1, 0, true);
    router->addAdjustment(0, 40, 1, 40, 1, 0, true);
    router->addAdjustment(20, 40, 21, 40, 1, 0, true);

    const std::vector<int> ids{
        pre0,
        pre_blk,
        pre1,
        esc0,
        mid0,
        mid1,
        esc1,
        post0,
        post_blk,
        pad,
    };
    int recovered = 0;
    if (threads > 1) {
      std::vector<int> active(ids.begin(), ids.begin() + 9);
      recovered = Maze3DTestPeer::runParallelWithWindow(
          *router, active, threads, /*window_size=*/64);
    } else {
      Maze3DTestPeer::route(*router, ids);
    }
    ParallelRunResult res;
    for (const int id : ids) {
      for (const auto& edge : Maze3DTestPeer::getTree(*router, id).edges) {
        res.routes.push_back(edge.route.grids);
      }
    }
    res.usage = Maze3DTestPeer::getUsage(*router);
    res.dirty = Maze3DTestPeer::dirtyTiles(*router);
    res.overflow = Maze3DTestPeer::getOverflow3D(*router);
    res.rollbacks = Maze3DTestPeer::lastMaze3DRollbacks(*router);
    odb::dbBlock::destroy(block);
    return std::pair{res, recovered};
  };

  const auto [ref, unused_ref_rec] = run(1);
  EXPECT_EQ(ref.rollbacks, 0);
  for (const int threads : {2, 4, 8}) {
    const auto [got, got_rec] = run(threads);
    EXPECT_EQ(got.rollbacks, 2);
    EXPECT_EQ(got_rec, 2);
    expectSameResult(got, ref);
  }
}

TEST_F(Maze3DTest, UpdateRouteType23DBridgesToFirstPointOfSecondEdge)
{
  auto run_case = [&](const char* name,
                      const std::vector<GPoint3D>& edge_n1_s3,
                      const std::vector<GPoint3D>& expected_merged) {
    auto* block = odb::dbBlock::create(block_, name);
    auto router = makeParallelRouter(db_.get(),
                                     &logger_,
                                     &registry_,
                                     &stt_builder_,
                                     /*grid=*/6,
                                     /*threads=*/1,
                                     /*num_layers=*/3);

    // Four pins (0..3) and two Steiner nodes (4 = n1, 5 = s3). Rerouting edge 0
    // (n1 -> p0) shifts n1 onto edge 3 (s3 -> p2) at (4, 2), triggering
    // updateRouteType23D to merge edge 1 (p1 -> n1, ending on layer 2) with
    // edge 2 (n1 -> s3, starting on a lower layer and stepping by via).
    const std::vector<GPoint3D> pins{
        makeGridPt(4, 3, 1),
        makeGridPt(0, 0, 2),
        makeGridPt(5, 2, 0),
        makeGridPt(2, 4, 0),
    };
    const std::vector<GPoint3D> pts{
        pins[0],
        pins[1],
        pins[2],
        pins[3],
        makeGridPt(1, 0, 2),
        makeGridPt(2, 2, 0),
    };
    const std::vector<RoutedEdge> edges{
        {
            .n1 = 4,
            .n2 = 0,
            .grids = {
                makeGridPt(1, 0, 0),
                makeGridPt(2, 0, 0),
                makeGridPt(3, 0, 0),
                makeGridPt(4, 0, 0),
                makeGridPt(4, 0, 1),
                makeGridPt(4, 1, 1),
                makeGridPt(4, 2, 1),
                makeGridPt(4, 3, 1),
            },
        },
        {
            .n1 = 1,
            .n2 = 4,
            .grids = {makeGridPt(0, 0, 2), makeGridPt(1, 0, 2)},
        },
        {
            .n1 = 4,
            .n2 = 5,
            .grids = edge_n1_s3,
        },
        {
            .n1 = 5,
            .n2 = 2,
            .grids = {
                makeGridPt(2, 2, 0),
                makeGridPt(3, 2, 0),
                makeGridPt(4, 2, 0),
                makeGridPt(5, 2, 0),
            },
        },
        {
            .n1 = 5,
            .n2 = 3,
            .grids = {
                makeGridPt(2, 2, 0),
                makeGridPt(2, 2, 1),
                makeGridPt(2, 3, 1),
                makeGridPt(2, 4, 1),
                makeGridPt(2, 4, 0),
            },
        },
    };

    const int net_id
        = addCustomNet(*router, block, name, pins, pts, edges, /*max_layer=*/2);
    // Only edge 0 has len > 4 (merged edge 3 has len 4), so routing stops after
    // shifting n1.
    const int skip_id = addTwoPinNet(*router, block, "skip", 0, 5, 1, 5);
    Maze3DTestPeer::route(
        *router, {net_id, skip_id}, /*expand=*/3, /*ripup_ub=*/10, nullptr, 4);

    const StTree result = Maze3DTestPeer::getTree(*router, net_id);
    // updateRouteType23D reuses edge 3 (former C1-C2) for the merged A1-A2.
    const auto& merged = result.edges[3];
    EXPECT_EQ(merged.n1, 1);
    EXPECT_EQ(merged.n2, 5);
    EXPECT_EQ(merged.route.routelen,
              static_cast<int>(expected_merged.size()) - 1);
    ASSERT_EQ(merged.route.grids.size(), expected_merged.size());
    for (size_t i = 0; i < expected_merged.size(); i++) {
      SCOPED_TRACE(i);
      EXPECT_EQ(merged.route.grids[i].x, expected_merged[i].x);
      EXPECT_EQ(merged.route.grids[i].y, expected_merged[i].y);
      EXPECT_EQ(merged.route.grids[i].layer, expected_merged[i].layer);
    }
    EXPECT_EQ(router->totalOverflow(), 0);
    odb::dbBlock::destroy(block);
  };

  // Upward via at start of (n1, s3): layer 2 -> layer 0 -> layer 1.
  // Previously omitted (1, 0, 0) and left a trailing (0, 0, 0) grid point.
  run_case("type23d_up_via",
           {
               makeGridPt(1, 0, 0),
               makeGridPt(1, 0, 1),
               makeGridPt(1, 1, 1),
               makeGridPt(1, 2, 1),
               makeGridPt(1, 2, 0),
               makeGridPt(2, 2, 0),
           },
           {
               makeGridPt(0, 0, 2),
               makeGridPt(1, 0, 2),
               makeGridPt(1, 0, 1),
               makeGridPt(1, 0, 0),
               makeGridPt(1, 0, 1),
               makeGridPt(1, 1, 1),
               makeGridPt(1, 2, 1),
               makeGridPt(1, 2, 0),
               makeGridPt(2, 2, 0),
           });

  // Downward via at start of (n1, s3): layer 2 -> layer 1 -> layer 0.
  // Previously wrote one element past merged.route.grids.end().
  run_case("type23d_down_via",
           {
               makeGridPt(1, 0, 1),
               makeGridPt(1, 0, 0),
               makeGridPt(2, 0, 0),
               makeGridPt(2, 0, 1),
               makeGridPt(2, 1, 1),
               makeGridPt(2, 2, 1),
               makeGridPt(2, 2, 0),
           },
           {
               makeGridPt(0, 0, 2),
               makeGridPt(1, 0, 2),
               makeGridPt(1, 0, 1),
               makeGridPt(1, 0, 0),
               makeGridPt(2, 0, 0),
               makeGridPt(2, 0, 1),
               makeGridPt(2, 1, 1),
               makeGridPt(2, 2, 1),
               makeGridPt(2, 2, 0),
           });
}

}  // namespace
}  // namespace grt
