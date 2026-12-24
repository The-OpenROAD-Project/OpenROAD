// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

#include "DataType.h"
#include "FastRoute.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "tst/physical_builder.h"
#include "utl/ServiceRegistry.h"

namespace grt {

class ResistanceModeTestPeer
{
 public:
  static void initialize(FastRouteCore& router)
  {
    router.preProcessTechLayers();
    router.via_cost_ = 1;
  }

  static bool active(const FastRouteCore& router)
  {
    return router.resistance_aware_;
  }

  static void leaveStaleScope(FastRouteCore& router)
  {
    router.resistance_aware_ = true;
  }

  static int wire(FastRouteCore& router, FrNet* net)
  {
    return router.getWireCost(0, router.tile_size_, net);
  }

  static int via(FastRouteCore& router) { return router.getViaCost(0, 2); }
  static void checkViaSweepAndLut(FastRouteCore& r)
  {
    constexpr int kBig = FastRouteCore::BIG_INT;
    std::mt19937 rng(20261207);  // NOLINT(bugprone-random-generator-seed)
    auto check = [&](int w, std::vector<int64_t> gd) {
      const int n = static_cast<int>(gd.size());
      auto rd = gd;
      std::vector<int> rvl(n, -7);
      auto gvl = rvl;
      for (int l = 0; l < n; ++l) {
        for (int i = 0; i < n; ++i) {
          if (const auto c = rd[l] + int64_t{w} * std::abs(i - l); rd[i] > c) {
            rd[i] = c;
            rvl[i] = l;
          }
        }
      }
      FastRouteCore::propagateViaLinear(n, w, gd.data(), gvl.data());
      ASSERT_EQ(std::tie(gd, gvl), std::tie(rd, rvl));
    };
    for (int w : {1, 2, 3}) {
      check(w, {100, 10 + w, 10, 10 + w, 100, 100, 10, 100, 10, 100});
      for (int n : {1, 2, 3, 5, 10, 15, 20}) {
        std::vector<int64_t> d(n, kBig);
        check(w, d);
        for (int p = 0; p < n; ++p) {
          d[p] = 0;
          check(w, d);
          d[p] = kBig;
        }
        for (int k = 0; k < 400; ++k) {
          for (int64_t& x : d) {
            const int v = rng() % 50;
            if (v < 15) {
              x = kBig;
            } else if (v < 20) {
              x = 2LL * kBig;
            } else {
              x = v - 20;
            }
          }
          check(w, d);
        }
      }
    }
    r.resistance_aware_ = true;
    FastRouteCore::LayerAssignScratch s;
    r.initResViaTables(s);
    ASSERT_EQ(s.res_via_layers, r.num_layers_);
    for (int idx = 0; idx < r.num_layers_ * r.num_layers_; ++idx) {
      const int l = idx / r.num_layers_;
      const int i = idx % r.num_layers_;
      const int v = r.getViaCost(l, i);
      for (int m = 0; m < 3; ++m) {
        EXPECT_EQ(s.res_via_cost[m][idx], v + std::abs(i - l) * (m + 1));
      }
    }
  }

  static float mazeWire(FastRouteCore& router, int net_id)
  {
    return router.getMazeRouteCost3D(net_id, 0, 0, 0, 0, 1, 0, false);
  }

  static float mazeVia(FastRouteCore& router, int net_id)
  {
    return router.getMazeRouteCost3D(net_id, 0, 1, 0, 0, 0, 0, true);
  }

  static float mazeViaLayer(FastRouteCore& router,
                            int net_id,
                            int from_layer,
                            int to_layer)
  {
    return router.getMazeRouteCost3D(
        net_id, from_layer, to_layer, 0, 0, 0, 0, true);
  }

  static Maze3DViaCosts viaCosts(FastRouteCore& router)
  {
    return router.computeMaze3DViaCosts();
  }

  static void setTree(FastRouteCore& router, int net_id, StTree tree)
  {
    router.sttrees_[net_id] = std::move(tree);
  }

  static const StTree& tree(const FastRouteCore& router, int net_id)
  {
    return router.sttrees_[net_id];
  }

  static void assign(FastRouteCore& router, int net_id, bool forward)
  {
    router.assignEdge(net_id, 0, forward);
  }

  static std::vector<OrderNetPin> order(FastRouteCore& router)
  {
    router.netpinOrderInc();
    return router.tree_order_pv_;
  }

