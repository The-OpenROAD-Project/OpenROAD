// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for Straps, FollowPins, PadDirectConnectionStraps,
// MacroEdgeConnectionStraps, and RepairChannelStraps: layer/spec checks,
// offset types, extension modes, snap-to-grid, polygon clipping, mirrored
// sweeps, followpin rail inference (row patterns, multi-height, hybrid,
// asymmetric pins, RIGHTWAYONGRIDONLY), pad edge & over-pad connections with
// refinement, macro edge connections (rect & L-shaped OVERLAP macros), and
// repair channel discovery, bisection, width tables, and grid repair.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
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

// Helper subclass to expose protected Straps methods for direct tests.
class TestableStraps : public Straps
{
 public:
  using Straps::checkLayerOffsetSpecification;
  using Straps::clipToExtent;
  using Straps::Straps;
};

class TestStrapsSuite : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    // 6 routing layers: M1(H), M2(V), M3(H), M4(V), M5(H), M6(V)
    stack_ = makeRoutingStack(6, /*min_width=*/100);
    for (int i = 0; i < 5; ++i) {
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
  odb::dbTechLayer* m(int level) const { return stack_.routing[level - 1]; }
  odb::dbTechLayer* v(int level) const { return stack_.cuts[level - 1]; }

  odb::dbNet* makeSpecialNet(const char* name, odb::dbSigType type)
  {
    odb::dbNet* net = odb::dbNet::create(block(), name);
    net->setSigType(type);
    net->setSpecial();
    return net;
  }

  odb::dbSite* getOrCreateSite(const std::string& name, int width, int height)
  {
    odb::dbSite* site = lib()->findSite(name.c_str());
    if (site == nullptr) {
      site = odb::dbSite::create(lib(), name.c_str());
      site->setWidth(width);
      site->setHeight(height);
      site->setClass(odb::dbSiteClass::CORE);
    }
    return site;
  }

  odb::dbRow* addRow(const char* name,
                     odb::dbSite* site,
                     int x,
                     int y,
                     int num_sites,
                     odb::dbOrientType orient = odb::dbOrientType::R0,
                     odb::dbRowDir dir = odb::dbRowDir::HORIZONTAL)
  {
    const int step = (dir == odb::dbRowDir::HORIZONTAL) ? site->getWidth()
                                                        : site->getHeight();
    return odb::dbRow::create(
        block(), name, site, x, y, orient, dir, num_sites, step);
  }

  odb::dbTrackGrid* addTrackGrid(odb::dbTechLayer* layer,
                                 bool horizontal,
                                 int origin,
                                 int count,
                                 int step)
  {
    odb::dbTrackGrid* tg = block()->findTrackGrid(layer);
    if (tg == nullptr) {
      tg = odb::dbTrackGrid::create(block(), layer);
    }
    if (horizontal) {
      tg->addGridPatternY(origin, count, step);
    } else {
      tg->addGridPatternX(origin, count, step);
    }
    return tg;
  }

  odb::dbMaster* makeStdCellMaster(const char* name,
                                   odb::dbSite* site,
                                   int w,
                                   int h,
                                   odb::dbTechLayer* rail_layer,
                                   int vss_y0,
                                   int vss_y1,
                                   int vdd_y0,
                                   int vdd_y1,
                                   int x0 = 0,
                                   int x1 = -1)
  {
    if (x1 < 0) {
      x1 = w;
    }
    odb::dbMaster* master = odb::dbMaster::create(lib(), name);
    master->setType(odb::dbMasterType::CORE);
    master->setWidth(w);
    master->setHeight(h);
    master->setSite(site);
    auto add_pin
        = [&](const char* pname, odb::dbSigType sig, int py0, int py1) {
            odb::dbMTerm* mt = odb::dbMTerm::create(
                master, pname, odb::dbIoType::INOUT, sig);
            odb::dbMPin* mp = odb::dbMPin::create(mt);
            odb::dbBox::create(mp, rail_layer, x0, py0, x1, py1);
          };
    add_pin("VSS", odb::dbSigType::GROUND, vss_y0, vss_y1);
    add_pin("VDD", odb::dbSigType::POWER, vdd_y0, vdd_y1);
    master->setFrozen();
    return master;
  }

  // Create a pad cell master + placed FIRM instance.
  odb::dbInst* makePadInst(const char* master_name,
                           const char* inst_name,
                           int x,
                           int y,
                           int w,
                           int h,
                           const std::vector<std::tuple<std::string,
                                                        odb::dbSigType,
                                                        odb::dbTechLayer*,
                                                        odb::Rect,
                                                        odb::dbNet*>>& pins,
                           odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    odb::dbMaster* master = lib()->findMaster(master_name);
    if (master == nullptr) {
      master = odb::dbMaster::create(lib(), master_name);
      master->setType(odb::dbMasterType::PAD_POWER);
      master->setWidth(w);
      master->setHeight(h);
      for (const auto& [pname, sig, layer, rect, net] : pins) {
        odb::dbMTerm* mt = master->findMTerm(pname.c_str());
        if (mt == nullptr) {
          mt = odb::dbMTerm::create(
              master, pname.c_str(), odb::dbIoType::INOUT, sig);
        }
        odb::dbMPin* mp = odb::dbMPin::create(mt);
        odb::dbBox::create(
            mp, layer, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
      }
      master->setFrozen();
    }
    odb::dbInst* inst = odb::dbInst::create(block(), master, inst_name);
    inst->setOrient(orient);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    for (const auto& [pname, sig, layer, rect, net] : pins) {
      if (net != nullptr) {
        if (auto* iterm = inst->findITerm(pname.c_str())) {
          iterm->connect(net);
        }
      }
    }
    return inst;
  }

  std::string captureLog(const std::function<void()>& fn)
  {
    std::ostringstream oss;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(oss);
    getLogger()->addSink(sink);
    fn();
    getLogger()->removeSink(sink);
    return oss.str();
  }

  RoutingStack stack_;
  std::vector<odb::dbTechVia*> vias_;
  odb::dbNet* vdd_ = nullptr;
  odb::dbNet* vss_ = nullptr;
  std::unique_ptr<PdnGen> pdngen_;
  std::unique_ptr<VoltageDomain> domain_;
};

// ---------------------------------------------------------------------------
// 1. Straps: specs, validation errors, auto-spacing, offset types, reports
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, StrapsCheckSpecsOffsetTypesAndReport)
{
  CoreGrid cg(domain_.get(), "core", false, {});

  // Auto-spacing when spacing == 0 and pitch != 0:
  // pitch = 2000, net_count = 2, width = 200 => spacing = 2000/2 - 200 = 800.
  Straps auto_sp(&cg, m(1), /*width=*/200, /*pitch=*/2000, /*spacing=*/0);
  EXPECT_EQ(auto_sp.getSpacing(), 800);
  EXPECT_EQ(auto_sp.getStrapGroupWidth(), 2 * 200 + 800);
  EXPECT_TRUE(auto_sp.isHorizontal());
  EXPECT_EQ(auto_sp.type(), GridComponent::kStrap);
  EXPECT_NO_THROW(auto_sp.checkLayerSpecifications());

  // Non-divisible auto-spacing snaps DOWN to manufacturing grid (5):
  // pitch = 1007, net_count = 2, width = 200 -> 1007/2 - 200 = 303 -> 300.
  Straps rounded_sp(&cg, m(1), 200, 1007, 0);
  EXPECT_EQ(rounded_sp.getSpacing(), 300);

  // Off-manufacturing-grid checks for width (2*mfg_grid), spacing, pitch, and
  // offset.
  {
    Straps bad_w(&cg, m(1), 201, 2000, 200);
    EXPECT_LOGGER_ERROR(bad_w.checkLayerSpecifications(), "PDN-0117");
    Straps bad_s(&cg, m(1), 200, 2000, 201);
    EXPECT_LOGGER_ERROR(bad_s.checkLayerSpecifications(), "PDN-0118");
    Straps bad_p(&cg, m(1), 200, 2001, 200);
    EXPECT_LOGGER_ERROR(bad_p.checkLayerSpecifications(), "PDN-0191");
    Straps bad_o(&cg, m(1), 200, 2000, 200);
    bad_o.setOffset(101, StrapOffsetType::kFirst);
    EXPECT_LOGGER_ERROR(bad_o.checkLayerSpecifications(), "PDN-0191");
  }

  // Null layer early return.
  Straps null_layer(&cg, nullptr, 200, 2000, 200);
  EXPECT_NO_THROW(null_layer.checkLayerSpecifications());

  // Unknown direction -> PDN-0187.
  Straps no_dir(&cg, m(1), 200, 2000, 200);
  no_dir.setDirection(odb::dbTechLayerDir::NONE);
  EXPECT_LOGGER_ERROR(no_dir.checkLayerSpecifications(), "PDN-0187");

  // Snap to grid without a track grid -> PDN-0215.
  Straps no_tg(&cg, m(1), 200, 2000, 200);
  no_tg.setSnapToGrid(true);
  EXPECT_LOGGER_ERROR(no_tg.checkLayerSpecifications(), "PDN-0215");

  // Pitch too small (strap_width + spacing = 600 + 200 = 800 > 700) ->
  // PDN-0175.
  Straps bad_pitch(&cg, m(1), 200, /*pitch=*/700, /*spacing=*/200);
  EXPECT_LOGGER_ERROR(bad_pitch.checkLayerSpecifications(), "PDN-0175");

  // Offset + group_width exceeds core width (16000) -> PDN-0185.
  Straps bad_off(&cg, m(2), 200, 2000, 200);
  bad_off.setOffset(15800, StrapOffsetType::kFirst);
  EXPECT_LOGGER_ERROR(bad_off.checkLayerSpecifications(), "PDN-0185");
  // allow_out_of_core_ expands grid_area to die max (18000 width) -> passes.
  bad_off.setAllowOutsideCoreArea(true);
  EXPECT_NO_THROW(bad_off.checkLayerSpecifications());

  // setExtend(kPadRing) when no pads placed -> PDN-0242.
  EXPECT_LOGGER_ERROR(auto_sp.setExtend(ExtensionMode::kPadRing), "PDN-0242");

  // All 5 StrapOffsetType modes on width=200, spacing=300, group_width=700.
  Straps off(&cg, m(1), 200, 2000, 300, /*number_of_straps=*/3);
  off.setOffset(1000, StrapOffsetType::kStart);
  EXPECT_EQ(off.getOffset(), 1000 + 100);
  off.setOffset(1000, StrapOffsetType::kFirst);
  EXPECT_EQ(off.getOffset(), 1000);
  off.setOffset(1000, StrapOffsetType::kCenter);
  EXPECT_EQ(off.getOffset(), 1000 + 100 - 350);
  off.setOffset(1000, StrapOffsetType::kLast);
  EXPECT_EQ(off.getOffset(), 1000 + 200 - 700);
  off.setOffset(1000, StrapOffsetType::kEnd);
  EXPECT_EQ(off.getOffset(), 1000 + 100 - 700);

  off.setStrapStartEnd(2500, 17500);
  EXPECT_EQ(off.getExtendMode(), ExtensionMode::kFixed);
  EXPECT_EQ(off.getStrapStart(), 2500);
  EXPECT_EQ(off.getStrapEnd(), 17500);

  off.setExtendDistance(400);
  EXPECT_EQ(off.getExtendDistance(), 400);
  off.setNets({vdd_});

  const std::string rep = captureLog([&] { off.report(); });
  EXPECT_THAT(rep, HasSubstr("Number of strap sets: 3"));
  EXPECT_THAT(rep, HasSubstr("Nets: VDD"));
}

// ---------------------------------------------------------------------------
// 2. Straps: extension modes, snap-to-grid, ring avoidance, polygon clip, flip
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, StrapsExtensionModesSnapAndRingAvoidance)
{
  // Place pads on all 4 sides BEFORE constructing VoltageDomain so
  // pad_ring_inner_area_ is populated.
  makePadInst("PAD_N",
              "pad_n",
              8000,
              19000,
              1000,
              1000,
              {{"VDD", odb::dbSigType::POWER, m(2), {0, 0, 1000, 1000}, vdd_}});
  makePadInst("PAD_S",
              "pad_s",
              8000,
              0,
              1000,
              1000,
              {{"VDD", odb::dbSigType::POWER, m(2), {0, 0, 1000, 1000}, vdd_}});
  makePadInst("PAD_W",
              "pad_w",
              0,
              8000,
              1000,
              1000,
              {{"VDD", odb::dbSigType::POWER, m(1), {0, 0, 1000, 1000}, vdd_}});
  makePadInst("PAD_E",
              "pad_e",
              19000,
              8000,
              1000,
              1000,
              {{"VDD", odb::dbSigType::POWER, m(1), {0, 0, 1000, 1000}, vdd_}});

  auto pad_dom = std::make_unique<VoltageDomain>(pdngen_.get(),
                                                 block(),
                                                 vdd_,
                                                 vss_,
                                                 std::vector<odb::dbNet*>{},
                                                 getLogger());
  CoreGrid cg(pad_dom.get(), "core", false, {});

  // Add a ring on M1/M2 so kRings has a real ring area.
  auto ring = std::make_unique<Rings>(
      &cg,
      Rings::Layer{.layer = m(1), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(2), .width = 400, .spacing = 200});
  ring->setOffset({.left = 300, .bottom = 300, .right = 300, .top = 300});
  ring->makeShapes({});
  cg.addRing(std::move(ring));

  Shape::ShapeTreeMap other_shapes;

  // Test kCore, kRings, kBoundary, kPadRing, kFixed + extend_distance_ on H &
  // V.
  for (bool horizontal : {true, false}) {
    odb::dbTechLayer* layer = horizontal ? m(1) : m(2);
    for (ExtensionMode mode : {
             ExtensionMode::kCore,
             ExtensionMode::kRings,
             ExtensionMode::kBoundary,
             ExtensionMode::kPadRing,
         }) {
      Straps s(&cg, layer, /*width=*/200, /*pitch=*/4000, /*spacing=*/200);
      s.setOffset(1000, StrapOffsetType::kFirst);
      s.setExtend(mode);
      s.setExtendDistance(mode == ExtensionMode::kCore ? 500 : 0);
      s.makeShapes(other_shapes);
      EXPECT_GT(s.getShapeCount(), 0);
      const auto& layer_shapes = s.getShapes().at(layer);
      for (const auto& sp : layer_shapes) {
        const odb::Rect r = sp->getRect();
        if (mode == ExtensionMode::kCore) {
          // Core [2000, 18000] + extend_distance 500 -> [1500, 18500].
          if (horizontal) {
            EXPECT_EQ(r.xMin(), 1500);
            EXPECT_EQ(r.xMax(), 18500);
          } else {
            EXPECT_EQ(r.yMin(), 1500);
            EXPECT_EQ(r.yMax(), 18500);
          }
        } else if (mode == ExtensionMode::kBoundary) {
          if (horizontal) {
            EXPECT_EQ(r.xMin(), 0);
            EXPECT_EQ(r.xMax(), 20000);
          } else {
            EXPECT_EQ(r.yMin(), 0);
            EXPECT_EQ(r.yMax(), 20000);
          }
        } else if (mode == ExtensionMode::kPadRing) {
          // Pads sit at [0..1000] and [19000..20000] -> inner [1000..19000].
          if (horizontal) {
            EXPECT_EQ(r.xMin(), 1000);
            EXPECT_EQ(r.xMax(), 19000);
          } else {
            EXPECT_EQ(r.yMin(), 1000);
            EXPECT_EQ(r.yMax(), 19000);
          }
        } else if (mode == ExtensionMode::kRings) {
          // Ring around core [2000..18000] with offset 300 & width 400/200/400.
          if (horizontal) {
            EXPECT_LT(r.xMin(), 2000);
            EXPECT_GT(r.xMax(), 18000);
          } else {
            EXPECT_LT(r.yMin(), 2000);
            EXPECT_GT(r.yMax(), 18000);
          }
        }
      }
    }

    // kFixed mode + number_of_straps_ limit.
    Straps fixed_s(&cg, layer, 200, 4000, 200, /*number_of_straps=*/1);
    fixed_s.setOffset(1000, StrapOffsetType::kFirst);
    fixed_s.setStrapStartEnd(3000, 17000);
    fixed_s.makeShapes(other_shapes);
    EXPECT_EQ(fixed_s.getShapeCount(), 2);  // 1 set * 2 nets
  }

  // Snap to grid + ring avoidance + allow_out_of_core_.
  addTrackGrid(
      m(1), /*horizontal=*/true, /*origin=*/50, /*count=*/100, /*step=*/200);
  addTrackGrid(
      m(2), /*horizontal=*/false, /*origin=*/50, /*count=*/100, /*step=*/200);

  // Place a RING shape in other_shapes at y=[2900, 3100] on M1 so the first
  // strap at y=3000 is skipped by the avoid tree.
  Shape::ShapeTreeMap with_ring;
  auto ring_shape = std::make_shared<Shape>(m(1),
                                            vdd_,
                                            odb::Rect(2000, 2900, 18000, 3100),
                                            odb::dbWireShapeType::RING);
  with_ring[m(1)].insert(ring_shape);

  Straps snapped(&cg, m(1), 200, 4000, 400);
  snapped.setOffset(1000, StrapOffsetType::kFirst);
  snapped.setSnapToGrid(true);
  snapped.setAllowOutsideCoreArea(true);
  snapped.makeShapes(with_ring);
  EXPECT_GT(snapped.getShapeCount(), 0);
  bool saw_outside_core = false;
  for (const auto& sp : snapped.getShapes().at(m(1))) {
    // None should collide with ring_shape, and every center lies on grid
    // (origin 50, step 200).
    EXPECT_FALSE(sp->getRect().intersects(ring_shape->getRect()));
    EXPECT_EQ((sp->getRect().yCenter() - 50) % 200, 0);
    if (sp->getRect().yMax() > 18000) {
      saw_outside_core = true;
    }
  }
  EXPECT_TRUE(saw_outside_core);
}

TEST_F(TestStrapsSuite, StrapsPolygonClipAndMirroredInstanceSweep)
{
  // L-shaped core made from rows:
  // bottom leg [2000, 18000] x [2000, 10000], top-left leg [2000, 10000] x
  // [10000, 18000].
  odb::dbSite* site = getOrCreateSite("core_site", 100, 2000);
  for (int i = 0; i < 4; ++i) {
    addRow(("r_bot_" + std::to_string(i)).c_str(),
           site,
           2000,
           2000 + i * 2000,
           160);
  }
  for (int i = 0; i < 4; ++i) {
    addRow(("r_top_" + std::to_string(i)).c_str(),
           site,
           2000,
           10000 + i * 2000,
           80);
  }

  CoreGrid cg(domain_.get(), "l_core", false, {});
  TestableStraps h_strap(&cg, m(1), 200, 4000, 200);
  h_strap.setOffset(1000, StrapOffsetType::kFirst);
  h_strap.makeShapes({});
  bool saw_short_top = false;
  bool saw_full_bot = false;
  for (const auto& sp : h_strap.getShapes().at(m(1))) {
    const odb::Rect r = sp->getRect();
    if (r.yMin() >= 10000 && r.xMax() == 10000) {
      saw_short_top = true;
    }
    if (r.yMax() <= 10000 && r.xMax() == 18000) {
      saw_full_bot = true;
    }
  }
  EXPECT_TRUE(saw_short_top);
  EXPECT_TRUE(saw_full_bot);

  // Direct clipToExtent checks: empty extent, outside extent, U-shaped split +
  // merge.
  const odb::Rect strap(0, 500, 10000, 700);
  EXPECT_EQ(h_strap.clipToExtent(strap, Region()).size(), 1);
  EXPECT_EQ(h_strap.clipToExtent(strap, Region(odb::Rect(0, 5000, 10000, 6000)))
                .size(),
            1);
  // U-shaped region: two disjoint spans + touching rect merging into one run.
  Region u_reg(std::vector<odb::Rect>{
      odb::Rect(1000, 0, 2000, 2000),
      odb::Rect(2000, 0, 3000, 2000),
      odb::Rect(6000, 0, 8000, 2000),
  });
  const auto pieces = h_strap.clipToExtent(strap, u_reg);
  ASSERT_EQ(pieces.size(), 2);
  EXPECT_EQ(pieces[0], odb::Rect(1000, 500, 3000, 700));
  EXPECT_EQ(pieces[1], odb::Rect(6000, 500, 8000, 700));

  // Vertical clipToExtent touching-run merge.
  TestableStraps v_strap(&cg, m(2), 200, 4000, 200);
  Region v_reg(std::vector<odb::Rect>{
      odb::Rect(0, 1000, 2000, 2000),
      odb::Rect(0, 2000, 2000, 3000),
      odb::Rect(0, 6000, 2000, 8000),
  });
  const auto v_pieces
      = v_strap.clipToExtent(odb::Rect(500, 0, 700, 10000), v_reg);
  ASSERT_EQ(v_pieces.size(), 2);
  EXPECT_EQ(v_pieces[0], odb::Rect(500, 1000, 700, 3000));
  EXPECT_EQ(v_pieces[1], odb::Rect(500, 6000, 700, 8000));

  // Mirrored sweep on MY (flips X -> V straps run backwards) and MX (flips Y ->
  // H straps).
  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);
  odb::dbMaster* macro_m = odb::dbMaster::create(lib(), "MAC_FLIP");
  macro_m->setType(odb::dbMasterType::BLOCK);
  macro_m->setWidth(6000);
  macro_m->setHeight(6000);
  for (auto [pname, sig] : std::vector<std::pair<const char*, odb::dbSigType>>{
           {"VDD", odb::dbSigType::POWER},
           {"VSS", odb::dbSigType::GROUND},
       }) {
    odb::dbMTerm* mt
        = odb::dbMTerm::create(macro_m, pname, odb::dbIoType::INOUT, sig);
    odb::dbMPin* mp = odb::dbMPin::create(mt);
    odb::dbBox::create(mp, m(1), 0, 0, 6000, 6000);
  }
  macro_m->setFrozen();

  for (odb::dbOrientType orient :
       {odb::dbOrientType::MY, odb::dbOrientType::MX}) {
    odb::dbInst* inst = odb::dbInst::create(
        block(), macro_m, orient == odb::dbOrientType::MY ? "m_my" : "m_mx");
    inst->setOrient(orient);
    inst->setLocation(4000, 4000);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    inst->findITerm("VDD")->connect(vdd_);
    inst->findITerm("VSS")->connect(vss_);

    InstanceGrid ig(domain_.get(), "ig", false, inst, {});
    Straps sv(&ig, m(2), 200, 2000, 200);
    sv.setOffset(500, StrapOffsetType::kFirst);
    sv.setSnapToGrid(true);
    sv.makeShapes({});
    ASSERT_GT(sv.getShapeCount(), 0);
    // Macro occupies [4000..10000]. Under MY (flips X), first vertical strap
    // sits at xMax - offset = 10000 - 500 = 9500 (not 4500!).
    int sv_min_c = 100000;
    int sv_max_c = -1;
    for (const auto& sp : sv.getShapes().at(m(2))) {
      sv_min_c = std::min(sv_min_c, sp->getRect().xCenter());
      sv_max_c = std::max(sv_max_c, sp->getRect().xCenter());
    }
    if (orient == odb::dbOrientType::MY) {
      EXPECT_EQ(sv_max_c, 9500);
    } else {
      EXPECT_EQ(sv_min_c, 4500);
    }

    Straps sh(&ig, m(1), 200, 2000, 200);
    sh.setOffset(500, StrapOffsetType::kFirst);
    sh.setSnapToGrid(true);
    sh.makeShapes({});
    ASSERT_GT(sh.getShapeCount(), 0);
    int sh_min_c = 100000;
    int sh_max_c = -1;
    for (const auto& sp : sh.getShapes().at(m(1))) {
      sh_min_c = std::min(sh_min_c, sp->getRect().yCenter());
      sh_max_c = std::max(sh_max_c, sp->getRect().yCenter());
    }
    if (orient == odb::dbOrientType::MX) {
      EXPECT_EQ(sh_max_c, 9500);
    } else {
      EXPECT_EQ(sh_min_c, 4500);
    }
  }
}

