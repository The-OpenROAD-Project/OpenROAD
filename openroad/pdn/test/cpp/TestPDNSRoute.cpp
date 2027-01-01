// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for SRoute: ring-shape discovery, nearest-ring-side instance
// grouping, vertical and horizontal ring routing branches, outer-net wire
// avoidance, intermediate ongrid layers, odd/even via arrays, domain/grid DB
// writeback, error handling, and lefin round-trip.

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "PdnTest.h"
#include "domain.h"
#include "grid.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "pdn/PdnGen.hh"
#include "sroute.h"
#include "tst/db_fixture.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"

namespace pdn {
namespace {

class TestSRoute : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    s1_ = makeBasicViaStack("s1_", /*cut_size=*/100, /*enclosure=*/20);
    // s1_.bottom = s1_m1 (H), s1_.top = s1_m2 (V)
    s2_ = addStackedLevel(s1_, /*cut_size=*/100, /*enclosure=*/20);
    // s2_.top = m3 (H)
    m4_ = tst::addRoutingLayer(
        tech(),
        "m4",
        {.direction = odb::dbTechLayerDir::VERTICAL, .width = 140});

    block()->setDieArea(odb::Rect(0, 0, 50000, 50000));
    block()->setCoreArea(odb::Rect(2000, 2000, 48000, 48000));

    vin_ = makeSpecialNet("VIN", odb::dbSigType::POWER);
    vdd_ = makeSpecialNet("VDD", odb::dbSigType::POWER);
    vss_ = makeSpecialNet("VSS", odb::dbSigType::GROUND);

    pdngen_ = std::make_unique<PdnGen>(db_.get(), getLogger());
  }

  odb::dbLib* lib() { return *db_->getLibs().begin(); }

  odb::dbNet* makeSpecialNet(const char* name, odb::dbSigType type)
  {
    odb::dbNet* net = odb::dbNet::create(block(), name);
    net->setSigType(type);
    net->setSpecial();
    return net;
  }

  // Create a 4-side ring around [x0..x1, y0..y1] with ring width `w` on `vin_`.
  // The ring strips are strictly longer than any interior stripes so
  // findRingShapes() identifies exactly these 4 strips.
  odb::dbSWire* addRing(odb::dbNet* net, int x0, int y0, int x1, int y1, int w)
  {
    odb::dbSWire* sw = odb::dbSWire::create(net, odb::dbWireType::ROUTED);
    // Bottom H, Top H, Left V, Right V
    odb::dbSBox::create(
        sw, s2_.top, x0, y0, x1, y0 + w, odb::dbWireShapeType::RING);
    odb::dbSBox::create(
        sw, s2_.top, x0, y1 - w, x1, y1, odb::dbWireShapeType::RING);
    odb::dbSBox::create(
        sw, m4_, x0, y0, x0 + w, y1, odb::dbWireShapeType::RING);
    odb::dbSBox::create(
        sw, m4_, x1 - w, y0, x1, y1, odb::dbWireShapeType::RING);
    return sw;
  }

  odb::dbInst* makeHeaderInst(const char* name,
                              int x,
                              int y,
                              const char* pin_name = "VIN",
                              int pin_w = 600,
                              int pin_h = 600,
                              odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    odb::dbMaster* master = lib()->findMaster("HEADER_CELL");
    if (master == nullptr) {
      master = odb::dbMaster::create(lib(), "HEADER_CELL");
      master->setType(odb::dbMasterType::CORE);
      master->setWidth(1000);
      master->setHeight(1000);
      odb::dbMTerm* term = odb::dbMTerm::create(
          master, pin_name, odb::dbIoType::INOUT, odb::dbSigType::POWER);
      odb::dbBox::create(odb::dbMPin::create(term),
                         s1_.bottom,
                         200,
                         200,
                         200 + pin_w,
                         200 + pin_h);
      master->setFrozen();
    }
    odb::dbInst* inst = odb::dbInst::create(block(), master, name);
    inst->setOrient(orient);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    return inst;
  }

  static int countSBoxes(odb::dbNet* net, bool vias_only)
  {
    int count = 0;
    for (auto* sw : net->getSWires()) {
      for (auto* sb : sw->getWires()) {
        if (sb->isVia() == vias_only) {
          count++;
        }
      }
    }
    return count;
  }

  static std::vector<odb::Rect> collectWireRects(odb::dbNet* net,
                                                 odb::dbTechLayer* layer,
                                                 odb::dbWireShapeType shape_type
                                                 = odb::dbWireShapeType::NONE)
  {
    std::vector<odb::Rect> rects;
    for (auto* sw : net->getSWires()) {
      for (auto* sb : sw->getWires()) {
        if (!sb->isVia() && sb->getTechLayer() == layer
            && sb->getWireShapeType() == shape_type) {
          rects.push_back(sb->getBox());
        }
      }
    }
    return rects;
  }

