// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for ViaRepair: post-route removal of PDN special-net vias that
// conflict with block obstructions, instance obstructions/pins, or signal-net
// vias, plus reporting and LEF cut-spacing rule handling.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "PdnTest.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "pdn/PdnGen.hh"
#include "spdlog/sinks/ostream_sink.h"
#include "tst/db_fixture.h"
#include "tst/physical_builder.h"
#include "via_repair.h"

namespace pdn {
namespace {

using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::UnorderedElementsAre;

class TestViaRepair : public PdnTest
{
 protected:
  odb::dbNet* makePowerNet(const char* name,
                           odb::dbSigType sig_type = odb::dbSigType::POWER)
  {
    odb::dbNet* net = odb::dbNet::create(block(), name);
    net->setSigType(sig_type);
    net->setSpecial();
    return net;
  }

  odb::dbSWire* makeSWire(odb::dbNet* net)
  {
    return odb::dbSWire::create(net, odb::dbWireType::ROUTED);
  }

  odb::dbSBox* addTechVia(odb::dbSWire* swire,
                          odb::dbTechVia* via,
                          int x,
                          int y)
  {
    return odb::dbSBox::create(swire, via, x, y, odb::dbWireShapeType::STRIPE);
  }

  odb::dbVia* makeBlockVia(const char* name,
                           const ViaStack& s,
                           int cut_size = 50,
                           int enclosure = 10)
  {
    odb::dbVia* via = odb::dbVia::create(block(), name);
    const int ch = cut_size / 2;
    const int mh = ch + enclosure;
    odb::dbBox::create(via, s.bottom, -mh, -mh, mh, mh);
    odb::dbBox::create(via, s.cut, -ch, -ch, ch, ch);
    odb::dbBox::create(via, s.top, -mh, -mh, mh, mh);
    return via;
  }

  odb::dbSBox* addBlockVia(odb::dbSWire* swire, odb::dbVia* via, int x, int y)
  {
    return odb::dbSBox::create(swire, via, x, y, odb::dbWireShapeType::STRIPE);
  }

  // Collect centers of all remaining via sboxes on a special net.
  static std::vector<odb::Point> remainingViaCenters(odb::dbNet* net)
  {
    std::vector<odb::Point> centers;
    for (auto* swire : net->getSWires()) {
      for (auto* sbox : swire->getWires()) {
        if (sbox->isVia()) {
          centers.push_back(sbox->getViaXY());
        }
      }
    }
    return centers;
  }

  static int remainingWireSegmentCount(odb::dbNet* net)
  {
    int count = 0;
    for (auto* swire : net->getSWires()) {
      for (auto* sbox : swire->getWires()) {
        if (!sbox->isVia()) {
          count++;
        }
      }
    }
    return count;
  }

  odb::dbMaster* makeCellMaster(const char* name, int w, int h)
  {
    odb::dbLib* lib = *db_->getLibs().begin();
    odb::dbMaster* master = odb::dbMaster::create(lib, name);
    master->setType(odb::dbMasterType::CORE);
    master->setWidth(w);
    master->setHeight(h);
    return master;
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
};

// -------- Empty and trivial cases --------

TEST_F(TestViaRepair, EmptyNetsIsSafeNoOp)
{
  odb::PtrSet<odb::dbNet> empty_nets;
  ViaRepair repair(getLogger(), empty_nets);
  EXPECT_NO_THROW({
    repair.repair();
    repair.report();
  });
}

TEST_F(TestViaRepair, NetWithoutSWiresOrOnlySegmentsLeavesShapesIntact)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* empty_net = makePowerNet("VDD_EMPTY");
  odb::dbNet* seg_net = makePowerNet("VDD_SEG");
  odb::dbSWire* swire = makeSWire(seg_net);
  odb::dbSBox::create(
      swire, s.bottom, 0, 0, 1000, 100, odb::dbWireShapeType::STRIPE);

  // Obstruction on cut layer overlaps the metal segment, but there are no vias.
  odb::dbObstruction::create(block(), s.cut, 0, 0, 1000, 100);

  ViaRepair repair(getLogger(), {empty_net, seg_net});
  repair.repair();

  EXPECT_EQ(remainingWireSegmentCount(seg_net), 1);
  EXPECT_TRUE(remainingViaCenters(seg_net).empty());
}

TEST_F(TestViaRepair, NoObstructionsPreservesAllVias)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);
  addTechVia(swire, s.via, 1500, 500);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(
      remainingViaCenters(vdd),
      UnorderedElementsAre(odb::Point(500, 500), odb::Point(1500, 500)));
}

TEST_F(TestViaRepair, NonOverlappingObstructionOnViaLayerPreservesVia)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);

  // Far away obstruction on the same cut layer exercises removal_count_[v1]==0.
  odb::dbObstruction::create(block(), s.cut, 5000, 5000, 5200, 5200);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] {
    repair.repair();
    repair.report();
  });

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(500, 500)));
  EXPECT_THAT(log, HasSubstr("No vias removed."));
}

TEST_F(TestViaRepair, ObstructionOnCutLayerWithoutViasIsSafeNoOp)
{
  ViaStack s1 = makeBasicViaStack();
  ViaStack s2 = addStackedLevel(s1);
  setCutLayerSpacing(s1, 50);
  setCutLayerSpacing(s2, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s1.via, 500, 500);

  // Obstruction is on v2 only; there are no v2 vias.
  odb::dbObstruction::create(block(), s2.cut, 400, 400, 600, 600);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(500, 500)));
}