// ---------------------------------------------------------------------------
// 3. FollowPins: determineWidth, determinePitch, rail inference, modes
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, FollowPinsWidthPitchAndSpecs)
{
  CoreGrid cg(domain_.get(), "core", false, {});

  // No core masters with supply pins -> PDN-0109 when width == 0.
  EXPECT_LOGGER_ERROR(FollowPins(&cg, m(1), /*width=*/0), "PDN-0109");

  // No rows -> PDN-0190.
  EXPECT_LOGGER_ERROR(FollowPins(&cg, m(1), /*width=*/100), "PDN-0190");

  // Add a site with row pattern (should be skipped by determinePitch) and a
  // normal core site, plus a non-core master and a core master with cut-layer
  // + routing-layer supply pins.
  odb::dbSite* pat_site = getOrCreateSite("pat_site", 100, 1000);
  odb::dbSite* base_site = getOrCreateSite("base_site", 100, 1000);
  odb::dbSite* tall_site = getOrCreateSite("tall_site", 100, 2000);
  pat_site->setRowPattern(
      {{.site = base_site, .orientation = odb::dbOrientType::R0}});
  addRow("r_pat", pat_site, 2000, 2000, 160);
  // Only row-pattern row present -> still PDN-0190.
  EXPECT_LOGGER_ERROR(FollowPins(&cg, m(1), /*width=*/100), "PDN-0190");

  addRow("r_tall", tall_site, 2000, 2000, 160);
  addRow("r_base", base_site, 2000, 2000, 160);

  // Add a BLOCK master (ignored by determineWidth) with narrower pin dy=50.
  odb::dbMaster* blk = odb::dbMaster::create(lib(), "BLK_IGNORE");
  blk->setType(odb::dbMasterType::BLOCK);
  blk->setWidth(1000);
  blk->setHeight(1000);
  auto* bmt = odb::dbMTerm::create(
      blk, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* bmp = odb::dbMPin::create(bmt);
  odb::dbBox::create(bmp, m(1), 0, 0, 1000, 50);
  blk->setFrozen();

  // Add a CORE master with signal pin (ignored), cut-layer box (ignored), and
  // routing supply pins of dy=140.
  odb::dbMaster* cell = odb::dbMaster::create(lib(), "STD_CELL_W");
  cell->setType(odb::dbMasterType::CORE);
  cell->setWidth(200);
  cell->setHeight(1000);
  cell->setSite(base_site);
  odb::dbMTerm::create(cell, "A", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  auto* cmt = odb::dbMTerm::create(
      cell, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* cmp = odb::dbMPin::create(cmt);
  odb::dbBox::create(cmp, v(1), 0, 0, 50, 50);       // cut layer ignored
  odb::dbBox::create(cmp, m(1), 0, 930, 200, 1070);  // dy = 140
  cell->setFrozen();

  FollowPins fp(&cg, m(1), /*width=*/0);
  EXPECT_EQ(fp.getWidth(), 140);
  EXPECT_EQ(fp.getPitch(), 2000);  // 2 * min row height (1000)
  EXPECT_EQ(fp.type(), GridComponent::kFollowpin);
  EXPECT_TRUE(fp.isHorizontal());
  EXPECT_NO_THROW(fp.checkLayerSpecifications());

  // Width below min width fails checkLayerSpecifications.
  FollowPins bad_w(&cg, m(1), /*width=*/50);
  EXPECT_LOGGER_ERROR(bad_w.checkLayerSpecifications(), "PDN-0106");

  // Vertical row sets vertical direction.
  odb::dbBlock* vblock = block();
  for (auto* r : vblock->getRows()) {
    odb::dbRow::destroy(r);
  }
  addRow("r_vert",
         base_site,
         2000,
         2000,
         10,
         odb::dbOrientType::R0,
         odb::dbRowDir::VERTICAL);
  FollowPins fp_v(&cg, m(2), 100);
  EXPECT_FALSE(fp_v.isHorizontal());
}

TEST_F(TestStrapsSuite, FollowPinsRailsMultiHeightHybridAndModes)
{
  // Sites:
  // - s1000 (1000): has a 2-rail master with asymmetric inward-widened pins on
  //   M1, plus a 3-rail specialty master (should lose to 2-rail master) and a
  //   2x-height master declaring s1000 (should be skipped by exact height
  //   check).
  // - s_fallback (1000): master has supply pins on M1 only; when followpins are
  //   built on M3 (RIGHTWAYONGRIDONLY), findSiteSupplyRails falls back to M1
  //   and computeRowRails snaps y to M3's track grid.
  // - s_hybrid (1500): no masters -> row-edge fallback with non-multiple height
  //   (rail_pitch = 1500 instead of 1000).
  // - s_double (2000): no masters -> even multiple of row_height ->
  // start_with_power=false.
  // - s_pat (1000): hasRowPattern -> skipped in collectRowRails /
  // selectFollowPinRows.
  odb::dbSite* s1000 = getOrCreateSite("s1000", 100, 1000);
  odb::dbSite* s_fb = getOrCreateSite("s_fb", 100, 1000);
  odb::dbSite* s_hybrid = getOrCreateSite("s_hybrid", 100, 1500);
  odb::dbSite* s_double = getOrCreateSite("s_double", 100, 2000);
  odb::dbSite* s_pat = getOrCreateSite("s_pat", 100, 1000);
  s_pat->setRowPattern({{.site = s1000, .orientation = odb::dbOrientType::R0}});

  // Asymmetric inward-widened bottom pin [-60, 120] and top pin [880, 1060]
  // enclose a 100-wide rail centered on y=0 and y=1000 -> snapped to 0 & 1000.
  makeStdCellMaster("CELL_2RAIL", s1000, 200, 1000, m(1), -60, 120, 880, 1060);
  // 3-rail specialty cell on same site (must NOT beat CELL_2RAIL).
  {
    odb::dbMaster* m3r = odb::dbMaster::create(lib(), "CELL_3RAIL");
    m3r->setType(odb::dbMasterType::CORE);
    m3r->setWidth(200);
    m3r->setHeight(1000);
    m3r->setSite(s1000);
    auto add_p = [&](const char* n, odb::dbSigType sig, int y0, int y1) {
      auto* mt = m3r->findMTerm(n);
      if (mt == nullptr) {
        mt = odb::dbMTerm::create(m3r, n, odb::dbIoType::INOUT, sig);
      }
      auto* mp = odb::dbMPin::create(mt);
      odb::dbBox::create(mp, m(1), 0, y0, 200, y1);
    };
    add_p("VSS", odb::dbSigType::GROUND, -50, 50);
    add_p("VDD", odb::dbSigType::POWER, 450, 550);
    add_p("VDD", odb::dbSigType::POWER, 950, 1050);
    // Narrow internal pin (should be ignored because x doesn't span full
    // width).
    auto* np = odb::dbMPin::create(m3r->findMTerm("VDD"));
    odb::dbBox::create(np, m(1), 20, 200, 180, 260);
    m3r->setFrozen();
  }
  // 2x-height master declaring s1000 (ignored by exact height check).
  makeStdCellMaster(
      "CELL_2X_ON_1X", s1000, 200, 2000, m(1), -50, 50, 1950, 2050);

  // Fallback master on s_fb with offset pins on M1 (center y=200 & y=800).
  makeStdCellMaster("CELL_FB", s_fb, 200, 1000, m(1), 150, 250, 750, 850);

  // Place rows forming a rectangular core [2000, 18000] x [2000, 10000]:
  // y=2000..3000 (R0), y=3000..4000 (MX) -> covered by a tall s_double row at
  // y=2000..4000 which selectFollowPinRows must drop!
  addRow("r_0", s1000, 2000, 2000, 160, odb::dbOrientType::R0);
  addRow("r_1", s1000, 2000, 3000, 160, odb::dbOrientType::MX);
  addRow("r_covered_tall", s_double, 2000, 2000, 160, odb::dbOrientType::R0);
  // Partially covered tall row at y=4000..6000 (only x=[2000,10000] covered ->
  // kept).
  addRow("r_part_tall", s_double, 2000, 4000, 160, odb::dbOrientType::MY);
  // Fallback-pin row at y=6000..7000 (R180).
  addRow("r_fb", s_fb, 2000, 6000, 160, odb::dbOrientType::R180);
  // Hybrid non-multiple row at y=7000..8500.
  addRow("r_hyb", s_hybrid, 2000, 7000, 160, odb::dbOrientType::R0);
  // Row-pattern row (skipped).
  addRow("r_pat", s_pat, 2000, 2000, 160, odb::dbOrientType::R0);

  block()->setCoreArea(odb::Rect(2000, 2000, 18000, 8500));

  // Place pads so kPadRing works too.
  makePadInst("PAD_W2",
              "pad_w2",
              0,
              4000,
              1000,
              1000,
              {{"VDD", odb::dbSigType::POWER, m(1), {0, 0, 1000, 1000}, vdd_}});
  makePadInst("PAD_E2",
              "pad_e2",
              19000,
              4000,
              1000,
              1000,
              {{"VDD", odb::dbSigType::POWER, m(1), {0, 0, 1000, 1000}, vdd_}});
  auto dom = std::make_unique<VoltageDomain>(pdngen_.get(),
                                             block(),
                                             vdd_,
                                             vss_,
                                             std::vector<odb::dbNet*>{},
                                             getLogger());
  CoreGrid cg(dom.get(), "core", false, {});
  auto fp_ring = std::make_unique<Rings>(
      &cg,
      Rings::Layer{.layer = m(1), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(2), .width = 400, .spacing = 200});
  fp_ring->setOffset({.left = 300, .bottom = 300, .right = 300, .top = 300});
  cg.addRing(std::move(fp_ring));

  // Add M1 followpin so followpin_widths has M1, and configure M3 as
  // RIGHTWAYONGRIDONLY with a track grid so fallback-layer snapping runs.
  m(3)->setRightWayOnGridOnly(true);
  addTrackGrid(
      m(3), /*horizontal=*/true, /*origin=*/0, /*count=*/100, /*step=*/250);

  auto fp_m1 = std::make_unique<FollowPins>(&cg, m(1), 100);
  FollowPins* fp1 = fp_m1.get();
  cg.addStrap(std::move(fp_m1));

  // Check overhang caching and reset on clearShapes().
  const int ov1 = fp1->getMaxBoundaryOverhang();
  EXPECT_GE(ov1, 50);
  EXPECT_EQ(fp1->getMaxBoundaryOverhang(), ov1);
  fp1->clearShapes();
  EXPECT_EQ(fp1->getMaxBoundaryOverhang(), ov1);

  for (ExtensionMode mode : {
           ExtensionMode::kCore,
           ExtensionMode::kRings,
           ExtensionMode::kBoundary,
           ExtensionMode::kPadRing,
       }) {
    fp1->setExtend(mode);
    fp1->setExtendDistance(mode == ExtensionMode::kCore ? 300 : 0);
    fp1->makeShapes({});
    ASSERT_GT(fp1->getShapeCount(), 0);
    for (const auto& sp : fp1->getShapes().at(m(1))) {
      const odb::Rect& r = sp->getRect();
      // CELL_3RAIL's middle rail at y=2500 / 3500 must NOT exist (2-rail won!).
      EXPECT_NE(r.yCenter(), 2500);
      EXPECT_NE(r.yCenter(), 3500);
      // Hybrid 1500-high row [7000..8500] has rails at 7000 and 8500, NOT 8000!
      EXPECT_NE(r.yCenter(), 8000);
      if (mode == ExtensionMode::kCore) {
        EXPECT_EQ(r.xMin(), 1700);
        EXPECT_EQ(r.xMax(), 18300);
      } else if (mode == ExtensionMode::kBoundary) {
        EXPECT_EQ(r.xMin(), 0);
        EXPECT_EQ(r.xMax(), 20000);
      } else if (mode == ExtensionMode::kPadRing) {
        EXPECT_EQ(r.xMin(), 1000);
        EXPECT_EQ(r.xMax(), 19000);
      }
    }
  }
  // Check exact net polarity on R0 (y=2000 VSS, y=3000 VDD), MX (y=3000 VDD,
  // y=4000 VSS), and hybrid row (y=8500 VDD).
  std::map<int, odb::dbNet*> rail_net;
  for (const auto& sp : fp1->getShapes().at(m(1))) {
    rail_net[sp->getRect().yCenter()] = sp->getNet();
  }
  EXPECT_EQ(rail_net[2000], vss_);
  EXPECT_EQ(rail_net[3000], vdd_);
  EXPECT_EQ(rail_net[4000], vss_);
  EXPECT_EQ(rail_net[7000], vss_);
  EXPECT_EQ(rail_net[8500], vdd_);

  // FollowPins on M3 falls back to M1 pins on s_fb and snaps to M3's grid
  // (250).
  FollowPins fp_m3(&cg, m(3), 100);
  fp_m3.makeShapes({});
  EXPECT_GT(fp_m3.getShapeCount(), 0);
  bool found_snapped = false;
  for (const auto& sp : fp_m3.getShapes().at(m(3))) {
    const int yc = sp->getRect().yCenter();
    if (yc >= 6000 && yc <= 7000) {
      EXPECT_EQ(yc % 250, 0);
      found_snapped = true;
    }
  }
  EXPECT_TRUE(found_snapped);
}

// ---------------------------------------------------------------------------
// 4. PadDirectConnectionStraps: kEdge on all 4 sides, filtering, balance
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, PadDirectConnectionEdgeAllFourSides)
{
  // Place pads on N, S, E, W, plus a corner pad (NE) and a pad inside core.
  // Core is [2000, 18000] x [2000, 18000], die is [0, 20000] x [0, 20000].
  // Include multi-direction pins (M1 H + M2 V) on WEST pad so preferred-dir
  // filtering runs, and a single non-preferred pin on EAST pad so fallback
  // runs.
  auto* pad_w = makePadInst(
      "PAD_W_MULTI",
      "pad_w",
      0,
      8000,
      1000,
      2000,
      {
          {"VDD", odb::dbSigType::POWER, m(1), {200, 400, 1000, 1600}, vdd_},
          {"VDD", odb::dbSigType::POWER, m(2), {200, 400, 1000, 1600}, vdd_},
          {"VDD", odb::dbSigType::POWER, v(1), {200, 400, 1000, 1600}, vdd_},
      });
  auto* pad_e = makePadInst(
      "PAD_E_NONPREF",
      "pad_e",
      19000,
      8000,
      1000,
      2000,
      {{"VSS", odb::dbSigType::GROUND, m(2), {0, 400, 800, 1600}, vss_}});
  auto* pad_n = makePadInst(
      "PAD_N_EDGE",
      "pad_n",
      8000,
      19000,
      2000,
      1000,
      {
          {"VDD", odb::dbSigType::POWER, m(2), {400, 0, 1600, 800}, vdd_},
          {"VDD", odb::dbSigType::POWER, m(1), {400, 0, 1600, 800}, vdd_},
      });
  auto* pad_s = makePadInst(
      "PAD_S_EDGE",
      "pad_s",
      8000,
      0,
      2000,
      1000,
      {{"VSS", odb::dbSigType::GROUND, m(2), {400, 200, 1600, 1000}, vss_}});
  auto* pad_corner = makePadInst(
      "PAD_CORNER",
      "pad_corner",
      19000,
      19000,
      1000,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(2), {200, 200, 800, 800}, vdd_}});
  auto* pad_inside = makePadInst(
      "PAD_INSIDE",
      "pad_inside",
      5000,
      5000,
      1000,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(2), {0, 0, 1000, 1000}, vdd_}});

  // Limit maxWidth on M1 so width clamping triggers on the 1200-wide pad_w pin.
  m(1)->setMaxWidth(600);

  auto dom = std::make_unique<VoltageDomain>(pdngen_.get(),
                                             block(),
                                             vdd_,
                                             vss_,
                                             std::vector<odb::dbNet*>{},
                                             getLogger());
  CoreGrid cg(dom.get(), "core", false, {});
  // Add connects M1-M2 and M2-M3 so findConnectableShape / makeShapes work.
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));

  auto net_counts = std::make_shared<odb::PtrMap<odb::dbNet, int>>();

  // Corner & core-inside pads cannot connect.
  PadDirectConnectionStraps s_corner(
      &cg, pad_corner->findITerm("VDD"), {}, net_counts);
  EXPECT_FALSE(s_corner.canConnect());
  PadDirectConnectionStraps s_inside(
      &cg, pad_inside->findITerm("VDD"), {}, net_counts);
  EXPECT_FALSE(s_inside.canConnect());

  // Layer filter excluding M1/M2 leaves pad_w with no edge pins.
  PadDirectConnectionStraps s_filtered(
      &cg, pad_w->findITerm("VDD"), {m(4)}, net_counts);
  EXPECT_FALSE(s_filtered.canConnect());

  // Valid edge straps on all 4 sides.
  auto sw = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_w->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{m(1), m(2)},
      net_counts);
  auto se = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_e->findITerm("VSS"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  auto sn = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_n->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  auto ss = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_s->findITerm("VSS"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  ASSERT_TRUE(sw->canConnect());
  ASSERT_TRUE(se->canConnect());
  ASSERT_TRUE(sn->canConnect());
  ASSERT_TRUE(ss->canConnect());

  // Build ring targets around core on M2 (V) and M3 (H) + an InstanceGrid
  // shape that must be rejected by isTargetShape.
  Shape::ShapeTreeMap shapes;
  Shape::ObstructionTreeMap obstructions;

  // Core ring segments on M2 (left/right) and M3 (top/bottom).
  auto add_ring_target
      = [&](odb::dbTechLayer* l,
            odb::dbNet* net,
            const odb::Rect& r,
            odb::dbWireShapeType st = odb::dbWireShapeType::RING) {
          auto sp = std::make_shared<Shape>(l, net, r, st);
          shapes[l].insert(sp);
        };
  add_ring_target(m(2), vdd_, odb::Rect(1500, 1500, 1900, 18500));
  add_ring_target(m(3), vss_, odb::Rect(1500, 1500, 18500, 1900));
  add_ring_target(m(3), vss_, odb::Rect(18100, 1500, 18500, 18500));
  add_ring_target(m(3), vdd_, odb::Rect(1500, 18100, 18500, 18500));
  // Non-target wire shape type (FOLLOWPIN) ignored by default.
  add_ring_target(m(2),
                  vdd_,
                  odb::Rect(1200, 8000, 1400, 10000),
                  odb::dbWireShapeType::FOLLOWPIN);

  // Also test kPadObs behind pad edge (ignored during cutShapes).
  auto pad_obs = std::make_shared<Shape>(m(1),
                                         nullptr,
                                         odb::Rect(0, 8000, 1000, 10000),
                                         odb::dbWireShapeType::NONE);
  pad_obs->setShapeType(Shape::kPadObs);
  obstructions[m(1)].insert(pad_obs);

  PadDirectConnectionStraps* sw_p = sw.get();
  PadDirectConnectionStraps* se_p = se.get();
  PadDirectConnectionStraps* sn_p = sn.get();
  PadDirectConnectionStraps* ss_p = ss.get();

  PadDirectConnectionStraps::unifyConnectionTypes({sw_p, se_p, sn_p, ss_p});

  EXPECT_TRUE(sw_p->make(shapes, obstructions));
  EXPECT_TRUE(se_p->make(shapes, obstructions));
  EXPECT_TRUE(sn_p->make(shapes, obstructions));
  EXPECT_TRUE(ss_p->make(shapes, obstructions));

  // Verify maxWidth clamped pad_w strap on M1 to 600.
  ASSERT_GT(sw_p->getShapeCount(), 0);
  for (const auto& sp : sw_p->getShapes().at(m(1))) {
    EXPECT_LE(sp->getRect().dy(), 600);
  }

  // Test setTargetType(STRIPE) when only RING exists -> no target found.
  PadDirectConnectionStraps s_stripe_only(
      &cg, pad_w->findITerm("VDD"), {}, net_counts);
  s_stripe_only.setTargetType(odb::dbWireShapeType::STRIPE);
  s_stripe_only.makeShapes(shapes);
  EXPECT_EQ(s_stripe_only.getShapeCount(), 0);

  // Test InstanceGrid shape rejection by isTargetShape: a RING owned by an
  // InstanceGrid must not be targeted.
  odb::dbMaster* mac_m = odb::dbMaster::create(lib(), "MAC_IS_TGT");
  mac_m->setType(odb::dbMasterType::BLOCK);
  mac_m->setWidth(2000);
  mac_m->setHeight(2000);
  mac_m->setFrozen();
  auto* mac_i = odb::dbInst::create(block(), mac_m, "mac_is_tgt");
  mac_i->setLocation(4000, 8000);
  mac_i->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  InstanceGrid ig(dom.get(), "ig_tgt", false, mac_i, {});
  Straps ig_strap(&ig, m(2), 200, 2000, 200);
  auto ig_shape = std::make_shared<Shape>(m(2),
                                          vdd_,
                                          odb::Rect(1500, 1500, 1900, 18500),
                                          odb::dbWireShapeType::RING);
  ig_shape->setGridComponent(&ig_strap);
  Shape::ShapeTreeMap only_ig_shapes;
  only_ig_shapes[m(2)].insert(ig_shape);
  PadDirectConnectionStraps s_ig_reject(
      &cg, pad_w->findITerm("VDD"), {}, net_counts);
  s_ig_reject.makeShapes(only_ig_shapes);
  EXPECT_EQ(s_ig_reject.getShapeCount(), 0);

  // Report & balance summary.
  std::vector<GridComponent*> comps{sw_p, se_p, sn_p, ss_p, &s_corner};
  const std::string rep = captureLog([&] {
    sw_p->report();
    s_corner.report();
    PadDirectConnectionStraps::reportConnectionBalance(comps);
  });
  EXPECT_THAT(rep, HasSubstr("Connection type: Edge"));
  EXPECT_THAT(rep, HasSubstr("Connection type: None"));
  EXPECT_THAT(rep, HasSubstr("Pad connection balance:"));
}

// ---------------------------------------------------------------------------
// 5. PadDirectConnectionStraps: kOverPads, buildGroup, refineShapes
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, PadDirectConnectionOverPadsGroupAndRefine)
{
  // Create a pad on the SOUTH edge whose supply pins span the full pad width
  // (forming a pad ring) on M2, with NO edge-facing pin (recessed from
  // yMax=1000 so getPinsFacingCore() returns empty and getPinsFormingRing()
  // wins). Connecting M2->M5 leaves intermediate layers M3/M4 so refineShapes
  // can detect an intermediate-layer via obstruction and slide the strap.
  auto* pad_s = makePadInst(
      "PAD_OVER_S",
      "pad_over_s",
      6000,
      0,
      4000,
      1000,
      {
          {"VDD", odb::dbSigType::POWER, m(2), {0, 200, 4000, 500}, vdd_},
          {"VSS", odb::dbSigType::GROUND, m(2), {0, 500, 4000, 800}, vss_},
      });
  // Also create a WEST over-pad (vertical pad) to cover horizontal kOverPads.
  auto* pad_w = makePadInst(
      "PAD_OVER_W",
      "pad_over_w",
      0,
      6000,
      1000,
      4000,
      {
          {"VDD", odb::dbSigType::POWER, m(3), {200, 0, 500, 4000}, vdd_},
          {"VSS", odb::dbSigType::GROUND, m(3), {500, 0, 800, 4000}, vss_},
      });
  // Also create an edge-facing pad so unifyConnectionTypes mixed branch runs.
  auto* pad_n = makePadInst(
      "PAD_EDGE_N",
      "pad_edge_n",
      8000,
      19000,
      1000,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(2), {200, 0, 800, 800}, vdd_}});

  auto dom = std::make_unique<VoltageDomain>(pdngen_.get(),
                                             block(),
                                             vdd_,
                                             vss_,
                                             std::vector<odb::dbNet*>{},
                                             getLogger());
  CoreGrid cg(dom.get(), "core", false, {});
  // Connect M2->M5 (intermediate M3, M4) and M3->M6 (intermediate M4, M5).
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(5)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(3), m(6)));

  auto net_counts = std::make_shared<odb::PtrMap<odb::dbNet, int>>();

  auto s_s_vdd = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_s->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  auto s_s_vss = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_s->findITerm("VSS"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  auto s_w_vdd = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_w->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  auto s_w_vss = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_w->findITerm("VSS"),
      std::vector<odb::dbTechLayer*>{},
      net_counts);
  ASSERT_TRUE(s_s_vdd->canConnect());
  ASSERT_TRUE(s_s_vss->canConnect());
  ASSERT_TRUE(s_w_vdd->canConnect());
  ASSERT_TRUE(s_w_vss->canConnect());

  // Mixed unifyConnectionTypes (kEdge + kOverPads -> coerces to kEdge).
  {
    PadDirectConnectionStraps tmp_n(
        &cg, pad_n->findITerm("VDD"), {}, net_counts);
    PadDirectConnectionStraps tmp_s(
        &cg, pad_s->findITerm("VDD"), {}, net_counts);
    PadDirectConnectionStraps::unifyConnectionTypes({&tmp_n, &tmp_s});
    // tmp_s had no edge-facing pins, so after coercing to kEdge it cannot
    // connect.
    EXPECT_FALSE(tmp_s.canConnect());
  }

  PadDirectConnectionStraps* ss_vdd = s_s_vdd.get();
  PadDirectConnectionStraps* ss_vss = s_s_vss.get();
  PadDirectConnectionStraps* sw_vdd = s_w_vdd.get();
  PadDirectConnectionStraps* sw_vss = s_w_vss.get();
  cg.addStrap(std::move(s_s_vdd));
  cg.addStrap(std::move(s_s_vss));
  cg.addStrap(std::move(s_w_vdd));
  cg.addStrap(std::move(s_w_vss));

  // Add ring targets on M5 (H) along bottom & M6 (V) along left.
  Shape::ShapeTreeMap shapes;
  Shape::ObstructionTreeMap obstructions;
  shapes[m(5)].insert(
      std::make_shared<Shape>(m(5),
                              vdd_,
                              odb::Rect(2000, 1400, 18000, 1800),
                              odb::dbWireShapeType::RING));
  shapes[m(5)].insert(
      std::make_shared<Shape>(m(5),
                              vss_,
                              odb::Rect(2000, 2000, 18000, 2400),
                              odb::dbWireShapeType::RING));
  shapes[m(6)].insert(
      std::make_shared<Shape>(m(6),
                              vdd_,
                              odb::Rect(1400, 2000, 1800, 18000),
                              odb::dbWireShapeType::RING));
  shapes[m(6)].insert(
      std::make_shared<Shape>(m(6),
                              vss_,
                              odb::Rect(2000, 2000, 2400, 18000),
                              odb::dbWireShapeType::RING));

  // Add an obstruction in the first default lane on M2 over pad_s to force
  // buildOverPad to walk to another lane.
  obstructions[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              nullptr,
                              odb::Rect(6000, 1000, 7400, 1500),
                              odb::dbWireShapeType::NONE));

  // Calling make() on one member builds the whole pad group (both VDD & VSS).
  EXPECT_TRUE(ss_vdd->make(shapes, obstructions));
  ASSERT_GT(ss_vdd->getShapeCount(), 0);
  ASSERT_GT(ss_vss->getShapeCount(), 0);
  // Verify ss_vdd and ss_vss do not overlap each other and avoided [6000..7400]
  // on M2 (over-pad straps on M3/M4 or M2 stay clear of the obstructed lane).
  const odb::Rect vdd_r
      = (*ss_vdd->getShapes().begin()->second.begin())->getRect();
  const odb::Rect vss_r
      = (*ss_vss->getShapes().begin()->second.begin())->getRect();
  EXPECT_FALSE(vdd_r.overlaps(vss_r));

  EXPECT_TRUE(sw_vdd->make(shapes, obstructions));
  EXPECT_GT(sw_vdd->getShapeCount(), 0);
  EXPECT_GT(sw_vss->getShapeCount(), 0);

  // Verify getConnectableShapes exposes shapes on non-pin layers.
  Shape::ShapeTreeMap connectable;
  ss_vdd->getConnectableShapes(connectable);
  EXPECT_FALSE(connectable.empty());

  // Test refineShapes: obstruct the intermediate layer (M4) right under
  // ss_vdd's M3->M5 via intersection with the M5 ring (y=[1400, 1800]) so
  // strapViaIsObstructed triggers refineShapes() and re-places the strap.
  // Note: refineShape() passes a freshly copied Shape* into
  // strapViaIsObstructed(), which misses target_shapes_ and accepts the first
  // candidate at search_min (= pin_shape.xMin() = 6000) without re-checking
  // intermediate obstructions (tracked as a golden-changing bug in
  // pad-refine-shape-via-check-bug.md).
  ASSERT_FALSE(ss_vdd->getShapes().empty());
  const odb::Rect srect
      = (*ss_vdd->getShapes().begin()->second.begin())->getRect();
  const odb::Rect m4_block(srect.xMin(), 1400, srect.xMax(), 1800);
  obstructions[m(4)].insert(std::make_shared<Shape>(
      m(4), nullptr, m4_block, odb::dbWireShapeType::NONE));
  EXPECT_TRUE(ss_vdd->refineShapes(shapes, obstructions));
  ASSERT_GT(ss_vdd->getShapeCount(), 0);
  const odb::Rect refined_r
      = (*ss_vdd->getShapes().begin()->second.begin())->getRect();
  EXPECT_EQ(refined_r.xMin(), 6000);
  EXPECT_EQ(refined_r.dx(), srect.dx());

  const std::string rep = captureLog([&] { ss_vdd->report(); });
  EXPECT_THAT(rep, HasSubstr("Connection type: Over pads"));
}