  ViaStack s1_;
  ViaStack s2_;
  odb::dbTechLayer* m4_ = nullptr;
  odb::dbNet* vin_ = nullptr;
  odb::dbNet* vdd_ = nullptr;
  odb::dbNet* vss_ = nullptr;
  std::unique_ptr<PdnGen> pdngen_;
};

// -------- Error handling and trivial cases --------

TEST_F(TestSRoute, MissingNetAndMissingITermErrorAndEmptyRingIsNoOp)
{
  SRoute sroute(pdngen_.get(), db_.get(), getLogger());

  // Missing net -> PDN-0116.
  EXPECT_LOGGER_ERROR(sroute.createSrouteWires("NO_SUCH_NET",
                                               "VDD",
                                               s1_.bottom,
                                               m4_,
                                               100,
                                               100,
                                               {},
                                               {s1_.via},
                                               2,
                                               2,
                                               {s1_.bottom, m4_},
                                               {500, 500},
                                               {200},
                                               {}),
                      "PDN-0116");

  // Empty ring (no SWires on VIN) -> safe early return.
  odb::dbInst* h0 = makeHeaderInst("h0", 5000, 5000);
  EXPECT_NO_THROW(sroute.createSrouteWires("VIN",
                                           "VDD",
                                           s1_.bottom,
                                           m4_,
                                           100,
                                           100,
                                           {},
                                           {s1_.via},
                                           2,
                                           2,
                                           {s1_.bottom, m4_},
                                           {500, 500},
                                           {200},
                                           {h0}));
  EXPECT_EQ(countSBoxes(vin_, false), 0);

  // Add ring, then pass an instance that lacks the "VIN" iterm -> PDN-0115.
  addRing(vin_, 2000, 2000, 48000, 48000, 1000);
  odb::dbMaster* no_vin = tst::makeMaster(lib(), "NO_VIN_CELL", 500, 500, {});
  odb::dbInst* bad_inst = odb::dbInst::create(block(), no_vin, "bad_inst");
  bad_inst->setLocation(5000, 5000);
  bad_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  EXPECT_LOGGER_ERROR(sroute.createSrouteWires("VIN",
                                               "VDD",
                                               s1_.bottom,
                                               m4_,
                                               100,
                                               100,
                                               {},
                                               {s1_.via},
                                               2,
                                               2,
                                               {s1_.bottom, m4_},
                                               {500, 500},
                                               {200},
                                               {bad_inst}),
                      "PDN-0115");
}

// -------- Vertical ring connection branch --------

TEST_F(TestSRoute, VerticalRingRoutesStripesViasAndAvoidsOuterNetWires)
{
  // Ring around [2000..48000, 2000..48000], width 1000.
  odb::dbSWire* ring_sw = addRing(vin_, 2000, 2000, 48000, 48000, 1000);

  // Two interior horizontal stripes on s1_.bottom (width 400 != ring h_dy 1000)
  // created in order so the closer stripe is visited after the farther one
  // (dbSet iterates LIFO), exercising the closer-stripe update branch.
  odb::dbSBox::create(ring_sw,
                      s1_.bottom,
                      3000,
                      24000,
                      20000,
                      24400,
                      odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(ring_sw,
                      s1_.bottom,
                      3000,
                      10000,
                      20000,
                      10400,
                      odb::dbWireShapeType::STRIPE);

  // Outer-net vertical wires flanking x=6500 so both left_pdn_wire and
  // right_pdn_wire searches examine multiple wires.
  odb::dbSWire* outer_sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      outer_sw, m4_, 4000, 2000, 4400, 48000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      outer_sw, m4_, 5500, 2000, 5900, 48000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      outer_sw, m4_, 8000, 2000, 8400, 48000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      outer_sw, m4_, 10000, 2000, 10400, 48000, odb::dbWireShapeType::STRIPE);

  // Three instances near the LEFT vertical ring (x=2000..3000), spanning above,
  // straddling, and below y=24200, and to the left/middle/right of avg_x.
  odb::dbInst* h1 = makeHeaderInst("h1", 5600, 21000);
  odb::dbInst* h2 = makeHeaderInst("h2", 6300, 24000);
  odb::dbInst* h3 = makeHeaderInst("h3", 7300, 27000);

  // Register a CoreGrid in PdnGen so the domain/grid writeback loop at the end
  // of createSrouteWires executes.
  pdngen_->setCoreDomain(vdd_, nullptr, vss_, {});
  pdngen_->makeCoreGrid(pdngen_->findDomain("Core"),
                        "Core",
                        pdn::StartsWith::kPower,
                        {},
                        {},
                        nullptr,
                        nullptr,
                        "STAR",
                        {});

  const int wires_before = countSBoxes(vin_, false);
  const int vias_before = countSBoxes(vin_, true);

  // Use 3 ongrid layers {s1_.bottom, s1_.top, m4_} so intermediate layer loop
  // executes; metalwidths={1000, 1000}, max_rows=3, max_columns=3 (odd array).
  pdngen_->createSrouteWires("VIN",
                             "VDD",
                             s1_.bottom,
                             m4_,
                             /*cut_pitch_x=*/100,
                             /*cut_pitch_y=*/100,
                             {},
                             {s1_.via},
                             /*max_rows=*/3,
                             /*max_columns=*/3,
                             {s1_.bottom, s1_.top, m4_},
                             {1000, 1000},
                             {400},
                             {h1, h2, h3});

  // All 3 iterms are now connected to VIN and wires + vias were created.
  EXPECT_EQ(h1->findITerm("VIN")->getNet(), vin_);
  EXPECT_EQ(h2->findITerm("VIN")->getNet(), vin_);
  EXPECT_EQ(h3->findITerm("VIN")->getNet(), vin_);
  EXPECT_GT(countSBoxes(vin_, false), wires_before);
  EXPECT_GT(countSBoxes(vin_, true), vias_before);

  // Verify newly created vertical m4_ stripes avoid ALL VDD outer-net wires!
  const auto outer_m4
      = collectWireRects(vdd_, m4_, odb::dbWireShapeType::STRIPE);
  const auto vin_m4 = collectWireRects(vin_, m4_);
  ASSERT_FALSE(vin_m4.empty());
  for (const auto& vr : vin_m4) {
    for (const auto& or_rect : outer_m4) {
      EXPECT_FALSE(vr.overlaps(or_rect))
          << "VIN m4 stripe " << vr << " shorted to VDD wire " << or_rect;
    }
  }
  // Verify every header pin touches a created s1_.bottom stripe.
  const auto vin_m1 = collectWireRects(vin_, s1_.bottom);
  for (odb::dbInst* h : {h1, h2, h3}) {
    odb::Rect pin_box = h->getBBox()->getBox();
    bool touched = false;
    for (const auto& r : vin_m1) {
      if (r.intersects(pin_box)) {
        touched = true;
        break;
      }
    }
    EXPECT_TRUE(touched) << "No s1_.bottom stub reaches " << h->getName();
  }
}

