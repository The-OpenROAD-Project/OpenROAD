// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for Rings: two-layer and single-layer ring shape construction on
// rectangular and polygon domains, core/pad offsets and instance-orientation
// remapping, extend-to-boundary, die-area containment and deficit calculation,
// LEF layer specification checks, and reporting.

#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "PdnTest.h"
#include "domain.h"
#include "gmock/gmock.h"
#include "grid.h"
#include "grid_component.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "pdn/PdnGen.hh"
#include "polygon.h"
#include "rings.h"
#include "shape.h"
#include "spdlog/sinks/ostream_sink.h"
#include "tst/db_fixture.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"

namespace pdn {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::UnorderedElementsAre;

// Exposes protected Rings::areIntersectionsAllowed for direct assertion.
class TestableRings : public Rings
{
 public:
  using Rings::areIntersectionsAllowed;
  using Rings::Rings;
};

using ShapeTuple = std::
    tuple<odb::dbTechLayer*, odb::dbNet*, odb::Rect, odb::dbWireShapeType>;

class TestRings : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    stack_ = makeRoutingStack(4, /*min_width=*/100);
    // M1 = H, M2 = V, M3 = H, M4 = V
    h_layer_ = stack_.routing[2];  // M3 (HORIZONTAL)
    v_layer_ = stack_.routing[3];  // M4 (VERTICAL)

    vdd_ = makePowerNet("VDD", odb::dbSigType::POWER);
    vss_ = makePowerNet("VSS", odb::dbSigType::GROUND);

    block()->setDieArea(odb::Rect(0, 0, 20000, 20000));
    block()->setCoreArea(odb::Rect(4000, 4000, 16000, 16000));

