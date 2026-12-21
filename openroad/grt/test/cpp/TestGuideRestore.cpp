// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "ant/AntennaChecker.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "gmock/gmock.h"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "utl/ServiceRegistry.h"

namespace grt {
namespace {

using Via = std::tuple<int, int, int, int>;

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

// x0, y0, layer0, x1, y1, layer1, with (x0, y0, layer0) the lower end.
using Segment = std::tuple<int, int, int, int, int, int>;

// The segments of a route, endpoints and order normalized, so two routes
// compare equal only if they are split into the same segments.
std::vector<Segment> getSegments(const GRoute& route)
{
  std::vector<Segment> segments;
  segments.reserve(route.size());
  for (const GSegment& segment : route) {
    Segment a{segment.init_x,
              segment.init_y,
              segment.init_layer,
              segment.final_x,
              segment.final_y,
              segment.final_layer};
    Segment b{segment.final_x,
              segment.final_y,
              segment.final_layer,
              segment.init_x,
              segment.init_y,
              segment.init_layer};
    segments.push_back(std::min(a, b));
  }
  std::ranges::sort(segments);
  return segments;
}

// x, y, layer, is horizontal
using WireEdge = std::tuple<int, int, int, bool>;

// The wires of a route as unit GCell edges, so two routes compare equal however
// their segments are split.
std::set<WireEdge> getWireEdges(const GRoute& route,
                                const int gcell_width,
                                const int gcell_height)
{
  std::set<WireEdge> edges;
  for (const GSegment& segment : route) {
    if (segment.isVia() || segment.init_layer != segment.final_layer) {
      continue;
    }
    const auto [x_min, x_max] = std::minmax(segment.init_x, segment.final_x);
    const auto [y_min, y_max] = std::minmax(segment.init_y, segment.final_y);
    for (int x = x_min; x < x_max; x += gcell_width) {
      edges.emplace(x, y_min, segment.init_layer, true);
    }
    for (int y = y_min; y < y_max; y += gcell_height) {
      edges.emplace(x_min, y, segment.init_layer, false);
    }
  }
  return edges;
}

class GuideRestoreFixture : public tst::Fixture
{
 protected:
  void readNangate45Design(const std::string& def_name)
  {
    readLiberty("_main/test/Nangate45/Nangate45_typ.lib");
    odb::dbLib* lib = loadTechAndLib(
        "nangate45", "nangate45", "_main/test/Nangate45/Nangate45.lef");
    ASSERT_NE(lib, nullptr);
    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib->getTech());
    std::vector<odb::dbLib*> libs{lib};
    odb::defin reader(db_.get(), &logger_);
    const std::string def = getFilePath("_main/openroad/grt/test/" + def_name);
    ASSERT_TRUE(reader.readChip(libs, def.c_str(), chip));
    block_ = chip->getBlock();
    sta_->postReadDef(block_);
  }

  odb::dbBlock* block_ = nullptr;
  utl::ServiceRegistry registry_{&logger_};
  stt::SteinerTreeBuilder stt_{&logger_};
  ant::AntennaChecker ant_{db_.get(), &logger_};
  dpl::Opendp dpl_{db_.get(), &logger_};
  GlobalRouter
      router_{&logger_, &registry_, &stt_, db_.get(), sta_.get(), &ant_, &dpl_};
};

class GuideRestoreTest : public GuideRestoreFixture,
                         public testing::WithParamInterface<bool>
{
 protected:
  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(readNangate45Design("remove_buffers1.def"));
    router_.setUseCUGR(GetParam());
    router_.setMinRoutingLayer(2);
    router_.setMaxRoutingLayer(8);
    router_.globalRoute(/*save_guides=*/true);
  }