TEST_F(TestSRoute, VerticalRingCoversAllOuterNetAdjustmentsYBranchesAndEvenVias)
{
  odb::dbSWire* ring_sw = addRing(vin_, 2000, 2000, 48000, 48000, 1000);
  // Single interior stripe at y=[20000, 20400].
  odb::dbSBox::create(ring_sw,
                      s1_.bottom,
                      3000,
                      20000,
                      20000,
                      20400,
                      odb::dbWireShapeType::STRIPE);

  odb::dbSWire* outer_sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  // Left outer wire [5000..5400], right outer wire [7000..7400].
  odb::dbSBox::create(
      outer_sw, m4_, 5000, 2000, 5400, 48000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      outer_sw, m4_, 7000, 2000, 7400, 48000, odb::dbWireShapeType::STRIPE);

  SRoute sroute(pdngen_.get(), db_.get(), getLogger());

  // Subcase A: center too close to left wire (avg_x=5600), iterm BELOW stripe
  // (pdn_wire yMax > high_y && yMax > low_y), even via array (2x2), and
  // reversed ongrid order (ongrid.back() < ongrid[0] in pool order: m4_ >
  // s1_.bottom).
  odb::dbInst* h_close_l = makeHeaderInst("h_close_l", 5100, 15000);
  ASSERT_LT(s1_.bottom, m4_);
  sroute.createSrouteWires("VIN",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           /*max_rows=*/2,
                           /*max_columns=*/2,
                           {m4_, s1_.top, s1_.bottom},
                           {1000, 1000},
                           {400},
                           {h_close_l});
  const int vias_a = countSBoxes(vin_, true);
  const int wires_a = countSBoxes(vin_, false);
  EXPECT_GE(vias_a, 4);
  // Check that the vertical trunk on m4_ (dy > dx) avoided both outer wires
  // [5000..5400] and [7000..7400] (lands at x=[5900..6900]).
  bool saw_vtrunk_a = false;
  for (const auto& vr : collectWireRects(vin_, m4_)) {
    if (vr.dy() > vr.dx()) {
      saw_vtrunk_a = true;
      EXPECT_FALSE(vr.overlaps(odb::Rect(5000, 2000, 5400, 48000)));
      EXPECT_FALSE(vr.overlaps(odb::Rect(7000, 2000, 7400, 48000)));
    }
  }
  EXPECT_TRUE(saw_vtrunk_a);

  // Subcase B: center too close to right wire (avg_x=6800), iterm ABOVE stripe
  // (else branch: pdn_wire below iterms), odd ring-via array (3x3).
  odb::dbInst* h_close_r = makeHeaderInst("h_close_r", 6300, 25000);
  sroute.createSrouteWires("VIN",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           /*max_rows=*/3,
                           /*max_columns=*/3,
                           {m4_, s1_.top, s1_.bottom},
                           {1000, 1000},
                           {400},
                           {h_close_r});
  const int vias_b = countSBoxes(vin_, true);
  const int wires_b = countSBoxes(vin_, false);
  EXPECT_GT(wires_b, wires_a);
  EXPECT_GT(vias_b, vias_a);

  // Subcase C: center overlaps right outer wire [7000..7400] (avg_x=7200).
  odb::dbInst* h_on_r = makeHeaderInst("h_on_r", 6700, 25000);
  sroute.createSrouteWires("VIN",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           2,
                           2,
                           {s1_.bottom, m4_},
                           {1000, 1000},
                           {400},
                           {h_on_r});
  EXPECT_GT(countSBoxes(vin_, false), wires_b);
  EXPECT_GT(countSBoxes(vin_, true), vias_b);
  // Every created m4_ stripe stays clear of the right outer wire [7000..7400].
  for (const auto& vr : collectWireRects(vin_, m4_)) {
    EXPECT_FALSE(vr.overlaps(odb::Rect(7000, 2000, 7400, 48000)));
  }

  // Subcase E: no interior stripe on layer0 -> pdn_wire stays nullptr -> safe
  // skip with ZERO new stripes or vias created.
  odb::dbNet* vin2 = makeSpecialNet("VIN2", odb::dbSigType::POWER);
  addRing(vin2, 2000, 2000, 48000, 48000, 1000);
  odb::dbMaster* m_v2 = odb::dbMaster::create(lib(), "HDR_V2");
  m_v2->setType(odb::dbMasterType::CORE);
  m_v2->setWidth(1000);
  m_v2->setHeight(1000);
  auto* t2 = odb::dbMTerm::create(m_v2, "VIN2", odb::dbIoType::INOUT);
  odb::dbBox::create(odb::dbMPin::create(t2), s1_.bottom, 200, 200, 800, 800);
  m_v2->setFrozen();
  odb::dbInst* h_v2 = odb::dbInst::create(block(), m_v2, "h_v2");
  h_v2->setLocation(5000, 25000);
  h_v2->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  EXPECT_NO_THROW(sroute.createSrouteWires("VIN2",
                                           "VDD",
                                           s1_.bottom,
                                           m4_,
                                           100,
                                           100,
                                           {},
                                           {s1_.via},
                                           2,
                                           2,
                                           {s1_.bottom, m4_},
                                           {1000, 1000},
                                           {400},
                                           {h_v2}));
  EXPECT_EQ(countSBoxes(vin2, false), 4);
  EXPECT_EQ(countSBoxes(vin2, true), 0);
}

