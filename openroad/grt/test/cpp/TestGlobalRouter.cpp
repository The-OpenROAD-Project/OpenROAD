// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "grt/PinGridLocation.h"
#include "grt/Rudy.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/SdcClass.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"
#include "utl/Logger.h"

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

  odb::dbNet* setupClockAndTopPorts(const int clk_layer,
                                    const int sig_layer,
                                    const bool buffer_clk = true,
                                    const float clk_period = 2.0e-9f)
  {
    odb::dbTech* tech = db_->getTech();
    sta::Scene* scene = sta_->scenes().front();
    for (int l = 1; l <= 10; ++l) {
      odb::dbTechLayer* layer = tech->findRoutingLayer(l);
      EXPECT_NE(layer, nullptr);
      ep_.setLayerRC(layer, scene, 1.0e5, 1.0e-10);
      if (odb::dbTechLayer* cut = layer->getUpperLayer()) {
        ep_.setLayerRC(cut, scene, 5.0, 0.0);
      }
    }
    ep_.setHWireSignalRC(nullptr, scene, 1.0e5, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, scene, 1.0e5, 1.0e-10);
    ep_.setHWireClkRC(nullptr, scene, 1.0e5, 1.0e-10);
    ep_.setVWireClkRC(nullptr, scene, 1.0e5, 1.0e-10);

    const std::vector<std::pair<const char*, int>> ports = {
        {"clk", clk_layer},
        {"req_val", sig_layer},
    };
    for (const auto& [name, level] : ports) {
      odb::dbBTerm* bterm = block_->findBTerm(name);
      odb::dbTechLayer* layer = tech->findRoutingLayer(level);
      odb::dbBPin* old_bpin = *bterm->getBPins().begin();
      const odb::Rect box = (*old_bpin->getBoxes().begin())->getBox();
      const odb::dbPlacementStatus status = old_bpin->getPlacementStatus();
      odb::dbBPin::destroy(old_bpin);
      odb::dbBPin* new_bpin = odb::dbBPin::create(bterm);
      odb::dbBox::create(
          new_bpin, layer, box.xMin(), box.yMin(), box.xMax(), box.yMax());
      new_bpin->setPlacementStatus(status);
    }

    odb::dbBTerm* clk_bterm = block_->findBTerm("clk");
    odb::dbNet* clk_leaf = block_->findNet("clk");
    odb::dbNet* clk_root = clk_leaf;
    if (buffer_clk) {
      // Buffer clk so clk_root is a non-leaf CLOCK net subject to the clock
      // ceiling (clk connects straight to DFF_X1/CK in gcd.def).
      clk_root = odb::dbNet::create(block_, "clk_root");
      clk_bterm->disconnect();
      clk_bterm->connect(clk_root);
      odb::dbInst* buf
          = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "clk_buf");
      const odb::Rect die = block_->getDieArea();
      buf->setLocation(die.xMin() + 20000, die.yMin() + 20000);
      buf->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      buf->findITerm("A")->connect(clk_root);
      buf->findITerm("Z")->connect(clk_leaf);
      sta_->postReadDef(block_);
    }

    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->dbToSta(clk_bterm));
    sta::FloatSeq waveform;
    waveform.push_back(0.0);
    waveform.push_back(clk_period * 0.5f);
    sta_->makeClock("core_clock",
                    clk_pins,
                    false,
                    clk_period,
                    waveform,
                    "",
                    sta_->cmdMode());
    clk_root->setSigType(odb::dbSigType::CLOCK);
    clk_leaf->setSigType(odb::dbSigType::CLOCK);
    return clk_root;
  }

  void expectNoDuplicateVias(odb::dbNet* net)
  {
    const NetRouteMap& routes = grt_.getRoutes();
    ASSERT_TRUE(routes.contains(net));
    std::map<std::tuple<int, int, int, int>, int> via_counts;
    for (const GSegment& seg : routes.at(net)) {
      if (seg.isVia() && seg.init_layer != seg.final_layer) {
        const auto [lo, hi] = std::minmax(seg.init_layer, seg.final_layer);
        const std::tuple<int, int, int, int> key{
            seg.init_x, seg.init_y, lo, hi};
        EXPECT_EQ(++via_counts[key], 1)
            << "duplicate via " << lo << "->" << hi << " at (" << seg.init_x
            << ", " << seg.init_y << ")";
      }
    }
  }

  void expectSingleViaStack(odb::dbNet* net,
                            odb::dbBTerm* bterm,
                            const int low_layer,
                            const int high_layer)
  {
    const NetRouteMap& routes = grt_.getRoutes();
    ASSERT_TRUE(routes.contains(net));
    std::map<std::tuple<int, int, int, int>, int> via_counts;
    for (const GSegment& seg : routes.at(net)) {
      if (seg.isVia() && seg.init_layer != seg.final_layer) {
        const auto [lo, hi] = std::minmax(seg.init_layer, seg.final_layer);
        via_counts[{seg.init_x, seg.init_y, lo, hi}]++;
      }
    }
    odb::Point target_grid;
    bool found = false;
    for (const PinGridLocation& loc : grt_.getPinGridPositions(net)) {
      if (loc.bterm == bterm) {
        target_grid = loc.grid_pt;
        found = true;
        break;
      }
    }
    ASSERT_TRUE(found);
    for (int l = low_layer; l < high_layer; ++l) {
      const std::tuple<int, int, int, int> key{
          target_grid.x(), target_grid.y(), l, l + 1};
      EXPECT_EQ(via_counts[key], 1)
          << "missing/duplicate via " << l << "->" << (l + 1);
    }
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
      {.name = "horizontal_line", .a = center(1, 2), .b = center(6, 2)},
      {.name = "vertical_line", .a = center(3, 1), .b = center(3, 6)},
      {.name = "rectangle", .a = center(1, 1), .b = center(5, 4)},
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
        makeTwoPinNet(name, {20000, 50000}, {180000, 50000 + dy}),
    };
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
      {
          .name = "row_boundary",
          .a = {lo.xCenter(), lo.yMax()},
          .b = {hi.xCenter(), lo.yMax()},
          .dx = 0,
          .dy = 1,
      },
      {
          .name = "column_boundary",
          .a = {lo.xMax(), lo.yCenter()},
          .b = {lo.xMax(), hi.yCenter()},
          .dx = 1,
          .dy = 0,
      },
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
      {
          .name = "line_in_right_strip",
          .a = {mid_x, lo_y},
          .b = {mid_x, mid_y},
      },
      {
          .name = "line_in_top_strip",
          .a = {lo_x, mid_y},
          .b = {mid_x, mid_y},
      },
      {
          .name = "rect_in_right_strip",
          .a = {strip_x + 10, lo_y},
          .b = {mid_x, mid_y},
      },
      // The line, grown wire_width up/right, sticks out of the die.
      {
          .name = "line_on_right_edge",
          .a = {die.xMax(), lo_y},
          .b = {die.xMax(), mid_y},
      },
      {
          .name = "line_on_top_edge",
          .a = {lo_x, die.yMax()},
          .b = {mid_x, die.yMax()},
      },
      {
          .name = "line_near_right_edge",
          .a = {die.xMax() - kWireWidth / 2, lo_y},
          .b = {die.xMax() - kWireWidth / 2, mid_y},
      },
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