  void removeBuffer(const char* inst_name,
                    odb::dbNet* survivor,
                    const char* removed_net_name)
  {
    odb::dbInst* buf = block_->findInst(inst_name);
    ASSERT_NE(buf, nullptr);
    odb::dbNet* removed = block_->findNet(removed_net_name);
    ASSERT_NE(removed, nullptr);
    buf->findITerm("A")->disconnect();
    buf->findITerm("Z")->disconnect();
    survivor->mergeNet(removed);
    odb::dbInst::destroy(buf);
  }
};

TEST_P(GuideRestoreTest, EcoUndoPreservesVias)
{
  const NetRouteMap original_routes = router_.getRoutes();
  ASSERT_FALSE(original_routes.empty());

  odb::dbGuide* via_guide = nullptr;
  for (const auto& [net, route] : original_routes) {
    const auto vias = getVias(route);
    const std::set<Via> unique_vias(vias.begin(), vias.end());
    EXPECT_EQ(vias.size(), unique_vias.size());
    for (odb::dbGuide* guide : net->getGuides()) {
      if (guide->getViaLayer() != nullptr
          && guide->getLayer() != guide->getViaLayer()) {
        via_guide = guide;
      }
    }
  }
  ASSERT_NE(via_guide, nullptr);

  // Model a pin-covering via saved as guides on both layers.
  odb::dbGuide::create(via_guide->getNet(),
                       via_guide->getViaLayer(),
                       via_guide->getLayer(),
                       via_guide->getBox(),
                       via_guide->isCongested());

  // Undo dispatches the guide-restore callback for each affected net.
  router_.startIncremental();
  odb::dbDatabase::beginEco(block_);
  for (const auto& [net, route] : original_routes) {
    net->clearGuides();
  }
  odb::dbDatabase::undoEco(block_);
  router_.endIncremental();

  const NetRouteMap& restored_routes = router_.getRoutes();
  ASSERT_EQ(restored_routes.size(), original_routes.size());
  for (const auto& [net, route] : original_routes) {
    SCOPED_TRACE(net->getName());
    const auto restored = restored_routes.find(net);
    ASSERT_NE(restored, restored_routes.end());
    EXPECT_EQ(getVias(restored->second), getVias(route));
    // Restored routes are merged like any other, not left a segment per
    // GCell: the parasitics estimate depends on how a route is split.
    EXPECT_EQ(getSegments(restored->second), getSegments(route));
  }
}

// A net restored from its guides by an ECO undo gets the route a fresh load
// of the same guides gives, segment for segment.
TEST_P(GuideRestoreTest, EcoUndoMatchesFreshLoad)
{
  ASSERT_FALSE(router_.getRoutes().empty());

  odb::PtrMap<odb::dbNet, std::vector<Segment>> restored_segments;
  {
    // Move the instances so their nets are rerouted, then undo the move.
    IncrementalGRoute incremental(&router_, block_);
    odb::dbDatabase::beginEco(block_);
    const odb::Rect die = block_->getDieArea();
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
        inst->setLocation(die.xCenter(), die.yCenter());
      }
    }
    ASSERT_FALSE(incremental.updateRoutes().empty());
    odb::dbDatabase::undoEco(block_);
    const odb::PtrSet<odb::dbNet> restored_nets = router_.getDirtyNets();
    ASSERT_FALSE(restored_nets.empty());
    incremental.updateRoutes();
    for (odb::dbNet* net : restored_nets) {
      restored_segments[net] = getSegments(router_.getRoutes().at(net));
    }
  }

  router_.clear();
  router_.loadGuidesFromDB();
  const NetRouteMap& loaded_routes = router_.getRoutes();
  for (const auto& [net, segments] : restored_segments) {
    SCOPED_TRACE(net->getName());
    const auto loaded = loaded_routes.find(net);
    ASSERT_NE(loaded, loaded_routes.end());
    EXPECT_EQ(segments, getSegments(loaded->second));
  }
}