    pdngen_ = std::make_unique<PdnGen>(db_.get(), getLogger());
    domain_ = std::make_unique<VoltageDomain>(pdngen_.get(),
                                              block(),
                                              vdd_,
                                              vss_,
                                              std::vector<odb::dbNet*>{},
                                              getLogger());
    core_grid_ = std::make_unique<CoreGrid>(domain_.get(),
                                            "Core",
                                            /*start_with_power=*/true,
                                            std::vector<odb::dbTechLayer*>{});
  }

  odb::dbNet* makePowerNet(const char* name, odb::dbSigType sig_type)
  {
    odb::dbNet* net = odb::dbNet::create(block(), name);
    net->setSigType(sig_type);
    net->setSpecial();
    return net;
  }

  odb::dbLib* lib() { return *db_->getLibs().begin(); }

  odb::dbRow* addCoreRow(int x, int y, int width, int height)
  {
    odb::dbSite* site = lib()->findSite("core_site");
    if (site == nullptr) {
      site = odb::dbSite::create(lib(), "core_site");
      site->setWidth(100);
      site->setHeight(height);
      site->setClass(odb::dbSiteClass::CORE);
    }
    const std::string name = "ROW_" + std::to_string(row_id_++);
    return odb::dbRow::create(block(),
                              name.c_str(),
                              site,
                              x,
                              y,
                              odb::dbOrientType::R0,
                              odb::dbRowDir::HORIZONTAL,
                              width / 100,
                              100);
  }

  odb::dbInst* placePad(const char* name,
                        odb::dbMaster* master,
                        int x,
                        int y,
                        odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    odb::dbInst* inst = odb::dbInst::create(block(), master, name);
    inst->setOrient(orient);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    return inst;
  }

  static std::vector<ShapeTuple> collectShapes(const Rings& ring)
  {
    std::vector<ShapeTuple> out;
    for (const auto& [layer, shapes] : ring.getShapes()) {
      for (const auto& shape : shapes) {
        out.emplace_back(
            layer, shape->getNet(), shape->getRect(), shape->getType());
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

  RoutingStack stack_;
  odb::dbTechLayer* h_layer_ = nullptr;
  odb::dbTechLayer* v_layer_ = nullptr;
  odb::dbNet* vdd_ = nullptr;
  odb::dbNet* vss_ = nullptr;
  std::unique_ptr<PdnGen> pdngen_;
  std::unique_ptr<VoltageDomain> domain_;
  std::unique_ptr<CoreGrid> core_grid_;
  int row_id_ = 0;
};

// -------- Construction, accessors, and getTotalWidth --------

TEST_F(TestRings, AccessorsReportTypeLayersAndIntersectionPolicy)
{
  TestableRings two_layer(
      core_grid_.get(),
      Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
      Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  EXPECT_EQ(two_layer.type(), GridComponent::kRing);
  EXPECT_THAT(two_layer.getLayers(), ElementsAre(h_layer_, v_layer_));
  EXPECT_FALSE(two_layer.areIntersectionsAllowed());

  TestableRings single_layer(
      core_grid_.get(),
      Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
      Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200});
  EXPECT_THAT(single_layer.getLayers(), ElementsAre(h_layer_, h_layer_));
  EXPECT_TRUE(single_layer.areIntersectionsAllowed());
}

TEST_F(TestRings, GetTotalWidthAccountsForLayerDirectionsAndNetCount)
{
  // Horizontal layer0 (width 400, spacing 200), vertical layer1 (width 600,
  // spacing 300). With 2 nets (VDD, VSS): hor = 400*2 + 200*1 = 1000, ver =
  // 600*2 + 300*1 = 1500.
  Rings h_first(core_grid_.get(),
                Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
                Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  int hor = -1;
  int ver = -1;
  h_first.getTotalWidth(hor, ver);
  EXPECT_EQ(hor, 1000);
  EXPECT_EQ(ver, 1500);

  // Reversed argument order (vertical layer0, horizontal layer1) must produce
  // the same hor and ver totals.
  Rings v_first(core_grid_.get(),
                Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300},
                Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200});
  v_first.getTotalWidth(hor, ver);
  EXPECT_EQ(hor, 1000);
  EXPECT_EQ(ver, 1500);

  // Restricting to 1 net removes the spacing term.
  h_first.setNets({vdd_});
  h_first.getTotalWidth(hor, ver);
  EXPECT_EQ(hor, 400);
  EXPECT_EQ(ver, 600);
}

TEST_F(TestRings, GetTotalWidthSingleLayerVerticalDoesNotSwapAsymmetricWidths)
{
  // Single-layer ring on a VERTICAL layer: makeShapes assigns layer0 to
  // horizontal sides and layer1 to vertical sides, so getTotalWidth must match.
  Rings single_v(core_grid_.get(),
                 Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200},
                 Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  int hor = -1;
  int ver = -1;
  single_v.getTotalWidth(hor, ver);
  EXPECT_EQ(hor, 1000);
  EXPECT_EQ(ver, 1500);
}

TEST_F(TestRings, GetTotalWidthWithZeroNetsIsZero)
{
  // An unconnected macro InstanceGrid has 0 nets.
  odb::dbMaster* macro = tst::makeMaster(
      lib(), "MACRO_UNCONN", 1000, 1000, {}, odb::dbMasterType::BLOCK);
  odb::dbInst* inst = odb::dbInst::create(block(), macro, "u_unconn");
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  InstanceGrid empty_grid(domain_.get(), "EmptyMacro", true, inst, {});
  ASSERT_EQ(empty_grid.getNets(true).size(), 0u);

  Rings ring(&empty_grid,
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  int hor = -1;
  int ver = -1;
  ring.getTotalWidth(hor, ver);
  EXPECT_EQ(hor, 0);
  EXPECT_EQ(ver, 0);
}

// -------- setOffset and instance orientation remapping --------

TEST_F(TestRings, SetOffsetOnCoreGridPreservesEdges)
{
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setOffset({.left = 100, .bottom = 200, .right = 300, .top = 400});
  const EdgeSpec& off = ring.getOffset();
  EXPECT_EQ(off.left, 100);
  EXPECT_EQ(off.bottom, 200);
  EXPECT_EQ(off.right, 300);
  EXPECT_EQ(off.top, 400);
}

TEST_F(TestRings, SetOffsetOnInstanceGridRemapsByOrientation)
{
  odb::dbMaster* macro = tst::makeMaster(
      lib(), "MACRO_RING", 2000, 1000, {}, odb::dbMasterType::BLOCK);

  struct Case
  {
    const char* name;
    odb::dbOrientType orient;
    EdgeSpec expected;
  };

  // Input as-drawn offset: {left=100, bottom=200, right=300, top=400}.
  const EdgeSpec drawn{.left = 100, .bottom = 200, .right = 300, .top = 400};
  const std::vector<Case> cases = {
      {
          .name = "m_r0",
          .orient = odb::dbOrientType::R0,
          .expected = {.left = 100, .bottom = 200, .right = 300, .top = 400},
      },
      {
          .name = "m_my",
          .orient = odb::dbOrientType::MY,
          .expected = {.left = 300, .bottom = 200, .right = 100, .top = 400},
      },
      {
          .name = "m_mx",
          .orient = odb::dbOrientType::MX,
          .expected = {.left = 100, .bottom = 400, .right = 300, .top = 200},
      },
      {
          .name = "m_r180",
          .orient = odb::dbOrientType::R180,
          .expected = {.left = 300, .bottom = 400, .right = 100, .top = 200},
      },
      {
          .name = "m_r90",
          .orient = odb::dbOrientType::R90,
          .expected = {.left = 400, .bottom = 100, .right = 200, .top = 300},
      },
      {
          .name = "m_r270",
          .orient = odb::dbOrientType::R270,
          .expected = {.left = 200, .bottom = 300, .right = 400, .top = 100},
      },
      {
          .name = "m_mxr90",
          .orient = odb::dbOrientType::MXR90,
          .expected = {.left = 200, .bottom = 100, .right = 400, .top = 300},
      },
      {
          .name = "m_myr90",
          .orient = odb::dbOrientType::MYR90,
          .expected = {.left = 400, .bottom = 300, .right = 200, .top = 100},
      },
  };

  for (const auto& c : cases) {
    odb::dbInst* inst = odb::dbInst::create(block(), macro, c.name);
    inst->setOrient(c.orient);
    inst->setLocation(6000, 6000);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    InstanceGrid ig(domain_.get(), c.name, true, inst, {});
    Rings ring(&ig,
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    ring.setOffset(drawn);

    EXPECT_EQ(ring.getOffset().left, c.expected.left) << c.name;
    EXPECT_EQ(ring.getOffset().bottom, c.expected.bottom) << c.name;
    EXPECT_EQ(ring.getOffset().right, c.expected.right) << c.name;
    EXPECT_EQ(ring.getOffset().top, c.expected.top) << c.name;
  }
}

// -------- setPadOffset --------

TEST_F(TestRings, SetPadOffsetWithPadRingComputesOffsetFromInnerPadEdge)
{
  // Die: [0, 0, 20000, 20000], Core: [4000, 4000, 16000, 16000].
  // Place pads along all 4 sides giving pad ring inner area [1000, 1200, 18500,
  // 19000].
  odb::dbMaster* pad = tst::makeMaster(
      lib(), "IO_PAD", 1000, 1000, {}, odb::dbMasterType::PAD);
  placePad("p_west", pad, 0, 9000);       // xMax = 1000
  placePad("p_east", pad, 18500, 9000);   // xMin = 18500
  placePad("p_south", pad, 9000, 200);    // yMax = 1200
  placePad("p_north", pad, 9000, 19000);  // yMin = 19000

  // Construct domain after placing pads so populatePadRingInnerArea sees them.
  VoltageDomain dom(pdngen_.get(), block(), vdd_, vss_, {}, getLogger());
  CoreGrid grid(&dom, "Core", true, {});

  // hor_width = 400*2 + 200 = 1000, ver_width = 600*2 + 300 = 1500.
  Rings ring(&grid,
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  const std::string log = captureLog([&] {
    ring.setPadOffset({.left = 200, .bottom = 300, .right = 400, .top = 500});
  });

  EXPECT_THAT(log, Not(HasSubstr("PDN-0105")));
  // left   = (4000 - 1000) - 200 - 1500 = 1300
  // bottom = (4000 - 1200) - 300 - 1000 = 1500
  // right  = (18500 - 16000) - 400 - 1500 = 600
  // top    = (19000 - 16000) - 500 - 1000 = 1500
  EXPECT_EQ(ring.getOffset().left, 1300);
  EXPECT_EQ(ring.getOffset().bottom, 1500);
  EXPECT_EQ(ring.getOffset().right, 600);
  EXPECT_EQ(ring.getOffset().top, 1500);
}

TEST_F(TestRings, SetPadOffsetWithoutPadsUsesDieArea)
{
  // No pads -> getPadRingInnerArea() is unset -> uses die [0, 0, 20000, 20000].
  // Core is [4000, 4000, 16000, 16000], hor=1000, ver=1000.
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  const std::string log = captureLog([&] {
    ring.setPadOffset({.left = 500, .bottom = 600, .right = 700, .top = 800});
  });

  EXPECT_THAT(log, Not(HasSubstr("PDN-0105")));
  EXPECT_EQ(ring.getOffset().left, 4000 - 0 - 500 - 1000);
  EXPECT_EQ(ring.getOffset().bottom, 4000 - 0 - 600 - 1000);
  EXPECT_EQ(ring.getOffset().right, 20000 - 16000 - 700 - 1000);
  EXPECT_EQ(ring.getOffset().top, 20000 - 16000 - 800 - 1000);
}

TEST_F(TestRings, SetPadOffsetWhenCoreEqualsPadsInnerWarnsPdn0105AndUsesDieArea)
{
  // When core == die and no pads exist, pads_inner falls back to die == core,
  // triggering PDN-0105.
  block()->setCoreArea(block()->getDieArea());

  VoltageDomain dom(pdngen_.get(), block(), vdd_, vss_, {}, getLogger());
  CoreGrid grid(&dom, "Core", true, {});

  Rings ring(&grid,
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  const std::string log = captureLog([&] {
    ring.setPadOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});
  });

  EXPECT_THAT(log, HasSubstr("PDN-0105"));
  // core == die, hor=ver=1000, pad_offset=500 => offset = 0 - 500 - 1000 =
  // -1500.
  EXPECT_EQ(ring.getOffset().left, -1500);
  EXPECT_EQ(ring.getOffset().bottom, -1500);
  EXPECT_EQ(ring.getOffset().right, -1500);
  EXPECT_EQ(ring.getOffset().top, -1500);
}

// -------- checkLayerSpecifications (LEF rules + manufacturing grid) --------

TEST_F(TestRings, CheckLayerSpecsAcceptsValidConfiguration)
{
  h_layer_->setMinWidth(200);
  h_layer_->setMaxWidth(2000);
  h_layer_->setSpacing(150);
  v_layer_->setMinWidth(200);
  v_layer_->setMaxWidth(2000);
  v_layer_->setSpacing(150);

  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});
  EXPECT_NO_THROW(ring.checkLayerSpecifications());
}

TEST_F(TestRings,
       CheckLayerSpecsRejectsWidthSpacingWidthTableAndMfgGridViolations)
{
  h_layer_->setMinWidth(200);
  h_layer_->setMaxWidth(1000);
  h_layer_->setSpacing(200);
  v_layer_->setMinWidth(200);
  v_layer_->setMaxWidth(1000);
  v_layer_->setSpacing(200);

  // Below min width on layer0 -> PDN-0106.
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 100, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0106");
  }

  // Above max width on layer1 -> PDN-0107.
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 1200, .spacing = 200});
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0107");
  }

  // Below min spacing on layer1 -> PDN-0108.
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 100});
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0108");
  }

  // Width not a multiple of 2 * mfg grid (kManufacturingGrid=5 => 2*grid=10) ->
  // PDN-0117.
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 405, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0117");
  }

  // Spacing off manufacturing grid (5) -> PDN-0118.
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 203},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0118");
  }

  // Core offset off manufacturing grid (5) on each side -> PDN-0191.
  for (const EdgeSpec& bad_offset : std::vector<EdgeSpec>{
           {.left = 101, .bottom = 100, .right = 100, .top = 100},
           {.left = 100, .bottom = 102, .right = 100, .top = 100},
           {.left = 100, .bottom = 100, .right = 103, .top = 100},
           {.left = 100, .bottom = 100, .right = 100, .top = 104},
       }) {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    ring.setOffset(bad_offset);
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0191");
  }

  // LEF58 WIDTHTABLE restriction on h_layer_ -> PDN-0114.
  auto* wt = odb::dbTechLayerWidthTableRule::create(h_layer_);
  wt->addWidth(200);
  wt->addWidth(600);
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0114");
  }
  {
    Rings ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 600, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
    EXPECT_NO_THROW(ring.checkLayerSpecifications());
  }
}