TEST_F(TestViaRepair, OnlyTargetNetsAreRepaired)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD", odb::dbSigType::POWER);
  odb::dbNet* vss = makePowerNet("VSS", odb::dbSigType::GROUND);
  addTechVia(makeSWire(vdd), s.via, 500, 500);
  addTechVia(makeSWire(vss), s.via, 500, 500);

  odb::dbObstruction::create(block(), s.cut, 450, 450, 550, 550);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_TRUE(remainingViaCenters(vdd).empty());
  EXPECT_THAT(remainingViaCenters(vss),
              UnorderedElementsAre(odb::Point(500, 500)));
}

TEST_F(TestViaRepair, MultipleNetsRepairedAndFormattedInReport)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD", odb::dbSigType::POWER);
  odb::dbNet* vss = makePowerNet("VSS", odb::dbSigType::GROUND);
  odb::dbSWire* sw_vdd = makeSWire(vdd);
  odb::dbSWire* sw_vss = makeSWire(vss);
  addTechVia(sw_vdd, s.via, 500, 500);
  addTechVia(sw_vdd, s.via, 1500, 500);
  addTechVia(sw_vss, s.via, 500, 1500);
  addTechVia(sw_vss, s.via, 1500, 1500);

  // Conflicts with (500, 500) on VDD and (500, 1500) on VSS.
  odb::dbObstruction::create(block(), s.cut, 480, 480, 520, 1520);

  ViaRepair repair(getLogger(), {vdd, vss});
  const std::string log = captureLog([&] {
    repair.repair();
    repair.report();
  });

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500)));
  EXPECT_THAT(remainingViaCenters(vss),
              UnorderedElementsAre(odb::Point(1500, 1500)));
  EXPECT_THAT(log, HasSubstr("Via repair on VDD, VSS"));
  EXPECT_THAT(log, HasSubstr("v1 removed 2 vias out of 4 vias (50.00%)."));
}

TEST_F(TestViaRepair, RepeatedRepairIsIdempotentAndResetsCounters)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);
  addTechVia(swire, s.via, 1500, 500);
  odb::dbObstruction::create(block(), s.cut, 480, 480, 520, 520);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log1 = captureLog([&] {
    repair.repair();
    repair.report();
  });
  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500)));
  EXPECT_THAT(log1, HasSubstr("v1 removed 1 vias out of 2 vias (50.00%)."));

  const std::string log2 = captureLog([&] {
    repair.repair();
    repair.report();
  });
  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500)));
  EXPECT_THAT(log2, HasSubstr("No vias removed."));
}

// -------- Block obstructions (dbObstruction) --------

TEST_F(TestViaRepair, BlockObstructionOnRoutingLayerIsIgnored)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  addTechVia(makeSWire(vdd), s.via, 500, 500);

  // Routing obstructions on bottom and top metals must not remove cut vias.
  odb::dbObstruction::create(block(), s.bottom, 400, 400, 600, 600);
  odb::dbObstruction::create(block(), s.top, 400, 400, 600, 600);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(500, 500)));
}

TEST_F(TestViaRepair, BlockObstructionsAcrossMultipleCutLayersAreIndependent)
{
  ViaStack s1 = makeBasicViaStack();
  ViaStack s2 = addStackedLevel(s1);
  setCutLayerSpacing(s1, 50);
  setCutLayerSpacing(s2, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s1.via, 500, 500);
  addTechVia(swire, s1.via, 1500, 500);
  addTechVia(swire, s2.via, 500, 500);
  addTechVia(swire, s2.via, 1500, 500);

  // Remove v1 at (500, 500) and v2 at (1500, 500).
  odb::dbObstruction::create(block(), s1.cut, 480, 480, 520, 520);
  odb::dbObstruction::create(block(), s2.cut, 1480, 480, 1520, 520);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  // One v1 remains at (1500, 500) and one v2 remains at (500, 500).
  std::vector<std::pair<odb::dbTechVia*, odb::Point>> remaining;
  for (auto* sbox : swire->getWires()) {
    if (sbox->isVia()) {
      remaining.emplace_back(sbox->getTechVia(), sbox->getViaXY());
    }
  }
  EXPECT_THAT(
      remaining,
      UnorderedElementsAre(std::make_pair(s1.via, odb::Point(1500, 500)),
                           std::make_pair(s2.via, odb::Point(500, 500))));
}

TEST_F(TestViaRepair, OverlappingBlockObstructionsMergeCleanly)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);
  addTechVia(swire, s.via, 700, 500);
  addTechVia(swire, s.via, 2000, 500);

  // Overlapping L-shaped cut obstructions merged by BoostPolygon90Set.
  odb::dbObstruction::create(block(), s.cut, 450, 450, 650, 550);
  odb::dbObstruction::create(block(), s.cut, 600, 450, 750, 650);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(2000, 500)));
}