// ---------------------------------------------------------------------------
// 6. MacroEdgeConnectionStraps: rect & L-shaped OVERLAP macro, 4 directions
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, MacroEdgeConnectionRectAndPolygon)
{
  // Create an L-shaped OVERLAP BLOCK macro at (6000, 6000) with bbox 8000x8000:
  // bottom leg [0, 8000] x [0, 4000], left leg [0, 4000] x [4000, 8000].
  // Notch is [4000, 8000] x [4000, 8000] (world [10000, 14000] x [10000,
  // 14000]).
  odb::dbMaster* macro_m = odb::dbMaster::create(lib(), "L_MACRO");
  macro_m->setType(odb::dbMasterType::BLOCK);
  macro_m->setWidth(8000);
  macro_m->setHeight(8000);

  // OVERLAP layer rects define the L-shape.
  odb::dbTechLayer* overlap_layer = odb::dbTechLayer::create(
      tech(), "OVERLAP", odb::dbTechLayerType::OVERLAP);
  odb::dbBox::create(macro_m, overlap_layer, 0, 0, 8000, 4000);
  odb::dbBox::create(macro_m, overlap_layer, 0, 4000, 4000, 8000);

  // Macro metal obstruction inside the macro on M3 (blocking westward growth
  // of pin_notch so two-end fallback picks East).
  odb::dbBox::create(macro_m, m(3), 2500, 5000, 3200, 6000);

  // 1) Pin in the notch on M3 (H, wide > tall -> grows horizontally; West is
  //    inside macro/obstructed, East exits into notch to a V stripe on M4).
  auto* mt_vdd = odb::dbMTerm::create(
      macro_m, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* mp_notch = odb::dbMPin::create(mt_vdd);
  odb::dbBox::create(mp_notch, m(3), 3400, 5200, 4000, 5500);
  // 2) Pin near south edge on M4 (V, tall > wide -> grows vertically South).
  auto* mp_south = odb::dbMPin::create(mt_vdd);
  odb::dbBox::create(mp_south, m(4), 1000, 0, 1300, 600);
  // 3) Square pin on M3 (H -> grows horizontally West to a stripe at x=4500).
  auto* mp_west = odb::dbMPin::create(mt_vdd);
  odb::dbBox::create(mp_west, m(3), 0, 2000, 300, 2300);
  // 4) Pin near north edge on M4 (V -> grows North to M5 VSS stripe).
  auto* mt_vss = odb::dbMTerm::create(
      macro_m, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
  auto* mp_north = odb::dbMPin::create(mt_vss);
  odb::dbBox::create(mp_north, m(4), 2000, 7400, 2300, 8000);
  // 5) Pin with a dbTechVia (TV3 = M3-M4) so makeVias already reaches it,
  //    covering both getPinRects' via branch and the already-reached skip.
  auto* mp_via = odb::dbMPin::create(mt_vss);
  odb::dbBox::create(mp_via, m(4), 500, 5000, 800, 5600);
  odb::dbBox::create(mp_via, vias_[2], 650, 5300);  // TV3 (M3-M4)
  // 6) Pin that will have NO via built (target blocked on cut layer) ->
  //    tests withdrawing a strap with !hasVias().
  auto* mp_novia = odb::dbMPin::create(mt_vss);
  odb::dbBox::create(mp_novia, m(3), 7400, 1000, 8000, 1300);

  // Unconnected supply pin (empty net skipped).
  odb::dbMTerm::create(
      macro_m, "VDD_NC", odb::dbIoType::INOUT, odb::dbSigType::POWER);

  macro_m->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), macro_m, "u_l_macro");
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  inst->findITerm("VDD")->connect(vdd_);
  inst->findITerm("VSS")->connect(vss_);

  // Set maxWidth on M3 to exercise maxWidth clamping (300 -> 250).
  m(3)->setMaxWidth(250);

  InstanceGrid ig(domain_.get(), "macro_grid", false, inst, {});
  ig.addConnect(std::make_unique<Connect>(&ig, m(3), m(4)));
  ig.addConnect(std::make_unique<Connect>(&ig, m(4), m(5)));

  // Global shapes surrounding the macro and inside the notch:
  // - M4 V stripe for VDD in notch at x=[11000, 11400] (East of mp_notch)
  // - M4 V stripe for VDD on West at x=[4500, 4900] (West of mp_west)
  // - M5 H stripe for VDD on South at y=[4500, 4900] (South of mp_south)
  // - M5 H stripe for VSS on North at y=[15000, 15400] (North of mp_north)
  // - M4 V stripe for VSS on East at x=[15000, 15400] (East of mp_novia),
  //   with a V3 cut obstruction over the intersection so no via can be built.
  Shape::ShapeTreeMap global_shapes;
  Shape::ObstructionTreeMap obstructions;
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(11000, 6000, 11400, 15000),
                              odb::dbWireShapeType::STRIPE));
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(4500, 2000, 4900, 18000),
                              odb::dbWireShapeType::STRIPE));
  global_shapes[m(5)].insert(
      std::make_shared<Shape>(m(5),
                              vdd_,
                              odb::Rect(2000, 4500, 18000, 4900),
                              odb::dbWireShapeType::STRIPE));
  global_shapes[m(5)].insert(
      std::make_shared<Shape>(m(5),
                              vss_,
                              odb::Rect(2000, 15000, 18000, 15400),
                              odb::dbWireShapeType::STRIPE));
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vss_,
                              odb::Rect(15000, 2000, 15400, 18000),
                              odb::dbWireShapeType::STRIPE));

  // Block V3 over (15000..15400, 7000..7300) so mp_novia reaches M4 stripe
  // but cannot build a via and gets withdrawn.
  obstructions[v(3)].insert(
      std::make_shared<Shape>(v(3),
                              nullptr,
                              odb::Rect(14900, 6900, 15500, 7400),
                              odb::dbWireShapeType::NONE));

  // ig.makeShapes runs makeVias + connectUnreachedPins internally.
  ig.makeShapes(global_shapes, obstructions);

  int macro_edge_count = 0;
  std::string rep;
  for (const auto& strap : ig.getStraps()) {
    if (strap->type() == GridComponent::kMacroEdgeConnect) {
      auto* me = static_cast<MacroEdgeConnectionStraps*>(strap.get());
      EXPECT_TRUE(me->isConnected());
      EXPECT_TRUE(me->hasVias());
      EXPECT_TRUE(me->isAutoInserted());
      EXPECT_FALSE(me->checkForRepairChannels());
      EXPECT_FALSE(me->allowDbPins());
      rep += captureLog([&] { me->report(); });
      macro_edge_count++;
    }
  }
  // All 4 reachable pins (notch East, south, west, north) connected, while
  // mp_via was already reached and mp_novia was withdrawn.
  EXPECT_EQ(macro_edge_count, 4);
  EXPECT_THAT(rep, HasSubstr("Pin:"));
  EXPECT_THAT(rep, HasSubstr("Direction:"));
}

// ---------------------------------------------------------------------------
// 7. RepairChannelStraps: parameters, widthtable, bisection, grid repair
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, RepairChannelParamsWidthTableAndBisection)
{
  // Add LEF58 width table rules on M2 (preferred V + wrong-direction H).
  auto* wt_pref = odb::dbTechLayerWidthTableRule::create(m(2));
  wt_pref->setWrongDirection(false);
  wt_pref->addWidth(100);
  wt_pref->addWidth(200);
  wt_pref->addWidth(400);
  auto* wt_wrong = odb::dbTechLayerWidthTableRule::create(m(2));
  wt_wrong->setWrongDirection(true);
  wt_wrong->addWidth(150);
  wt_wrong->addWidth(300);

  addTrackGrid(
      m(2), /*horizontal=*/false, /*origin=*/0, /*count=*/200, /*step=*/100);

  CoreGrid cg(domain_.get(), "core", false, {});
  auto target_m2 = std::make_unique<Straps>(&cg, m(2), 600, 4000, 400);
  Straps* target = target_m2.get();
  cg.addStrap(std::move(target_m2));

  // Same-direction rejection: connect_to M4 (V) -> target M2 (V) => invalid_.
  {
    RepairChannelStraps bad_dir(&cg,
                                target,
                                m(4),
                                {},
                                {vdd_, vss_},
                                odb::Rect(4000, 4000, 6000, 10000),
                                odb::Rect(4000, 4000, 6000, 10000),
                                odb::Rect(4000, 4000, 6000, 10000));
    EXPECT_FALSE(bad_dir.isRepairValid());
  }

  // Channel narrower than minimum group width (2*100 + 100 = 300 > 200) ->
  // exercises channel-width failure in determineParameters and returns
  // invalid_.
  {
    RepairChannelStraps too_narrow(&cg,
                                   target,
                                   m(1),
                                   {},
                                   {vdd_, vss_},
                                   odb::Rect(4000, 4000, 4200, 10000),
                                   odb::Rect(4000, 4000, 4200, 10000),
                                   odb::Rect(4000, 4000, 4200, 10000));
    EXPECT_FALSE(too_narrow.isRepairValid());
  }

  // Narrow channel with an obstruction right in the middle -> forces
  // determineParameters to shrink spacing & width (via width table) and
  // determineOffset to bisect around the obstruction.
  Shape::ObstructionTreeMap obs;
  obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                           nullptr,
                                           odb::Rect(4800, 4000, 5200, 10000),
                                           odb::dbWireShapeType::NONE));

  RepairChannelStraps rcs(&cg,
                          target,
                          m(1),
                          obs,
                          {vdd_, vss_},
                          odb::Rect(4000, 4000, 6000, 10000),
                          odb::Rect(4000, 4000, 6000, 10000),
                          odb::Rect(4000, 4000, 6000, 10000));
  ASSERT_TRUE(rcs.isRepairValid());
  // Width must come from wt_pref {100, 200, 400}, NOT wt_wrong {150, 300}.
  EXPECT_TRUE(rcs.getWidth() == 100 || rcs.getWidth() == 200
              || rcs.getWidth() == 400);
  EXPECT_TRUE(rcs.isAutoInserted());
  EXPECT_FALSE(rcs.allowDbPins());
  EXPECT_TRUE(rcs.isEmpty());

  EXPECT_TRUE(rcs.testBuild({}, obs));
  EXPECT_FALSE(rcs.isEmpty());
  // Every built repair strap must stay clear of the central obs [4800..5200].
  for (const auto& sp : rcs.getShapes().at(m(2))) {
    EXPECT_FALSE(sp->getRect().intersects(odb::Rect(4800, 4000, 5200, 10000)));
  }

  const std::string rep = captureLog([&] { rcs.report(); });
  EXPECT_THAT(rep, HasSubstr("Repair area:"));

  // Walk continueRepairs all the way to isAtEndOfRepairOptions().
  int steps = 0;
  while (!rcs.isAtEndOfRepairOptions() && steps < 10) {
    rcs.continueRepairs(obs);
    steps++;
  }
  EXPECT_TRUE(rcs.isAtEndOfRepairOptions());
  // Calling continueRepairs when already at end is a no-op.
  rcs.continueRepairs(obs);
  EXPECT_TRUE(rcs.isAtEndOfRepairOptions());
}

TEST_F(TestStrapsSuite, RepairChannelGridEndToEndAndUnrepairable)
{
  // Build a CoreGrid with M1 followpins, M2 V straps (wide pitch=8000 so a
  // pocket between two M2 straps is unconnected), and M3 H straps (feeding M2
  // from above).
  odb::dbSite* site = getOrCreateSite("rc_site", 100, 1000);
  for (int i = 0; i < 16; ++i) {
    addRow(("rc_r_" + std::to_string(i)).c_str(),
           site,
           2000,
           2000 + i * 1000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }

  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);
  addTrackGrid(m(3), true, 0, 200, 100);

  CoreGrid cg(domain_.get(), "core_rc", false, {});
  cg.addStrap(std::make_unique<FollowPins>(&cg, m(1), 100));
  auto m2_straps = std::make_unique<Straps>(&cg, m(2), 200, 10000, 200);
  m2_straps->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(m2_straps));
  auto m3_straps = std::make_unique<Straps>(&cg, m(3), 200, 4000, 200);
  m3_straps->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(m3_straps));

  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(4)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));
  auto m4_straps = std::make_unique<Straps>(&cg, m(4), 200, 10000, 200);
  m4_straps->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(m4_straps));

  // Cut M1 followpins to create TWO pockets in the same y-range (one at
  // x=[5400, 9000] and a second stepped pocket at x=[14400, 17500] with an
  // extra step at y=[2000, 8000]) so both overlapping areas_repaired skipping
  // and is_piece_of whole-run ordering are exercised!
  Shape::ShapeTreeMap global_shapes;
  Shape::ObstructionTreeMap obstructions;
  obstructions[m(1)].insert(
      std::make_shared<Shape>(m(1),
                              nullptr,
                              odb::Rect(5000, 2000, 5400, 18000),
                              odb::dbWireShapeType::NONE));
  obstructions[m(1)].insert(
      std::make_shared<Shape>(m(1),
                              nullptr,
                              odb::Rect(9000, 2000, 9400, 18000),
                              odb::dbWireShapeType::NONE));
  obstructions[m(1)].insert(
      std::make_shared<Shape>(m(1),
                              nullptr,
                              odb::Rect(14000, 2000, 14400, 18000),
                              odb::dbWireShapeType::NONE));
  obstructions[m(1)].insert(
      std::make_shared<Shape>(m(1),
                              nullptr,
                              odb::Rect(16000, 8000, 18000, 18000),
                              odb::dbWireShapeType::NONE));

  // Build individual strap shapes + vias WITHOUT calling cg.makeShapes (which
  // already invokes repairGridChannels) so we can inspect findRepairChannels
  // before and after repairGridChannels.
  for (const auto& s : cg.getStraps()) {
    s->makeShapes(global_shapes);
    s->cutShapes(obstructions);
    s->getShapes(global_shapes);
    s->getObstructions(obstructions);
  }
  cg.makeVias(global_shapes, obstructions, obstructions);

  // findRepairChannels should detect the isolated pocket x=[5400, 9000].
  const auto channels
      = RepairChannelStraps::findRepairChannels(&cg, obstructions);
  ASSERT_FALSE(channels.empty());

  // Repair the channel!
  RepairChannelStraps::repairGridChannels(
      &cg, global_shapes, obstructions, /*allow=*/false, nullptr);

  // After repair, a kRepairChannel strap was added and no channels remain.
  bool has_repair_strap = false;
  for (const auto& s : cg.getStraps()) {
    if (s->type() == GridComponent::kRepairChannel) {
      has_repair_strap = true;
    }
  }
  EXPECT_TRUE(has_repair_strap);
  EXPECT_TRUE(
      RepairChannelStraps::findRepairChannels(&cg, obstructions).empty());

  // Now test an unrepairable channel: block M2 completely across the isolated
  // pocket on M1 so no repair strap can be placed.
  CoreGrid cg_fail(domain_.get(), "core_fail", false, {});
  cg_fail.addStrap(std::make_unique<FollowPins>(&cg_fail, m(1), 100));
  auto m2_s = std::make_unique<Straps>(&cg_fail, m(2), 200, 10000, 200);
  m2_s->setOffset(500, StrapOffsetType::kFirst);
  cg_fail.addStrap(std::move(m2_s));
  cg_fail.addConnect(std::make_unique<Connect>(&cg_fail, m(1), m(2)));

  Shape::ShapeTreeMap global_fail;
  Shape::ObstructionTreeMap obs_fail;
  obs_fail[m(1)].insert(
      std::make_shared<Shape>(m(1),
                              nullptr,
                              odb::Rect(5000, 2000, 5400, 18000),
                              odb::dbWireShapeType::NONE));
  obs_fail[m(1)].insert(
      std::make_shared<Shape>(m(1),
                              nullptr,
                              odb::Rect(9000, 2000, 9400, 18000),
                              odb::dbWireShapeType::NONE));
  // Blanket M2 obstruction across the entire pocket so repair cannot fit.
  obs_fail[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              nullptr,
                              odb::Rect(5200, 2000, 9200, 18000),
                              odb::dbWireShapeType::NONE));

  for (const auto& s : cg_fail.getStraps()) {
    s->makeShapes(global_fail);
    s->cutShapes(obs_fail);
    s->getShapes(global_fail);
    s->getObstructions(obs_fail);
  }
  cg_fail.makeVias(global_fail, obs_fail, obs_fail);

  // allow == true: warns PDN-0178 and creates dbMarker, does NOT throw
  // PDN-0179.
  const std::string warn_log = captureLog([&] {
    RepairChannelStraps::repairGridChannels(
        &cg_fail, global_fail, obs_fail, /*allow=*/true, nullptr);
  });
  EXPECT_THAT(warn_log, HasSubstr("PDN-0178"));
  auto* pdn_cat = block()->findMarkerCategory("PDN");
  ASSERT_NE(pdn_cat, nullptr);
  auto* rc_cat = pdn_cat->findMarkerCategory("Repair channels");
  ASSERT_NE(rc_cat, nullptr);
  EXPECT_GT(rc_cat->getMarkerCount(), 0);

  // allow == false: throws PDN-0179.
  EXPECT_LOGGER_ERROR(
      RepairChannelStraps::repairGridChannels(
          &cg_fail, global_fail, obs_fail, /*allow=*/false, nullptr),
      "PDN-0179");
}

// ---------------------------------------------------------------------------
// 8. LEF round-trip: ROWPATTERN, RIGHTWAYONGRIDONLY, WIDTHTABLE, OVERLAP
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, StrapsFromLefRoundTrip)
{
  const std::string lef_text = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

PROPERTYDEFINITIONS
  LAYER LEF58_WIDTHTABLE STRING ;
  LAYER LEF58_RIGHTWAYONGRIDONLY STRING ;
END PROPERTYDEFINITIONS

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
  PROPERTY LEF58_WIDTHTABLE "WIDTHTABLE 0.1 0.2 0.4 ;" ;
END M2

LAYER V2
  TYPE CUT ;
  SPACING 0.05 ;
END V2

LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
  PROPERTY LEF58_RIGHTWAYONGRIDONLY "RIGHTWAYONGRIDONLY ;" ;
END M3

LAYER OVERLAP
  TYPE OVERLAP ;
END OVERLAP

VIA TV1 DEFAULT
  LAYER M1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ; RECT -0.025 -0.025 0.025 0.025 ;
  LAYER M2 ; RECT -0.05 -0.05 0.05 0.05 ;
END TV1

VIA TV2 DEFAULT
  LAYER M2 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V2 ; RECT -0.025 -0.025 0.025 0.025 ;
  LAYER M3 ; RECT -0.05 -0.05 0.05 0.05 ;
END TV2

SITE unit
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
END unit

SITE hybrid_pat
  CLASS CORE ;
  SIZE 0.2 BY 2.0 ;
  ROWPATTERN unit N unit FS ;
END hybrid_pat

MACRO INV_X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.4 BY 1.0 ;
  SITE unit ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
        RECT 0.0 -0.05 0.4 0.05 ;
    END
  END VSS
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 0.0 0.95 0.4 1.05 ;
    END
  END VDD
END INV_X1

MACRO L_BLK
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 4.0 BY 4.0 ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 1.5 2.5 2.0 2.7 ;
    END
  END VDD
  OBS
    LAYER OVERLAP ;
      RECT 0.0 0.0 4.0 2.0 ;
      RECT 0.0 2.0 2.0 4.0 ;
  END
END L_BLK

END LIBRARY
)";

  const auto lef_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_straps_test.lef";
  {
    std::ofstream ofs(lef_path);
    ofs << lef_text;
  }

  auto lef_db = makeUniqueDb(getLogger());
  odb::lefin reader(
      lef_db.get(), getLogger(), /*ignore_non_routing_layers=*/false);
  odb::dbLib* llib = reader.createTechAndLib("t", "l", lef_path.c_str());
  ASSERT_NE(llib, nullptr);
  odb::dbTech* ltech = lef_db->getTech();

  auto* lchip = odb::dbChip::create(lef_db.get(), ltech);
  auto* lblock = odb::dbBlock::create(lchip, "top");
  lblock->setDefUnits(1000);
  lblock->setDieArea(odb::Rect(0, 0, 12000, 12000));
  lblock->setCoreArea(odb::Rect(1000, 1000, 11000, 11000));

  auto* lvdd = odb::dbNet::create(lblock, "VDD");
  lvdd->setSigType(odb::dbSigType::POWER);
  lvdd->setSpecial();
  auto* lvss = odb::dbNet::create(lblock, "VSS");
  lvss->setSigType(odb::dbSigType::GROUND);
  lvss->setSpecial();

  auto* lm1 = ltech->findLayer("M1");
  auto* lm2 = ltech->findLayer("M2");
  auto* lm3 = ltech->findLayer("M3");
  ASSERT_TRUE(lm3->isRightWayOnGridOnly());
  ASSERT_FALSE(lm2->getTechLayerWidthTableRules().empty());

  auto* tg2 = odb::dbTrackGrid::create(lblock, lm2);
  tg2->addGridPatternX(0, 120, 100);
  auto* tg3 = odb::dbTrackGrid::create(lblock, lm3);
  tg3->addGridPatternY(0, 120, 200);

  auto* unit_site = llib->findSite("unit");
  auto* pat_site = llib->findSite("hybrid_pat");
  ASSERT_TRUE(pat_site->hasRowPattern());
  odb::dbRow::create(lblock,
                     "r_pat",
                     pat_site,
                     1000,
                     1000,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     50,
                     200);
  for (int i = 0; i < 4; ++i) {
    odb::dbRow::create(
        lblock,
        ("r_" + std::to_string(i)).c_str(),
        unit_site,
        1000,
        1000 + i * 1000,
        (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
        odb::dbRowDir::HORIZONTAL,
        50,
        200);
  }

  PdnGen lpdn(lef_db.get(), getLogger());
  VoltageDomain ldom(&lpdn, lblock, lvdd, lvss, {}, getLogger());
  CoreGrid lcg(&ldom, "lcore", false, {});

  // FollowPins auto-detects width=100 from INV_X1 and ignores hybrid_pat row.
  FollowPins lfp(&lcg, lm1, 0);
  EXPECT_EQ(lfp.getWidth(), 100);
  lfp.makeShapes({});
  EXPECT_GT(lfp.getShapeCount(), 0);

  // FollowPins on RIGHTWAYONGRIDONLY M3 snaps fallback rails to M3 track grid
  // (step 200).
  FollowPins lfp3(&lcg, lm3, 100);
  lfp3.makeShapes({});
  ASSERT_GT(lfp3.getShapeCount(), 0);
  for (const auto& sp : lfp3.getShapes().at(lm3)) {
    EXPECT_EQ(sp->getRect().yCenter() % 200, 0);
  }

  // RepairChannelStraps uses M2's LEF58_WIDTHTABLE {100, 200, 400}.
  Straps ltgt(&lcg, lm2, 400, 4000, 200);
  RepairChannelStraps lrc(&lcg,
                          &ltgt,
                          lm1,
                          {},
                          {lvdd, lvss},
                          odb::Rect(2000, 1000, 3000, 5000),
                          odb::Rect(2000, 1000, 3000, 5000),
                          odb::Rect(2000, 1000, 3000, 5000));
  EXPECT_TRUE(lrc.isRepairValid());
  EXPECT_TRUE(lrc.getWidth() == 100 || lrc.getWidth() == 200
              || lrc.getWidth() == 400);

  // MacroEdgeConnectionStraps on L_BLK with LEF OVERLAP notch (lig.makeShapes
  // runs connectUnreachedPins internally).
  auto* linst
      = odb::dbInst::create(lblock, llib->findMaster("L_BLK"), "u_lblk");
  linst->setLocation(2000, 2000);
  linst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  linst->findITerm("VDD")->connect(lvdd);
  InstanceGrid lig(&ldom, "lig", false, linst, {});
  lig.addConnect(std::make_unique<Connect>(&lig, lm1, lm2));
  Shape::ShapeTreeMap lglobal;
  Shape::ObstructionTreeMap lobs;
  lglobal[lm2].insert(std::make_shared<Shape>(lm2,
                                              lvdd,
                                              odb::Rect(5000, 2000, 5400, 6000),
                                              odb::dbWireShapeType::STRIPE));
  lig.makeShapes(lglobal, lobs);
  bool found_me = false;
  for (const auto& s : lig.getStraps()) {
    if (s->type() == GridComponent::kMacroEdgeConnect) {
      auto* me = static_cast<MacroEdgeConnectionStraps*>(s.get());
      EXPECT_TRUE(me->isConnected());
      EXPECT_TRUE(me->hasVias());
      found_me = true;
    }
  }
  EXPECT_TRUE(found_me);
}