  static void updateWorst(FastRouteCore& router, FrNet* net)
  {
    router.updateWorstMetrics(net);
  }

  static void resetWorst(FastRouteCore& router) { router.resetWorstMetrics(); }

  static auto worst(const FastRouteCore& router)
  {
    return std::make_tuple(router.worst_net_resistance_,
                           router.worst_slack_,
                           router.worst_net_length_,
                           router.worst_fanout_);
  }

  static void visitMazeScopes(FastRouteCore& router)
  {
    router.tree_order_pv_.clear();
    for (const int id : router.net_ids_) {
      OrderNetPin order{};
      order.treeIndex = id;
      router.tree_order_pv_.push_back(order);
    }
    // Exercise per-net scope entry, without doing a rip-up or maze search.
    router.mazeRouteMSMDOrder3D(
        0, FastRouteCore::BIG_INT, FastRouteCore::BIG_INT);
  }
};

namespace {

class ResistanceModeTest : public tst::Fixture
{
 protected:
  static constexpr int kNumLayers = 3;
  static constexpr int kLength = 12;
  static constexpr int kTileSize = 2000;

  void SetUp() override
  {
    auto* tech = tst::makeTech(db_.get());
    block_ = tst::makeBlock(db_.get(), tech);
    auto layers
        = tst::makeLayerStack(tech, kNumLayers, {.width = 1000, .pitch = 2000});
    for (auto* metal : layers.metals) {
      metal->setResistance(10.0);
    }
    layers.metal(3)->setResistance(2.0);
    for (auto* cut : layers.cuts) {
      cut->setResistance(10.0);
    }

    router_ = std::make_unique<FastRouteCore>(
        db_.get(), &logger_, &registry_, &stt_builder_, getSta());
    router_->setTileSize(kTileSize);
    router_->setGridsAndLayers(kLength + 1, 2, kNumLayers);
    for (int layer = 0; layer < kNumLayers; layer++) {
      router_->addLayerDirection(layer, layers.metals[layer]->getDirection());
    }
    router_->initEdges();
    router_->initAuxVar();
    ResistanceModeTestPeer::initialize(*router_);
    for (int layer = 1; layer <= kNumLayers; layer++) {
      for (int x = 0; x < kLength; x++) {
        router_->setEdgeCapacity(x, 0, x + 1, 0, layer, 10);
      }
    }
  }

  FrNet* addNet(const char* name,
                bool selected,
                int length = kLength,
                int min_x = 0,
                bool clock = false)
  {
    auto* net = router_->addNet(odb::dbNet::create(block_, name),
                                clock,
                                /*is_local=*/false,
                                /*driver_idx=*/0,
                                /*cost=*/1,
                                /*min_layer=*/0,
                                /*max_layer=*/kNumLayers - 1,
                                /*slack=*/-10,
                                /*edge_cost_per_layer=*/nullptr);
    net->setIsResAware(selected);
    net->setResistance(10.0);
    net->setNetLength(length);
    net->addPin(min_x, 0, 0);
    net->addPin(min_x + length, 0, 0);

    StTree tree;
    tree.num_terminals = 2;
    for (int id = 0; id < 2; id++) {
      TreeNode node{};
      node.x = min_x + id * length;
      node.y = 0;
      node.botL = node.topL = 0;
      node.stackAlias = id;
      node.assigned = true;
      tree.nodes.push_back(node);
      tree.node_to_pin_idx[id] = id;
    }
    TreeEdge edge{};
    edge.n1 = edge.n1a = 0;
    edge.n2 = edge.n2a = 1;
    edge.len = edge.route.routelen = length;
    edge.route.type = RouteType::MazeRoute;
    for (int x = min_x; x <= min_x + length; x++) {
      edge.route.grids.push_back(
          {.x = static_cast<int16_t>(x), .y = 0, .layer = 0});
    }
    tree.edges.push_back(std::move(edge));
    ResistanceModeTestPeer::setTree(*router_, netId(net), std::move(tree));
    ResistanceModeTestPeer::updateWorst(*router_, net);
    return net;
  }

  int netId(FrNet* net)
  {
    int id = -1;
    bool exists = false;
    router_->getNetId(net->getDbNet(), id, exists);
    EXPECT_TRUE(exists);
    return id;
  }