TEST_F(GlobalRouterTest, RudyParallelMatchesExactDepositModel)
{
  grt::Rudy* rudy = grt_.getRudy();
  const auto [nx, ny] = rudy->getGridSize();
  const auto num_tiles
      = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
  const odb::Rect die = block_->getDieArea();
  rudy->setWireWidth(100);
  odb::PtrSet<odb::dbNet> sub{
      makeTwoPinNet("par_hline", {20000, 50000}, {180000, 50000}),
      makeTwoPinNet("par_edge", {die.xMax(), 20000}, {die.xMax(), 80000}),
  };
  bool has_partial_ends = false;
  std::vector<std::pair<odb::dbNet*, float>> ref_net;
  auto verify = [&](std::optional<odb::PtrSet<odb::dbNet>*> sel, auto&& nets) {
    std::vector<float> ref(num_tiles, 0.0f);
    for (odb::dbNet* net : nets) {
      auto nr = net->getSigType().isSupply() ? odb::Rect() : net->getTermBBox();
      const float hpwl = nr.dx() + nr.dy();
      if (nr.isInverted() || hpwl == 0) {
        continue;
      }
      nr.set_xhi(std::max(nr.xMax(), nr.xMin() + 100));
      nr.set_yhi(std::max(nr.yMax(), nr.yMin() + 100));
      nr.moveDelta(std::min(0, die.xMax() - nr.xMax()),
                   std::min(0, die.yMax() - nr.yMax()));
      const float nc = (hpwl * 100) / nr.area();
      float sum = 0;
      for (int x = 0; x < nx; ++x) {
        unsigned mask = 0;
        for (int y = 0; y < ny; ++y) {
          if (const auto tb = rudy->getTile(x, y).getRect(); nr.overlaps(tb)) {
            const auto ia = nr.intersect(tb).area();
            const float d = nc * (static_cast<float>(ia) / tb.area()) * 100;
            ref[x * ny + y] += d;
            sum += d;
            if (nr.xMin() <= tb.xMin() && nr.xMax() >= tb.xMax()) {
              if (ia == tb.area()) {
                mask |= 1U;
              } else {
                mask |= (mask & 1U) != 0U ? 4U : 2U;
              }
            }
          }
        }
        has_partial_ends = has_partial_ends || (mask == 7U);
      }
      if (!sel && sum > 0) {
        ref_net.emplace_back(net, sum);
      }
    }
    for (int threads : {1, 8}) {
      grt_.setNumThreads(threads);
      rudy->calculateRudy(sel);
      for (int i = 0; i < nx * ny; ++i) {
        EXPECT_EQ(rudy->getTile(i / ny, i % ny).getDemand(), ref[i]);
      }
    }
  };
  verify(std::nullopt, block_->getNets());
  EXPECT_TRUE(has_partial_ends);
  std::vector<std::pair<odb::dbNet*, float>> net_demand;
  for (odb::dbNet* net : block_->getNets()) {
    if (net->getSigType().isSupply()) {
      continue;
    }
    float sum = 0;
    for (int x = 0; x < nx; ++x) {
      for (int y = 0; y < ny; ++y) {
        sum += rudy->getNetDemandInTile(net->getTermBBox(), x, y);
      }
    }
    if (sum > 0) {
      net_demand.emplace_back(net, sum);
    }
  }
  EXPECT_EQ(net_demand, ref_net);
  verify(&sub, sub);
}