// ---------------------------------------------------------------------------
// 9. PadDirectConnectionStraps corner cases (over-pad rejections, narrow pad,
//    horizontal refineShape, kEdge cutShapes with kPadObs & kGridObs)
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, PadDirectConnectionCornerCases)
{
  auto dom = std::make_unique<VoltageDomain>(pdngen_.get(),
                                             block(),
                                             vdd_,
                                             vss_,
                                             std::vector<odb::dbNet*>{},
                                             getLogger());
  CoreGrid cg(dom.get(), "core", false, {});
  cg.addConnect(std::make_unique<Connect>(&cg, m(3), m(6)));

  // reportConnectionBalance with no pad components -> early return.
  Straps dummy_s(&cg, m(1), 200, 2000, 200);
  PadDirectConnectionStraps::reportConnectionBalance({&dummy_s});

  // 1) Ring-forming pin on top routing layer (M6) -> no upper routing layer ->
  // kNone.
  auto* pad_top = makePadInst(
      "PAD_TOP_M6",
      "pad_top",
      6000,
      0,
      2000,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(6), {0, 200, 2000, 600}, vdd_}});
  std::shared_ptr<odb::PtrMap<odb::dbNet, int>> null_counts;
  PadDirectConnectionStraps s_top(
      &cg, pad_top->findITerm("VDD"), {}, null_counts);
  EXPECT_FALSE(s_top.canConnect());
  EXPECT_EQ(s_top.getITerm(), pad_top->findITerm("VDD"));
  EXPECT_FALSE(s_top.checkForRepairChannels());

  // 2) Master obstruction above routing layer -> getPinsFormingRing returns {}.
  auto* pad_obs_above = makePadInst(
      "PAD_OBS_ABOVE",
      "pad_obs_above",
      9000,
      0,
      2000,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(2), {0, 200, 2000, 600}, vdd_}});
  odb::dbBox::create(pad_obs_above->getMaster(), m(5), 0, 0, 2000, 1000);
  PadDirectConnectionStraps s_obs_ab(
      &cg, pad_obs_above->findITerm("VDD"), {}, null_counts);
  EXPECT_FALSE(s_obs_ab.canConnect());

  // 3) Master pin above routing layer -> returns {}.
  auto* pad_pin_above = makePadInst(
      "PAD_PIN_ABOVE",
      "pad_pin_above",
      12000,
      0,
      2000,
      1000,
      {
          {"VDD", odb::dbSigType::POWER, m(2), {0, 200, 2000, 600}, vdd_},
          {"VSS", odb::dbSigType::GROUND, m(5), {100, 100, 300, 300}, vss_},
      });
  PadDirectConnectionStraps s_pin_ab(
      &cg, pad_pin_above->findITerm("VDD"), {}, null_counts);
  EXPECT_FALSE(s_pin_ab.canConnect());

  // 4) Master pin on routing_layer (M3) intersecting ring pin -> returns {}.
  auto* pad_pin_hit = makePadInst(
      "PAD_PIN_HIT",
      "pad_pin_hit",
      15000,
      0,
      2000,
      1000,
      {
          {"VDD", odb::dbSigType::POWER, m(2), {0, 200, 2000, 600}, vdd_},
          {"VSS", odb::dbSigType::GROUND, m(3), {100, 300, 400, 500}, vss_},
      });
  PadDirectConnectionStraps s_pin_hit(
      &cg, pad_pin_hit->findITerm("VDD"), {}, null_counts);
  EXPECT_FALSE(s_pin_hit.canConnect());

  // 5) Ring-forming pin on corner pad (pad_edge == NONE) -> returns {}.
  auto* pad_c_ring = makePadInst(
      "PAD_CORNER_RING",
      "pad_c_ring",
      0,
      0,
      1000,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(2), {0, 200, 1000, 600}, vdd_}});
  PadDirectConnectionStraps s_c_ring(
      &cg, pad_c_ring->findITerm("VDD"), {}, null_counts);
  EXPECT_FALSE(s_c_ring.canConnect());

  // 6) Narrow over-pad where computeOverPadLanes fails (300 / 4 = 75 < 100),
  //    plus hitting kMaxGroupBuildAttempts.
  auto* pad_narrow = makePadInst(
      "PAD_NARROW",
      "pad_narrow",
      4000,
      0,
      300,
      1000,
      {{"VDD", odb::dbSigType::POWER, m(2), {0, 200, 300, 600}, vdd_}});
  auto s_nar = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_narrow->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      null_counts);
  ASSERT_TRUE(s_nar->canConnect());
  PadDirectConnectionStraps* s_nar_p = s_nar.get();
  cg.addStrap(std::move(s_nar));
  Shape::ShapeTreeMap empty_shapes;
  Shape::ObstructionTreeMap empty_obs;
  EXPECT_FALSE(s_nar_p->make(empty_shapes, empty_obs));
  EXPECT_FALSE(s_nar_p->make(empty_shapes, empty_obs));
  EXPECT_FALSE(
      s_nar_p->make(empty_shapes, empty_obs));  // >= kMaxGroupBuildAttempts

  // 7) Over-pad on WEST with no target (fails buildOverPad), then with M6 ring
  //    target + intermediate obstruction on M5 -> exercises horizontal
  //    refineShape, plus cutShapes dropping pad-contained & disconnected
  //    fragments.
  auto* pad_w_ov = makePadInst(
      "PAD_W_OV2",
      "pad_w_ov2",
      0,
      11000,
      1000,
      4000,
      {
          {"VDD", odb::dbSigType::POWER, m(2), {200, 0, 600, 4000}, vdd_},
          {"VDD", odb::dbSigType::POWER, m(3), {200, 0, 600, 4000}, vdd_},
      });
  auto s_wov = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_w_ov->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      null_counts);
  ASSERT_TRUE(s_wov->canConnect());
  PadDirectConnectionStraps* s_wov_p = s_wov.get();
  cg.addStrap(std::move(s_wov));
  // Attempt 1: no target shapes -> buildOverPad returns false.
  EXPECT_FALSE(s_wov_p->make(empty_shapes, empty_obs));
  // Attempt 2: with target ring on M6 at x=[1400, 1800].
  Shape::ShapeTreeMap w_shapes;
  Shape::ObstructionTreeMap w_obs;
  w_shapes[m(6)].insert(
      std::make_shared<Shape>(m(6),
                              vdd_,
                              odb::Rect(1400, 2000, 1800, 18000),
                              odb::dbWireShapeType::RING));
  EXPECT_TRUE(s_wov_p->make(w_shapes, w_obs));
  ASSERT_GT(s_wov_p->getShapeCount(), 0);

  // Obstruct M5 under the horizontal over-pad strap's M4->M6 via -> horizontal
  // refineShape!
  const odb::Rect wrect
      = (*s_wov_p->getShapes().begin()->second.begin())->getRect();
  w_obs[m(5)].insert(
      std::make_shared<Shape>(m(5),
                              nullptr,
                              odb::Rect(1400, wrect.yMin(), 1800, wrect.yMax()),
                              odb::dbWireShapeType::NONE));
  EXPECT_TRUE(s_wov_p->refineShapes(w_shapes, w_obs));

  // Cut the over-pad strap in the middle (x=[1100, 1300]) so one fragment stays
  // inside the pad and one is disconnected from the pad -> both removed.
  Shape::ObstructionTreeMap cut_obs;
  cut_obs[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              nullptr,
                              odb::Rect(1100, 11000, 1300, 15000),
                              odb::dbWireShapeType::NONE));
  s_wov_p->cutShapes(cut_obs);
  EXPECT_EQ(s_wov_p->getShapeCount(), 0);

  // 8) kEdge cutShapes with kPadObs (behind edge ignored vs in front cuts) and
  //    kGridObs (own grid ignored vs other grid cuts) across N/S/E/W.
  CoreGrid cg_other(dom.get(), "other", false, {});
  auto* pad_e_cut = makePadInst(
      "PAD_E_CUT",
      "pad_e_cut",
      19000,
      12000,
      1000,
      2000,
      {{"VDD", odb::dbSigType::POWER, m(1), {0, 400, 800, 1000}, vdd_}});
  PadDirectConnectionStraps s_ecut(
      &cg, pad_e_cut->findITerm("VDD"), {}, null_counts);
  ASSERT_TRUE(s_ecut.canConnect());
  // getConnectableShapes on kEdge is a no-op.
  Shape::ShapeTreeMap conn_edge;
  s_ecut.getConnectableShapes(conn_edge);
  EXPECT_TRUE(conn_edge.empty());
  // refineShapes on kEdge delegates to GridComponent::refineShapes (returns
  // false).
  EXPECT_FALSE(s_ecut.refineShapes(w_shapes, w_obs));

  Shape::ShapeTreeMap e_shapes;
  e_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(18100, 2000, 18500, 18000),
                              odb::dbWireShapeType::RING));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  Shape::ObstructionTreeMap e_obs;
  // kPadObs behind EAST edge (x >= 19000) -> ignored.
  auto behind_obs
      = std::make_shared<Shape>(m(1),
                                nullptr,
                                odb::Rect(19000, 12000, 20000, 14000),
                                odb::dbWireShapeType::NONE);
  behind_obs->setShapeType(Shape::kPadObs);
  e_obs[m(1)].insert(behind_obs);
  // Own GridObsShape -> ignored.
  e_obs[m(1)].insert(std::make_shared<GridObsShape>(
      m(1), odb::Rect(18600, 12000, 18800, 14000), &cg));
  EXPECT_TRUE(s_ecut.make(e_shapes, e_obs));
  EXPECT_GT(s_ecut.getShapeCount(), 0);
  // Another grid's GridObsShape in front -> cuts [18600..18900] out!
  e_obs[m(1)].insert(std::make_shared<GridObsShape>(
      m(1), odb::Rect(18600, 12000, 18900, 14000), &cg_other));
  s_ecut.cutShapes(e_obs);
  for (const auto& sp : s_ecut.getShapes().at(m(1))) {
    EXPECT_FALSE(
        sp->getRect().intersects(odb::Rect(18600, 12000, 18900, 14000)));
  }
}

// ---------------------------------------------------------------------------
// 10. MacroEdgeConnectionStraps corner cases
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, MacroEdgeConnectionCornerCases)
{
  Shape::ShapeTreeMap global_shapes;
  Shape::ObstructionTreeMap obstructions;

  // 1) Non-BLOCK (CORE) instance -> connectUnreachedPins returns immediately.
  odb::dbSite* site = getOrCreateSite("me_core_site", 100, 1000);
  odb::dbMaster* core_m = makeStdCellMaster(
      "ME_CORE_CELL", site, 200, 1000, m(1), 0, 100, 900, 1000);
  odb::dbInst* core_inst = odb::dbInst::create(block(), core_m, "u_core_me");
  core_inst->setLocation(4000, 4000);
  core_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  core_inst->findITerm("VDD")->connect(vdd_);
  InstanceGrid ig_core(domain_.get(), "ig_core", false, core_inst, {});
  MacroEdgeConnectionStraps::connectUnreachedPins(
      &ig_core, global_shapes, obstructions);
  EXPECT_TRUE(ig_core.getStraps().empty());

  // 2) BLOCK macro with NO connected supply nets -> early return.
  odb::dbMaster* empty_m = odb::dbMaster::create(lib(), "ME_EMPTY_BLK");
  empty_m->setType(odb::dbMasterType::BLOCK);
  empty_m->setWidth(2000);
  empty_m->setHeight(2000);
  empty_m->setFrozen();
  odb::dbInst* empty_inst = odb::dbInst::create(block(), empty_m, "u_empty_me");
  empty_inst->setLocation(4000, 4000);
  empty_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  InstanceGrid ig_empty(domain_.get(), "ig_empty", false, empty_inst, {});
  MacroEdgeConnectionStraps::connectUnreachedPins(
      &ig_empty, global_shapes, obstructions);
  EXPECT_TRUE(ig_empty.getStraps().empty());

  // 3) BLOCK macro testing:
  //    - pin on layer with no connect rules (M1) -> skipped
  //    - square pin on NONE-direction layer (M5 set to NONE) -> skipped
  //    - pin already reached by a touching strap on same layer -> skipped
  //    - pin with no target in its direction -> skipped
  //    - pin spanning full macro width (reaches BOTH East & West edges) where
  //      closer East target is blocked -> falls back to West target!
  //    - pin using a tech via (box->getTechVia()) + vertical maxWidth clamp
  //      (use M1+M4 boxes so Connect(M4,M5) doesn't already reach it via M5).
  odb::dbTechVia* tall_via = odb::dbTechVia::create(tech(), "TALL_VIA_M14");
  odb::dbBox::create(tall_via, m(1), -50, -50, 50, 50);
  odb::dbBox::create(tall_via, v(1), -25, -25, 25, 25);
  odb::dbBox::create(tall_via, m(4), -150, -300, 150, 300);

  odb::dbMaster* cc_m = odb::dbMaster::create(lib(), "ME_CC_BLK");
  cc_m->setType(odb::dbMasterType::BLOCK);
  cc_m->setWidth(2000);
  cc_m->setHeight(4000);
  auto* mt = odb::dbMTerm::create(
      cc_m, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  // Pin on M1 (no connect rule).
  odb::dbBox::create(odb::dbMPin::create(mt), m(1), 0, 200, 400, 400);
  // Square pin on M6 with direction NONE (growsVertically -> nullopt).
  m(6)->setDirection(odb::dbTechLayerDir::NONE);
  odb::dbBox::create(odb::dbMPin::create(mt), m(6), 0, 600, 300, 900);
  // Pin already reached by a touching M3 strap.
  odb::dbBox::create(odb::dbMPin::create(mt), m(3), 0, 1200, 600, 1500);
  // Pin with no target South (below y=6000 there's no M5 stripe for VDD? We'll
  // put only a North M5 stripe so South pin finds no target).
  odb::dbBox::create(odb::dbMPin::create(mt), m(4), 1000, 0, 1300, 600);
  // Pin spanning full width [0, 2000] on M3 -> both East & West have margin 0!
  odb::dbBox::create(odb::dbMPin::create(mt), m(3), 0, 2200, 2000, 2500);
  // Pin using tech via at north edge (y=[3400, 4000]) with M4 maxWidth=200.
  auto* mp_bvia = odb::dbMPin::create(mt);
  odb::dbBox::create(mp_bvia, tall_via, 500, 3700);
  cc_m->setFrozen();

  m(4)->setMaxWidth(200);

  odb::dbInst* cc_inst = odb::dbInst::create(block(), cc_m, "u_cc_me");
  cc_inst->setLocation(8000, 6000);
  cc_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  cc_inst->findITerm("VDD")->connect(vdd_);

  InstanceGrid ig_cc(domain_.get(), "ig_cc", false, cc_inst, {});
  ig_cc.addConnect(std::make_unique<Connect>(&ig_cc, m(3), m(4)));
  ig_cc.addConnect(std::make_unique<Connect>(&ig_cc, m(4), m(5)));
  ig_cc.addConnect(std::make_unique<Connect>(&ig_cc, m(5), m(6)));

  // Touching M3 strap covering the y=[7200, 7500] pin.
  global_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(7800, 7200, 8600, 7500),
                              odb::dbWireShapeType::STRIPE));
  // Closer East M4 target (x=[10600, 11000], dist=600) BLOCKED by an M3
  // obstruction, and farther West M4 target (x=[6000, 6400], dist=1600) OPEN ->
  // fallback picks West!
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(10600, 6000, 11000, 10000),
                              odb::dbWireShapeType::STRIPE));
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(6000, 6000, 6400, 10000),
                              odb::dbWireShapeType::STRIPE));
  obstructions[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              nullptr,
                              odb::Rect(10200, 8000, 10400, 9000),
                              odb::dbWireShapeType::NONE));
  // North M5 target for block_via pin (y=[11000, 11400]).
  global_shapes[m(5)].insert(
      std::make_shared<Shape>(m(5),
                              vdd_,
                              odb::Rect(6000, 11000, 12000, 11400),
                              odb::dbWireShapeType::STRIPE));

  ig_cc.makeShapes(global_shapes, obstructions);

  bool saw_west_fallback = false;
  bool saw_north_bvia = false;
  for (const auto& s : ig_cc.getStraps()) {
    if (s->type() == GridComponent::kMacroEdgeConnect) {
      if (s->getLayer() == m(3)) {
        for (const auto& sp : s->getShapes().at(m(3))) {
          if (sp->getRect().xMin() == 6000) {
            saw_west_fallback = true;
          }
        }
      }
      if (s->getLayer() == m(4)) {
        for (const auto& sp : s->getShapes().at(m(4))) {
          EXPECT_LE(sp->getRect().dx(), 200);  // clamped by M4 maxWidth
          if (sp->getRect().yMax() == 11400) {
            saw_north_bvia = true;
          }
        }
      }
    }
  }
  EXPECT_TRUE(saw_west_fallback);
  EXPECT_TRUE(saw_north_bvia);
}

// ---------------------------------------------------------------------------
// 11. RepairChannelStraps corner cases: horizontal channel, feed-below,
//     isRouteUpOwnedByAnotherGrid, multi-strap, recurring/exhausted, no-snap
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, RepairChannelHorizontalFeedBelowAndGridOwnership)
{
  // Build a horizontal-target repair channel:
  // M1 followpins -> M2 (V) straps (so M2 segments have connections below and
  // are not treated as floating) -> M3 (H) target straps (top layer, so
  // getFeedLayer falls back to feed-below on M2!).
  odb::dbSite* h_site = getOrCreateSite("h_rc_site", 100, 1000);
  for (int i = 0; i < 16; ++i) {
    addRow(("h_rc_r_" + std::to_string(i)).c_str(),
           h_site,
           2000,
           2000 + i * 1000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }
  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);
  addTrackGrid(m(3), true, 0, 200, 100);

  // Add a wrong-direction width table on M3 (H layer, wrong dir = V) and
  // normal width table on M3 (H) to cover getNextWidth wrong-dir skipping.
  auto* wt_h = odb::dbTechLayerWidthTableRule::create(m(3));
  wt_h->setWrongDirection(false);
  wt_h->addWidth(100);
  wt_h->addWidth(200);
  auto* wt_v = odb::dbTechLayerWidthTableRule::create(m(3));
  wt_v->setWrongDirection(true);
  wt_v->addWidth(150);

  CoreGrid cg(domain_.get(), "core_h_rc", false, {});
  cg.addStrap(std::make_unique<FollowPins>(&cg, m(1), 100));
  auto m2_s = std::make_unique<Straps>(&cg, m(2), 200, 2000, 200);
  m2_s->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(m2_s));
  // Wide pitch M3 straps (10000) leave a big horizontal gap y=[5400, 9000].
  auto m3_s = std::make_unique<Straps>(&cg, m(3), 400, 10000, 400);
  m3_s->setOffset(500, StrapOffsetType::kFirst);
  Straps* m3_target = m3_s.get();
  cg.addStrap(std::move(m3_s));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));

  // Also test NONE direction on connect_to defaulting to HORIZONTAL:
  m(5)->setDirection(odb::dbTechLayerDir::NONE);
  {
    RepairChannelStraps none_dir(&cg,
                                 m3_target,
                                 m(5),
                                 {},
                                 {vdd_},
                                 odb::Rect(4000, 5000, 10000, 8000),
                                 odb::Rect(4000, 5000, 10000, 8000),
                                 odb::Rect(4000, 5000, 10000, 8000));
    // M3 is H and NONE defaults to H -> rejected as same direction.
    EXPECT_FALSE(none_dir.isRepairValid());
  }

  // Test horizontal RepairChannelStraps with central obstruction -> horizontal
  // bisection + cutShapes trimming + spacing-only continueRepairs.
  {
    Shape::ObstructionTreeMap h_obs;
    h_obs[m(3)].insert(
        std::make_shared<Shape>(m(3),
                                nullptr,
                                odb::Rect(4000, 6300, 10000, 6700),
                                odb::dbWireShapeType::NONE));
    RepairChannelStraps h_rc(&cg,
                             m3_target,
                             m(2),
                             h_obs,
                             {vdd_, vss_},
                             odb::Rect(4000, 5000, 10000, 8000),
                             odb::Rect(4000, 5000, 10000, 8000),
                             odb::Rect(4000, 5000, 7000, 8000));
    ASSERT_TRUE(h_rc.isRepairValid());
    // Cut M3 at x=[7500, 7800] so the right fragment [7800, 10000] does NOT
    // intersect obs_check_area_ [4000, 7000] and gets pruned by cutShapes!
    h_obs[m(3)].insert(
        std::make_shared<Shape>(m(3),
                                nullptr,
                                odb::Rect(7500, 5000, 7800, 8000),
                                odb::dbWireShapeType::NONE));
    EXPECT_TRUE(h_rc.testBuild({}, h_obs));
    EXPECT_LE(h_rc.getStrapEnd(), 7500);
    // Test addNets + getArea.
    h_rc.addNets({vdd_});
    EXPECT_EQ(h_rc.getArea(), odb::Rect(4000, 5000, 10000, 8000));

    // Spacing-only continueRepairs: start at min_width=100 with spacing=400.
    Straps thin_tgt(&cg, m(3), 100, 4000, 400);
    RepairChannelStraps sp_rc(&cg,
                              &thin_tgt,
                              m(2),
                              {},
                              {vdd_, vss_},
                              odb::Rect(4000, 5000, 10000, 8000),
                              odb::Rect(4000, 5000, 10000, 8000),
                              odb::Rect(4000, 5000, 10000, 8000));
    ASSERT_TRUE(sp_rc.isRepairValid());
    EXPECT_FALSE(sp_rc.isAtEndOfRepairOptions());
    sp_rc.continueRepairs({});
    EXPECT_TRUE(sp_rc.isAtEndOfRepairOptions());
  }

  // Cut M2 straps horizontally at y=[5200, 5400] and y=[8600, 8800] (between
  // M1 followpin rows at 5000/6000 and 8000/9000 so M1 stays connected) over
  // x=[4000, 15000] (leaving powered M2 straps at x<=3500 on the left uncut to
  // feed the M3 repair strap from below!). Mark x=[10000, 15000] as owned by
  // another grid (kGridObs on M3) so isRouteUpOwnedByAnotherGrid skips it.
  CoreGrid other_grid(domain_.get(), "other_g", false, {});
  Shape::ShapeTreeMap global_s;
  Shape::ObstructionTreeMap obs;
  obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                           nullptr,
                                           odb::Rect(4000, 5200, 15000, 5400),
                                           odb::dbWireShapeType::NONE));
  obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                           nullptr,
                                           odb::Rect(4000, 8600, 15000, 8800),
                                           odb::dbWireShapeType::NONE));
  // Cut one vertical gap on M2 at x=[8000, 10000] so the pocket is split into
  // left [4000, 8000] (to be repaired) and right [10000, 15000] (claimed by
  // other_grid).
  obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                           nullptr,
                                           odb::Rect(8000, 5200, 10000, 8800),
                                           odb::dbWireShapeType::NONE));
  obs[m(3)].insert(std::make_shared<GridObsShape>(
      m(3), odb::Rect(10000, 5200, 15000, 8800), &other_grid));
  // Own grid obs on a sub-strip does not suppress repair and forces bisection.
  obs[m(3)].insert(std::make_shared<GridObsShape>(
      m(3), odb::Rect(4000, 5200, 5000, 6200), &cg));

  for (const auto& s : cg.getStraps()) {
    s->makeShapes(global_s);
    s->cutShapes(obs);
    s->getShapes(global_s);
    s->getObstructions(obs);
  }
  cg.makeVias(global_s, obs, obs);

  // findRepairChannels finds the left multi-strap M2 pocket (and extends to
  // feed-below M2 straps that have connections above!).
  const auto channels = RepairChannelStraps::findRepairChannels(&cg, obs);
  ASSERT_FALSE(channels.empty());
  bool found_m2_channel = false;
  for (const auto& ch : channels) {
    if (ch.connect_to == m(2)) {
      found_m2_channel = true;
      // Should not originate inside other_grid's claimed region [10000, 15000].
      EXPECT_LT(ch.obs_area.xMax(), 10000);
    }
  }
  EXPECT_TRUE(found_m2_channel);

  // Repair runs cleanly and adds an M3 repair strap.
  RepairChannelStraps::repairGridChannels(
      &cg, global_s, obs, /*allow=*/true, nullptr);
  bool added_m3_repair = false;
  for (const auto& s : cg.getStraps()) {
    if (s->type() == GridComponent::kRepairChannel && s->getLayer() == m(3)) {
      added_m3_repair = true;
    }
  }
  EXPECT_TRUE(added_m3_repair);

  // Also test recurring channel + options_exhausted: place a
  // RepairChannelStraps on a grid whose pocket still fails via creation (V2 cut
  // blocked), so repairGridChannels calls continueRepairs and eventually hits
  // options_exhausted.
  CoreGrid cg_rec(domain_.get(), "core_rec", false, {});
  cg_rec.addStrap(std::make_unique<FollowPins>(&cg_rec, m(1), 100));
  auto m2_r = std::make_unique<Straps>(&cg_rec, m(2), 200, 2000, 200);
  m2_r->setOffset(500, StrapOffsetType::kFirst);
  cg_rec.addStrap(std::move(m2_r));
  auto m3_r = std::make_unique<Straps>(&cg_rec, m(3), 200, 10000, 200);
  m3_r->setOffset(500, StrapOffsetType::kFirst);
  cg_rec.addStrap(std::move(m3_r));
  cg_rec.addConnect(std::make_unique<Connect>(&cg_rec, m(1), m(2)));
  cg_rec.addConnect(std::make_unique<Connect>(&cg_rec, m(2), m(3)));

  Shape::ShapeTreeMap gs_rec;
  Shape::ObstructionTreeMap obs_rec;
  obs_rec[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              nullptr,
                              odb::Rect(2000, 5000, 18000, 5400),
                              odb::dbWireShapeType::NONE));
  obs_rec[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              nullptr,
                              odb::Rect(2000, 9000, 18000, 9400),
                              odb::dbWireShapeType::NONE));
  // Block V2 cut layer across y=[5400, 9000] so M3 repair straps can be built
  // on M3, but vias to M2 fail -> channel recurs -> continueRepairs ->
  // options_exhausted!
  obs_rec[v(2)].insert(
      std::make_shared<Shape>(v(2),
                              nullptr,
                              odb::Rect(2000, 5400, 18000, 9000),
                              odb::dbWireShapeType::NONE));

  for (const auto& s : cg_rec.getStraps()) {
    s->makeShapes(gs_rec);
    s->cutShapes(obs_rec);
    s->getShapes(gs_rec);
    s->getObstructions(obs_rec);
  }
  cg_rec.makeVias(gs_rec, obs_rec, obs_rec);

  const std::string rec_log = captureLog([&] {
    RepairChannelStraps::repairGridChannels(
        &cg_rec, gs_rec, obs_rec, /*allow=*/true, nullptr);
  });
  EXPECT_THAT(rec_log, HasSubstr("PDN-0178"));
}