TEST_F(TestViaRepair,
       CutSpacingBoundaryRemovesAtSpacingMinusOneAndKeepsAtSpacing)
{
  // Cut size 50 (half=25), spacing 50.
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);

  // Via 1 at (500, 500) -> cut [475, 475, 525, 525].
  // Obstruction on +X at xMin = 525 + 49 = 574 (distance 49 < 50) -> REMOVED.
  addTechVia(swire, s.via, 500, 500);
  odb::dbObstruction::create(block(), s.cut, 574, 480, 620, 520);

  // Via 2 at (1500, 500) -> cut [1475, 475, 1525, 525].
  // Obstruction on +X at xMin = 1525 + 50 = 1575 (distance 50 == spacing) ->
  // KEPT.
  addTechVia(swire, s.via, 1500, 500);
  odb::dbObstruction::create(block(), s.cut, 1575, 480, 1620, 520);

  // Via 3 at (500, 1500) -> cut [475, 1475, 525, 1525].
  // Obstruction on +Y at yMin = 1525 + 49 = 1574 (distance 49 < 50) -> REMOVED.
  addTechVia(swire, s.via, 500, 1500);
  odb::dbObstruction::create(block(), s.cut, 480, 1574, 520, 1620);

  // Via 4 at (1500, 1500) -> cut [1475, 1475, 1525, 1525].
  // Obstruction on +Y at yMin = 1525 + 50 = 1575 (distance 50 == spacing) ->
  // KEPT.
  addTechVia(swire, s.via, 1500, 1500);
  odb::dbObstruction::create(block(), s.cut, 1480, 1575, 1520, 1620);

  // Via 5 at (2500, 500) -> cut [2475, 475, 2525, 525].
  // Diagonal corner obstruction at (2525+49, 525+49) = (2574, 574) -> REMOVED
  // (intersects min_space_obs bloated by spacing - 1 = 49).
  addTechVia(swire, s.via, 2500, 500);
  odb::dbObstruction::create(block(), s.cut, 2574, 574, 2620, 620);

  // Via 6 at (3500, 500) -> cut [3475, 475, 3525, 525].
  // Diagonal corner obstruction at (3525+50, 525+50) = (3575, 575) -> KEPT.
  addTechVia(swire, s.via, 3500, 500);
  odb::dbObstruction::create(block(), s.cut, 3575, 575, 3620, 620);

  // Via 7 at (500, 2500) -> cut [475, 2475, 525, 2525].
  // Obstruction on -X at xMax = 475 - 49 = 426 (distance 49 < 50) -> REMOVED.
  addTechVia(swire, s.via, 500, 2500);
  odb::dbObstruction::create(block(), s.cut, 380, 2480, 426, 2520);

  // Via 8 at (1500, 2500) -> cut [1475, 2475, 1525, 2525].
  // Obstruction on -X at xMax = 1475 - 50 = 1425 (distance 50 == spacing) ->
  // KEPT.
  addTechVia(swire, s.via, 1500, 2500);
  odb::dbObstruction::create(block(), s.cut, 1380, 2480, 1425, 2520);

  // Via 9 at (2500, 2500) -> cut [2475, 2475, 2525, 2525].
  // Obstruction on -Y at yMax = 2475 - 49 = 2426 (distance 49 < 50) -> REMOVED.
  addTechVia(swire, s.via, 2500, 2500);
  odb::dbObstruction::create(block(), s.cut, 2480, 2380, 2520, 2426);

  // Via 10 at (3500, 2500) -> cut [3475, 2475, 3525, 2525].
  // Obstruction on -Y at yMax = 3475... wait y=2475 - 50 = 2425 -> KEPT.
  addTechVia(swire, s.via, 3500, 2500);
  odb::dbObstruction::create(block(), s.cut, 3480, 2380, 3520, 2425);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500),
                                   odb::Point(1500, 1500),
                                   odb::Point(3500, 500),
                                   odb::Point(1500, 2500),
                                   odb::Point(3500, 2500)));
}

TEST_F(TestViaRepair, OverlappingCutRemovedEvenWhenCutSpacingIsZero)
{
  // Cut size 50 (half=25), default cut spacing 0.
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  ASSERT_EQ(s.cut->getSpacing(), 0);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);

  // Via 1 at (500, 500) -> cut [475, 475, 525, 525]; obs overlaps interior.
  addTechVia(swire, s.via, 500, 500);
  odb::dbObstruction::create(block(), s.cut, 490, 490, 510, 510);

  // Via 2 at (1500, 500) -> cut [1475, 475, 1525, 525]; obs well clear.
  addTechVia(swire, s.via, 1500, 500);
  odb::dbObstruction::create(block(), s.cut, 1600, 480, 1700, 520);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500)));
}

// -------- Instance obstructions and pins --------

TEST_F(TestViaRepair, UnplacedInstanceObstructionsAreIgnored)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbMaster* master = makeCellMaster("CELL_OBS", 200, 200);
  odb::dbBox::create(master, s.cut, 0, 0, 200, 200);
  master->setFrozen();

  odb::dbInst* inst_none = odb::dbInst::create(block(), master, "u_none");
  inst_none->setLocation(400, 400);
  inst_none->setPlacementStatus(odb::dbPlacementStatus::NONE);

  odb::dbInst* inst_unplaced
      = odb::dbInst::create(block(), master, "u_unplaced");
  inst_unplaced->setLocation(1400, 400);
  inst_unplaced->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);
  addTechVia(swire, s.via, 1500, 500);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(
      remainingViaCenters(vdd),
      UnorderedElementsAre(odb::Point(500, 500), odb::Point(1500, 500)));
}

