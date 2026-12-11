// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "db_sta/dbSta.hh"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "grt/Rudy.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/defin.h"
#include "tst/IntegratedFixture.h"

namespace grt {
namespace {

class GlobalRouterTest : public tst::IntegratedFixture
{
 protected:
  GlobalRouterTest()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/grt/test/")
  {
  }

  void SetUp() override
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    const std::string def = getFilePath("_main/openroad/grt/test/gcd.def");
    def_reader.readChip(search_libs, def.c_str(), chip);
    block_ = db_->getChip()->getBlock();
    sta_->postReadDef(block_);

    grt_.setMinRoutingLayer(2);
    grt_.setMaxRoutingLayer(10);
  }

  // Net with a placed top-level pin centered on each of a and b.
  odb::dbNet* makeTwoPinNet(const std::string& name,
                            const odb::Point& a,
                            const odb::Point& b)
  {
    odb::dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
    odb::dbNet* net = odb::dbNet::create(block_, name.c_str());
    for (const odb::Point& p : {a, b}) {
      const std::string pin_name
          = name + "_" + std::to_string(p.x()) + "_" + std::to_string(p.y());
      odb::dbBTerm* bterm = odb::dbBTerm::create(net, pin_name.c_str());
      EXPECT_NE(bterm, nullptr);
      odb::dbBPin* bpin = odb::dbBPin::create(bterm);
      odb::dbBox::create(
          bpin, metal3, p.x() - 100, p.y() - 100, p.x() + 100, p.y() + 100);
      bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    }
    return net;
  }
};

TEST_F(GlobalRouterTest, DesignIsPlacedChecksSignalNetPins)
{
  EXPECT_TRUE(grt_.designIsPlaced());

  // A signal-net BTerm with no dbBPin (placement status NONE) must report the
  // design as unplaced even before FastRoute initializes db_net_map_.
  odb::dbNet* signal_net = block_->findNet("req_val");
  ASSERT_NE(signal_net, nullptr);
  odb::dbBTerm* bterm = odb::dbBTerm::create(signal_net, "unplaced_port");
  ASSERT_NE(bterm, nullptr);
  EXPECT_FALSE(grt_.designIsPlaced());

  // A dbBPin with UNPLACED status is still unplaced.
  odb::dbBPin* bpin = odb::dbBPin::create(bterm);
  odb::dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
  ASSERT_NE(metal3, nullptr);
  odb::dbBox::create(bpin, metal3, 0, 0, 100, 100);
  bpin->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);
  EXPECT_FALSE(grt_.designIsPlaced());

  // Placing the pin restores designIsPlaced().
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  EXPECT_TRUE(grt_.designIsPlaced());

  // Unplaced BTerms on special supply nets are ignored.
  odb::dbNet* power_net = odb::dbNet::create(block_, "VDD_PORT_NET");
  power_net->setSpecial();
  power_net->setSigType(odb::dbSigType::POWER);
  odb::dbBTerm::create(power_net, "VDD_PORT");
  EXPECT_TRUE(grt_.designIsPlaced());

  // Unconnected BTerms (not attached to any net, skipped by IO placement) are
  // ignored.
  odb::dbNet* temp_net = odb::dbNet::create(block_, "DISCONNECTED_PORT_NET");
  odb::dbBTerm* disconnected_bterm
      = odb::dbBTerm::create(temp_net, "DISCONNECTED_PORT");
  disconnected_bterm->disconnect();
  ASSERT_EQ(disconnected_bterm->getNet(), nullptr);
  EXPECT_TRUE(grt_.designIsPlaced());
}

