// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FastRoute.h"
#include "grt/GRoute.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/MinMax.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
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

  static void route(FastRouteCore& router, const std::vector<int>& net_ids)
  {
    router.getOverflow3D();
    router.tree_order_pv_.clear();
    for (int net_id : net_ids) {
      OrderNetPin order{};
      order.treeIndex = net_id;
      router.tree_order_pv_.push_back(order);
    }
    router.mazeRouteMSMDOrder3D(
        /*expand=*/3, /*ripupTHlb=*/0, /*ripupTHub=*/10);
    router.getOverflow3D();
  }

  static std::vector<int> getUsage(const FastRouteCore& router)
  {
    std::vector<int> result;
    for (int y = 0; y < router.y_grid_; y++) {
      for (int x = 0; x < router.x_grid_ - 1; x++) {
        result.push_back(router.graph2d_.getUsageH(x, y));
        for (int layer = 0; layer < router.num_layers_; layer++) {
          result.push_back(router.h_edges_3D_[layer][y][x].usage);
        }
      }
    }
    for (int y = 0; y < router.y_grid_ - 1; y++) {
      for (int x = 0; x < router.x_grid_; x++) {
        result.push_back(router.graph2d_.getUsageV(x, y));
        for (int layer = 0; layer < router.num_layers_; layer++) {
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
    return {router.maze_3d_scratch_.src_heap.empty(),
            !std::any_of(router.maze_3d_scratch_.pop_heap2.begin(),
                         router.maze_3d_scratch_.pop_heap2.end(),
                         marked),
            !std::any_of(
                router.in_region_.data(),
                router.in_region_.data() + router.in_region_.num_elements(),
                marked)};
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
    return addTreeNet(
        name, {grids.front(), grids.back()}, {}, {{0, 1, grids}}, is_clock);
  }

  int addTreeNet(const char* name,
                 const std::vector<GPoint3D>& pins,
                 const std::vector<GPoint3D>& steiner_points,
                 const std::vector<RoutedEdge>& edges,
                 bool is_clock = false,
                 int min_layer = 0,
                 int max_layer = -1)
  {
    if (max_layer < 0) {
      max_layer = num_layers_ - 1;
    }
    auto* db_net = odb::dbNet::create(block_, name);
    FrNet* net = router_->addNet(db_net,
                                 is_clock,
                                 /*is_local=*/pins.empty(),
                                 /*driver_idx=*/0,
                                 /*cost=*/1,
                                 min_layer,
                                 max_layer,
                                 /*slack=*/0,
                                 /*edge_cost_per_layer=*/nullptr);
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
                              {{0, 0, 0},
                               {1, 0, 0},
                               {1, 0, 1},
                               {1, 1, 1},
                               {1, 2, 1},
                               {1, 2, 0},
                               {2, 2, 0}});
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
      std::vector<std::pair<int, int>> original_connections;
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
                              {{0, 2, 0},
                               {0, 2, 1},
                               {0, 1, 1},
                               {0, 1, 0},
                               {1, 1, 0},
                               {2, 1, 0},
                               {2, 1, 1},
                               {2, 2, 1},
                               {2, 2, 0}},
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
                              {{0, 2, 0},
                               {0, 2, 1},
                               {0, 1, 1},
                               {0, 1, 0},
                               {1, 1, 0},
                               {2, 1, 0},
                               {2, 1, 1},
                               {2, 2, 1},
                               {2, 2, 0}});
  const auto next_tree = tree(next_net);

  ASSERT_NO_THROW(route({blocked_net, next_net}));

  expectRoute(blocked_net, blocked_tree.edges[0].route.grids);
  expectNodeConnections(blocked_net, blocked_tree);
  expectRoute(next_net, {{0, 2, 0}, {1, 2, 0}, {2, 2, 0}});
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
  const std::vector<GPoint3D> grids{{0, 0, 0}, {1, 0, 0}, {2, 0, 0}};
  const int net = addNet("routable", grids);
  const auto original_tree = tree(net);

  ASSERT_NO_THROW(route({net}));

  expectRoute(net, grids);
  expectNodeConnections(net, original_tree);
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(Maze3DTest, RestoresUpperLayerPinConnectionsAfterHeapUnderflow)
{
  const std::vector<GPoint3D> grids{{0, 0, 1}, {0, 1, 1}, {0, 2, 1}};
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
      {{0, 1, 1}, {2, 0, 1}, {2, 3, 1}},
      {{1, 2, 0}},
      {{0, 3, {{0, 1, 1}, {0, 2, 1}, {0, 2, 0}, {1, 2, 0}}},
       {3, 1, {{1, 2, 0}, {2, 2, 0}, {2, 2, 1}, {2, 1, 1}, {2, 0, 1}}},
       {3,
        2,
        {{1, 2, 0}, {1, 2, 1}, {1, 3, 1}, {1, 3, 0}, {2, 3, 0}, {2, 3, 1}}}});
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
             {{1, 0, 0}, {1, 2, 0}},
             {},
             {{0, 1, {{1, 0, 1}, {1, 1, 1}, {1, 2, 1}}}});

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
             {{0, 1, 0}, {2, 1, 1}, {2, 1, 0}},
             {},
             {{0, 1, {{0, 1, 0}, {1, 1, 0}, {2, 1, 0}}},
              {1, 2, {{2, 1, 1}, {2, 1, 0}}}});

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
             {{1, 0, 1}, {2, 1, 0}, {0, 1, 0}, {1, 2, 1}},
             {},
             {{0, 1, {{1, 0, 1}, {1, 1, 1}, {2, 1, 0}}},
              {2, 3, {{0, 1, 0}, {1, 1, 0}, {1, 2, 1}}}});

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

  const std::vector<GPoint3D> direct{{0, 2, 0}, {1, 2, 0}, {2, 2, 0}};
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

  const std::vector<GPoint3D> direct{{0, 2, 0}, {1, 2, 0}, {2, 2, 0}};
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

  const std::vector<GPoint3D> direct{{0, 2, 0}, {1, 2, 0}, {2, 2, 0}};
  expectRoute(uncon_net, direct);
  EXPECT_EQ(router_->totalOverflow(), 0);
}