  void expectAssignment(FrNet* net, int layer, int lower_usage, int upper_usage)
  {
    const auto& tree = ResistanceModeTestPeer::tree(*router_, netId(net));
    ASSERT_EQ(tree.edges.size(), 1);
    const auto& edge = tree.edges.front();
    ASSERT_TRUE(edge.assigned);
    ASSERT_EQ(edge.route.grids.size(), kLength + 1);
    for (int x = 0; x <= kLength; x++) {
      SCOPED_TRACE(x);
      EXPECT_EQ(edge.route.grids[x].x, x);
      EXPECT_EQ(edge.route.grids[x].y, 0);
      EXPECT_EQ(edge.route.grids[x].layer, layer);
    }
    for (int x = 0; x < kLength; x++) {
      EXPECT_EQ(router_->getAvailableResources(x, 0, x + 1, 0, 1),
                10 - lower_usage);
      EXPECT_EQ(router_->getAvailableResources(x, 0, x + 1, 0, 3),
                10 - upper_usage);
    }
  }

  void expectOrder(FrNet* first, FrNet* second, bool zero_scores)
  {
    const auto order = ResistanceModeTestPeer::order(*router_);
    ASSERT_EQ(order.size(), 2);
    EXPECT_EQ(order[0].treeIndex, netId(first));
    EXPECT_EQ(order[1].treeIndex, netId(second));
    for (const auto& entry : order) {
      EXPECT_TRUE(std::isfinite(entry.res_aware_score));
      if (zero_scores) {
        EXPECT_FLOAT_EQ(entry.res_aware_score, 0.0f);
      }
    }
  }

  void expectInactiveCosts(FrNet* net)
  {
    EXPECT_FALSE(ResistanceModeTestPeer::active(*router_));
    EXPECT_EQ(ResistanceModeTestPeer::wire(*router_, net), 0);
    EXPECT_EQ(ResistanceModeTestPeer::via(*router_), 0);
    EXPECT_FLOAT_EQ(ResistanceModeTestPeer::mazeWire(*router_, netId(net)), 1);
    EXPECT_FLOAT_EQ(ResistanceModeTestPeer::mazeVia(*router_, netId(net)), 1);
  }