TEST_F(GlobalRouterTest, CugrImplicitMazeRouteAndCommitDeltaPreserveDemand)
{
  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(4);
  grt_.addLayerAdjustment(2, 0.85f);
  grt_.addLayerAdjustment(3, 0.85f);
  grt_.addLayerAdjustment(4, 0.85f);
  logger_.setDebugLevel(utl::GRT, "verify_demand", 1);

  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  const auto initial_routes = grt_.getRoutes();
  ASSERT_FALSE(initial_routes.empty());

  grt_.startIncremental();
  int moved_insts = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
      int x = 0;
      int y = 0;
      inst->getLocation(x, y);
      inst->setLocation(x + 8000, y + 6000);
      if (++moved_insts == 12) {
        break;
      }
    }
  }
  ASSERT_GT(moved_insts, 0);
  logger_.redirectStringBegin();
  EXPECT_NO_THROW(grt_.endIncremental(/*save_guides=*/true));
  const std::string demand_log = logger_.redirectStringEnd();
  constexpr const char* kExpectedDemandLine
      = "[DEBUG GRT-verify_demand] demand round-trip [incremental]: "
        "max_diff=0 mismatched_edges=0 max_residual_base=0 leaked_edges=0";
  int verified_lines = 0;
  std::istringstream stream(demand_log);
  std::string line;
  while (std::getline(stream, line)) {
    if (line.find("[DEBUG GRT-verify_demand]") != std::string::npos) {
      EXPECT_EQ(line, kExpectedDemandLine);
      ++verified_lines;
    }
  }
  EXPECT_GT(verified_lines, 0) << demand_log;
  EXPECT_FALSE(grt_.getRoutes().empty());
}

TEST_F(GlobalRouterTest, CugrReliefIndexMatchesBruteForce)
{
  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(4);
  grt_.addLayerAdjustment(2, 0.85f);
  grt_.addLayerAdjustment(3, 0.85f);
  grt_.addLayerAdjustment(4, 0.85f);
  logger_.setDebugLevel(utl::GRT, "verify_relief_index", 1);

  auto finish_and_count_checks = [&](const char* pass_name) {
    logger_.redirectStringBegin();
    EXPECT_NO_THROW(grt_.endIncremental(/*save_guides=*/true)) << pass_name;
    const std::string log = logger_.redirectStringEnd();
    int checks = 0;
    std::istringstream stream(log);
    std::string line;
    while (std::getline(stream, line)) {
      if (line.find("[DEBUG GRT-verify_relief_index] verified ")
          != std::string::npos) {
        ++checks;
      }
    }
    return checks;
  };

  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  grt_.startIncremental();

  // Move cells to force incremental overflow relief on existing routed nets.
  int moved_insts = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
      int x = 0;
      int y = 0;
      inst->getLocation(x, y);
      inst->setLocation(x + 8000, y + 6000);
      if (++moved_insts == 12) {
        break;
      }
    }
  }
  ASSERT_GT(moved_insts, 0);
  EXPECT_GT(finish_and_count_checks("initial relief"), 0);

  // Add nets across the congested core so dirty refresh inserts them into tiles
  // before a later pass queries them as non-candidate relief neighbors.
  grt_.startIncremental();
  const odb::Rect die = block_->getDieArea();
  std::vector<odb::dbNet*> extra_nets;
  for (int i = 0; i < 6; ++i) {
    const int offset = (i - 2) * 4000;
    odb::dbNet* net = makeTwoPinNet(
        "cugr_relief_extra_" + std::to_string(i),
        {die.xMin() + die.dx() / 4, die.yMin() + die.dy() / 2 + offset},
        {die.xMin() + 3 * die.dx() / 4, die.yMin() + die.dy() / 2 + offset});
    ASSERT_NE(net, nullptr);
    extra_nets.push_back(net);
  }
  EXPECT_GT(finish_and_count_checks("add extra nets"), 0);

  // Move other cells while leaving extra_nets untouched so they must be found
  // via incremental dirty refresh, not the initial index build.
  grt_.startIncremental();
  moved_insts = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
      int x = 0;
      int y = 0;
      inst->getLocation(x, y);
      inst->setLocation(x - 4000, y - 3000);
      if (++moved_insts == 20) {
        break;
      }
    }
  }
  EXPECT_GT(finish_and_count_checks("dirty refresh"), 0);

  // Destroy the newly indexed nets and move cells again to exercise stale
  // entries left in tile buckets for deleted nets.
  grt_.startIncremental();
  for (odb::dbNet* net : extra_nets) {
    odb::dbNet::destroy(net);
  }
  moved_insts = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
      int x = 0;
      int y = 0;
      inst->getLocation(x, y);
      inst->setLocation(x + 6000, y - 4000);
      if (++moved_insts == 20) {
        break;
      }
    }
  }
  EXPECT_GT(finish_and_count_checks("deleted nets"), 0);
  EXPECT_FALSE(grt_.getRoutes().empty());
}