// -------- checkDieArea and getDieAreaDeficit --------

TEST_F(TestRings, CheckDieAreaPassesWhenDieIsEmptyOrRingFitsExactly)
{
  // Empty die area (block created directly without setDieArea).
  {
    auto raw_db = makeUniqueDb();
    odb::dbTech* t = tst::makeTech(raw_db.get());
    t->setManufacturingGrid(kManufacturingGrid);
    tst::makeLib(raw_db.get(), t);
    odb::dbChip* chip = odb::dbChip::create(raw_db.get(), t);
    odb::dbBlock* blk = odb::dbBlock::create(chip, "empty_die_block");
    blk->setDefUnits(t->getDbUnitsPerMicron());
    auto* m1 = tst::addRoutingLayer(
        t, "M1", {.direction = odb::dbTechLayerDir::HORIZONTAL, .width = 100});
    auto* m2 = tst::addRoutingLayer(
        t, "M2", {.direction = odb::dbTechLayerDir::VERTICAL, .width = 100});
    auto* vdd = odb::dbNet::create(blk, "VDD");
    vdd->setSigType(odb::dbSigType::POWER);
    auto* vss = odb::dbNet::create(blk, "VSS");
    vss->setSigType(odb::dbSigType::GROUND);
    blk->setCoreArea(odb::Rect(1000, 1000, 5000, 5000));
    ASSERT_TRUE(Region(blk->getDieAreaPolygon()).isEmpty());
    PdnGen local_pdn(raw_db.get(), getLogger());
    VoltageDomain dom(&local_pdn, blk, vdd, vss, {}, getLogger());
    CoreGrid grid(&dom, "Core", true, {});
    Rings ring(&grid,
               Rings::Layer{.layer = m1, .width = 400, .spacing = 200},
               Rings::Layer{.layer = m2, .width = 400, .spacing = 200});
    ring.setOffset({.left = 2000, .bottom = 2000, .right = 2000, .top = 2000});
    EXPECT_NO_THROW(ring.checkLayerSpecifications());
  }

  // Exact fit: core [4000..16000], die [0..20000], hor=ver=1000, offset=3000
  // => ring outer edges land exactly on [0, 0, 20000, 20000].
  Rings exact(core_grid_.get(),
              Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
              Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  exact.setOffset({.left = 3000, .bottom = 3000, .right = 3000, .top = 3000});
  EXPECT_NO_THROW(exact.checkLayerSpecifications());
}

TEST_F(TestRings, CheckDieAreaOutsideErrorsPdn0351OrWarnsPdn0239WhenAllowed)
{
  // Core [4000..16000], die [0..20000], hor=ver=1000.
  // Offset left=3500 (500 past left), top=3200 (200 past top).
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setOffset({.left = 3500, .bottom = 1000, .right = 1000, .top = 3200});

  EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0351");

  // With -allow_out_of_die, checkLayerSpecifications warns PDN-0239 instead.
  ring.setAllowOutsideDieArea();
  const std::string log = captureLog([&] { ring.checkLayerSpecifications(); });
  EXPECT_THAT(log, HasSubstr("PDN-0239"));
}

TEST_F(TestRings, CheckDieAreaCatchesPolygonNotchAndCutCornerOverruns)
{
  // Case 1: L-shaped die and L-shaped core rows where ring overruns into notch.
  // Die: [0..10000, 0..10000] minus top-right [6000..10000, 6000..10000].
  block()->setDieArea(odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {10000, 0},
      {10000, 6000},
      {6000, 6000},
      {6000, 10000},
      {0, 10000},
  }));
  // L-shaped core rows inside the L-die with 500 margin along notch walls.
  addCoreRow(1000, 1000, 8000, 4500);  // [1000..9000, 1000..5500]
  addCoreRow(1000, 5500, 4500, 3500);  // [1000..5500, 5500..9000]

  // Ring needs offset 200 + total width 600 = 800 > 500 notch margin ->
  // PDN-0351.
  Rings notch_ring(
      core_grid_.get(),
      Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 200},
      Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 200});
  notch_ring.setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
  EXPECT_LOGGER_ERROR(notch_ring.checkLayerSpecifications(), "PDN-0351");

  // Case 2: Cut-corner die where every rectangular core side has ample margin,
  // but ONLY the outer top-right corner square falls outside the cut corner.
  // Exercises the xbounds==0 && ybounds==0 fallback in getDieAreaDeficit().
  for (auto* row : block()->getRows()) {
    odb::dbRow::destroy(row);
  }
  block()->setDieArea(odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {10000, 0},
      {10000, 8000},
      {8000, 8000},
      {8000, 10000},
      {0, 10000},
  }));
  // Rectangular core [2000..8000, 2000..8000]: right edge has 2000 room to
  // x=10000 (below y=8000), top edge has 2000 room to y=10000 (left of x=8000),
  // but the top-right corner square [8000..8800, 8000..8800] is outside the
  // die!
  block()->setCoreArea(odb::Rect(2000, 2000, 8000, 8000));

  Rings corner_ring(
      core_grid_.get(),
      Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 200},
      Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 200});
  corner_ring.setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
  EXPECT_LOGGER_ERROR(corner_ring.checkLayerSpecifications(), "PDN-0351");
}

