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

#include "ant/AntennaChecker.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "grt/PinGridLocation.h"
#include "grt/Rudy.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/SdcClass.hh"
#include "sta/Units.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/IntegratedFixture.h"
#include "tst/fixture.h"
#include "utl/Logger.h"
#include "utl/ServiceRegistry.h"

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
                                    const bool buffer_clk = true)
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
    waveform.push_back(1.0e-9);
    sta_->makeClock(
        "core_clock", clk_pins, false, 2.0e-9, waveform, "", sta_->cmdMode());
    clk_root->setSigType(odb::dbSigType::CLOCK);
    clk_leaf->setSigType(odb::dbSigType::CLOCK);
    return clk_root;
  }

  using ViaKey = std::tuple<int, int, int, int>;

  std::map<ViaKey, int> countVias(odb::dbNet* net)
  {
    const NetRouteMap& routes = grt_.getRoutes();
    EXPECT_TRUE(routes.contains(net));
    std::map<ViaKey, int> via_counts;
    if (!routes.contains(net)) {
      return via_counts;
    }
    for (const GSegment& seg : routes.at(net)) {
      if (seg.isVia() && seg.init_layer != seg.final_layer) {
        const auto [lo, hi] = std::minmax(seg.init_layer, seg.final_layer);
        via_counts[{seg.init_x, seg.init_y, lo, hi}]++;
      }
    }
    return via_counts;
  }

  void expectNoDuplicateVias(odb::dbNet* net)
  {
    for (const auto& [key, count] : countVias(net)) {
      const auto& [x, y, lo, hi] = key;
      EXPECT_EQ(count, 1) << "duplicate via " << lo << "->" << hi << " at ("
                          << x << ", " << y << ")";
    }
  }

  void expectSingleViaStack(odb::dbNet* net,
                            odb::dbBTerm* bterm,
                            const int low_layer,
                            const int high_layer)
  {
    const std::map<ViaKey, int> via_counts = countVias(net);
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
      const ViaKey key{target_grid.x(), target_grid.y(), l, l + 1};
      const auto it = via_counts.find(key);
      EXPECT_EQ(it != via_counts.end() ? it->second : 0, 1)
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

odb::dbMaster* cloneMaster(odb::dbLib* lib,
                           odb::dbMaster* src,
                           const char* name,
                           const int pin_dx = 0,
                           const bool add_extra_obs = false,
                           odb::dbTechVia* add_pin_via = nullptr)
{
  odb::dbMaster* dst = odb::dbMaster::create(lib, name);
  dst->setType(src->getType());
  dst->setWidth(src->getWidth());
  dst->setHeight(src->getHeight());
  const odb::Point origin = src->getOrigin();
  dst->setOrigin(origin.getX(), origin.getY());
  if (src->getSite() != nullptr) {
    dst->setSite(src->getSite());
  }
  for (odb::dbBox* obs :
       src->getObstructions(/*include_decomposed_polygons=*/false)) {
    const odb::Rect r = obs->getBox();
    odb::dbBox::create(
        dst, obs->getTechLayer(), r.xMin(), r.yMin(), r.xMax(), r.yMax());
  }
  if (add_extra_obs) {
    odb::dbTechLayer* metal2 = lib->getTech()->findLayer("metal2");
    odb::dbBox::create(dst, metal2, 0, 0, 200, 200);
  }
  bool added_via = false;
  for (odb::dbMTerm* src_mterm : src->getMTerms()) {
    odb::dbMTerm* dst_mterm = odb::dbMTerm::create(dst,
                                                   src_mterm->getConstName(),
                                                   src_mterm->getIoType(),
                                                   src_mterm->getSigType());
    for (odb::dbMPin* src_mpin : src_mterm->getMPins()) {
      odb::dbMPin* dst_mpin = odb::dbMPin::create(dst_mterm);
      for (odb::dbBox* box :
           src_mpin->getGeometry(/*include_decomposed_polygons=*/false)) {
        const odb::Rect r = box->getBox();
        const int dx = src_mterm->getSigType().isSupply() ? 0 : pin_dx;
        odb::dbBox::create(dst_mpin,
                           box->getTechLayer(),
                           r.xMin() + dx,
                           r.yMin(),
                           r.xMax() + dx,
                           r.yMax());
      }
      if (add_pin_via != nullptr && !added_via
          && !src_mterm->getSigType().isSupply()) {
        odb::dbBox::create(dst_mpin, add_pin_via, 100, 100);
        added_via = true;
      }
    }
  }
  dst->setFrozen();
  return dst;
}

void attachDummyWire(odb::dbNet* net, odb::dbTechLayer* layer)
{
  if (net->getWire() != nullptr) {
    return;
  }
  odb::dbWire* wire = odb::dbWire::create(net);
  odb::dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(layer, odb::dbWireType::ROUTED);
  encoder.addPoint(1000, 1000);
  encoder.addPoint(2000, 1000);
  encoder.end();
}

class IncrementalSwapMasterWireTest : public tst::Fixture,
                                      public testing::WithParamInterface<bool>
{
 protected:
  void SetUp() override
  {
    odb::dbLib* lib = loadTechAndLib(
        "nangate45", "nangate45", "_main/test/Nangate45/Nangate45.lef");
    ASSERT_NE(lib, nullptr);
    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs{lib};
    const std::string def = getFilePath("_main/openroad/grt/test/gcd.def");
    ASSERT_TRUE(def_reader.readChip(search_libs, def.c_str(), chip));
    block_ = chip->getBlock();

    grt_.setMinRoutingLayer(2);
    grt_.setMaxRoutingLayer(10);
  }

  odb::dbBlock* block_ = nullptr;
  utl::ServiceRegistry registry_{&logger_};
  stt::SteinerTreeBuilder stt_{&logger_};
  ant::AntennaChecker ant_{db_.get(), &logger_};
  dpl::Opendp dpl_{db_.get(), &logger_};
  GlobalRouter
      grt_{&logger_, &registry_, &stt_, db_.get(), sta_.get(), &ant_, &dpl_};
};

TEST_P(IncrementalSwapMasterWireTest, PreservesWiresAcrossSameGeometrySwaps)
{
  grt_.setUseCUGR(GetParam());
  grt_.globalRoute(/*save_guides=*/true);

  // Pick a placed standard-cell instance connected to at least two signal nets.
  odb::dbInst* target = nullptr;
  std::vector<odb::dbNet*> target_nets;
  for (odb::dbInst* inst : block_->getInsts()) {
    std::vector<odb::dbNet*> nets;
    for (odb::dbITerm* iterm : inst->getITerms()) {
      odb::dbNet* net = iterm->getNet();
      if (net != nullptr && !net->isSpecial()
          && !net->getSigType().isSupply()) {
        nets.push_back(net);
      }
    }
    if (nets.size() >= 2) {
      target = inst;
      target_nets = std::move(nets);
      break;
    }
  }
  ASSERT_NE(target, nullptr);

  odb::dbMaster* orig_master = target->getMaster();
  odb::dbLib* lib = orig_master->getLib();
  odb::dbMaster* same_geom = cloneMaster(lib, orig_master, "CLONE_SAME_GEOM");
  odb::dbMaster* diff_obs = cloneMaster(
      lib, orig_master, "CLONE_DIFF_OBS", /*pin_dx=*/0, /*add_extra_obs=*/true);
  odb::dbTechVia* tech_via = *db_->getTech()->getVias().begin();
  ASSERT_NE(tech_via, nullptr);
  odb::dbMaster* diff_pin = cloneMaster(lib,
                                        orig_master,
                                        "CLONE_DIFF_PIN",
                                        /*pin_dx=*/200,
                                        /*add_extra_obs=*/false);
  odb::dbMaster* diff_via = cloneMaster(lib,
                                        orig_master,
                                        "CLONE_DIFF_VIA",
                                        /*pin_dx=*/0,
                                        /*add_extra_obs=*/false,
                                        tech_via);
  sta_->postReadLef(nullptr, lib);

  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  for (odb::dbNet* net : target_nets) {
    attachDummyWire(net, metal2);
    ASSERT_NE(net->getWire(), nullptr);
  }

  IncrementalGRoute incr(&grt_, block_);

  // 1. Same-geometry master swap (e.g. VT swap) must not dirty nets or drop
  // detailed wires.
  ASSERT_TRUE(target->swapMaster(same_geom));
  EXPECT_TRUE(incr.updateRoutes(/*save_guides=*/false).empty());
  for (odb::dbNet* net : target_nets) {
    EXPECT_NE(net->getWire(), nullptr) << net->getName();
  }

  // 2. Access-point update on a net that still has detailed wires must not
  // dirty the net or destroy its wire.
  odb::dbITerm* routed_iterm = nullptr;
  for (odb::dbITerm* iterm : target->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    if (net != nullptr && !net->isSpecial() && net->getWire() != nullptr) {
      routed_iterm = iterm;
      break;
    }
  }
  ASSERT_NE(routed_iterm, nullptr);
  odb::dbMPin* mpin = *routed_iterm->getMTerm()->getMPins().begin();
  odb::dbAccessPoint* ap = odb::dbAccessPoint::create(block_, mpin, 0);
  ap->setPoint(odb::Point(1000, 1000));
  ap->setLayer(metal2);
  routed_iterm->setAccessPoint(mpin, ap);
  EXPECT_TRUE(incr.updateRoutes(/*save_guides=*/false).empty());
  for (odb::dbNet* net : target_nets) {
    EXPECT_NE(net->getWire(), nullptr) << net->getName();
  }

  // 3. Swapping to a master with different routing obstructions must dirty the
  // nets and drop their stale detailed wires.
  ASSERT_TRUE(target->swapMaster(diff_obs));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    EXPECT_EQ(net->getWire(), nullptr) << net->getName();
  }

  // 4. Restore orig_master first so the next swap differs only in pin geometry
  // (not obstructions), then verify shifted pin geometry drops stale wires.
  ASSERT_TRUE(target->swapMaster(orig_master));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    attachDummyWire(net, metal2);
    ASSERT_NE(net->getWire(), nullptr);
  }
  ASSERT_TRUE(target->swapMaster(diff_pin));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    EXPECT_EQ(net->getWire(), nullptr) << net->getName();
  }

  // 5. Swapping to a master that adds a LEF tech-via box on a pin must also
  // drop stale detailed wires.
  ASSERT_TRUE(target->swapMaster(orig_master));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    attachDummyWire(net, metal2);
    ASSERT_NE(net->getWire(), nullptr);
  }
  ASSERT_TRUE(target->swapMaster(diff_via));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    EXPECT_EQ(net->getWire(), nullptr) << net->getName();
  }
}