TEST_F(GlobalRouterTest, GlobalRouteVerboseLogsCpuTime)
{
  grt_.setVerbose(false);
  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/false));
  const std::string quiet_log = logger_.redirectStringEnd();
  EXPECT_EQ(quiet_log.find("GRT-0303"), std::string::npos);

  grt_.setVerbose(true);
  const std::clock_t before = std::clock();
  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/false));
  const std::string verbose_log = logger_.redirectStringEnd();
  const std::clock_t after = std::clock();

  const std::regex pattern(
      R"(\[INFO GRT-0303\] Global routing runtime = \d{2,}:\d{2}:\d{2}, )"
      R"(cpu time = (\d{2,}):(\d{2}):(\d{2}))");
  std::smatch match;
  ASSERT_TRUE(std::regex_search(verbose_log, match, pattern)) << verbose_log;
  const int64_t logged_cpu = (std::stoll(match[1]) * 3600)
                             + (std::stoll(match[2]) * 60)
                             + std::stoll(match[3]);
  EXPECT_GE(logged_cpu, 0);
  if (before != static_cast<std::clock_t>(-1)
      && after != static_cast<std::clock_t>(-1) && after >= before) {
    const int64_t max_cpu
        = static_cast<int64_t>((after - before) / CLOCKS_PER_SEC) + 1;
    EXPECT_LE(logged_cpu, max_cpu);
  }
}

TEST_F(GlobalRouterTest, CugrIncrementalRefreshesCriticalityOncePerRound)
{
  odb::dbBTerm* clk_bterm = block_->findBTerm("clk");
  ASSERT_NE(clk_bterm, nullptr);
  auto set_clock_period = [&](const double period_user) {
    sta::PinSet pins(db_network_);
    pins.insert(db_network_->dbToSta(clk_bterm));
    const double period = sta_->units()->timeUnit()->userToSta(period_user);
    sta::FloatSeq waveform;
    waveform.push_back(0.0);
    waveform.push_back(period / 2.0);
    sta_->makeClock(
        "core_clock", pins, false, period, waveform, "", sta_->cmdMode());
  };
  set_clock_period(0.45);

  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(4);
  grt_.addLayerAdjustment(2, 0.85f);
  grt_.addLayerAdjustment(3, 0.85f);
  grt_.addLayerAdjustment(4, 0.85f);
  logger_.setDebugLevel(utl::GRT, "cugr_crit", 1);
  logger_.setDebugLevel(utl::GRT, "verify_view", 1);
  logger_.setDebugLevel(utl::GRT, "verify_demand", 1);

  struct PassCounts
  {
    int full_crit = 0;
    int incr_crit = 0;
    int view_checks = 0;
    double last_worst_slack = 0.0;
  };
  auto capture_pass = [&](const auto& fn, const char* label) {
    logger_.redirectStringBegin();
    EXPECT_NO_THROW(fn()) << label;
    const std::string log = logger_.redirectStringEnd();
    PassCounts counts;
    std::istringstream stream(log);
    std::string line;
    while (std::getline(stream, line)) {
      if (line.find("[DEBUG GRT-cugr_crit]") != std::string::npos) {
        if (line.find("incremental=true") != std::string::npos) {
          ++counts.incr_crit;
        } else if (line.find("incremental=false") != std::string::npos) {
          ++counts.full_crit;
        }
        const size_t pos = line.find("worst_slack=");
        if (pos != std::string::npos) {
          counts.last_worst_slack = std::stod(line.substr(pos + 12));
        }
      } else if (line.find("[DEBUG GRT-verify_view]") != std::string::npos) {
        EXPECT_NE(line.find("0 view cells differ from a full extraction "
                            "(max drift 0)."),
                  std::string::npos)
            << line;
        ++counts.view_checks;
      } else if (line.find("[DEBUG GRT-verify_demand]") != std::string::npos) {
        EXPECT_NE(line.find("max_diff=0 mismatched_edges=0 "
                            "max_residual_base=0 leaked_edges=0"),
                  std::string::npos)
            << line;
      }
    }
    return counts;
  };

  const PassCounts full = capture_pass(
      [&] { grt_.globalRoute(/*save_guides=*/true); }, "full route");
  EXPECT_GE(full.full_crit, 2);
  EXPECT_EQ(full.incr_crit, 0);
  EXPECT_GT(full.view_checks, 0);

  auto move_placed_insts = [&](const int dx, const int dy) {
    int moved = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
        int x = 0;
        int y = 0;
        inst->getLocation(x, y);
        inst->setLocation(x + dx, y + dy);
        if (++moved == 12) {
          break;
        }
      }
    }
    return moved;
  };

  grt_.startIncremental();
  ASSERT_GT(move_placed_insts(8000, 6000), 0);
  const PassCounts round1 = capture_pass(
      [&] { grt_.endIncremental(/*save_guides=*/true); }, "incr round 1");
  EXPECT_EQ(round1.full_crit, 0);
  EXPECT_EQ(round1.incr_crit, 1);
  EXPECT_GT(round1.view_checks, 0);

  // Tightening the clock between rounds must still refresh slacks on entry.
  set_clock_period(0.2);
  grt_.startIncremental();
  ASSERT_GT(move_placed_insts(-4000, -3000), 0);
  const PassCounts round2 = capture_pass(
      [&] { grt_.endIncremental(/*save_guides=*/true); }, "incr round 2");
  EXPECT_EQ(round2.full_crit, 0);
  EXPECT_EQ(round2.incr_crit, 1);
  EXPECT_GT(round2.view_checks, 0);
  EXPECT_LT(round2.last_worst_slack, round1.last_worst_slack);
}