TEST_F(TestRings, CheckDieAreaOnInstanceGridChecksBlockDieArea)
{
  // Place a macro close to the left die edge x=0 so its ring falls outside die.
  odb::dbMaster* macro = odb::dbMaster::create(lib(), "MACRO_EDGE");
  macro->setType(odb::dbMasterType::BLOCK);
  macro->setWidth(2000);
  macro->setHeight(2000);
  odb::dbMTerm::create(
      macro, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbMTerm::create(
      macro, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  macro->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), macro, "u_edge");
  inst->findITerm("VDD")->connect(vdd_);
  inst->findITerm("VSS")->connect(vss_);
  inst->setLocation(200, 5000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  InstanceGrid ig(domain_.get(), "MacroGrid", true, inst, {});
  Rings ring(&ig,
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  // Needs 1100 left, only 200 available.
  ring.setOffset({.left = 100, .bottom = 100, .right = 100, .top = 100});

  EXPECT_LOGGER_ERROR(ring.checkLayerSpecifications(), "PDN-0351");
}

// -------- makeShapes --------

TEST_F(TestRings, MakeShapesTwoLayerRectangularRingBuildsExactNestedGeometry)
{
  // Core [4000, 4000, 16000, 16000], uniform offset 500 -> inner [3500, 3500,
  // 16500, 16500]. h_layer (M3): width=400, spacing=200 (pitch=600). v_layer
  // (M4): width=600, spacing=300 (pitch=900). Nets order
  // (start_with_power=true): index 0 = VDD, index 1 = VSS.
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // Index 0 (VDD) inner outline: [3500, 3500, 16500, 16500]
  //   H bottom: y=[3100, 3500], x=[3500-600, 16500+600] = [2900, 17100]
  //   H top:    y=[16500, 16900], x=[2900, 17100]
  //   V left:   x=[2900, 3500], y=[3500-400, 16500+400] = [3100, 16900]
  //   V right:  x=[16500, 17100], y=[3100, 16900]
  // Index 1 (VSS) bloated by {other_step=900, step=600} for H & {step=900,
  // other_step=600} for V
  //   -> inner outline [2600, 2900, 17400, 17100]
  //   H bottom: y=[2500, 2900], x=[2600-600, 17400+600] = [2000, 18000]
  //   H top:    y=[17100, 17500], x=[2000, 18000]
  //   V left:   x=[2000, 2600], y=[2900-400, 17100+400] = [2500, 17500]
  //   V right:  x=[17400, 18000], y=[2500, 17500]
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(2900, 3100, 17100, 3500), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(2900, 16500, 17100, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(2900, 3100, 3500, 16900), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16500, 3100, 17100, 16900), kRing),
          ShapeTuple(h_layer_, vss_, odb::Rect(2000, 2500, 18000, 2900), kRing),
          ShapeTuple(
              h_layer_, vss_, odb::Rect(2000, 17100, 18000, 17500), kRing),
          ShapeTuple(v_layer_, vss_, odb::Rect(2000, 2500, 2600, 17500), kRing),
          ShapeTuple(
              v_layer_, vss_, odb::Rect(17400, 2500, 18000, 17500), kRing)));

  // Two-layer ring shapes are not locked.
  for (const auto& [layer, shapes] : ring.getShapes()) {
    for (const auto& shape : shapes) {
      EXPECT_FALSE(shape->isLocked());
    }
  }

  // Reversed layer argument order (vertical first, horizontal second) must
  // generate identical shapes.
  Rings reversed(core_grid_.get(),
                 Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300},
                 Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200});
  reversed.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});
  reversed.makeShapes({});
  EXPECT_THAT(collectShapes(reversed),
              ::testing::UnorderedElementsAreArray(collectShapes(ring)));
}

TEST_F(TestRings, MakeShapesStartWithGroundAndThreeNetsOrder)
{
  odb::dbNet* vdd2 = makePowerNet("VDD2", odb::dbSigType::POWER);
  VoltageDomain dom3(pdngen_.get(), block(), vdd_, vss_, {vdd2}, getLogger());
  CoreGrid grid3(&dom3, "Core3", /*start_with_power=*/false, {});

  // Core [4000..16000], offset 0, width 200, spacing 100 (pitch 300).
  // start_with_power=false => order is VSS (inner), VDD (middle), VDD2 (outer).
  Rings ring(&grid3,
             Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 100},
             Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 100});
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // Check the 3 bottom horizontal shapes to verify nesting order.
  std::vector<ShapeTuple> bottom_h;
  for (const auto& t : collectShapes(ring)) {
    if (std::get<0>(t) == h_layer_ && std::get<2>(t).yMax() <= 4000) {
      bottom_h.push_back(t);
    }
  }
  EXPECT_THAT(
      bottom_h,
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vss_, odb::Rect(3800, 3800, 16200, 4000), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(3500, 3500, 16500, 3700), kRing),
          ShapeTuple(
              h_layer_, vdd2, odb::Rect(3200, 3200, 16800, 3400), kRing)));
}

TEST_F(TestRings,
       MakeShapesSingleLayerRingLocksShapesAndSupportsAsymmetricWidths)
{
  // Single-layer ring on VERTICAL layer with asymmetric layer0 (H) vs layer1
  // (V).
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  ring.setNets({vdd_});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});
  ring.makeShapes({});

  // All 4 sides live on v_layer_ and every shape is locked.
  ASSERT_EQ(ring.getShapes().size(), 1u);
  ASSERT_EQ(ring.getShapes().count(v_layer_), 1u);
  for (const auto& shape : ring.getShapes().at(v_layer_)) {
    EXPECT_TRUE(shape->isLocked());
  }

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(v_layer_, vdd_, odb::Rect(2900, 3100, 17100, 3500), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(2900, 16500, 17100, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(2900, 3100, 3500, 16900), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16500, 3100, 17100, 16900), kRing)));
}

TEST_F(TestRings, MakeShapesNegativeOffsetPlacesRingInsideCore)
{
  // Core [4000..16000], negative offset -1000 => inner [5000..15000].
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 100},
             Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 100});
  ring.setNets({vdd_});
  ring.setOffset(
      {.left = -1000, .bottom = -1000, .right = -1000, .top = -1000});
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(4800, 4800, 15200, 5000), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(4800, 15000, 15200, 15200), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(4800, 4800, 5000, 15200), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(15000, 4800, 15200, 15200), kRing)));
}