// ---------------------------------------------------------------------------
// 12. Straps & FollowPins with obstructions, L-shaped FollowPins, backside
//     FollowPins, and single-strap repair-channel skip
// ---------------------------------------------------------------------------

TEST_F(TestStrapsSuite, StrapsFollowPinsObstructionsPolygonBacksideAndSkip)
{
  // 1) L-shaped polygon core + L-shaped die for FollowPins::makeShapes AND
  //    Straps::make() with routing obstructions!
  block()->setDieArea(odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {20000, 0},
      {20000, 12000},
      {12000, 12000},
      {12000, 20000},
      {0, 20000},
  }));
  block()->setCoreArea(odb::Rect(2000, 2000, 18000, 18000));
  odb::dbSite* lsite = getOrCreateSite("l_fp_site", 100, 2000);
  for (int i = 0; i < 4; ++i) {
    addRow(("lfp_b_" + std::to_string(i)).c_str(),
           lsite,
           2000,
           2000 + i * 2000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }
  for (int i = 0; i < 4; ++i) {
    addRow(("lfp_t_" + std::to_string(i)).c_str(),
           lsite,
           2000,
           10000 + i * 2000,
           80,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }

  CoreGrid lcg(domain_.get(), "l_fp_core", false, {});
  auto lring = std::make_unique<Rings>(
      &lcg,
      Rings::Layer{.layer = m(1), .width = 400, .spacing = 200},
      Rings::Layer{.layer = m(2), .width = 400, .spacing = 200});
  lring->setNets({vdd_});
  lring->makeShapes({});
  lcg.addRing(std::move(lring));

  // FollowPins with kRings on L-shaped core: narrow top-left leg rows
  // (y > 10000) extend to THAT leg's ring at x=10400 (NOT wide leg's 18400),
  // and with kBoundary they stop at the L-die wall x=12000 (NOT 20000)!
  FollowPins fp_l(&lcg, m(1), 100);
  fp_l.setExtend(ExtensionMode::kRings);
  fp_l.makeShapes({});
  bool saw_top_ring_ext = false;
  bool saw_bot_ring_ext = false;
  for (const auto& sp : fp_l.getShapes().at(m(1))) {
    const odb::Rect& r = sp->getRect();
    if (r.yCenter() >= 12000) {
      EXPECT_EQ(r.xMax(), 10400);
      saw_top_ring_ext = true;
    } else if (r.yCenter() <= 8000) {
      EXPECT_EQ(r.xMax(), 18400);
      saw_bot_ring_ext = true;
    }
  }
  EXPECT_TRUE(saw_top_ring_ext);
  EXPECT_TRUE(saw_bot_ring_ext);

  fp_l.setExtend(ExtensionMode::kBoundary);
  fp_l.makeShapes({});
  for (const auto& sp : fp_l.getShapes().at(m(1))) {
    const odb::Rect& r = sp->getRect();
    if (r.yCenter() >= 12000) {
      EXPECT_EQ(r.xMax(), 12000);
    } else if (r.yCenter() <= 8000) {
      EXPECT_EQ(r.xMax(), 20000);
    }
  }

  // FollowPins::make() with a macro/routing obstruction cutting across rows:
  // rail at y=4000 gets split into left [<= 5900] and right [>= 7100].
  Shape::ShapeTreeMap fp_shapes;
  Shape::ObstructionTreeMap fp_obs;
  fp_obs[m(1)].insert(std::make_shared<Shape>(m(1),
                                              nullptr,
                                              odb::Rect(6000, 3500, 7000, 4500),
                                              odb::dbWireShapeType::NONE));
  fp_l.setExtend(ExtensionMode::kCore);
  EXPECT_TRUE(fp_l.make(fp_shapes, fp_obs));
  int y4000_pieces = 0;
  for (const auto& sp : fp_l.getShapes().at(m(1))) {
    if (sp->getRect().yCenter() == 4000) {
      EXPECT_FALSE(sp->getRect().intersects(odb::Rect(6000, 3500, 7000, 4500)));
      y4000_pieces++;
    }
  }
  EXPECT_EQ(y4000_pieces, 2);

  // Straps::make() with routing obstruction cutting a vertical M2 strap:
  Straps vs(&lcg, m(2), 200, 4000, 200);
  vs.setOffset(1000, StrapOffsetType::kFirst);
  Shape::ShapeTreeMap s_shapes;
  Shape::ObstructionTreeMap s_obs;
  s_obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                             nullptr,
                                             odb::Rect(2500, 4000, 3800, 5000),
                                             odb::dbWireShapeType::NONE));
  EXPECT_TRUE(vs.make(s_shapes, s_obs));
  int cut_col_pieces = 0;
  for (const auto& sp : vs.getShapes().at(m(2))) {
    EXPECT_FALSE(sp->getRect().intersects(odb::Rect(2500, 4000, 3800, 5000)));
    if (sp->getRect().xCenter() == 3000) {
      cut_col_pieces++;
    }
  }
  EXPECT_EQ(cut_col_pieces, 2);

  // 2) Backside FollowPins must NOT fall back to frontside M1 pins:
  //    Add a frontside stdcell with offset M1 pins (y=300, y=1700) on lsite;
  //    frontside M3 picks up y=300/1700, while a backside layer uses row edges
  //    (y=0/2000) because isBackside() differs!
  makeStdCellMaster(
      "FRONT_OFFSET_CELL", lsite, 200, 2000, m(1), 250, 350, 1650, 1750);
  odb::dbTechLayer* bm1 = tst::addRoutingLayer(
      tech(),
      "BM1_FP",
      {.direction = odb::dbTechLayerDir::HORIZONTAL, .width = 100});
  bm1->setBackside(true);
  bm1->setSpacing(100);
  FollowPins fp_back(&lcg, bm1, 100);
  fp_back.makeShapes({});
  ASSERT_GT(fp_back.getShapeCount(), 0);
  for (const auto& sp : fp_back.getShapes().at(bm1)) {
    // Must be on row boundaries (multiples of 2000), NOT frontside pin offset
    // 2300/3700!
    EXPECT_EQ(sp->getRect().yCenter() % 2000, 0);
  }

  // 3) Single isolated non-followpin strap (strap_count == 1) is SKIPPED by
  //    findRepairChannels (while >1 straps form a repair channel).
  CoreGrid cg_single(domain_.get(), "single_skip", false, {});
  cg_single.addStrap(std::make_unique<FollowPins>(&cg_single, m(1), 100));
  auto m2_one = std::make_unique<Straps>(&cg_single, m(2), 200, 10000, 200, 1);
  m2_one->setNets({vdd_});  // single strap only!
  m2_one->setOffset(500, StrapOffsetType::kFirst);
  cg_single.addStrap(std::move(m2_one));
  auto m3_top = std::make_unique<Straps>(&cg_single, m(3), 200, 12000, 200);
  m3_top->setOffset(500, StrapOffsetType::kFirst);
  cg_single.addStrap(std::move(m3_top));
  cg_single.addConnect(std::make_unique<Connect>(&cg_single, m(1), m(2)));
  cg_single.addConnect(std::make_unique<Connect>(&cg_single, m(2), m(3)));

  Shape::ShapeTreeMap gs_one;
  Shape::ObstructionTreeMap obs_one;
  // Cut the single M2 strap at y=[4500..4800] and y=[7500..7800] so an isolated
  // single M2 piece sits in y=[4800..7500] (powered from M1 below -> not
  // floating, but strap_count == 1 -> skipped by findRepairChannels!).
  obs_one[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              nullptr,
                              odb::Rect(2000, 4500, 4000, 4800),
                              odb::dbWireShapeType::NONE));
  obs_one[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              nullptr,
                              odb::Rect(2000, 7500, 4000, 7800),
                              odb::dbWireShapeType::NONE));
  for (const auto& s : cg_single.getStraps()) {
    s->makeShapes(gs_one);
    s->cutShapes(obs_one);
    s->getShapes(gs_one);
    s->getObstructions(obs_one);
  }
  cg_single.makeVias(gs_one, obs_one, obs_one);
  for (const auto& ch :
       RepairChannelStraps::findRepairChannels(&cg_single, obs_one)) {
    EXPECT_NE(ch.connect_to, m(2))
        << "Single isolated M2 strap should not trigger a repair channel";
  }
}

TEST_F(TestStrapsSuite, RepairChannelStrapsRespectRealMacroHaloObstructions)
{
  // Place two FIRM BLOCK macros flanking a core channel at y=[6000..12000]:
  // - Left macro at [2000..5000, 6000..12000] with right halo 500 -> claims
  //   x up to 5500 on its grid layer M3.
  // - Right macro at [11000..14000, 6000..12000] with left halo 500 -> claims
  //   x from 10500 on its grid layer M3.
  odb::dbSite* site = getOrCreateSite("ch_site", 100, 1000);
  for (int i = 0; i < 16; ++i) {
    addRow(("chr_" + std::to_string(i)).c_str(),
           site,
           2000,
           2000 + i * 1000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }
  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);
  addTrackGrid(m(3), true, 0, 200, 100);

  odb::dbMaster* mac = odb::dbMaster::create(lib(), "CH_MAC");
  mac->setType(odb::dbMasterType::BLOCK);
  mac->setWidth(3000);
  mac->setHeight(6000);
  for (auto [pname, sig] : std::vector<std::pair<const char*, odb::dbSigType>>{
           {"VDD", odb::dbSigType::POWER},
           {"VSS", odb::dbSigType::GROUND},
       }) {
    auto* mt = odb::dbMTerm::create(mac, pname, odb::dbIoType::INOUT, sig);
    odb::dbBox::create(odb::dbMPin::create(mt), m(3), 0, 0, 3000, 6000);
  }
  odb::dbBox::create(mac, m(2), 0, 0, 3000, 6000);
  mac->setFrozen();

  auto* mac_l = odb::dbInst::create(block(), mac, "u_mac_l");
  mac_l->setLocation(2000, 6000);
  mac_l->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  mac_l->findITerm("VDD")->connect(vdd_);
  mac_l->findITerm("VSS")->connect(vss_);

  auto* mac_r = odb::dbInst::create(block(), mac, "u_mac_r");
  mac_r->setLocation(11000, 6000);
  mac_r->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  mac_r->findITerm("VDD")->connect(vdd_);
  mac_r->findITerm("VSS")->connect(vss_);

  InstanceGrid ig_l(domain_.get(), "MacL", true, mac_l, {});
  ig_l.addHalo({.left = 0, .bottom = 0, .right = 500, .top = 0});
  ig_l.addStrap(std::make_unique<Straps>(&ig_l, m(3), 200, 2000, 200));

  InstanceGrid ig_r(domain_.get(), "MacR", true, mac_r, {});
  ig_r.addHalo({.left = 500, .bottom = 0, .right = 0, .top = 0});
  ig_r.addStrap(std::make_unique<Straps>(&ig_r, m(3), 200, 2000, 200));

  // Build real grid-level obstructions from both haloed InstanceGrids.
  ShapeVectorMap obs_vec;
  ig_l.getGridLevelObstructions(obs_vec);
  ig_r.getGridLevelObstructions(obs_vec);
  Shape::ObstructionTreeMap obs;
  for (const auto& [layer, vec] : obs_vec) {
    obs[layer].insert(vec.begin(), vec.end());
  }
  // Cut M2 above and below the macro band [6000..12000] across the channel
  // x=[5500..10500] so the channel M2 straps are disconnected from M3 at
  // y=3000 and y=15000, while powered M2 straps at x>=15000 feed from outside.
  obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                           nullptr,
                                           odb::Rect(5500, 6000, 10500, 6200),
                                           odb::dbWireShapeType::NONE));
  obs[m(2)].insert(std::make_shared<Shape>(m(2),
                                           nullptr,
                                           odb::Rect(5500, 11800, 10500, 12000),
                                           odb::dbWireShapeType::NONE));

  CoreGrid cg(domain_.get(), "ch_core", true, {});
  cg.addStrap(std::make_unique<FollowPins>(&cg, m(1), 100));
  auto m2 = std::make_unique<Straps>(&cg, m(2), 200, 1500, 200);
  m2->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(m2));
  auto m3 = std::make_unique<Straps>(&cg, m(3), 200, 12000, 200);
  m3->setOffset(1000, StrapOffsetType::kFirst);
  cg.addStrap(std::move(m3));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));

  Shape::ShapeTreeMap global_s;
  for (const auto& s : cg.getStraps()) {
    s->makeShapes(global_s);
    s->cutShapes(obs);
    s->getShapes(global_s);
    s->getObstructions(obs);
  }
  cg.makeVias(global_s, obs, obs);

  // Repair channel must originate strictly inside the halo-free channel
  // [5500..10500], NOT inside either macro's haloed M3 footprint!
  const auto channels = RepairChannelStraps::findRepairChannels(&cg, obs);
  ASSERT_FALSE(channels.empty());
  const odb::Rect left_halo_box(2000, 6000, 5500, 12000);
  const odb::Rect right_halo_box(10500, 6000, 14000, 12000);
  bool found_channel_in_gap = false;
  for (const auto& ch : channels) {
    if (ch.connect_to == m(2)) {
      found_channel_in_gap = true;
      EXPECT_GE(ch.obs_area.xMin(), 5500);
      EXPECT_LE(ch.obs_area.xMax(), 10500);
    }
  }
  EXPECT_TRUE(found_channel_in_gap);

  RepairChannelStraps::repairGridChannels(
      &cg, global_s, obs, /*allow=*/true, nullptr);
  int repair_shapes = 0;
  for (const auto& s : cg.getStraps()) {
    if (s->type() == GridComponent::kRepairChannel) {
      for (const auto& [layer, tree] : s->getShapes()) {
        for (const auto& sp : tree) {
          ++repair_shapes;
          EXPECT_FALSE(sp->getRect().overlaps(left_halo_box));
          EXPECT_FALSE(sp->getRect().overlaps(right_halo_box));
        }
      }
    }
  }
  EXPECT_GT(repair_shapes, 0);
}

// Covers Straps::clipToExtent (empty/disjoint/merging touching runs on both
// orientations), Straps::makeStraps boundary guards (mirror beyond-limit,
// abs_start/abs_end clamp), checkLayerOffsetSpecification(false), and
// FollowPins::determineWidth without stdcell rails.
TEST_F(TestStrapsSuite, StrapsSweepBoundsClippingAndFollowPinEdgeCases)
{
  CoreGrid cg(domain_.get(), "clip_grid", false, {});
  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);

  // 1) clipToExtent: empty extent, disjoint extent, and merging touching runs
  //    for both horizontal (M1) and vertical (M2).
  TestableStraps h_strap(&cg, m(1), 200, 1000, 200);
  const odb::Rect h_rect(2000, 4000, 8000, 4200);
  EXPECT_EQ(h_strap.clipToExtent(h_rect, Region()),
            std::vector<odb::Rect>{h_rect});
  EXPECT_EQ(h_strap.clipToExtent(h_rect, Region(odb::Rect(0, 0, 500, 500))),
            std::vector<odb::Rect>{h_rect});
  // L-shaped Region whose Boost decomposition produces TWO rects across y=5000
  // with overlapping X projections [2500..7500] and [2500..5000] -> exercises
  // the run-merge loop (start <= last_end) for horizontal straps.
  const Region h_lshape(std::vector<odb::Rect>{
      odb::Rect(2500, 3000, 7500, 5000),
      odb::Rect(2500, 5000, 5000, 7000),
  });
  EXPECT_EQ(h_strap.clipToExtent(odb::Rect(2000, 4800, 8000, 5200), h_lshape),
            std::vector<odb::Rect>{odb::Rect(2500, 4800, 7500, 5200)});

  // Vertical strap spanning x=5000 across an L-shaped Region whose
  // decomposition produces TWO rects with overlapping Y projections
  // [2500..7500] and [2500..5000] -> exercises the vertical run-merge loop.
  TestableStraps v_strap(&cg, m(2), 200, 1000, 200);
  const Region v_lshape(std::vector<odb::Rect>{
      odb::Rect(3000, 2500, 5000, 7500),
      odb::Rect(5000, 2500, 7000, 5000),
  });
  EXPECT_EQ(v_strap.clipToExtent(odb::Rect(4800, 2000, 5200, 8000), v_lshape),
            std::vector<odb::Rect>{odb::Rect(4800, 2500, 5200, 7500)});

  // 2) Straps::makeStraps: mirror sweep hitting beyond_limit + abs_start /
  //    abs_end clipping on both X (vertical) and Y (horizontal) straps, plus
  //    checkLayerOffsetSpecification(false) when offset exceeds core width.
  TestableStraps too_far(&cg, m(2), 200, 1000, 200);
  too_far.setOffset(17000, StrapOffsetType::kFirst);
  EXPECT_FALSE(too_far.checkLayerOffsetSpecification(/*error=*/false));

  // Narrow die == core [2000..2600] with wide straps (width=400) starting at
  // offset=0 -> first strap's xMin/yMin < abs_start (2000), and mirrored sweep
  // stops at at_or_beyond_limit / beyond_limit.
  block()->setDieArea(odb::Rect(2000, 2000, 2600, 2600));
  block()->setCoreArea(odb::Rect(2000, 2000, 2600, 2600));
  CoreGrid narrow_cg(domain_.get(), "narrow_cg", false, {});
  Straps v_narrow(&narrow_cg, m(2), 400, 600, 200);
  v_narrow.setOffset(0, StrapOffsetType::kFirst);
  v_narrow.setSnapToGrid(true);
  v_narrow.makeShapes({});
  if (v_narrow.getShapes().contains(m(2))) {
    for (const auto& sp : v_narrow.getShapes().at(m(2))) {
      EXPECT_GE(sp->getRect().xMin(), 2000);
      EXPECT_LE(sp->getRect().xMax(), 2600);
    }
  }

  Straps h_narrow(&narrow_cg, m(1), 400, 600, 200);
  h_narrow.setOffset(0, StrapOffsetType::kFirst);
  h_narrow.setSnapToGrid(true);
  h_narrow.makeShapes({});
  if (h_narrow.getShapes().contains(m(1))) {
    for (const auto& sp : h_narrow.getShapes().at(m(1))) {
      EXPECT_GE(sp->getRect().yMin(), 2000);
      EXPECT_LE(sp->getRect().yMax(), 2600);
    }
  }

  // Restore full die/core area and test FollowPins::determineWidth skipping a
  // non-ROUTING (CUT) pin box on a stdcell master.
  block()->setDieArea(odb::Rect(0, 0, 20000, 20000));
  block()->setCoreArea(odb::Rect(2000, 2000, 18000, 18000));
  odb::dbSite* cut_site = getOrCreateSite("cut_fp_site", 100, 1000);
  addRow("cut_r0", cut_site, 2000, 2000, 100, odb::dbOrientType::R0);
  odb::dbMaster* cut_cell = odb::dbMaster::create(lib(), "CUT_PIN_STDCELL");
  cut_cell->setType(odb::dbMasterType::CORE);
  cut_cell->setWidth(100);
  cut_cell->setHeight(1000);
  cut_cell->setSite(cut_site);
  {
    auto* mt = odb::dbMTerm::create(
        cut_cell, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    auto* mp = odb::dbMPin::create(mt);
    odb::dbBox::create(mp, v(1), 20, 940, 80, 1000);  // CUT layer -> skipped
    odb::dbBox::create(mp, m(1), 0, 880, 100, 1000);  // dy = 120 -> picked
    auto* mt_g = odb::dbMTerm::create(
        cut_cell, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
    auto* mp_g = odb::dbMPin::create(mt_g);
    odb::dbBox::create(mp_g, m(1), 0, 0, 100, 120);
  }
  cut_cell->setFrozen();
  FollowPins fp_auto(&cg, m(1), /*width=*/0);
  fp_auto.makeShapes({});
  EXPECT_EQ(fp_auto.getWidth(), 120);
}

// Covers PadDirectConnectionStraps::getPinsFormingRing rejection paths:
// obstruction/pin above routing layer, intersecting pin on routing layer, and
// center pad with NONE edge.
TEST_F(TestStrapsSuite, PadDirectConnectionRingRejections)
{
  CoreGrid cg(domain_.get(), "pad_ring_rej_cg", false, {});
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));
  auto pin_counts = std::make_shared<odb::PtrMap<odb::dbNet, int>>();

  // 1) getPinsFormingRing rejection cases on WEST edge pads:
  //    (a) Obstruction on layer ABOVE routing_layer (pin on M1 -> routing M2,
  //        obs on M3) -> cannot use kOverPads (falls back to kEdge on M1 or
  //        kNone).
  auto* pad_obs_above = makePadInst("PAD_OBS_ABOVE",
                                    "u_pad_obs_above",
                                    0,
                                    4000,
                                    1000,
                                    2000,
                                    {
                                        {
                                            "VDD",
                                            odb::dbSigType::POWER,
                                            m(1),
                                            odb::Rect(200, 0, 800, 2000),
                                            vdd_,
                                        },
                                    });
  odb::dbBox::create(pad_obs_above->getMaster(), m(3), 0, 0, 1000, 2000);
  {
    PadDirectConnectionStraps p(
        &cg, pad_obs_above->findITerm("VDD"), {}, pin_counts);
    EXPECT_NE(p.getLayer(), m(2));
  }

  //    (b) Another MTerm pin geometry on layer ABOVE routing_layer (M3).
  auto* pad_pin_above = makePadInst("PAD_PIN_ABOVE",
                                    "u_pad_pin_above",
                                    0,
                                    7000,
                                    1000,
                                    2000,
                                    {
                                        {
                                            "VDD",
                                            odb::dbSigType::POWER,
                                            m(1),
                                            odb::Rect(200, 0, 800, 2000),
                                            vdd_,
                                        },
                                        {
                                            "VSS",
                                            odb::dbSigType::GROUND,
                                            m(3),
                                            odb::Rect(0, 0, 1000, 2000),
                                            vss_,
                                        },
                                    });
  {
    PadDirectConnectionStraps p(
        &cg, pad_pin_above->findITerm("VDD"), {}, pin_counts);
    EXPECT_NE(p.getLayer(), m(2));
  }

  //    (c) Another MTerm pin on routing_layer (M2) intersecting the ring pin.
  auto* pad_pin_same = makePadInst("PAD_PIN_SAME",
                                   "u_pad_pin_same",
                                   0,
                                   10000,
                                   1000,
                                   2000,
                                   {
                                       {
                                           "VDD",
                                           odb::dbSigType::POWER,
                                           m(1),
                                           odb::Rect(200, 0, 800, 2000),
                                           vdd_,
                                       },
                                       {
                                           "VSS",
                                           odb::dbSigType::GROUND,
                                           m(2),
                                           odb::Rect(300, 500, 700, 1500),
                                           vss_,
                                       },
                                   });
  {
    PadDirectConnectionStraps p(
        &cg, pad_pin_same->findITerm("VDD"), {}, pin_counts);
    EXPECT_NE(p.getLayer(), m(2));
  }

  //    (d) Pad placed in the center of the die (not on any die edge) -> NONE.
  auto* pad_center = makePadInst("PAD_CENTER",
                                 "u_pad_center",
                                 9000,
                                 9000,
                                 1000,
                                 2000,
                                 {
                                     {
                                         "VDD",
                                         odb::dbSigType::POWER,
                                         m(1),
                                         odb::Rect(200, 0, 800, 2000),
                                         vdd_,
                                     },
                                 });
  {
    PadDirectConnectionStraps p(
        &cg, pad_center->findITerm("VDD"), {}, pin_counts);
    EXPECT_FALSE(p.canConnect());
    p.makeShapes({});
    EXPECT_EQ(p.getShapeCount(), 0);
  }
}