class RegionAdjustmentCase : public tst::IntegratedFixture
{
 public:
  using tst::IntegratedFixture::grt_;

  RegionAdjustmentCase()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/grt/test/")
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    const std::string def
        = getFilePath("_main/openroad/grt/test/region_adjustment.def");
    def_reader.readChip(search_libs, def.c_str(), chip);
    block_ = db_->getChip()->getBlock();
    for (auto it = block_->getNets().begin(); it != block_->getNets().end();) {
      it = odb::dbNet::destroy(it);
    }
    for (auto it = block_->getInsts().begin();
         it != block_->getInsts().end();) {
      it = odb::dbInst::destroy(it);
    }
    odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
    odb::dbNet* net = odb::dbNet::create(block_, "n0");
    for (int i = 0; i < 2; ++i) {
      const std::string name = "p" + std::to_string(i);
      odb::dbBTerm* bterm = odb::dbBTerm::create(net, name.c_str());
      odb::dbBPin* bpin = odb::dbBPin::create(bterm);
      odb::dbBox::create(bpin, metal2, 400 + i * 400, 400, 600 + i * 400, 600);
      bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    }
    sta_->postReadDef(block_);
    grt_.setMinRoutingLayer(2);
    grt_.setMaxRoutingLayer(10);
  }

  std::string route(bool verbose = false)
  {
    grt_.setVerbose(verbose);
    logger_.redirectStringBegin();
    grt_.globalRoute(/*save_guides=*/false);
    return logger_.redirectStringEnd();
  }

  odb::dbBlock* block() const { return block_; }

  odb::dbTechLayer* layer(const char* name) const
  {
    return db_->getTech()->findLayer(name);
  }

  int totalCap(const char* name, int x, int y) const
  {
    return static_cast<int>(
        block_->getGCellGrid()->getCapacity(layer(name), x, y));
  }

  int freeCap(const char* name, int x, int y) const
  {
    odb::dbGCellGrid* gcell = block_->getGCellGrid();
    odb::dbTechLayer* tech_layer = layer(name);
    return static_cast<int>(gcell->getCapacity(tech_layer, x, y))
           - static_cast<int>(gcell->getUsage(tech_layer, x, y));
  }

 private:
  void TestBody() override {}
};

TEST(RegionAdjustmentTest, BlockedEdgeDoesNotWrap)
{
  auto blocked = std::make_unique<RegionAdjustmentCase>();
  odb::dbObstruction::create(
      blocked->block(), blocked->layer("metal2"), 16000, 16000, 44000, 44000);
  blocked->route();

  auto adjusted = std::make_unique<RegionAdjustmentCase>();
  odb::dbObstruction::create(
      adjusted->block(), adjusted->layer("metal2"), 16000, 16000, 44000, 44000);
  adjusted->grt_.addRegionAdjustment(16000, 16000, 44000, 44000, 2, 0.5f);
  const std::string log = adjusted->route(/*verbose=*/true);

  EXPECT_EQ(log.find("GRT-0114"), std::string::npos) << log;
  int x_grids = 0;
  int y_grids = 0;
  adjusted->grt_.getGridSize(x_grids, y_grids);
  bool saw_zero = false;
  for (int x = 0; x < x_grids; ++x) {
    for (int y = 0; y < y_grids - 1; ++y) {
      const int base_free = blocked->freeCap("metal2", x, y);
      const int adj_free = adjusted->freeCap("metal2", x, y);
      EXPECT_LE(adjusted->totalCap("metal2", x, y),
                blocked->totalCap("metal2", x, y));
      EXPECT_GE(adj_free, 0);
      EXPECT_LE(adj_free, base_free);
      if (base_free == 0 && x >= 3 && x <= 6 && y >= 3 && y <= 6) {
        EXPECT_EQ(adj_free, 0);
        saw_zero = true;
      }
    }
  }
  EXPECT_TRUE(saw_zero);
}