TEST_P(GuideRestoreTest, NestedIncrementalMergePreservesEdgeUsage)
{
  ASSERT_FALSE(router_.hasCongestion());

  auto expect_no_edge_underflow = [&] {
    EXPECT_FALSE(router_.hasCongestion());
    odb::dbGCellGrid* gcell_grid = block_->getGCellGrid();
    ASSERT_NE(gcell_grid, nullptr);
    std::vector<int> grid_x;
    std::vector<int> grid_y;
    gcell_grid->getGridX(grid_x);
    gcell_grid->getGridY(grid_y);
    for (int l = 2; l <= 8; ++l) {
      odb::dbTechLayer* layer = db_->getTech()->findRoutingLayer(l);
      ASSERT_NE(layer, nullptr);
      for (int x = 0; x < static_cast<int>(grid_x.size()) - 1; ++x) {
        for (int y = 0; y < static_cast<int>(grid_y.size()) - 1; ++y) {
          const float cap = gcell_grid->getCapacity(layer, x, y);
          const float usage = gcell_grid->getUsage(layer, x, y);
          EXPECT_LE(usage, cap)
              << "layer=" << layer->getName() << " x=" << x << " y=" << y;
        }
      }
    }
  };

  odb::dbNet* in1 = block_->findNet("in1");
  ASSERT_NE(in1, nullptr);

  // Outer startIncremental() with a nested IncrementalGRoute (as created by
  // est::IncrementalParasiticsGuard during repair_design / repair_timing).
  router_.startIncremental();
  {
    IncrementalGRoute incremental(&router_, block_);

    // Two sequential buffer removals on the same survivor net: the first
    // restores in1's pruned route; the second would previously duplicate n2's
    // segments via duplicate GRouteDbCbk callbacks and double-decrement 3D
    // edge usage into uint16_t underflow.
    removeBuffer("b3", in1, "n1");
    incremental.updateRoutes();
    expect_no_edge_underflow();

    removeBuffer("b2", in1, "n2");
    incremental.updateRoutes();
    expect_no_edge_underflow();
  }

  // Outer startIncremental() callback must remain attached after the inner
  // IncrementalGRoute is destroyed.
  removeBuffer("b1", in1, "n3");
  EXPECT_TRUE(router_.getDirtyNets().contains(in1));
  router_.endIncremental(/*save_guides=*/true);
  expect_no_edge_underflow();
}

TEST_P(GuideRestoreTest, InnerStartEndIncrementalPreservesOuterCallback)
{
  ASSERT_FALSE(router_.hasCongestion());

  odb::dbNet* in1 = block_->findNet("in1");
  ASSERT_NE(in1, nullptr);

  IncrementalGRoute outer(&router_, block_);
  router_.startIncremental();
  removeBuffer("b3", in1, "n1");
  router_.endIncremental(/*save_guides=*/true);
  EXPECT_FALSE(router_.hasCongestion());

  // Outer IncrementalGRoute callback must remain attached after inner
  // endIncremental().
  removeBuffer("b2", in1, "n2");
  EXPECT_TRUE(router_.getDirtyNets().contains(in1));
  outer.updateRoutes();
  EXPECT_FALSE(router_.hasCongestion());
}