TEST_F(GlobalRouterTest, RudySkipsUnplacedPinsWhenPinPlacementCheckDisabled)
{
  // BTerm without any dbBPin geometries (previously triggered GRT-0042 because
  // initNets() called findNets() before updating check_pin_placement_).
  odb::dbNet* req_val = block_->findNet("req_val");
  ASSERT_NE(req_val, nullptr);
  odb::dbBTerm::create(req_val, "port_without_bpin");

  // BTerm with an UNPLACED dbBPin (previously triggered GRT-0011).
  odb::dbNet* resp_val = block_->findNet("resp_val");
  ASSERT_NE(resp_val, nullptr);
  odb::dbBTerm* unplaced_bterm
      = odb::dbBTerm::create(resp_val, "port_with_unplaced_bpin");
  odb::dbBPin* bpin = odb::dbBPin::create(unplaced_bterm);
  odb::dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
  ASSERT_NE(metal3, nullptr);
  odb::dbBox::create(bpin, metal3, 0, 0, 100, 100);
  bpin->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);

  grt::Rudy* rudy = nullptr;
  ASSERT_NO_THROW(rudy = grt_.getRudy());
  ASSERT_NE(rudy, nullptr);
  EXPECT_NO_THROW(rudy->calculateRudy());
  const auto [grid_x, grid_y] = rudy->getGridSize();
  EXPECT_GT(grid_x, 0);
  EXPECT_GT(grid_y, 0);

  // Full global routing still enforces pin placement checks.
  EXPECT_THROW(grt_.globalRoute(), std::runtime_error);
}

// RUDY demand a two-pin net should deposit in one tile: the net needs
// hpwl * wire_width of wire area, spread uniformly over its terminal bounding
// box, and the tile gets the share of that box it covers, relative to the
// tile's own area. The share is an area ratio for a box with area, and a
// length ratio for a box that is a line (terminals aligned on x or y).
float expectedDemand(const odb::Rect& net_box,
                     const odb::Rect& tile,
                     const int wire_width)
{
  if (!net_box.overlaps(tile)) {
    return 0;
  }
  const odb::Rect inside = net_box.intersect(tile);
  const float hpwl = net_box.dx() + net_box.dy();
  const float share = net_box.area() > 0
                          ? static_cast<float>(inside.area()) / net_box.area()
                          : (inside.dx() + inside.dy()) / hpwl;
  return hpwl * wire_width * share / tile.area() * 100;
}

TEST_F(GlobalRouterTest, RudyDepositsWireAreaPerTile)
{
  constexpr int kWireWidth = 100;
  grt::Rudy* rudy = grt_.getRudy();
  rudy->setWireWidth(kWireWidth);
  const auto [grid_x, grid_y] = rudy->getGridSize();
  ASSERT_GE(grid_x, 8);
  ASSERT_GE(grid_y, 8);

  // Tile centers, so a line net lies strictly inside the tiles it crosses.
  auto center = [&](int x, int y) {
    const odb::Rect tile = rudy->getTile(x, y).getRect();
    return odb::Point(tile.xCenter(), tile.yCenter());
  };

  // Interior tiles only: the last row and column absorb the die remainder, so
  // every tile the nets touch has the same area as tile (0, 0).
  const struct
  {
    const char* name;
    odb::Point a;
    odb::Point b;
  } cases[] = {
      {"horizontal_line", center(1, 2), center(6, 2)},
      {"vertical_line", center(3, 1), center(3, 6)},
      {"rectangle", center(1, 1), center(5, 4)},
  };
  const float tile_area = rudy->getTile(0, 0).getRect().area();
  for (const auto& [name, a, b] : cases) {
    SCOPED_TRACE(name);
    odb::dbNet* net = makeTwoPinNet(name, a, b);
    const odb::Rect net_box = net->getTermBBox();
    odb::PtrSet<odb::dbNet> selection{net};
    rudy->calculateRudy(&selection);

    float total = 0;
    int touched = 0;
    for (int x = 0; x < grid_x; x++) {
      for (int y = 0; y < grid_y; y++) {
        const odb::Rect tile = rudy->getTile(x, y).getRect();
        const float demand = rudy->getTile(x, y).getDemand();
        EXPECT_FLOAT_EQ(demand, expectedDemand(net_box, tile, kWireWidth))
            << "tile (" << x << ", " << y << ")";
        total += demand;
        touched += demand > 0;
      }
    }
    // The net spans several tiles, and its wire area adds up to the whole
    // hpwl * wire_width whether the box is a line or a rectangle.
    EXPECT_GT(touched, 1);
    const float hpwl = net_box.dx() + net_box.dy();
    EXPECT_NEAR(total, hpwl * kWireWidth / tile_area * 100, total * 1e-5);
  }
}