TEST_F(TestViaRepair, PlacedAndFixedInstanceCutObstructionRemovesVia)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbMaster* master = makeCellMaster("CELL_MIXED", 200, 200);
  // Routing obstruction across entire cell (must be ignored).
  odb::dbBox::create(master, s.bottom, 0, 0, 200, 200);
  odb::dbBox::create(master, s.top, 0, 0, 200, 200);
  // Cut obstruction only in left half [0, 0, 100, 200].
  odb::dbBox::create(master, s.cut, 0, 0, 100, 200);
  master->setFrozen();

  odb::dbInst* u_placed = odb::dbInst::create(block(), master, "u_placed");
  u_placed->setLocation(400, 400);
  u_placed->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbInst* u_fixed = odb::dbInst::create(block(), master, "u_fixed");
  u_fixed->setLocation(1400, 400);
  u_fixed->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  odb::dbInst* u_cover = odb::dbInst::create(block(), master, "u_cover");
  u_cover->setLocation(2400, 400);
  u_cover->setPlacementStatus(odb::dbPlacementStatus::COVER);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  // Overlaps cut obs of u_placed [400..500] -> REMOVED.
  addTechVia(swire, s.via, 450, 500);
  // Overlaps routing obs of u_placed [580..600], clear of cut obs (dist > 50)
  // -> KEPT.
  addTechVia(swire, s.via, 580, 500);
  // Overlaps cut obs of u_fixed [1400..1500] -> REMOVED.
  addTechVia(swire, s.via, 1450, 500);
  // Overlaps cut obs of u_cover [2400..2500] (COVER is placed) -> REMOVED.
  addTechVia(swire, s.via, 2450, 500);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(580, 500)));
}

TEST_F(TestViaRepair, InstanceOrientationsTransformMasterCutObstructions)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 20);

  // Asymmetric 400x200 master with cut obs in bottom-left corner [0,0,60,60].
  odb::dbMaster* master = makeCellMaster("CELL_ORIENT", 400, 200);
  odb::dbBox::create(master, s.cut, 0, 0, 60, 60);
  master->setFrozen();

  struct Case
  {
    const char* name;
    odb::dbOrientType orient;
    odb::Point origin;
    odb::Point expected_hit;
    odb::Point expected_miss;
  };

  // For each orientation, compute where [0,0,60,60] inside a 400x200 cell lands
  // when placed at `origin`.
  const std::vector<Case> cases = {
      {
          .name = "u_r0",
          .orient = odb::dbOrientType::R0,
          .origin = {1000, 1000},
          .expected_hit = {1030, 1030},
          .expected_miss = {1370, 1170},
      },
      {
          .name = "u_r180",
          .orient = odb::dbOrientType::R180,
          .origin = {2000, 1000},
          .expected_hit = {2370, 1170},
          .expected_miss = {2030, 1030},
      },
      {
          .name = "u_my",
          .orient = odb::dbOrientType::MY,
          .origin = {3000, 1000},
          .expected_hit = {3370, 1030},
          .expected_miss = {3030, 1170},
      },
      {
          .name = "u_mx",
          .orient = odb::dbOrientType::MX,
          .origin = {4000, 1000},
          .expected_hit = {4030, 1170},
          .expected_miss = {4370, 1030},
      },
      {
          .name = "u_r90",
          .orient = odb::dbOrientType::R90,
          .origin = {5000, 1000},
          .expected_hit = {5170, 1030},
          .expected_miss = {5030, 1370},
      },
      {
          .name = "u_r270",
          .orient = odb::dbOrientType::R270,
          .origin = {6000, 1000},
          .expected_hit = {6030, 1370},
          .expected_miss = {6170, 1030},
      },
      {
          .name = "u_mxr90",
          .orient = odb::dbOrientType::MXR90,
          .origin = {7000, 1000},
          .expected_hit = {7030, 1030},
          .expected_miss = {7170, 1370},
      },
      {
          .name = "u_myr90",
          .orient = odb::dbOrientType::MYR90,
          .origin = {8000, 1000},
          .expected_hit = {8170, 1370},
          .expected_miss = {8030, 1030},
      },
  };

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  std::vector<odb::Point> expected_remaining;

  for (const auto& c : cases) {
    odb::dbInst* inst = odb::dbInst::create(block(), master, c.name);
    inst->setOrient(c.orient);
    inst->setLocation(c.origin.x(), c.origin.y());
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);

    addTechVia(swire, s.via, c.expected_hit.x(), c.expected_hit.y());
    addTechVia(swire, s.via, c.expected_miss.x(), c.expected_miss.y());
    expected_remaining.push_back(c.expected_miss);
  }

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              ::testing::UnorderedElementsAreArray(expected_remaining));
}