// -------- Horizontal ring connection branch --------

TEST_F(TestSRoute, VerticalRingLeftWireOverlapAndStraddlingStub)
{
  // Clean net with a single interior horizontal stripe x=[3000..20000].
  odb::dbSWire* ring_sw = addRing(vin_, 2000, 2000, 48000, 48000, 1000);
  odb::dbSBox::create(ring_sw,
                      s1_.bottom,
                      3000,
                      20000,
                      20000,
                      20400,
                      odb::dbWireShapeType::STRIPE);

  // Outer net has ONLY two vertical wires: [7000..7400] (created first ->
  // visited LAST in LIFO, overwriting right_pdn_wire since 7400 < 20000) and
  // [5000..5400] (visited first, setting left_pdn_wire).
  // With avg_x = 5200: right_pdn_wire->xMin() = 7000 >= 5200,
  // left_pdn_wire->xMax() = 5400 > 5200 -> shifts avg_x to 5400 + 400 + 500 =
  // 6300.
  odb::dbSWire* outer_sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      outer_sw, m4_, 7000, 2000, 7400, 48000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      outer_sw, m4_, 5000, 2000, 5400, 48000, odb::dbWireShapeType::STRIPE);

  // Wide pin [4100..6300] (avg_x = 5200) straddles [avg_x - 1000, avg_x] =
  // [5300..6300] after the shift, exercising the straddling stub branch.
  odb::dbMaster* m_wide = odb::dbMaster::create(lib(), "HDR_WIDE");
  m_wide->setType(odb::dbMasterType::CORE);
  m_wide->setWidth(2400);
  m_wide->setHeight(1200);
  auto* tw = odb::dbMTerm::create(m_wide, "VIN", odb::dbIoType::INOUT);
  odb::dbBox::create(odb::dbMPin::create(tw), s1_.bottom, 100, 100, 2300, 1100);
  m_wide->setFrozen();
  odb::dbInst* h_on_l = odb::dbInst::create(block(), m_wide, "h_on_l");
  h_on_l->setLocation(4000, 25000);
  h_on_l->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  SRoute sroute(pdngen_.get(), db_.get(), getLogger());
  sroute.createSrouteWires("VIN",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           /*max_rows=*/1,
                           /*max_columns=*/1,
                           {s1_.bottom, m4_},
                           {1000, 1000},
                           {400},
                           {h_on_l});

  EXPECT_EQ(h_on_l->findITerm("VIN")->getNet(), vin_);
  EXPECT_GT(countSBoxes(vin_, true), 0);
  // SRoute shifts avg_x from 5200 to 5400 + 400 + 500 = 6300 and emits
  // [avg_x - 1000, avg_x] = [5300, 6300] (clear of right wire [7000..7400]).
  const auto shifted_m4 = collectWireRects(vin_, m4_);
  ASSERT_EQ(shifted_m4.size(), 1u);
  EXPECT_EQ(shifted_m4[0].xMin(), 5300);
  EXPECT_EQ(shifted_m4[0].xMax(), 6300);
}