// Covers PadDirectConnectionStraps kEdge target filtering (wrong orientation,
// partial overlap, InstanceGrid, FOLLOWPIN), empty other_shapes early return,
// H/V maxWidth clamping, and 4-edge cutShapes kPadObs/kGridObs filtering.
TEST_F(TestStrapsSuite, PadDirectConnectionEdgeFiltersMaxWidthAndCut)
{
  CoreGrid cg(domain_.get(), "pad_edge_cg", false, {});
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));
  auto pin_counts = std::make_shared<odb::PtrMap<odb::dbNet, int>>();

  auto* pad_west = makePadInst("PAD_W_EDGE",
                               "u_pad_west",
                               0,
                               13000,
                               1000,
                               1000,
                               {
                                   {
                                       "VDD",
                                       odb::dbSigType::POWER,
                                       m(1),
                                       odb::Rect(500, 200, 1000, 800),
                                       vdd_,
                                   },
                               });
  auto* pad_south = makePadInst("PAD_S_EDGE",
                                "u_pad_south",
                                13000,
                                0,
                                1000,
                                1000,
                                {
                                    {
                                        "VDD",
                                        odb::dbSigType::POWER,
                                        m(2),
                                        odb::Rect(200, 500, 800, 1000),
                                        vdd_,
                                    },
                                });

  // Create a dummy InstanceGrid to own a shape that isTargetShape must reject.
  odb::dbMaster* dummy_mac = odb::dbMaster::create(lib(), "INST_TARGET_MAC");
  dummy_mac->setType(odb::dbMasterType::BLOCK);
  dummy_mac->setWidth(1000);
  dummy_mac->setHeight(1000);
  dummy_mac->setFrozen();
  odb::dbInst* dummy_inst
      = odb::dbInst::create(block(), dummy_mac, "u_dummy_mac");
  dummy_inst->setLocation(6000, 6000);
  dummy_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  InstanceGrid ig(domain_.get(), "ig_reject", false, dummy_inst, {});
  Straps ig_strap(&ig, m(2), 200, 1000, 200);

  Shape::ShapeTreeMap other_shapes;
  // Horizontal wrong-orientation M2 target & partial-overlap M2 target (skip)
  auto h_wrong = std::make_shared<Shape>(m(2),
                                         vdd_,
                                         odb::Rect(1500, 13200, 3500, 13400),
                                         odb::dbWireShapeType::STRIPE);
  auto v_partial = std::make_shared<Shape>(m(2),
                                           vdd_,
                                           odb::Rect(1800, 13400, 2000, 15000),
                                           odb::dbWireShapeType::STRIPE);
  // InstanceGrid-owned vertical M2 target closer than real target (must skip!)
  auto ig_closer = std::make_shared<Shape>(m(2),
                                           vdd_,
                                           odb::Rect(2200, 12000, 2400, 15000),
                                           odb::dbWireShapeType::STRIPE);
  ig_closer->setGridComponent(&ig_strap);
  // FOLLOWPIN vertical M2 target closer than real target (must skip!)
  auto fp_closer = std::make_shared<Shape>(m(2),
                                           vdd_,
                                           odb::Rect(2500, 12000, 2700, 15000),
                                           odb::dbWireShapeType::FOLLOWPIN);
  // Real valid vertical M2 ring target at x=[3000..3200].
  auto v_valid = std::make_shared<Shape>(m(2),
                                         vdd_,
                                         odb::Rect(3000, 12000, 3200, 15000),
                                         odb::dbWireShapeType::RING);
  other_shapes[m(2)].insert(h_wrong);
  other_shapes[m(2)].insert(v_partial);
  other_shapes[m(2)].insert(ig_closer);
  other_shapes[m(2)].insert(fp_closer);
  other_shapes[m(2)].insert(v_valid);

  // For SOUTH pad (pin on M2 connecting to horizontal M3):
  // wrong-orientation vertical M3 + partial-overlap horizontal M3 + valid M3.
  auto v_wrong_m3 = std::make_shared<Shape>(m(3),
                                            vdd_,
                                            odb::Rect(13200, 1500, 13400, 3500),
                                            odb::dbWireShapeType::STRIPE);
  auto h_partial_m3
      = std::make_shared<Shape>(m(3),
                                vdd_,
                                odb::Rect(13500, 1800, 15000, 2000),
                                odb::dbWireShapeType::STRIPE);
  auto h_valid_m3 = std::make_shared<Shape>(m(3),
                                            vdd_,
                                            odb::Rect(12000, 3000, 15000, 3200),
                                            odb::dbWireShapeType::RING);
  other_shapes[m(3)].insert(v_wrong_m3);
  other_shapes[m(3)].insert(h_partial_m3);
  other_shapes[m(3)].insert(h_valid_m3);

  // Set maxWidth = 300 (< 600 pin width) on M1 and M2 to test both H & V clamp.
  m(1)->setMaxWidth(300);
  m(2)->setMaxWidth(300);

  {
    PadDirectConnectionStraps pw(
        &cg, pad_west->findITerm("VDD"), {}, pin_counts);
    ASSERT_TRUE(pw.canConnect());
    pw.makeShapes({});  // empty other_shapes early return
    EXPECT_EQ(pw.getShapeCount(), 0);
    pw.makeShapes(other_shapes);
    ASSERT_EQ(pw.getShapeCount(), 1);
    const odb::Rect r = (*pw.getShapes().at(m(1)).begin())->getRect();
    EXPECT_EQ(r.dy(), 300);     // clamped by M1 maxWidth
    EXPECT_EQ(r.xMax(), 3200);  // snapped to v_valid (skipped ig_closer/fp)

    // cutShapes on kEdge: kPadObs behind WEST edge (xMax <= 1000) and own
    // kGridObs are ignored; kPadObs in front of edge cuts the strap!
    Shape::ObstructionTreeMap obs;
    auto behind_obs = std::make_shared<Shape>(
        m(1), odb::Rect(0, 13000, 900, 13600), Shape::kPadObs);
    behind_obs->setObstruction(behind_obs->getRect());
    auto own_gobs = std::make_shared<GridObsShape>(
        m(1), odb::Rect(1200, 13000, 1400, 13600), &cg);
    own_gobs->setObstruction(own_gobs->getRect());
    auto front_obs = std::make_shared<Shape>(
        m(1), odb::Rect(2000, 13000, 2200, 13600), Shape::kPadObs);
    front_obs->setObstruction(front_obs->getRect());
    obs[m(1)].insert(behind_obs);
    obs[m(1)].insert(own_gobs);
    obs[m(1)].insert(front_obs);
    pw.cutShapes(obs);
    EXPECT_EQ(pw.getShapeCount(), 2);
  }
  {
    PadDirectConnectionStraps ps(
        &cg, pad_south->findITerm("VDD"), {}, pin_counts);
    ASSERT_TRUE(ps.canConnect());
    ps.makeShapes(other_shapes);
    ASSERT_EQ(ps.getShapeCount(), 1);
    const odb::Rect r = (*ps.getShapes().at(m(2)).begin())->getRect();
    EXPECT_EQ(r.dx(), 300);     // clamped by M2 maxWidth
    EXPECT_EQ(r.yMax(), 3200);  // snapped to h_valid_m3

    // Exercise SOUTH kEdge is_behind_edge in cutShapes.
    Shape::ObstructionTreeMap obs_s;
    auto behind_s = std::make_shared<Shape>(
        m(2), odb::Rect(13000, 0, 13800, 900), Shape::kPadObs);
    behind_s->setObstruction(behind_s->getRect());
    obs_s[m(2)].insert(behind_s);
    ps.cutShapes(obs_s);
    EXPECT_EQ(ps.getShapeCount(), 1);
  }
  // Exercise NORTH and EAST kEdge is_behind_edge in cutShapes.
  {
    auto* pad_n_cut = makePadInst("PAD_N_CUT",
                                  "u_pad_n_cut",
                                  13000,
                                  19000,
                                  1000,
                                  1000,
                                  {
                                      {
                                          "VDD",
                                          odb::dbSigType::POWER,
                                          m(2),
                                          odb::Rect(200, 0, 800, 500),
                                          vdd_,
                                      },
                                  });
    auto* pad_e_cut = makePadInst("PAD_E_CUT",
                                  "u_pad_e_cut",
                                  19000,
                                  13000,
                                  1000,
                                  1000,
                                  {
                                      {
                                          "VDD",
                                          odb::dbSigType::POWER,
                                          m(1),
                                          odb::Rect(0, 200, 500, 800),
                                          vdd_,
                                      },
                                  });
    other_shapes[m(3)].insert(
        std::make_shared<Shape>(m(3),
                                vdd_,
                                odb::Rect(12000, 16800, 15000, 17000),
                                odb::dbWireShapeType::RING));
    other_shapes[m(2)].insert(
        std::make_shared<Shape>(m(2),
                                vdd_,
                                odb::Rect(16800, 12000, 17000, 15000),
                                odb::dbWireShapeType::RING));

    PadDirectConnectionStraps pn(
        &cg, pad_n_cut->findITerm("VDD"), {}, pin_counts);
    pn.makeShapes(other_shapes);
    ASSERT_EQ(pn.getShapeCount(), 1);
    Shape::ObstructionTreeMap obs_n;
    auto behind_n = std::make_shared<Shape>(
        m(2), odb::Rect(13000, 19100, 13800, 20000), Shape::kPadObs);
    behind_n->setObstruction(behind_n->getRect());
    obs_n[m(2)].insert(behind_n);
    pn.cutShapes(obs_n);
    EXPECT_EQ(pn.getShapeCount(), 1);

    PadDirectConnectionStraps pe(
        &cg, pad_e_cut->findITerm("VDD"), {}, pin_counts);
    pe.makeShapes(other_shapes);
    ASSERT_EQ(pe.getShapeCount(), 1);
    Shape::ObstructionTreeMap obs_e;
    auto behind_e = std::make_shared<Shape>(
        m(1), odb::Rect(19100, 13000, 20000, 13800), Shape::kPadObs);
    behind_e->setObstruction(behind_e->getRect());
    obs_e[m(1)].insert(behind_e);
    pe.cutShapes(obs_e);
    EXPECT_EQ(pe.getShapeCount(), 1);
  }
  m(1)->setMaxWidth(100000);
  m(2)->setMaxWidth(100000);
}

// Covers PadDirectConnectionStraps kOverPads: cutShapes fragment pruning,
// findConnectableShape fallback to a second shape on the same net,
// keepShapesReachingTarget empty pruning, and strapViaIsObstructed +
// refineShapes / refineShape.
TEST_F(TestStrapsSuite, PadDirectConnectionOverPadsCutFallbackAndRefine)
{
  CoreGrid cg(domain_.get(), "pad_over_cg", false, {});
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(4)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(3), m(4)));
  auto pin_counts = std::make_shared<odb::PtrMap<odb::dbNet, int>>();

  auto* pad_over = makePadInst("PAD_OVER_REFINE",
                               "u_pad_over",
                               0,
                               15500,
                               1000,
                               2000,
                               {
                                   {
                                       "VDD",
                                       odb::dbSigType::POWER,
                                       m(1),
                                       odb::Rect(200, 0, 800, 2000),
                                       vdd_,
                                   },
                               });
  auto p_over = std::make_unique<PadDirectConnectionStraps>(
      &cg,
      pad_over->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      pin_counts);
  ASSERT_TRUE(p_over->canConnect());
  ASSERT_EQ(p_over->getLayer(), m(2));  // kOverPads routes on layer above M1
  PadDirectConnectionStraps* p_over_raw = p_over.get();
  cg.addStrap(std::move(p_over));

  // Target M4 ring at x=[3000..3400] (routing level 4 vs strap layer M2 ->
  // intermediate layer M3 checked by strapViaIsObstructed!).
  // Also place a closer M4 stripe at x=[2000..2200] so after cutting at
  // x=[2500..2700], the surviving segment [200..2400] no longer reaches
  // target_ (3000..3400) and falls back via findConnectableShape to
  // [2000..2200]!
  Shape::ShapeTreeMap over_shapes;
  auto m4_target = std::make_shared<Shape>(m(4),
                                           vdd_,
                                           odb::Rect(3000, 15000, 3400, 18000),
                                           odb::dbWireShapeType::RING);
  auto m4_alt = std::make_shared<Shape>(m(4),
                                        vdd_,
                                        odb::Rect(2000, 15000, 2200, 18000),
                                        odb::dbWireShapeType::STRIPE);
  over_shapes[m(4)].insert(m4_target);

  // Obstruct M3 right at the centered via on M4 (y=[16200..16800],
  // x=[3000..3400]) so strapViaIsObstructed returns true and refineShapes
  // shifts the strap!
  Shape::ObstructionTreeMap over_obs;
  auto m3_via_obs = std::make_shared<Shape>(
      m(3), odb::Rect(2900, 16200, 3500, 16800), Shape::kFixed);
  m3_via_obs->setObstruction(m3_via_obs->getRect());
  over_obs[m(3)].insert(m3_via_obs);

  ASSERT_TRUE(p_over_raw->make(over_shapes, over_obs));
  EXPECT_TRUE(p_over_raw->refineShapes(over_shapes, over_obs));
  ASSERT_GT(p_over_raw->getShapeCount(), 0);
  // Refined strap must not intersect the M3 via obstruction at [3000..3400].
  for (const auto& sp : p_over_raw->getShapes().at(m(2))) {
    const odb::Rect via_box = sp->getRect().intersect(m4_target->getRect());
    EXPECT_FALSE(via_box.intersects(m3_via_obs->getRect()));
  }

  // Now build on a fresh grid with an M2 obstruction cutting at x=[2400..2600]
  // and a horizontal M3 shape m3_alt at [1800..2300, 16300..16700]:
  // - getClosestShape skips m3_alt (horizontal dy < dx) and targets m4_target.
  // - cutShapes drops the detached right piece [2700..3400] (outside
  //   inst_shape [0..1000]).
  // - keepShapesReachingTarget calls findConnectableShape which falls back to
  //   m3_alt (lines 1910-1922)!
  {
    CoreGrid cg_alt(domain_.get(), "pad_over_alt_cg", false, {});
    cg_alt.addConnect(std::make_unique<Connect>(&cg_alt, m(1), m(2)));
    cg_alt.addConnect(std::make_unique<Connect>(&cg_alt, m(2), m(4)));
    auto p_alt = std::make_unique<PadDirectConnectionStraps>(
        &cg_alt,
        pad_over->findITerm("VDD"),
        std::vector<odb::dbTechLayer*>{},
        pin_counts);
    PadDirectConnectionStraps* p_alt_raw = p_alt.get();
    cg_alt.addStrap(std::move(p_alt));

    Shape::ShapeTreeMap alt_shapes;
    alt_shapes[m(4)].insert(m4_target);
    auto m3_alt = std::make_shared<Shape>(m(3),
                                          vdd_,
                                          odb::Rect(1800, 16300, 2300, 16700),
                                          odb::dbWireShapeType::STRIPE);
    alt_shapes[m(3)].insert(m3_alt);

    Shape::ObstructionTreeMap alt_obs;
    auto m2_cut_obs = std::make_shared<Shape>(
        m(2), odb::Rect(2400, 15000, 2600, 18000), Shape::kFixed);
    m2_cut_obs->setObstruction(m2_cut_obs->getRect());
    alt_obs[m(2)].insert(m2_cut_obs);

    EXPECT_TRUE(p_alt_raw->make(alt_shapes, alt_obs));
    EXPECT_GT(p_alt_raw->getShapeCount(), 0);
  }

  // SOUTH-edge kOverPads (vertical M2 strap along M2's preferred vertical
  // direction):
  // - Cutting across Y at [2100..2300] splits the vertical M2 strap into a
  //   bottom segment touching inst_shape [0..1000] and a detached top segment
  //   [2300..3400] that triggers cutShapes's `!inst_shape.intersects(...)`
  //   removal (straps.cpp:2218-2219)!
  // - When a vertical M3 alt shape intersects the surviving bottom segment
  //   [200..2000], findConnectableShape falls back to it!
  // - When M3 via obstruction blocks EVERY offset across the pin, refineShape
  //   exhausts all candidates and returns false (straps.cpp:2439-2459)!
  auto* pad_over_s = makePadInst("PAD_OVER_S_CUT",
                                 "u_pad_over_s_cut",
                                 6000,
                                 0,
                                 2000,
                                 1000,
                                 {
                                     {
                                         "VDD",
                                         odb::dbSigType::POWER,
                                         m(1),
                                         odb::Rect(0, 200, 2000, 800),
                                         vdd_,
                                     },
                                 });
  {
    CoreGrid cg_s(domain_.get(), "pad_over_s_cg", false, {});
    cg_s.addConnect(std::make_unique<Connect>(&cg_s, m(1), m(2)));
    cg_s.addConnect(std::make_unique<Connect>(&cg_s, m(2), m(4)));
    cg_s.addConnect(std::make_unique<Connect>(&cg_s, m(2), m(5)));
    auto p_s = std::make_unique<PadDirectConnectionStraps>(
        &cg_s,
        pad_over_s->findITerm("VDD"),
        std::vector<odb::dbTechLayer*>{},
        pin_counts);
    PadDirectConnectionStraps* p_s_raw = p_s.get();
    cg_s.addStrap(std::move(p_s));

    Shape::ShapeTreeMap s_shapes;
    auto m5_ring = std::make_shared<Shape>(m(5),
                                           vdd_,
                                           odb::Rect(5000, 3000, 9000, 3400),
                                           odb::dbWireShapeType::RING);
    s_shapes[m(5)].insert(m5_ring);
    auto m3_alt_s = std::make_shared<Shape>(m(3),
                                            vdd_,
                                            odb::Rect(6800, 1400, 7200, 1900),
                                            odb::dbWireShapeType::STRIPE);
    s_shapes[m(3)].insert(m3_alt_s);

    Shape::ObstructionTreeMap s_obs;
    auto m2_cut_y = std::make_shared<Shape>(
        m(2), odb::Rect(5500, 2100, 8500, 2300), Shape::kFixed);
    m2_cut_y->setObstruction(m2_cut_y->getRect());
    s_obs[m(2)].insert(m2_cut_y);

    EXPECT_TRUE(p_s_raw->make(s_shapes, s_obs));
    EXPECT_EQ(p_s_raw->getShapeCount(), 1);
    const odb::Rect kept = (*p_s_raw->getShapes().at(m(2)).begin())->getRect();
    EXPECT_LE(kept.yMax(), 2100);
  }
  {
    CoreGrid cg_fail_ref(domain_.get(), "pad_over_fail_ref_cg", false, {});
    cg_fail_ref.addConnect(std::make_unique<Connect>(&cg_fail_ref, m(1), m(2)));
    cg_fail_ref.addConnect(std::make_unique<Connect>(&cg_fail_ref, m(2), m(5)));
    auto p_f = std::make_unique<PadDirectConnectionStraps>(
        &cg_fail_ref,
        pad_over_s->findITerm("VDD"),
        std::vector<odb::dbTechLayer*>{},
        pin_counts);
    PadDirectConnectionStraps* p_f_raw = p_f.get();
    cg_fail_ref.addStrap(std::move(p_f));

    Shape::ShapeTreeMap f_shapes;
    auto m5_ring = std::make_shared<Shape>(m(5),
                                           vdd_,
                                           odb::Rect(5000, 3000, 9000, 3400),
                                           odb::dbWireShapeType::RING);
    f_shapes[m(5)].insert(m5_ring);
    Shape::ObstructionTreeMap f_obs;
    auto m3_full = std::make_shared<Shape>(
        m(3), odb::Rect(5000, 2900, 9000, 3500), Shape::kFixed);
    m3_full->setObstruction(m3_full->getRect());
    f_obs[m(3)].insert(m3_full);

    ASSERT_TRUE(p_f_raw->make(f_shapes, f_obs));
    // Now add an M2 obstruction blocking the strap across the pad span so
    // every candidate offset created inside refineShape gets wiped out by
    // cutShapes -> getShapeCount() == 0 -> refineShape exhausts candidates and
    // returns false!
    auto m2_full = std::make_shared<Shape>(
        m(2), odb::Rect(5000, 0, 9000, 3500), Shape::kFixed);
    m2_full->setObstruction(m2_full->getRect());
    f_obs[m(2)].insert(m2_full);
    EXPECT_TRUE(p_f_raw->refineShapes(f_shapes, f_obs));
    // Every candidate offset was removed by cutShapes -> refineShape returned
    // false for both widths, leaving 0 shapes!
    EXPECT_EQ(p_f_raw->getShapeCount(), 0);
  }

  // Finally, without m3_alt, cutting before m4_target leaves NO fragment
  // reaching any shape in other_shapes -> keepShapesReachingTarget prunes all
  // fragments and returns false!
  {
    CoreGrid cg_miss(domain_.get(), "pad_over_miss_cg", false, {});
    cg_miss.addConnect(std::make_unique<Connect>(&cg_miss, m(1), m(2)));
    cg_miss.addConnect(std::make_unique<Connect>(&cg_miss, m(2), m(4)));
    auto p_miss = std::make_unique<PadDirectConnectionStraps>(
        &cg_miss,
        pad_over->findITerm("VDD"),
        std::vector<odb::dbTechLayer*>{},
        pin_counts);
    PadDirectConnectionStraps* p_miss_raw = p_miss.get();
    cg_miss.addStrap(std::move(p_miss));

    Shape::ShapeTreeMap miss_shapes;
    miss_shapes[m(4)].insert(m4_target);
    Shape::ObstructionTreeMap miss_obs;
    auto m2_cut_obs = std::make_shared<Shape>(
        m(2), odb::Rect(2400, 15000, 2600, 18000), Shape::kFixed);
    m2_cut_obs->setObstruction(m2_cut_obs->getRect());
    miss_obs[m(2)].insert(m2_cut_obs);

    EXPECT_FALSE(p_miss_raw->make(miss_shapes, miss_obs));
    EXPECT_EQ(p_miss_raw->getShapeCount(), 0);
  }
}