TEST(MinHeap3DTest, OrdersPackedAStarKeysAndDecreaseKey)
{
  MinHeap3D heap;
  heap.resize(8);

  auto pack = [](uint32_t f, uint32_t h) {
    return (static_cast<uint64_t>(f) << 32) | h;
  };

  heap.pushSeed(0);
  heap.insert(1, pack(10, 5));
  heap.insert(2, pack(10, 2));  // same f=10, smaller h=2 -> popped before 1
  heap.insert(3, pack(12, 1));
  heap.decreaseKey(3, pack(9, 4));  // smaller f=9 -> popped after seed

  std::vector<int> order;
  while (!heap.empty()) {
    order.push_back(heap.topIdx());
    heap.removeMin();
  }
  EXPECT_EQ(order, (std::vector<int>{0, 3, 2, 1}));
}

TEST_F(Maze3DTest, AStarRoutesAroundBlockedDirectPath)
{
  // Direct edge (0,2)->(1,2)->(2,2) on layer 0 is blocked at (1,2)-(2,2).
  // A* must detour cleanly via y=1 or y=3 with optimal cost (4 wire + 2 via).
  const int net_id = addNet("obstacle_detour",
                            {{0, 2, 0},
                             {0, 2, 1},
                             {0, 1, 1},
                             {0, 0, 1},
                             {0, 0, 0},
                             {1, 0, 0},
                             {2, 0, 0},
                             {2, 0, 1},
                             {2, 1, 1},
                             {2, 2, 1},
                             {2, 2, 0}});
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
  const int net_id = addTreeNet("h_only",
                                {{0, 1, 0}, {2, 1, 0}},
                                {},
                                {{0,
                                  1,
                                  {{0, 1, 0},
                                   {0, 1, 1},
                                   {0, 2, 1},
                                   {0, 2, 0},
                                   {1, 2, 0},
                                   {2, 2, 0},
                                   {2, 2, 1},
                                   {2, 1, 1},
                                   {2, 1, 0}}}},
                                /*is_clock=*/false,
                                /*min_layer=*/0,
                                /*max_layer=*/0);

  ASSERT_NO_THROW(route({net_id}));

  expectRoute(net_id, {{0, 1, 0}, {1, 1, 0}, {2, 1, 0}});
  EXPECT_EQ(router_->totalOverflow(), 0);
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
    m1_route.push_back({x, 1, 0});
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

}  // namespace
}  // namespace grt