TEST_P(IncrementalSwapMasterWireTest,
       GlobalRoutedSwapMasterKeepsPinAndGuidesInSync)
{
  // Pick a placed standard-cell instance on a multi-pin signal net whose
  // routing spans multiple gcells (non-empty global route).
  grt_.setUseCUGR(GetParam());
  grt_.globalRoute(/*save_guides=*/true);

  odb::dbInst* target = nullptr;
  odb::dbITerm* target_iterm = nullptr;
  odb::dbNet* target_net = nullptr;
  odb::dbInst* peer = nullptr;
  for (odb::dbInst* inst : block_->getInsts()) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      odb::dbNet* net = iterm->getNet();
      if (net == nullptr || net->isSpecial() || net->getSigType().isSupply()
          || net->getTermCount() < 3) {
        continue;
      }
      const auto it = grt_.getRoutes().find(net);
      if (it == grt_.getRoutes().end() || it->second.empty()
          || net->getGuides().empty()) {
        continue;
      }
      // Require target_iterm to be the sole pin of `net` in its gcell so no
      // sibling pin accidentally covers its grid point after guide restore.
      const auto locs = grt_.getPinGridPositions(net);
      odb::Point iterm_grid;
      bool found = false;
      for (const PinGridLocation& loc : locs) {
        if (loc.iterm == iterm) {
          iterm_grid = loc.grid_pt;
          found = true;
          break;
        }
      }
      if (!found) {
        continue;
      }
      int same_gcell = 0;
      for (const PinGridLocation& loc : locs) {
        if (loc.grid_pt == iterm_grid) {
          ++same_gcell;
        }
      }
      if (same_gcell != 1) {
        continue;
      }
      for (odb::dbITerm* other : net->getITerms()) {
        if (other->getInst() != inst
            && other->getInst()->getPlacementStatus()
                   == odb::dbPlacementStatus::PLACED) {
          target = inst;
          target_iterm = iterm;
          target_net = net;
          peer = other->getInst();
          break;
        }
      }
      if (target != nullptr) {
        break;
      }
    }
    if (target != nullptr) {
      break;
    }
  }
  ASSERT_NE(target, nullptr);
  ASSERT_NE(peer, nullptr);
  ASSERT_EQ(target_net->getWire(), nullptr);

  // Give target_iterm a preferred access point in an adjacent gcell and on
  // metal4 (different from its metal1 LEF pin geometry), mimicking pin_access
  // before global_route, and re-run globalRoute so guides anchor to that AP.
  odb::dbTechLayer* metal4 = db_->getTech()->findLayer("metal4");
  ASSERT_NE(metal4, nullptr);
  odb::dbMPin* mpin = *target_iterm->getMTerm()->getMPins().begin();
  odb::dbAccessPoint* ap = odb::dbAccessPoint::create(block_, mpin, 0);
  ap->setPoint(odb::Point(12000, 12000));
  ap->setLayer(metal4);
  target->setPinAccessIdx(0);
  target_iterm->setAccessPoint(mpin, ap);
  grt_.globalRoute(/*save_guides=*/true);

  auto get_target_layer = [&]() -> int {
    for (const PinGridLocation& loc : grt_.getPinGridPositions(target_net)) {
      if (loc.iterm == target_iterm) {
        return loc.conn_layer;
      }
    }
    return -1;
  };
  ASSERT_EQ(get_target_layer(), 4);

  odb::dbMaster* orig_master = target->getMaster();
  odb::dbLib* lib = orig_master->getLib();
  odb::dbMaster* same_geom = cloneMaster(lib, orig_master, "CLONE_SAME_GEOM_2");
  sta_->postReadLef(nullptr, lib);

  IncrementalGRoute incr(&grt_, block_);

  // 1. Same-geometry swap (e.g. VT swap) clears preferred APs in odb. Because
  // target_net has no detailed wire, GRT must still sync its pins and guides.
  ASSERT_TRUE(target->swapMaster(same_geom));
  const auto r1 = incr.updateRoutes(/*save_guides=*/true);
  EXPECT_FALSE(r1.empty());
  EXPECT_EQ(get_target_layer(), 1);

  // 2. Try and undo an ECO edit on target_net that stays in the same gcell.
  // With guides already resynced in step 1, undo restores valid guides with
  // no GRT-0304 warning and every pin covered.
  logger_.redirectStringBegin();
  odb::dbDatabase::beginEco(block_);
  int px = 0;
  int py = 0;
  peer->getLocation(px, py);
  peer->setLocation(px + 1, py);
  incr.updateRoutes(/*save_guides=*/true);
  odb::dbDatabase::undoEco(block_);
  incr.updateRoutes(/*save_guides=*/true);
  const std::string undo_log = logger_.redirectStringEnd();
  EXPECT_EQ(undo_log.find("GRT-0304"), std::string::npos) << undo_log;

  // Every pin grid position must be covered by the net's global route (the
  // invariant rsz::makeBufferedNetGroute checks before throwing RSZ-0074).
  const auto pin_locs = grt_.getPinGridPositions(target_net);
  const auto& route = grt_.getRoutes().at(target_net);
  ASSERT_FALSE(route.empty());
  for (const PinGridLocation& pin_loc : pin_locs) {
    bool covered = false;
    for (const GSegment& seg : route) {
      const int x = pin_loc.grid_pt.getX();
      const int y = pin_loc.grid_pt.getY();
      const int layer = pin_loc.conn_layer;
      if ((seg.init_x == x && seg.init_y == y && seg.init_layer == layer)
          || (seg.final_x == x && seg.final_y == y
              && seg.final_layer == layer)) {
        covered = true;
        break;
      }
    }
    EXPECT_TRUE(covered) << "Pin grid (" << pin_loc.grid_pt.getX() << ", "
                         << pin_loc.grid_pt.getY() << ", L"
                         << pin_loc.conn_layer << ") not covered on net "
                         << target_net->getName();
  }
}

