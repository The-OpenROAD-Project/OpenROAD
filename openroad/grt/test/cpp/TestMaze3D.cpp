// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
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
                    std::vector<PendingGraphUpdate>* pending = nullptr)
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
    router.mazeRouteMSMDOrder3D(expand, /*ripupTHlb=*/0, ripup_ub);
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
    return {
        .source_empty = router.maze_3d_scratch_.src_heap.empty(),
        .destination_marks_clear
        = !std::ranges::any_of(router.maze_3d_scratch_.pop_heap2, marked),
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

  void SetUp() override
  {
    logger_.setDebugLevel(utl::GRT, "overflowcheck", 1);
    tech_ = odb::dbTech::create(db_.get(), "tech");
    auto* chip = odb::dbChip::create(db_.get(), tech_);
    block_ = odb::dbBlock::create(chip, "top");
    initGrid(kXGrid, kYGrid);
  }

  void initGrid(int x_grid, int y_grid, const char* sub_block = nullptr)
  {
    if (sub_block != nullptr) {
      block_ = odb::dbBlock::create(block_, sub_block);
    }
    router_ = std::make_unique<FastRouteCore>(
        db_.get(), &logger_, &registry_, &stt_builder_, getSta());
    router_->setTileSize(100);
    router_->setGridsAndLayers(x_grid, y_grid, kNumLayers);
    router_->addLayerDirection(0, odb::dbTechLayerDir::HORIZONTAL);
    router_->addLayerDirection(1, odb::dbTechLayerDir::VERTICAL);
    router_->initEdges();
    router_->initAuxVar();
    router_->setIncrementalGrt(true);
    Maze3DTestPeer::setViaCost(*router_, 1);
    for (int y = 0; y < y_grid; y++) {
      for (int x = 0; x < x_grid - 1; x++) {
        router_->setEdgeCapacity(x, y, x + 1, y, 1, 10);
      }
    }
    for (int y = 0; y < y_grid - 1; y++) {
      for (int x = 0; x < x_grid; x++) {
        router_->setEdgeCapacity(x, y, x, y + 1, 2, 10);
      }
    }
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
                 const std::vector<int8_t>& layer_costs = {})
  {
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
                                 /*min_layer=*/0,
                                 /*max_layer=*/kNumLayers - 1,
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

}  // namespace
}  // namespace grt