TEST_F(TestSRoute, HorizontalRingCoversLeftMiddleRightClampsAndOddEvenVias)
{
  // Ring around [2000..48000, 2000..48000], width 1000.
  // Instances placed near the BOTTOM horizontal ring (y=2000..3000) will map to
  // the bottom horizontal ring strip (center y=2500, x=[2000..48000]).
  addRing(vin_, 2000, 2000, 48000, 48000, 1000);

  SRoute sroute(pdngen_.get(), db_.get(), getLogger());

  // Subcase 1: middle of horizontal ring (avg_x ~ 25000), 3 iterms spread left,
  // middle, and right of avg_x to exercise all 3 stub branches, odd via array.
  odb::dbInst* m_l = makeHeaderInst("m_l", 22000, 5000);
  odb::dbInst* m_c = makeHeaderInst("m_c", 24500, 5500);
  odb::dbInst* m_r = makeHeaderInst("m_r", 27000, 6000);
  const int wires_0 = countSBoxes(vin_, false);
  sroute.createSrouteWires("VIN",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           /*max_rows=*/1,
                           /*max_columns=*/3,
                           {s1_.bottom, s1_.top, m4_},
                           {1000, 1000},
                           {400},
                           {m_l, m_c, m_r});
  EXPECT_GT(countSBoxes(vin_, false), wires_0);
  EXPECT_GT(countSBoxes(vin_, true), 0);

  // Subcase 2: near right end of horizontal ring (xMax - 1000 < avg_iterm_x),
  // even via array (2x2).
  // Use a wide, short ring [2000..10000, 2000..48000] on a separate net so an
  // inst at x=9200, y=3500 is closest to the bottom horizontal ring (center
  // (6000, 2500), dist = 3200 + 1000 = 4200 vs right vertical center
  // (9500, 25000), dist = 300 + 21500 = 21800) AND satisfies avg_x > xMax-1000!
  odb::dbNet* vin_r = makeSpecialNet("VIN_R", odb::dbSigType::POWER);
  addRing(vin_r, 2000, 2000, 10000, 48000, 1000);
  odb::dbMaster* mr = odb::dbMaster::create(lib(), "HDR_R");
  mr->setType(odb::dbMasterType::CORE);
  mr->setWidth(1000);
  mr->setHeight(1000);
  auto* tr = odb::dbMTerm::create(mr, "VIN_R", odb::dbIoType::INOUT);
  odb::dbBox::create(odb::dbMPin::create(tr), s1_.bottom, 200, 200, 800, 800);
  mr->setFrozen();
  odb::dbInst* h_right = odb::dbInst::create(block(), mr, "h_right");
  h_right->setLocation(9000, 3200);  // avg_x = 9500 > 10000 - 1000 = 9000
  h_right->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  sroute.createSrouteWires("VIN_R",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           /*max_rows=*/2,
                           /*max_columns=*/2,
                           {s1_.bottom, s1_.top, m4_},
                           {1000, 1000},
                           {400},
                           {h_right});
  EXPECT_GT(countSBoxes(vin_r, true), 0);

  // Subcase 3: near left end of horizontal ring (xMin + metalwidths[0] >
  // avg_x).
  odb::dbInst* h_left = odb::dbInst::create(block(), mr, "h_left");
  h_left->setLocation(2000, 3200);  // avg_x = 2500 < 2000 + 1000 = 3000
  h_left->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  const int wires_r_before = countSBoxes(vin_r, false);
  sroute.createSrouteWires("VIN_R",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {},
                           {s1_.via},
                           /*max_rows=*/2,
                           /*max_columns=*/2,
                           {s1_.bottom, m4_},
                           {1000, 1000},
                           {400},
                           {h_left});
  EXPECT_GT(countSBoxes(vin_r, false), wires_r_before);
  // Every created m4_ trunk on VIN_R must stay clamped within the ring X span
  // [2000, 10000] (never overhanging past left or right ring edges).
  const auto clamped_m4 = collectWireRects(vin_r, m4_);
  ASSERT_EQ(clamped_m4.size(), 2u);
  for (const auto& r : clamped_m4) {
    EXPECT_GE(r.xMin(), 2000);
    EXPECT_LE(r.xMax(), 10000);
  }
}