TEST_F(GlobalRouterTest, RudyLineNetIsTheLimitOfAThinRectangle)
{
  grt::Rudy* rudy = grt_.getRudy();

  // Total RUDY demand of a two-pin net from (20000, 50000) to
  // (180000, 50000 + dy).
  auto total_demand = [&](const std::string& name, int dy) {
    odb::PtrSet<odb::dbNet> selection{
        makeTwoPinNet(name, {20000, 50000}, {180000, 50000 + dy})};
    rudy->calculateRudy(&selection);
    const auto [grid_x, grid_y] = rudy->getGridSize();
    float demand = 0;
    for (int x = 0; x < grid_x; x++) {
      for (int y = 0; y < grid_y; y++) {
        demand += rudy->getTile(x, y).getDemand();
      }
    }
    return demand;
  };

  const float aligned = total_demand("aligned", 0);
  const float almost_aligned = total_demand("almost_aligned", 1);
  EXPECT_GT(aligned, 0);
  // A 1 DBU tall box over a 160000 DBU run is the line up to 1/160000.
  EXPECT_NEAR(aligned, almost_aligned, almost_aligned * 1e-4);
}

TEST_F(GlobalRouterTest, RudyLineNetOnTileBoundaryGoesToOneTile)
{
  grt::Rudy* rudy = grt_.getRudy();
  const auto [grid_x, grid_y] = rudy->getGridSize();
  ASSERT_GE(grid_x, 8);
  ASSERT_GE(grid_y, 8);

  // Per-tile demand of a single two-pin net.
  auto demand_map = [&](const std::string& name, odb::Point a, odb::Point b) {
    odb::PtrSet<odb::dbNet> selection{makeTwoPinNet(name, a, b)};
    rudy->calculateRudy(&selection);
    const auto [cnt_x, cnt_y] = rudy->getGridSize();
    std::vector<float> demand;
    for (int x = 0; x < cnt_x; x++) {
      for (int y = 0; y < cnt_y; y++) {
        demand.push_back(rudy->getTile(x, y).getDemand());
      }
    }
    return demand;
  };

  // As in Grid::getPositionOnGrid, a tile boundary belongs to the tile above
  // or to the right. So a line on a boundary must deposit exactly what it does
  // 1 DBU into that tile.
  const odb::Rect lo = rudy->getTile(1, 1).getRect();
  const odb::Rect hi = rudy->getTile(6, 6).getRect();
  const struct
  {
    const char* name;
    odb::Point a;
    odb::Point b;
    int dx;  // Shift into the tile that owns the boundary.
    int dy;
  } cases[] = {
      {"row_boundary",
       {lo.xCenter(), lo.yMax()},
       {hi.xCenter(), lo.yMax()},
       0,
       1},
      {"column_boundary",
       {lo.xMax(), lo.yCenter()},
       {lo.xMax(), hi.yCenter()},
       1,
       0},
  };
  for (const auto& [name, a, b, dx, dy] : cases) {
    SCOPED_TRACE(name);
    const std::vector<float> on_boundary = demand_map(name, a, b);
    const std::vector<float> inside = demand_map(std::string(name) + "_inside",
                                                 {a.x() + dx, a.y() + dy},
                                                 {b.x() + dx, b.y() + dy});
    EXPECT_EQ(on_boundary, inside);
  }
}

TEST_F(GlobalRouterTest, RudyGridCoversADieNotAtTheOrigin)
{
  // Grow the die down/left so the design stays inside it.
  const odb::Rect gcd_die = block_->getDieArea();
  const odb::Rect die(-20000, -20000, gcd_die.xMax(), gcd_die.yMax());
  block_->setDieArea(die);

  grt::Rudy* rudy = grt_.getRudy();
  const auto [grid_x, grid_y] = rudy->getGridSize();
  ASSERT_GT(grid_x, 0);
  ASSERT_GT(grid_y, 0);

  // The tiles cover the die exactly: the last column/row ends on its edge.
  EXPECT_EQ(rudy->getTile(0, 0).getRect().ll(), die.ll());
  EXPECT_EQ(rudy->getTile(grid_x - 1, grid_y - 1).getRect().ur(), die.ur());
}