TEST_F(TestViaRepair, InstancePinCutGeometryAndPinViaRemoveVias)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 30);

  odb::dbMaster* master = makeCellMaster("CELL_PINS", 1000, 1000);
  odb::dbMTerm* term = odb::dbMTerm::create(master, "A", odb::dbIoType::INPUT);
  odb::dbMPin* mpin = odb::dbMPin::create(term);
  // 1) Routing-layer pin shape at [100,100,200,200] -> ignored by ViaRepair.
  odb::dbBox::create(mpin, s.bottom, 100, 100, 200, 200);
  // 2) Direct cut-layer pin shape at [400,400,460,460] -> blocks v1 vias.
  odb::dbBox::create(mpin, s.cut, 400, 400, 460, 460);
  // 3) Pin containing a tech via at (800, 800) -> extracts cut box [775..825].
  odb::dbBox::create(mpin, s.via, 800, 800);
  master->setFrozen();

  odb::dbInst* inst = odb::dbInst::create(block(), master, "u_pins");
  inst->setLocation(1000, 1000);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  // Over routing pin only -> KEPT.
  addTechVia(swire, s.via, 1150, 1150);
  // Over cut pin shape [1400..1460] -> REMOVED.
  addTechVia(swire, s.via, 1430, 1430);
  // Over pin's embedded tech via at (1800, 1800) -> REMOVED.
  addTechVia(swire, s.via, 1800, 1800);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1150, 1150)));
}

// -------- Signal net obstructions (dbWire) --------

TEST_F(TestViaRepair, UnroutedAndMetalOnlySignalNetsAreIgnored)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  // Unrouted signal net (wire == nullptr).
  odb::dbNet::create(block(), "sig_unrouted");

  // Routed signal net with metal segments only (no vias).
  odb::dbNet* sig_metal = odb::dbNet::create(block(), "sig_metal");
  odb::dbWire* wire = odb::dbWire::create(sig_metal);
  odb::dbWireEncoder enc;
  enc.begin(wire);
  enc.newPath(s.bottom, odb::dbWireType::ROUTED);
  enc.addPoint(0, 500);
  enc.addPoint(1000, 500);
  enc.end();

  odb::dbNet* vdd = makePowerNet("VDD");
  addTechVia(makeSWire(vdd), s.via, 500, 500);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(500, 500)));
}

TEST_F(TestViaRepair, SignalNetTechAndBlockViasRemoveConflictingPdnVias)
{
  ViaStack s1 = makeBasicViaStack();
  ViaStack s2 = addStackedLevel(s1);
  setCutLayerSpacing(s1, 50);
  setCutLayerSpacing(s2, 50);

  odb::dbVia* blk_via = makeBlockVia("BLK_V1", s1);

  odb::dbNet* sig = odb::dbNet::create(block(), "sig_routed");
  odb::dbWire* wire = odb::dbWire::create(sig);
  odb::dbWireEncoder enc;
  enc.begin(wire);
  // Tech via on v1 at (500, 500).
  enc.newPath(s1.bottom, odb::dbWireType::ROUTED);
  enc.addPoint(400, 500);
  enc.addPoint(500, 500);
  enc.addTechVia(s1.via);
  // Block via on v1 at (1500, 500).
  enc.newPath(s1.bottom, odb::dbWireType::ROUTED);
  enc.addPoint(1400, 500);
  enc.addPoint(1500, 500);
  enc.addVia(blk_via);
  // Tech via on v2 at (2500, 500) -> different cut layer from v1 PDN via.
  enc.newPath(s2.bottom, odb::dbWireType::ROUTED);
  enc.addPoint(2400, 500);
  enc.addPoint(2500, 500);
  enc.addTechVia(s2.via);
  enc.end();

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s1.via, 520, 500);   // conflicts with sig tech via on v1
  addTechVia(swire, s1.via, 1520, 500);  // conflicts with sig block via on v1
  addTechVia(swire, s1.via, 2500, 500);  // sig via is on v2 -> KEPT
  addTechVia(swire, s1.via, 3500, 500);  // far from all sig vias -> KEPT

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(
      remainingViaCenters(vdd),
      UnorderedElementsAre(odb::Point(2500, 500), odb::Point(3500, 500)));
}

// -------- Multi-cut vias & LEF58 cut-spacing rules --------

TEST_F(TestViaRepair, MultiCutTechViaCountedOnceAndRemovedWhenAnyCutConflicts)
{
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 50);

  // 2x2 cuts of size 50 at centers (+/-100, +/-100): outer cut edges reach
  // +/-125.
  odb::dbTechVia* mv = addMultiCutViaToStack(
      s, "MV1_2x2", /*cut_size=*/50, /*cut_pitch=*/200, /*enclosure=*/10);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, mv, 1000, 1000);
  addTechVia(swire, mv, 3000, 1000);

  // Obstruction near the top-right cut of the first multi-cut via:
  // top-right cut is [1075, 1075, 1125, 1125]; obs at x=1160 (dist 35 < 50).
  odb::dbObstruction::create(block(), s.cut, 1160, 1080, 1200, 1120);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] {
    repair.repair();
    repair.report();
  });

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(3000, 1000)));
  // Each 2x2 via must be counted as 1 via (out of 2), not 4 cuts (out of 8).
  EXPECT_THAT(log, HasSubstr("v1 removed 1 vias out of 2 vias (50.00%)."));
}

TEST_F(TestViaRepair, Lef58CutClassSpacingTableExtendsRemovalZone)
{
  // Plain cut spacing is 30, but LEF58 CUTSPACINGTABLE for cut class "SQ50"
  // requires 120 spacing.
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 30);
  addCutClassMatching(s, "SQ50", 50);
  addCutSpacingTableRule(s.cut, "SQ50", /*spacing=*/120);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);

  // Via 1 at (500, 500) -> cut [475, 475, 525, 525].
  // Obs on +X at distance 80 (525 + 80 = 605): clear of plain spacing (30),
  // but violates cut-class spacing (120) -> REMOVED.
  addTechVia(swire, s.via, 500, 500);
  odb::dbObstruction::create(block(), s.cut, 605, 480, 650, 520);

  // Via 2 at (2000, 500) -> cut [1975, 475, 2025, 525].
  // Obs on +X at distance 120 (2025 + 120 = 2145) -> KEPT.
  addTechVia(swire, s.via, 2000, 500);
  odb::dbObstruction::create(block(), s.cut, 2145, 480, 2200, 520);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(2000, 500)));
}