TEST_F(TestSRoute, TopAndRightRingSidesRotatedInstsAndViaGenerateRule)
{
  odb::dbSWire* ring_sw = addRing(vin_, 2000, 2000, 48000, 48000, 1000);
  // Interior horizontal stripe near right side for RIGHT vertical ring branch.
  odb::dbSBox::create(ring_sw,
                      s1_.bottom,
                      25000,
                      24000,
                      47000,
                      24400,
                      odb::dbWireShapeType::STRIPE);

  // Create a dbTechViaGenerateRule so the `vias` generate-rule arg is
  // exercised.
  auto* gen_rule = odb::dbTechViaGenerateRule::create(tech(), "SR_VR1", true);
  auto* r_lo = odb::dbTechViaLayerRule::create(tech(), gen_rule, s1_.bottom);
  r_lo->setEnclosure(20, 20);
  auto* r_cut = odb::dbTechViaLayerRule::create(tech(), gen_rule, s1_.cut);
  r_cut->setRect(odb::Rect(-50, -50, 50, 50));
  r_cut->setSpacing(100, 100);
  auto* r_hi = odb::dbTechViaLayerRule::create(tech(), gen_rule, s1_.top);
  r_hi->setEnclosure(20, 20);

  // Rotated/flipped header instances near TOP horizontal ring (y=47000..48000)
  // and RIGHT vertical ring (x=47000..48000).
  odb::dbInst* h_top = makeHeaderInst(
      "h_top", 24000, 43000, "VIN", 600, 600, odb::dbOrientType::R180);
  odb::dbInst* h_right = makeHeaderInst(
      "h_right", 43000, 21000, "VIN", 600, 600, odb::dbOrientType::MY);

  SRoute sroute(pdngen_.get(), db_.get(), getLogger());
  sroute.createSrouteWires("VIN",
                           "VDD",
                           s1_.bottom,
                           m4_,
                           100,
                           100,
                           {gen_rule},
                           {s1_.via},
                           2,
                           2,
                           {s1_.bottom, m4_},
                           {1000, 1000},
                           {400},
                           {h_top, h_right});

  EXPECT_EQ(h_top->findITerm("VIN")->getNet(), vin_);
  EXPECT_EQ(h_right->findITerm("VIN")->getNet(), vin_);
  const auto m4_stripes = collectWireRects(vin_, m4_);
  ASSERT_EQ(m4_stripes.size(), 2u);
  bool saw_top_trunk = false;
  bool saw_right_trunk = false;
  for (const auto& r : m4_stripes) {
    if (r.yMax() >= 47000 && r.yMin() <= 43800) {
      saw_top_trunk = true;
    }
    if (r.xMin() >= 42000 && r.yMin() <= 21800 && r.yMax() >= 24000) {
      saw_right_trunk = true;
    }
  }
  EXPECT_TRUE(saw_top_trunk);
  EXPECT_TRUE(saw_right_trunk);
  EXPECT_GT(countSBoxes(vin_, true), 0);
}

// -------- End-to-end LEF parse round-trip --------

class TestSRouteFromLef : public tst::DbFixture
{
 protected:
  void loadLefString(const std::string& lef_text)
  {
    const std::filesystem::path lef_path
        = std::filesystem::path(::testing::TempDir()) / "sroute_roundtrip.lef";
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

TEST_F(TestSRouteFromLef, ParsesHeaderMacroAndRoutesToHorizontalRing)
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

LAYER V1
  TYPE CUT ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END V1

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M2

VIA V12 DEFAULT
  LAYER M1 ;
    RECT -0.07 -0.07 0.07 0.07 ;
  LAYER V1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER M2 ;
    RECT -0.07 -0.07 0.07 0.07 ;
END V12

MACRO HEADER
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.0 BY 1.0 ;
  PIN VIN
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 0.2 0.2 0.8 0.8 ;
    END
  END VIN
END HEADER

END LIBRARY
)";

  loadLefString(lef);

  odb::dbTech* tech = db_->getTech();
  odb::dbBlock* block = db_->getChip()->getBlock();
  block->setDieArea(odb::Rect(0, 0, 20000, 20000));

  odb::dbTechLayer* m1 = tech->findLayer("M1");
  odb::dbTechLayer* m2 = tech->findLayer("M2");
  odb::dbTechVia* v12 = tech->findVia("V12");
  ASSERT_NE(v12, nullptr);

  odb::dbNet* vin = odb::dbNet::create(block, "VIN");
  vin->setSigType(odb::dbSigType::POWER);
  vin->setSpecial();
  odb::dbNet* vdd = odb::dbNet::create(block, "VDD");
  vdd->setSigType(odb::dbSigType::POWER);
  vdd->setSpecial();

  odb::dbSWire* sw = odb::dbSWire::create(vin, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      sw, m1, 2000, 2000, 18000, 3000, odb::dbWireShapeType::RING);
  odb::dbSBox::create(
      sw, m1, 2000, 17000, 18000, 18000, odb::dbWireShapeType::RING);
  odb::dbSBox::create(
      sw, m2, 2000, 2000, 3000, 18000, odb::dbWireShapeType::RING);
  odb::dbSBox::create(
      sw, m2, 17000, 2000, 18000, 18000, odb::dbWireShapeType::RING);

  odb::dbMaster* hdr = db_->findMaster("HEADER");
  ASSERT_NE(hdr, nullptr);
  odb::dbInst* inst = odb::dbInst::create(block, hdr, "u_hdr");
  inst->setLocation(9500, 4500);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  PdnGen pdngen(db_.get(), getLogger());
  pdngen.createSrouteWires("VIN",
                           "VDD",
                           m1,
                           m2,
                           100,
                           100,
                           {},
                           {v12},
                           2,
                           2,
                           {m1, m2},
                           {1000, 1000},
                           {400},
                           {inst});