TEST_P(IncrementalSwapMasterWireTest, FailedGuideRestoreFallsBackToReroute)
{
  grt_.setUseCUGR(GetParam());
  grt_.globalRoute(/*save_guides=*/true);

  odb::dbNet* target_net = nullptr;
  for (odb::dbNet* net : block_->getNets()) {
    if (net->isSpecial() || net->getSigType().isSupply()
        || net->getTermCount() < 3) {
      continue;
    }
    const auto it = grt_.getRoutes().find(net);
    if (it != grt_.getRoutes().end() && !it->second.empty()
        && net->getGuides().size() >= 2) {
      target_net = net;
      break;
    }
  }
  ASSERT_NE(target_net, nullptr);

  // Drop guides from target_net before the ECO until only one remains, so that
  // undoing a subsequent guide clear restores incomplete guides without
  // changing pin positions (triggering GRT-0304 and requiring reroute
  // fallback).
  while (target_net->getGuides().size() > 1) {
    odb::dbGuide::destroy(*target_net->getGuides().begin());
  }

  IncrementalGRoute incr(&grt_, block_);
  odb::dbDatabase::beginEco(block_);
  target_net->clearGuides();
  odb::dbDatabase::undoEco(block_);
  const auto rerouted = incr.updateRoutes(/*save_guides=*/true);
  EXPECT_NE(std::ranges::find(rerouted, target_net), rerouted.end());

  const auto pin_locs = grt_.getPinGridPositions(target_net);
  const auto& route = grt_.getRoutes().at(target_net);
  ASSERT_FALSE(route.empty());
  for (const PinGridLocation& pin_loc : pin_locs) {
    bool covered = false;
    for (const GSegment& seg : route) {
      const int x = pin_loc.grid_pt.getX();
      const int y = pin_loc.grid_pt.getY();
      const int layer = pin_loc.conn_layer;
      if ((seg.init_x == x && seg.init_y == y && seg.init_layer == layer)
          || (seg.final_x == x && seg.final_y == y
              && seg.final_layer == layer)) {
        covered = true;
        break;
      }
    }
    EXPECT_TRUE(covered) << "Pin grid (" << pin_loc.grid_pt.getX() << ", "
                         << pin_loc.grid_pt.getY() << ", L"
                         << pin_loc.conn_layer << ") not covered on net "
                         << target_net->getName();
  }
}