TEST_F(TestRings,
       MakeShapesPolygonCoreLShapeExtendsConvexAndClipsConcaveCorners)
{
  // L-shaped core built from two rows spanning [2000..14000, 2000..14000]:
  //   bottom bar: [2000..14000, 2000..8000]
  //   top-left:   [2000..8000,  8000..14000]
  // Concave corner sits at (8000, 8000).
  block()->setCoreArea(odb::Rect(2000, 2000, 14000, 14000));
  addCoreRow(2000, 2000, 12000, 6000);
  addCoreRow(2000, 8000, 6000, 6000);

  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setOffset({.left = 0, .bottom = 0, .right = 0, .top = 0});
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // The 6 edges of the L-core:
  // - Bottom H edge (2000..14000, y=2000): both ends convex -> x=[1600, 14400],
  // y=[1600, 2000]
  // - Top-right step H edge (8000..14000, y=8000): left is CONCAVE (no
  // extend!), right is convex -> x=[8000, 14400], y=[8000, 8400]
  // - Top-left H edge (2000..8000, y=14000): both ends convex -> x=[1600,
  // 8400], y=[14000, 14400]
  // - Left V edge (x=2000, 2000..14000): both ends convex -> x=[1600, 2000],
  // y=[1600, 14400]
  // - Right-bottom V edge (x=14000, 2000..8000): both ends convex -> x=[14000,
  // 14400], y=[1600, 8400]
  // - Right-top step V edge (x=8000, 8000..14000): bottom is CONCAVE (no
  // extend!), top is convex -> x=[8000, 8400], y=[8000, 14400]
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(1600, 1600, 14400, 2000), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(8000, 8000, 14400, 8400), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(1600, 14000, 8400, 14400), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(1600, 1600, 2000, 14400), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(14000, 1600, 14400, 8400), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(8000, 8000, 8400, 14400), kRing)));

  // Multi-net (VDD + VSS) L-shaped ring: verify outer VSS ring wraps around
  // inner VDD ring cleanly at the concave notch (8000, 8000) without crossing
  // VDD! Pitch = width 400 + spacing 200 = 600.
  Rings two_net_l(
      core_grid_.get(),
      Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
      Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  two_net_l.setOffset({.left = 0, .bottom = 0, .right = 0, .top = 0});
  two_net_l.makeShapes({});
  // Collect all VSS shapes and verify: (a) 6 edges exist, (b) concave step
  // segments start at (8600, 8600) instead of intruding into VDD at (8000,
  // 8000).
  std::vector<ShapeTuple> vss_l;
  for (const auto& t : collectShapes(two_net_l)) {
    if (std::get<1>(t) == vss_) {
      vss_l.push_back(t);
    }
  }
  EXPECT_THAT(
      vss_l,
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vss_, odb::Rect(1000, 1000, 15000, 1400), kRing),
          ShapeTuple(h_layer_, vss_, odb::Rect(8600, 8600, 15000, 9000), kRing),
          ShapeTuple(
              h_layer_, vss_, odb::Rect(1000, 14600, 9000, 15000), kRing),
          ShapeTuple(v_layer_, vss_, odb::Rect(1000, 1000, 1400, 15000), kRing),
          ShapeTuple(
              v_layer_, vss_, odb::Rect(14600, 1000, 15000, 9000), kRing),
          ShapeTuple(
              v_layer_, vss_, odb::Rect(8600, 8600, 9000, 15000), kRing)));
}

TEST_F(TestRings, MakeShapesUShapedCoreAndLShapedOverlapMacroRing)
{
  // U-shaped core: bottom bar [2000..16000, 2000..6000], left leg
  // [2000..6000, 6000..14000], right leg [12000..16000, 6000..14000].
  // Notch is [6000..12000, 6000..14000].
  block()->setCoreArea(odb::Rect(2000, 2000, 16000, 14000));
  addCoreRow(2000, 2000, 14000, 4000);
  addCoreRow(2000, 6000, 4000, 4000);
  addCoreRow(2000, 10000, 4000, 4000);
  addCoreRow(12000, 6000, 4000, 4000);
  addCoreRow(12000, 10000, 4000, 4000);

  Rings u_ring(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  u_ring.setNets({vdd_});
  u_ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // 8 edges of the U-shape; notch floor (6000..12000, y=6000..6400) has BOTH
  // ends concave so it does not extend into the legs!
  EXPECT_THAT(
      collectShapes(u_ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(1600, 1600, 16400, 2000), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(6000, 6000, 12000, 6400), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(1600, 14000, 6400, 14400), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(11600, 14000, 16400, 14400), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(1600, 1600, 2000, 14400), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16000, 1600, 16400, 14400), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(6000, 6000, 6400, 14400), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(11600, 6000, 12000, 14400), kRing)));

  // L-shaped OVERLAP macro rotated R90:
  // Master [0..6000]x[0..4000] with bottom [0..6000]x[0..2000] & left
  // [0..2000]x[2000..4000]. Placed at (5000, 5000) with R90 -> occupies
  // [5000..9000, 5000..11000] with notch at [5000..7000, 7000..11000]!
  odb::dbTechLayer* overlap = odb::dbTechLayer::create(
      tech(), "OVERLAP", odb::dbTechLayerType::OVERLAP);
  odb::dbMaster* l_mac = odb::dbMaster::create(lib(), "L_MAC_R90");
  l_mac->setType(odb::dbMasterType::BLOCK);
  l_mac->setWidth(6000);
  l_mac->setHeight(4000);
  odb::dbBox::create(l_mac, overlap, 0, 0, 6000, 2000);
  odb::dbBox::create(l_mac, overlap, 0, 2000, 2000, 4000);
  odb::dbMTerm::create(
      l_mac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  l_mac->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), l_mac, "u_l_r90");
  inst->findITerm("VDD")->connect(vdd_);
  inst->setOrient(odb::dbOrientType::R90);
  inst->setLocation(5000, 5000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  InstanceGrid ig(domain_.get(), "LMacR90", true, inst, {});
  Rings mac_ring(&ig,
                 Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 100},
                 Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 100});
  mac_ring.setNets({vdd_});
  mac_ring.makeShapes({});

  // 6 edges tracing the rotated L-outline (concave corner at (7000, 7000)):
  EXPECT_THAT(
      collectShapes(mac_ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(4800, 4800, 9200, 5000), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(4800, 7000, 7000, 7200), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(6800, 11000, 9200, 11200), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(4800, 4800, 5000, 7200), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(6800, 7000, 7000, 11200), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(9000, 4800, 9200, 11200), kRing)));
}

TEST_F(TestRings, MakeShapesExtendToBoundaryReachesDieAndClearsOnRebuild)
{
  // Core [4000..16000], Die [0..20000], offset 500, width 400.
  // Inner outline [3500..16500]. Horizontal strips extend all the way to x=[0,
  // 20000]; vertical strips extend all the way to y=[0, 20000].
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});
  ring.setExtendToBoundary(true);
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(0, 3100, 20000, 3500), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(0, 16500, 20000, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(3100, 0, 3500, 20000), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16500, 0, 16900, 20000), kRing)));

  // Disabling extend_to_boundary and calling makeShapes() clears previous
  // shapes and rebuilds unextended corners.
  ring.setExtendToBoundary(false);
  ring.makeShapes({});
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(3100, 3100, 16900, 3500), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(3100, 16500, 16900, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(3100, 3100, 3500, 16900), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16500, 3100, 16900, 16900), kRing)));
}

TEST_F(TestRings, MakeShapesExtendToBoundaryOnPolygonDieFollowsNotchBoundary)
{
  // L-shaped die: [0..16000, 0..16000] minus [10000..16000, 10000..16000].
  block()->setDieArea(odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {16000, 0},
      {16000, 10000},
      {10000, 10000},
      {10000, 16000},
      {0, 16000},
  }));
  // L-shaped core inside it with matching coreArea bounding box:
  block()->setCoreArea(odb::Rect(2000, 2000, 14000, 14000));
  addCoreRow(2000, 2000, 12000, 6000);  // [2000..14000, 2000..8000]
  addCoreRow(2000, 8000, 6000, 6000);   // [2000..8000,  8000..14000]

  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setExtendToBoundary(true);
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // Top-left H edge at y=[14000..14400] stops at the notch wall x=10000 (not
  // 16000)! Right-bottom V edge at x=[14000..14400] stops at the notch ceiling
  // y=10000!
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(0, 1600, 16000, 2000), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(0, 8000, 16000, 8400), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(0, 14000, 10000, 14400), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(1600, 0, 2000, 16000), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(14000, 0, 14400, 10000), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(8000, 0, 8400, 16000), kRing)));
}