// Covers MacroEdgeConnectionStraps: via-drawn dbMPin geometry (dbTechVia in
// getPinRects), square pins on VERTICAL / HORIZONTAL / NONE layers
// (growsVertically), findLateralTarget filtering wrong-orientation,
// partial-overlap, and behind-pin candidates across all 4 directions, and
// MacroEdgeConnectionStraps::getNets().
TEST_F(TestStrapsSuite, MacroEdgeConnectionStrapsViaPinsSquarePinsAndFilters)
{
  // Add an undirected layer M_NONE to verify growsVertically returns nullopt.
  odb::dbTechLayer* m_none = tst::addRoutingLayer(
      tech(), "M_NONE", {.direction = odb::dbTechLayerDir::NONE, .width = 100});
  m_none->setSpacing(100);

  odb::dbMaster* mac = odb::dbMaster::create(lib(), "EDGE_VIA_MAC");
  mac->setType(odb::dbMasterType::BLOCK);
  mac->setWidth(2000);
  mac->setHeight(2000);

  auto* vdd_mt = odb::dbMTerm::create(
      mac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  auto* vdd_mp = odb::dbMPin::create(vdd_mt);
  // 1) Pin drawn as a dbTechVia (TV1 has M1/V1/M2 boxes of 70x70 around origin)
  //    placed flush with the west edge (x=35 -> box [0..70, 965..1035]).
  odb::dbBox::create(vdd_mp, vias_[0], 35, 1000);
  // 2) Square pin on vertical M2 flush with north edge [900..1100, 1800..2000].
  odb::dbBox::create(vdd_mp, m(2), 900, 1800, 1100, 2000);
  // 3) Square pin on horizontal M3 flush with east edge [1800..2000,
  // 900..1100].
  odb::dbBox::create(vdd_mp, m(3), 1800, 900, 2000, 1100);
  // 4) Square pin on NONE-direction layer flush with south edge -> skipped!
  odb::dbBox::create(vdd_mp, m_none, 900, 0, 1100, 200);
  mac->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), mac, "u_edge_via_mac");
  inst->setLocation(6000, 6000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  inst->findITerm("VDD")->connect(vdd_);

  InstanceGrid ig(domain_.get(), "ig_edge_via", false, inst, {});
  ig.addConnect(std::make_unique<Connect>(&ig, m(1), m(2)));
  ig.addConnect(std::make_unique<Connect>(&ig, m(2), m(3)));
  ig.addConnect(std::make_unique<Connect>(&ig, m(3), m(4)));

  // Build other_shapes with distractors (wrong orientation, partial overlap,
  // behind-pin) AND valid targets on West (M2 for via-pin M1), North (M3 for
  // square M2 pin), and East (M4 for square M3 pin).
  Shape::ShapeTreeMap other_shapes;
  // West of M1 via-pin [6000..6070, 6965..7035] -> M2 targets:
  // wrong orientation (horizontal), partial overlap, behind-pin (east of pin),
  // and valid vertical M2 strap at x=[5000..5200].
  other_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(5300, 6950, 5900, 7050),
                              odb::dbWireShapeType::STRIPE));
  other_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(5400, 7000, 5600, 7500),
                              odb::dbWireShapeType::STRIPE));
  other_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(6200, 6500, 6400, 7500),
                              odb::dbWireShapeType::STRIPE));
  other_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(5000, 6500, 5200, 7500),
                              odb::dbWireShapeType::STRIPE));

  // North of square M2 pin [6900..7100, 7800..8000] -> M3 targets:
  // wrong orientation (vertical), partial overlap, behind-pin (south), valid.
  other_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(6950, 8200, 7050, 8800),
                              odb::dbWireShapeType::STRIPE));
  other_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(7000, 8400, 7600, 8600),
                              odb::dbWireShapeType::STRIPE));
  other_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(6500, 7400, 7500, 7600),
                              odb::dbWireShapeType::STRIPE));
  other_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(6500, 9000, 7500, 9200),
                              odb::dbWireShapeType::STRIPE));

  // East of square M3 pin [7800..8000, 6900..7100] -> M4 target:
  other_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(9000, 6500, 9200, 7500),
                              odb::dbWireShapeType::STRIPE));

  Shape::ObstructionTreeMap obs;
  MacroEdgeConnectionStraps::connectUnreachedPins(&ig, other_shapes, obs);

  // Expect straps grown on M1 (from via-drawn pin -> West), M2 (square pin ->
  // North), and M3 (square pin -> East), and NONE on m_none; also check
  // getNets() on the created MacroEdgeConnectionStraps!
  odb::PtrSet<odb::dbTechLayer> grown_layers;
  for (const auto& strap : ig.getStraps()) {
    if (strap->type() == GridComponent::kMacroEdgeConnect) {
      EXPECT_EQ(strap->getNets(), std::vector<odb::dbNet*>{vdd_});
      for (const auto& [layer, tree] : strap->getShapes()) {
        if (!tree.empty()) {
          grown_layers.insert(layer);
        }
      }
    }
  }
  EXPECT_TRUE(grown_layers.contains(m(1)));
  EXPECT_TRUE(grown_layers.contains(m(2)));
  EXPECT_TRUE(grown_layers.contains(m(3)));
  EXPECT_FALSE(grown_layers.contains(m_none));
}

// Covers RepairChannelStraps multi-target lowest pick, getHighestStrapLayer,
// isEmpty(), getNextWidth wrong-direction & preferred-direction width tables,
// and horizontal determineOffset fit-failure / bisection exhaustion.
TEST_F(TestStrapsSuite, RepairChannelTargetWidthTableAndBisectExhaustion)
{
  odb::dbSite* site = getOrCreateSite("rc_gap_site", 100, 1000);
  for (int i = 0; i < 10; ++i) {
    addRow(("rcg_" + std::to_string(i)).c_str(),
           site,
           2000,
           2000 + i * 1000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }
  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);
  addTrackGrid(m(3), true, 0, 200, 100);
  addTrackGrid(m(4), false, 0, 200, 100);

  // 1) findRepairChannels drives getTargetStrap (picks lowest target M2 over
  //    M4) and getHighestStrapLayer (picks M4).
  CoreGrid cg(domain_.get(), "rc_gap_cg", false, {});
  cg.addStrap(std::make_unique<FollowPins>(&cg, m(1), 100));
  auto s_m4 = std::make_unique<Straps>(&cg, m(4), 400, 12000, 200);
  s_m4->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(s_m4));
  auto s_m2 = std::make_unique<Straps>(&cg, m(2), 400, 12000, 200);
  s_m2->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(s_m2));
  auto s_m3 = std::make_unique<Straps>(&cg, m(3), 400, 12000, 200);
  s_m3->setOffset(500, StrapOffsetType::kFirst);
  cg.addStrap(std::move(s_m3));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(4)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(2), m(3)));
  cg.addConnect(std::make_unique<Connect>(&cg, m(3), m(4)));
  {
    Shape::ShapeTreeMap gs_multi;
    Shape::ObstructionTreeMap obs_multi;
    for (const auto& s : cg.getStraps()) {
      s->makeShapes(gs_multi);
      s->getShapes(gs_multi);
    }
    const auto chs = RepairChannelStraps::findRepairChannels(&cg, obs_multi);
    bool saw_m1_to_m2 = false;
    for (const auto& ch : chs) {
      if (ch.connect_to == m(1)) {
        EXPECT_EQ(ch.target->getLayer(), m(2));
        saw_m1_to_m2 = true;
      }
    }
    EXPECT_TRUE(saw_m1_to_m2);
  }

  // 2) getNextWidth() with BOTH wrong-direction and preferred-direction width
  //    tables on M3 (horizontal), plus isEmpty() before makeShapes().
  auto* wd_rule = odb::dbTechLayerWidthTableRule::create(m(3));
  wd_rule->setWrongDirection(true);
  wd_rule->addWidth(150);
  wd_rule->addWidth(300);
  auto* pd_rule = odb::dbTechLayerWidthTableRule::create(m(3));
  pd_rule->setWrongDirection(false);
  pd_rule->addWidth(120);
  pd_rule->addWidth(250);
  pd_rule->addWidth(500);

  // Horizontal target on M3 (preferred direction): width=600 -> half=300 ->
  // pd_rule snaps down to 250 (skipping wd_rule).
  Straps h_target(&cg, m(3), 600, 4000, 200);
  Shape::ObstructionTreeMap empty_obs;
  RepairChannelStraps rc_h(&cg,
                           &h_target,
                           m(2),
                           empty_obs,
                           {vdd_, vss_},
                           odb::Rect(2000, 3000, 8000, 5000),
                           odb::Rect(2000, 3000, 8000, 5000),
                           odb::Rect(2000, 3000, 8000, 5000));
  EXPECT_TRUE(rc_h.isEmpty());
  // Calling continueRepairs steps width from 600 -> 250 via pd_rule.
  rc_h.continueRepairs(empty_obs);
  EXPECT_EQ(rc_h.getWidth(), 250);

  // Horizontal determineOffset returning false when available_area height is
  // smaller than strap group height, and when bisection exhausts against a
  // full-channel obstruction.
  RepairChannelStraps rc_too_tight(&cg,
                                   &h_target,
                                   m(2),
                                   empty_obs,
                                   {vdd_, vss_},
                                   odb::Rect(2000, 3000, 8000, 3200),
                                   odb::Rect(2000, 3000, 8000, 3200),
                                   odb::Rect(2000, 3000, 8000, 3200));
  EXPECT_FALSE(rc_too_tight.isRepairValid());

  Shape::ObstructionTreeMap full_obs;
  auto block_all = std::make_shared<Shape>(
      m(3), odb::Rect(2000, 2900, 8000, 5100), Shape::kFixed);
  block_all->setObstruction(block_all->getRect());
  full_obs[m(3)].insert(block_all);
  RepairChannelStraps rc_blocked(&cg,
                                 &h_target,
                                 m(2),
                                 full_obs,
                                 {vdd_, vss_},
                                 odb::Rect(2000, 3000, 8000, 5000),
                                 odb::Rect(2000, 3000, 8000, 5000),
                                 odb::Rect(2000, 3000, 8000, 5000));
  EXPECT_FALSE(rc_blocked.isRepairValid());

  // Clean up width table rules.
  odb::dbTechLayerWidthTableRule::destroy(wd_rule);
  odb::dbTechLayerWidthTableRule::destroy(pd_rule);
}

// Covers horizontal M2->M3 repair channels with zero-pitch bloat fallback,
// continueRepairs() width halving, and allow=false PDN-0178 / PDN-0179 +
// "Repair channels" marker creation.
TEST_F(TestStrapsSuite, RepairChannelHorizontalTrimContinueRepairsAndError)
{
  odb::dbSite* site = getOrCreateSite("rc_gap_site", 100, 1000);
  for (int i = 0; i < 10; ++i) {
    addRow(("rcg_h_" + std::to_string(i)).c_str(),
           site,
           2000,
           2000 + i * 1000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }
  addTrackGrid(m(1), true, 0, 200, 100);
  addTrackGrid(m(2), false, 0, 200, 100);
  addTrackGrid(m(3), true, 0, 200, 100);

  CoreGrid hcg(domain_.get(), "rc_horiz_cg", false, {});
  hcg.addStrap(std::make_unique<FollowPins>(&hcg, m(1), 100));
  // Zero-pitch M2 pair at offset=3000 (pitch=0, number_of_straps=1).
  auto m2_zero = std::make_unique<Straps>(&hcg, m(2), 200, /*pitch=*/0, 200, 1);
  m2_zero->setOffset(3000, StrapOffsetType::kFirst);
  hcg.addStrap(std::move(m2_zero));
  // Wide M3 straps (width=1000, pitch=8000, spacing=400, offset=0):
  //   Group 0 occupies y=[2000..4400], Group 1 occupies y=[10000..12400],
  //   leaving a clean M3 gap in y=[4400..10000].
  auto m3_wide = std::make_unique<Straps>(&hcg, m(3), 1000, 8000, 400);
  m3_wide->setOffset(0, StrapOffsetType::kFirst);
  hcg.addStrap(std::move(m3_wide));
  hcg.addConnect(std::make_unique<Connect>(&hcg, m(1), m(2)));
  hcg.addConnect(std::make_unique<Connect>(&hcg, m(2), m(3)));

  Shape::ShapeTreeMap gs_h;
  Shape::ObstructionTreeMap obs_h;
  // Cut both zero-pitch M2 straps (at x=[5000..5600]) strictly BETWEEN M1
  // followpins (y=[4500..4700] between y=4000/5000, and y=[9300..9500] between
  // y=9000/10000) so EVERY M1 followpin stays connected to M2, while the M2
  // pair in y=[4700..9300] has ZERO vias to M3 above!
  auto m2_cut1 = std::make_shared<Shape>(
      m(2), odb::Rect(4800, 4500, 6000, 4700), Shape::kFixed);
  m2_cut1->setObstruction(m2_cut1->getRect());
  auto m2_cut2 = std::make_shared<Shape>(
      m(2), odb::Rect(4800, 9300, 6000, 9500), Shape::kFixed);
  m2_cut2->setObstruction(m2_cut2->getRect());
  obs_h[m(2)].insert(m2_cut1);
  obs_h[m(2)].insert(m2_cut2);

  for (const auto& s : hcg.getStraps()) {
    s->makeShapes(gs_h);
    s->cutShapes(obs_h);
    s->getShapes(gs_h);
    s->getObstructions(obs_h);
  }
  hcg.makeVias(gs_h, obs_h, obs_h);

  // Confirm findRepairChannels discovers the M2->M3 horizontal channel with
  // trimmed available_area.
  const auto h_channels = RepairChannelStraps::findRepairChannels(&hcg, obs_h);
  bool saw_m2_to_m3 = false;
  for (const auto& ch : h_channels) {
    if (ch.connect_to == m(2) && ch.target->getLayer() == m(3)) {
      saw_m2_to_m3 = true;
    }
  }
  EXPECT_TRUE(saw_m2_to_m3);

  // Completely block M2 and M3 across the core so repairGridChannels with
  // allow=false cannot repair the remaining channel -> emits PDN-0178, creates
  // "Repair channels" marker, and throws PDN-0179!
  Shape::ObstructionTreeMap blocked_obs = obs_h;
  auto wall_m2 = std::make_shared<Shape>(
      m(2), odb::Rect(2000, 2000, 18000, 18000), Shape::kFixed);
  wall_m2->setObstruction(wall_m2->getRect());
  auto wall_m3 = std::make_shared<Shape>(
      m(3), odb::Rect(2000, 2000, 18000, 18000), Shape::kFixed);
  wall_m3->setObstruction(wall_m3->getRect());
  blocked_obs[m(2)].insert(wall_m2);
  blocked_obs[m(3)].insert(wall_m3);

  EXPECT_LOGGER_ERROR(RepairChannelStraps::repairGridChannels(
                          &hcg, gs_h, blocked_obs, /*allow=*/false, nullptr),
                      "PDN-0179");
  auto* pdn_cat = block()->findMarkerCategory("PDN");
  ASSERT_NE(pdn_cat, nullptr);
  auto* rc_cat = pdn_cat->findMarkerCategory("Repair channels");
  ASSERT_NE(rc_cat, nullptr);
  EXPECT_GT(rc_cat->getMarkerCount(), 0);

  // Now narrow the M3 gap to y=[6600..7400] (height 800 < 2*1000+400) so
  // initial width=1000 fails and repairGridChannels invokes continueRepairs()
  // to halve width and build the horizontal M3 repair straps!
  auto m3_narrow_bot = std::make_shared<Shape>(
      m(3), odb::Rect(2000, 4400, 18000, 6600), Shape::kFixed);
  m3_narrow_bot->setObstruction(m3_narrow_bot->getRect());
  auto m3_narrow_top = std::make_shared<Shape>(
      m(3), odb::Rect(2000, 7400, 18000, 10000), Shape::kFixed);
  m3_narrow_top->setObstruction(m3_narrow_top->getRect());
  obs_h[m(3)].insert(m3_narrow_bot);
  obs_h[m(3)].insert(m3_narrow_top);
  RepairChannelStraps::repairGridChannels(
      &hcg, gs_h, obs_h, /*allow=*/true, nullptr);
  int m3_repairs = 0;
  for (const auto& s : hcg.getStraps()) {
    if (s->type() == GridComponent::kRepairChannel && s->getLayer() == m(3)) {
      m3_repairs += s->getShapeCount();
    }
  }
  EXPECT_GT(m3_repairs, 0);
}

// Covers horizontal available_area Y-trimming (4032-4042), is_piece_of
// whole-run vs sub-piece ordering (4078-4083), and setSnapToGrid(false)
// off-track fallback in repairGridChannels (4294-4301).
TEST_F(TestStrapsSuite, RepairChannelStrapsYTrimPieceOrderAndSnapFallback)
{
  odb::dbSite* site = getOrCreateSite("rc_snap_site", 100, 1000);
  for (int i = 0; i < 10; ++i) {
    addRow(("rcs_" + std::to_string(i)).c_str(),
           site,
           2000,
           2000 + i * 1000,
           160,
           (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX);
  }
  addTrackGrid(m(1), true, 0, 200, 100);
  // Coarse M2 tracks every 2000 DBU (at x = 2000, 4000, 6000, ...) so a
  // narrow channel at x=[4400..5600] has NO M2 track inside it, forcing
  // repairGridChannels to fall back to setSnapToGrid(false)!
  addTrackGrid(m(2), false, 2000, 10, 2000);
  addTrackGrid(m(3), true, 0, 200, 100);

  // 1) Off-track M1 -> M2 channel forcing setSnapToGrid(false) in
  //    repairGridChannels: M2 straps at x=2000 and x=8000, with M1 followpins
  //    cut to an isolated island in x=[4400..5600] (between tracks 4000 &
  //    6000).
  {
    CoreGrid cg_snap(domain_.get(), "rc_snap_cg", false, {});
    cg_snap.addStrap(std::make_unique<FollowPins>(&cg_snap, m(1), 100));
    auto m2 = std::make_unique<Straps>(&cg_snap, m(2), 200, 12000, 200);
    m2->setOffset(0, StrapOffsetType::kFirst);
    m2->setSnapToGrid(true);
    cg_snap.addStrap(std::move(m2));
    auto m3 = std::make_unique<Straps>(&cg_snap, m(3), 200, 4000, 200);
    m3->setOffset(500, StrapOffsetType::kFirst);
    cg_snap.addStrap(std::move(m3));
    cg_snap.addConnect(std::make_unique<Connect>(&cg_snap, m(1), m(2)));
    cg_snap.addConnect(std::make_unique<Connect>(&cg_snap, m(2), m(3)));

    Shape::ShapeTreeMap gs;
    Shape::ObstructionTreeMap obs;
    // Cut M1 at x=[4200..4400] and x=[5600..5800] -> leaves an isolated M1
    // island in x=[4500..5500] with NO M2 tracks (tracks at 4000 & 6000)!
    auto cut_l = std::make_shared<Shape>(
        m(1), odb::Rect(4200, 2000, 4400, 12000), Shape::kFixed);
    cut_l->setObstruction(cut_l->getRect());
    auto cut_r = std::make_shared<Shape>(
        m(1), odb::Rect(5600, 2000, 5800, 12000), Shape::kFixed);
    cut_r->setObstruction(cut_r->getRect());
    obs[m(1)].insert(cut_l);
    obs[m(1)].insert(cut_r);

    for (const auto& s : cg_snap.getStraps()) {
      s->makeShapes(gs);
      s->cutShapes(obs);
      s->getShapes(gs);
      s->getObstructions(obs);
    }
    cg_snap.makeVias(gs, obs, obs);

    RepairChannelStraps::repairGridChannels(
        &cg_snap, gs, obs, /*allow=*/true, nullptr);
    int off_grid_repairs = 0;
    for (const auto& s : cg_snap.getStraps()) {
      if (s->type() == GridComponent::kRepairChannel && s->getLayer() == m(2)) {
        off_grid_repairs += s->getShapeCount();
      }
    }
    EXPECT_GT(off_grid_repairs, 0);
  }

  // 2) Horizontal M2->M3 channel with:
  //    - stepped M2 strap lengths (x=5000..5600 in y=[4800..9200], x=7000..7600
  //      in y=[5800..8200]) producing overlapping whole & sub-piece channels
  //      (exercises is_piece_of)!
  //    - existing M3 straps in x=[11000..17000] overlapping the bottom (y=4900)
  //      and top (y=9100) edges of the extended horizontal channel so
  //      findRepairChannels trims available_area on BOTH yMin and yMax!
  {
    CoreGrid cg_h(domain_.get(), "rc_ytrim_cg", false, {});
    cg_h.addStrap(std::make_unique<FollowPins>(&cg_h, m(1), 100));
    auto m2 = std::make_unique<Straps>(&cg_h, m(2), 200, 2000, 200);
    m2->setOffset(3000, StrapOffsetType::kFirst);
    cg_h.addStrap(std::move(m2));
    auto m3 = std::make_unique<Straps>(&cg_h, m(3), 400, 4200, 200);
    m3->setOffset(2700, StrapOffsetType::kFirst);
    cg_h.addStrap(std::move(m3));
    cg_h.addConnect(std::make_unique<Connect>(&cg_h, m(1), m(2)));
    cg_h.addConnect(std::make_unique<Connect>(&cg_h, m(2), m(3)));

    Shape::ShapeTreeMap gs;
    Shape::ObstructionTreeMap obs;
    // Cut M3 on the left [2000..8500] at y=[4500..9500] so M3 exists at
    // x=[8600..18000] around y=4700..5100 and y=8900..9300 — right where the
    // channel extends to reach the fed M2 strap at x=9000!
    auto m3_left_blk = std::make_shared<Shape>(
        m(3), odb::Rect(2000, 4500, 8500, 9500), Shape::kFixed);
    m3_left_blk->setObstruction(m3_left_blk->getRect());
    obs[m(3)].insert(m3_left_blk);

    // Cut M2 into stepped lengths across the M3-free zone [4800..9200] (x=5000)
    // and [5800..8200] (x=7000) while keeping M1 followpins connected!
    auto cut_a1 = std::make_shared<Shape>(
        m(2), odb::Rect(4800, 4500, 6000, 4700), Shape::kFixed);
    cut_a1->setObstruction(cut_a1->getRect());
    auto cut_a2 = std::make_shared<Shape>(
        m(2), odb::Rect(4800, 9300, 6000, 9500), Shape::kFixed);
    cut_a2->setObstruction(cut_a2->getRect());
    auto cut_b1 = std::make_shared<Shape>(
        m(2), odb::Rect(6800, 5500, 8000, 5700), Shape::kFixed);
    cut_b1->setObstruction(cut_b1->getRect());
    auto cut_b2 = std::make_shared<Shape>(
        m(2), odb::Rect(6800, 8300, 8000, 8500), Shape::kFixed);
    cut_b2->setObstruction(cut_b2->getRect());
    obs[m(2)].insert(cut_a1);
    obs[m(2)].insert(cut_a2);
    obs[m(2)].insert(cut_b1);
    obs[m(2)].insert(cut_b2);

    for (const auto& s : cg_h.getStraps()) {
      s->makeShapes(gs);
      s->cutShapes(obs);
      s->getShapes(gs);
      s->getObstructions(obs);
    }
    cg_h.makeVias(gs, obs, obs);

    const auto chs = RepairChannelStraps::findRepairChannels(&cg_h, obs);
    bool saw_trimmed_m3 = false;
    for (const auto& ch : chs) {
      if (ch.connect_to == m(2) && ch.target->getLayer() == m(3)
          && ch.available_area.dy() < ch.area.dy()) {
        saw_trimmed_m3 = true;
      }
    }
    EXPECT_TRUE(saw_trimmed_m3);
  }
}

// ===========================================================================
// Mutation-audit property tests: FollowPin overhang & rail boundary math,
// PadDirectConnectionStraps multi-lane over-pad offsets, and
// RepairChannelStraps multi-level bisection & channel trim bounds.
// ===========================================================================

TEST_F(TestStrapsSuite, FollowPinOverhangAndPadDirectOverPadMultiLaneGeometry)
{
  // 1) FollowPins::getMaxBoundaryOverhang: verify exact overhang against core
  //    and row bounds when a cell's supply pin protrudes outside the row/core.
  //    Core [2000..18000, 2000..18000], row at y=[2000..3000], rail width=100
  //    (half-width=50). Place bottom VSS pin centered at y=-40 ([-90..10]) so
  //    rail y_lo = 1960 - 50 = 1910 -> overhang below core/row yMin(2000) = 90!
  odb::dbSite* ov_site = getOrCreateSite("ov_site", 200, 1000);
  addRow("r_ov0", ov_site, 2000, 2000, 80);
  makeStdCellMaster("CELL_OV", ov_site, 400, 1000, m(1), -90, 10, 950, 1050);

  CoreGrid cg(domain_.get(), "ov_cg", true, {});
  FollowPins fp(&cg, m(1), /*width=*/100);
  EXPECT_EQ(fp.getMaxBoundaryOverhang(), 90);

  // 2) PadDirectConnectionStraps over-pad multi-lane (index=0 and index=1) on
  //    both a South pad (vertical M2 straps -> M3 ring) and a West pad
  //    (horizontal M3 straps -> M4 ring) with an obstacle blocking lane 0's
  //    preferred position, forcing lane walking inside [lane_min, lane_max].
  CoreGrid pad_cg(domain_.get(), "pad_ml_cg", true, {});
  pad_cg.addConnect(std::make_unique<Connect>(&pad_cg, m(2), m(3)));
  pad_cg.addConnect(std::make_unique<Connect>(&pad_cg, m(3), m(4)));

  auto* pad_s = makePadInst("PAD_ML_S",
                            "u_pad_ml_s",
                            6000,
                            0,
                            4000,
                            1000,
                            {
                                {
                                    "VDD",
                                    odb::dbSigType::POWER,
                                    m(2),
                                    odb::Rect(0, 200, 4000, 500),
                                    vdd_,
                                },
                                {
                                    "VSS",
                                    odb::dbSigType::GROUND,
                                    m(2),
                                    odb::Rect(0, 500, 4000, 800),
                                    vss_,
                                },
                            });
  auto* pad_w = makePadInst("PAD_ML_W",
                            "u_pad_ml_w",
                            0,
                            6000,
                            1000,
                            4000,
                            {
                                {
                                    "VDD",
                                    odb::dbSigType::POWER,
                                    m(3),
                                    odb::Rect(200, 0, 500, 4000),
                                    vdd_,
                                },
                                {
                                    "VSS",
                                    odb::dbSigType::GROUND,
                                    m(3),
                                    odb::Rect(500, 0, 800, 4000),
                                    vss_,
                                },
                            });

  Shape::ShapeTreeMap ring_shapes;
  ring_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(2000, 1400, 18000, 1800),
                              odb::dbWireShapeType::RING));
  ring_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vss_,
                              odb::Rect(2000, 2000, 18000, 2400),
                              odb::dbWireShapeType::RING));
  ring_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(1400, 2000, 1800, 18000),
                              odb::dbWireShapeType::RING));
  ring_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vss_,
                              odb::Rect(2000, 2000, 2400, 18000),
                              odb::dbWireShapeType::RING));

  auto pin_counts = std::make_shared<odb::PtrMap<odb::dbNet, int>>();

  auto sp_s_vdd = std::make_unique<PadDirectConnectionStraps>(
      &pad_cg,
      pad_s->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      pin_counts);
  auto sp_s_vss = std::make_unique<PadDirectConnectionStraps>(
      &pad_cg,
      pad_s->findITerm("VSS"),
      std::vector<odb::dbTechLayer*>{},
      pin_counts);
  auto sp_w_vdd = std::make_unique<PadDirectConnectionStraps>(
      &pad_cg,
      pad_w->findITerm("VDD"),
      std::vector<odb::dbTechLayer*>{},
      pin_counts);
  auto sp_w_vss = std::make_unique<PadDirectConnectionStraps>(
      &pad_cg,
      pad_w->findITerm("VSS"),
      std::vector<odb::dbTechLayer*>{},
      pin_counts);
  ASSERT_TRUE(sp_s_vdd->canConnect());
  ASSERT_TRUE(sp_s_vss->canConnect());
  ASSERT_TRUE(sp_w_vdd->canConnect());
  ASSERT_TRUE(sp_w_vss->canConnect());

  PadDirectConnectionStraps* sp_s0 = sp_s_vdd.get();
  PadDirectConnectionStraps* sp_s1 = sp_s_vss.get();
  PadDirectConnectionStraps* sp_w0 = sp_w_vdd.get();
  PadDirectConnectionStraps* sp_w1 = sp_w_vss.get();
  pad_cg.addStrap(std::move(sp_s_vdd));
  pad_cg.addStrap(std::move(sp_s_vss));
  pad_cg.addStrap(std::move(sp_w_vdd));
  pad_cg.addStrap(std::move(sp_w_vss));

  // Block South pad's first preferred lane on sp_s0's routing layer so
  // buildOverPad walks to a non-preferred valid lane inside [6000..10000].
  Shape::ObstructionTreeMap obs;
  auto blk_s = std::make_shared<Shape>(
      sp_s0->getLayer(), odb::Rect(6000, 1000, 7400, 1500), Shape::kFixed);
  blk_s->setObstruction(blk_s->getRect());
  obs[sp_s0->getLayer()].insert(blk_s);

  ASSERT_TRUE(sp_s0->make(ring_shapes, obs));
  ASSERT_TRUE(sp_w0->make(ring_shapes, obs));

  // Verify both South over-pad straps (index 0 & 1) stay strictly inside pin X
  // [6000..10000], avoid blk_s, and are non-overlapping along X.
  ASSERT_EQ(sp_s0->getShapeCount(), 1);
  ASSERT_EQ(sp_s1->getShapeCount(), 1);
  const odb::Rect s0_r
      = (*sp_s0->getShapes().at(sp_s0->getLayer()).begin())->getRect();
  const odb::Rect s1_r
      = (*sp_s1->getShapes().at(sp_s1->getLayer()).begin())->getRect();
  for (const odb::Rect& r : {s0_r, s1_r}) {
    EXPECT_GE(r.xMin(), 6000);
    EXPECT_LE(r.xMax(), 10000);
    EXPECT_FALSE(r.overlaps(blk_s->getRect()));
  }
  EXPECT_FALSE(s0_r.overlaps(s1_r));

  // Verify both West over-pad straps (index 0 & 1) stay strictly inside pin Y
  // [6000..10000], reach the M4 ring at x>=1400, and are non-overlapping in Y.
  ASSERT_EQ(sp_w0->getShapeCount(), 1);
  ASSERT_EQ(sp_w1->getShapeCount(), 1);
  const odb::Rect w0_r
      = (*sp_w0->getShapes().at(sp_w0->getLayer()).begin())->getRect();
  const odb::Rect w1_r
      = (*sp_w1->getShapes().at(sp_w1->getLayer()).begin())->getRect();
  for (const odb::Rect& r : {w0_r, w1_r}) {
    EXPECT_GE(r.yMin(), 6000);
    EXPECT_LE(r.yMax(), 10000);
    EXPECT_GE(r.xMax(), 1400);
  }
  EXPECT_FALSE(w0_r.overlaps(w1_r));
}