INSTANTIATE_TEST_SUITE_P(RouterEngines,
                         IncrementalSwapMasterWireTest,
                         testing::Values(false, true),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "CUGR" : "FastRoute";
                         });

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

TEST_F(GlobalRouterTest, CugrRudyFreshSession)
{
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(4);
  grt_.setAllowCongestion(true);
  grt_.setUseCUGR(true);
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(grt_.getRudy()->calculateRudy());
  EXPECT_TRUE(grt_.haveRoutes());

  int gx = 0;
  int gy = 0;
  grt_.getGridSize(gx, gy);
  CapacityReductionData data;
  grt_.getCapacityReductionData(data);
  ASSERT_EQ(data.size(), gx);
  ASSERT_EQ(data.at(0).size(), gy);
  EXPECT_GT(data.at(0).at(0).capacity, 0);

  grt_.clear();
  ASSERT_NO_THROW(grt_.getRudy()->calculateRudy());
  EXPECT_TRUE(grt_.haveRoutes());

  grt_.clear();
  grt_.setUseCUGR(false);
  grt_.setCongestionOnly(true);
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/false));
  grt_.setCongestionOnly(false);
  grt_.setUseCUGR(true);
  ASSERT_NO_THROW(grt_.globalRoute(/*save_guides=*/true));
  ASSERT_NO_THROW(grt_.getRudy()->calculateRudy());
  data.clear();
  grt_.getCapacityReductionData(data);
  ASSERT_EQ(data.size(), gx);
  ASSERT_EQ(data.at(0).size(), gy);
  EXPECT_GT(data.at(0).at(0).capacity, 0);
}

}  // namespace
}  // namespace grt