TEST_F(TestRings, MakeShapesOnFlippedInstanceGridAppliesRemappedOffsets)
{
  // Macro 2000x1000 placed at (6000, 6000) with MY flip => occupies
  // [6000..8000, 6000..7000]. As-drawn offset {left=100, bottom=200, right=300,
  // top=400} remaps under MY to {left=300, bottom=200, right=100, top=400} =>
  // inner [5700, 5800, 8100, 7400].
  odb::dbMaster* macro = odb::dbMaster::create(lib(), "MACRO_MY");
  macro->setType(odb::dbMasterType::BLOCK);
  macro->setWidth(2000);
  macro->setHeight(1000);
  odb::dbMTerm::create(
      macro, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  macro->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), macro, "u_my");
  inst->findITerm("VDD")->connect(vdd_);
  inst->setOrient(odb::dbOrientType::MY);
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  InstanceGrid ig(domain_.get(), "MacroMY", true, inst, {});
  Rings ring(&ig,
             Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 100},
             Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 100});
  ring.setNets({vdd_});
  ring.setOffset({.left = 100, .bottom = 200, .right = 300, .top = 400});
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(5500, 5600, 8300, 5800), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(5500, 7400, 8300, 7600), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(5500, 5600, 5700, 7600), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(8100, 5600, 8300, 7600), kRing)));
}

TEST_F(TestRings, MakeShapesOnRotatedR90MacroAsymmetricOffsetsAndPartialPadRing)
{
  // 1) Rectangular 2000x1000 macro placed at (6000, 6000) rotated R90 =>
  // occupies [6000..7000, 6000..8000]. As-drawn offset {100, 200, 300, 400}
  // remaps under R90 to {top=400, left=100, bottom=200, right=300} =>
  // inner [5600, 5900, 7200, 8300].
  odb::dbMaster* macro = odb::dbMaster::create(lib(), "MACRO_R90");
  macro->setType(odb::dbMasterType::BLOCK);
  macro->setWidth(2000);
  macro->setHeight(1000);
  odb::dbMTerm::create(
      macro, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  macro->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), macro, "u_r90");
  inst->findITerm("VDD")->connect(vdd_);
  inst->setOrient(odb::dbOrientType::R90);
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  InstanceGrid ig(domain_.get(), "MacroR90", true, inst, {});
  Rings ring(&ig,
             Rings::Layer{.layer = h_layer_, .width = 200, .spacing = 100},
             Rings::Layer{.layer = v_layer_, .width = 200, .spacing = 100});
  ring.setNets({vdd_});
  ring.setOffset({.left = 100, .bottom = 200, .right = 300, .top = 400});
  ring.makeShapes({});

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(5400, 5700, 7400, 5900), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(5400, 8300, 7400, 8500), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(5400, 5700, 5600, 8500), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(7200, 5700, 7400, 8500), kRing)));

  // 2) Partial pad ring (pads on NORTH and SOUTH only -> EAST/WEST fall back
  // to die edges [0..20000]): verify asymmetric setPadOffset computes exact
  // offsets on all 4 sides independently.
  odb::dbMaster* pad_m = odb::dbMaster::create(lib(), "PAD_PARTIAL");
  pad_m->setType(odb::dbMasterType::PAD);
  pad_m->setWidth(2000);
  pad_m->setHeight(1000);
  pad_m->setFrozen();
  auto* pad_s = odb::dbInst::create(block(), pad_m, "u_pad_s");
  pad_s->setLocation(9000, 0);
  pad_s->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  auto* pad_n = odb::dbInst::create(block(), pad_m, "u_pad_n");
  pad_n->setLocation(9000, 19000);
  pad_n->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  // Recreate domain so pad_ring_inner_area_ sees [0, 1000, 20000, 19000].
  VoltageDomain partial_dom(
      pdngen_.get(), block(), vdd_, vss_, {}, getLogger());
  CoreGrid partial_cg(&partial_dom, "PartialPadCore", true, {});
  Rings pring(&partial_cg,
              Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
              Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  pring.setNets({vdd_});
  pring.setPadOffset({.left = 200, .bottom = 300, .right = 400, .top = 500});
  // Core [4000..16000], pads_inner [0, 1000, 20000, 19000], ring width 400:
  // left = 4000 - (0 + 200) - 400 = 3400
  // bottom = 4000 - (1000 + 300) - 400 = 2300
  // right = (20000 - 400) - 16000 - 400 = 3200
  // top = (19000 - 500) - 16000 - 400 = 2100
  const EdgeSpec& off = pring.getOffset();
  EXPECT_EQ(off.left, 3400);
  EXPECT_EQ(off.bottom, 2300);
  EXPECT_EQ(off.right, 3200);
  EXPECT_EQ(off.top, 2100);
}

// -------- Obstructions (make = makeShapes + cutShapes + getObstructions)
// --------

TEST_F(TestRings, MakeWithRoutingObstructionCutsRingArmWithLayerSpacing)
{
  // Layer spacing on h_layer_ (M3) is 200; min width 100.
  h_layer_->setSpacing(200);
  v_layer_->setSpacing(200);

  // Core [4000..16000], offset 500 -> inner [3500..16500].
  // Width 400 -> top H side is [3100, 16500, 16900, 16900].
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});

  Shape::ShapeTreeMap shapes;
  Shape::ObstructionTreeMap obstructions;

  // Routing obstruction on M3 spanning x=[9000, 11000] across the top side.
  auto obs_h = std::make_shared<Shape>(
      h_layer_, odb::Rect(9000, 16400, 11000, 17000), Shape::kFixed);
  obs_h->setObstruction(obs_h->getRect());
  obstructions[h_layer_].insert(obs_h);

  // Obstruction on M1 (different layer) crossing the bottom side -> ignored.
  auto obs_other_layer = std::make_shared<Shape>(
      stack_.routing[0], odb::Rect(9000, 3000, 11000, 3600), Shape::kFixed);
  obs_other_layer->setObstruction(obs_other_layer->getRect());
  obstructions[stack_.routing[0]].insert(obs_other_layer);

  // Vertical obstruction on M4 crossing the left vertical side y=[9000..11000],
  // AND full-side wipeout obstruction on M4 covering the entire right side.
  auto obs_v_left = std::make_shared<Shape>(
      v_layer_, odb::Rect(3000, 9000, 3600, 11000), Shape::kFixed);
  obs_v_left->setObstruction(obs_v_left->getRect());
  obstructions[v_layer_].insert(obs_v_left);
  auto obs_v_right = std::make_shared<Shape>(
      v_layer_, odb::Rect(16400, 3000, 17000, 17000), Shape::kFixed);
  obs_v_right->setObstruction(obs_v_right->getRect());
  obstructions[v_layer_].insert(obs_v_right);

  EXPECT_TRUE(ring.make(shapes, obstructions));

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // Top H side [3100..16900] cut -> [3100..8800] & [11200..16900];
  // Left V side [3100..16900] cut -> [3100..8800] & [11200..16900];
  // Right V side completely wiped out; bottom H side intact.
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(3100, 3100, 16900, 3500), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(3100, 16500, 8800, 16900), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(11200, 16500, 16900, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(3100, 3100, 3500, 8800), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(3100, 11200, 3500, 16900), kRing)));

  // Ring shapes are also registered into the shared shapes & obstructions
  // trees.
  EXPECT_EQ(shapes[h_layer_].size(), 3u);
  EXPECT_EQ(shapes[v_layer_].size(), 2u);
  EXPECT_EQ(obstructions[h_layer_].size(),
            4u);  // 1 initial obs + 3 ring shapes
  EXPECT_EQ(obstructions[v_layer_].size(),
            4u);  // 2 initial obs + 2 ring shapes
}