TEST(RegionAdjustmentTest, StripScalesMonotonicallyAndClamps)
{
  auto base = std::make_unique<RegionAdjustmentCase>();
  base->route();
  const int ts = base->grt_.getGridTileSize();
  const int base_cap = base->freeCap("metal2", 3, 4);
  base.reset();
  ASSERT_GT(base_cap, 11);

  auto strip_cap = [](float r) {
    auto c = std::make_unique<RegionAdjustmentCase>();
    c->grt_.addRegionAdjustment(18000, 16000, 22000, 44000, 2, r);
    c->route();
    return c->freeCap("metal2", 3, 4);
  };
  EXPECT_EQ(strip_cap(-0.5f), base_cap);
  EXPECT_EQ(strip_cap(0.0f), base_cap);
  EXPECT_EQ(strip_cap(0.1f), base_cap - 2);
  EXPECT_EQ(strip_cap(0.9f), base_cap - 10);
  EXPECT_EQ(strip_cap(1.0f), base_cap - 11);
  EXPECT_EQ(strip_cap(1.5f), base_cap - 11);

  auto interior_cap = [ts](float r) {
    auto c = std::make_unique<RegionAdjustmentCase>();
    c->grt_.addRegionAdjustment(2 * ts, 2 * ts, 5 * ts, 5 * ts, 2, r);
    c->route();
    return c->freeCap("metal2", 3, 3);
  };
  EXPECT_EQ(interior_cap(0.99f), 1);
  EXPECT_EQ(interior_cap(1.0f), 0);
  EXPECT_EQ(interior_cap(1.5f), 0);
}

TEST(RegionAdjustmentTest, EdgeTilesFollowLayerDirectionAndRespectCap)
{
  auto base = std::make_unique<RegionAdjustmentCase>();
  base->route();
  const int ts = base->grt_.getGridTileSize();
  const int px = 380;
  const int py = 280;
  const int v_base_2 = base->freeCap("metal2", 2, 4);
  const int v_base_3 = base->freeCap("metal2", 3, 4);
  const int v_base_5 = base->freeCap("metal2", 5, 4);
  const int h_base_3 = base->freeCap("metal3", 3, 3);
  const int h_base_4 = base->freeCap("metal3", 3, 4);
  const int h_base_6 = base->freeCap("metal3", 3, 6);
  base.reset();

  auto dir = std::make_unique<RegionAdjustmentCase>();
  const int x0 = 3 * ts - 2 * px;
  const int x1 = 5 * ts + 6 * px;
  const int y0 = 4 * ts - 2 * py;
  const int y1 = 6 * ts + 6 * py;
  dir->grt_.addRegionAdjustment(x0, y0, x1, y1, 2, 0.5f);
  dir->grt_.addRegionAdjustment(x0, y0, x1, y1, 3, 0.5f);
  dir->route();

  const int v_mid = static_cast<int>(std::floor(v_base_3 * 0.5f));
  EXPECT_EQ(dir->freeCap("metal2", 2, 4), v_base_2 - 1);
  EXPECT_EQ(dir->freeCap("metal2", 5, 4), v_base_5 - 3);
  EXPECT_EQ(dir->freeCap("metal2", 3, 3), v_mid);
  EXPECT_EQ(dir->freeCap("metal2", 3, 4), v_mid);
  EXPECT_EQ(dir->freeCap("metal2", 3, 6), v_mid);

  const int h_mid = static_cast<int>(std::floor(h_base_4 * 0.5f));
  EXPECT_EQ(dir->freeCap("metal3", 3, 3), h_base_3 - 1);
  EXPECT_EQ(dir->freeCap("metal3", 3, 6), h_base_6 - 3);
  EXPECT_EQ(dir->freeCap("metal3", 2, 4), h_mid);
  EXPECT_EQ(dir->freeCap("metal3", 3, 4), h_mid);
  EXPECT_EQ(dir->freeCap("metal3", 5, 4), h_mid);
  dir.reset();

  auto layered = std::make_unique<RegionAdjustmentCase>();
  layered->grt_.addLayerAdjustment(2, 0.5f);
  layered->grt_.addRegionAdjustment(
      2 * ts + px, 2 * ts, 5 * ts - px, 4 * ts, 2, 0.2f);
  layered->route();
  const int mid_cap = layered->freeCap("metal2", 3, 3);
  EXPECT_EQ(layered->freeCap("metal2", 2, 3), mid_cap);
  EXPECT_EQ(layered->freeCap("metal2", 4, 3), mid_cap);
}