TEST_F(TestStrapsSuite, RepairChannelBisectionBothDirectionsAndTrimExactBounds)
{
  // Vertical repair channel on M2 connecting M1 followpins across
  // area [4000..12000, 2000..18000] (center x=8000, width=200, spacing=200,
  // 2 nets -> group_width=600, centered at [7700..8300]).
  odb::dbSite* rc_site = getOrCreateSite("rc_bisect_site", 200, 1000);
  addRow("r_rc_bisect0", rc_site, 2000, 2000, 80);
  CoreGrid cg(domain_.get(), "rc_bisect_cg", true, {});
  auto* m1_fp = new FollowPins(&cg, m(1), /*width=*/100);
  cg.addStrap(std::unique_ptr<Straps>(m1_fp));
  auto* m2_target = new Straps(&cg, m(2), /*width=*/200, /*pitch=*/8000, 200);
  cg.addStrap(std::unique_ptr<Straps>(m2_target));
  cg.addConnect(std::make_unique<Connect>(&cg, m(1), m(2)));

  const odb::Rect area(4000, 2000, 12000, 18000);

  // Case A: Obstacles block center (x=8000) AND lower bisect (x=6000, 5000,
  // 7000 -> [4000..8600]), forcing determineOffset to recurse into the UPPER
  // half (extra_offset + new_bisect_dist -> around x=10000).
  {
    Shape::ObstructionTreeMap obs;
    auto blk_low_and_mid = std::make_shared<Shape>(
        m(2), odb::Rect(4000, 2000, 8600, 18000), Shape::kFixed);
    blk_low_and_mid->setObstruction(blk_low_and_mid->getRect());
    obs[m(2)].insert(blk_low_and_mid);

    RepairChannelStraps rc(
        &cg, m2_target, m(1), obs, {vdd_, vss_}, area, area, area);
    Shape::ShapeTreeMap shapes;
    ASSERT_TRUE(rc.make(shapes, obs));
    ASSERT_EQ(rc.getShapeCount(), 2);
    for (const auto& sh : rc.getShapes().at(m(2))) {
      EXPECT_GE(sh->getRect().xMin(), 8600);
      EXPECT_LE(sh->getRect().xMax(), 12000);
      EXPECT_EQ(sh->getRect().dx(), 200);
    }
  }

  // Case B: Obstacles block center and upper half ([7400..12000]), forcing
  // determineOffset to recurse into the LOWER half (extra_offset -
  // new_bisect_dist -> around x=6000).
  {
    Shape::ObstructionTreeMap obs;
    auto blk_mid_and_high = std::make_shared<Shape>(
        m(2), odb::Rect(7400, 2000, 12000, 18000), Shape::kFixed);
    blk_mid_and_high->setObstruction(blk_mid_and_high->getRect());
    obs[m(2)].insert(blk_mid_and_high);

    RepairChannelStraps rc(
        &cg, m2_target, m(1), obs, {vdd_, vss_}, area, area, area);
    Shape::ShapeTreeMap shapes;
    ASSERT_TRUE(rc.make(shapes, obs));
    ASSERT_EQ(rc.getShapeCount(), 2);
    for (const auto& sh : rc.getShapes().at(m(2))) {
      EXPECT_GE(sh->getRect().xMin(), 4000);
      EXPECT_LE(sh->getRect().xMax(), 7400);
      EXPECT_EQ(sh->getRect().dx(), 200);
    }
  }
}

// Covers MacroEdgeConnectionStraps::connectUnreachedPins via-stack avoidance:
// another net's stacked via whose intermediate layer matches the strap layer
// blocks the strap (both on direct overlap and within spacing bloat), clears
// its withdrawn obstruction, and allows opposite-end fallback; meanwhile a
// strap passing between stacks, crossing a same-net stack, or crossing an
// other-net non-intermediate via still connects.
TEST_F(TestStrapsSuite, MacroEdgeConnectionCrossesOtherViaStackAndFallback)
{
  odb::dbMaster* mac = odb::dbMaster::create(lib(), "MAC_VIA_STACK");
  mac->setType(odb::dbMasterType::BLOCK);
  mac->setWidth(4000);
  mac->setHeight(10000);

  auto* vdd_mt = odb::dbMTerm::create(
      mac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  // 1) East pin blocked by direct overlap with a VSS M1->M4 stacked via.
  auto* mp_direct = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_direct, m(3), 3000, 500, 4000, 800);
  // 2) East pin blocked only by M3 spacing bloat (obs, not raw rect) against a
  //    VSS M1->M4 stacked via placed 50 DBU above yMax (M3 spacing = 100).
  auto* mp_bloat = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_bloat, m(3), 3000, 2000, 4000, 2300);
  // 3) East pin crossing the VSS M4 strap cleanly between stacks -> connects.
  auto* mp_clear = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_clear, m(3), 3000, 3500, 4000, 3800);
  // 4) East pin crossing a same-net (VDD) M1->M4 stacked via -> connects.
  auto* mp_same_net = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_same_net, m(3), 3000, 5000, 4000, 5300);
  // 5) East pin crossing a VSS M1->M2 via (M3 not intermediate) -> connects.
  auto* mp_non_interm = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_non_interm, m(3), 3000, 6500, 4000, 6800);
  // 6) Full-width pin exposed on both East (closer, blocked by VSS M1->M4 via)
  //    and West (farther, clear) -> withdraws East and falls back to West.
  auto* mp_fallback = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_fallback, m(3), 0, 8200, 4000, 8500);
  mac->setFrozen();

  // Placed bbox: [6000..10000, 4000..14000].
  odb::dbInst* inst = odb::dbInst::create(block(), mac, "u_mac_via_stack");
  inst->setLocation(6000, 4000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  inst->findITerm("VDD")->connect(vdd_);

  InstanceGrid ig(domain_.get(), "ig_via_stack", false, inst, {});
  ig.addConnect(std::make_unique<Connect>(&ig, m(3), m(4)));

  // Dummy core grid providing Connect rules for stacked M1->M4 (intermediate
  // M2, M3) and non-stacked M1->M2 (no M3 intermediate) vias on global shapes.
  CoreGrid cg(domain_.get(), "cg_via_stack", false, {});
  Connect conn_m1_m4(&cg, m(1), m(4));
  Connect conn_m1_m2(&cg, m(1), m(2));

  Shape::ShapeTreeMap global_shapes;
  // East VSS M4 strap between macro East (10000) and East VDD M4 (12200).
  auto vss_m4 = std::make_shared<Shape>(m(4),
                                        vss_,
                                        odb::Rect(11200, 2000, 11600, 18000),
                                        odb::dbWireShapeType::STRIPE);
  auto vss_m1_dummy
      = std::make_shared<Shape>(m(1),
                                vss_,
                                odb::Rect(11000, 2000, 11800, 18000),
                                odb::dbWireShapeType::FOLLOWPIN);
  // Direct-overlap VSS M1->M4 via for mp_direct (y=[4500..4800]).
  vss_m4->addVia(std::make_shared<Via>(&conn_m1_m4,
                                       vss_,
                                       odb::Rect(11200, 4550, 11600, 4750),
                                       vss_m1_dummy,
                                       vss_m4));
  // Spacing-bloat-only VSS M1->M4 via for mp_bloat (y=[6000..6300],
  // obs=[5900..6400]): via y=[6350..6550] misses raw rect, hits obs.
  vss_m4->addVia(std::make_shared<Via>(&conn_m1_m4,
                                       vss_,
                                       odb::Rect(11200, 6350, 11600, 6550),
                                       vss_m1_dummy,
                                       vss_m4));
  // Direct-overlap VSS M1->M4 via blocking East candidate of mp_fallback
  // (y=[12200..12500]).
  vss_m4->addVia(std::make_shared<Via>(&conn_m1_m4,
                                       vss_,
                                       odb::Rect(11200, 12250, 11600, 12450),
                                       vss_m1_dummy,
                                       vss_m4));
  global_shapes[m(4)].insert(vss_m4);

  // East VDD M4 target (distance 2200 East of macro) and West VDD M4 target
  // (distance 3600 West of macro, farther so East is attempted first).
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(12200, 2000, 12600, 18000),
                              odb::dbWireShapeType::STRIPE));
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(2000, 2000, 2400, 18000),
                              odb::dbWireShapeType::STRIPE));

  // Same-net VDD M1->M4 stacked via directly across mp_same_net
  // (y=[9000..9300]) on a global M1 rail -> must NOT block VDD strap.
  auto vdd_m1 = std::make_shared<Shape>(m(1),
                                        vdd_,
                                        odb::Rect(10500, 9050, 11800, 9250),
                                        odb::dbWireShapeType::FOLLOWPIN);
  auto vdd_m4_dummy
      = std::make_shared<Shape>(m(4),
                                vdd_,
                                odb::Rect(11200, 8800, 11600, 9500),
                                odb::dbWireShapeType::STRIPE);
  vdd_m1->addVia(std::make_shared<Via>(&conn_m1_m4,
                                       vdd_,
                                       odb::Rect(11200, 9050, 11600, 9250),
                                       vdd_m1,
                                       vdd_m4_dummy));
  global_shapes[m(1)].insert(vdd_m1);

  // Other-net VSS M1->M2 via directly under mp_non_interm (y=[10500..10800]):
  // M3 is NOT an intermediate layer of M1->M2 -> must NOT block M3 strap.
  auto vss_m2 = std::make_shared<Shape>(m(2),
                                        vss_,
                                        odb::Rect(11200, 10400, 11600, 10900),
                                        odb::dbWireShapeType::STRIPE);
  vss_m2->addVia(std::make_shared<Via>(&conn_m1_m2,
                                       vss_,
                                       odb::Rect(11200, 10550, 11600, 10750),
                                       vss_m1_dummy,
                                       vss_m2));
  global_shapes[m(2)].insert(vss_m2);

  Shape::ObstructionTreeMap obs;
  MacroEdgeConnectionStraps::connectUnreachedPins(&ig, global_shapes, obs);

  // Collect Y-intervals and X-ranges of all grown M3 edge straps.
  std::map<int, odb::Rect> straps_by_ymin;
  for (const auto& strap : ig.getStraps()) {
    if (strap->type() == GridComponent::kMacroEdgeConnect) {
      auto* me = static_cast<MacroEdgeConnectionStraps*>(strap.get());
      ASSERT_TRUE(me->isConnected());
      ASSERT_TRUE(me->hasVias());
      ASSERT_TRUE(me->getShapes().contains(m(3)));
      for (const auto& sh : me->getShapes().at(m(3))) {
        straps_by_ymin[sh->getRect().yMin()] = sh->getRect();
      }
    }
  }

  // mp_direct (4500) and mp_bloat (6000) must be withdrawn.
  EXPECT_FALSE(straps_by_ymin.contains(4500));
  EXPECT_FALSE(straps_by_ymin.contains(6000));

  // mp_clear (7500), mp_same_net (9000), and mp_non_interm (10500) grow East
  // to the East VDD M4 strap [12200..12600].
  ASSERT_TRUE(straps_by_ymin.contains(7500));
  EXPECT_EQ(straps_by_ymin.at(7500).xMax(), 12600);
  ASSERT_TRUE(straps_by_ymin.contains(9000));
  EXPECT_EQ(straps_by_ymin.at(9000).xMax(), 12600);
  ASSERT_TRUE(straps_by_ymin.contains(10500));
  EXPECT_EQ(straps_by_ymin.at(10500).xMax(), 12600);

  // mp_fallback (12200) must have withdrawn its closer East candidate and
  // connected West to [2000..2400].
  ASSERT_TRUE(straps_by_ymin.contains(12200));
  EXPECT_EQ(straps_by_ymin.at(12200).xMin(), 2000);
  EXPECT_LE(straps_by_ymin.at(12200).xMax(), 10000);
  EXPECT_EQ(straps_by_ymin.size(), 4);

  // Withdrawn East candidates must have removed their obstructions from obs.
  for (const int ymin : {4500, 6000, 12200}) {
    const odb::Rect abandoned_corridor(10100, ymin, 12100, ymin + 300);
    for (const auto& sh : obs[m(3)]) {
      EXPECT_FALSE(sh->getObstruction().overlaps(abandoned_corridor))
          << "stale obstruction left in withdrawn corridor yMin=" << ymin;
    }
  }
}

// Covers per-dbMPin port reachability in MacroEdgeConnectionStraps:
// - Reaching one rectangle of a multi-rect dbMPin (by via, by cross-layer
//   same-net shape, or via a dbTechVia box in the same dbMPin) marks every
//   other rectangle of that dbMPin as reached.
// - A different-net shape on a sibling rectangle does NOT mark the port
//   reached.
// - Separate dbMPins (split ports) on the same dbMTerm are tracked
//   independently: reaching one port does NOT suppress edge-growing another.
TEST_F(TestStrapsSuite, MacroEdgeConnectionPerMPinReachability)
{
  odb::dbMaster* mac = odb::dbMaster::create(lib(), "MAC_SPLIT_PORT");
  mac->setType(odb::dbMasterType::BLOCK);
  mac->setWidth(4000);
  mac->setHeight(12000);

  auto* vdd_mt = odb::dbMTerm::create(
      mac, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);

  // 1) Single dbMPin with 2 M3 rects: rect1 crossed by VDD M4 strap (via
  //    built by makeShapes), rect2 uncrossed at East wall -> no edge strap.
  auto* mp_via = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_via, m(3), 0, 500, 1200, 800);
  odb::dbBox::create(mp_via, m(3), 2500, 500, 4000, 800);

  // 2) Single dbMPin spanning M2 + M3: M2 rect touched by same-net VDD M2
  //    strap (no via), M3 rect uncrossed at East wall -> no edge strap.
  auto* mp_shape_x_layer = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_shape_x_layer, m(2), 500, 2200, 900, 3200);
  odb::dbBox::create(mp_shape_x_layer, m(3), 2500, 2500, 4000, 2800);

  // 3) Single dbMPin spanning M2 + M3: M2 rect overlapped only by a wrong-net
  //    (VSS) M2 strap -> NOT reached -> M3 rect grows East.
  auto* mp_wrong_net = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_wrong_net, m(2), 500, 4200, 900, 5200);
  odb::dbBox::create(mp_wrong_net, m(3), 2500, 4500, 4000, 4800);

  // 4) Split ports (two distinct dbMPins on the same VDD dbMTerm): the first
  //    is reached by a VDD M3->M4 via, the second is uncrossed at East wall ->
  //    second port MUST still grow East.
  auto* mp_split_reached = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_split_reached, m(3), 0, 6500, 1200, 6800);
  auto* mp_split_unreached = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_split_unreached, m(3), 2500, 6500, 4000, 6800);

  // 5) Single dbMPin combining a dbTechVia box (TV1 has M1/V1/M2 boxes) whose
  //    M2 box is touched by a same-net VDD M2 strap AND an uncrossed M3 rect
  //    at the East wall -> getPinRects tags the tech-via boxes with this mpin,
  //    so the M3 rect is marked reached and no edge strap is grown.
  auto* mp_techvia = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_techvia, vias_[0], 700, 8650);
  odb::dbBox::create(mp_techvia, m(3), 2500, 8500, 4000, 8800);

  // 6) Single dbMPin spanning M4 + M3: M4 rect is connected as the UPPER layer
  //    of a VDD M3->M4 via (not the lower layer), while the sibling M3 rect at
  //    the East wall is uncrossed -> upper-layer via match marks port reached.
  auto* mp_upper_via = odb::dbMPin::create(vdd_mt);
  odb::dbBox::create(mp_upper_via, m(4), 1400, 10200, 1800, 11200);
  odb::dbBox::create(mp_upper_via, m(3), 2500, 10500, 4000, 10800);

  mac->setFrozen();

  // Placed bbox: [6000..10000, 4000..16000].
  odb::dbInst* inst = odb::dbInst::create(block(), mac, "u_mac_split_port");
  inst->setLocation(6000, 4000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  inst->findITerm("VDD")->connect(vdd_);

  InstanceGrid ig(domain_.get(), "ig_split_port", false, inst, {});
  ig.addConnect(std::make_unique<Connect>(&ig, m(3), m(4)));

  Shape::ShapeTreeMap global_shapes;
  // VDD M4 strap crossing West portion of macro (x=[6400..6800]) -> builds
  // real M3->M4 vias on mp_via's rect1 (y=[4500..4800]) and mp_split_reached
  // (y=[10500..10800]).
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(6400, 2000, 6800, 18000),
                              odb::dbWireShapeType::STRIPE));
  // Clear East VDD M4 target at x=[12200..12600] reachable from every East M3
  // rect.
  global_shapes[m(4)].insert(
      std::make_shared<Shape>(m(4),
                              vdd_,
                              odb::Rect(12200, 2000, 12600, 18000),
                              odb::dbWireShapeType::STRIPE));
  // Same-net VDD M2 strap touching mp_shape_x_layer's M2 rect
  // ([6500..6900, 6200..7200]).
  global_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(6400, 6000, 7000, 7400),
                              odb::dbWireShapeType::STRIPE));
  // Wrong-net VSS M2 strap overlapping mp_wrong_net's M2 rect
  // ([6500..6900, 8200..9200]).
  global_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vss_,
                              odb::Rect(6400, 8000, 7000, 9400),
                              odb::dbWireShapeType::STRIPE));
  // Same-net VDD M2 strap touching mp_techvia's TV1 M2 box around
  // (6700, 12650).
  global_shapes[m(2)].insert(
      std::make_shared<Shape>(m(2),
                              vdd_,
                              odb::Rect(6400, 12400, 7000, 12900),
                              odb::dbWireShapeType::STRIPE));
  // Horizontal VDD M3 strap crossing mp_upper_via's M4 rect
  // ([7400..7800, 14200..15200]) to build an M3->M4 via whose upper layer is
  // M4 (isolated from the East M3 rect at x=[8500..10000]).
  global_shapes[m(3)].insert(
      std::make_shared<Shape>(m(3),
                              vdd_,
                              odb::Rect(7200, 14500, 8000, 14800),
                              odb::dbWireShapeType::STRIPE));

  Shape::ObstructionTreeMap obs;
  ig.makeShapes(global_shapes, obs);

  std::map<int, odb::Rect> straps_by_ymin;
  for (const auto& strap : ig.getStraps()) {
    if (strap->type() == GridComponent::kMacroEdgeConnect) {
      auto* me = static_cast<MacroEdgeConnectionStraps*>(strap.get());
      ASSERT_TRUE(me->isConnected());
      ASSERT_TRUE(me->hasVias());
      ASSERT_TRUE(me->getShapes().contains(m(3)));
      for (const auto& sh : me->getShapes().at(m(3))) {
        straps_by_ymin[sh->getRect().yMin()] = sh->getRect();
      }
    }
  }

  // Ports reached via sibling rect (lower-layer via, upper-layer via,
  // cross-layer same-net shape, or dbTechVia box) must NOT grow edge straps.
  EXPECT_FALSE(straps_by_ymin.contains(4500));
  EXPECT_FALSE(straps_by_ymin.contains(6500));
  EXPECT_FALSE(straps_by_ymin.contains(12500));
  EXPECT_FALSE(straps_by_ymin.contains(14500));

  // Wrong-net sibling (8500) and unreached split port (10500) MUST grow East
  // to the VDD M4 strap [12200..12600].
  ASSERT_TRUE(straps_by_ymin.contains(8500));
  EXPECT_EQ(straps_by_ymin.at(8500).xMax(), 12600);
  ASSERT_TRUE(straps_by_ymin.contains(10500));
  EXPECT_EQ(straps_by_ymin.at(10500).xMax(), 12600);
  EXPECT_EQ(straps_by_ymin.size(), 2);
}

}  // namespace
}  // namespace pdn
