// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for PowerCell and GridSwitchedPower: site-grid pin position
// calculation, row matching across libraries, STAR and DAISY control networks,
// lowest-strap selection, region assignment, cut-row rejection, existing-inst
// collision handling, fixed-instance overlap resolution, ripup, and lefin
// round-trip.

#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "PdnTest.h"
#include "domain.h"
#include "gmock/gmock.h"
#include "grid.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "pdn/PdnGen.hh"
#include "power_cells.h"
#include "shape.h"
#include "spdlog/sinks/ostream_sink.h"
#include "straps.h"
#include "tst/db_fixture.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"

namespace pdn {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::UnorderedElementsAre;

// Minimal concrete Straps subclass whose shapes can be seeded directly for
// testing GridSwitchedPower without invoking full strap generation.
class SeededStraps : public Straps
{
 public:
  SeededStraps(Grid* grid, odb::dbTechLayer* layer, int width)
      : Straps(grid, layer, width, /*pitch=*/width * 6)
  {
  }

  void addSeedShape(odb::dbNet* net, const odb::Rect& rect)
  {
    addShape(std::make_unique<Shape>(
        getLayer(), net, rect, odb::dbWireShapeType::STRIPE));
  }
};

class TestPowerCells : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    stack_ = makeRoutingStack(4, /*min_width=*/100);
    // M1=H, M2=V, M3=H, M4=V
    m1_ = stack_.routing[0];
    m2_ = stack_.routing[1];
    m4_ = stack_.routing[3];

    vdd_ = makeNet("VDD", odb::dbSigType::POWER, true);
    vdd_sw_ = makeNet("VDD_SW", odb::dbSigType::POWER, true);
    vss_ = makeNet("VSS", odb::dbSigType::GROUND, true);
    ctrl_ = makeNet("nPWRUP", odb::dbSigType::SIGNAL, false);

    block()->setDieArea(odb::Rect(0, 0, 20000, 20000));
    block()->setCoreArea(odb::Rect(1000, 1000, 19000, 19000));

    site_single_ = odb::dbSite::create(lib(), "unit");
    site_single_->setWidth(kSiteW);
    site_single_->setHeight(kRowH);
    site_single_->setClass(odb::dbSiteClass::CORE);

    site_double_ = odb::dbSite::create(lib(), "unitdbl");
    site_double_->setWidth(kSiteW);
    site_double_->setHeight(2 * kRowH);
    site_double_->setClass(odb::dbSiteClass::CORE);