TEST_F(GlobalRouterTest, CugrPersistentWireCostViewMatchesFullExtraction)
{
  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(4);
  grt_.addLayerAdjustment(2, 0.85f);
  grt_.addLayerAdjustment(3, 0.85f);
  grt_.addLayerAdjustment(4, 0.85f);
  logger_.setDebugLevel(utl::GRT, "verify_view", 1);
  logger_.setDebugLevel(utl::GRT, "wire_cost_view", 1);

  struct ViewStats
  {
    int rebuilds = 0;
    int refreshes = 0;
    int view_checks = 0;
    int demand_checks = 0;
  };
  auto capture_pass = [&](const auto& fn, const char* label) {
    logger_.redirectStringBegin();
    EXPECT_NO_THROW(fn()) << label;
    const std::string log = logger_.redirectStringEnd();
    ViewStats stats;
    std::istringstream stream(log);
    std::string line;
    while (std::getline(stream, line)) {
      if (line.find("[DEBUG GRT-wire_cost_view] rebuilt view for multiplier ")
          != std::string::npos) {
        ++stats.rebuilds;
      } else if (line.find("[DEBUG GRT-wire_cost_view] refreshed ")
                 != std::string::npos) {
        ++stats.refreshes;
      } else if (line.find("[DEBUG GRT-verify_view]") != std::string::npos) {
        EXPECT_NE(line.find("0 view cells differ from a full extraction "
                            "(max drift 0)."),
                  std::string::npos)
            << label << ": " << line;
        ++stats.view_checks;
      } else if (line.find("[DEBUG GRT-verify_demand]") != std::string::npos) {
        EXPECT_NE(line.find("max_diff=0 mismatched_edges=0 "
                            "max_residual_base=0 leaked_edges=0"),
                  std::string::npos)
            << label << ": " << line;
        ++stats.demand_checks;
      }
    }
    return stats;
  };

  const ViewStats full = capture_pass(
      [&] { grt_.globalRoute(/*save_guides=*/true); }, "full route");
  EXPECT_EQ(full.rebuilds, 6);
  EXPECT_GT(full.refreshes, 0);
  EXPECT_GT(full.view_checks, 0);

  auto move_placed_insts = [&](const int dx, const int dy) {
    int moved = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getPlacementStatus() == odb::dbPlacementStatus::PLACED) {
        int x = 0;
        int y = 0;
        inst->getLocation(x, y);
        inst->setLocation(x + dx, y + dy);
        if (++moved == 12) {
          break;
        }
      }
    }
    return moved;
  };

  // Round 1 keeps the persistent view from full routing without rebuilding.
  grt_.startIncremental();
  ASSERT_GT(move_placed_insts(8000, 6000), 0);
  const ViewStats round1 = capture_pass(
      [&] { grt_.endIncremental(/*save_guides=*/true); }, "incr round 1");
  EXPECT_EQ(round1.rebuilds, 0);
  EXPECT_GT(round1.refreshes, 0);
  EXPECT_GT(round1.view_checks, 0);

  // Round 2 adds and moves nets while reusing the same persistent view.
  grt_.startIncremental();
  std::vector<odb::dbNet*> extra_nets;
  for (int i = 0; i < 3; ++i) {
    const int offset = i * 4000;
    odb::dbNet* net = makeTwoPinNet("extra_wcv_" + std::to_string(i),
                                    odb::Point(10000 + offset, 10000),
                                    odb::Point(60000 - offset, 60000));
    ASSERT_NE(net, nullptr);
    extra_nets.push_back(net);
  }
  ASSERT_GT(move_placed_insts(-4000, 3000), 0);
  const ViewStats round2 = capture_pass(
      [&] { grt_.endIncremental(/*save_guides=*/true); }, "incr round 2");
  EXPECT_EQ(round2.rebuilds, 0);
  EXPECT_GT(round2.refreshes, 0);
  EXPECT_GT(round2.view_checks, 0);

  // Round 3 deletes nets and runs verify_demand (which calls restoreDemand()).
  logger_.setDebugLevel(utl::GRT, "verify_demand", 1);
  grt_.startIncremental();
  for (odb::dbNet* net : extra_nets) {
    odb::dbNet::destroy(net);
  }
  ASSERT_GT(move_placed_insts(-4000, -9000), 0);
  const ViewStats round3 = capture_pass(
      [&] { grt_.endIncremental(/*save_guides=*/true); }, "incr round 3");
  EXPECT_EQ(round3.rebuilds, 0);
  EXPECT_GT(round3.view_checks, 0);
  EXPECT_GT(round3.demand_checks, 0);

  // Round 4 must rebuild after restoreDemand() invalidated the cache.
  logger_.setDebugLevel(utl::GRT, "verify_demand", 0);
  grt_.startIncremental();
  ASSERT_GT(move_placed_insts(6000, 4000), 0);
  const ViewStats round4 = capture_pass(
      [&] { grt_.endIncremental(/*save_guides=*/true); }, "incr round 4");
  EXPECT_GE(round4.rebuilds, 1);
  EXPECT_LE(round4.rebuilds, 6);
  EXPECT_GT(round4.refreshes, 0);
  EXPECT_GT(round4.view_checks, 0);
}