TEST_F(TestViaRepair, Lef58CutClassAsymmetricCutUsesDirectionalSpacing)
{
  // Rectangular cut: 100 wide (X = SIDE) x 50 tall (Y = END).
  // Cut spacing table gives SIDE-to-SIDE (Y direction) = 60,
  // END-to-END (X direction) = 140.
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 30);

  odb::dbTechVia* rect_via = odb::dbTechVia::create(tech(), "TV_RECT");
  odb::dbBox::create(rect_via, s.bottom, -60, -35, 60, 35);
  odb::dbBox::create(rect_via, s.cut, -50, -25, 50, 25);
  odb::dbBox::create(rect_via, s.top, -60, -35, 60, 35);

  odb::dbTechLayerCutClassRule* cc
      = odb::dbTechLayerCutClassRule::create(s.cut, "RECT100x50");
  cc->setWidth(50);
  cc->setLength(100);
  cc->setLengthValid(true);

  auto* table_rule = odb::dbTechLayerCutSpacingTableDefRule::create(s.cut);
  table_rule->setDefault(30);
  std::map<std::string, uint32_t> idx
      = {{"RECT100x50/SIDE", 0}, {"RECT100x50/END", 1}};
  // [SIDE][SIDE] = 60 (used for Y pitch), [END][END] = 140 (used for X pitch).
  std::vector<std::vector<std::pair<int, int>>> tbl = {
      {{60, 60}, {60, 60}},
      {{60, 60}, {140, 140}},
  };
  table_rule->setSpacingTable(tbl, idx, idx);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);

  // Via 1 at (500, 500): cut [450..550, 475..525].
  // +X obs at distance 100 (xMin = 650): violates X spacing (140) -> REMOVED.
  addTechVia(swire, rect_via, 500, 500);
  odb::dbObstruction::create(block(), s.cut, 650, 490, 700, 510);

  // Via 2 at (2000, 500): cut [1950..2050, 475..525].
  // +Y obs at distance 100 (yMin = 625): clear of Y spacing (60) -> KEPT.
  addTechVia(swire, rect_via, 2000, 500);
  odb::dbObstruction::create(block(), s.cut, 1980, 625, 2020, 660);

  // Via 3 at (3500, 500): cut [3450..3550, 475..525].
  // +Y obs at distance 50 (yMin = 575): violates Y spacing (60) -> REMOVED.
  addTechVia(swire, rect_via, 3500, 500);
  odb::dbObstruction::create(block(), s.cut, 3480, 575, 3520, 610);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(2000, 500)));
}

TEST_F(TestViaRepair, Lef58CutClassSameNetSpacingTableOverridesGeneralTable)
{
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 30);
  addCutClassMatching(s, "SQ50", 50);
  // General table asks for 150, SAMENET table asks for 80; TechViaGenerator
  // prefers SAMENET.
  addCutSpacingTableRule(s.cut, "SQ50", /*spacing=*/150, /*same_net=*/false);
  addCutSpacingTableRule(s.cut, "SQ50", /*spacing=*/80, /*same_net=*/true);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);

  // Obs at distance 60 (< 80) -> REMOVED.
  addTechVia(swire, s.via, 500, 500);
  odb::dbObstruction::create(block(), s.cut, 585, 480, 630, 520);

  // Obs at distance 100 (>= 80, < 150) -> KEPT because SAMENET (80) wins.
  addTechVia(swire, s.via, 2000, 500);
  odb::dbObstruction::create(block(), s.cut, 2125, 480, 2170, 520);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(2000, 500)));
}

TEST_F(TestViaRepair, Lef58CutClassCenterToCenterSpacingSubtractsCutWidth)
{
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 20);
  addCutClassMatching(s, "SQ50", 50);
  auto* rule = addCutSpacingTableRule(s.cut, "SQ50", /*spacing=*/150);
  // Center-to-center 150 with cut width 50 => edge-to-edge spacing 100.
  rule->setCenterToCenterValid(true);
  rule->addCenterToCenterEntry("SQ50", "SQ50");

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);

  // Edge distance 99 (< 100) -> REMOVED.
  addTechVia(swire, s.via, 500, 500);
  odb::dbObstruction::create(block(), s.cut, 624, 480, 670, 520);

  // Edge distance 100 (== 100) -> KEPT.
  addTechVia(swire, s.via, 2000, 500);
  odb::dbObstruction::create(block(), s.cut, 2125, 480, 2170, 520);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(2000, 500)));
}

// -------- Block vias (dbVia) and PDN-0226 warning --------

TEST_F(TestViaRepair, NonConflictingBlockViaPreservedWithoutWarning)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbVia* blk_via = makeBlockVia("BLK_V1", s);
  odb::dbNet* vdd = makePowerNet("VDD");
  addBlockVia(makeSWire(vdd), blk_via, 500, 500);

  odb::dbObstruction::create(block(), s.cut, 5000, 5000, 5200, 5200);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] { repair.repair(); });

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(500, 500)));
  EXPECT_THAT(log, Not(HasSubstr("PDN-0226")));
}