TEST_F(GlobalRouterTest, RudyNetsOnTheDieRemainderAndEdgeKeepTheirWire)
{
  constexpr int kWireWidth = 100;
  grt::Rudy* rudy = grt_.getRudy();
  rudy->setWireWidth(kWireWidth);
  const auto [grid_x, grid_y] = rudy->getGridSize();
  ASSERT_GE(grid_x, 8);
  ASSERT_GE(grid_y, 8);

  // The die does not divide into whole tiles: the last column/row also covers
  // the remainder strip [strip_x, die.xMax()) / [strip_y, die.yMax()).
  const odb::Rect die = block_->getDieArea();
  const int strip_x = die.xMin() + grid_x * rudy->getTileSize();
  const int strip_y = die.yMin() + grid_y * rudy->getTileSize();
  ASSERT_GT(die.xMax() - strip_x, kWireWidth);
  ASSERT_GT(die.yMax() - strip_y, kWireWidth);
  const int mid_x = (strip_x + die.xMax()) / 2;
  const int mid_y = (strip_y + die.yMax()) / 2;
  const odb::Rect tile = rudy->getTile(1, 1).getRect();
  const int lo_x = tile.xCenter();
  const int lo_y = tile.yCenter();

  const struct
  {
    const char* name;
    odb::Point a;
    odb::Point b;
  } cases[] = {
      // The net box starts in the remainder strip, past the last whole tile.
      {"line_in_right_strip", {mid_x, lo_y}, {mid_x, mid_y}},
      {"line_in_top_strip", {lo_x, mid_y}, {mid_x, mid_y}},
      {"rect_in_right_strip", {strip_x + 10, lo_y}, {mid_x, mid_y}},
      // The line, grown wire_width up/right, sticks out of the die.
      {"line_on_right_edge", {die.xMax(), lo_y}, {die.xMax(), mid_y}},
      {"line_on_top_edge", {lo_x, die.yMax()}, {mid_x, die.yMax()}},
      {"line_near_right_edge",
       {die.xMax() - kWireWidth / 2, lo_y},
       {die.xMax() - kWireWidth / 2, mid_y}},
  };
  for (const auto& [name, a, b] : cases) {
    SCOPED_TRACE(name);
    odb::dbNet* net = makeTwoPinNet(name, a, b);
    const odb::Rect net_box = net->getTermBBox();
    odb::PtrSet<odb::dbNet> selection{net};
    rudy->calculateRudy(&selection);

    // Demand is relative to each tile's own area, and the last column/row is
    // wider, so add up wire area rather than demand.
    float wire_area = 0;
    for (int x = 0; x < grid_x; x++) {
      for (int y = 0; y < grid_y; y++) {
        const grt::Rudy::Tile& t = rudy->getTile(x, y);
        wire_area += t.getDemand() / 100 * t.getRect().area();
      }
    }
    const float hpwl = net_box.dx() + net_box.dy();
    EXPECT_NEAR(wire_area, hpwl * kWireWidth, hpwl * kWireWidth * 1e-4);
  }
}

// An incremental route that reroutes a net after one of its cells moved, on
// net48 of gcd, a two-pin net across the die.
class IncrementalLayerRuleTest : public GlobalRouterTest
{
 protected:
  void SetUp() override
  {
    GlobalRouterTest::SetUp();
    net_ = block_->findNet("net48");
    ASSERT_NE(net_, nullptr);
  }

  // Wire length of the net's global route per routing level.
  std::map<int, int> routeLengths()
  {
    std::map<int, int> lengths;
    for (const GSegment& segment : grt_.getRoutes().at(net_)) {
      if (!segment.isVia()) {
        lengths[segment.init_layer] += segment.length();
      }
    }
    return lengths;
  }