    pdngen_ = std::make_unique<PdnGen>(db_.get(), getLogger());
    domain_ = std::make_unique<VoltageDomain>(pdngen_.get(),
                                              block(),
                                              vdd_,
                                              vss_,
                                              std::vector<odb::dbNet*>{},
                                              getLogger());
    domain_->setSwitchedPower(vdd_sw_);
    grid_ = std::make_unique<CoreGrid>(
        domain_.get(), "Core", true, std::vector<odb::dbTechLayer*>{});
  }

  odb::dbLib* lib() { return *db_->getLibs().begin(); }

  odb::dbNet* makeNet(const char* name, odb::dbSigType type, bool special)
  {
    odb::dbNet* net = odb::dbNet::create(block(), name);
    net->setSigType(type);
    if (special) {
      net->setSpecial();
    }
    return net;
  }

  struct SwitchMasterBundle
  {
    odb::dbMaster* master = nullptr;
    odb::dbMTerm* ctrl = nullptr;
    odb::dbMTerm* ack = nullptr;
    odb::dbMTerm* sw = nullptr;
    odb::dbMTerm* aon = nullptr;
    odb::dbMTerm* gnd = nullptr;
  };

  // Build a double-height power switch master of width `width` (multiples of
  // kSiteW) and height 2 * kRowH, with always-on pin rect `aon_rect`.
  SwitchMasterBundle makeSwitchMaster(const char* name,
                                      int width = 1000,
                                      odb::Rect aon_rect = {200, 400, 800, 600},
                                      bool with_ack = true,
                                      odb::dbSite* site = nullptr)
  {
    SwitchMasterBundle b;
    b.master = odb::dbMaster::create(lib(), name);
    b.master->setType(odb::dbMasterType::CORE);
    b.master->setWidth(width);
    b.master->setHeight(2 * kRowH);
    b.master->setSite(site ? site : site_double_);

    b.ctrl = odb::dbMTerm::create(
        b.master, "SLEEP", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
    odb::dbBox::create(odb::dbMPin::create(b.ctrl), m1_, 100, 100, 200, 200);

    if (with_ack) {
      b.ack = odb::dbMTerm::create(
          b.master, "SLEEP_OUT", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
      odb::dbBox::create(odb::dbMPin::create(b.ack), m1_, 300, 100, 400, 200);
    }

    b.sw = odb::dbMTerm::create(
        b.master, "VPWR", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    odb::dbBox::create(
        odb::dbMPin::create(b.sw), m1_, 0, kRowH - 50, width, kRowH + 50);

    b.aon = odb::dbMTerm::create(
        b.master, "VDDG", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    if (aon_rect.dx() > 0 && aon_rect.dy() > 0) {
      odb::dbBox::create(odb::dbMPin::create(b.aon), m1_, aon_rect);
    }

    b.gnd = odb::dbMTerm::create(
        b.master, "VGND", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
    odb::dbBox::create(odb::dbMPin::create(b.gnd), m1_, 0, 0, width, 50);

    b.master->setFrozen();
    return b;
  }

  std::unique_ptr<PowerCell> makePowerCell(const SwitchMasterBundle& b)
  {
    return std::make_unique<PowerCell>(
        getLogger(), b.master, b.ctrl, b.ack, b.sw, b.aon, b.gnd);
  }

  odb::dbRow* addRow(const char* name,
                     odb::dbSite* site,
                     int x,
                     int y,
                     int num_sites,
                     odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    return odb::dbRow::create(block(),
                              name,
                              site,
                              x,
                              y,
                              orient,
                              odb::dbRowDir::HORIZONTAL,
                              num_sites,
                              site->getWidth());
  }

  // Create `num_double_rows` stacked double-height rows starting at (1000,
  // 1000) plus overlapping single-height rows so each double-height switch
  // spans >= 2 rows.
  void addStandardRowGrid(int num_double_rows, int num_sites = 90)
  {
    for (int i = 0; i < num_double_rows; ++i) {
      const int y = 1000 + i * 2 * kRowH;
      const odb::dbOrientType orient
          = (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX;
      addRow(("DBL_" + std::to_string(i)).c_str(),
             site_double_,
             1000,
             y,
             num_sites,
             orient);
      addRow(("STD_" + std::to_string(2 * i)).c_str(),
             site_single_,
             1000,
             y,
             num_sites,
             odb::dbOrientType::R0);
      addRow(("STD_" + std::to_string(2 * i + 1)).c_str(),
             site_single_,
             1000,
             y + kRowH,
             num_sites,
             odb::dbOrientType::MX);
    }
  }

  SeededStraps* addSeededStrap(CoreGrid* grid,
                               odb::dbTechLayer* layer,
                               int width,
                               const std::vector<odb::Rect>& aon_rects,
                               const std::vector<odb::Rect>& other_rects = {})
  {
    auto strap = std::make_unique<SeededStraps>(grid, layer, width);
    for (const auto& r : aon_rects) {
      strap->addSeedShape(vdd_, r);
    }
    for (const auto& r : other_rects) {
      strap->addSeedShape(vss_, r);
    }
    SeededStraps* ptr = strap.get();
    grid->addStrap(std::move(strap));
    return ptr;
  }

  static std::vector<odb::dbInst*> findPowerSwitchInsts(odb::dbBlock* block)
  {
    std::vector<odb::dbInst*> out;
    for (auto* inst : block->getInsts()) {
      if (inst->getName().starts_with("PSW_")) {
        out.push_back(inst);
      }
    }
    return out;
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

  static constexpr int kSiteW = 200;
  static constexpr int kRowH = 1000;

  RoutingStack stack_;
  odb::dbTechLayer* m1_ = nullptr;
  odb::dbTechLayer* m2_ = nullptr;
  odb::dbTechLayer* m4_ = nullptr;
  odb::dbNet* vdd_ = nullptr;
  odb::dbNet* vdd_sw_ = nullptr;
  odb::dbNet* vss_ = nullptr;
  odb::dbNet* ctrl_ = nullptr;
  odb::dbSite* site_single_ = nullptr;
  odb::dbSite* site_double_ = nullptr;
  std::unique_ptr<PdnGen> pdngen_;
  std::unique_ptr<VoltageDomain> domain_;
  std::unique_ptr<CoreGrid> grid_;
};

// -------- PowerCell unit tests --------

TEST_F(TestPowerCells, PowerCellAccessorsAndReportWithAndWithoutAcknowledge)
{
  auto b_ack = makeSwitchMaster("PSW_WITH_ACK");
  auto cell_ack = makePowerCell(b_ack);

  EXPECT_EQ(cell_ack->getName(), "PSW_WITH_ACK");
  EXPECT_EQ(cell_ack->getLogger(), getLogger());
  EXPECT_EQ(cell_ack->getMaster(), b_ack.master);
  EXPECT_EQ(cell_ack->getControlPin(), b_ack.ctrl);
  EXPECT_EQ(cell_ack->getAcknowledgePin(), b_ack.ack);
  EXPECT_EQ(cell_ack->getSwitchedPowerPin(), b_ack.sw);
  EXPECT_EQ(cell_ack->getAlwaysOnPowerPin(), b_ack.aon);
  EXPECT_EQ(cell_ack->getGroundPin(), b_ack.gnd);
  EXPECT_TRUE(cell_ack->hasAcknowledge());

  const std::string log_ack = captureLog([&] { cell_ack->report(); });
  EXPECT_THAT(log_ack, HasSubstr("PSW_WITH_ACK"));
  EXPECT_THAT(log_ack, HasSubstr("Acknowledge pin: SLEEP_OUT"));

  auto b_no_ack
      = makeSwitchMaster("PSW_NO_ACK", 1000, {200, 400, 800, 600}, false);
  auto cell_no_ack = makePowerCell(b_no_ack);
  EXPECT_FALSE(cell_no_ack->hasAcknowledge());
  EXPECT_EQ(cell_no_ack->getAcknowledgePin(), nullptr);

  const std::string log_no_ack = captureLog([&] { cell_no_ack->report(); });
  EXPECT_THAT(log_no_ack, HasSubstr("PSW_NO_ACK"));
  EXPECT_THAT(log_no_ack, Not(HasSubstr("Acknowledge pin:")));
}

TEST_F(TestPowerCells, GetRectAsSiteWidthsAndPopulateAlwaysOnPinPositions)
{
  // Exact multiples, non-aligned edges, non-zero offset, and too-narrow rect.
  EXPECT_THAT(
      PowerCell::getRectAsSiteWidths(odb::Rect(200, 0, 800, 100), 200, 0),
      ElementsAre(200, 400, 600, 800));
  EXPECT_THAT(
      PowerCell::getRectAsSiteWidths(odb::Rect(250, 0, 750, 100), 200, 0),
      ElementsAre(400, 600));
  EXPECT_THAT(
      PowerCell::getRectAsSiteWidths(odb::Rect(250, 0, 750, 100), 200, 100),
      ElementsAre(300, 500, 700));
  EXPECT_TRUE(
      PowerCell::getRectAsSiteWidths(odb::Rect(210, 0, 390, 100), 200, 0)
          .empty());

  // Multi-port pin shape on VDDG.
  odb::dbMaster* m2 = odb::dbMaster::create(lib(), "PSW_MULTI_PIN2");
  m2->setType(odb::dbMasterType::CORE);
  m2->setWidth(1200);
  m2->setHeight(2 * kRowH);
  m2->setSite(site_double_);
  auto* ctrl = odb::dbMTerm::create(m2, "C", odb::dbIoType::INPUT);
  auto* sw = odb::dbMTerm::create(m2, "S", odb::dbIoType::INOUT);
  auto* aon = odb::dbMTerm::create(m2, "A", odb::dbIoType::INOUT);
  auto* gnd = odb::dbMTerm::create(m2, "G", odb::dbIoType::INOUT);
  odb::dbBox::create(odb::dbMPin::create(aon), m1_, 200, 100, 400, 200);
  odb::dbBox::create(odb::dbMPin::create(aon), m1_, 800, 300, 1000, 400);
  m2->setFrozen();

  PowerCell cell(getLogger(), m2, ctrl, nullptr, sw, aon, gnd);
  cell.populateAlwaysOnPinPositions(200);
  EXPECT_THAT(cell.getAlwaysOnPowerPinPositions(),
              ElementsAre(200, 400, 800, 1000));
  // Re-populating with a wider site width replaces previous positions.
  cell.populateAlwaysOnPinPositions(400);
  EXPECT_THAT(cell.getAlwaysOnPowerPinPositions(), ElementsAre(400, 800));
}

TEST_F(TestPowerCells, AppliesToRowMatchesSiteNameAcrossLibrariesAndHandlesNull)
{
  // Create a second dbLib with a site having the same name "unitdbl".
  odb::dbLib* lib2 = odb::dbLib::create(db_.get(), "lib2", tech());
  odb::dbSite* site_other_lib = odb::dbSite::create(lib2, "unitdbl");
  site_other_lib->setWidth(kSiteW);
  site_other_lib->setHeight(2 * kRowH);
  site_other_lib->setClass(odb::dbSiteClass::CORE);

  auto b = makeSwitchMaster(
      "PSW_LIB2", 1000, {200, 400, 800, 600}, true, site_other_lib);
  auto cell = makePowerCell(b);

  odb::dbRow* matching_row = addRow("R_MATCH", site_double_, 1000, 1000, 10);
  odb::dbRow* mismatch_row = addRow("R_SINGLE", site_single_, 1000, 1000, 10);

  EXPECT_TRUE(cell->appliesToRow(matching_row));
  EXPECT_FALSE(cell->appliesToRow(mismatch_row));

  // Master with no SITE set returns false safely instead of crashing.
  odb::dbMaster* no_site = odb::dbMaster::create(lib(), "PSW_NOSITE");
  no_site->setType(odb::dbMasterType::CORE);
  no_site->setWidth(1000);
  no_site->setHeight(2 * kRowH);
  auto* c = odb::dbMTerm::create(no_site, "C", odb::dbIoType::INPUT);
  auto* s = odb::dbMTerm::create(no_site, "S", odb::dbIoType::INOUT);
  auto* a = odb::dbMTerm::create(no_site, "A", odb::dbIoType::INOUT);
  auto* g = odb::dbMTerm::create(no_site, "G", odb::dbIoType::INOUT);
  no_site->setFrozen();
  PowerCell no_site_cell(getLogger(), no_site, c, nullptr, s, a, g);
  EXPECT_FALSE(no_site_cell.appliesToRow(matching_row));
}

// -------- GridSwitchedPower enum, constructor, and report --------

TEST_F(TestPowerCells, NetworkTypeConversionAndDaisyRequiresAcknowledge)
{
  EXPECT_EQ(GridSwitchedPower::toString(kStar), "STAR");
  EXPECT_EQ(GridSwitchedPower::toString(kDaisy), "DAISY");
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(
      GridSwitchedPower::toString(static_cast<PowerSwitchNetworkType>(99)),
      "unknown");

  EXPECT_EQ(GridSwitchedPower::fromString("STAR", getLogger()), kStar);
  EXPECT_EQ(GridSwitchedPower::fromString("DAISY", getLogger()), kDaisy);
  EXPECT_LOGGER_ERROR(GridSwitchedPower::fromString("RING", getLogger()),
                      "PDN-0197");

  auto b_no_ack
      = makeSwitchMaster("PSW_NO_ACK2", 1000, {200, 400, 800, 600}, false);
  auto cell_no_ack = makePowerCell(b_no_ack);
  EXPECT_LOGGER_ERROR(
      GridSwitchedPower(grid_.get(), cell_no_ack.get(), ctrl_, kDaisy),
      "PDN-0198");
}

TEST_F(TestPowerCells, ReportShowsControlNetOrUndefinedAndSetGrid)
{
  auto b = makeSwitchMaster("PSW_RPT");
  auto cell = makePowerCell(b);

  GridSwitchedPower gsp_defined(grid_.get(), cell.get(), ctrl_, kStar);
  gsp_defined.setGrid(grid_.get());
  const std::string log1 = captureLog([&] { gsp_defined.report(); });
  EXPECT_THAT(log1, HasSubstr("PSW_RPT"));
  EXPECT_THAT(log1, HasSubstr("Control net: nPWRUP"));
  EXPECT_THAT(log1, HasSubstr("Network type: STAR"));

  GridSwitchedPower gsp_undef(grid_.get(), cell.get(), nullptr, kDaisy);
  const std::string log2 = captureLog([&] { gsp_undef.report(); });
  EXPECT_THAT(log2, HasSubstr("Control net: undefined"));
  EXPECT_THAT(log2, HasSubstr("Network type: DAISY"));
}

// -------- build() errors, strap selection, and computeLocations --------

TEST_F(TestPowerCells, BuildErrorsWhenNoStrapsOrNoMatchingRows)
{
  addRow("STD_ONLY", site_single_, 1000, 1000, 40);
  auto b = makeSwitchMaster("PSW_ERR");
  auto cell = makePowerCell(b);

  // FollowPins is not kStrap, so getLowestStrap() returns nullptr -> PDN-0220.
  grid_->addStrap(std::make_unique<FollowPins>(grid_.get(), m1_, 100));
  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kStar);
  EXPECT_LOGGER_ERROR(gsp.build(), "PDN-0220");

  // Add a strap on M2, but only single-height rows -> no matching rows ->
  // PDN-0240.
  addSeededStrap(grid_.get(), m2_, 600, {odb::Rect(4000, 1000, 4600, 5000)});
  EXPECT_LOGGER_ERROR(gsp.build(), "PDN-0240");
}

TEST_F(TestPowerCells, GetLowestStrapPicksLowestLayerAndBreaksTiesByShapeCount)
{
  addStandardRowGrid(1);
  auto b = makeSwitchMaster("PSW_LOW");
  auto cell = makePowerCell(b);

  // Add a FollowPins (ignored), a higher-layer M4 strap (1 strap), an M2 strap
  // with 1 shape, and a second M2 strap with 2 shapes (should win tie-break!).
  grid_->addStrap(std::make_unique<FollowPins>(grid_.get(), m1_, 100));
  addSeededStrap(grid_.get(), m4_, 600, {odb::Rect(2000, 1000, 2600, 3000)});
  addSeededStrap(grid_.get(), m2_, 600, {odb::Rect(4000, 1000, 4600, 3000)});
  addSeededStrap(
      grid_.get(),
      m2_,
      600,
      {odb::Rect(6000, 1000, 6600, 3000), odb::Rect(10000, 1000, 10600, 3000)},
      {odb::Rect(8000, 1000, 8600, 3000)});  // VSS strap ignored

  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kStar);
  gsp.build();

  // Only the 2 always-on straps from the winning M2 strap component get
  // switches.
  auto switches = findPowerSwitchInsts(block());
  ASSERT_EQ(switches.size(), 2u);
  std::vector<int> xs;
  for (auto* inst : switches) {
    int x, y;
    inst->getLocation(x, y);
    xs.push_back(x);
  }
  // Pin spans [200..800] inside switch width 1000; strap [6000..6600] ->
  // x=5800.
  EXPECT_THAT(xs, UnorderedElementsAre(5800, 9800));
}

TEST_F(TestPowerCells, EmptyStrapShapesOrNoValidLocationsIsSafeNoOp)
{
  addStandardRowGrid(1);
  auto b_empty_pin
      = makeSwitchMaster("PSW_TINY_PIN", 1000, {210, 400, 390, 600});
  auto cell_empty_pin = makePowerCell(b_empty_pin);

  // Strap with zero shapes -> buildStrapTargetList safely returns empty.
  addSeededStrap(grid_.get(), m2_, 600, {});
  GridSwitchedPower gsp_empty(grid_.get(), cell_empty_pin.get(), ctrl_, kStar);
  EXPECT_NO_THROW(gsp_empty.build());
  EXPECT_TRUE(findPowerSwitchInsts(block()).empty());

  // Strap with shapes, but always-on pin has no site-aligned positions ->
  // computeLocations returns empty and build safely skips without crashing.
  addSeededStrap(grid_.get(), m2_, 600, {odb::Rect(4000, 1000, 4600, 3000)});
  EXPECT_NO_THROW(gsp_empty.build());
  EXPECT_TRUE(findPowerSwitchInsts(block()).empty());
}

TEST_F(TestPowerCells, ComputeLocationsSupportsNarrowStrapOverlappedByWidePin)
{
  addStandardRowGrid(1);
  // Always-on pin spans [0..1000], wider than the 400-wide strap [4000..4400].
  auto b = makeSwitchMaster("PSW_WIDE_PIN", 1000, {0, 400, 1000, 600});
  auto cell = makePowerCell(b);

  addSeededStrap(grid_.get(), m2_, 400, {odb::Rect(4000, 1000, 4400, 3000)});

  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kStar);
  gsp.build();

  auto switches = findPowerSwitchInsts(block());
  ASSERT_EQ(switches.size(), 1u);
  int x, y;
  switches[0]->getLocation(x, y);
  // Wide pin [x, x+1000] covers strap [4000, 4400]: lowest valid site is 3400.
  EXPECT_EQ(x, 3400);
  EXPECT_EQ(y, 1000);
}

TEST_F(TestPowerCells,
       StarNetworkConnectsPinsSetsFirmAndSupportsRebuildWarningAndRipup)
{
  addStandardRowGrid(2);
  auto b = makeSwitchMaster("PSW_STAR");
  auto cell = makePowerCell(b);

  // 2 always-on straps x 2 double-height rows = 4 switches.
  addSeededStrap(
      grid_.get(),
      m2_,
      600,
      {odb::Rect(4000, 1000, 4600, 5000), odb::Rect(10000, 1000, 10600, 5000)});

  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kStar);
  gsp.build();

  auto switches = findPowerSwitchInsts(block());
  ASSERT_EQ(switches.size(), 4u);
  for (auto* inst : switches) {
    EXPECT_EQ(inst->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
    EXPECT_EQ(inst->getITerm(b.gnd)->getNet(), vss_);
    EXPECT_EQ(inst->getITerm(b.aon)->getNet(), vdd_);
    EXPECT_EQ(inst->getITerm(b.sw)->getNet(), vdd_sw_);
    EXPECT_EQ(inst->getITerm(b.ctrl)->getNet(), ctrl_);
    int x, y;
    inst->getLocation(x, y);
    // Row 0 (y=1000) is R0, row 1 (y=3000) is MX.
    EXPECT_EQ(inst->getOrient(),
              (y == 1000) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }

  // getShapes() returns exact transformed always-on pin shapes (pin is
  // [200..800, 400..600] in 1000x2000 master: R0 -> y=[1400..1600],
  // MX -> y=[3000+1400..3000+1600] = [4400..4600]).
  auto pin_shapes = gsp.getShapes();
  ASSERT_EQ(pin_shapes.count(m1_), 1u);
  std::vector<odb::Rect> pin_rects;
  for (const auto& s : pin_shapes[m1_]) {
    EXPECT_EQ(s->getNet(), vdd_);
    pin_rects.push_back(s->getRect());
  }
  EXPECT_THAT(pin_rects,
              UnorderedElementsAre(odb::Rect(4000, 1400, 4600, 1600),
                                   odb::Rect(10000, 1400, 10600, 1600),
                                   odb::Rect(4000, 4400, 4600, 4600),
                                   odb::Rect(10000, 4400, 10600, 4600)));

  // Re-running build() without ripup warns PDN-0222 and leaves instances alone.
  const std::string warn_log = captureLog([&] { gsp.build(); });
  EXPECT_THAT(warn_log, HasSubstr("PDN-0222"));
  EXPECT_EQ(findPowerSwitchInsts(block()).size(), 4u);

  // ripup() destroys all switches and clears internal state.
  gsp.ripup();
  EXPECT_TRUE(findPowerSwitchInsts(block()).empty());
  EXPECT_TRUE(gsp.getShapes().empty());

  // build() succeeds again after ripup().
  gsp.build();
  EXPECT_EQ(findPowerSwitchInsts(block()).size(), 4u);
}

TEST_F(TestPowerCells,
       DaisyNetworkChainsColumnsAndCleansUpDanglingAckNetsAndRipup)
{
  addStandardRowGrid(2);
  auto b = makeSwitchMaster("PSW_DAISY");
  auto cell = makePowerCell(b);

  // 2 columns (x=4000, x=10000) x 2 rows (y=1000, y=3000) = 4 switches.
  addSeededStrap(
      grid_.get(),
      m2_,
      600,
      {odb::Rect(4000, 1000, 4600, 5000), odb::Rect(10000, 1000, 10600, 5000)});

  // Pre-create one ack net to exercise the existing-net lookup branch in
  // get_next_ack.
  odb::dbNet* preexisting_ack
      = odb::dbNet::create(block(), "PSW_DBL_0_0_SLEEP_OUT");
  ASSERT_NE(preexisting_ack, nullptr);

  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kDaisy);
  gsp.build();

  odb::dbInst* c0_bot = block()->findInst("PSW_DBL_0_0");
  odb::dbInst* c1_bot = block()->findInst("PSW_DBL_0_1");
  odb::dbInst* c0_top = block()->findInst("PSW_DBL_1_0");
  odb::dbInst* c1_top = block()->findInst("PSW_DBL_1_1");
  ASSERT_NE(c0_bot, nullptr);
  ASSERT_NE(c1_bot, nullptr);
  ASSERT_NE(c0_top, nullptr);
  ASSERT_NE(c1_top, nullptr);

  // Column 0 bottom receives root control_; its ack feeds both col0 top and
  // col1 bottom (the next column's seed).
  EXPECT_EQ(c0_bot->getITerm(b.ctrl)->getNet(), ctrl_);
  odb::dbNet* c0_bot_ack = c0_bot->getITerm(b.ack)->getNet();
  EXPECT_EQ(c0_bot_ack, preexisting_ack);
  EXPECT_EQ(c0_top->getITerm(b.ctrl)->getNet(), c0_bot_ack);
  EXPECT_EQ(c1_bot->getITerm(b.ctrl)->getNet(), c0_bot_ack);

  // Column 1 bottom's ack feeds column 1 top.
  odb::dbNet* c1_bot_ack = c1_bot->getITerm(b.ack)->getNet();
  ASSERT_NE(c1_bot_ack, nullptr);
  EXPECT_EQ(c1_top->getITerm(b.ctrl)->getNet(), c1_bot_ack);

  // Top switches in both columns have dangling ack nets destroyed -> nullptr.
  EXPECT_EQ(c0_top->getITerm(b.ack)->getNet(), nullptr);
  EXPECT_EQ(c1_top->getITerm(b.ack)->getNet(), nullptr);

  // ripup() destroys both switches and daisy ack nets.
  gsp.ripup();
  EXPECT_TRUE(findPowerSwitchInsts(block()).empty());
  EXPECT_EQ(block()->findNet("PSW_DBL_0_0_SLEEP_OUT"), nullptr);
  EXPECT_EQ(block()->findNet("PSW_DBL_0_1_SLEEP_OUT"), nullptr);
}

TEST_F(TestPowerCells,
       RegionAssignmentAndCutRowWarningAndExistingInstanceCollision)
{
  // Create a named dbRegion covering [1000, 1000, 15000, 5000].
  odb::dbRegion* region = odb::dbRegion::create(block(), "SW_REGION");
  odb::dbBox::create(region, 1000, 1000, 15000, 5000);

  VoltageDomain reg_domain(pdngen_.get(),
                           "SwitchedRegion",
                           block(),
                           vdd_,
                           vss_,
                           {},
                           region,
                           getLogger());
  reg_domain.setSwitchedPower(vdd_sw_);
  CoreGrid reg_grid(&reg_domain, "RegGrid", true, {});

  // Row 0 has double + single rows (valid, >=2 overlapping rows).
  // Row 1 has ONLY a single double-height row with no companion rows (1 row
  // total -> inst_rows.size() < 2 -> PDN-0223 warning and switch discarded!).
  addRow("DBL_0", site_double_, 1000, 1000, 60);
  addRow("STD_0", site_single_, 1000, 1000, 60);
  addRow("DBL_ISOLATED", site_double_, 1000, 3000, 60);

  auto b = makeSwitchMaster("PSW_REG");
  auto cell = makePowerCell(b);

  addSeededStrap(&reg_grid, m2_, 600, {odb::Rect(4000, 1000, 4600, 5000)});

  // Pre-create PSW_DBL_0_0 with the SAME master to exercise reuse branch.
  odb::dbInst* pre_same = odb::dbInst::create(block(), b.master, "PSW_DBL_0_0");
  ASSERT_NE(pre_same, nullptr);

  GridSwitchedPower gsp(&reg_grid, cell.get(), ctrl_, kStar);
  const std::string log = captureLog([&] { gsp.build(); });

  EXPECT_THAT(log, HasSubstr("PDN-0223"));
  // Only the row-0 switch survived, and it was added to `region`.
  auto switches = findPowerSwitchInsts(block());
  ASSERT_EQ(switches.size(), 1u);
  EXPECT_EQ(switches[0], pre_same);
  EXPECT_EQ(switches[0]->getRegion(), region);

  // Now test name collision with a DIFFERENT master -> PDN-0221 error.
  gsp.ripup();
  odb::dbMaster* wrong_master
      = tst::makeMaster(lib(), "WRONG_CELL", 400, 1000, {});
  odb::dbInst::create(block(), wrong_master, "PSW_DBL_0_0");
  EXPECT_LOGGER_ERROR(gsp.build(), "PDN-0221");
}

// -------- Overlap resolution (checkAndFixOverlappingInsts) --------

TEST_F(TestPowerCells,
       OverlapResolutionIgnoresNonFixedAndShiftsSwitchWhenSiteAvailable)
{
  addStandardRowGrid(1);
  // Switch width 1000, always-on pin [200..400].
  // Wide strap [4000..5200] gives candidate switch x sites:
  // pin at x+200..x+400 inside [4000..5200] => x in {3800, 4000, 4200, 4400,
  // 4600, 4800}.
  auto b = makeSwitchMaster("PSW_SHIFT", 1000, {200, 400, 400, 600});
  auto cell = makePowerCell(b);
  addSeededStrap(grid_.get(), m2_, 1200, {odb::Rect(4000, 1000, 5200, 3000)});

  odb::dbMaster* tap = tst::makeMaster(lib(), "TAP", 400, kRowH, {});

  // Non-fixed (PLACED) cell at (3800, 1000) is ignored by
  // buildInstanceSearchTree.
  odb::dbInst* non_fixed = odb::dbInst::create(block(), tap, "u_placed");
  non_fixed->setLocation(3800, 1000);
  non_fixed->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Fixed (FIRM) tapcell at (3800, 1000) -> [3800..4200] overlaps initial
  // x=3800.
  odb::dbInst* fixed_tap = odb::dbInst::create(block(), tap, "u_tap");
  fixed_tap->setLocation(3800, 1000);
  fixed_tap->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kStar);
  gsp.build();

  auto switches = findPowerSwitchInsts(block());
  ASSERT_EQ(switches.size(), 1u);
  int sx, sy, tx, ty;
  switches[0]->getLocation(sx, sy);
  fixed_tap->getLocation(tx, ty);
  // Switch moves right to x=4200 (touching, not overlapping [3800..4200]);
  // fixed tapcell does not move.
  EXPECT_EQ(sx, 4200);
  EXPECT_EQ(tx, 3800);
}

TEST_F(TestPowerCells,
       OverlapResolutionShiftsFixedTapcellRightOrLeftWhenNoFreeSite)
{
  addStandardRowGrid(1);
  // Narrow strap [4000..4600] with pin [200..800] -> ONLY ONE candidate site:
  // x=3800. Also add a second wide strap [10000..10800] -> candidate sites
  // {9800, 10000}.
  auto b = makeSwitchMaster("PSW_PUSH", 1000, {200, 400, 800, 600});
  auto cell = makePowerCell(b);
  addSeededStrap(
      grid_.get(),
      m2_,
      600,
      {odb::Rect(4000, 1000, 4600, 3000), odb::Rect(10000, 1000, 10800, 3000)});

  odb::dbMaster* tap = tst::makeMaster(lib(), "TAP_WIDE", 1200, kRowH, {});

  // Switch 0 at single site x=3800 (pws_min == pws_max == 3800):
  // pws_min_displacement == pws_max_displacement -> else branch places switch
  // at pws_max (3800) and pushes tap LEFT to 3800 - 1200 = 2600.
  odb::dbInst* tap_left = odb::dbInst::create(block(), tap, "u_tap_left");
  tap_left->setLocation(4000, 1000);
  tap_left->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  // Switch 1 has candidate sites {9800, 10000}, pws_min_avg=10300,
  // pws_max_avg=10500. Place wide tap at x=9700 (width 1200 -> covers
  // [9700..10900], overlaps BOTH 9800 and 10000!). other_avg = 9700 + 600 =
  // 10300 -> pws_min_displacement=0 < pws_max_displacement=200 -> if branch
  // places switch at pws_min (9800) and pushes tap RIGHT to 9800 + 1000 =
  // 10800!
  odb::dbInst* tap_right = odb::dbInst::create(block(), tap, "u_tap_right");
  tap_right->setLocation(9700, 1000);
  tap_right->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  GridSwitchedPower gsp(grid_.get(), cell.get(), ctrl_, kStar);
  gsp.build();

  int lx, ly, rx, ry;
  tap_left->getLocation(lx, ly);
  tap_right->getLocation(rx, ry);
  EXPECT_EQ(lx, 2600);
  EXPECT_EQ(tap_left->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
  EXPECT_EQ(rx, 10800);
  EXPECT_EQ(tap_right->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
}

TEST_F(TestPowerCells,
       CutRowsMacroGapCoverObstructionNullControlAndLShapedRegion)
{
  // 1) Cut rows split by a macro cutout [7000..11000] + COVER cell blocking
  //    default site on left row + null control net in build().
  addRow("DBL_L", site_double_, 1000, 1000, 30);  // [1000..7000]
  addRow("STD_L0", site_single_, 1000, 1000, 30);
  addRow("STD_L1", site_single_, 1000, 2000, 30, odb::dbOrientType::MX);
  addRow("DBL_R", site_double_, 11000, 1000, 40);  // [11000..19000]
  addRow("STD_R0", site_single_, 11000, 1000, 40);
  addRow("STD_R1", site_single_, 11000, 2000, 40, odb::dbOrientType::MX);

  // Place a COVER instance overlapping default x=3800 on DBL_L so switch shifts
  // right into open slot between [3600..4000] and [5400..5800].
  odb::dbMaster* cov_m = tst::makeMaster(lib(), "COV_BLK", 400, kRowH, {});
  auto* cov_l = odb::dbInst::create(block(), cov_m, "u_cov_l");
  cov_l->setLocation(3600, 1000);
  cov_l->setPlacementStatus(odb::dbPlacementStatus::COVER);
  auto* cov_r = odb::dbInst::create(block(), cov_m, "u_cov_r");
  cov_r->setLocation(5400, 1000);
  cov_r->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  auto b = makeSwitchMaster("PSW_CUT", 1000, {200, 400, 400, 600});
  auto cell = makePowerCell(b);
  // 3 straps: left [4000..5200] (hits DBL_L), middle [8400..9000] (in macro
  // gap -> no switch!), right [14000..14600] (hits DBL_R).
  addSeededStrap(grid_.get(),
                 m2_,
                 600,
                 {
                     odb::Rect(4000, 1000, 5200, 3000),
                     odb::Rect(8400, 1000, 9000, 3000),
                     odb::Rect(14000, 1000, 14600, 3000),
                 });

  // Null control net -> switches placed with power pins connected, ctrl null.
  GridSwitchedPower gsp(grid_.get(), cell.get(), nullptr, kStar);
  gsp.build();

  auto switches = findPowerSwitchInsts(block());
  ASSERT_EQ(switches.size(), 2u);
  std::vector<int> xs;
  for (auto* sw : switches) {
    int x, y;
    sw->getLocation(x, y);
    xs.push_back(x);
    EXPECT_EQ(sw->getITerm(b.ctrl)->getNet(), nullptr);
    EXPECT_EQ(sw->getITerm(b.aon)->getNet(), vdd_);
    EXPECT_EQ(sw->getITerm(b.sw)->getNet(), vdd_sw_);
  }
  // Left switch shifted past cov_l [3600..4000] to 4000 (clear of cov_r at
  // 5400); right switch at 13800; middle gap has no switch.
  EXPECT_THAT(xs, UnorderedElementsAre(4000, 13800));
  gsp.ripup();

  // 2) L-shaped polygon core: bottom rows [1000..15000, 5000..7000] +
  //    top-left rows [1000..7000, 7000..9000]. Straps at x=4000 and x=10000:
  //    bottom row gets 2 switches, top row gets only 1 (at x=4000, none in
  //    the notch)!
  for (auto* r : block()->getRows()) {
    odb::dbRow::destroy(r);
  }
  block()->setCoreArea(odb::Rect(1000, 5000, 15000, 9000));
  addRow("L_DBL_0", site_double_, 1000, 5000, 70);
  addRow("L_STD_0", site_single_, 1000, 5000, 70);
  addRow("L_STD_1", site_single_, 1000, 6000, 70, odb::dbOrientType::MX);
  addRow("L_DBL_1", site_double_, 1000, 7000, 30, odb::dbOrientType::MX);
  addRow("L_STD_2", site_single_, 1000, 7000, 30);
  addRow("L_STD_3", site_single_, 1000, 8000, 30, odb::dbOrientType::MX);

  VoltageDomain l_dom(pdngen_.get(), block(), vdd_, vss_, {}, getLogger());
  l_dom.setSwitchedPower(vdd_sw_);
  CoreGrid l_grid(&l_dom, "LCoreGrid", true, {});
  auto b2 = makeSwitchMaster("PSW_LCORE", 1000, {200, 400, 800, 600});
  auto cell2 = makePowerCell(b2);
  addSeededStrap(
      &l_grid,
      m2_,
      600,
      {odb::Rect(4000, 5000, 4600, 9000), odb::Rect(10000, 5000, 10600, 9000)});

  GridSwitchedPower l_gsp(&l_grid, cell2.get(), ctrl_, kStar);
  l_gsp.build();

  std::vector<odb::Point> l_locs;
  for (auto* sw : findPowerSwitchInsts(block())) {
    int x, y;
    sw->getLocation(x, y);
    l_locs.emplace_back(x, y);
  }
  EXPECT_THAT(l_locs,
              UnorderedElementsAre(odb::Point(3800, 5000),
                                   odb::Point(9800, 5000),
                                   odb::Point(3800, 7000)));
}

// -------- End-to-end UPF-derived power switches (core STAR + region DAISY) ---

TEST_F(TestPowerCells, UpfDerivedCoreAndRegionPowerSwitchesBuildAndWireEndToEnd)
{
  // Two stacked double-height rows (R0 at y=1000, MX at y=3000) cut at the
  // region boundary x=11000 (mirroring initialize_floorplan around a UPF
  // domain area): core owns [1000..11000], SW_REG owns [11000..19000].
  for (int i = 0; i < 2; ++i) {
    const int y = 1000 + i * 2 * kRowH;
    const odb::dbOrientType orient
        = (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX;
    addRow(("DBL_CORE_" + std::to_string(i)).c_str(),
           site_double_,
           1000,
           y,
           50,
           orient);
    addRow(("STD_CORE_" + std::to_string(2 * i)).c_str(),
           site_single_,
           1000,
           y,
           50,
           odb::dbOrientType::R0);
    addRow(("STD_CORE_" + std::to_string(2 * i + 1)).c_str(),
           site_single_,
           1000,
           y + kRowH,
           50,
           odb::dbOrientType::MX);

    addRow(("DBL_REG_" + std::to_string(i)).c_str(),
           site_double_,
           11000,
           y,
           40,
           orient);
    addRow(("STD_REG_" + std::to_string(2 * i)).c_str(),
           site_single_,
           11000,
           y,
           40,
           odb::dbOrientType::R0);
    addRow(("STD_REG_" + std::to_string(2 * i + 1)).c_str(),
           site_single_,
           11000,
           y + kRowH,
           40,
           odb::dbOrientType::MX);
  }

  // Add a V1 tech via between M1 and M2 so followpins, switch always-on pins,
  // and M2 straps connect with real vias in writeToDb().
  tst::addVia(tech(), "VIA12_UPF", m1_, stack_.cuts[0], m2_, 50, 10);

  // Separate always-on, switched, and control nets for the region UPF domain.
  odb::dbNet* vin = makeNet("VIN", odb::dbSigType::POWER, true);
  odb::dbNet* vin_sw = makeNet("VIN_SW", odb::dbSigType::POWER, true);
  odb::dbNet* ctrl_reg = makeNet("nPWRUP_REG", odb::dbSigType::SIGNAL, false);

  // Shared switch macro used by both UPF power switches (exercises PowerCell
  // auto-import on PD_TOP and PDN-0209 reuse on PD_REG). Pin width 400 fits
  // cleanly on the 200-unit site grid inside 600-wide M2 straps.
  auto b = makeSwitchMaster("PSW_UPF_MACRO", 1000, {200, 400, 600, 600});

  // Top (core) UPF domain + power switch.
  auto* top_pd = odb::dbPowerDomain::create(block(), "PD_TOP");
  top_pd->setTop(true);
  auto* ps_core = odb::dbPowerSwitch::create(block(), "PS_CORE");
  ps_core->setLibCell(b.master);
  ps_core->addControlPort("sleep", ctrl_->getName());
  ps_core->addInSupplyPort("vin", vdd_->getName());
  ps_core->setOutSupplyPort("vout", vdd_sw_->getName());
  ps_core->addAcknowledgePort("ack", "ack_core", "");
  ps_core->addPortMap("sleep", b.ctrl);
  ps_core->addPortMap("vin", b.aon);
  ps_core->addPortMap("vout", b.sw);
  ps_core->addPortMap("ack", b.ack);
  top_pd->addPowerSwitch(ps_core);

  // Region UPF domain + power switch (linked via dbGroup -> dbRegion).
  const odb::Rect reg_box(11000, 1000, 19000, 5000);
  auto* region = odb::dbRegion::create(block(), "SW_REG");
  odb::dbBox::create(region, reg_box);
  auto* grp = odb::dbGroup::create(region, "SW_GRP");
  auto* reg_pd = odb::dbPowerDomain::create(block(), "PD_REG");
  reg_pd->setGroup(grp);
  auto* ps_reg = odb::dbPowerSwitch::create(block(), "PS_REG");
  ps_reg->setLibCell(b.master);
  ps_reg->addControlPort("sleep", ctrl_reg->getName());
  ps_reg->addInSupplyPort("vin", vin->getName());
  ps_reg->setOutSupplyPort("vout", vin_sw->getName());
  ps_reg->addAcknowledgePort("ack", "ack_reg", "");
  ps_reg->addPortMap("sleep", b.ctrl);
  ps_reg->addPortMap("vin", b.aon);
  ps_reg->addPortMap("vout", b.sw);
  ps_reg->addPortMap("ack", b.ack);
  reg_pd->addPowerSwitch(ps_reg);

  // Build both domains and grids strictly from UPF (nullptr switched_power,
  // powercell, and powercontrol).
  PdnGen pdn(db_.get(), getLogger());
  pdn.setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core_dom = pdn.findDomain("Core");
  ASSERT_NE(core_dom, nullptr);
  EXPECT_EQ(core_dom->getSwitchedPower(), vdd_sw_);
  ASSERT_NE(pdn.findSwitchedPowerCell("PSW_UPF_MACRO"), nullptr);

  pdn.makeCoreGrid(core_dom,
                   "Core",
                   StartsWith::kPower,
                   {},
                   {},
                   nullptr,
                   nullptr,
                   "STAR",
                   {});
  Grid* core_grid = pdn.findGrid("Core")[0];
  pdn.makeFollowpin(core_grid, m1_, 100, ExtensionMode::kCore);
  pdn.makeStrap(core_grid,
                m2_,
                600,
                400,
                4000,
                1000,
                0,
                false,
                StartsWith::kPower,
                ExtensionMode::kCore,
                {},
                false);
  pdn.makeConnect(core_grid, m1_, m2_, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  const std::string reg_dom_log = captureLog([&] {
    pdn.makeRegionVoltageDomain("SW_REG", vin, nullptr, vss_, {}, region);
  });
  EXPECT_THAT(reg_dom_log, HasSubstr("PDN-0209"));
  VoltageDomain* reg_dom = pdn.findDomain("SW_REG");
  ASSERT_NE(reg_dom, nullptr);
  EXPECT_EQ(reg_dom->getSwitchedPower(), vin_sw);

  pdn.makeCoreGrid(reg_dom,
                   "RegGrid",
                   StartsWith::kPower,
                   {},
                   {},
                   nullptr,
                   nullptr,
                   "DAISY",
                   {});
  Grid* reg_grid = pdn.findGrid("RegGrid")[0];
  pdn.makeFollowpin(reg_grid, m1_, 100, ExtensionMode::kCore);
  pdn.makeStrap(reg_grid,
                m2_,
                600,
                400,
                4000,
                1000,
                0,
                false,
                StartsWith::kPower,
                ExtensionMode::kCore,
                {},
                false);
  pdn.makeConnect(reg_grid, m1_, m2_, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn.buildGrids(/*trim=*/false);
  pdn.writeToDb(/*add_pins=*/false);

  // Partition generated PSW_* instances into core (no region) and SW_REG.
  std::vector<odb::dbInst*> core_switches;
  std::vector<odb::dbInst*> reg_switches;
  for (auto* inst : findPowerSwitchInsts(block())) {
    if (inst->getRegion() == region) {
      reg_switches.push_back(inst);
    } else {
      EXPECT_EQ(inst->getRegion(), nullptr);
      core_switches.push_back(inst);
    }
  }

  ASSERT_GE(core_switches.size(), 4u);
  ASSERT_GE(reg_switches.size(), 4u);

  // Core switches: STAR control network on ctrl_, VDD/VDD_SW/VSS, outside
  // SW_REG.
  for (auto* sw : core_switches) {
    EXPECT_EQ(sw->getMaster(), b.master);
    EXPECT_EQ(sw->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
    EXPECT_EQ(sw->getITerm(b.aon)->getNet(), vdd_);
    EXPECT_EQ(sw->getITerm(b.sw)->getNet(), vdd_sw_);
    EXPECT_EQ(sw->getITerm(b.gnd)->getNet(), vss_);
    EXPECT_EQ(sw->getITerm(b.ctrl)->getNet(), ctrl_);
    EXPECT_FALSE(reg_box.overlaps(sw->getBBox()->getBox()));
  }

  // Region switches: DAISY control network rooted at ctrl_reg, VIN/VIN_SW/VSS,
  // inside SW_REG, with internal ack nets feeding downstream switches and
  // dangling top-row ack pins cleaned up.
  int root_ctrl_count = 0;
  int chained_ctrl_count = 0;
  int dangling_ack_count = 0;
  odb::PtrSet<odb::dbNet> driven_ack_nets;
  for (auto* sw : reg_switches) {
    EXPECT_EQ(sw->getMaster(), b.master);
    EXPECT_EQ(sw->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
    EXPECT_EQ(sw->getITerm(b.aon)->getNet(), vin);
    EXPECT_EQ(sw->getITerm(b.sw)->getNet(), vin_sw);
    EXPECT_EQ(sw->getITerm(b.gnd)->getNet(), vss_);
    EXPECT_TRUE(reg_box.contains(sw->getBBox()->getBox()));

    odb::dbNet* ack_net = sw->getITerm(b.ack)->getNet();
    if (ack_net == nullptr) {
      ++dangling_ack_count;
    } else {
      driven_ack_nets.insert(ack_net);
    }
  }
  for (auto* sw : reg_switches) {
    odb::dbNet* cnet = sw->getITerm(b.ctrl)->getNet();
    if (cnet == ctrl_reg) {
      ++root_ctrl_count;
    } else {
      EXPECT_EQ(driven_ack_nets.count(cnet), 1u);
      ++chained_ctrl_count;
    }
  }
  EXPECT_EQ(root_ctrl_count, 1);
  EXPECT_EQ(chained_ctrl_count, static_cast<int>(reg_switches.size()) - 1);
  EXPECT_GE(dangling_ack_count, 2);

  // Switched and always-on power nets all received routed special wires and
  // M1<->M2 vias in ODB (connecting switch always-on pins and followpins to
  // their respective UPF-derived power straps).
  auto count_vias = [](odb::dbNet* net) {
    int vias = 0;
    for (auto* swire : net->getSWires()) {
      for (auto* sbox : swire->getWires()) {
        if (sbox->isVia()) {
          ++vias;
        }
      }
    }
    return vias;
  };
  EXPECT_GT(count_vias(vdd_), 0);
  EXPECT_GT(count_vias(vdd_sw_), 0);
  EXPECT_GT(count_vias(vin), 0);
  EXPECT_GT(count_vias(vin_sw), 0);

  // Ripping up cleans up all UPF-created power switches and daisy ack nets.
  pdn.ripUp(nullptr);
  EXPECT_TRUE(findPowerSwitchInsts(block()).empty());
  for (auto* net : block()->getNets()) {
    EXPECT_FALSE(net->getName().starts_with("PSW_"))
        << "Leaked daisy ack net: " << net->getName();
  }
}

// -------- End-to-end LEF parse round-trip --------

class TestPowerCellsFromLef : public tst::DbFixture
{
 protected:
  void loadLefString(const std::string& lef_text)
  {
    const std::filesystem::path lef_path
        = std::filesystem::path(::testing::TempDir())
          / "power_cells_roundtrip.lef";
    {
      std::ofstream out(lef_path);
      ASSERT_TRUE(out.good());
      out << lef_text;
    }
    odb::lefin reader(
        db_.get(), getLogger(), /*ignore_non_routing_layers=*/false);
    odb::dbLib* lib = reader.createTechAndLib("tech", "lib", lef_path.c_str());
    ASSERT_NE(lib, nullptr);
    tst::makeBlock(db_.get(), db_->getTech());
  }
};

TEST_F(TestPowerCellsFromLef, ParsesDoubleHeightSwitchMacroAndBuildsDaisyChain)
{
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

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M2

SITE unithd
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
END unithd

SITE unithddbl
  CLASS CORE ;
  SIZE 0.2 BY 2.0 ;
END unithddbl

MACRO POWER_SWITCH
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.0 BY 2.0 ;
  SITE unithddbl ;
  PIN VGND
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
        RECT 0.0 0.0 1.0 0.1 ;
    END
  END VGND
  PIN VPWR
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 0.0 0.9 1.0 1.1 ;
    END
  END VPWR
  PIN VDDG
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 0.2 0.4 0.8 0.6 ;
    END
  END VDDG
  PIN SLEEP
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
        RECT 0.1 0.1 0.2 0.2 ;
    END
  END SLEEP
  PIN SLEEP_OUT
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
        RECT 0.3 0.1 0.4 0.2 ;
    END
  END SLEEP_OUT
END POWER_SWITCH

END LIBRARY
)";

  loadLefString(lef);

  odb::dbTech* tech = db_->getTech();
  odb::dbLib* lib = db_->findLib("lib");
  odb::dbBlock* block = db_->getChip()->getBlock();
  block->setDieArea(odb::Rect(0, 0, 10000, 10000));
  block->setCoreArea(odb::Rect(1000, 1000, 9000, 9000));

  odb::dbSite* s_std = lib->findSite("unithd");
  odb::dbSite* s_dbl = lib->findSite("unithddbl");
  ASSERT_NE(s_std, nullptr);
  ASSERT_NE(s_dbl, nullptr);

  odb::dbRow::create(block,
                     "DBL_0",
                     s_dbl,
                     1000,
                     1000,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     40,
                     200);
  odb::dbRow::create(block,
                     "STD_0",
                     s_std,
                     1000,
                     1000,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     40,
                     200);
  odb::dbRow::create(block,
                     "STD_1",
                     s_std,
                     1000,
                     2000,
                     odb::dbOrientType::MX,
                     odb::dbRowDir::HORIZONTAL,
                     40,
                     200);

  odb::dbNet* vdd = odb::dbNet::create(block, "VDD");
  vdd->setSigType(odb::dbSigType::POWER);
  odb::dbNet* vdd_sw = odb::dbNet::create(block, "VDD_SW");
  vdd_sw->setSigType(odb::dbSigType::POWER);
  odb::dbNet* vss = odb::dbNet::create(block, "VSS");
  vss->setSigType(odb::dbSigType::GROUND);
  odb::dbNet* ctrl = odb::dbNet::create(block, "nPWRUP");

  odb::dbMaster* sw_master = db_->findMaster("POWER_SWITCH");
  ASSERT_NE(sw_master, nullptr);

  PdnGen pdngen(db_.get(), getLogger());
  VoltageDomain dom(&pdngen, block, vdd, vss, {}, getLogger());
  dom.setSwitchedPower(vdd_sw);
  CoreGrid grid(&dom, "Core", true, {});

  auto strap
      = std::make_unique<SeededStraps>(&grid, tech->findLayer("M2"), 600);
  strap->addSeedShape(vdd, odb::Rect(3000, 1000, 3600, 4000));
  strap->addSeedShape(vdd, odb::Rect(6000, 1000, 6600, 4000));
  grid.addStrap(std::move(strap));

  PowerCell cell(getLogger(),
                 sw_master,
                 sw_master->findMTerm("SLEEP"),
                 sw_master->findMTerm("SLEEP_OUT"),
                 sw_master->findMTerm("VPWR"),
                 sw_master->findMTerm("VDDG"),
                 sw_master->findMTerm("VGND"));

  GridSwitchedPower gsp(&grid, &cell, ctrl, kDaisy);
  gsp.build();

  odb::dbInst* sw0 = block->findInst("PSW_DBL_0_0");
  odb::dbInst* sw1 = block->findInst("PSW_DBL_0_1");
  ASSERT_NE(sw0, nullptr);
  ASSERT_NE(sw1, nullptr);
  int x0, y0, x1, y1;
  sw0->getLocation(x0, y0);
  sw1->getLocation(x1, y1);
  EXPECT_EQ(odb::Point(x0, y0), odb::Point(2800, 1000));
  EXPECT_EQ(odb::Point(x1, y1), odb::Point(5800, 1000));
  EXPECT_EQ(sw0->getOrient(), odb::dbOrientType::R0);
  EXPECT_EQ(sw1->getOrient(), odb::dbOrientType::R0);
  EXPECT_EQ(sw0->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
  EXPECT_EQ(sw1->getPlacementStatus(), odb::dbPlacementStatus::FIRM);
  for (odb::dbInst* sw : {sw0, sw1}) {
    EXPECT_EQ(sw->findITerm("VPWR")->getNet(), vdd_sw);
    EXPECT_EQ(sw->findITerm("VDDG")->getNet(), vdd);
    EXPECT_EQ(sw->findITerm("VGND")->getNet(), vss);
  }
  EXPECT_EQ(sw0->findITerm("SLEEP")->getNet(), ctrl);
  EXPECT_EQ(sw1->findITerm("SLEEP")->getNet(),
            sw0->findITerm("SLEEP_OUT")->getNet());
  EXPECT_EQ(sw1->findITerm("SLEEP_OUT")->getNet(), nullptr);
}

}  // namespace
}  // namespace pdn