TEST_F(TestViaRepair, ConflictingBlockViaEmitsPdn0226WarningAndIsPreserved)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbVia* blk_via = makeBlockVia("BLK_V1", s);
  odb::dbNet* vdd = makePowerNet("VDD");
  addBlockVia(makeSWire(vdd), blk_via, 500, 500);

  odb::dbObstruction::create(block(), s.cut, 480, 480, 520, 520);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] { repair.repair(); });

  // Block via is not deleted, and PDN-0226 formats the cut layer name cleanly.
  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(500, 500)));
  EXPECT_THAT(log, HasSubstr("PDN-0226"));
  EXPECT_THAT(log, HasSubstr("v1"));
}

TEST_F(TestViaRepair,
       MixedTechAndBlockViasRemovesOnlyTechViaAndWarnsForBlockVia)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbVia* blk_via = makeBlockVia("BLK_V1", s);
  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);
  addBlockVia(swire, blk_via, 1500, 500);

  odb::dbObstruction::create(block(), s.cut, 480, 480, 520, 520);
  odb::dbObstruction::create(block(), s.cut, 1480, 480, 1520, 520);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] { repair.repair(); });

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500)));
  EXPECT_THAT(log, HasSubstr("PDN-0226"));
}

TEST_F(TestViaRepair,
       BlockViaSpacingOnlyConflictMultiCutAndWireTypeVariantsAreHandled)
{
  ViaStack s = makeBasicViaStack(/*prefix=*/"", /*cut_size=*/50);
  setCutLayerSpacing(s, 50);

  // 2x2 multi-cut block via: cuts at (+/-100, +/-100), outer cut edges +/-125.
  odb::dbVia* mv_blk = odb::dbVia::create(block(), "BLK_MV2x2");
  odb::dbBox::create(mv_blk, s.bottom, -135, -135, 135, 135);
  odb::dbBox::create(mv_blk, s.top, -135, -135, 135, 135);
  for (int dx : {-100, 100}) {
    for (int dy : {-100, 100}) {
      odb::dbBox::create(mv_blk, s.cut, dx - 25, dy - 25, dx + 25, dy + 25);
    }
  }

  // Special net with FIXED and COVER SWires (not only ROUTED).
  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* sw_fixed = odb::dbSWire::create(vdd, odb::dbWireType::FIXED);
  odb::dbSWire* sw_cover = odb::dbSWire::create(vdd, odb::dbWireType::COVER);

  // Multi-cut block via at (1000, 1000): top-right cut [1075..1125].
  // Non-overlapping obstruction at x=1160 (distance 35 < spacing 50) triggers
  // PDN-0226 and preserves the block via.
  addBlockVia(sw_fixed, mv_blk, 1000, 1000);
  odb::dbObstruction::create(block(), s.cut, 1160, 1080, 1200, 1120);

  // FIXED signal wire via at (2500, 1000) removes tech via on COVER SWire,
  // while far-away tech via on FIXED SWire survives.
  odb::dbNet* sig_fixed = odb::dbNet::create(block(), "sig_fixed");
  odb::dbWire* wire = odb::dbWire::create(sig_fixed);
  odb::dbWireEncoder enc;
  enc.begin(wire);
  enc.newPath(s.bottom, odb::dbWireType::FIXED);
  enc.addPoint(2400, 1000);
  enc.addPoint(2500, 1000);
  enc.addTechVia(s.via);
  enc.end();

  addTechVia(sw_cover, s.via, 2520, 1000);  // conflicts with FIXED sig via
  addTechVia(sw_fixed, s.via, 4000, 1000);  // clear -> KEPT

  // dbObstruction with slot/fill/system-reserved flags on cut layer:
  // ViaRepair currently treats all cut dbObstructions uniformly.
  auto* ob_slot
      = odb::dbObstruction::create(block(), s.cut, 4980, 980, 5020, 1020);
  ob_slot->setSlotObstruction();
  addTechVia(sw_fixed, s.via, 5000, 1000);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] { repair.repair(); });

  EXPECT_THAT(log, HasSubstr("PDN-0226"));
  EXPECT_THAT(
      remainingViaCenters(vdd),
      UnorderedElementsAre(odb::Point(1000, 1000), odb::Point(4000, 1000)));
}

// -------- PdnGen::repairVias entry point --------

TEST_F(TestViaRepair, PdnGenRepairViasEntryPointRemovesConflictingVia)
{
  ViaStack s = makeBasicViaStack();
  setCutLayerSpacing(s, 50);

  odb::dbNet* vdd = makePowerNet("VDD");
  odb::dbSWire* swire = makeSWire(vdd);
  addTechVia(swire, s.via, 500, 500);
  addTechVia(swire, s.via, 1500, 500);
  odb::dbObstruction::create(block(), s.cut, 480, 480, 520, 520);

  PdnGen pdngen(db_.get(), getLogger());
  pdngen.repairVias({vdd});

  EXPECT_THAT(remainingViaCenters(vdd),
              UnorderedElementsAre(odb::Point(1500, 500)));
}

// -------- End-to-end LEF parse round-trip (lefin -> ViaRepair) --------