TEST_F(GuideRestoreFixture, EndIncrementalThrowReleasesCallbackAndDepth)
{
  ASSERT_NO_FATAL_FAILURE(readNangate45Design("remove_buffers1.def"));
  router_.setMinRoutingLayer(2);
  router_.setMaxRoutingLayer(3);
  router_.setAdjustment(1.0);
  router_.setAllowCongestion(true);
  router_.globalRoute(/*save_guides=*/true);
  ASSERT_TRUE(router_.isCongested());

  // Disallow congestion so updateDirtyRoutes() throws GRT-0232 inside
  // endIncremental().
  router_.setAllowCongestion(false);

  auto move_inst = [](odb::dbInst* inst, int dx, int dy) {
    int x = 0;
    int y = 0;
    inst->getLocation(x, y);
    inst->setLocation(x + dx, y + dy);
  };
  auto expect_grt_error = [](const auto& fn, const char* expected_code) {
    try {
      fn();
      FAIL() << "Expected " << expected_code;
    } catch (const std::runtime_error& error) {
      EXPECT_STREQ(error.what(), expected_code);
    }
  };

  odb::dbInst* b1 = block_->findInst("b1");
  odb::dbInst* b2 = block_->findInst("b2");
  odb::dbInst* b3 = block_->findInst("b3");
  ASSERT_NE(b1, nullptr);
  ASSERT_NE(b2, nullptr);
  ASSERT_NE(b3, nullptr);

  // Standalone startIncremental() / endIncremental() throwing GRT-0232 must
  // still decrement incremental_depth_ and detach the DB callback.
  router_.startIncremental();
  move_inst(b2, 4200, 0);
  ASSERT_FALSE(router_.getDirtyNets().empty());
  expect_grt_error([&] { router_.endIncremental(/*save_guides=*/true); },
                   "GRT-0232");

  expect_grt_error([&] { router_.endIncremental(/*save_guides=*/true); },
                   "GRT-1255");
  ASSERT_TRUE(router_.getDirtyNets().empty());
  move_inst(b1, 4200, 0);
  EXPECT_TRUE(router_.getDirtyNets().empty());

  // Nested inside an outer IncrementalGRoute: a throwing inner
  // endIncremental() must release only its own refcount so the outer callback
  // remains attached while alive and detaches cleanly when destroyed.
  {
    IncrementalGRoute outer(&router_, block_);
    router_.startIncremental();
    move_inst(b2, -4200, 0);
    ASSERT_FALSE(router_.getDirtyNets().empty());
    expect_grt_error([&] { router_.endIncremental(/*save_guides=*/true); },
                     "GRT-0232");

    expect_grt_error([&] { router_.endIncremental(/*save_guides=*/true); },
                     "GRT-1255");
    ASSERT_TRUE(router_.getDirtyNets().empty());
    move_inst(b1, -4200, 0);
    EXPECT_FALSE(router_.getDirtyNets().empty());
  }

  odb::dbNet* in1 = block_->findNet("in1");
  odb::dbNet* n1 = block_->findNet("n1");
  ASSERT_NE(in1, nullptr);
  ASSERT_NE(n1, nullptr);
  ASSERT_FALSE(router_.getDirtyNets().contains(in1));
  ASSERT_FALSE(router_.getDirtyNets().contains(n1));
  move_inst(b3, 4200, 0);
  EXPECT_FALSE(router_.getDirtyNets().contains(in1));
  EXPECT_FALSE(router_.getDirtyNets().contains(n1));
}

TEST_F(GuideRestoreFixture, AttachCallbackRecoversAfterBlockDestroyed)
{
  ASSERT_NO_FATAL_FAILURE(readNangate45Design("remove_buffers1.def"));
  router_.setMinRoutingLayer(2);
  router_.setMaxRoutingLayer(8);
  router_.globalRoute(/*save_guides=*/true);

  // Simulate an unclosed incremental bracket before loading a new block.
  router_.startIncremental();

  odb::dbChip::destroy(db_->getChip());
  odb::dbLib* lib = db_->findLib("nangate45");
  ASSERT_NE(lib, nullptr);
  odb::dbChip* chip = odb::dbChip::create(db_.get(), lib->getTech());
  std::vector<odb::dbLib*> libs{lib};
  odb::defin reader(db_.get(), &logger_);
  const std::string def
      = getFilePath("_main/openroad/grt/test/remove_buffers1.def");
  ASSERT_TRUE(reader.readChip(libs, def.c_str(), chip));
  block_ = chip->getBlock();
  sta_->postReadDef(block_);

  router_.globalRoute(/*save_guides=*/true);

  // Stale incremental depth from the destroyed block must not carry over.
  try {
    router_.endIncremental(/*save_guides=*/true);
    FAIL() << "Expected GRT-1255";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "GRT-1255");
  }

  // Subsequent incremental session on the new block must attach the callback
  // and observe DB edits.
  router_.startIncremental();
  odb::dbInst* b2 = block_->findInst("b2");
  ASSERT_NE(b2, nullptr);
  int x = 0;
  int y = 0;
  b2->getLocation(x, y);
  b2->setLocation(x + 4200, y);
  EXPECT_FALSE(router_.getDirtyNets().empty());
  router_.endIncremental(/*save_guides=*/true);
}