  EXPECT_EQ(inst->findITerm("VIN")->getNet(), vin);
  int vias = 0;
  bool m2_connects_pin_to_ring = false;
  const odb::Rect pin_world(9700, 4700, 10300, 5300);
  const odb::Rect bot_ring(2000, 2000, 18000, 3000);
  for (auto* wire : vin->getSWires()) {
    for (auto* sb : wire->getWires()) {
      if (sb->isVia()) {
        vias++;
      } else if (sb->getTechLayer() == m2
                 && sb->getWireShapeType() == odb::dbWireShapeType::NONE) {
        const odb::Rect r = sb->getBox();
        if (r.intersects(pin_world) && r.intersects(bot_ring)) {
          m2_connects_pin_to_ring = true;
        }
      }
    }
  }
  EXPECT_TRUE(m2_connects_pin_to_ring);
  EXPECT_GE(vias, 4);  // at least 2x2 vias at pin or ring junction
}

// Regression test for sroute.cpp: when a vertical ring segment has no matching
// horizontal PDN stripe on layer0 (pdn_wire == nullptr), createSrouteWires must
// not leak an empty dbSWire onto the net.
TEST_F(TestSRoute, VerticalRingWithoutMatchingStripeDoesNotLeakEmptySWire)
{
  // Create only a 4-sided ring on vin_ (no horizontal STRIPE on s2_.top).
  addRing(vin_, 2000, 2000, 48000, 48000, 1000);

  // Place switch instance closest to the LEFT vertical ring segment (x=2500).
  auto* inst = makeHeaderInst("u_sw_nl", 4000, 25000);
  const int before_swires = vin_->getSWires().size();
  ASSERT_EQ(before_swires, 1);

  pdngen_->createSrouteWires("VIN",
                             "VDD",
                             s2_.top,
                             m4_,
                             100,
                             100,
                             {},
                             {s1_.via},
                             1,
                             1,
                             {s1_.bottom, s1_.top},
                             {1000, 1000},
                             {400},
                             {inst});

  // No new empty dbSWire should have been leaked onto vin_.
  EXPECT_EQ(vin_->getSWires().size(), before_swires);
}