TEST_F(TestRings, MakeIgnoresOwnGridObsAndCutsAroundOtherGridObs)
{
  h_layer_->setSpacing(200);
  v_layer_->setSpacing(200);

  odb::dbMaster* macro = tst::makeMaster(
      lib(), "MACRO_OBS", 2000, 2000, {}, odb::dbMasterType::BLOCK);
  odb::dbInst* inst = odb::dbInst::create(block(), macro, "u_obs");
  inst->setLocation(9000, 16000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  InstanceGrid other_grid(domain_.get(), "OtherMacro", true, inst, {});

  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});

  Shape::ShapeTreeMap shapes;
  Shape::ObstructionTreeMap obstructions;

  // GridObsShape belonging to core_grid_ on the bottom side -> ignored.
  obstructions[h_layer_].insert(std::make_shared<GridObsShape>(
      h_layer_, odb::Rect(9000, 3000, 11000, 3600), core_grid_.get()));
  // GridObsShape belonging to other_grid on the top side -> cuts top side.
  obstructions[h_layer_].insert(std::make_shared<GridObsShape>(
      h_layer_, odb::Rect(9000, 16400, 11000, 17000), &other_grid));

  ring.make(shapes, obstructions);

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(3100, 3100, 16900, 3500), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(3100, 16500, 8800, 16900), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(11200, 16500, 16900, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(3100, 3100, 3500, 16900), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16500, 3100, 16900, 16900), kRing)));
}

TEST_F(TestRings, MakeSingleLayerRingWithObstructionKeepsCornersAndCutsTopSide)
{
  h_layer_->setSpacing(200);

  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});

  Shape::ShapeTreeMap shapes;
  Shape::ObstructionTreeMap obstructions;

  auto obs = std::make_shared<Shape>(
      h_layer_, odb::Rect(9000, 16400, 11000, 17000), Shape::kFixed);
  obs->setObstruction(obs->getRect());
  obstructions[h_layer_].insert(obs);

  ring.make(shapes, obstructions);

  constexpr auto kRing = odb::dbWireShapeType::RING;
  // Same-layer corners remain intact (areIntersectionsAllowed() == true), while
  // the top side is split around the external obstruction.
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(3100, 3100, 16900, 3500), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(3100, 16500, 8800, 16900), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(11200, 16500, 16900, 16900), kRing),
          ShapeTuple(h_layer_, vdd_, odb::Rect(3100, 3100, 3500, 16900), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(16500, 3100, 16900, 16900), kRing)));
}

TEST_F(TestRings, MakeWithSameNetPadObsPreservesSideAndDiffNetObsCutsSide)
{
  h_layer_->setSpacing(200);
  v_layer_->setSpacing(200);

  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  ring.setNets({vdd_});
  ring.setOffset({.left = 500, .bottom = 500, .right = 500, .top = 500});

  Shape::ShapeTreeMap shapes;
  Shape::ObstructionTreeMap obstructions;

  // Same-net pad metal overlapping bottom side -> allowed to merge, NOT cut.
  auto same_net_pad
      = std::make_shared<Shape>(h_layer_,
                                vdd_,
                                odb::Rect(9000, 3000, 11000, 3600),
                                odb::dbWireShapeType::NONE);
  same_net_pad->setShapeType(Shape::kPadObs);
  same_net_pad->setObstruction(same_net_pad->getRect());
  obstructions[h_layer_].insert(same_net_pad);

  // Different-net (VSS) pad metal overlapping top side -> MUST cut VDD ring
  // side.
  auto diff_net_pad
      = std::make_shared<Shape>(h_layer_,
                                vss_,
                                odb::Rect(9000, 16400, 11000, 17000),
                                odb::dbWireShapeType::NONE);
  diff_net_pad->setShapeType(Shape::kPadObs);
  diff_net_pad->setObstruction(diff_net_pad->getRect());
  obstructions[h_layer_].insert(diff_net_pad);

  ring.make(shapes, obstructions);

  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      collectShapes(ring),
      UnorderedElementsAre(
          ShapeTuple(h_layer_, vdd_, odb::Rect(3100, 3100, 16900, 3500), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(3100, 16500, 8800, 16900), kRing),
          ShapeTuple(
              h_layer_, vdd_, odb::Rect(11200, 16500, 16900, 16900), kRing),
          ShapeTuple(v_layer_, vdd_, odb::Rect(3100, 3100, 3500, 16900), kRing),
          ShapeTuple(
              v_layer_, vdd_, odb::Rect(16500, 3100, 16900, 16900), kRing)));
}

// -------- report --------

TEST_F(TestRings, ReportFormatsOffsetsAndLayersInMicrons)
{
  Rings ring(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 600, .spacing = 300});
  ring.setOffset({.left = 100, .bottom = 200, .right = 300, .top = 400});

  const std::string log = captureLog([&] { ring.report(); });
  EXPECT_THAT(log, HasSubstr("Left: 0.1000"));
  EXPECT_THAT(log, HasSubstr("Bottom: 0.2000"));
  EXPECT_THAT(log, HasSubstr("Right: 0.3000"));
  EXPECT_THAT(log, HasSubstr("Top: 0.4000"));
  EXPECT_THAT(log, HasSubstr("Layer: M3"));
  EXPECT_THAT(log, HasSubstr("Width: 0.4000"));
  EXPECT_THAT(log, HasSubstr("Spacing: 0.2000"));
  EXPECT_THAT(log, HasSubstr("Layer: M4"));
  EXPECT_THAT(log, HasSubstr("Width: 0.6000"));
  EXPECT_THAT(log, HasSubstr("Spacing: 0.3000"));
}

// -------- End-to-end LEF parse round-trip --------

class TestRingsFromLef : public tst::DbFixture
{
 protected:
  void loadLefString(const std::string& lef_text)
  {
    const std::filesystem::path lef_path
        = std::filesystem::path(::testing::TempDir()) / "rings_roundtrip.lef";
    {
      std::ofstream out(lef_path);
      ASSERT_TRUE(out.good());
      out << lef_text;
    }
    odb::lefin reader(
        db_.get(), getLogger(), /*ignore_non_routing_layers=*/false);
    odb::dbTech* tech = reader.createTech("tech", lef_path.c_str());
    ASSERT_NE(tech, nullptr);
    tst::makeLib(db_.get(), tech);
    tst::makeBlock(db_.get(), tech);
  }
};