  // Gives the net a detailed wire along its global route, each segment raised
  // by `raise` levels, or all of it on `level` when that is set.
  void makeWire(const int raise, const int level = 0)
  {
    odb::dbTech* tech = db_->getTech();
    odb::dbWireEncoder encoder;
    encoder.begin(odb::dbWire::create(net_));
    for (const GSegment& segment : grt_.getRoutes().at(net_)) {
      if (segment.isVia()) {
        continue;
      }
      const int wire_level = level > 0 ? level : segment.init_layer + raise;
      encoder.newPath(tech->findRoutingLayer(wire_level),
                      odb::dbWireType::ROUTED);
      encoder.addPoint(segment.init_x, segment.init_y);
      encoder.addPoint(segment.final_x, segment.final_y);
    }
    encoder.end();
    net_->setWireType(odb::dbWireType::ROUTED);
  }

  // Moves a cell of the net two gcells inside an incremental route under
  // the rule.
  void moveCell(const IncrementalLayerRule rule)
  {
    grt_.setIncrementalLayerRule(rule);
    grt_.startIncremental();
    odb::dbInst* inst = (*net_->getITerms().begin())->getInst();
    const odb::Point location = inst->getLocation();
    inst->setLocation(location.x() + 2 * grt_.getGridTileSize(), location.y());
    grt_.endIncremental();
  }

  odb::dbNet* net_ = nullptr;
};

// Wire on metal6 (vertical) and metal7 (horizontal), four levels above the
// global route of a design with free low layers.
TEST_F(IncrementalLayerRuleTest, StockDropsAReroutedNetBelowItsWire)
{
  grt_.globalRoute(true);
  makeWire(4);

  moveCell(IncrementalLayerRule::kStock);

  EXPECT_LT(routeLengths().begin()->first, 6);
}

TEST_F(IncrementalLayerRuleTest, KeepHoldsAReroutedNetToTheLayersOfItsWire)
{
  grt_.globalRoute(true);
  ASSERT_EQ(routeLengths().begin()->first, 2);
  ASSERT_EQ(routeLengths().rbegin()->first, 3);
  makeWire(4);

  moveCell(IncrementalLayerRule::kKeep);

  const std::map<int, int> lengths = routeLengths();
  EXPECT_EQ(lengths.begin()->first, 6);
  EXPECT_EQ(lengths.rbegin()->first, 7);
  EXPECT_GE(grt_.getLayerBandCounts().kept, 1);
  EXPECT_EQ(grt_.getLayerBandCounts().outside, 0);
}

// A non-leaf clock net routes on its clock layers, metal6 and up; with those
// opened to metal2, a reroute keeps or leaves the layers of that route.
TEST_F(IncrementalLayerRuleTest, KeepHoldsAReroutedNetToTheLayersOfItsRoute)
{
  net_->setSigType(odb::dbSigType::CLOCK);
  grt_.setMinLayerForClock(6);
  grt_.globalRoute(true);
  ASSERT_GE(routeLengths().begin()->first, 6);
  grt_.setMinLayerForClock(2);

  moveCell(IncrementalLayerRule::kKeep);

  EXPECT_GE(routeLengths().begin()->first, 6);
  EXPECT_EQ(grt_.getLayerBandCounts().outside, 0);
}

TEST_F(IncrementalLayerRuleTest, StockDropsAReroutedNetBelowItsRoute)
{
  net_->setSigType(odb::dbSigType::CLOCK);
  grt_.setMinLayerForClock(6);
  grt_.globalRoute(true);
  ASSERT_GE(routeLengths().begin()->first, 6);
  grt_.setMinLayerForClock(2);

  moveCell(IncrementalLayerRule::kStock);

  EXPECT_LT(routeLengths().begin()->first, 6);
}

// A wire on metal6 alone gives a single-level band, which also takes the
// horizontal levels on both sides, so the reroute needs no layer outside it.
TEST_F(IncrementalLayerRuleTest, KeepAddsTheLevelsAroundASingleLevel)
{
  grt_.globalRoute(true);
  makeWire(0, 6);

  moveCell(IncrementalLayerRule::kKeep);

  const std::map<int, int> lengths = routeLengths();
  EXPECT_GE(lengths.begin()->first, 5);
  EXPECT_LE(lengths.rbegin()->first, 7);
  EXPECT_TRUE(lengths.contains(6));
  EXPECT_EQ(grt_.getLayerBandCounts().outside, 0);
}

}  // namespace
}  // namespace grt