INSTANTIATE_TEST_SUITE_P(RoutingEngines,
                         GuideRestoreTest,
                         testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "CUGR" : "FastRoute";
                         });

// An ECO undo must also restore the nets FastRoute's congestion recovery
// rerouted beyond the dirty ones; left on their new routes, they hold tracks
// the restored dirty nets come back to.
class CongestionRecoveryUndoTest : public GuideRestoreFixture
{
 protected:
  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(readNangate45Design("gcd.def"));
    // Tight enough that the reroute below overflows and the recovery pulls in
    // more nets, loose enough that the recovery then clears the overflow.
    router_.setMinRoutingLayer(2);
    router_.setMaxRoutingLayer(4);
    router_.setAdjustment(0.6);
    router_.globalRoute(/*save_guides=*/true);
  }
};

TEST_F(CongestionRecoveryUndoTest, EcoUndoRestoresRecoveryReroutes)
{
  ASSERT_FALSE(router_.isCongested());
  std::vector<int> grid_x;
  std::vector<int> grid_y;
  block_->getGCellGrid()->getGridX(grid_x);
  block_->getGCellGrid()->getGridY(grid_y);
  ASSERT_GE(grid_x.size(), 2);
  ASSERT_GE(grid_y.size(), 2);
  const int gcell_width = grid_x[1] - grid_x[0];
  const int gcell_height = grid_y[1] - grid_y[0];
  auto wire_edges = [&](odb::dbNet* net) {
    return getWireEdges(router_.getRoutes().at(net), gcell_width, gcell_height);
  };

  odb::PtrMap<odb::dbNet, std::set<WireEdge>> original_edges;
  odb::PtrMap<odb::dbNet, std::vector<Segment>> original_segments;
  for (const auto& [net, route] : router_.getRoutes()) {
    original_edges[net] = wire_edges(net);
    original_segments[net] = getSegments(route);
  }

  IncrementalGRoute incremental(&router_, block_);
  odb::dbDatabase::beginEco(block_);
  // Stack cells on one spot, as rebuffering does before legalizing.
  const odb::Rect die = block_->getDieArea();
  int stacked = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    // Fillers and tap cells are FIRM and stay put.
    if (stacked < 10
        && inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
      inst->setLocation(die.xCenter(), die.yCenter());
      stacked++;
    }
  }
  const odb::PtrSet<odb::dbNet> dirty_nets = router_.getDirtyNets();
  int recovery_moved = 0;
  for (odb::dbNet* net : incremental.updateRoutes()) {
    if (!dirty_nets.contains(net)
        && wire_edges(net) != original_edges.at(net)) {
      recovery_moved++;
    }
  }
  ASSERT_GT(recovery_moved, 0)
      << "the recovery no longer moves nets the stacked cells do not own; "
         "retune the scenario";

  odb::dbDatabase::undoEco(block_);
  incremental.updateRoutes();

  std::vector<std::string> off_original_route;
  for (const auto& [net, segments] : original_segments) {
    if (!router_.getRoutes().contains(net)
        || getSegments(router_.getRoutes().at(net)) != segments) {
      off_original_route.push_back(net->getName());
    }
  }
  EXPECT_THAT(off_original_route, testing::IsEmpty());
}

}  // namespace
}  // namespace grt