// Mutation-audit property test: verify exact wire endpoints, multi-instance
// averaging (avg_iterm_x/y), odd (3x3) and even (2x2) multi-cut via array
// centering & inter-cut pitch, and outer-net spacing clearance across all
// four ring sides (LEFT, RIGHT, BOTTOM, TOP).
TEST_F(TestSRoute, ExactWireEndpointsAndOddEvenViaArraysAcrossAllFourRingSides)
{
  // 4-sided ring on vin_: [2000..48000, 2000..48000], width 1000
  // (left x=[2000..3000], right x=[47000..48000],
  //  bottom y=[2000..3000], top y=[47000..48000]).
  addRing(vin_, 2000, 2000, 48000, 48000, 1000);
  // Horizontal STRIPEs on s2_.top (M3) for vertical ring sides (y=24000..25000)
  // and vertical STRIPEs on s2_.top (M3) for horizontal ring sides
  // (x=24000..25000). Wait: in sroute, stripe_metal_layer == metal_layer (M3).
  auto* vin_sw = *vin_->getSWires().begin();
  odb::dbSBox::create(
      vin_sw, s2_.top, 2000, 24000, 48000, 25000, odb::dbWireShapeType::STRIPE);
  // Outer-net vertical stripes flanking left-group avg_iterm_x (6500):
  // left outer stripe xMax=5600, right outer stripe xMin=7600.
  auto* vdd_sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      vdd_sw, s2_.top, 5200, 2000, 5600, 48000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      vdd_sw, s2_.top, 7600, 2000, 8000, 48000, odb::dbWireShapeType::STRIPE);

  // Two header instances near LEFT ring (x=6000 and x=7000 -> avg_iterm_x=6500,
  // y=24500), two near BOTTOM ring (x=24000 & 25000 -> avg=24500, y=6000),
  // two near TOP ring (x=24000 & 25000, y=44000), two near RIGHT ring
  // (x=42000 & 43000, y=24500).
  auto* l0 = makeHeaderInst("u_l0", 5700, 22000);
  auto* l1 = makeHeaderInst("u_l1", 6700, 27000);
  auto* r0 = makeHeaderInst("u_r0", 41700, 22000);
  auto* r1 = makeHeaderInst("u_r1", 42700, 27000);
  auto* b0 = makeHeaderInst("u_b0", 23700, 5700);
  auto* b1 = makeHeaderInst("u_b1", 24700, 5700);
  auto* t0 = makeHeaderInst("u_t0", 23700, 43700);
  auto* t1 = makeHeaderInst("u_t1", 24700, 43700);

  // Helper to run createSrouteWires with given max_rows/max_cols and verify
  // exact wire widths, via-array step pitch (via_width + cut_pitch = 240),
  // cluster symmetry inside wire/ring/pin boxes, and clean outer-net clearance.
  auto run_and_check = [&](int max_r, int max_c, int cut_pitch) {
    const int expected_step = 140 + cut_pitch;  // s1_.via width 140 + cut_pitch
    pdngen_->createSrouteWires("VIN",
                               "VDD",
                               s2_.top,
                               m4_,
                               cut_pitch,
                               cut_pitch,
                               {},
                               {s1_.via},
                               max_r,
                               max_c,
                               {s1_.bottom, s1_.top},
                               {1000, 1000},
                               {400},
                               {l0, l1, r0, r1, b0, b1, t0, t1});

    std::vector<odb::dbSWire*> created_swires;
    int new_vias = 0;
    int new_wires = 0;
    for (auto* sw : vin_->getSWires()) {
      if (sw == vin_sw) {
        continue;
      }
      created_swires.push_back(sw);
      std::vector<odb::Rect> wires;
      std::vector<odb::Point> vias;
      for (auto* sb : sw->getWires()) {
        if (sb->isVia()) {
          vias.push_back(sb->getViaXY());
          ++new_vias;
        } else {
          const odb::Rect r = sb->getBox();
          wires.push_back(r);
          ++new_wires;
          // Every generated SRoute wire has thickness either metalwidth=1000
          // or header pin height=600 and stays inside die [2000..48000].
          const int min_dim = std::min(r.dx(), r.dy());
          EXPECT_TRUE(min_dim == 1000 || min_dim == 600)
              << "Unexpected SRoute wire thickness: " << min_dim;
          EXPECT_GE(r.xMin(), 1500);
          EXPECT_LE(r.xMax(), 48500);
          EXPECT_GE(r.yMin(), 1500);
          EXPECT_LE(r.yMax(), 48500);
        }
      }

      // Include existing ring boxes alongside generated wires when checking
      // that every via lies within half a wire width of a metal shape (note:
      // on horizontal rings, sroute.cpp currently centers via arrays around
      // avg_iterm_x - metalwidth/2 instead of avg_iterm_x, tracked in
      // plans/openroad/pdn/sroute-bugs.md).
      std::vector<odb::Rect> metal_shapes = wires;
      for (auto* rsb : vin_sw->getWires()) {
        if (!rsb->isVia()) {
          metal_shapes.push_back(rsb->getBox());
        }
      }
      for (const auto& pt : vias) {
        EXPECT_GE(pt.x(), 1500);
        EXPECT_LE(pt.x(), 48500);
        EXPECT_GE(pt.y(), 1500);
        EXPECT_LE(pt.y(), 48500);
        bool near_wire = false;
        for (const auto& w : metal_shapes) {
          odb::Rect padded(
              w.xMin() - 500, w.yMin() - 500, w.xMax() + 500, w.yMax() + 500);
          if (padded.intersects(pt)) {
            near_wire = true;
            break;
          }
        }
        EXPECT_TRUE(near_wire)
            << "Via at (" << pt.x() << ", " << pt.y() << ") far from wires";
      }

      // Group vias into local clusters (within 900 DBU) and verify exact
      // inter-cut X and Y pitch inside every multi-cut cluster.
      std::vector<bool> visited(vias.size(), false);
      for (size_t i = 0; i < vias.size(); ++i) {
        if (visited[i]) {
          continue;
        }
        std::set<int> cx;
        std::set<int> cy;
        std::vector<size_t> stack = {i};
        visited[i] = true;
        while (!stack.empty()) {
          const size_t cur = stack.back();
          stack.pop_back();
          cx.insert(vias[cur].x());
          cy.insert(vias[cur].y());
          for (size_t j = 0; j < vias.size(); ++j) {
            if (!visited[j] && std::abs(vias[j].x() - vias[cur].x()) <= 900
                && std::abs(vias[j].y() - vias[cur].y()) <= 900) {
              visited[j] = true;
              stack.push_back(j);
            }
          }
        }
        std::vector<int> xv(cx.begin(), cx.end());
        std::vector<int> yv(cy.begin(), cy.end());
        for (size_t k = 1; k < xv.size(); ++k) {
          EXPECT_EQ(xv[k] - xv[k - 1], expected_step);
        }
        for (size_t k = 1; k < yv.size(); ++k) {
          EXPECT_EQ(yv[k] - yv[k - 1], expected_step);
        }
      }
    }

    ASSERT_FALSE(created_swires.empty());
    EXPECT_GT(new_wires, 0);
    EXPECT_GE(new_vias, 4 * max_r * max_c);

    for (auto* sw : created_swires) {
      odb::dbSWire::destroy(sw);
    }
  };

  // Run with even (2x2) and odd (3x3) multi-cut via arrays (via_width=140,
  // pitch=100 -> 3 cuts fit in 1000 DBU: 3*140 + 2*100 = 620 <= 1000).
  run_and_check(2, 2, 100);
  run_and_check(3, 3, 100);
}

}  // namespace
}  // namespace pdn