TEST_F(TestRingsFromLef, EnforcesLefWidthTableSpacingTableAndBuildsRing)
{
  const std::string lef = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;

UNITS
  DATABASE MICRONS 1000 ;
END UNITS

MANUFACTURINGGRID 0.005 ;

PROPERTYDEFINITIONS
  LAYER LEF58_WIDTHTABLE STRING ;
END PROPERTYDEFINITIONS

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
  MAXWIDTH 1.0 ;
  SPACING 0.1 ;
  PROPERTY LEF58_WIDTHTABLE "WIDTHTABLE 0.2 0.4 ;" ;
END M1

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
  MAXWIDTH 1.0 ;
  SPACINGTABLE
    PARALLELRUNLENGTH 0.0
    WIDTH 0.0 0.1
    WIDTH 0.35 0.3 ;
END M2

END LIBRARY
)";

  loadLefString(lef);

  odb::dbTech* tech = db_->getTech();
  odb::dbBlock* block = db_->getChip()->getBlock();
  block->setDieArea(odb::Rect(0, 0, 10000, 10000));
  block->setCoreArea(odb::Rect(2000, 2000, 8000, 8000));

  odb::dbNet* vdd = odb::dbNet::create(block, "VDD");
  vdd->setSigType(odb::dbSigType::POWER);
  odb::dbNet* vss = odb::dbNet::create(block, "VSS");
  vss->setSigType(odb::dbSigType::GROUND);

  PdnGen pdngen(db_.get(), getLogger());
  VoltageDomain domain(&pdngen, block, vdd, vss, {}, getLogger());
  CoreGrid grid(&domain, "Core", true, {});

  odb::dbTechLayer* m1 = tech->findLayer("M1");
  odb::dbTechLayer* m2 = tech->findLayer("M2");
  ASSERT_NE(m1, nullptr);
  ASSERT_NE(m2, nullptr);

  // Width 300 on M1 violates LEF58 WIDTHTABLE {0.2, 0.4} -> PDN-0114.
  {
    Rings bad_wt(&grid,
                 Rings::Layer{.layer = m1, .width = 300, .spacing = 200},
                 Rings::Layer{.layer = m2, .width = 400, .spacing = 300});
    EXPECT_LOGGER_ERROR(bad_wt.checkLayerSpecifications(), "PDN-0114");
  }

  // Width 400 on M2 requires spacing >= 300 from SPACINGTABLE -> 200 errors
  // PDN-0108.
  {
    Rings bad_sp(&grid,
                 Rings::Layer{.layer = m1, .width = 400, .spacing = 200},
                 Rings::Layer{.layer = m2, .width = 400, .spacing = 200});
    EXPECT_LOGGER_ERROR(bad_sp.checkLayerSpecifications(), "PDN-0108");
  }

  // Valid widths and spacings pass and produce exact 8 nested ring shapes:
  // Core [2000..8000], offset 200 -> inner [1800..8200].
  // M1 (H): w=400, s=200 (pitch 600); M2 (V): w=400, s=300 (pitch 700).
  Rings valid(&grid,
              Rings::Layer{.layer = m1, .width = 400, .spacing = 200},
              Rings::Layer{.layer = m2, .width = 400, .spacing = 300});
  valid.setOffset({.left = 200, .bottom = 200, .right = 200, .top = 200});
  EXPECT_NO_THROW(valid.checkLayerSpecifications());
  valid.makeShapes({});
  std::vector<ShapeTuple> lef_shapes;
  for (const auto& [layer, shapes] : valid.getShapes()) {
    for (const auto& shape : shapes) {
      lef_shapes.emplace_back(
          layer, shape->getNet(), shape->getRect(), shape->getType());
    }
  }
  constexpr auto kRing = odb::dbWireShapeType::RING;
  EXPECT_THAT(
      lef_shapes,
      UnorderedElementsAre(
          ShapeTuple(m1, vdd, odb::Rect(1400, 1400, 8600, 1800), kRing),
          ShapeTuple(m1, vdd, odb::Rect(1400, 8200, 8600, 8600), kRing),
          ShapeTuple(m2, vdd, odb::Rect(1400, 1400, 1800, 8600), kRing),
          ShapeTuple(m2, vdd, odb::Rect(8200, 1400, 8600, 8600), kRing),
          ShapeTuple(m1, vss, odb::Rect(700, 800, 9300, 1200), kRing),
          ShapeTuple(m1, vss, odb::Rect(700, 8800, 9300, 9200), kRing),
          ShapeTuple(m2, vss, odb::Rect(700, 800, 1100, 9200), kRing),
          ShapeTuple(m2, vss, odb::Rect(8900, 800, 9300, 9200), kRing)));
}

// Mutation-audit property test: exact X and Y micron deficit reported in
// PDN-0351 for asymmetric overruns and for a corner-only overhang (where
// xbounds == 0 && ybounds == 0 triggers the outside-bbox fallback).
TEST_F(TestRings, DieAreaDeficitReportsExactXYMicronsAndCornerFallback)
{
  // Case A: Asymmetric X (left 0.3 um, right 0.1 um -> max 0.3) and Y
  // (bottom 0.2 um, top fits -> max 0.2).
  // Core [1000..9000, 1000..9000], Die [400..9500, 200..9700].
  // 1 net (VDD) -> hor_width=400, ver_width=400.
  block()->setDieArea(odb::Rect(400, 200, 9500, 9700));
  block()->setCoreArea(odb::Rect(1000, 1000, 9000, 9000));
  Rings asym(core_grid_.get(),
             Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
             Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  asym.setNets({vdd_});
  asym.setOffset({.left = 500, .bottom = 600, .right = 200, .top = 100});
  const std::string asym_log = captureLog([&] {
    EXPECT_LOGGER_ERROR(asym.checkLayerSpecifications(), "PDN-0351");
  });
  EXPECT_THAT(asym_log, HasSubstr("0.3 um in X and 0.2 um in Y"));

  // Case B: Corner-only overhang on an L-shaped die with notch
  // [10200..12000, 10200..12000]. Every core edge [2000..10000] has 2000 DBU
  // margin (>= offset 100 + width 400 = 500), so edge deficits are (0, 0),
  // while the top-right ring corner [10100..10500, 10100..10500] protrudes
  // 300 DBU (0.3 um) into the notch in both X and Y.
  block()->setDieArea(odb::Polygon({
      {0, 0},
      {12000, 0},
      {12000, 10200},
      {10200, 10200},
      {10200, 12000},
      {0, 12000},
  }));
  block()->setCoreArea(odb::Rect(2000, 2000, 10000, 10000));
  Rings corner(core_grid_.get(),
               Rings::Layer{.layer = h_layer_, .width = 400, .spacing = 200},
               Rings::Layer{.layer = v_layer_, .width = 400, .spacing = 200});
  corner.setNets({vdd_});
  corner.setOffset({.left = 100, .bottom = 100, .right = 100, .top = 100});
  const std::string corner_log = captureLog([&] {
    EXPECT_LOGGER_ERROR(corner.checkLayerSpecifications(), "PDN-0351");
  });
  EXPECT_THAT(corner_log, HasSubstr("0.3 um in X and 0.3 um in Y"));
}

}  // namespace
}  // namespace pdn
