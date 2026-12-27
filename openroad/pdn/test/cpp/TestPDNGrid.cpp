// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for Grid, CoreGrid, InstanceGrid, DummyInstanceGrid, BumpGrid,
// ExistingGrid, and EdgeSpec: orientation transforms, ring/strap/connect
// management, setup checks (followpins, pins, halos, frontside/backside macro
// pin blockages), initial/grid-level/detailed/routing obstructions, via making
// and repair, macro cleanup, bump routing detection, and existing-grid loading.

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "PdnTest.h"
#include "connect.h"
#include "domain.h"
#include "gmock/gmock.h"
#include "grid.h"
#include "grid_component.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "pdn/PdnGen.hh"
#include "polygon.h"
#include "power_cells.h"
#include "rings.h"
#include "shape.h"
#include "spdlog/sinks/ostream_sink.h"
#include "straps.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"
#include "via.h"

namespace pdn {
namespace {

using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::UnorderedElementsAre;

class TestableRing : public Rings
{
 public:
  using Rings::addShape;
  using Rings::Rings;
};

// Concrete Straps subclass with directly seeded shapes and configurable
// deferred/refine behavior for testing Grid::makeShapes and Grid::repairVias.
class SeededStrap : public Straps
{
 public:
  SeededStrap(Grid* grid, odb::dbTechLayer* layer, int width)
      : Straps(grid, layer, width, /*pitch=*/width * 6)
  {
  }

  void addSeed(odb::dbNet* net,
               const odb::Rect& rect,
               bool modifiable = true,
               bool locked = false)
  {
    auto shape = std::make_unique<Shape>(
        getLayer(), net, rect, odb::dbWireShapeType::STRIPE);
    shape->setShapeType(modifiable ? Shape::kShape : Shape::kFixed);
    if (locked) {
      shape->setLocked();
    }
    pending_.push_back(std::move(shape));
  }

  void makeShapes(const Shape::ShapeTreeMap& /*other_shapes*/) override
  {
    if (defer_first_ && !deferred_once_) {
      deferred_once_ = true;
      return;
    }
    clearShapes();
    for (const auto& s : pending_) {
      auto copy = s->copy();
      if (s->isLocked()) {
        copy->setLocked();
      }
      addShape(std::move(copy));
    }
  }

  bool isAutoInserted() const override { return auto_inserted_; }

  bool refineShapes(Shape::ShapeTreeMap& /*all_shapes*/,
                    Shape::ObstructionTreeMap& /*obstructions*/) override
  {
    if (refine_once_) {
      refine_once_ = false;
      refine_calls_++;
      return true;
    }
    return false;
  }

  bool defer_first_ = false;
  bool deferred_once_ = false;
  bool refine_once_ = false;
  bool auto_inserted_ = false;
  int refine_calls_ = 0;

 private:
  std::vector<std::unique_ptr<Shape>> pending_;
};

class TestGridSuite : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    // Create 4 routing layers (M1=H, M2=V, M3=H, M4=V) with cuts and tech vias.
    stack_ = makeRoutingStack(4, /*min_width=*/100);
    for (int i = 0; i < 3; ++i) {
      stack_.cuts[i]->setSpacing(50);
      vias_.push_back(tst::addVia(tech(),
                                  ("TV" + std::to_string(i + 1)).c_str(),
                                  stack_.routing[i],
                                  stack_.cuts[i],
                                  stack_.routing[i + 1],
                                  /*cut_size=*/50,
                                  /*enclosure=*/10));
    }
    for (auto* r : stack_.routing) {
      r->setSpacing(100);
    }

    block()->setDieArea(odb::Rect(0, 0, 20000, 20000));
    block()->setCoreArea(odb::Rect(2000, 2000, 18000, 18000));

    vdd_ = makeSpecialNet("VDD", odb::dbSigType::POWER);
    vss_ = makeSpecialNet("VSS", odb::dbSigType::GROUND);

    pdngen_ = std::make_unique<PdnGen>(db_.get(), getLogger());
    domain_ = std::make_unique<VoltageDomain>(pdngen_.get(),
                                              block(),
                                              vdd_,
                                              vss_,
                                              std::vector<odb::dbNet*>{},
                                              getLogger());
  }

  odb::dbLib* lib() { return *db_->getLibs().begin(); }

  odb::dbNet* makeSpecialNet(const char* name, odb::dbSigType type)
  {
    odb::dbNet* net = odb::dbNet::create(block(), name);
    net->setSigType(type);
    net->setSpecial();
    return net;
  }

  odb::dbTechLayer* m(int level) const { return stack_.routing[level - 1]; }
  odb::dbTechLayer* v(int level) const { return stack_.cuts[level - 1]; }

  odb::dbRow* addCoreRow(const char* name, int x, int y, int width, int height)
  {
    const std::string sname = "site_" + std::to_string(height);
    odb::dbSite* site = lib()->findSite(sname.c_str());
    if (site == nullptr) {
      site = odb::dbSite::create(lib(), sname.c_str());
      site->setWidth(100);
      site->setHeight(height);
      site->setClass(odb::dbSiteClass::CORE);
    }
    return odb::dbRow::create(block(),
                              name,
                              site,
                              x,
                              y,
                              odb::dbOrientType::R0,
                              odb::dbRowDir::HORIZONTAL,
                              width / 100,
                              100);
  }