TEST_F(GlobalRouterTest, ConnectsTopLevelClockAndPartialPinsAboveCeiling)
{
  // clk sits above both the clock ceiling (5) and signal ceiling (8); req_val
  // sits above the signal ceiling (8) to exercise mid-route 3D partial routes.
  odb::dbNet* clk_root = setupClockAndTopPorts(9, 10);
  grt_.setAllowCongestion(true);
  grt_.setResistanceAware(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(8);
  grt_.setMinLayerForClock(3);
  grt_.setMaxLayerForClock(5);

  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting));
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("EST-0026"), std::string::npos) << log;
  expectSingleViaStack(clk_root, block_->findBTerm("clk"), 5, 9);
}

TEST_F(GlobalRouterTest, FastRouteLeafClockAboveCeilingHasNoDuplicateVias)
{
  // Unbuffered leaf clock routes up to the signal ceiling (8) while
  // findFastRoutePins clamps the port to the clock ceiling (5).
  odb::dbNet* clk = setupClockAndTopPorts(9, 10, /*buffer_clk=*/false);
  grt_.setAllowCongestion(true);
  grt_.setResistanceAware(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(8);
  grt_.setMinLayerForClock(3);
  grt_.setMaxLayerForClock(5);

  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting));
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("EST-0026"), std::string::npos) << log;
  expectSingleViaStack(clk, block_->findBTerm("clk"), 5, 9);
  expectNoDuplicateVias(clk);
}

TEST_F(GlobalRouterTest, CugrClockPinAboveClockCeilingHasNoDuplicateVias)
{
  // clk sits above the clock ceiling (5) but within the signal ceiling (9);
  // req_val sits above 9 so CUGR's partial-route path is also checked.
  odb::dbNet* clk_root = setupClockAndTopPorts(9, 10);
  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(9);
  grt_.setMinLayerForClock(3);
  grt_.setMaxLayerForClock(5);

  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting));
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("EST-0026"), std::string::npos) << log;
  expectSingleViaStack(clk_root, block_->findBTerm("clk"), 5, 9);
}

TEST_F(GlobalRouterTest, CugrClockCeilingAboveSignalAndDirtyParasitics)
{
  // Clock ceiling (8) exceeds signal ceiling (5): clk on metal7 is already
  // within CUGR's max(signal, clock) layer stack, while req_val on metal10 is
  // above it and rerouted under congestion (refreshDirtyParasitics).
  odb::dbNet* clk_root = setupClockAndTopPorts(
      7, 10, /*buffer_clk=*/true, /*clk_period=*/1e-10f);
  odb::dbNet* req_val = block_->findNet("req_val");
  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setAdjustment(0.95f);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(5);
  grt_.setMinLayerForClock(3);
  grt_.setMaxLayerForClock(8);

  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting));
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("EST-0026"), std::string::npos) << log;
  expectNoDuplicateVias(clk_root);
  expectNoDuplicateVias(req_val);
  expectSingleViaStack(req_val, block_->findBTerm("req_val"), 8, 10);
}

TEST_F(GlobalRouterTest,
       CugrMultiLayerPortUsesLowerAccessPointWithoutFloatingVias)
{
  // Give req_val a metal9 shape on the east die edge (horizontal, above
  // max_layer 8) and a metal3 shape shifted inward toward the core (below
  // max_layer 8). Pin picks metal9 as the highest horizontal edge layer, while
  // CUGR picks the closer metal3 access point, so updatePinAccessPoints must
  // adopt ap.z() instead of keeping metal9 and emitting a floating 8->9 via.
  setupClockAndTopPorts(5, 9);
  odb::dbBTerm* req_bterm = block_->findBTerm("req_val");
  odb::dbNet* req_val = block_->findNet("req_val");
  odb::dbBPin* bpin = *req_bterm->getBPins().begin();
  const odb::Rect box = (*bpin->getBoxes().begin())->getBox();
  constexpr int kInwardShift = 10000;
  odb::dbBox::create(bpin,
                     db_->getTech()->findRoutingLayer(3),
                     box.xMin() - kInwardShift,
                     box.yMin(),
                     box.xMax() - kInwardShift,
                     box.yMax());

  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(8);
  grt_.setMinLayerForClock(3);
  grt_.setMaxLayerForClock(5);

  logger_.redirectStringBegin();
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting));
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("EST-0026"), std::string::npos) << log;
  ASSERT_TRUE(grt_.getRoutes().contains(req_val));
  for (const GSegment& seg : grt_.getRoutes().at(req_val)) {
    EXPECT_LE(std::max(seg.init_layer, seg.final_layer), 8);
  }
}

}  // namespace
}  // namespace grt