class TestViaRepairFromLef : public tst::DbFixture
{
 protected:
  void loadLefString(const std::string& lef_text)
  {
    const std::filesystem::path lef_path
        = std::filesystem::path(::testing::TempDir())
          / "via_repair_roundtrip.lef";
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

TEST_F(TestViaRepairFromLef, ParsesLef58CutClassSpacingAndMacroCutObsAndPinVia)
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
  LAYER LEF58_CUTCLASS STRING ;
  LAYER LEF58_SPACINGTABLE STRING ;
END PROPERTYDEFINITIONS

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.05 ;
  SPACING 0.05 ;
END M1

LAYER V1
  TYPE CUT ;
  WIDTH 0.05 ;
  SPACING 0.03 ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS SQ50 WIDTH 0.05 LENGTH 0.05 ;" ;
  PROPERTY LEF58_SPACINGTABLE
    "SPACINGTABLE
       DEFAULT 0.03
       CUTCLASS SQ50
       SQ50 0.12 0.12 ;" ;
END V1

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.05 ;
  SPACING 0.05 ;
END M2

VIA VIA12 DEFAULT
  LAYER M1 ;
    RECT -0.035 -0.035 0.035 0.035 ;
  LAYER V1 ;
    RECT -0.025 -0.025 0.025 0.025 ;
  LAYER M2 ;
    RECT -0.035 -0.035 0.035 0.035 ;
END VIA12

MACRO TESTCELL
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.0 BY 1.0 ;
  PIN P
    DIRECTION INPUT ;
    PORT
      LAYER M1 ;
        RECT 0.1 0.1 0.2 0.2 ;
      VIA 0.8 0.8 VIA12 ;
    END
  END P
  OBS
    LAYER V1 ;
      RECT 0.4 0.4 0.46 0.46 ;
  END
END TESTCELL

END LIBRARY
)";

  loadLefString(lef);

  odb::dbTech* tech = db_->getTech();
  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbTechVia* via12 = tech->findVia("VIA12");
  ASSERT_NE(via12, nullptr);

  odb::dbMaster* master = db_->findMaster("TESTCELL");
  ASSERT_NE(master, nullptr);
  odb::dbInst* inst = odb::dbInst::create(block, master, "u1");
  inst->setLocation(1000, 1000);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbNet* vdd = odb::dbNet::create(block, "VDD");
  vdd->setSigType(odb::dbSigType::POWER);
  vdd->setSpecial();
  odb::dbSWire* swire = odb::dbSWire::create(vdd, odb::dbWireType::ROUTED);

  // 1) Near macro cut OBS [1400..1460]: placed at x=1560 (cut [1535..1585]),
  //    distance = 1535 - 1460 = 75 (clear of plain 30, violates LEF58 120) ->
  //    REMOVED.
  odb::dbSBox::create(swire, via12, 1560, 1430, odb::dbWireShapeType::STRIPE);
  // 2) Overlapping macro PIN VIA at (1800, 1800) -> REMOVED.
  odb::dbSBox::create(swire, via12, 1800, 1800, odb::dbWireShapeType::STRIPE);
  // 3) Clear of both OBS and PIN VIA -> KEPT.
  odb::dbSBox::create(swire, via12, 2500, 2500, odb::dbWireShapeType::STRIPE);

  ViaRepair repair(getLogger(), {vdd});
  repair.repair();

  std::vector<odb::Point> remaining;
  for (auto* sbox : swire->getWires()) {
    if (sbox->isVia()) {
      remaining.push_back(sbox->getViaXY());
    }
  }
  EXPECT_THAT(remaining, UnorderedElementsAre(odb::Point(2500, 2500)));
}

// Regression test for via_repair.cpp:147: when a cut layer has spacing == 0,
// bloating a block via cut box must not pass -1 (which shrinks/inverts small
// cuts). An overlapping cut blockage must still detect the block via and emit
// PDN-0226.
TEST_F(TestViaRepair, BlockViaWithZeroCutSpacingDoesNotInvertObstruction)
{
  const ViaStack s = makeBasicViaStack();
  ASSERT_EQ(s.cut->getSpacing(), 0);

  odb::dbNet* vdd = odb::dbNet::create(block(), "VDD_ZERO_SPC");
  vdd->setSigType(odb::dbSigType::POWER);
  vdd->setSpecial();
  odb::dbSWire* swire = odb::dbSWire::create(vdd, odb::dbWireType::ROUTED);

  // Tiny 2x2 cut block via: bloat(-1) would invert it to a 0x0 degenerate rect!
  odb::dbVia* bvia = odb::dbVia::create(block(), "BV_TINY_ZERO");
  odb::dbBox::create(bvia, s.bottom, -10, -10, 10, 10);
  odb::dbBox::create(bvia, s.cut, -1, -1, 1, 1);
  odb::dbBox::create(bvia, s.top, -10, -10, 10, 10);
  odb::dbSBox::create(swire, bvia, 1000, 1000, odb::dbWireShapeType::STRIPE);

  odb::dbObstruction::create(block(), s.cut, 999, 999, 1001, 1001);

  ViaRepair repair(getLogger(), {vdd});
  const std::string log = captureLog([&] { repair.repair(); });
  EXPECT_THAT(log, HasSubstr("PDN-0226"));
}

}  // namespace
}  // namespace pdn