  odb::dbBlock* block_ = nullptr;
  utl::ServiceRegistry registry_{&logger_};
  stt::SteinerTreeBuilder stt_builder_{&logger_};
  std::unique_ptr<FastRouteCore> router_;
};

TEST_F(ResistanceModeTest, InitialDisabledModeHasNoActiveCost)
{
  auto* net = addNet("selected", true);
  expectInactiveCosts(net);
  router_->setResistanceAware(true);
  expectInactiveCosts(net);
}

TEST_F(ResistanceModeTest, DisabledStaleSelectionKeepsLegacyOrder)
{
  auto* short_net = addNet("short", false, 2);
  auto* selected = addNet("selected", true);
  router_->setResistanceAware(false);
  expectOrder(short_net, selected, true);
  EXPECT_TRUE(selected->isResAware());
}

TEST_F(ResistanceModeTest,
       DisabledStaleSelectionWithZeroWorstMetricsHasFiniteScores)
{
  auto* short_net = addNet("short", true, 2);
  auto* selected = addNet("selected", true);
  short_net->setResistance(0.0);
  selected->setResistance(0.0);
  ResistanceModeTestPeer::resetWorst(*router_);
  const auto worst = ResistanceModeTestPeer::worst(*router_);
  router_->setResistanceAware(false);
  expectOrder(short_net, selected, true);
  EXPECT_EQ(ResistanceModeTestPeer::worst(*router_), worst);
}

TEST_F(ResistanceModeTest, PublicModeChangesRestoreLegacyOrderOnReuse)
{
  auto* short_net = addNet("short", false, 2);
  auto* selected = addNet("selected", true);
  router_->setResistanceAware(true);
  expectOrder(selected, short_net, false);
  router_->setResistanceAware(false);
  expectOrder(short_net, selected, true);
  router_->setResistanceAware(true);
  expectOrder(selected, short_net, false);
  router_->setResistanceAware(false);
  expectOrder(short_net, selected, true);
}

TEST_F(ResistanceModeTest, EnabledUnselectedNetHasNoResistanceScore)
{
  auto* short_net = addNet("short", false, 2);
  auto* long_net = addNet("long", false);
  ResistanceModeTestPeer::resetWorst(*router_);
  router_->setResistanceAware(true);
  expectOrder(short_net, long_net, true);
}

TEST_F(ResistanceModeTest, DisabledClockKeepsLegacyOrder)
{
  auto* short_net = addNet("short", false, 2);
  auto* clock = addNet("clock", false, kLength, 0, true);
  router_->setResistanceAware(false);
  expectOrder(short_net, clock, true);
  router_->setResistanceAware(true);
  expectOrder(clock, short_net, true);
}

TEST_F(ResistanceModeTest, DisabledModeRetainsNdrPriority)
{
  auto* short_net = addNet("short", false, 2);
  auto* ndr_net = addNet("ndr", false);
  auto* ndr = odb::dbTechNonDefaultRule::create(block_, "wide");
  ndr_net->getDbNet()->setNonDefaultRule(ndr);
  router_->setResistanceAware(false);
  expectOrder(ndr_net, short_net, true);
}

TEST_F(ResistanceModeTest, DisabledTiesUseTreeId)
{
  auto* first = addNet("first", true, 2);
  auto* second = addNet("second", true, 2);
  second->setResistance(100.0);
  ResistanceModeTestPeer::updateWorst(*router_, second);
  router_->setResistanceAware(false);
  expectOrder(first, second, true);
}

TEST_F(ResistanceModeTest, DisabledLengthTiesUseMinX)
{
  auto* right = addNet("right", true, 2, 4);
  auto* left = addNet("left", false, 2);
  router_->setResistanceAware(false);
  expectOrder(left, right, true);
}

TEST_F(ResistanceModeTest, MazeClearsStaleScopeWhileDisabled)
{
  auto* first = addNet("first", true);
  addNet("last", true);
  router_->setResistanceAware(false);
  // Model an interrupted prior selected-net scope at the maze entry boundary.
  ResistanceModeTestPeer::leaveStaleScope(*router_);
  ResistanceModeTestPeer::visitMazeScopes(*router_);
  expectInactiveCosts(first);
}

TEST_F(ResistanceModeTest, MazeUsesSelectedAndUnselectedScopesOnReuse)
{
  auto* first = addNet("first", true);
  auto* last = addNet("last", true);
  router_->setResistanceAware(true);
  ResistanceModeTestPeer::visitMazeScopes(*router_);
  ASSERT_TRUE(ResistanceModeTestPeer::active(*router_));
  router_->setResistanceAware(false);
  expectInactiveCosts(first);

  first->setIsResAware(false);
  last->setIsResAware(false);
  router_->setResistanceAware(true);
  ResistanceModeTestPeer::visitMazeScopes(*router_);
  expectInactiveCosts(last);

  first->setIsResAware(true);
  last->setIsResAware(true);
  ResistanceModeTestPeer::visitMazeScopes(*router_);
  EXPECT_TRUE(ResistanceModeTestPeer::active(*router_));
}

TEST_F(ResistanceModeTest, MazeViaCostsMatchGetMazeRouteCost3D)
{
  auto* net = addNet("selected", true);
  const int id = netId(net);

  router_->setResistanceAware(false);
  const Maze3DViaCosts disabled = ResistanceModeTestPeer::viaCosts(*router_);
  EXPECT_FALSE(ResistanceModeTestPeer::active(*router_));
  EXPECT_DOUBLE_EQ(disabled.default_wire_res, 0.0);
  ASSERT_EQ(disabled.down_default.size(), kNumLayers);
  ASSERT_EQ(disabled.up_default.size(), kNumLayers);
  EXPECT_FLOAT_EQ(disabled.down_default[0], 0.0f);
  EXPECT_FLOAT_EQ(disabled.up_default[kNumLayers - 1], 0.0f);
  for (int l = 0; l < kNumLayers; l++) {
    if (l > 0) {
      EXPECT_FLOAT_EQ(
          disabled.down_default[l],
          ResistanceModeTestPeer::mazeViaLayer(*router_, id, l, l - 1));
    }
    if (l < kNumLayers - 1) {
      EXPECT_FLOAT_EQ(
          disabled.up_default[l],
          ResistanceModeTestPeer::mazeViaLayer(*router_, id, l, l + 1));
    }
  }

  router_->setResistanceAware(true);
  const Maze3DViaCosts enabled = ResistanceModeTestPeer::viaCosts(*router_);
  EXPECT_FALSE(ResistanceModeTestPeer::active(*router_));
  EXPECT_DOUBLE_EQ(enabled.default_wire_res, 10.0);
  ResistanceModeTestPeer::leaveStaleScope(*router_);
  for (int l = 0; l < kNumLayers; l++) {
    if (l > 0) {
      EXPECT_FLOAT_EQ(
          enabled.down_res_aware[l],
          ResistanceModeTestPeer::mazeViaLayer(*router_, id, l, l - 1));
    }
    if (l < kNumLayers - 1) {
      EXPECT_FLOAT_EQ(
          enabled.up_res_aware[l],
          ResistanceModeTestPeer::mazeViaLayer(*router_, id, l, l + 1));
    }
  }
}

class ResistanceModeAssignmentTest : public ResistanceModeTest,
                                     public testing::WithParamInterface<bool>
{
};

TEST_P(ResistanceModeAssignmentTest,
       SelectedAssignmentUsesExistingResistanceCosts)
{
  auto* net = addNet("selected", true);
  router_->setResistanceAware(true);
  // Existing costs: M1 costs 12*3=36; M3 costs 12*2+6+4=34.
  ResistanceModeTestPeer::assign(*router_, netId(net), GetParam());
  expectAssignment(net, 2, 0, 1);
  EXPECT_TRUE(ResistanceModeTestPeer::active(*router_));
  EXPECT_GT(ResistanceModeTestPeer::wire(*router_, net), 0);
  EXPECT_GT(ResistanceModeTestPeer::via(*router_), 0);
}

TEST_P(ResistanceModeAssignmentTest, UnselectedAssignmentKeepsLegacyLayer)
{
  auto* net = addNet("unselected", false);
  router_->setResistanceAware(true);
  ResistanceModeTestPeer::assign(*router_, netId(net), GetParam());
  expectAssignment(net, 0, 1, 0);
  expectInactiveCosts(net);
}

TEST_P(ResistanceModeAssignmentTest, DisabledSelectedAssignmentKeepsLegacyLayer)
{
  auto* net = addNet("selected", true);
  router_->setResistanceAware(false);
  ResistanceModeTestPeer::assign(*router_, netId(net), GetParam());
  expectAssignment(net, 0, 1, 0);
  expectInactiveCosts(net);
}

TEST_P(ResistanceModeAssignmentTest, AssignmentClearsStaleScopeWhenDisabled)
{
  auto* net = addNet("selected", true);
  router_->setResistanceAware(false);
  ResistanceModeTestPeer::leaveStaleScope(*router_);
  ResistanceModeTestPeer::assign(*router_, netId(net), GetParam());
  expectAssignment(net, 0, 1, 0);
  expectInactiveCosts(net);
}

TEST_P(ResistanceModeAssignmentTest, PublicModesRespectSelectionOnReuse)
{
  auto* selected = addNet("selected", true);
  router_->setResistanceAware(true);
  ResistanceModeTestPeer::assign(*router_, netId(selected), GetParam());
  expectAssignment(selected, 2, 0, 1);
  ASSERT_TRUE(ResistanceModeTestPeer::active(*router_));

  auto* ordinary = addNet("ordinary", false);
  ResistanceModeTestPeer::assign(*router_, netId(ordinary), GetParam());
  expectAssignment(ordinary, 0, 1, 1);
  expectInactiveCosts(ordinary);

  auto* selected_again = addNet("selected_again", true);
  ResistanceModeTestPeer::assign(*router_, netId(selected_again), GetParam());
  expectAssignment(selected_again, 2, 1, 2);
  ASSERT_TRUE(ResistanceModeTestPeer::active(*router_));
  router_->setResistanceAware(false);
  EXPECT_TRUE(selected_again->isResAware());
  expectInactiveCosts(selected_again);
  router_->setResistanceAware(false);
  expectInactiveCosts(selected_again);

  auto* stale_selected = addNet("disabled_selected", true);
  ResistanceModeTestPeer::assign(*router_, netId(stale_selected), GetParam());
  expectAssignment(stale_selected, 0, 2, 2);
  expectInactiveCosts(stale_selected);

  router_->setResistanceAware(true);
  expectInactiveCosts(stale_selected);
  auto* unselected_after_enable = addNet("unselected_after_enable", false);
  ResistanceModeTestPeer::assign(
      *router_, netId(unselected_after_enable), GetParam());
  expectAssignment(unselected_after_enable, 0, 3, 2);
  expectInactiveCosts(unselected_after_enable);

  auto* selected_after_enable = addNet("selected_after_enable", true);
  ResistanceModeTestPeer::assign(
      *router_, netId(selected_after_enable), GetParam());
  expectAssignment(selected_after_enable, 2, 3, 3);
  EXPECT_TRUE(ResistanceModeTestPeer::active(*router_));
}

INSTANTIATE_TEST_SUITE_P(BothDirections,
                         ResistanceModeAssignmentTest,
                         testing::Bool());

TEST_F(ResistanceModeTest, LayerAssignmentViaSweepAndLutExact)
{
  ResistanceModeTestPeer::checkViaSweepAndLut(*router_);
}

TEST_F(ResistanceModeTest, AssignEdgeMinResultHandlesCostsAboveInt32Max)
{
  // Congest all horizontal layers across 3 steps so accumulated gridD costs
  // reach 3 * BIG_INT (3e9 > INT32_MAX), where truncating min_result to int
  // wraps negative and prevents selecting the lower-cost layer.
  constexpr int kSteps = 3;
  for (int layer = 1; layer <= kNumLayers; layer++) {
    for (int x = 0; x < kSteps; x++) {
      router_->setEdgeCapacity(x, 0, x + 1, 0, layer, 0);
    }
  }
  auto run_case = [&](const char* name, int n1_bot, int n1_top, bool n2_asgn) {
    auto* net = addNet(name, /*selected=*/false, kSteps);
    StTree t = ResistanceModeTestPeer::tree(*router_, netId(net));
    t.nodes[0].botL = n1_bot;
    t.nodes[0].topL = n1_top;
    t.nodes[1].assigned = n2_asgn;
    t.nodes[1].botL = 0;
    t.nodes[1].topL = kNumLayers - 1;
    ResistanceModeTestPeer::setTree(*router_, netId(net), std::move(t));
    ResistanceModeTestPeer::assign(*router_, netId(net), /*forward=*/true);
    return ResistanceModeTestPeer::tree(*router_, netId(net))
        .edges[0]
        .route.grids.back()
        .layer;
  };
  // Assigned n2 scans top->bot: layer 0 has cost 3e9 vs layer 2 cost 3e9+2.
  EXPECT_EQ(run_case("overflow_assigned", 0, 1, true), 0);
  // Unassigned n2 scans 0->top: layer 2 has cost 3e9 vs layer 0 cost 3e9+2.
  EXPECT_EQ(run_case("overflow_unassigned", 1, 2, false), 2);
}

TEST_F(ResistanceModeTest, AssignEdgeBigIntSentinelAndReverseDirMask)
{
  // Congest all layers on segment 0 so 1-step costs hit BIG_INT exactly.
  for (int layer = 1; layer <= kNumLayers; layer++) {
    router_->setEdgeCapacity(0, 0, 1, 0, layer, 0);
  }
  auto run_step = [&](const char* name,
                      bool forward,
                      int start_bot,
                      int start_top,
                      bool end_asgn,
                      int end_bot) {
    auto* net = addNet(name, /*selected=*/false, /*length=*/1);
    StTree t = ResistanceModeTestPeer::tree(*router_, netId(net));
    const int src = forward ? 0 : 1;
    const int dst = forward ? 1 : 0;
    t.nodes[src].assigned = true;
    t.nodes[src].botL = start_bot;
    t.nodes[src].topL = start_top;
    t.nodes[dst].assigned = end_asgn;
    t.nodes[dst].botL = end_bot;
    t.nodes[dst].topL = kNumLayers - 1;
    ResistanceModeTestPeer::setTree(*router_, netId(net), std::move(t));
    ResistanceModeTestPeer::assign(*router_, netId(net), forward);
    return ResistanceModeTestPeer::tree(*router_, netId(net))
        .edges[0]
        .route.grids[0]
        .layer;
  };
  // Forward 1-step congested: col_d = [BIG_INT, BIG_INT+1, BIG_INT].
  // Assigned end in [1,2]: layer 2 costs BIG_INT vs layer 1 BIG_INT+1 (via 0).
  EXPECT_EQ(run_step("sentinel_assigned", true, 0, 2, true, 1), 2);
  // Unassigned end: layer 0 ties at BIG_INT and must not be overwritten.
  EXPECT_EQ(run_step("sentinel_unassigned", true, 0, 2, false, 0), 0);
  // Reverse 1-step congested H edge starting on vertical layer 1: segment 0's
  // direction mask must penalize vertical layer 1 (2*BIG_INT) and pick H (0).
  EXPECT_EQ(run_step("reverse_dir_mask", false, 1, 1, false, 0), 0);
}

}  // namespace
}  // namespace grt