  odb::dbInst* makeMacroInst(const char* master_name,
                             const char* inst_name,
                             int x,
                             int y,
                             int w,
                             int h,
                             odb::dbTechLayer* pin_layer,
                             odb::dbOrientType orient = odb::dbOrientType::R0,
                             bool connect_supply = true)
  {
    odb::dbMaster* master = lib()->findMaster(master_name);
    if (master == nullptr) {
      master = odb::dbMaster::create(lib(), master_name);
      master->setType(odb::dbMasterType::BLOCK);
      master->setWidth(w);
      master->setHeight(h);
      auto* tvdd = odb::dbMTerm::create(
          master, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
      odb::dbBox::create(
          odb::dbMPin::create(tvdd), pin_layer, 100, 100, w - 100, 400);
      auto* tvss = odb::dbMTerm::create(
          master, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
      odb::dbBox::create(
          odb::dbMPin::create(tvss), pin_layer, 100, h - 400, w - 100, h - 100);
      master->setFrozen();
    }
    odb::dbInst* inst = odb::dbInst::create(block(), master, inst_name);
    inst->setOrient(orient);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    if (connect_supply) {
      inst->findITerm("VDD")->connect(vdd_);
      inst->findITerm("VSS")->connect(vss_);
    }
    return inst;
  }

  std::string captureLog(const std::function<void()>& emit)
  {
    std::ostringstream stream;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(stream);
    sink->set_pattern("%v");
    getLogger()->addSink(sink);
    emit();
    getLogger()->removeSink(sink);
    return stream.str();
  }

  RoutingStack stack_;
  std::vector<odb::dbTechVia*> vias_;
  odb::dbNet* vdd_ = nullptr;
  odb::dbNet* vss_ = nullptr;
  std::unique_ptr<PdnGen> pdngen_;
  std::unique_ptr<VoltageDomain> domain_;
};

// -------- EdgeSpec, AxisMirror, and Grid::typeToString --------

TEST_F(TestGridSuite, EdgeSpecTransformUntransformAndAxisMirrorCoverAllOrients)
{
  EXPECT_TRUE(EdgeSpec{}.isZero());
  const EdgeSpec spec = EdgeSpec::fromArray({10, 20, 30, 40});
  EXPECT_FALSE(spec.isZero());

  struct Case
  {
    odb::dbOrientType orient;
    EdgeSpec transformed;
    bool mx;
    bool my;
  };
  const std::vector<Case> cases = {
      {
          .orient = odb::dbOrientType::R0,
          .transformed = {.left = 10, .bottom = 20, .right = 30, .top = 40},
          .mx = false,
          .my = false,
      },
      {
          .orient = odb::dbOrientType::MY,
          .transformed = {.left = 30, .bottom = 20, .right = 10, .top = 40},
          .mx = true,
          .my = false,
      },
      {
          .orient = odb::dbOrientType::MX,
          .transformed = {.left = 10, .bottom = 40, .right = 30, .top = 20},
          .mx = false,
          .my = true,
      },
      {
          .orient = odb::dbOrientType::R180,
          .transformed = {.left = 30, .bottom = 40, .right = 10, .top = 20},
          .mx = true,
          .my = true,
      },
      {
          .orient = odb::dbOrientType::R90,
          .transformed = {.left = 40, .bottom = 10, .right = 20, .top = 30},
          .mx = false,
          .my = false,
      },
      {
          .orient = odb::dbOrientType::MXR90,
          .transformed = {.left = 20, .bottom = 10, .right = 40, .top = 30},
          .mx = true,
          .my = false,
      },
      {
          .orient = odb::dbOrientType::MYR90,
          .transformed = {.left = 40, .bottom = 30, .right = 20, .top = 10},
          .mx = false,
          .my = true,
      },
      {
          .orient = odb::dbOrientType::R270,
          .transformed = {.left = 20, .bottom = 30, .right = 40, .top = 10},
          .mx = true,
          .my = true,
      },
  };

  for (const auto& c : cases) {
    const EdgeSpec t = spec.transform(c.orient);
    EXPECT_EQ(t.left, c.transformed.left);
    EXPECT_EQ(t.bottom, c.transformed.bottom);
    EXPECT_EQ(t.right, c.transformed.right);
    EXPECT_EQ(t.top, c.transformed.top);

    const EdgeSpec back = t.untransform(c.orient);
    EXPECT_EQ(back.left, spec.left);
    EXPECT_EQ(back.bottom, spec.bottom);
    EXPECT_EQ(back.right, spec.right);
    EXPECT_EQ(back.top, spec.top);

    const auto mirror = Grid::getAxisMirror(c.orient);
    EXPECT_EQ(mirror.x, c.mx);
    EXPECT_EQ(mirror.y, c.my);
  }

  // Fallback for out-of-range orient value.
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  const auto invalid_orient = static_cast<odb::dbOrientType::Value>(99);
  const EdgeSpec fallback = spec.transform(invalid_orient);
  EXPECT_EQ(fallback.left, 10);
  const auto fallback_mirror = Grid::getAxisMirror(invalid_orient);
  EXPECT_FALSE(fallback_mirror.x);
  EXPECT_FALSE(fallback_mirror.y);

  // typeToString for all Grid::Type values plus invalid fallback.
  EXPECT_EQ(Grid::typeToString(Grid::kCore), "Core");
  EXPECT_EQ(Grid::typeToString(Grid::kInstance), "Instance");
  EXPECT_EQ(Grid::typeToString(Grid::kExisting), "Existing");
  EXPECT_EQ(Grid::typeToString(Grid::kDummy), "Dummy");
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(Grid::typeToString(static_cast<Grid::Type>(99)), "Unknown");
}

// -------- Grid accessors, connects, ring area/reach, report, reset --------

TEST_F(TestGridSuite, GridAccessorsConnectsRingAreaReachReportAndReset)
{
  CoreGrid grid(domain_.get(), "Core", true, {m(3)});
  EXPECT_TRUE(grid.startsWithPower());
  EXPECT_FALSE(grid.startsWithGround());
  EXPECT_FALSE(grid.mirrorsX());
  EXPECT_FALSE(grid.mirrorsY());
  EXPECT_FALSE(grid.allowsRepairChannels());
  grid.setAllowRepairChannels(true);
  EXPECT_TRUE(grid.allowsRepairChannels());
  EXPECT_FALSE(grid.isReplaceable());
  EXPECT_FALSE(grid.hasShapes());
  EXPECT_FALSE(grid.hasVias());

  grid.setPinLayers({m(4)});
  EXPECT_EQ(grid.getPinLayers().size(), 1u);

  // Add ring and straps and connects.
  auto ring = std::make_unique<TestableRing>(
      &grid,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 400, .spacing = 200});
  TestableRing* ring_ptr = ring.get();
  ring->setOffset({.left = 400, .bottom = 400, .right = 400, .top = 400});
  ring->setNets({vdd_});
  ring->makeShapes({});
  grid.addRing(std::move(ring));
  EXPECT_TRUE(grid.hasShapes());
  EXPECT_EQ(grid.getRings().size(), 1u);

  // getRingArea() merges ring extents around core [2000..18000].
  const odb::Rect ring_area = grid.getRingArea();
  EXPECT_EQ(ring_area, odb::Rect(1200, 1200, 18800, 18800));

  // getRingReach() in all 4 directions from a band inside the core.
  const odb::Rect band(2000, 6000, 18000, 8000);
  EXPECT_EQ(grid.getRingReach(band, odb::Point(-1, 0)), 1200);
  EXPECT_EQ(grid.getRingReach(band, odb::Point(1, 0)), 18800);
  const odb::Rect vband(6000, 2000, 8000, 18000);
  EXPECT_EQ(grid.getRingReach(vband, odb::Point(0, -1)), 1200);
  EXPECT_EQ(grid.getRingReach(vband, odb::Point(0, 1)), 18800);
  // Band well outside the ring's reach distance returns its own edge.
  const odb::Rect far_band(10000, 6000, 12000, 8000);
  EXPECT_EQ(grid.getRingReach(far_band, odb::Point(-1, 0)), 10000);

  // Add a square shape on ring to exercise dx == dy branch in getRingArea &
  // getRingReach (placed within limit = offset 400 + ver_size 400 = 800).
  ring_ptr->addShape(std::make_unique<Shape>(m(3),
                                             vdd_,
                                             odb::Rect(1200, 6500, 1400, 6700),
                                             odb::dbWireShapeType::RING));
  EXPECT_EQ(grid.getRingArea().xMin(), 1200);
  EXPECT_EQ(grid.getRingReach(band, odb::Point(-1, 0)), 1200);

  // Add connects (out of level order to exercise report() sorting) + duplicate
  // connect error PDN-0186.
  grid.addConnect(std::make_unique<Connect>(&grid, m(3), m(4)));
  grid.addConnect(std::make_unique<Connect>(&grid, m(1), m(3)));
  EXPECT_LOGGER_ERROR(
      grid.addConnect(std::make_unique<Connect>(&grid, m(3), m(4))),
      "PDN-0186");

  EXPECT_THAT(grid.connectableLayers(m(3)), UnorderedElementsAre(m(1), m(4)));
  EXPECT_THAT(grid.connectableLayers(m(1)), UnorderedElementsAre(m(3)));

  // Pad ring area without pads equals die area.
  EXPECT_EQ(grid.getPadRingArea(), odb::Rect(0, 0, 20000, 20000));

  // Add a strap and verify report() runs through rings, straps, connects, pin
  // layers, and obstruction layers.
  auto strap = std::make_unique<SeededStrap>(&grid, m(3), 400);
  strap->auto_inserted_ = true;
  grid.addStrap(std::move(strap));
  EXPECT_EQ(grid.getStraps().size(), 1u);

  const std::string rpt = captureLog([&] { grid.report(); });
  EXPECT_THAT(rpt, HasSubstr("Grid name: Core"));
  EXPECT_THAT(rpt, HasSubstr("Rings:"));
  EXPECT_THAT(rpt, HasSubstr("Straps:"));
  EXPECT_THAT(rpt, HasSubstr("Connect:"));
  EXPECT_THAT(rpt, HasSubstr("Pin layers: M4"));
  EXPECT_THAT(rpt, HasSubstr("Routing obstruction layers:"));

  // resetShapes removes auto-inserted straps and clears ring shapes.
  grid.resetShapes();
  EXPECT_TRUE(grid.getStraps().empty());
  EXPECT_FALSE(grid.hasShapes());
}

TEST_F(TestGridSuite, PadRingAreaClipsToPlacedPads)
{
  odb::dbMaster* pad = tst::makeMaster(
      lib(), "PAD_AREA", 1000, 1000, {}, odb::dbMasterType::PAD);
  auto place = [&](const char* name, int x, int y) {
    auto* inst = odb::dbInst::create(block(), pad, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  };
  place("pw", 0, 9000);
  place("pe", 19000, 9000);
  place("ps", 9000, 0);
  place("pn", 9000, 19000);

  VoltageDomain dom(pdngen_.get(), block(), vdd_, vss_, {}, getLogger());
  CoreGrid grid(&dom, "Core", true, {});
  EXPECT_EQ(grid.getPadRingArea(), odb::Rect(1000, 1000, 19000, 19000));
}

// -------- Grid::checkSetup() --------

TEST_F(TestGridSuite, CheckSetupValidatesFollowpinsPinLayersAndConnectLayers)
{
  addCoreRow("R0", 2000, 2000, 16000, 1000);
  addCoreRow("R1", 2000, 3000, 16000, 1000);

  // No followpins -> early return (no error even with bad pin layer).
  {
    CoreGrid g(domain_.get(), "NoFP", true, {});
    g.setPinLayers({m(4)});
    EXPECT_NO_THROW(g.checkSetup());
  }

  // Multiple followpin layers with no connect between them -> PDN-0192.
  {
    CoreGrid g(domain_.get(), "MultiFP_NoConn", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    g.addStrap(std::make_unique<FollowPins>(&g, m(2), 100));
    EXPECT_LOGGER_ERROR(g.checkSetup(), "PDN-0192");
  }

  // 3 followpin layers with only 1 connect between them -> PDN-0193.
  {
    CoreGrid g(domain_.get(), "ThreeFP_OneConn", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    g.addStrap(std::make_unique<FollowPins>(&g, m(2), 100));
    g.addStrap(std::make_unique<FollowPins>(&g, m(3), 100));
    g.addConnect(std::make_unique<Connect>(&g, m(1), m(2)));
    EXPECT_LOGGER_ERROR(g.checkSetup(), "PDN-0193");
  }

  // Overlapping followpin connects (M1->M3 and M2->M4) -> PDN-0194.
  {
    CoreGrid g(domain_.get(), "OverlapFP", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    g.addStrap(std::make_unique<FollowPins>(&g, m(2), 100));
    g.addStrap(std::make_unique<FollowPins>(&g, m(3), 100));
    g.addConnect(std::make_unique<Connect>(&g, m(1), m(3)));
    g.addConnect(std::make_unique<Connect>(&g, m(2), m(3)));
    EXPECT_LOGGER_ERROR(g.checkSetup(), "PDN-0194");
  }

  // Pin layer missing from grid shapes -> PDN-0111.
  {
    CoreGrid g(domain_.get(), "BadPinLayer", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    g.setPinLayers({m(4)});
    EXPECT_LOGGER_ERROR(g.checkSetup(), "PDN-0111");
  }

  // Connect lower layer missing -> PDN-0112; upper layer missing -> PDN-0113.
  {
    CoreGrid g(domain_.get(), "BadLower", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    auto s4 = std::make_unique<SeededStrap>(&g, m(4), 400);
    g.addStrap(std::move(s4));
    g.addConnect(std::make_unique<Connect>(&g, m(3), m(4)));
    EXPECT_LOGGER_ERROR(g.checkSetup(), "PDN-0112");
  }
  {
    CoreGrid g(domain_.get(), "BadUpper", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    g.addConnect(std::make_unique<Connect>(&g, m(1), m(4)));
    EXPECT_LOGGER_ERROR(g.checkSetup(), "PDN-0113");
  }

  // Connect layer satisfied by existing dbSWire and fixed dbBTerm bpin passes.
  {
    odb::dbSWire* sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
    odb::dbSBox::create(
        sw, m(3), 2000, 2000, 18000, 2400, odb::dbWireShapeType::STRIPE);
    odb::dbBTerm* bt = odb::dbBTerm::create(vdd_, "VDD_PIN");
    odb::dbBPin* bp_unplaced = odb::dbBPin::create(bt);
    odb::dbBox::create(bp_unplaced, m(2), 2000, 2000, 2400, 2400);
    bp_unplaced->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbBPin* bp_fixed = odb::dbBPin::create(bt);
    odb::dbBox::create(bp_fixed, m(4), 2000, 2000, 2400, 2400);
    bp_fixed->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    CoreGrid g(domain_.get(), "FromDb", true, {});
    g.addStrap(std::make_unique<FollowPins>(&g, m(1), 100));
    g.addConnect(std::make_unique<Connect>(&g, m(1), m(3)));
    g.addConnect(std::make_unique<Connect>(&g, m(3), m(4)));
    EXPECT_NO_THROW(g.checkSetup());
  }
}

// -------- makeShapes, makeVias, repairVias, writeToDb, makeRoutingObstructions
// --------

TEST_F(TestGridSuite, MakeShapesViasRepairViasWriteToDbAndRoutingObstructions)
{
  CoreGrid grid(domain_.get(), "Core", true, {m(1), m(2), m(4)});
  grid.setPinLayers({m(2)});

  // Deferred strap on M1 (horizontal) and strap on M2 (vertical) that only
  // partially overlap initially so repairVias extends the strap to cover the
  // intersection!
  auto s1 = std::make_unique<SeededStrap>(&grid, m(1), 200);
  s1->defer_first_ = true;
  s1->refine_once_ = true;
  // Horizontal M1 strap ending at x=5050, partially overlapping M2
  // [5000..5200].
  s1->addSeed(vdd_, odb::Rect(2000, 5000, 5050, 5200));
  // Separate M1 strap at y=[8000..8200] fully crossing M2.
  s1->addSeed(vdd_, odb::Rect(2000, 8000, 10000, 8200));
  s1->addSeed(vss_, odb::Rect(2000, 12000, 10000, 12200));

  auto s2 = std::make_unique<SeededStrap>(&grid, m(2), 200);
  s2->addSeed(vdd_, odb::Rect(5000, 2000, 5200, 10000));
  // Overlapping smaller M2 shape on same net to test overlapping-via dedup.
  s2->addSeed(vdd_, odb::Rect(5050, 8000, 5150, 8200), /*modifiable=*/false);
  // Touching-only M2 shape (no overlap with M1 [2000..10000]) -> skipped.
  s2->addSeed(vdd_, odb::Rect(10000, 8000, 10200, 8200), /*modifiable=*/false);

  // M3 strap connected to M1 through intermediate layer M2 so we test
  // intermediate-layer obstruction rejection in makeVias!
  auto s3 = std::make_unique<SeededStrap>(&grid, m(3), 200);
  s3->addSeed(vdd_, odb::Rect(2000, 8000, 10000, 8200));
  // Separate M3 strap at x=[14000..16000] blocked by an M2 fixed obs.
  s3->addSeed(vdd_, odb::Rect(14000, 8000, 16000, 8200));

  SeededStrap* s1_ptr = s1.get();
  grid.addStrap(std::move(s1));
  grid.addStrap(std::move(s2));
  grid.addStrap(std::move(s3));
  grid.addConnect(std::make_unique<Connect>(&grid, m(1), m(2)));
  grid.addConnect(std::make_unique<Connect>(&grid, m(1), m(3)));

  // Fixed obstruction on M2 at [14000..16000, 7900..8300] to block M1->M3 via.
  Shape::ObstructionTreeMap obs;
  auto m2_obs = std::make_shared<Shape>(
      m(2), odb::Rect(14000, 7900, 16000, 8300), Shape::kFixed);
  m2_obs->setObstruction(m2_obs->getRect());
  obs[m(2)].insert(m2_obs);

  // Own-grid GridObsShape on M2 (ignored) and same-net kPadObs on M2 (ignored).
  obs[m(2)].insert(std::make_shared<GridObsShape>(
      m(2), odb::Rect(4900, 7900, 5300, 8300), &grid));
  auto same_pad = std::make_shared<Shape>(m(2),
                                          vdd_,
                                          odb::Rect(4900, 4900, 5300, 5300),
                                          odb::dbWireShapeType::NONE);
  same_pad->setShapeType(Shape::kPadObs);
  same_pad->setObstruction(same_pad->getRect());
  obs[m(2)].insert(same_pad);

  grid.makeShapes({}, obs);
  EXPECT_EQ(s1_ptr->refine_calls_, 1);
  EXPECT_TRUE(grid.hasVias());

  // Collect vias, verify NO via was built in [14000..16000] (blocked by
  // m2_obs), and exercise removeInvalidVias and removeVia.
  std::vector<ViaPtr> vias;
  grid.getVias(vias);
  ASSERT_FALSE(vias.empty());
  for (const auto& via : vias) {
    EXPECT_FALSE(via->getArea().intersects(odb::Rect(14000, 7900, 16000, 8300)))
        << "Via should have been blocked by M2 fixed obs";
  }
  const size_t before_remove = vias.size();
  vias[0]->removeShape(vias[0]->getLowerShape().get());
  grid.removeInvalidVias();
  std::vector<ViaPtr> after_invalid;
  grid.getVias(after_invalid);
  EXPECT_EQ(after_invalid.size(), before_remove - 1);
  if (!after_invalid.empty()) {
    grid.removeVia(after_invalid[0]);
  }

  // Re-run makeVias to ensure stale vias are cleaned from shapes and fresh vias
  // exist for writeToDb.
  grid.makeVias({}, obs);

  odb::PtrMap<odb::dbNet, odb::dbSWire*> net_map;
  net_map[vdd_] = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  // Leave vss_ out of net_map to exercise the missing-net skip in writeToDb.
  odb::PtrMap<odb::dbNet, odb::dbBTerm*> bterm_map;
  bterm_map[vdd_] = odb::dbBTerm::create(vdd_, "VDD");

  auto written = grid.writeToDb(net_map, bterm_map, obs);
  EXPECT_FALSE(written.empty());
  EXPECT_FALSE(net_map[vdd_]->getWires().empty());
  EXPECT_TRUE(vss_->getSWires().empty());
  EXPECT_FALSE(bterm_map[vdd_]->getBPins().empty());

  // makeRoutingObstructions: M1 has NO track grid (blob path), M2 HAS a track
  // grid (per-track path with odd min_width to verify half0/half1 split), M4
  // has no shapes (skip path).
  // M1 spacing=100, min_width=100 -> delta_x=0, delta_y=200.
  // M2 spacing=100, min_width=105 (odd: half0=52, half1=53) -> delta_x=205,
  // delta_y=0.
  m(2)->setMinWidth(105);
  odb::dbTrackGrid* tg2 = odb::dbTrackGrid::create(block(), m(2));
  tg2->addGridPatternX(2000, 40, 400);
  grid.makeRoutingObstructions(block());
  std::vector<odb::Rect> m1_obs_rects;
  std::vector<odb::Rect> m2_obs_rects;
  int m4_obs_cnt = 0;
  for (auto* ob : block()->getObstructions()) {
    auto* l = ob->getBBox()->getTechLayer();
    if (l == m(1)) {
      m1_obs_rects.push_back(ob->getBBox()->getBox());
    } else if (l == m(2)) {
      m2_obs_rects.push_back(ob->getBBox()->getBox());
    } else if (l == m(4)) {
      m4_obs_cnt++;
    }
  }
  // M1 blob path: 3 seeds (first was extended by repairVias to xMax=5200)
  // bloated by delta_x=0, delta_y=200.
  EXPECT_THAT(m1_obs_rects,
              UnorderedElementsAre(odb::Rect(2000, 4800, 5200, 5400),
                                   odb::Rect(2000, 7800, 10000, 8400),
                                   odb::Rect(2000, 11800, 10000, 12400)));
  // M2 per-track path: tracks at 2000 + 400*k -> 4800, 5200, 10000, 10400.
  // Shape [5000..5200, 2000..10000] bloated by delta_x=205 -> [4795..5405]
  // covers tracks 4800 and 5200 with odd width [t-52, t+53]!
  ASSERT_FALSE(m2_obs_rects.empty());
  EXPECT_THAT(m2_obs_rects,
              testing::Contains(odb::Rect(4800 - 52, 2000, 4800 + 53, 10000)));
  EXPECT_THAT(m2_obs_rects,
              testing::Contains(odb::Rect(5200 - 52, 2000, 5200 + 53, 10000)));
  EXPECT_EQ(m4_obs_cnt, 0);

  // Also test horizontal layer WITH a track grid (per-track H obs).
  odb::dbTrackGrid* tg1 = odb::dbTrackGrid::create(block(), m(1));
  tg1->addGridPatternY(2000, 40, 400);
  const size_t obs_before = block()->getObstructions().size();
  grid.makeRoutingObstructions(block());
  EXPECT_GT(block()->getObstructions().size(), obs_before);
  bool saw_h_track_obs = false;
  for (auto* ob : block()->getObstructions()) {
    if (ob->getBBox()->getTechLayer() == m(1)
        && ob->getBBox()->getBox() == odb::Rect(2000, 4750, 5200, 4850)) {
      saw_h_track_obs = true;
    }
  }
  EXPECT_TRUE(saw_h_track_obs);
  m(2)->setMinWidth(100);
}

// -------- Grid::makeInitialObstructions and makeInitialShapes --------

TEST_F(TestGridSuite, MakeInitialObstructionsAndShapesClassifyAllDbEntities)
{
  // 1) Block obstructions: slot/fill skipped, normal + minSpacing bloated,
  //    system-reserved marked as die absence.
  auto* ob_slot = odb::dbObstruction::create(block(), m(1), 100, 100, 200, 200);
  ob_slot->setSlotObstruction();
  auto* ob_fill = odb::dbObstruction::create(block(), m(1), 300, 100, 400, 200);
  ob_fill->setFillObstruction();
  auto* ob_sp
      = odb::dbObstruction::create(block(), m(1), 1000, 1000, 1200, 1200);
  ob_sp->setMinSpacing(50);
  auto* ob_sys
      = odb::dbObstruction::create(block(), m(2), 2000, 2000, 2400, 2400);
  ob_sys->setIsSystemReserved(true);
  // Cut-layer dbObstruction on V2 (must be collected by makeInitialObstructions
  // and block a multi-layer via stack).
  odb::dbObstruction::create(block(), v(2), 9000, 9000, 9200, 9200);

  // 2) Standard cell with signal pin -> skipped.
  odb::dbMaster* std_sig = odb::dbMaster::create(lib(), "INV");
  std_sig->setType(odb::dbMasterType::CORE);
  std_sig->setWidth(400);
  std_sig->setHeight(1000);
  odb::dbMTerm::create(
      std_sig, "A", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbBox::create(std_sig, m(1), 0, 0, 400, 1000);
  std_sig->setFrozen();
  auto* u_inv = odb::dbInst::create(block(), std_sig, "u_inv");
  u_inv->setLocation(3000, 3000);
  u_inv->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  // 3) Physical-only CORE cell (supply pins only + routing OBS):
  //    FIXED -> detailed obs (include_pins=false), PLACED -> skipped.
  odb::dbMaster* phys_core = odb::dbMaster::create(lib(), "TAPCELL");
  phys_core->setType(odb::dbMasterType::CORE);
  phys_core->setWidth(400);
  phys_core->setHeight(1000);
  auto* tv = odb::dbMTerm::create(
      phys_core, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(tv), m(1), 0, 0, 400, 200);
  odb::dbBox::create(phys_core, m(1), 0, 0, 400, 800);
  odb::dbBox::create(phys_core, m(2), 100, 100, 300, 900);
  phys_core->setFrozen();
  auto* u_tap_fixed = odb::dbInst::create(block(), phys_core, "u_tap_fixed");
  u_tap_fixed->setLocation(4000, 3000);
  u_tap_fixed->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  auto* u_tap_placed = odb::dbInst::create(block(), phys_core, "u_tap_placed");
  u_tap_placed->setLocation(5000, 3000);
  u_tap_placed->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Pure filler CORE cell (no pins at all + routing OBS) and cut-only OBS CORE
  // cell -> both fixed physical-only cells must emit their OBS.
  odb::dbMaster* filler_m = odb::dbMaster::create(lib(), "FILLER_M");
  filler_m->setType(odb::dbMasterType::CORE);
  filler_m->setWidth(200);
  filler_m->setHeight(1000);
  odb::dbBox::create(filler_m, m(1), 0, 200, 200, 800);
  filler_m->setFrozen();
  auto* u_filler = odb::dbInst::create(block(), filler_m, "u_filler");
  u_filler->setLocation(5600, 3000);
  u_filler->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  odb::dbMaster* cut_core = odb::dbMaster::create(lib(), "CUT_CORE");
  cut_core->setType(odb::dbMasterType::CORE);
  cut_core->setWidth(200);
  cut_core->setHeight(1000);
  odb::dbBox::create(cut_core, v(1), 50, 50, 150, 150);
  cut_core->setFrozen();
  auto* u_cut_core = odb::dbInst::create(block(), cut_core, "u_cut_core");
  u_cut_core->setLocation(6400, 3000);
  u_cut_core->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  // 4) Pad cell (PLACED -> included via detailed obs with include_pins=true,
  //    including embedded via pin and blanket OBS split across TWO supply nets
  //    VDD + VSS plus an unconnected signal pin NC!) and all 4 pad corner
  //    types (ENDCAP_TOPLEFT/TOPRIGHT/BOTTOMLEFT/BOTTOMRIGHT, PLACED ->
  //    included) and stdcell ENDCAP_PRE (skipped).
  odb::dbMaster* pad_m = odb::dbMaster::create(lib(), "PAD_IO");
  pad_m->setType(odb::dbMasterType::PAD);
  pad_m->setWidth(1000);
  pad_m->setHeight(1000);
  auto* pad_vdd = odb::dbMTerm::create(
      pad_m, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* pad_mpin = odb::dbMPin::create(pad_vdd);
  odb::dbBox::create(pad_mpin, m(1), 100, 100, 500, 500);
  odb::dbBox::create(pad_mpin, vias_[0], 300, 300);  // embedded tech via pin
  auto* pad_vss = odb::dbMTerm::create(
      pad_m, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  odb::dbBox::create(odb::dbMPin::create(pad_vss), m(1), 100, 600, 500, 900);
  auto* pad_unconn = odb::dbMTerm::create(
      pad_m, "NC", odb::dbIoType::INOUT, odb::dbSigType::SIGNAL);
  odb::dbBox::create(odb::dbMPin::create(pad_unconn), m(1), 600, 600, 800, 800);
  odb::dbBox::create(pad_m, m(1), 0, 0, 1000, 1000);  // blanket OBS over pins
  pad_m->setFrozen();
  auto* u_pad = odb::dbInst::create(block(), pad_m, "u_pad");
  u_pad->findITerm("VDD")->connect(vdd_);
  u_pad->findITerm("VSS")->connect(vss_);
  u_pad->setLocation(0, 8000);
  u_pad->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbMaster* corner_m = odb::dbMaster::create(lib(), "CORNER");
  corner_m->setType(odb::dbMasterType::ENDCAP_TOPLEFT);
  corner_m->setWidth(1000);
  corner_m->setHeight(1000);
  odb::dbBox::create(corner_m, m(2), 0, 0, 1000, 1000);
  corner_m->setFrozen();
  auto* u_corner = odb::dbInst::create(block(), corner_m, "u_corner");
  u_corner->setLocation(0, 19000);
  u_corner->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  for (auto [name, mtype, cx, cy] :
       std::vector<std::tuple<const char*, odb::dbMasterType, int, int>>{
           {"CORNER_TR", odb::dbMasterType::ENDCAP_TOPRIGHT, 19000, 19000},
           {"CORNER_BL", odb::dbMasterType::ENDCAP_BOTTOMLEFT, 0, 0},
           {"CORNER_BR", odb::dbMasterType::ENDCAP_BOTTOMRIGHT, 19000, 0},
       }) {
    auto* cm = odb::dbMaster::create(lib(), name);
    cm->setType(mtype);
    cm->setWidth(1000);
    cm->setHeight(1000);
    odb::dbBox::create(cm, m(2), 0, 0, 1000, 1000);
    cm->setFrozen();
    auto* ci = odb::dbInst::create(block(), cm, name);
    ci->setLocation(cx, cy);
    ci->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  odb::dbMaster* ec_pre = odb::dbMaster::create(lib(), "ENDCAP_PRE_M");
  ec_pre->setType(odb::dbMasterType::ENDCAP_PRE);
  ec_pre->setWidth(200);
  ec_pre->setHeight(1000);
  ec_pre->setFrozen();
  auto* u_ec_pre = odb::dbInst::create(block(), ec_pre, "u_ec_pre");
  u_ec_pre->setLocation(6000, 3000);
  u_ec_pre->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // 5) BLOCK macro: one FIXED included, one in skip_insts skipped, one PLACED
  // skipped.
  makeMacroInst("M_OBS", "m_inc", 8000, 8000, 2000, 2000, m(3));
  odb::dbInst* m_skip
      = makeMacroInst("M_OBS", "m_skip", 12000, 8000, 2000, 2000, m(3));
  odb::dbInst* m_pl
      = makeMacroInst("M_OBS", "m_pl", 15000, 8000, 2000, 2000, m(3));
  m_pl->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // 6) dbBTerms: one on skipped net (vdd_), one on signal net with fixed &
  //    placed bpins.
  odb::dbNet* sig = odb::dbNet::create(block(), "sig");
  odb::dbBTerm* bt_skip = odb::dbBTerm::create(vdd_, "VDD_BT");
  auto* bp_skip = odb::dbBPin::create(bt_skip);
  odb::dbBox::create(bp_skip, m(3), 100, 100, 200, 200);
  bp_skip->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  odb::dbBTerm* bt_sig = odb::dbBTerm::create(sig, "SIG_BT");
  auto* bp_sig_pl = odb::dbBPin::create(bt_sig);
  odb::dbBox::create(bp_sig_pl, m(3), 500, 100, 600, 200);
  bp_sig_pl->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  auto* bp_sig_fx = odb::dbBPin::create(bt_sig);
  odb::dbBox::create(bp_sig_fx, m(3), 700, 100, 800, 200);
  bp_sig_fx->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  ShapeVectorMap obs;
  Grid::makeInitialObstructions(block(), obs, {m_skip}, {vdd_}, getLogger());

  // Verify ob_sp was bloated by 50 -> [950..1250], ob_sys has isDieAbsence,
  // and m_inc + u_pad + u_tap_fixed + u_corner + bp_sig_fx all contributed,
  // while slot/fill obs, signal stdcell, placed tapcell, skipped/placed macros,
  // and skipped/placed bpins were all EXCLUDED.
  bool found_bloated = false;
  bool found_die_absence = false;
  bool found_pad_vdd = false;
  bool found_pad_vss = false;
  bool found_pad_nc_netless = false;
  bool found_tap_split_obs = false;
  bool found_filler_obs = false;
  bool found_bp_sig_fx = false;
  int corner_obs_count = 0;
  for (const auto& s : obs[m(1)]) {
    const odb::Rect& r = s->getRect();
    if (r == odb::Rect(950, 950, 1250, 1250)) {
      found_bloated = true;
    }
    if (s->shapeType() == Shape::kPadObs && s->getNet() == vdd_
        && r == odb::Rect(100, 8100, 500, 8500)) {
      found_pad_vdd = true;
    }
    if (s->shapeType() == Shape::kPadObs && s->getNet() == vss_
        && r == odb::Rect(100, 8600, 500, 8900)) {
      found_pad_vss = true;
    }
    if (s->shapeType() == Shape::kPadObs && s->getNet() == nullptr
        && r.overlaps(odb::Rect(600, 8600, 800, 8800))) {
      found_pad_nc_netless = true;
    }
    // u_tap_fixed (include_pins=false): supply pin [4000..4400, 3000..3200]
    // subtracted from M1 OBS [4000..4400, 3000..3800] -> [4000..4400,
    // 3200..3800].
    if (r == odb::Rect(4000, 3200, 4400, 3800) && s->getNet() == nullptr) {
      found_tap_split_obs = true;
    }
    EXPECT_FALSE(r.overlaps(odb::Rect(4000, 3000, 4400, 3200)))
        << "u_tap_fixed supply pin region must be subtracted from OBS";
    if (r == odb::Rect(5600, 3200, 5800, 3800)) {
      found_filler_obs = true;
    }
    EXPECT_FALSE(r.overlaps(odb::Rect(100, 100, 200, 200))) << "ob_slot leaked";
    EXPECT_FALSE(r.overlaps(odb::Rect(300, 100, 400, 200))) << "ob_fill leaked";
    EXPECT_FALSE(r.overlaps(odb::Rect(3000, 3000, 3400, 4000)))
        << "u_inv leaked";
    EXPECT_FALSE(r.overlaps(odb::Rect(5000, 3000, 5400, 4000)))
        << "u_tap_placed leaked";
  }
  for (const auto& s : obs[m(2)]) {
    if (s->getRect() == odb::Rect(2000, 2000, 2400, 2400)) {
      // Non-vacuous isDieAbsence check: even with a non-zero halo argument,
      // getRectWithLargestObstructionHalo returns the unbloated rect!
      EXPECT_EQ(s->getRectWithLargestObstructionHalo({100, 100, 100, 100}),
                s->getRect());
      found_die_absence = true;
    }
    if (s->getRect() == odb::Rect(0, 19000, 1000, 20000)
        || s->getRect() == odb::Rect(19000, 19000, 20000, 20000)
        || s->getRect() == odb::Rect(0, 0, 1000, 1000)
        || s->getRect() == odb::Rect(19000, 0, 20000, 1000)) {
      ++corner_obs_count;
    }
  }
  // Cut-only CORE cell on V1 and cut-layer dbObstruction on V2.
  EXPECT_EQ(obs[v(1)].size(), 2u);  // u_pad embedded via pin + u_cut_core
  ASSERT_EQ(obs[v(2)].size(), 1u);
  EXPECT_EQ(obs[v(2)][0]->getRect(), odb::Rect(9000, 9000, 9200, 9200));

  for (const auto& s : obs[m(3)]) {
    const odb::Rect& r = s->getRect();
    if (r == odb::Rect(700, 100, 800, 200)) {
      // Fixed dbBTerm bpin must have its obstruction bloated by M3 spacing 100.
      EXPECT_EQ(s->getObstruction(), odb::Rect(600, 0, 900, 300));
      found_bp_sig_fx = true;
    }
    EXPECT_FALSE(r.overlaps(odb::Rect(100, 100, 200, 200))) << "bp_skip leaked";
    EXPECT_FALSE(r.overlaps(odb::Rect(500, 100, 600, 200)))
        << "bp_sig_pl leaked";
    EXPECT_FALSE(r.overlaps(odb::Rect(12000, 8000, 14000, 10000)))
        << "m_skip leaked";
    EXPECT_FALSE(r.overlaps(odb::Rect(15000, 8000, 17000, 10000)))
        << "m_pl leaked";
  }
  EXPECT_TRUE(found_bloated);
  EXPECT_TRUE(found_die_absence);
  EXPECT_TRUE(found_pad_vdd);
  EXPECT_TRUE(found_pad_vss);
  EXPECT_TRUE(found_pad_nc_netless);
  EXPECT_TRUE(found_tap_split_obs);
  EXPECT_TRUE(found_filler_obs);
  EXPECT_EQ(corner_obs_count, 4);
  EXPECT_TRUE(found_bp_sig_fx);

  // Verify the cut-layer dbObstruction on V2 actually blocks an M2->M3 via
  // during Grid::makeVias while an unobstructed crossing succeeds!
  {
    TestGrid vg(domain_.get(), "ViaCutObs", true, {});
    auto sv2 = std::make_unique<SeededStrap>(&vg, m(2), 200);
    sv2->addSeed(vdd_, odb::Rect(9000, 5000, 9200, 15000));
    auto sv3 = std::make_unique<SeededStrap>(&vg, m(3), 200);
    sv3->addSeed(vdd_, odb::Rect(5000, 9000, 15000, 9200));    // blocked by V2
    sv3->addSeed(vdd_, odb::Rect(5000, 12000, 15000, 12200));  // clear
    vg.addStrap(std::move(sv2));
    vg.addStrap(std::move(sv3));
    vg.addConnect(std::make_unique<Connect>(&vg, m(2), m(3)));
    Shape::ObstructionTreeMap cut_obs;
    cut_obs[v(2)].insert(obs[v(2)][0]);
    vg.makeShapes({}, cut_obs);
    std::vector<ViaPtr> vlist;
    vg.getVias(vlist);
    ASSERT_EQ(vlist.size(), 1u);
    EXPECT_EQ(vlist[0]->getArea(), odb::Rect(9000, 12000, 9200, 12200));
  }

  // makeInitialShapes collects existing dbSWire boxes.
  odb::dbSWire* sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      sw, m(4), 2000, 2000, 18000, 2400, odb::dbWireShapeType::STRIPE);
  ShapeVectorMap init_shapes;
  Grid::makeInitialShapes(block(), init_shapes, getLogger());
  EXPECT_EQ(init_shapes[m(4)].size(), 1u);
}

// -------- CoreGrid specifics: cleanupShapes, followpin overhang, region obs,
// direct connect --------

TEST_F(TestGridSuite, CoreGridFollowPinOverhangRegionObsAndCleanupShapes)
{
  // Named region domain so CoreGrid::getGridLevelObstructions emits obs.
  odb::dbRegion* reg = odb::dbRegion::create(block(), "R_CORE");
  odb::dbBox::create(reg, 2000, 2000, 18000, 18000);
  VoltageDomain reg_dom(
      pdngen_.get(), "RegDom", block(), vdd_, vss_, {}, reg, getLogger());
  addCoreRow("R0", 2000, 2000, 16000, 1000);
  addCoreRow("R1", 2000, 3000, 16000, 1000);

  CoreGrid grid(&reg_dom, "RegCore", true, {});
  grid.addStrap(std::make_unique<FollowPins>(&grid, m(1), 200));
  // Followpin overhang is at least width/2 = 100.
  EXPECT_GE(grid.getFollowPinOverhang(), 100);
  EXPECT_EQ(grid.getDomainBoundary().yMin(),
            2000 - grid.getFollowPinOverhang());
  EXPECT_EQ(grid.getDomainBoundaryRegion().getEnclosingRect(),
            grid.getDomainBoundary());

  auto ring = std::make_unique<Rings>(
      &grid,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 400, .spacing = 200});
  ring->setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
  grid.addRing(std::move(ring));
  grid.addConnect(std::make_unique<Connect>(&grid, m(1), m(3)));

  ShapeVectorMap grid_obs;
  grid.getGridLevelObstructions(grid_obs);
  EXPECT_FALSE(grid_obs[m(1)].empty());
  EXPECT_FALSE(
      grid_obs[m(2)].empty());  // intermediate routing layer from M1->M3
  EXPECT_FALSE(grid_obs[m(3)].empty());  // ring layer
  EXPECT_FALSE(grid_obs[m(4)].empty());  // ring layer

  // Fixed macro with M3 OBS spanning [6000..10000, 6000..10000]:
  // cleanupShapes removes a CoreGrid M3 shape wholly inside [6000..10000] while
  // keeping one outside it.
  odb::dbMaster* macro = odb::dbMaster::create(lib(), "M_CLEAN");
  macro->setType(odb::dbMasterType::BLOCK);
  macro->setWidth(4000);
  macro->setHeight(4000);
  odb::dbBox::create(macro, m(3), 0, 0, 4000, 4000);
  macro->setFrozen();
  auto* inst = odb::dbInst::create(block(), macro, "u_clean");
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  CoreGrid cg(domain_.get(), "CleanCore", true, {});
  auto strap = std::make_unique<SeededStrap>(&cg, m(3), 200);
  strap->addSeed(
      vdd_, odb::Rect(7000, 7000, 9000, 7200));  // wholly inside -> removed
  strap->addSeed(vdd_, odb::Rect(12000, 7000, 14000, 7200));  // outside -> kept
  cg.addStrap(std::move(strap));
  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(2000, 80, 200);
  odb::dbTrackGrid::create(block(), m(3))->addGridPatternY(2000, 80, 200);
  cg.makeShapes({}, {});

  ASSERT_EQ(cg.getShapes()[m(3)].size(), 1u);
  EXPECT_EQ((*cg.getShapes()[m(3)].begin())->getRect(),
            odb::Rect(12000, 7000, 14000, 7200));
}

TEST_F(TestGridSuite, CoreGridSetupDirectConnectConnectsPlacedPads)
{
  // Create a pad on west edge with an M3 VDD pin and a ring on M3/M4.
  odb::dbMaster* pad = odb::dbMaster::create(lib(), "IO_VDD");
  pad->setType(odb::dbMasterType::PAD);
  pad->setWidth(1000);
  pad->setHeight(1000);
  auto* term = odb::dbMTerm::create(
      pad, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  // Pin reaches east (core-facing) edge x=1000 so getPinsFacingCore() finds it.
  odb::dbBox::create(odb::dbMPin::create(term), m(3), 100, 400, 1000, 600);
  pad->setFrozen();

  auto* p_placed = odb::dbInst::create(block(), pad, "p_west");
  p_placed->findITerm("VDD")->connect(vdd_);
  p_placed->setLocation(0, 8000);
  p_placed->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  auto* p_unplaced = odb::dbInst::create(block(), pad, "p_unplaced");
  p_unplaced->findITerm("VDD")->connect(vdd_);
  p_unplaced->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);

  CoreGrid cg(domain_.get(), "CorePad", true, {});
  auto ring = std::make_unique<Rings>(
      &cg,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 400, .spacing = 200});
  ring->setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
  cg.addRing(std::move(ring));
  cg.addConnect(std::make_unique<Connect>(&cg, m(3), m(4)));

  cg.setupDirectConnect({m(3)});
  EXPECT_THAT(cg.getInstances(), UnorderedElementsAre(p_placed));
}

// -------- InstanceGrid: halos, boundaries, checkHalo/suggestHalo, checkSetup
// --------

TEST_F(TestGridSuite, InstanceGridDefHardSoftHaloBoundariesAndValidation)
{
  odb::dbInst* inst = makeMacroInst(
      "M_HALO", "u_halo", 6000, 6000, 2000, 2000, m(3), odb::dbOrientType::MY);
  // Hard DEF halo (100, 200, 300, 400) -> InstanceGrid ctor reads transformed
  // halo.
  odb::dbBox::create(inst, 100, 200, 300, 400);

  InstanceGrid ig(domain_.get(), "MacroGrid", true, inst, {});
  // Hard DEF halo (100, 200, 300, 400) on MY-flipped [6000..8000, 6000..8000]:
  // MY swaps left/right -> halo becomes {300, 200, 100, 400}, so grid area is
  // [5700, 5800, 8100, 8400].
  EXPECT_EQ(ig.getGridArea(), odb::Rect(5700, 5800, 8100, 8400));
  EXPECT_EQ(ig.type(), Grid::kInstance);
  EXPECT_EQ(ig.getLongName(), "MacroGrid - u_halo");
  EXPECT_EQ(ig.getInstance(), inst);
  EXPECT_THAT(ig.getInstances(), UnorderedElementsAre(inst));
  EXPECT_THAT(ig.getObstructionExemptInstances(), UnorderedElementsAre(inst));
  EXPECT_EQ(ig.getOrientation(), odb::dbOrientType::MY);
  EXPECT_TRUE(ig.mirrorsX());
  EXPECT_FALSE(ig.mirrorsY());
  EXPECT_TRUE(ig.isValid());
  ig.setReplaceable(true);
  EXPECT_TRUE(ig.isReplaceable());

  // Default grid_to_boundary_ == false uses supply-pin bounding box;
  // grid_to_boundary_ == true uses full instance bbox.
  EXPECT_NE(ig.getDomainBoundary(), ig.getDomainArea());
  EXPECT_EQ(ig.getGridBoundary(), ig.getDomainBoundary());
  EXPECT_EQ(ig.getGridBoundaryRegion().getEnclosingRect(),
            ig.getDomainBoundaryRegion().getEnclosingRect());
  ig.setGridToBoundary(true);
  EXPECT_EQ(ig.getDomainBoundary(), ig.getDomainArea());

  // Grid-level obstructions include halo-bloated region + instance obs.
  auto s3 = std::make_unique<SeededStrap>(&ig, m(3), 200);
  ig.addStrap(std::move(s3));
  ShapeVectorMap gobs;
  ig.getGridLevelObstructions(gobs);
  EXPECT_FALSE(gobs[m(3)].empty());

  const std::string rpt = captureLog([&] { ig.report(); });
  EXPECT_THAT(rpt, HasSubstr("Orientation: MY"));
  EXPECT_THAT(rpt, HasSubstr("Halo:"));
  EXPECT_THAT(rpt, HasSubstr("Left: 0.3000"));
  EXPECT_THAT(rpt, HasSubstr("Bottom: 0.2000"));
  EXPECT_THAT(rpt, HasSubstr("Right: 0.1000"));
  EXPECT_THAT(rpt, HasSubstr("Top: 0.4000"));

  // Explicit addHalo overrides the DEF hard halo (remapped through MY).
  ig.addHalo({.left = 50, .bottom = 150, .right = 250, .top = 350});
  EXPECT_EQ(ig.getGridArea(), odb::Rect(5750, 5850, 8050, 8350));

  // Negative halo shrinks getGridArea() (rect_is_min=false), while
  // getInstanceObstructions() clamps to the raw box (rect_is_min=true).
  ig.addHalo({.left = -100, .bottom = -100, .right = -100, .top = -100});
  EXPECT_EQ(ig.getGridArea(), odb::Rect(6100, 6100, 7900, 7900));

  // Soft DEF halo (is_soft=true) MUST be ignored by InstanceGrid!
  odb::dbInst* soft_inst = makeMacroInst("M_HALO",
                                         "u_soft_halo",
                                         10000,
                                         10000,
                                         2000,
                                         2000,
                                         m(3),
                                         odb::dbOrientType::R0);
  soft_inst->setHalo(500, 500, 500, 500, /*is_soft=*/true);
  addCoreRow("R_SOFT_NEAR", 12100, 10500, 1000, 1000);
  InstanceGrid ig_soft(domain_.get(), "SoftHalo", true, soft_inst, {});
  EXPECT_EQ(ig_soft.getGridArea(), odb::Rect(10000, 10000, 12000, 12000));
  EXPECT_NO_THROW(ig_soft.checkSetup());
  // Soft DEF halo + explicit addHalo uses the explicit halo.
  ig_soft.addHalo({.left = 50, .bottom = 60, .right = 70, .top = 80});
  EXPECT_EQ(ig_soft.getGridArea(), odb::Rect(9950, 9940, 12070, 12080));

  // Hard DEF halo verified across all remaining orientations (R90, R270, MX,
  // R180, MXR90, MYR90): dbInst::getTransformedHalo() must match EdgeSpec.
  const EdgeSpec def_h{.left = 100, .bottom = 200, .right = 300, .top = 400};
  for (odb::dbOrientType orient : {
           odb::dbOrientType::R90,
           odb::dbOrientType::R270,
           odb::dbOrientType::MX,
           odb::dbOrientType::R180,
           odb::dbOrientType::MXR90,
           odb::dbOrientType::MYR90,
       }) {
    odb::dbInst* oi
        = makeMacroInst("M_HALO",
                        (std::string("u_def_") + orient.getString()).c_str(),
                        4000,
                        4000,
                        2000,
                        2000,
                        m(3),
                        orient);
    odb::dbBox::create(oi, def_h.left, def_h.bottom, def_h.right, def_h.top);
    InstanceGrid ig_o(domain_.get(), "DefOrient", true, oi, {});
    const EdgeSpec exp = def_h.transform(orient);
    EXPECT_EQ(ig_o.getGridArea(),
              odb::Rect(4000 - exp.left,
                        4000 - exp.bottom,
                        6000 + exp.right,
                        6000 + exp.top))
        << "orient=" << orient.getString();
    odb::dbInst::destroy(oi);
  }

  // Unconnected macro with iterms -> isValid() == false + PDN-0231 warning.
  odb::dbInst* unconn = makeMacroInst("M_HALO",
                                      "u_unconn",
                                      10000,
                                      6000,
                                      2000,
                                      2000,
                                      m(3),
                                      odb::dbOrientType::R0,
                                      false);
  InstanceGrid ig_unconn(domain_.get(), "Unconn", true, unconn, {});
  const std::string warn_log
      = captureLog([&] { EXPECT_FALSE(ig_unconn.isValid()); });
  EXPECT_THAT(warn_log, HasSubstr("PDN-0231"));

  // Unconnected macro with NO iterms -> isValid() == false without warning.
  odb::dbMaster* no_pins = tst::makeMaster(
      lib(), "M_NOPINS", 1000, 1000, {}, odb::dbMasterType::BLOCK);
  odb::dbInst* u_nopins = odb::dbInst::create(block(), no_pins, "u_nopins");
  u_nopins->setLocation(14000, 6000);
  u_nopins->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  InstanceGrid ig_nopins(domain_.get(), "NoPins", true, u_nopins, {});
  const std::string no_warn_log
      = captureLog([&] { EXPECT_FALSE(ig_nopins.isValid()); });
  EXPECT_THAT(no_warn_log, Not(HasSubstr("PDN-0231")));
}

TEST_F(TestGridSuite,
       InstanceGridCheckHaloSuggestsReductionAcrossAllSidesAndCorners)
{
  // Macro [8000..10000, 8000..10000] rotated R90.
  odb::dbInst* inst = makeMacroInst("M_CHKHALO",
                                    "u_chkhalo",
                                    8000,
                                    8000,
                                    2000,
                                    2000,
                                    m(3),
                                    odb::dbOrientType::R90);

  // Place rows on all 4 sides and at corners outside the macro:
  // - Left row [6000..7500, 8500..9500] (500 gap)
  // - Right row [10600..12000, 8500..9500] (600 gap)
  // - Below row [8500..9500, 6000..7700] (300 gap)
  // - Above row [8500..9500, 10400..11400] (400 gap)
  // - Corner row top-right [10200..11200, 10350..11350] (x_gap=200, y_gap=350
  //   -> retracts top 400->350 since 600-200=400 > 400-350=50)
  // - Corner row bottom-left [6500..7600, 6500..7800] (x_gap=400, y_gap=200
  //   -> retracts left 500->400 since 500-400=100 <= 300-200=100)
  // - Row overlapping macro itself [8500..9500, 8500..9500] (must be ignored!)
  // Placed-frame suggestion: {left=400, bottom=300, right=600, top=350}.
  addCoreRow("R_LEFT", 6000, 8500, 1500, 1000);
  addCoreRow("R_RIGHT", 10600, 8500, 1400, 1000);
  addCoreRow("R_BELOW", 8500, 6000, 1000, 1700);
  addCoreRow("R_ABOVE", 8500, 10400, 1000, 1000);
  addCoreRow("R_CORNER_TR", 10200, 10350, 1000, 1000);
  addCoreRow("R_CORNER_BL", 6500, 6500, 1100, 1300);
  addCoreRow("R_INSIDE", 8500, 8500, 1000, 1000);

  InstanceGrid ig(domain_.get(), "HaloErr", true, inst, {});
  // Zero halo passes checkSetup().
  EXPECT_NO_THROW(ig.checkSetup());

  // Large halo (1000 on every side) intrudes into all 6 outside rows (R_INSIDE
  // ignored -> "and 5 other row(s)"). Under R90, untransform(R90) =
  // transform(R270) maps placed {400, 300, 600, 350} -> master {300, 600, 350,
  // 400} = "0.3000 0.6000 0.3500 0.4000"!
  ig.addHalo({.left = 1000, .bottom = 1000, .right = 1000, .top = 1000});
  const std::string err_r90
      = captureLog([&] { EXPECT_LOGGER_ERROR(ig.checkSetup(), "PDN-0008"); });
  EXPECT_THAT(err_r90, HasSubstr("and 5 other row(s)"));
  EXPECT_THAT(err_r90, HasSubstr("0.3000 0.6000 0.3500 0.4000"));

  // Under R270 (the inverse quarter turn!), untransform(R270) = transform(R90)
  // maps placed {400, 300, 600, 350} -> master {350, 400, 300, 600} =
  // "0.3500 0.4000 0.3000 0.6000" (proves R90 vs R270 are not swapped!).
  odb::dbInst* inst270 = makeMacroInst("M_CHKHALO",
                                       "u_chkhalo270",
                                       8000,
                                       8000,
                                       2000,
                                       2000,
                                       m(3),
                                       odb::dbOrientType::R270);
  InstanceGrid ig270(domain_.get(), "HaloErr270", true, inst270, {});
  ig270.addHalo({.left = 1000, .bottom = 1000, .right = 1000, .top = 1000});
  const std::string err_r270 = captureLog(
      [&] { EXPECT_LOGGER_ERROR(ig270.checkSetup(), "PDN-0008"); });
  EXPECT_THAT(err_r270, HasSubstr("0.3500 0.4000 0.3000 0.6000"));
  odb::dbInst::destroy(inst270);

  // Small halo (100) clears every outside row -> passes.
  ig.addHalo({.left = 100, .bottom = 100, .right = 100, .top = 100});
  EXPECT_NO_THROW(ig.checkSetup());

  // COVER macro with large halo overlapping rows MUST NOT error PDN-0008
  // (isCover() early return in checkHalo()).
  odb::dbMaster* cov_m = odb::dbMaster::create(lib(), "COV_HALO");
  cov_m->setType(odb::dbMasterType::COVER);
  cov_m->setWidth(2000);
  cov_m->setHeight(2000);
  auto* cm_vdd = odb::dbMTerm::create(
      cov_m, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(cm_vdd), m(3), 0, 0, 2000, 2000);
  cov_m->setFrozen();
  auto* u_cov = odb::dbInst::create(block(), cov_m, "u_cov_halo");
  u_cov->setLocation(8000, 8000);
  u_cov->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  u_cov->findITerm("VDD")->connect(vdd_);
  InstanceGrid ig_cov(domain_.get(), "CovHalo", true, u_cov, {});
  ig_cov.addHalo({.left = 1000, .bottom = 1000, .right = 1000, .top = 1000});
  EXPECT_NO_THROW(ig_cov.checkSetup());

  // L-shaped OVERLAP polygon macro in checkHalo(): a row sitting inside the
  // macro's notch (inside bbox, outside outline + halo) must NOT error, while
  // increasing halo into that notch row MUST error PDN-0008!
  for (auto* r : block()->getRows()) {
    odb::dbRow::destroy(r);
  }
  odb::dbTechLayer* overlap_l = tech()->findLayer("OVERLAP");
  if (overlap_l == nullptr) {
    overlap_l = odb::dbTechLayer::create(
        tech(), "OVERLAP", odb::dbTechLayerType::OVERLAP);
  }
  odb::dbMaster* lmac = odb::dbMaster::create(lib(), "L_CHKHALO");
  lmac->setType(odb::dbMasterType::BLOCK);
  lmac->setWidth(6000);
  lmac->setHeight(6000);
  auto* lm_vdd = odb::dbMTerm::create(
      lmac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(lm_vdd), m(3), 500, 500, 2500, 2500);
  // L-shape: bottom [0..6000, 0..2000], left [0..2000, 2000..6000].
  // Notch is [2000..6000, 2000..6000].
  odb::dbBox::create(lmac, overlap_l, 0, 0, 6000, 2000);
  odb::dbBox::create(lmac, overlap_l, 0, 2000, 2000, 6000);
  lmac->setFrozen();
  auto* u_lmac = odb::dbInst::create(block(), lmac, "u_lmac_halo");
  u_lmac->setLocation(4000, 4000);
  u_lmac->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  u_lmac->findITerm("VDD")->connect(vdd_);

  // Row inside the notch at [7000..9000, 7000..8000] (1000 gap from inner
  // walls x=6000 and y=6000).
  addCoreRow("R_NOTCH", 7000, 7000, 2000, 1000);
  InstanceGrid ig_l(domain_.get(), "LHalo", true, u_lmac, {});
  ig_l.addHalo({.left = 500, .bottom = 500, .right = 500, .top = 500});
  EXPECT_NO_THROW(ig_l.checkSetup());
  ig_l.addHalo({.left = 1500, .bottom = 1500, .right = 1500, .top = 1500});
  EXPECT_LOGGER_ERROR(ig_l.checkSetup(), "PDN-0008");
}

TEST_F(TestGridSuite,
       InstanceGridObstructionsAsymmetricHaloDirectionalPinsAndPolygonBoundary)
{
  // Create a 2000x1000 BLOCK macro with:
  // - M1 (H, spacing=100) OBS [200..800, 100..400]
  // - M1 (H) VDD pin [1000..1400, 200..300]
  // - M2 (V, spacing=100) VSS pin [1500..1600, 200..700]
  // - NONE-dir routing layer M_ND (spacing=100) VDD pin [1700..1800, 200..300]
  // - Signal pin SIG [0..100, 0..100] (must be ignored by getDomainBoundary!)
  odb::dbTechLayer* m_nd
      = odb::dbTechLayer::create(tech(), "M_ND", odb::dbTechLayerType::ROUTING);
  m_nd->setDirection(odb::dbTechLayerDir::NONE);
  m_nd->setWidth(100);
  m_nd->setMinWidth(100);
  m_nd->setSpacing(100);

  odb::dbMaster* mac = odb::dbMaster::create(lib(), "MAC_OBS_GEO");
  mac->setType(odb::dbMasterType::BLOCK);
  mac->setWidth(2000);
  mac->setHeight(1000);
  auto* mt_vdd = odb::dbMTerm::create(
      mac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* mp_vdd = odb::dbMPin::create(mt_vdd);
  odb::dbBox::create(mp_vdd, m(1), 1000, 200, 1400, 300);
  odb::dbBox::create(mp_vdd, m_nd, 1700, 200, 1800, 300);
  auto* mt_vss = odb::dbMTerm::create(
      mac, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  odb::dbBox::create(odb::dbMPin::create(mt_vss), m(2), 1500, 200, 1600, 700);
  auto* mt_sig = odb::dbMTerm::create(
      mac, "SIG", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbBox::create(odb::dbMPin::create(mt_sig), m(1), 0, 0, 100, 100);
  odb::dbBox::create(mac, m(1), 200, 100, 800, 400);  // M1 OBS
  mac->setFrozen();

  // Place rotated R90 at (5000, 5000) -> occupies [5000..6000, 5000..7000].
  // For R90 at (5000,5000), master (x,y) -> (5000 + (1000 - y), 5000 + x):
  // - M1 OBS [200..800, 100..400] -> [5600..5900, 5200..5800]
  // - M1 VDD pin [1000..1400, 200..300] -> [5700..5800, 6000..6400]
  // - M2 VSS pin [1500..1600, 200..700] -> [5300..5800, 6500..6600]
  // - M_ND VDD pin [1700..1800, 200..300] -> [5700..5800, 6700..6800]
  odb::dbInst* inst = odb::dbInst::create(block(), mac, "u_obs_geo");
  inst->setOrient(odb::dbOrientType::R90);
  inst->setLocation(5000, 5000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  inst->findITerm("VDD")->connect(vdd_);
  inst->findITerm("VSS")->connect(vss_);

  // pg_pins_to_boundary == false uses transformed supply-pin bbox ONLY
  // (ignoring SIG at master [0..100, 0..100] -> [5900..6000, 5000..5100]):
  // union of supply pins is [5300..5800, 6000..6800].
  InstanceGrid ig(domain_.get(), "ObsGeo", true, inst, {});
  EXPECT_EQ(ig.getDomainBoundary(), odb::Rect(5300, 6000, 5800, 6800));
  ig.setGridToBoundary(true);
  EXPECT_EQ(ig.getDomainBoundary(), odb::Rect(5000, 5000, 6000, 7000));

  // Asymmetric placed-frame halo {left=50, bottom=300, right=250, top=40}
  // where M1/M2/M_ND spacing = 100:
  // - M1 OBS [5600..5900, 5200..5800] merges max(spacing=100, halo):
  //   left=100, bottom=300, right=250, top=100 -> [5500, 4900, 6150, 5900].
  // - M1 (H) pin [5700..5800, 6000..6400]: generateObstruction bloats by 100 ->
  //   [5600..5900, 5900..6500], then directional applyHalo (horiz=true,
  //   vert=false) adds left=50, right=250 -> [5550, 5900, 6150, 6500].
  // - M2 (V) pin [5300..5800, 6500..6600]: generateObstruction bloats by 100 ->
  //   [5200..5900, 6400..6700], then directional applyHalo (horiz=false,
  //   vert=true) adds bottom=300, top=40 -> [5200, 6100, 5900, 6740].
  // - M_ND (NONE) pin [5700..5800, 6700..6800]: generateObstruction bloats by
  //   100 -> [5600..5900, 6600..6900], directional applyHalo adds neither ->
  //   stays [5600, 6600, 5900, 6900].
  // - M1 (H) SIG pin [5900..6000, 5000..5100]: bloated by spacing 100 ->
  //   [5800..6100, 4900..5200], then H halo adds left=50, right=250 ->
  //   [5750, 4900, 6350, 5200].
  const InstanceGrid::Halo placed_halo{
      .left = 50,
      .bottom = 300,
      .right = 250,
      .top = 40,
  };
  ShapeVectorMap iobs
      = InstanceGrid::getInstanceObstructions(inst, placed_halo);
  ASSERT_EQ(iobs[m(1)].size(), 3u);
  EXPECT_THAT(std::vector<odb::Rect>({iobs[m(1)][0]->getRect(),
                                      iobs[m(1)][1]->getRect(),
                                      iobs[m(1)][2]->getRect()}),
              UnorderedElementsAre(odb::Rect(5500, 4900, 6150, 5900),
                                   odb::Rect(5550, 5900, 6150, 6500),
                                   odb::Rect(5750, 4900, 6350, 5200)));
  ASSERT_EQ(iobs[m(2)].size(), 1u);
  EXPECT_EQ(iobs[m(2)][0]->getRect(), odb::Rect(5200, 6100, 5900, 6740));
  ASSERT_EQ(iobs[m_nd].size(), 1u);
  EXPECT_EQ(iobs[m_nd][0]->getRect(), odb::Rect(5600, 6600, 5900, 6900));

  // Negative halo in getInstanceObstructions clamps (rect_is_min=true) so M1
  // OBS stays at least spacing-bloated [5500, 5100, 6000, 5900], never shrunk.
  ShapeVectorMap neg_obs = InstanceGrid::getInstanceObstructions(
      inst, {.left = -500, .bottom = -500, .right = -500, .top = -500});
  bool found_clamped_obs = false;
  for (const auto& s : neg_obs[m(1)]) {
    if (s->getRect() == odb::Rect(5500, 5100, 6000, 5900)) {
      found_clamped_obs = true;
    }
  }
  EXPECT_TRUE(found_clamped_obs);

  // Verify InstanceGrid::getGridLevelObstructions emits GridObsShape owning
  // `ig` for strap layer bloated to getGridRegion() AND ring layer bloated to
  // ring reach AND wrapped instance OBS.
  // Master-frame halo {300, 250, 40, 50} transforms under R90 to placed_halo
  // {50, 300, 250, 40}.
  ig.addHalo({.left = 300, .bottom = 250, .right = 40, .top = 50});
  auto s3 = std::make_unique<SeededStrap>(&ig, m(3), 200);
  ig.addStrap(std::move(s3));
  auto r34 = std::make_unique<Rings>(
      &ig,
      Rings::Layer{.layer = m(3), .width = 200, .spacing = 100},
      Rings::Layer{.layer = m(4), .width = 200, .spacing = 100});
  r34->setOffset({.left = 100, .bottom = 100, .right = 100, .top = 100});
  ig.addRing(std::move(r34));
  ShapeVectorMap gobs;
  ig.getGridLevelObstructions(gobs);
  // Strap layer M3 contains getGridRegion() = [4950, 4700, 6250, 7040].
  bool found_grid_region_m3 = false;
  for (const auto& s : gobs[m(3)]) {
    EXPECT_EQ(s->shapeType(), Shape::kGridObs);
    if (s->getRect() == odb::Rect(4950, 4700, 6250, 7040)) {
      found_grid_region_m3 = true;
    }
  }
  EXPECT_TRUE(found_grid_region_m3);
  // Instance M1 OBS [5500, 4900, 6150, 5900] wrapped as GridObsShape on M1.
  bool found_wrapped_m1_obs = false;
  for (const auto& s : gobs[m(1)]) {
    EXPECT_EQ(s->shapeType(), Shape::kGridObs);
    if (s->getRect() == odb::Rect(5500, 4900, 6150, 5900)) {
      found_wrapped_m1_obs = true;
    }
  }
  EXPECT_TRUE(found_wrapped_m1_obs);

  // L-shaped OVERLAP polygon macro getDomainBoundaryRegion():
  // Notch is subtracted, while a supply pin overhanging a non-notch edge is
  // preserved!
  odb::dbTechLayer* overlap_l = tech()->findLayer("OVERLAP");
  if (overlap_l == nullptr) {
    overlap_l = odb::dbTechLayer::create(
        tech(), "OVERLAP", odb::dbTechLayerType::OVERLAP);
  }
  odb::dbMaster* lpoly = odb::dbMaster::create(lib(), "L_BOUNDARY");
  lpoly->setType(odb::dbMasterType::BLOCK);
  lpoly->setWidth(6000);
  lpoly->setHeight(6000);
  auto* lp_vdd = odb::dbMTerm::create(
      lpoly, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  // Pin overhangs west edge by 200 (x=-200..5500, y=500..5500).
  odb::dbBox::create(odb::dbMPin::create(lp_vdd), m(3), -200, 500, 5500, 5500);
  odb::dbBox::create(lpoly, overlap_l, 0, 0, 6000, 2000);
  odb::dbBox::create(lpoly, overlap_l, 0, 2000, 2000, 6000);
  lpoly->setFrozen();
  auto* u_lpoly = odb::dbInst::create(block(), lpoly, "u_lpoly_bnd");
  u_lpoly->setLocation(10000, 10000);
  u_lpoly->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  u_lpoly->findITerm("VDD")->connect(vdd_);

  InstanceGrid ig_lp(domain_.get(), "LPBnd", true, u_lpoly, {});
  const Region bnd_reg = ig_lp.getDomainBoundaryRegion();
  // West overhang [9800..10000, 10500..12000] IS preserved!
  EXPECT_TRUE(bnd_reg.contains(Region(odb::Rect(9800, 10500, 10000, 12000))));
  // Notch [12500..15000, 12500..15000] IS subtracted!
  EXPECT_FALSE(bnd_reg.contains(Region(odb::Rect(12500, 12500, 15000, 15000))));
}

TEST_F(TestGridSuite,
       InstanceGridCheckSetupDetectsPartialCompleteAndBacksidePinBlockage)
{
  // Frontside partial blockage (50% of VDD M2 pin covered by M3 and M4 OBS) ->
  // PDN-0007 warning.
  {
    odb::dbMaster* m_part = odb::dbMaster::create(lib(), "M_PART");
    m_part->setType(odb::dbMasterType::BLOCK);
    m_part->setWidth(2000);
    m_part->setHeight(2000);
    auto* tv = odb::dbMTerm::create(
        m_part, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    odb::dbBox::create(odb::dbMPin::create(tv), m(2), 0, 0, 1000, 1000);
    // Cut obs ignored, M3 covers 25%, M4 covers 25% -> total 50% (< 100%).
    odb::dbBox::create(m_part, v(2), 0, 0, 1000, 1000);
    odb::dbBox::create(m_part, m(3), 0, 0, 500, 500);
    odb::dbBox::create(m_part, m(4), 500, 0, 1000, 500);
    m_part->setFrozen();
    auto* inst = odb::dbInst::create(block(), m_part, "u_part");
    inst->findITerm("VDD")->connect(vdd_);
    inst->setLocation(4000, 4000);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    InstanceGrid ig(domain_.get(), "PartBlock", true, inst, {});
    const std::string log = captureLog([&] { ig.checkSetup(); });
    EXPECT_THAT(log, HasSubstr("PDN-0007"));
  }

  // Frontside complete blockage (100% of VDD M2 pin covered by M3 OBS) ->
  // PDN-0006.
  {
    odb::dbMaster* m_full = odb::dbMaster::create(lib(), "M_FULL");
    m_full->setType(odb::dbMasterType::BLOCK);
    m_full->setWidth(2000);
    m_full->setHeight(2000);
    auto* tv = odb::dbMTerm::create(
        m_full, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    odb::dbBox::create(odb::dbMPin::create(tv), m(2), 0, 0, 1000, 1000);
    odb::dbBox::create(m_full, m(3), 0, 0, 1000, 1000);
    m_full->setFrozen();
    auto* inst = odb::dbInst::create(block(), m_full, "u_full");
    inst->findITerm("VDD")->connect(vdd_);
    inst->setLocation(8000, 4000);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    InstanceGrid ig(domain_.get(), "FullBlock", true, inst, {});
    EXPECT_LOGGER_ERROR(ig.checkSetup(), "PDN-0006");
  }

  // Backside pin blockage: declare two backside layers (BM2 outermost, BM1
  // inner) in a fresh tech so BM2 has a lower layer number than BM1.
  {
    auto bdb = makeUniqueDb();
    odb::dbTech* bt = tst::makeTech(bdb.get());
    tst::makeLib(bdb.get(), bt);
    odb::dbBlock* bblk = tst::makeBlock(bdb.get(), bt);
    bblk->setDieArea(odb::Rect(0, 0, 10000, 10000));
    odb::dbTechLayer* bm2 = tst::addRoutingLayer(
        bt, "BM2", {.direction = odb::dbTechLayerDir::VERTICAL, .width = 100});
    bm2->setBackside(true);
    odb::dbTechLayer* bm1 = tst::addRoutingLayer(
        bt,
        "BM1",
        {.direction = odb::dbTechLayerDir::HORIZONTAL, .width = 100});
    bm1->setBackside(true);
    odb::dbTechLayer* fm1 = tst::addRoutingLayer(
        bt,
        "FM1",
        {.direction = odb::dbTechLayerDir::HORIZONTAL, .width = 100});

    odb::dbNet* bvdd = odb::dbNet::create(bblk, "VDD");
    bvdd->setSigType(odb::dbSigType::POWER);
    odb::dbNet* bvss = odb::dbNet::create(bblk, "VSS");
    bvss->setSigType(odb::dbSigType::GROUND);

    odb::dbLib* blib = *bdb->getLibs().begin();
    // First: frontside obs FM1 ONLY over backside pin BM1 must NOT error!
    odb::dbMaster* bm_ok = odb::dbMaster::create(blib, "M_BACK_OK");
    bm_ok->setType(odb::dbMasterType::BLOCK);
    bm_ok->setWidth(1000);
    bm_ok->setHeight(1000);
    auto* tv_ok = odb::dbMTerm::create(
        bm_ok, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    odb::dbBox::create(odb::dbMPin::create(tv_ok), bm1, 0, 0, 500, 500);
    odb::dbBox::create(bm_ok, fm1, 0, 0, 500, 500);
    bm_ok->setFrozen();

    odb::dbInst* binst_ok = odb::dbInst::create(bblk, bm_ok, "u_back_ok");
    binst_ok->findITerm("VDD")->connect(bvdd);
    binst_ok->setLocation(5000, 2000);
    binst_ok->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    PdnGen bpdn(bdb.get(), getLogger());
    VoltageDomain bdom(&bpdn, bblk, bvdd, bvss, {}, getLogger());
    InstanceGrid big_ok(&bdom, "BackGridOk", true, binst_ok, {});
    EXPECT_NO_THROW(big_ok.checkSetup());

    // Second: outermost backside layer BM2 (lower layer number than BM1) DOES
    // block BM1 -> PDN-0006.
    odb::dbMaster* bm = odb::dbMaster::create(blib, "M_BACK");
    bm->setType(odb::dbMasterType::BLOCK);
    bm->setWidth(1000);
    bm->setHeight(1000);
    auto* tv = odb::dbMTerm::create(
        bm, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    odb::dbBox::create(odb::dbMPin::create(tv), bm1, 0, 0, 500, 500);
    odb::dbBox::create(bm, bm2, 0, 0, 500, 500);
    bm->setFrozen();

    odb::dbInst* binst = odb::dbInst::create(bblk, bm, "u_back");
    binst->findITerm("VDD")->connect(bvdd);
    binst->setLocation(2000, 2000);
    binst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    InstanceGrid big(&bdom, "BackGrid", true, binst, {});
    EXPECT_LOGGER_ERROR(big.checkSetup(), "PDN-0006");
  }
}

// -------- DummyInstanceGrid, BumpGrid, and ExistingGrid --------

TEST_F(TestGridSuite, DummyInstanceGridProperties)
{
  DummyInstanceGrid dummy(domain_.get(), "Placeholder");
  EXPECT_EQ(dummy.type(), Grid::kDummy);
  EXPECT_EQ(dummy.getLongName(), "Placeholder - Dummy");
  EXPECT_TRUE(dummy.getInstances().empty());
  EXPECT_TRUE(dummy.isReplaceable());
  EXPECT_NO_THROW(dummy.checkSetup());
}

TEST_F(TestGridSuite, BumpGridChecksConnectivityNetCountAndExistingRouting)
{
  odb::dbMaster* bump_m = odb::dbMaster::create(lib(), "BUMP");
  bump_m->setType(odb::dbMasterType::COVER_BUMP);
  bump_m->setWidth(400);
  bump_m->setHeight(400);
  auto* t1 = odb::dbMTerm::create(
      bump_m, "P1", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(t1), m(4), 0, 0, 400, 400);
  auto* t2 = odb::dbMTerm::create(
      bump_m, "P2", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  odb::dbBox::create(odb::dbMPin::create(t2), m(4), 0, 0, 400, 400);
  bump_m->setFrozen();

  // 1) Unconnected bump -> isValid() == false.
  odb::dbInst* b_unconn = odb::dbInst::create(block(), bump_m, "b_unconn");
  b_unconn->setLocation(2000, 2000);
  b_unconn->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  BumpGrid bg_unconn(domain_.get(), "BumpUnconn", b_unconn);
  EXPECT_FALSE(bg_unconn.isValid());

  // 2) Connected to 2 nets -> warns PDN-0241 and returns false.
  odb::dbInst* b_multi = odb::dbInst::create(block(), bump_m, "b_multi");
  b_multi->findITerm("P1")->connect(vdd_);
  b_multi->findITerm("P2")->connect(vss_);
  b_multi->setLocation(4000, 2000);
  b_multi->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  BumpGrid bg_multi(domain_.get(), "BumpMulti", b_multi);
  const std::string log = captureLog([&] { EXPECT_FALSE(bg_multi.isValid()); });
  EXPECT_THAT(log, HasSubstr("PDN-0241"));

  // 3) Connected to 1 net (vdd_), unrouted -> isValid() == true.
  odb::dbInst* b_ok = odb::dbInst::create(block(), bump_m, "b_ok");
  b_ok->findITerm("P1")->connect(vdd_);
  b_ok->setLocation(6000, 2000);
  b_ok->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  BumpGrid bg_ok(domain_.get(), "BumpOk", b_ok);
  EXPECT_TRUE(bg_ok.isValid());

  // Add wire on M1 (different layer) and via on V1 (different layers) -> still
  // valid.
  odb::dbSWire* sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      sw, m(1), 6000, 2000, 6400, 2400, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(sw, vias_[0], 6200, 2200, odb::dbWireShapeType::STRIPE);
  EXPECT_TRUE(bg_ok.isValid());

  // Add via reaching M4 (vias_[2] is M3-V3-M4) overlapping bump pin -> routed!
  odb::dbSBox* via_m4 = odb::dbSBox::create(
      sw, vias_[2], 6200, 2200, odb::dbWireShapeType::STRIPE);
  EXPECT_FALSE(bg_ok.isValid());
  odb::dbSBox::destroy(via_m4);
  EXPECT_TRUE(bg_ok.isValid());

  // Add metal box on M4 overlapping bump pin -> routed!
  odb::dbSBox::create(
      sw, m(4), 6100, 2100, 6300, 2300, odb::dbWireShapeType::STRIPE);
  EXPECT_FALSE(bg_ok.isValid());
}

TEST_F(TestGridSuite,
       ExistingGridPopulatesDbShapesAndFixedPinsAndRejectsAdditions)
{
  // Add a secondary power net and a signal net.
  odb::dbNet* vdd2 = makeSpecialNet("VDD2", odb::dbSigType::POWER);
  odb::dbNet::create(block(), "sig_ignored");

  odb::dbSWire* sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      sw, m(3), 2000, 2000, 10000, 2400, odb::dbWireShapeType::STRIPE);

  // One FIXED macro (pins collected) and one PLACED macro (ignored).
  makeMacroInst("M_EX", "m_ex_fx", 4000, 4000, 2000, 2000, m(2));
  auto* m_pl = makeMacroInst("M_EX", "m_ex_pl", 8000, 4000, 2000, 2000, m(2));
  m_pl->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  ExistingGrid eg(pdngen_.get(), block(), getLogger(), "Existing", {});
  EXPECT_EQ(eg.type(), Grid::kExisting);
  // Nets include vdd_, vss_, and secondary vdd2.
  EXPECT_THAT(eg.getNets(), UnorderedElementsAre(vdd_, vss_, vdd2));

  auto shapes = eg.getShapes();
  EXPECT_EQ(shapes[m(3)].size(), 1u);
  EXPECT_EQ(shapes[m(2)].size(), 2u);  // VDD + VSS pins of fixed macro only

  // Adding rings or straps to ExistingGrid errors PDN-0188.
  auto ring = std::make_unique<Rings>(
      &eg,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 400, .spacing = 200});
  EXPECT_LOGGER_ERROR(eg.addRing(std::move(ring)), "PDN-0188");
  auto strap = std::make_unique<SeededStrap>(&eg, m(3), 400);
  EXPECT_LOGGER_ERROR(eg.addStrap(std::move(strap)), "PDN-0188");
}

// -------- Gap-fill: switched power, repairVias, InstanceGrid::makeShapes,
//          intermediate obstructions, DummyInstanceGrid base methods --------

TEST_F(TestGridSuite,
       GridSwitchedPowerIntegrationAndCheckSetupWithPadsAndSwitch)
{
  // Build a switched power domain + double-height rows + power switch cell.
  odb::dbNet* vdd_sw = makeSpecialNet("VDD_SW", odb::dbSigType::POWER);
  odb::dbNet* ctrl = odb::dbNet::create(block(), "nPWRUP");
  odb::dbSite* s_std = odb::dbSite::create(lib(), "s_std");
  s_std->setWidth(200);
  s_std->setHeight(1000);
  s_std->setClass(odb::dbSiteClass::CORE);
  odb::dbSite* s_dbl = odb::dbSite::create(lib(), "s_dbl");
  s_dbl->setWidth(200);
  s_dbl->setHeight(2000);
  s_dbl->setClass(odb::dbSiteClass::CORE);
  odb::dbRow::create(block(),
                     "DBL0",
                     s_dbl,
                     2000,
                     2000,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     80,
                     200);
  odb::dbRow::create(block(),
                     "STD0",
                     s_std,
                     2000,
                     2000,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     80,
                     200);
  odb::dbRow::create(block(),
                     "STD1",
                     s_std,
                     2000,
                     3000,
                     odb::dbOrientType::MX,
                     odb::dbRowDir::HORIZONTAL,
                     80,
                     200);

  odb::dbMaster* sw_m = odb::dbMaster::create(lib(), "SW_GRID_CELL");
  sw_m->setType(odb::dbMasterType::CORE);
  sw_m->setWidth(1000);
  sw_m->setHeight(2000);
  sw_m->setSite(s_dbl);
  auto* c = odb::dbMTerm::create(sw_m, "C", odb::dbIoType::INPUT);
  auto* sw = odb::dbMTerm::create(
      sw_m, "S", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* aon = odb::dbMTerm::create(
      sw_m, "A", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* g = odb::dbMTerm::create(
      sw_m, "G", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  odb::dbBox::create(odb::dbMPin::create(c), m(1), 100, 100, 200, 200);
  odb::dbBox::create(odb::dbMPin::create(sw), m(1), 0, 950, 1000, 1050);
  odb::dbBox::create(odb::dbMPin::create(aon), m(1), 200, 400, 800, 600);
  odb::dbBox::create(odb::dbMPin::create(g), m(1), 0, 0, 1000, 50);
  sw_m->setFrozen();

  pdngen_->makeSwitchedPowerCell(sw_m, c, nullptr, sw, aon, g);
  PowerCell* pcell = pdngen_->findSwitchedPowerCell("SW_GRID_CELL");
  ASSERT_NE(pcell, nullptr);

  VoltageDomain sw_dom(pdngen_.get(), block(), vdd_, vss_, {}, getLogger());
  sw_dom.setSwitchedPower(vdd_sw);

  CoreGrid cg(&sw_dom, "SwCore", true, {m(1), m(2)});
  cg.setPinLayers({m(1), m(2)});
  cg.addStrap(std::make_unique<FollowPins>(&cg, m(1), 100));
  auto s2 = std::make_unique<SeededStrap>(&cg, m(2), 600);
  s2->addSeed(vdd_, odb::Rect(4000, 2000, 4600, 6000));
  cg.addStrap(std::move(s2));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.setSwitchedPower(new GridSwitchedPower(&cg, pcell, ctrl, kStar));

  // Add a fixed pad + unconnectable pad + non-pad cell to exercise
  // setupDirectConnect and checkSetup's getInstances() loop.
  odb::dbMaster* pad_ok = odb::dbMaster::create(lib(), "PAD_SW_OK");
  pad_ok->setType(odb::dbMasterType::PAD);
  pad_ok->setWidth(1000);
  pad_ok->setHeight(1000);
  auto* pt_ok = odb::dbMTerm::create(
      pad_ok, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(pt_ok), m(3), 100, 400, 1000, 600);
  pad_ok->setFrozen();
  auto* u_pad_ok = odb::dbInst::create(block(), pad_ok, "u_pad_sw_ok");
  u_pad_ok->findITerm("VDD")->connect(vdd_);
  u_pad_ok->setLocation(0, 4000);
  u_pad_ok->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  odb::dbMaster* pad_bad = odb::dbMaster::create(lib(), "PAD_SW_BAD");
  pad_bad->setType(odb::dbMasterType::PAD);
  pad_bad->setWidth(1000);
  pad_bad->setHeight(1000);
  auto* pt_bad = odb::dbMTerm::create(
      pad_bad, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  // Pin doesn't reach edge -> rejected by PadDirectConnectionStraps.
  odb::dbBox::create(odb::dbMPin::create(pt_bad), m(3), 200, 400, 500, 600);
  pad_bad->setFrozen();
  auto* u_pad_bad = odb::dbInst::create(block(), pad_bad, "u_pad_sw_bad");
  u_pad_bad->findITerm("VDD")->connect(vdd_);
  u_pad_bad->setLocation(0, 8000);
  u_pad_bad->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  // Non-pad cell connected to VDD -> skipped by setupDirectConnect.
  makeMacroInst("M_NONPAD", "u_nonpad", 12000, 12000, 1000, 1000, m(3));

  cg.setupDirectConnect({m(3)});
  EXPECT_NO_THROW(cg.checkSetup());
  const std::string rpt = captureLog([&] { cg.report(); });
  EXPECT_THAT(rpt, HasSubstr("SW_GRID_CELL"));
  EXPECT_THAT(rpt, HasSubstr("Pin layers:"));

  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(2000, 80, 200);
  odb::dbTrackGrid::create(block(), m(3))->addGridPatternY(2000, 80, 200);
  cg.makeShapes({}, {});
  EXPECT_NE(block()->findInst("PSW_DBL0_0"), nullptr);
  Shape::ObstructionTreeMap obs_out;
  cg.getObstructions(obs_out);
  EXPECT_FALSE(obs_out[m(2)].empty());

  cg.ripup();
  EXPECT_EQ(block()->findInst("PSW_DBL0_0"), nullptr);
}

TEST_F(TestGridSuite, RepairViasExtendsPartialShapesAndFiltersIntermediateObs)
{
  CoreGrid cg(domain_.get(), "RepairCore", true, {});

  // Horizontal M1 strap ending midway across vertical M2 strap [5000..5200],
  // AND vertical M2 strap ending midway across horizontal M1 strap
  // [8000..8200]: repairVias extends BOTH lower (M1) and upper (M2) shapes via
  // replaceShapes!
  auto s1 = std::make_unique<SeededStrap>(&cg, m(1), 200);
  s1->addSeed(vdd_, odb::Rect(2000, 5000, 5100, 5200));  // partial in X
  s1->addSeed(vdd_, odb::Rect(2000, 8000, 9000, 8200));  // full in X
  // Second M1 strap at y=[11000..11200] for M1->M3 intermediate obs testing.
  s1->addSeed(vdd_, odb::Rect(2000, 11000, 9000, 11200));

  auto s2 = std::make_unique<SeededStrap>(&cg, m(2), 200);
  s2->addSeed(vdd_,
              odb::Rect(5000, 4000, 5200, 8100));  // partial in Y at y=8100

  // Two overlapping M3 shapes on VDD over unobstructed M1 at y=[8000..8200]:
  // large [2000..9000] and smaller [5500..6500] so makeVias() creates two
  // overlapping M1->M3 vias and deduplicates the smaller one as kOverlapping,
  // while M1->M2 vias at [5000..5200, 8000..8200] exercise
  // different-upper-layer comparison in the overlapping-via filter!
  auto s3 = std::make_unique<SeededStrap>(&cg, m(3), 200);
  s3->addSeed(vdd_, odb::Rect(2000, 8000, 9000, 8200));
  s3->addSeed(vdd_, odb::Rect(5000, 8000, 6000, 8200), /*modifiable=*/false);
  s3->addSeed(vdd_, odb::Rect(2000, 11000, 9000, 11200));

  SeededStrap* s1_ptr = s1.get();
  cg.addStrap(std::move(s1));
  cg.addStrap(std::move(s2));
  cg.addStrap(std::move(s3));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(3)));
  EXPECT_EQ(cg.getConnect().size(), 2u);

  // Add an external global shape on M2 intersecting search_area, plus an
  // other-grid GridObsShape on M2 (routing) and on V1 (cut) to cover all
  // intermediate-layer obstruction filter branches in makeVias().
  Shape::ShapeTreeMap global_shapes;
  global_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(7000, 4000, 7200, 12000),
                              odb::dbWireShapeType::STRIPE));

  DummyInstanceGrid other_grid(domain_.get(), "Other");
  EXPECT_TRUE(other_grid.getObstructionExemptInstances().empty());
  EXPECT_EQ(other_grid.getGridBoundary(), odb::Rect(0, 0, 20000, 20000));
  EXPECT_EQ(other_grid.getGridRegion().getEnclosingRect(),
            odb::Rect(0, 0, 20000, 20000));
  EXPECT_EQ(other_grid.getGridBoundaryRegion().getEnclosingRect(),
            odb::Rect(0, 0, 20000, 20000));
  EXPECT_EQ(other_grid.getDomainRegion().getEnclosingRect(),
            odb::Rect(2000, 2000, 18000, 18000));

  Shape::ObstructionTreeMap obs;
  // Cut-layer GridObsShape from other_grid -> ignored in makeVias!
  obs[v(1)].insert(std::make_shared<GridObsShape>(
      v(1), odb::Rect(4900, 4900, 5300, 5300), &other_grid));
  // Routing-layer GridObsShape from other_grid on M2 at x=[3000..3400,
  // 10900..11300] blocks M1->M3 via there!
  obs[m(2)].insert(std::make_shared<GridObsShape>(
      m(2), odb::Rect(3000, 10900, 3400, 11300), &other_grid));

  cg.makeShapes(global_shapes, obs);
  EXPECT_TRUE(cg.hasVias());

  // Verify M1 strap at y=5000..5200 was extended from xMax=5100 to >= 5200
  // and M2 strap was extended from yMax=8100 to >= 8200.
  const auto cg_shapes = cg.getShapes();
  bool m1_extended = false;
  for (const auto& s : cg_shapes.at(m(1))) {
    if (s->getRect().yMin() == 5000 && s->getRect().xMax() >= 5200) {
      m1_extended = true;
    }
  }
  bool m2_extended = false;
  for (const auto& s : cg_shapes.at(m(2))) {
    if (s->getRect().xMin() == 5000 && s->getRect().yMax() >= 8200) {
      m2_extended = true;
    }
  }
  EXPECT_TRUE(m1_extended);
  EXPECT_TRUE(m2_extended);

  cg.clearVias();
  EXPECT_FALSE(cg.hasVias());
  cg.removeStrap(s1_ptr);
  EXPECT_EQ(cg.getStraps().size(), 2u);
}

TEST_F(TestGridSuite, InstanceGridMakeShapesAndMacroObsAndCleanupPartialOverlap)
{
  // Macro with routing OBS on M2 AND supply pins on M2 (connected to VDD/VSS).
  odb::dbMaster* macro = odb::dbMaster::create(lib(), "M_MAKE");
  macro->setType(odb::dbMasterType::BLOCK);
  macro->setWidth(4000);
  macro->setHeight(4000);
  auto* tvdd = odb::dbMTerm::create(
      macro, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(tvdd), m(2), 400, 200, 800, 3800);
  auto* tvss = odb::dbMTerm::create(
      macro, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  odb::dbBox::create(odb::dbMPin::create(tvss), m(2), 3200, 200, 3600, 3800);
  odb::dbBox::create(macro, m(1), 0, 0, 4000, 4000);
  macro->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), macro, "u_make");
  inst->findITerm("VDD")->connect(vdd_);
  inst->findITerm("VSS")->connect(vss_);
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  InstanceGrid ig(domain_.get(), "MakeMacro", true, inst, {});
  ig.addHalo({.left = 200, .bottom = 200, .right = 200, .top = 200});
  EXPECT_EQ(ig.getGridArea(), odb::Rect(5800, 5800, 10200, 10200));

  auto s3 = std::make_unique<SeededStrap>(&ig, m(3), 200);
  s3->addSeed(vdd_, odb::Rect(6000, 7000, 10000, 7200));
  s3->addSeed(vss_, odb::Rect(6000, 9000, 10000, 9200));
  ig.addStrap(std::move(s3));
  ig.addConnect(std::make_unique<Connect>(&ig, m(2), m(3)));

  // Global shapes + obstructions -> exercises InstanceGrid::getIntersections,
  // connectUnreachedPins, and getInstanceObstructions with master OBS.
  ShapeVectorMap inst_obs = InstanceGrid::getInstanceObstructions(
      inst, {.left = 100, .bottom = 100, .right = 100, .top = 100});
  EXPECT_FALSE(inst_obs[m(1)].empty());
  EXPECT_FALSE(inst_obs[m(2)].empty());

  ig.makeShapes({}, {});
  EXPECT_TRUE(ig.hasVias());

  // Also test CoreGrid::cleanupShapes with a shape partially overlapping the
  // macro bbox (hits !macro.bbox.contains(rect)) and a fixed physical-only
  // ENDCAP_PRE in makeInitialObstructions.
  odb::dbMaster* ec_phys = odb::dbMaster::create(lib(), "EC_PHYS");
  ec_phys->setType(odb::dbMasterType::ENDCAP_PRE);
  ec_phys->setWidth(200);
  ec_phys->setHeight(1000);
  odb::dbBox::create(ec_phys, m(1), 0, 0, 200, 1000);
  ec_phys->setFrozen();
  auto* u_ec = odb::dbInst::create(block(), ec_phys, "u_ec_phys");
  u_ec->setLocation(2000, 2000);
  u_ec->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  ShapeVectorMap init_obs;
  Grid::makeInitialObstructions(block(), init_obs, {}, {}, getLogger());
  EXPECT_FALSE(init_obs[m(1)].empty());

  CoreGrid cg(domain_.get(), "PartialClean", true, {});
  auto sp = std::make_unique<SeededStrap>(&cg, m(1), 200);
  // Partially overlaps macro [6000..10000] -> NOT contained, so kept!
  sp->addSeed(vdd_, odb::Rect(5000, 7000, 8000, 7200));
  cg.addStrap(std::move(sp));
  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(2000, 80, 200);
  odb::dbTrackGrid::create(block(), m(3))->addGridPatternY(2000, 80, 200);
  cg.makeShapes({}, {});
  EXPECT_EQ(cg.getShapes()[m(1)].size(), 1u);
}

TEST_F(TestGridSuite, PolygonCoreRingReachAndOverlapMacroLefRoundTrip)
{
  // 1) L-shaped polygon core + L-shaped die: verify CoreGrid::getRingReach on
  //    the narrow top-left leg stops at THAT leg's ring (x=10400), NOT the
  //    bounding box right edge (x=18400)!
  block()->setDieArea(odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {20000, 0},
      {20000, 12000},
      {12000, 12000},
      {12000, 20000},
      {0, 20000},
  }));
  block()->setCoreArea(odb::Rect(2000, 2000, 18000, 18000));
  for (int i = 0; i < 4; ++i) {
    addCoreRow(("lb_" + std::to_string(i)).c_str(),
               2000,
               2000 + i * 2000,
               16000,
               2000);
  }
  for (int i = 0; i < 4; ++i) {
    addCoreRow(("lt_" + std::to_string(i)).c_str(),
               2000,
               10000 + i * 2000,
               8000,
               2000);
  }

  CoreGrid lcg(domain_.get(), "LCore", true, {});
  auto lring = std::make_unique<Rings>(
      &lcg,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 400, .spacing = 200});
  lring->setNets({vdd_});
  lring->makeShapes({});
  lcg.addRing(std::move(lring));

  // Band inside top-left leg [2000..10000, 12000..14000]:
  // +X reach hits the narrow leg's ring at x=10400 (not 18400!).
  EXPECT_EQ(
      lcg.getRingReach(odb::Rect(2000, 12000, 10000, 14000), odb::Point(1, 0)),
      10400);
  // Band inside bottom leg [2000..18000, 4000..6000]:
  // +X reach hits the wide leg's ring at x=18400!
  EXPECT_EQ(
      lcg.getRingReach(odb::Rect(2000, 4000, 18000, 6000), odb::Point(1, 0)),
      18400);
  // Polygon grid boundary region matches the L-die (notch excluded).
  EXPECT_FALSE(lcg.getGridBoundaryRegion().contains(
      Region(odb::Rect(14000, 14000, 16000, 16000))));

  // 2) End-to-end LEF round-trip with an L-shaped OVERLAP BLOCK macro rotated
  //    R90 and polygon pin/OBS.
  const std::string lef = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.05 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M2
LAYER OVERLAP
  TYPE OVERLAP ;
END OVERLAP

VIA TV1 DEFAULT
  LAYER M1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ; RECT -0.025 -0.025 0.025 0.025 ;
  LAYER M2 ; RECT -0.05 -0.05 0.05 0.05 ;
END TV1

MACRO L_SRAM
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 6.0 BY 4.0 ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        POLYGON 0.2 0.2 2.0 0.2 2.0 0.8 0.8 0.8 0.8 2.0 0.2 2.0 ;
    END
  END VDD
  OBS
    LAYER M1 ;
      RECT 3.0 0.0 5.5 1.8 ;
    LAYER OVERLAP ;
      RECT 0.0 0.0 6.0 2.0 ;
      RECT 0.0 2.0 2.0 4.0 ;
  END
END L_SRAM

END LIBRARY
)";

  const auto lef_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_grid_test.lef";
  {
    std::ofstream ofs(lef_path);
    ofs << lef;
  }
  auto ldb = makeUniqueDb(getLogger());
  odb::lefin reader(
      ldb.get(), getLogger(), /*ignore_non_routing_layers=*/false);
  odb::dbLib* llib = reader.createTechAndLib("t", "l", lef_path.c_str());
  ASSERT_NE(llib, nullptr);
  auto* ltech = ldb->getTech();
  auto* lchip = odb::dbChip::create(ldb.get(), ltech);
  auto* lblock = odb::dbBlock::create(lchip, "top");
  lblock->setDefUnits(1000);
  lblock->setDieArea(odb::Rect(0, 0, 20000, 20000));
  lblock->setCoreArea(odb::Rect(1000, 1000, 19000, 19000));

  auto* lvdd = odb::dbNet::create(lblock, "VDD");
  lvdd->setSigType(odb::dbSigType::POWER);
  lvdd->setSpecial();
  auto* lvss = odb::dbNet::create(lblock, "VSS");
  lvss->setSigType(odb::dbSigType::GROUND);
  lvss->setSpecial();

  // Place L_SRAM at (4000, 4000) rotated R90 -> occupies [4000..8000,
  // 4000..10000] with notch at [4000..6000, 6000..10000].
  auto* linst
      = odb::dbInst::create(lblock, llib->findMaster("L_SRAM"), "u_lsram");
  linst->setOrient(odb::dbOrientType::R90);
  linst->setLocation(4000, 4000);
  linst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  linst->findITerm("VDD")->connect(lvdd);

  PdnGen lpdn(ldb.get(), getLogger());
  VoltageDomain ldom(&lpdn, lblock, lvdd, lvss, {}, getLogger());
  InstanceGrid lig(&ldom, "LSramGrid", true, linst, {});
  EXPECT_TRUE(lig.isValid());
  // Grid region follows the rotated L-outline: notch [4200..5800, 6200..9800]
  // is NOT inside lig.getGridRegion(), while body [6200..7800, 6200..9800] IS!
  const Region lreg = lig.getGridRegion();
  EXPECT_FALSE(lreg.contains(Region(odb::Rect(4200, 6200, 5800, 9800))));
  EXPECT_TRUE(lreg.contains(Region(odb::Rect(6200, 6200, 7800, 9800))));

  auto det_obs = InstanceGrid::getDetailedInstanceObstructions(linst);
  EXPECT_FALSE(det_obs[ltech->findLayer("M1")].empty());
}

// Covers Grid::makeVias (same-net kPadObs + cut-layer kGridObs non-blocking,
// overlapping vias across different layer pairs), Grid::getIntersections
// (missing lower/upper layer shapes), writeToDb missing-net skip, and
// Grid::getRingReach vertical disjoint-X skip.
TEST_F(TestGridSuite, GridMakeViasObsOverlapAndRingReach)
{
  // 1) Grid::makeVias & getIntersections & writeToDb:
  CoreGrid cg(domain_.get(), "gap_grid", false, {});
  auto r1 = std::make_unique<Rings>(
      &cg,
      Rings::Layer{.layer = m(1), .width = 200, .spacing = 200},
      Rings::Layer{.layer = m(2), .width = 200, .spacing = 200});
  auto r2 = std::make_unique<Rings>(
      &cg,
      Rings::Layer{.layer = m(3), .width = 200, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 200, .spacing = 200});
  cg.addRing(std::move(r1));
  cg.addRing(std::move(r2));
  EXPECT_EQ(cg.getRings().size(), 2u);

  // Add connects: M1->M3 (has M1 & M3 shapes), M2->M3 (overlaps M1->M3 with
  // different lower layer!), M1->M2 (different upper layer!), plus M4->M5
  // (missing lower M4) and M3->M4 (missing upper M4).
  odb::dbTechLayer* v4 = tst::addCutLayer(tech(), "V4_GAP");
  v4->setWidth(50);
  odb::dbTechLayer* m5 = tst::addRoutingLayer(
      tech(),
      "M5_GAP",
      {.direction = odb::dbTechLayerDir::HORIZONTAL, .width = 100});
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(3)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(4), m5));
  cg.addConnect(std::make_unique<Connect>(&cg, m(3), m(4)));

  Shape::ShapeTreeMap gs;
  // Two M1 straps (overlapping via pair on M1->M3 where one is wider so the
  // narrower one is marked kOverlapping!) + M2 & M3 shapes at the same spot.
  auto s_m1_big = std::make_shared<Shape>(m(1),
                                          vdd_,
                                          odb::Rect(2000, 4000, 6000, 4600),
                                          odb::dbWireShapeType::STRIPE);
  auto s_m1_small = std::make_shared<Shape>(m(1),
                                            vdd_,
                                            odb::Rect(3800, 4100, 4200, 4500),
                                            odb::dbWireShapeType::STRIPE);
  auto s_m2 = std::make_shared<Shape>(m(2),
                                      vdd_,
                                      odb::Rect(3800, 2000, 4400, 6000),
                                      odb::dbWireShapeType::STRIPE);
  auto s_m3 = std::make_shared<Shape>(m(3),
                                      vdd_,
                                      odb::Rect(2000, 4000, 6000, 4600),
                                      odb::dbWireShapeType::STRIPE);
  gs[m(1)].insert(s_m1_big);
  gs[m(1)].insert(s_m1_small);
  gs[m(2)].insert(s_m2);
  gs[m(3)].insert(s_m3);

  // Intermediate obstructions on M2 and V1:
  // - Same-net kPadObs on M2 -> must NOT block M1->M3 via!
  // - Other-grid kGridObs on CUT layer V1 -> must NOT block M1->M3 via!
  CoreGrid other_cg(domain_.get(), "other_gap_cg", false, {});
  Shape::ObstructionTreeMap obs;
  auto pad_same = std::make_shared<Shape>(m(2),
                                          vdd_,
                                          odb::Rect(3700, 3900, 4500, 4700),
                                          odb::dbWireShapeType::NONE);
  pad_same->setShapeType(Shape::kPadObs);
  pad_same->setObstruction(pad_same->getRect());
  auto cut_gobs = std::make_shared<GridObsShape>(
      v(1), odb::Rect(3700, 3900, 4500, 4700), &other_cg);
  cut_gobs->setObstruction(cut_gobs->getRect());
  obs[m(2)].insert(pad_same);
  obs[v(1)].insert(cut_gobs);

  cg.makeVias(gs, obs, obs);
  std::vector<ViaPtr> vias;
  cg.getVias(vias);
  EXPECT_FALSE(vias.empty());

  // writeToDb with an empty net_map skips every via cleanly (grid.cpp:1361).
  odb::PtrMap<odb::dbNet, odb::dbSWire*> empty_nets;
  odb::PtrMap<odb::dbNet, odb::dbBTerm*> empty_bterms;
  cg.writeToDb(empty_nets, empty_bterms, obs);

  // 2) Grid::getRingReach vertical normal (0, 1) skipping disjoint-X ring
  //    segments: create a CoreGrid with a ring and query a narrow band outside
  //    one ring segment's X range (on an L-shaped core).
  {
    CoreGrid rcg(domain_.get(), "reach_cg", false, {});
    auto ring = std::make_unique<Rings>(
        &rcg,
        Rings::Layer{.layer = m(3), .width = 200, .spacing = 200},
        Rings::Layer{.layer = m(4), .width = 200, .spacing = 200});
    ring->setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
    ring->makeShapes({});
    rcg.addRing(std::move(ring));
    // Band at x=[25000..26000] is disjoint from the ring's X range
    // [1200..18800], so vertical reach (0, 1) skips horizontal ring sides.
    EXPECT_EQ(rcg.getRingReach(odb::Rect(25000, 2000, 26000, 18000),
                               odb::Point(0, 1)),
              18000);
  }
}

// Covers CoreGrid::setupDirectConnect removing an unconnectable unified pad,
// PLACED instance skipping in checkSetup()/cleanupShapes(),
// InstanceGrid::getDetailedInstanceObstructions (unconnected iterm, via-drawn
// MPin, OVERLAP obs), InstanceGrid::checkSetup (PDN-0007 partial blockage,
// signal iterm & CUT obs skip), and suggestHalo corner Y-retraction.
TEST_F(TestGridSuite, CoreAndInstanceGridDirectConnectDetailedObsAndHalo)
{
  odb::dbMaster* placed_mac = odb::dbMaster::create(lib(), "PLACED_STD");
  placed_mac->setType(odb::dbMasterType::CORE);
  placed_mac->setWidth(200);
  placed_mac->setHeight(200);
  placed_mac->setFrozen();
  odb::dbInst* placed_inst
      = odb::dbInst::create(block(), placed_mac, "u_placed_std");
  placed_inst->setLocation(5000, 5000);
  placed_inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Two WEST pads:
  // - pad_edge_only: pin touches right edge -> kEdge
  // - pad_ring_only: pin spans bottom-to-top [200..800, 0..2000] (does NOT
  //   touch right edge x=1000) -> kOverPads initially; when unified with
  //   pad_edge_only, unifyConnectionTypes switches it to kEdge, where it has
  //   NO edge-touching pin -> !canConnect() -> removeStrap()!
  odb::dbMaster* m_pe = odb::dbMaster::create(lib(), "PAD_MIX_EDGE");
  m_pe->setType(odb::dbMasterType::PAD_POWER);
  m_pe->setWidth(1000);
  m_pe->setHeight(2000);
  {
    auto* mt = odb::dbMTerm::create(
        m_pe, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    auto* mp = odb::dbMPin::create(mt);
    odb::dbBox::create(mp, m(1), 500, 400, 1000, 1600);
  }
  m_pe->setFrozen();
  odb::dbInst* i_pe = odb::dbInst::create(block(), m_pe, "u_pad_mix_edge");
  i_pe->setLocation(0, 4000);
  i_pe->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  i_pe->findITerm("VDD")->connect(vdd_);

  odb::dbMaster* m_po = odb::dbMaster::create(lib(), "PAD_MIX_OVER");
  m_po->setType(odb::dbMasterType::PAD_POWER);
  m_po->setWidth(1000);
  m_po->setHeight(2000);
  {
    auto* mt = odb::dbMTerm::create(
        m_po, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    auto* mp = odb::dbMPin::create(mt);
    odb::dbBox::create(mp, m(1), 200, 0, 800, 2000);
  }
  m_po->setFrozen();
  odb::dbInst* i_po = odb::dbInst::create(block(), m_po, "u_pad_mix_over");
  i_po->setLocation(0, 7000);
  i_po->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  i_po->findITerm("VDD")->connect(vdd_);

  CoreGrid cg_mix(domain_.get(), "mix_pad_cg", false, {});
  cg_mix.addConnect(std::make_unique<Connect>(&cg_mix, m(1), m(2)));
  cg_mix.setupDirectConnect({});
  // Only pad_mix_edge survives unification; pad_mix_over was removed!
  EXPECT_EQ(cg_mix.getStraps().size(), 1u);
  cg_mix.checkSetup();
  // makeShapes invokes CoreGrid::cleanupShapes(), which skips PLACED instances.
  Shape::ObstructionTreeMap mix_obs;
  cg_mix.makeShapes({}, mix_obs);

  // 4) InstanceGrid::getDetailedInstanceObstructions + checkSetup (signal
  //    iterm, CUT obs, partial blockage PDN-0007) + suggestHalo corner Y trim:
  odb::dbTechLayer* overlap_layer = odb::dbTechLayer::create(
      tech(), "OVERLAP_GAP", odb::dbTechLayerType::OVERLAP);
  odb::dbMaster* gap_mac = odb::dbMaster::create(lib(), "GAP_INST_MAC");
  gap_mac->setType(odb::dbMasterType::BLOCK);
  gap_mac->setWidth(2000);
  gap_mac->setHeight(2000);
  {
    // Power pin with both a rect box and a dbTechVia box
    auto* mt_p = odb::dbMTerm::create(
        gap_mac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    auto* mp_p = odb::dbMPin::create(mt_p);
    odb::dbBox::create(mp_p, m(1), 200, 200, 1200, 600);
    odb::dbBox::create(mp_p, vias_[0], 1500, 1500);
    // Unconnected signal pin (net == nullptr -> skipped when include_pins=true
    // in getDetailedInstanceObstructions AND skipped in checkSetup!)
    auto* mt_s = odb::dbMTerm::create(
        gap_mac, "SIG", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
    auto* mp_s = odb::dbMPin::create(mt_s);
    odb::dbBox::create(mp_s, m(1), 200, 1000, 600, 1200);
  }
  // Master obstructions:
  // - CUT layer V1 obs (skipped in InstanceGrid::checkSetup!)
  // - OVERLAP layer obs (skipped when !include_pins in detailed obs!)
  // - M3 obs partially covering 50% of VDD M1 pin [200..1200, 200..600] ->
  //   PDN-0007 warning!
  odb::dbBox::create(gap_mac, v(1), 200, 200, 400, 400);
  odb::dbBox::create(gap_mac, overlap_layer, 0, 0, 2000, 2000);
  odb::dbBox::create(gap_mac, m(3), 200, 200, 700, 600);
  gap_mac->setFrozen();

  odb::dbInst* gap_inst = odb::dbInst::create(block(), gap_mac, "u_gap_mac");
  gap_inst->setLocation(8000, 8000);
  gap_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  gap_inst->findITerm("VDD")->connect(vdd_);

  // Detailed obs with include_pins=true (hits via-drawn pin + null-net skip)
  // and include_pins=false (hits non-routing/non-cut OVERLAP skip).
  auto det_with_pins
      = InstanceGrid::getDetailedInstanceObstructions(gap_inst, true);
  EXPECT_FALSE(det_with_pins[m(3)].empty());
  auto det_no_pins
      = InstanceGrid::getDetailedInstanceObstructions(gap_inst, false);
  EXPECT_FALSE(det_no_pins.contains(overlap_layer));

  // Place a corner dbRow at [10200..11000, 10800..11200] inside gap_inst's
  // halo {1000, 1000, 1000, 1000} around [8000..10000, 8000..10000]:
  //   x_halo = 200 -> x_edge - x_halo = 800
  //   y_halo = 800 -> y_edge - y_halo = 200 < 800 -> suggestHalo retracts top
  //   to 800 (else branch in suggestHalo)!
  odb::dbSite* corner_site = odb::dbSite::create(lib(), "corner_halo_site");
  corner_site->setWidth(200);
  corner_site->setHeight(400);
  corner_site->setClass(odb::dbSiteClass::CORE);
  odb::dbRow::create(block(),
                     "corner_halo_row",
                     corner_site,
                     10200,
                     10800,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     4,
                     200);

  InstanceGrid ig_gap(domain_.get(), "ig_gap", false, gap_inst, {});
  ig_gap.addHalo({.left = 1000, .bottom = 1000, .right = 1000, .top = 1000});
  ig_gap.addConnect(std::make_unique<Connect>(&ig_gap, m(2), m(3)));
  // First checkSetup throws PDN-0008 with suggestHalo retracting top to 0.8 um!
  const std::string halo_log = captureLog(
      [&] { EXPECT_LOGGER_ERROR(ig_gap.checkSetup(), "PDN-0008"); });
  EXPECT_THAT(halo_log, HasSubstr("1.0000 1.0000 1.0000 0.8000"));

  // Apply the suggested halo -> checkSetup proceeds to pin blockage check and
  // emits PDN-0007 partial-blockage warning (while skipping signal iterm &
  // CUT-layer obs)!
  ig_gap.addHalo({.left = 1000, .bottom = 1000, .right = 1000, .top = 800});
  const std::string setup_log = captureLog([&] { ig_gap.checkSetup(); });
  EXPECT_THAT(setup_log, HasSubstr("PDN-0007"));
}

// Mutation-audit property test: CoreGrid ring-level obstructions with
// asymmetric offsets (+ vs -), Grid::getRingReach across all 4 cardinal
// directions (including band exclusion and square corners), and
// InstanceGrid::suggestHalo with exact-abutting (gap == 0) rows.
TEST_F(TestGridSuite,
       CoreGridRingObsAsymmetricOffsetsGetRingReachAndAbuttingRowsHalo)
{
  // 1) Region-domain CoreGrid [4000..16000, 4000..16000] with asymmetric ring
  //    offsets and different H/V ring widths (2 nets VDD/VSS):
  //    M3 (H): w=400, s=200 -> hor_size = 2*400 + 200 = 1000
  //    M4 (V): w=600, s=200 -> ver_size = 2*600 + 200 = 1400
  //    offset = {left=100, bottom=200, right=300, top=400}
  //    ring_region = [4000 - (1400+100), 4000 - (1000+200),
  //                   16000 + (1400+300), 16000 + (1000+400)]
  //                = [2500, 2800, 17700, 17400].
  odb::dbRegion* reg = odb::dbRegion::create(block(), "AsymRingReg");
  odb::dbBox::create(reg, 4000, 4000, 16000, 16000);
  VoltageDomain reg_dom(
      pdngen_.get(), "AsymRegDom", block(), vdd_, vss_, {}, reg, getLogger());
  CoreGrid cg(&reg_dom, "AsymRingObs", true, {});
  auto ring = std::make_unique<Rings>(
      &cg,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 600, .spacing = 200});
  ring->setOffset({.left = 100, .bottom = 200, .right = 300, .top = 400});
  ring->makeShapes({});
  cg.addRing(std::move(ring));

  ShapeVectorMap gobs;
  cg.getGridLevelObstructions(gobs);
  const odb::Rect expected_ring_obs(2500, 2800, 17700, 17400);
  ASSERT_EQ(gobs[m(3)].size(), 1u);
  ASSERT_EQ(gobs[m(4)].size(), 1u);
  EXPECT_EQ(gobs[m(3)][0]->getRect(), expected_ring_obs);
  EXPECT_EQ(gobs[m(4)][0]->getRect(), expected_ring_obs);

  // Restore core area for sq_cg below.
  block()->setCoreArea(odb::Rect(4000, 4000, 16000, 16000));

  // 2) getRingReach in all 4 cardinal directions from a band overlapping the
  //    ring vs a band outside the ring's orthogonal span.
  const odb::Rect core_band(4000, 4000, 16000, 16000);
  EXPECT_EQ(cg.getRingReach(core_band, odb::Point(1, 0)), 17700);
  EXPECT_EQ(cg.getRingReach(core_band, odb::Point(-1, 0)), 2500);
  EXPECT_EQ(cg.getRingReach(core_band, odb::Point(0, 1)), 17400);
  EXPECT_EQ(cg.getRingReach(core_band, odb::Point(0, -1)), 2800);

  // Band outside the ring's Y span [18000..19000] must NOT reach the ring in X.
  const odb::Rect off_y_band(4000, 18000, 16000, 19000);
  EXPECT_EQ(cg.getRingReach(off_y_band, odb::Point(1, 0)), 16000);
  EXPECT_EQ(cg.getRingReach(off_y_band, odb::Point(-1, 0)), 4000);
  // Band outside the ring's X span [18000..19000] must NOT reach the ring in Y.
  const odb::Rect off_x_band(18000, 4000, 19000, 16000);
  EXPECT_EQ(cg.getRingReach(off_x_band, odb::Point(0, 1)), 16000);
  EXPECT_EQ(cg.getRingReach(off_x_band, odb::Point(0, -1)), 4000);

  // Square corner piece (dx == dy) bounds both X and Y in getRingArea() and
  // getRingReach().
  CoreGrid sq_cg(domain_.get(), "SqCorner", true, {});
  auto tr = std::make_unique<TestableRing>(
      &sq_cg,
      Rings::Layer{.layer = m(3), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(4), .width = 400, .spacing = 200});
  tr->setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
  tr->addShape(std::make_unique<Shape>(m(3),
                                       vdd_,
                                       odb::Rect(16200, 16200, 16600, 16600),
                                       odb::dbWireShapeType::RING));
  sq_cg.addRing(std::move(tr));
  EXPECT_EQ(sq_cg.getRingArea(), odb::Rect(4000, 4000, 16600, 16600));
  const odb::Rect corner_band(4000, 16200, 16000, 16600);
  EXPECT_EQ(sq_cg.getRingReach(corner_band, odb::Point(1, 0)), 16600);

  // 3) InstanceGrid::suggestHalo with rows abutting all 4 macro edges (gap==0):
  //    every side's suggested halo must shrink cleanly to 0.0000.
  odb::dbInst* inst = makeMacroInst(
      "M_ABUT", "u_abut", 8000, 8000, 2000, 2000, m(3), odb::dbOrientType::R0);
  addCoreRow("R_ABUT_L", 6000, 8500, 2000, 1000);   // xMax == 8000
  addCoreRow("R_ABUT_R", 10000, 8500, 2000, 1000);  // xMin == 10000
  addCoreRow("R_ABUT_B", 8500, 7000, 1000, 1000);   // yMax == 8000
  addCoreRow("R_ABUT_T", 8500, 10000, 1000, 1000);  // yMin == 10000

  InstanceGrid ig_abut(domain_.get(), "AbutHalo", true, inst, {});
  ig_abut.addHalo({.left = 200, .bottom = 200, .right = 200, .top = 200});
  const std::string abut_log = captureLog(
      [&] { EXPECT_LOGGER_ERROR(ig_abut.checkSetup(), "PDN-0008"); });
  EXPECT_THAT(abut_log, HasSubstr("0.0000 0.0000 0.0000 0.0000"));
}

}  // namespace
}  // namespace pdn
