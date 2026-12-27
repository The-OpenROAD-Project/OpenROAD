// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for PdnGen: domains, power cells, grid creation/lookup/dummy/
// replacement/existing/bump grids, ring/followpin/strap/connect builders,
// buildGrids + trimShapes + cleanupVias, checkSetup/checkDesign, writeToDb +
// ripUp + repairVias + createSrouteWires, and UPF import (valid + all error
// paths).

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
#include "rings.h"
#include "shape.h"
#include "spdlog/sinks/ostream_sink.h"
#include "straps.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"

namespace pdn {
namespace {

using ::testing::HasSubstr;

class TestPdnGenSuite : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    // 5 routing layers: M1(H), M2(V), M3(H), M4(V), M5(H)
    stack_ = makeRoutingStack(5, /*min_width=*/100);
    for (int i = 0; i < 4; ++i) {
      stack_.cuts[i]->setSpacing(50);
      vias_.push_back(tst::addVia(tech(),
                                  ("TV" + std::to_string(i + 1)).c_str(),
                                  stack_.routing[i],
                                  stack_.cuts[i],
                                  stack_.routing[i + 1],
                                  /*cut_size=*/50,
                                  /*enclosure=*/10));
      auto* rule = odb::dbTechViaGenerateRule::create(
          tech(), ("VR" + std::to_string(i + 1)).c_str(), true);
      auto* r_lo
          = odb::dbTechViaLayerRule::create(tech(), rule, stack_.routing[i]);
      r_lo->setEnclosure(10, 10);
      auto* r_cut
          = odb::dbTechViaLayerRule::create(tech(), rule, stack_.cuts[i]);
      r_cut->setRect(odb::Rect(-25, -25, 25, 25));
      r_cut->setSpacing(100, 100);
      auto* r_hi = odb::dbTechViaLayerRule::create(
          tech(), rule, stack_.routing[i + 1]);
      r_hi->setEnclosure(10, 10);
      gen_rules_.push_back(rule);
    }
    for (auto* r : stack_.routing) {
      r->setSpacing(100);
    }

    block()->setDieArea(odb::Rect(0, 0, 20000, 20000));
    block()->setCoreArea(odb::Rect(2000, 2000, 18000, 18000));

    vdd_ = makeSpecialNet("VDD", odb::dbSigType::POWER);
    vss_ = makeSpecialNet("VSS", odb::dbSigType::GROUND);

    site_ = odb::dbSite::create(lib(), "core_site");
    site_->setWidth(100);
    site_->setHeight(1000);
    site_->setClass(odb::dbSiteClass::CORE);
    for (int i = 0; i < 16; ++i) {
      odb::dbRow::create(
          block(),
          ("row_" + std::to_string(i)).c_str(),
          site_,
          2000,
          2000 + i * 1000,
          (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
          odb::dbRowDir::HORIZONTAL,
          160,
          100);
    }

    for (int i = 0; i < 5; ++i) {
      auto* tg = odb::dbTrackGrid::create(block(), stack_.routing[i]);
      if (i % 2 == 0) {
        tg->addGridPatternY(0, 200, 100);
      } else {
        tg->addGridPatternX(0, 200, 100);
      }
    }

    pdn_ = std::make_unique<PdnGen>(db_.get(), getLogger());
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

  struct SwitchMasterParts
  {
    odb::dbMaster* master;
    odb::dbMTerm* ctrl;
    odb::dbMTerm* ack;
    odb::dbMTerm* vdd_sw;
    odb::dbMTerm* vdd_ao;
    odb::dbMTerm* gnd;
  };

  SwitchMasterParts makeSwitchMaster(const char* name,
                                     bool include_ground = true)
  {
    auto* master = odb::dbMaster::create(lib(), name);
    master->setType(odb::dbMasterType::CORE);
    master->setWidth(400);
    master->setHeight(1000);
    master->setSite(site_);
    auto add_term = [&](const char* tname,
                        odb::dbIoType io,
                        odb::dbSigType sig,
                        odb::dbTechLayer* layer,
                        const odb::Rect& r) {
      auto* mt = odb::dbMTerm::create(master, tname, io, sig);
      auto* mp = odb::dbMPin::create(mt);
      odb::dbBox::create(mp, layer, r.xMin(), r.yMin(), r.xMax(), r.yMax());
      return mt;
    };
    auto* ctrl = add_term("SLEEP",
                          odb::dbIoType::INPUT,
                          odb::dbSigType::SIGNAL,
                          m(1),
                          {50, 200, 150, 400});
    auto* ack = add_term("SLEEP_OUT",
                         odb::dbIoType::OUTPUT,
                         odb::dbSigType::SIGNAL,
                         m(1),
                         {250, 200, 350, 400});
    auto* vdd_sw = add_term("VDD_SW",
                            odb::dbIoType::INOUT,
                            odb::dbSigType::POWER,
                            m(1),
                            {0, 950, 400, 1050});
    auto* vdd_ao = add_term("VDD_AO",
                            odb::dbIoType::INOUT,
                            odb::dbSigType::POWER,
                            m(2),
                            {100, 100, 300, 900});
    odb::dbMTerm* gnd = nullptr;
    if (include_ground) {
      gnd = add_term("VSS",
                     odb::dbIoType::INOUT,
                     odb::dbSigType::GROUND,
                     m(1),
                     {0, -50, 400, 50});
    }
    master->setFrozen();
    return {
        .master = master,
        .ctrl = ctrl,
        .ack = ack,
        .vdd_sw = vdd_sw,
        .vdd_ao = vdd_ao,
        .gnd = gnd,
    };
  }

  odb::dbInst* makeBlockInst(const char* master_name,
                             const char* inst_name,
                             int x,
                             int y,
                             int w,
                             int h,
                             bool with_supply_pins = true,
                             odb::dbPlacementStatus status
                             = odb::dbPlacementStatus::FIRM)
  {
    odb::dbMaster* master = lib()->findMaster(master_name);
    if (master == nullptr) {
      master = odb::dbMaster::create(lib(), master_name);
      master->setType(odb::dbMasterType::BLOCK);
      master->setWidth(w);
      master->setHeight(h);
      if (with_supply_pins) {
        for (auto [pname, sig] :
             std::vector<std::pair<const char*, odb::dbSigType>>{
                 {"VDD", odb::dbSigType::POWER},
                 {"VSS", odb::dbSigType::GROUND},
             }) {
          auto* mt
              = odb::dbMTerm::create(master, pname, odb::dbIoType::INOUT, sig);
          auto* mp = odb::dbMPin::create(mt);
          odb::dbBox::create(mp, m(3), 0, 0, w, h);
        }
      }
      master->setFrozen();
    }
    auto* inst = odb::dbInst::create(block(), master, inst_name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(status);
    if (with_supply_pins) {
      inst->findITerm("VDD")->connect(vdd_);
      inst->findITerm("VSS")->connect(vss_);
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
  std::vector<odb::dbTechViaGenerateRule*> gen_rules_;
  odb::dbNet* vdd_ = nullptr;
  odb::dbNet* vss_ = nullptr;
  odb::dbNet* vdd_sw_ = nullptr;
  odb::dbSite* site_ = nullptr;
  std::unique_ptr<PdnGen> pdn_;
};

// ---------------------------------------------------------------------------
// 1. Domains, PowerCells, reset, report
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, DomainsPowerCellsResetAndReport)
{
  // ensureCoreDomain via findDomain("") when no domains exist yet.
  VoltageDomain* core = pdn_->findDomain("");
  ASSERT_NE(core, nullptr);
  EXPECT_EQ(core->getName(), "Core");
  EXPECT_EQ(pdn_->findDomain("Core"), core);
  EXPECT_EQ(pdn_->findDomain("NonExistent"), nullptr);
  EXPECT_EQ(pdn_->getDomains().size(), 1);

  // Replacing core domain warns PDN-0183.
  vdd_sw_ = makeSpecialNet("VDD_SW", odb::dbSigType::POWER);
  const std::string replace_log
      = captureLog([&] { pdn_->setCoreDomain(vdd_, vdd_sw_, vss_, {}); });
  EXPECT_THAT(replace_log, HasSubstr("PDN-0183"));
  EXPECT_EQ(pdn_->findDomain("Core")->getSwitchedPower(), vdd_sw_);

  // makeRegionVoltageDomain: null region -> PDN-0229.
  EXPECT_LOGGER_ERROR(
      pdn_->makeRegionVoltageDomain("R1", vdd_, nullptr, vss_, {}, nullptr),
      "PDN-0229");

  auto* reg = odb::dbRegion::create(block(), "reg_1");
  odb::dbBox::create(reg, 4000, 4000, 10000, 10000);
  pdn_->makeRegionVoltageDomain("R1", vdd_, vdd_sw_, vss_, {}, reg);
  EXPECT_EQ(pdn_->getDomains().size(), 2);
  EXPECT_EQ(pdn_->findDomain("R1")->getRegion(), reg);
  EXPECT_EQ(pdn_->findDomain(""), pdn_->findDomain("R1"));  // last domain

  // Duplicate region domain name -> PDN-0184.
  EXPECT_LOGGER_ERROR(
      pdn_->makeRegionVoltageDomain("R1", vdd_, nullptr, vss_, {}, reg),
      "PDN-0184");

  // Switched power cells: create, find, duplicate -> PDN-0196.
  EXPECT_EQ(pdn_->findSwitchedPowerCell("SW_CELL"), nullptr);
  auto sw = makeSwitchMaster("SW_CELL");
  pdn_->makeSwitchedPowerCell(
      sw.master, sw.ctrl, sw.ack, sw.vdd_sw, sw.vdd_ao, sw.gnd);
  ASSERT_NE(pdn_->findSwitchedPowerCell("SW_CELL"), nullptr);
  EXPECT_EQ(pdn_->getSwitchedPowerCells().size(), 1);
  EXPECT_LOGGER_ERROR(
      pdn_->makeSwitchedPowerCell(
          sw.master, sw.ctrl, sw.ack, sw.vdd_sw, sw.vdd_ao, sw.gnd),
      "PDN-0196");

  // report() outputs power cells and domains.
  const std::string rep = captureLog([&] { pdn_->report(); });
  EXPECT_THAT(rep, HasSubstr("SW_CELL"));
  EXPECT_THAT(rep, HasSubstr("Core"));
  EXPECT_THAT(rep, HasSubstr("R1"));

  // reset() clears core and region domains (leaving power cells intact).
  pdn_->reset();
  EXPECT_TRUE(pdn_->getDomains().empty());
  EXPECT_EQ(pdn_->getSwitchedPowerCells().size(), 1);
}

// ---------------------------------------------------------------------------
// 2. Grid creation, findGrid, dummy/instance/bump/existing grids
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, GridsFindDummyInstanceReplaceBumpAndExisting)
{
  // Empty grid queries.
  EXPECT_TRUE(pdn_->findGrid("", /*error=*/false).empty());
  EXPECT_LOGGER_ERROR(pdn_->findGrid("", /*error=*/true), "PDN-0216");
  EXPECT_LOGGER_ERROR(pdn_->findGrid("nope", /*error=*/true), "PDN-0217");

  // makeExistingGrid auto-ensures core domain when none exists yet.
  pdn_->makeExistingGrid("existing_g", {m(1)});
  ASSERT_EQ(pdn_->findGrid("existing_g").size(), 1);
  EXPECT_EQ(pdn_->findGrid("existing_g")[0]->type(), Grid::kExisting);
  EXPECT_EQ(pdn_->findGrid("").size(), 1);

  VoltageDomain* core = pdn_->findDomain("Core");
  auto sw = makeSwitchMaster("SW_GRID");
  pdn_->makeSwitchedPowerCell(
      sw.master, sw.ctrl, sw.ack, sw.vdd_sw, sw.vdd_ao, sw.gnd);
  PowerCell* pcell = pdn_->findSwitchedPowerCell("SW_GRID");
  auto* ctrl_net = odb::dbNet::create(block(), "sleep_ctrl");

  // CoreGrid with switched power cell + pad_pin_layers.
  pdn_->makeCoreGrid(core,
                     "core_g",
                     StartsWith::kPower,
                     {m(5)},
                     {m(4)},
                     pcell,
                     ctrl_net,
                     "STAR",
                     {m(2)});
  ASSERT_EQ(pdn_->findGrid("core_g").size(), 1);
  EXPECT_EQ(pdn_->findGrid("core_g")[0]->type(), Grid::kCore);

  // DummyInstanceGrid: included when exclude_dummy=false, excluded when true,
  // and removed by removeDummyInstanceGrid.
  pdn_->makeDummyInstanceGrid(core, "dummy_g");
  EXPECT_EQ(pdn_->getGrids(/*exclude_dummy=*/false).size(), 3);
  EXPECT_EQ(pdn_->getGrids(/*exclude_dummy=*/true).size(), 2);
  pdn_->removeDummyInstanceGrid("dummy_g");
  EXPECT_EQ(pdn_->getGrids(/*exclude_dummy=*/false).size(), 2);

  // InstanceGrid: default (replaceable) -> replaced by explicit -> default
  // ignored
  // -> second explicit warns PDN-0182.
  auto* mac = makeBlockInst("MAC_A", "u_mac_a", 4000, 4000, 3000, 3000);
  pdn_->makeInstanceGrid(core,
                         "default_mac",
                         StartsWith::kPower,
                         mac,
                         {100, 100, 100, 100},
                         /*pg_pins_to_boundary=*/true,
                         /*default_grid=*/true,
                         {m(2)},
                         /*is_bump=*/false);
  ASSERT_EQ(pdn_->findGrid("default_mac").size(), 1);
  EXPECT_EQ(pdn_->findGrid("default_mac")[0]->type(), Grid::kInstance);
  EXPECT_EQ(pdn_->findGrid("default_mac")[0]->getGridArea(),
            odb::Rect(3900, 3900, 7100, 7100));
  // Look up by long name ("default_mac - u_mac_a").
  EXPECT_EQ(pdn_->findGrid("default_mac - u_mac_a").size(), 1);

  // Replace replaceable default grid with a non-default grid.
  pdn_->makeInstanceGrid(core,
                         "explicit_mac",
                         StartsWith::kGround,
                         mac,
                         {0, 0, 0, 0},
                         false,
                         /*default_grid=*/false,
                         {},
                         false);
  EXPECT_TRUE(pdn_->findGrid("default_mac").empty());
  ASSERT_EQ(pdn_->findGrid("explicit_mac").size(), 1);
  EXPECT_EQ(pdn_->findGrid("explicit_mac")[0]->getGridArea(),
            odb::Rect(4000, 4000, 7000, 7000));

  // Another default grid on the same instance is silently ignored.
  pdn_->makeInstanceGrid(core,
                         "ignored_default",
                         StartsWith::kPower,
                         mac,
                         {0, 0, 0, 0},
                         false,
                         /*default_grid=*/true,
                         {},
                         false);
  EXPECT_TRUE(pdn_->findGrid("ignored_default").empty());

  // Another explicit grid on the same instance warns PDN-0182 and is ignored.
  const std::string dup_log = captureLog([&] {
    pdn_->makeInstanceGrid(core,
                           "dup_explicit",
                           StartsWith::kPower,
                           mac,
                           {0, 0, 0, 0},
                           false,
                           /*default_grid=*/false,
                           {},
                           false);
  });
  EXPECT_THAT(dup_log, HasSubstr("PDN-0182"));
  EXPECT_TRUE(pdn_->findGrid("dup_explicit").empty());

  // Invalid instance grid (no supply pins) is silently skipped.
  auto* empty_mac = makeBlockInst(
      "MAC_EMPTY", "u_mac_empty", 10000, 4000, 2000, 2000, false);
  pdn_->makeInstanceGrid(core,
                         "invalid_mac",
                         StartsWith::kPower,
                         empty_mac,
                         {0, 0, 0, 0},
                         false,
                         false,
                         {},
                         false);
  EXPECT_TRUE(pdn_->findGrid("invalid_mac").empty());

  // BumpGrid (is_bump = true) with COVER_BUMP master.
  odb::dbMaster* bump_m = odb::dbMaster::create(lib(), "BUMP_M");
  bump_m->setType(odb::dbMasterType::COVER_BUMP);
  bump_m->setWidth(500);
  bump_m->setHeight(500);
  auto* bmt = odb::dbMTerm::create(
      bump_m, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(bmt), m(5), 0, 0, 500, 500);
  bump_m->setFrozen();
  auto* bump_i = odb::dbInst::create(block(), bump_m, "u_bump");
  bump_i->setLocation(12000, 12000);
  bump_i->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  bump_i->findITerm("VDD")->connect(vdd_);
  pdn_->makeInstanceGrid(core,
                         "bump_g",
                         StartsWith::kPower,
                         bump_i,
                         {0, 0, 0, 0},
                         false,
                         false,
                         {},
                         /*is_bump=*/true);
  ASSERT_EQ(pdn_->findGrid("bump_g").size(), 1);
  EXPECT_NE(dynamic_cast<BumpGrid*>(pdn_->findGrid("bump_g")[0]), nullptr);
}

// ---------------------------------------------------------------------------
// 3. Make shapes/connect, checkSetup, buildGrids, trimShapes, writeToDb, ripUp
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, BuildTrimCheckSetupWriteToDbRipUpRepairAndSRoute)
{
  // Place a pad cell on WEST so pad_offset & pad_pin_layers in makeRing work,
  // and so createSrouteWires has a pad to route to.
  odb::dbMaster* pad_m = odb::dbMaster::create(lib(), "PAD_W");
  pad_m->setType(odb::dbMasterType::PAD_POWER);
  pad_m->setWidth(1000);
  pad_m->setHeight(2000);
  auto* pmt = odb::dbMTerm::create(
      pad_m, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(odb::dbMPin::create(pmt), m(3), 200, 400, 1000, 1600);
  pad_m->setFrozen();
  auto* pad_i = odb::dbInst::create(block(), pad_m, "u_pad_w");
  pad_i->setLocation(0, 8000);
  pad_i->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  pad_i->findITerm("VDD")->connect(vdd_);

  // Set min-area on M3 (H) and M4 (V) so trimShapes exercises adjustToMinArea.
  m(3)->setArea(2000000);  // 2 um^2 = 2,000,000 dbu^2
  m(4)->setArea(2000000);

  // Add a secondary net with no shapes to trigger PDN-0213 and unused bterm
  // cleanup.
  auto* vdd_sec = makeSpecialNet("VDD_UNUSED", odb::dbSigType::POWER);
  pdn_->setCoreDomain(vdd_, nullptr, vss_, {vdd_sec});
  VoltageDomain* core = pdn_->findDomain("Core");

  // Also add an ExistingGrid so trimShapes exercises its kExisting skip.
  pdn_->makeExistingGrid("existing", {});

  pdn_->makeCoreGrid(core,
                     "core",
                     StartsWith::kPower,
                     {m(5)},
                     {m(5)},
                     nullptr,
                     nullptr,
                     "",
                     {});
  Grid* cg = pdn_->findGrid("core")[0];

  pdn_->makeRing(cg,
                 m(3),
                 400,
                 200,
                 m(4),
                 400,
                 200,
                 StartsWith::kPower,
                 {300, 300, 300, 300},
                 {100, 100, 100, 100},
                 /*extend=*/true,
                 /*pad_pin_layers=*/{m(3)},
                 /*nets=*/{vdd_, vss_},
                 /*allow_out_of_die=*/true);
  pdn_->makeFollowpin(
      cg, m(1), 100, ExtensionMode::kRings, /*extend_distance=*/0);
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  4000,
                  500,
                  /*number_of_straps=*/0,
                  /*snap=*/true,
                  StartsWith::kGround,
                  ExtensionMode::kRings,
                  {vdd_, vss_},
                  /*allow_out_of_core=*/false,
                  StrapOffsetType::kFirst,
                  /*extend_distance=*/0);
  pdn_->makeStrap(cg,
                  m(3),
                  200,
                  200,
                  6000,
                  1000,
                  0,
                  false,
                  StartsWith::kGrid,
                  ExtensionMode::kRings,
                  {vdd_, vss_},
                  false);
  pdn_->makeStrap(cg,
                  m(4),
                  200,
                  200,
                  6000,
                  1000,
                  0,
                  false,
                  StartsWith::kGrid,
                  ExtensionMode::kRings,
                  {vdd_, vss_},
                  false);
  pdn_->makeStrap(cg,
                  m(5),
                  400,
                  200,
                  6000,
                  1000,
                  0,
                  false,
                  StartsWith::kGrid,
                  ExtensionMode::kCore,
                  {vdd_, vss_},
                  false);

  odb::PtrMap<odb::dbTechLayer, std::pair<int, bool>> split_cuts;
  split_cuts[v(1)] = {500, false};
  pdn_->makeConnect(cg,
                    m(1),
                    m(2),
                    0,
                    0,
                    {gen_rules_[0]},
                    {vias_[0]},
                    /*max_rows=*/2,
                    /*max_columns=*/2,
                    /*ongrid=*/{m(1)},
                    /*min_width_layers=*/{m(1)},
                    split_cuts,
                    /*dont_use_vias=*/"NONEXISTENT_VIA");
  pdn_->makeConnect(
      cg, m(2), m(3), 0, 0, {}, {vias_[1]}, 1, 1, {}, {}, {}, "VR2");
  pdn_->makeConnect(cg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(4), m(5), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  // Filter out the fixed tech via TV1 on M1-M2 while leaving the VR1 generate
  // rule active, so every M1-M2 via must be a generated block via, never TV1.
  pdn_->filterVias("TV1");
  pdn_->setAllowRepairChannels(true);

  // checkDesign warnings/errors:
  // 1) Fixed instance with unconnected supply pin -> PDN-0189 warn.
  auto* unconn_inst
      = makeBlockInst("MAC_UNCONN", "u_unconn", 5000, 5000, 1000, 1000, true);
  unconn_inst->findITerm("VSS")->disconnect();
  // 2) Unplaced BLOCK macro -> PDN-0234 warn + PDN-0235 error.
  auto* unplaced_mac = makeBlockInst("MAC_UNPL",
                                     "u_unpl",
                                     0,
                                     0,
                                     1000,
                                     1000,
                                     true,
                                     odb::dbPlacementStatus::UNPLACED);
  EXPECT_LOGGER_ERROR(pdn_->checkSetup(), "PDN-0235");

  // Fix macro placement and connect pin -> checkSetup passes!
  odb::dbInst::destroy(unplaced_mac);
  unconn_inst->findITerm("VSS")->connect(vss_);
  odb::dbInst::destroy(unconn_inst);
  EXPECT_NO_THROW(pdn_->checkSetup());

  // Build + trim!
  pdn_->buildGrids(/*trim=*/true);
  EXPECT_TRUE(cg->hasShapes());
  EXPECT_TRUE(cg->hasVias());

  // Test writeToDb error PDN-0214: BTerm named "VDD" owned by another net.
  auto* other_net = odb::dbNet::create(block(), "OTHER_NET");
  auto* bad_bterm = odb::dbBTerm::create(other_net, "VDD");
  EXPECT_LOGGER_ERROR(pdn_->writeToDb(/*add_pins=*/true), "PDN-0214");
  odb::dbBTerm::destroy(bad_bterm);
  odb::dbNet::destroy(other_net);

  // Pre-create a BTerm on VSS with a different name (fallback to get1stBTerm())
  // and both a fixed and non-fixed BPin (fixed preserved, non-fixed removed).
  auto* vss_bt = odb::dbBTerm::create(vss_, "VSS_ALT");
  auto* fixed_bp = odb::dbBPin::create(vss_bt);
  odb::dbBox::create(fixed_bp, m(5), 2000, 2000, 2400, 2400);
  fixed_bp->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  auto* placed_bp = odb::dbBPin::create(vss_bt);
  odb::dbBox::create(placed_bp, m(5), 3000, 3000, 3400, 3400);
  placed_bp->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Pre-create a stale "PDN" marker category so writeToDb destroys it.
  odb::dbMarkerCategory::create(block(), "PDN");

  const auto report_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_failed_vias.rpt";
  const std::string write_log = captureLog(
      [&] { pdn_->writeToDb(/*add_pins=*/true, report_path.string()); });
  EXPECT_THAT(write_log, HasSubstr("PDN-0213"));  // VDD_UNUSED has no shapes
  EXPECT_EQ(block()->findBTerm("VDD_UNUSED"), nullptr);
  EXPECT_FALSE(vdd_->getSWires().empty());
  EXPECT_FALSE(vss_->getSWires().empty());

  // Verify fixed_bp survived writeToDb while placed_bp was destroyed, and new
  // M5 pin boxes were appended onto vss_bt's surviving BPin.
  bool saw_fixed_bp = false;
  bool saw_placed_bp = false;
  int vss_bpin_box_count = 0;
  EXPECT_EQ(vss_bt->getBPins().size(), 1);
  for (auto* bp : vss_bt->getBPins()) {
    for (auto* box : bp->getBoxes()) {
      ++vss_bpin_box_count;
      if (box->getBox() == odb::Rect(2000, 2000, 2400, 2400)) {
        saw_fixed_bp = true;
      }
      if (box->getBox() == odb::Rect(3000, 3000, 3400, 3400)) {
        saw_placed_bp = true;
      }
    }
  }
  EXPECT_TRUE(saw_fixed_bp);
  EXPECT_FALSE(saw_placed_bp);
  EXPECT_GT(vss_bpin_box_count, 1);

  // Verify filterVias("TV1") prevented any TV1 tech via from being written,
  // while generated block vias (M1-M2) and TV2 tech vias (M2-M3) WERE written.
  int tv1_vias = 0;
  int block_vias = 0;
  int vdd_vias_before = 0;
  odb::dbTechLayer* obs_cut_layer = nullptr;
  odb::Rect obs_via_rect;
  for (odb::dbNet* net : {vdd_, vss_}) {
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (!box->isVia()) {
          continue;
        }
        if (net == vdd_) {
          ++vdd_vias_before;
        }
        if (box->getTechVia() == vias_[0]) {
          ++tv1_vias;
        }
        if (box->getBlockVia() != nullptr) {
          ++block_vias;
        }
        if (net == vdd_ && obs_cut_layer == nullptr
            && box->getTechVia() != nullptr) {
          // Pick a written VDD tech via (ViaRepair repairs tech vias) to
          // obstruct for repairVias.
          const odb::Point origin = box->getViaXY();
          for (auto* vb : box->getTechVia()->getBoxes()) {
            if (vb->getTechLayer()->getType() == odb::dbTechLayerType::CUT) {
              obs_cut_layer = vb->getTechLayer();
              obs_via_rect = vb->getBox();
              obs_via_rect.moveDelta(origin.x(), origin.y());
              break;
            }
          }
        }
      }
    }
  }
  EXPECT_EQ(tv1_vias, 0);
  EXPECT_GT(block_vias, 0);
  ASSERT_NE(obs_cut_layer, nullptr);
  ASSERT_GT(vdd_vias_before, 0);

  // Place a cut-layer dbObstruction right on the chosen VDD via and verify
  // PdnGen::repairVias actually removes the conflicting via!
  odb::dbObstruction::create(block(),
                             obs_cut_layer,
                             obs_via_rect.xMin(),
                             obs_via_rect.yMin(),
                             obs_via_rect.xMax(),
                             obs_via_rect.yMax());
  pdn_->repairVias({vdd_, vss_});
  int vdd_vias_after = 0;
  for (auto* sw : vdd_->getSWires()) {
    for (auto* box : sw->getWires()) {
      if (box->isVia()) {
        ++vdd_vias_after;
      }
    }
  }
  EXPECT_LT(vdd_vias_after, vdd_vias_before);

  // createSrouteWires through PdnGen (delegates to SRoute).
  odb::dbNet::create(block(), "VIN");
  EXPECT_NO_THROW(pdn_->createSrouteWires(
      "VIN", "VDD", m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {200, 200}, {100}, {}));

  // ripUp(vdd_) removes VDD's swires and matching bpins while preserving VSS,
  // then ripUp(nullptr) rips up everything.
  pdn_->ripUp(vdd_);
  EXPECT_TRUE(vdd_->getSWires().empty());
  EXPECT_FALSE(vss_->getSWires().empty());
  pdn_->ripUp(nullptr);
  EXPECT_TRUE(vss_->getSWires().empty());

  // Debug renderer off/redraw no-ops when null.
  pdn_->setDebugRenderer(false);
  pdn_->rendererRedraw();

  // buildGrids with an empty grid (no shapes or vias) -> PDN-0232 warn +
  // PDN-0233 error.
  pdn_->reset();
  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  pdn_->makeCoreGrid(pdn_->findDomain("Core"),
                     "empty_g",
                     StartsWith::kPower,
                     {},
                     {},
                     nullptr,
                     nullptr,
                     "",
                     {});
  EXPECT_LOGGER_ERROR(pdn_->buildGrids(false), "PDN-0233");
}

// ---------------------------------------------------------------------------
// 4. UPF import: core + region domains, valid switch (with & without ack),
//    and every UPF error path (PDN-0199/0201..0210/0236..0238)
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, ImportUpfValidAndAllErrors)
{
  vdd_sw_ = makeSpecialNet("VDD_SW", odb::dbSigType::POWER);
  auto* ctrl_net = odb::dbNet::create(block(), "upf_ctrl");
  auto sw_ok = makeSwitchMaster("UPF_SW_OK", /*include_ground=*/true);
  auto sw_nognd = makeSwitchMaster("UPF_SW_NOGND", /*include_ground=*/false);

  // Create top (core) UPF domain with a single power switch.
  auto* top_pd = odb::dbPowerDomain::create(block(), "PD_TOP");
  top_pd->setTop(true);

  // 1) Empty port map -> PDN-0204.
  auto* ps = odb::dbPowerSwitch::create(block(), "PS_MAIN");
  ps->setLibCell(sw_ok.master);
  top_pd->addPowerSwitch(ps);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0204");

  // 2) Missing control port -> PDN-0205.
  ps->addPortMap("OTHER", sw_ok.vdd_ao);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0205");

  // 3) Missing always-on input supply port -> PDN-0206.
  ps->addControlPort("CTRL_P", "");
  ps->addPortMap("CTRL_P", sw_ok.ctrl);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0206");

  // 4) Missing switched output supply port -> PDN-0207.
  ps->addInSupplyPort("IN_P", "VDD");
  ps->addPortMap("IN_P", sw_ok.vdd_ao);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0207");

  // 5) Master missing ground pin -> PDN-0208.
  ps->setOutSupplyPort("OUT_P", "NO_SUCH_NET");
  ps->addPortMap("OUT_P", sw_ok.vdd_sw);
  ps->setLibCell(sw_nognd.master);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0208");

  // 6) Switched net not found in block -> PDN-0238.
  ps->setLibCell(sw_ok.master);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0238");

  // 7) Fix output supply net to VDD_SW (note: NO acknowledge port added ->
  //    pins our empty-ack_port guard in PdnGen::importUPF!).
  ps->setOutSupplyPort("OUT_P", "VDD_SW");

  // Specifying switched_power with UPF -> PDN-0210.
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, vdd_sw_, vss_, {}), "PDN-0210");

  // Valid setCoreDomain with UPF (creates UPF_SW_OK PowerCell automatically).
  pdn_->reset();
  EXPECT_NO_THROW(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}));
  ASSERT_NE(pdn_->findSwitchedPowerCell("UPF_SW_OK"), nullptr);
  EXPECT_EQ(pdn_->findDomain("Core")->getSwitchedPower(), vdd_sw_);

  // Calling setCoreDomain again when UPF_SW_OK already exists warns PDN-0209.
  const std::string dup_sw_log
      = captureLog([&] { pdn_->setCoreDomain(vdd_, nullptr, vss_, {}); });
  EXPECT_THAT(dup_sw_log, HasSubstr("PDN-0209"));

  // 8) makeCoreGrid with UPF: empty control_net -> PDN-0236.
  VoltageDomain* core = pdn_->findDomain("Core");
  EXPECT_LOGGER_ERROR(
      pdn_->makeCoreGrid(
          core, "g_err1", StartsWith::kPower, {}, {}, nullptr, nullptr, "", {}),
      "PDN-0236");

  // 9) Nonexistent control_net -> PDN-0237 (use setTop(false) on old top_pd).
  top_pd->setTop(false);
  auto* top_pd2 = odb::dbPowerDomain::create(block(), "PD_TOP2");
  top_pd2->setTop(true);
  auto* ps_bad_ctrl = odb::dbPowerSwitch::create(block(), "PS_BAD_CTRL");
  ps_bad_ctrl->setLibCell(sw_ok.master);
  ps_bad_ctrl->addControlPort("CTRL_P", "MISSING_CTRL");
  ps_bad_ctrl->addInSupplyPort("IN_P", "VDD");
  ps_bad_ctrl->setOutSupplyPort("OUT_P", "VDD_SW");
  ps_bad_ctrl->addAcknowledgePort("ACK_P", "ack_net", "");
  ps_bad_ctrl->addPortMap("CTRL_P", sw_ok.ctrl);
  ps_bad_ctrl->addPortMap("IN_P", sw_ok.vdd_ao);
  ps_bad_ctrl->addPortMap("OUT_P", sw_ok.vdd_sw);
  ps_bad_ctrl->addPortMap("ACK_P", sw_ok.ack);
  top_pd2->addPowerSwitch(ps_bad_ctrl);
  EXPECT_LOGGER_ERROR(
      pdn_->makeCoreGrid(
          core, "g_err2", StartsWith::kPower, {}, {}, nullptr, nullptr, "", {}),
      "PDN-0237");

  // 10) Valid control_net -> makeCoreGrid with explicit powercell -> PDN-0201;
  //     with explicit powercontrol -> PDN-0202; with neither -> succeeds!
  top_pd2->setTop(false);
  auto* top_pd3 = odb::dbPowerDomain::create(block(), "PD_TOP3");
  top_pd3->setTop(true);
  auto* ps_ok = odb::dbPowerSwitch::create(block(), "PS_OK");
  ps_ok->setLibCell(sw_ok.master);
  ps_ok->addControlPort("CTRL_P", "upf_ctrl");
  ps_ok->addInSupplyPort("IN_P", "VDD");
  ps_ok->setOutSupplyPort("OUT_P", "VDD_SW");
  ps_ok->addAcknowledgePort("ACK_P", "ack_net", "");
  ps_ok->addPortMap("CTRL_P", sw_ok.ctrl);
  ps_ok->addPortMap("IN_P", sw_ok.vdd_ao);
  ps_ok->addPortMap("OUT_P", sw_ok.vdd_sw);
  ps_ok->addPortMap("ACK_P", sw_ok.ack);
  top_pd3->addPowerSwitch(ps_ok);

  PowerCell* pcell = pdn_->findSwitchedPowerCell("UPF_SW_OK");
  // UPF_SW_OK was registered without an acknowledge pin -> use "STAR".
  EXPECT_LOGGER_ERROR(pdn_->makeCoreGrid(core,
                                         "g_err3",
                                         StartsWith::kPower,
                                         {},
                                         {},
                                         pcell,
                                         nullptr,
                                         "STAR",
                                         {}),
                      "PDN-0201");
  EXPECT_LOGGER_ERROR(pdn_->makeCoreGrid(core,
                                         "g_err4",
                                         StartsWith::kPower,
                                         {},
                                         {},
                                         nullptr,
                                         ctrl_net,
                                         "STAR",
                                         {}),
                      "PDN-0202");
  EXPECT_NO_THROW(pdn_->makeCoreGrid(core,
                                     "g_upf_core",
                                     StartsWith::kPower,
                                     {},
                                     {},
                                     nullptr,
                                     nullptr,
                                     "STAR",
                                     {}));
  ASSERT_EQ(pdn_->findGrid("g_upf_core").size(), 1);
  EXPECT_THAT(captureLog([&] { pdn_->findGrid("g_upf_core")[0]->report(); }),
              HasSubstr("UPF_SW_OK"));

  // 11) Region UPF domain via dbGroup::getRegion() using a switch with ACK
  //     (DAISY network): PDN-0199 when switched_power given, succeeds when
  //     nullptr, and importUPF(Grid*) attaches switch on region grid.
  auto sw_ack = makeSwitchMaster("UPF_SW_ACK", /*include_ground=*/true);
  auto* reg = odb::dbRegion::create(block(), "upf_reg");
  odb::dbBox::create(reg, 4000, 4000, 10000, 10000);
  auto* grp = odb::dbGroup::create(reg, "upf_grp");
  auto* reg_pd = odb::dbPowerDomain::create(block(), "PD_REG");
  reg_pd->setGroup(grp);
  auto* ps_reg = odb::dbPowerSwitch::create(block(), "PS_REG");
  ps_reg->setLibCell(sw_ack.master);
  ps_reg->addControlPort("CTRL_P", "upf_ctrl");
  ps_reg->addInSupplyPort("IN_P", "VDD");
  ps_reg->setOutSupplyPort("OUT_P", "VDD_SW");
  ps_reg->addAcknowledgePort("ACK_P", "ack_net", "");
  ps_reg->addPortMap("CTRL_P", sw_ack.ctrl);
  ps_reg->addPortMap("IN_P", sw_ack.vdd_ao);
  ps_reg->addPortMap("OUT_P", sw_ack.vdd_sw);
  ps_reg->addPortMap("ACK_P", sw_ack.ack);
  reg_pd->addPowerSwitch(ps_reg);

  EXPECT_LOGGER_ERROR(
      pdn_->makeRegionVoltageDomain("R_UPF", vdd_, vdd_sw_, vss_, {}, reg),
      "PDN-0199");
  EXPECT_NO_THROW(
      pdn_->makeRegionVoltageDomain("R_UPF", vdd_, nullptr, vss_, {}, reg));
  VoltageDomain* rdom = pdn_->findDomain("R_UPF");
  ASSERT_NE(rdom, nullptr);
  EXPECT_EQ(rdom->getSwitchedPower(), vdd_sw_);
  EXPECT_NO_THROW(pdn_->makeCoreGrid(rdom,
                                     "g_upf_reg",
                                     StartsWith::kPower,
                                     {},
                                     {},
                                     nullptr,
                                     nullptr,
                                     "DAISY",
                                     {}));
  EXPECT_THAT(captureLog([&] { pdn_->findGrid("g_upf_reg")[0]->report(); }),
              HasSubstr("UPF_SW_ACK"));

  // 12) > 1 power switches on top domain -> PDN-0203.
  auto* ps_extra = odb::dbPowerSwitch::create(block(), "PS_EXTRA");
  top_pd3->addPowerSwitch(ps_extra);
  EXPECT_LOGGER_ERROR(pdn_->setCoreDomain(vdd_, nullptr, vss_, {}), "PDN-0203");
}

// ---------------------------------------------------------------------------
// 5. Existing SWire, trimShapes min-area H/V edge shift & floating removal,
//    writeToDb BTerm matching/reconnecting, failed via report_file & cleanup
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, TrimMinAreaShiftExistingSwireAndFailedViaReport)
{
  // Pre-existing special wire on VDD so buildGrids exercises initial shapes
  // ingestion (all_shapes_vec -> block_obs_vec & all_shapes).
  auto* pre_sw = odb::dbSWire::create(vdd_, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      pre_sw, m(1), 16000, 16000, 17000, 16200, odb::dbWireShapeType::STRIPE);

  // Set min-area = 0.5 um^2 (500,000 dbu^2) on M3(H, w=200 -> min len=2500)
  // and M4(V, w=200 -> min len=2500). Place a single M3/M4 crossing right near
  // the core boundary (x=2200, y=2200) so min_rect around the via is 200x200
  // at the edge of the strap; adjustToMinArea expands it symmetrically past
  // xMin=2000 (on M3) and yMin=2000 (on M4), triggering the H & V moveDelta
  // shifts in trimShapes!
  m(3)->setArea(500000);
  m(4)->setArea(500000);

  // Also add an isolated M5 strap with no connect rule to M5 -> floating shape
  // removed in trimShapes (component->removeShape).
  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "trim_g", StartsWith::kPower, {}, {}, nullptr, nullptr, "", {});
  Grid* cg = pdn_->findGrid("trim_g")[0];

  // M1 followpins + M2 V straps at x=2200 and x=10000 (offset=200, pitch=8000)
  // + M3 H straps at y=2200 and y=10000 + M4 V straps at x=2200 and x=10000
  // + isolated M5 strap.
  pdn_->makeFollowpin(cg, m(1), 100, ExtensionMode::kCore);
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  8000,
                  200,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(3),
                  200,
                  200,
                  8000,
                  200,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(4),
                  200,
                  200,
                  8000,
                  200,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(5),
                  200,
                  200,
                  8000,
                  1000,
                  1,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);

  pdn_->makeConnect(cg, m(1), m(2), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(2), m(3), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->buildGrids(/*trim=*/true);

  // Verify trimShapes removed the isolated M5 strap and kept every surviving
  // M3/M4 shape inside the core [2000, 18000] with area >= min_area (500000).
  {
    const Shape::ShapeTreeMap built_shapes = cg->getShapes();
    EXPECT_TRUE(!built_shapes.contains(m(5)) || built_shapes.at(m(5)).empty());
    ASSERT_TRUE(built_shapes.contains(m(3)));
    ASSERT_TRUE(built_shapes.contains(m(4)));
    for (odb::dbTechLayer* layer : {m(3), m(4)}) {
      for (const auto& sp : built_shapes.at(layer)) {
        const odb::Rect r = sp->getRect();
        EXPECT_GE(r.xMin(), 2000);
        EXPECT_LE(r.xMax(), 18000);
        EXPECT_GE(r.yMin(), 2000);
        EXPECT_LE(r.yMax(), 18000);
        EXPECT_GE(r.area(), 500000);
      }
    }
  }

  // Add a second Connect (M4 -> M5) with dont_use_vias=".*" and an M5 strap
  // built without trimming so a via fails during writeToDb, exercising:
  // - floating unlocked shape dbSBox cleanup, and
  // - failed-via marker recording + writeTR(report_file)!
  pdn_->makeConnect(cg, m(4), m(5), 0, 0, {}, {}, 0, 0, {}, {}, {}, ".*");
  pdn_->buildGrids(/*trim=*/false);

  // Pre-create a name-matching BTerm on VDD (hits the name-match loop in
  // writeToDb) and a disconnected BTerm named "VSS" (hits bterm->connect(net)).
  auto* vdd_bt = odb::dbBTerm::create(vdd_, "VDD");
  auto* vdd_bp = odb::dbBPin::create(vdd_bt);
  // Put a BPin on a cut layer (not in net_shapes) so ripUp skips non-present
  // layer.
  odb::dbBox::create(vdd_bp, v(1), 5000, 5000, 5050, 5050);
  vdd_bp->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  auto* vss_bt = odb::dbBTerm::create(vss_, "VSS");
  vss_bt->disconnect();

  const auto report_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_failed_tr.rpt";
  pdn_->writeToDb(/*add_pins=*/true, report_path.string());
  EXPECT_EQ(vss_bt->getNet(), vss_);
  ASSERT_TRUE(std::filesystem::exists(report_path));
  EXPECT_GT(std::filesystem::file_size(report_path), 0u);
  auto* pdn_cat = block()->findMarkerCategory("PDN");
  ASSERT_NE(pdn_cat, nullptr);
  EXPECT_GT(pdn_cat->getMarkerCount(), 0);

  // Verify floating unlocked M5 shapes (all M4->M5 vias failed) were cleaned
  // up during writeToDb (0 M5 wire dbSBoxes left in VDD/VSS).
  for (odb::dbNet* net : {vdd_, vss_}) {
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (!box->isVia()) {
          EXPECT_NE(box->getTechLayer(), m(5));
        }
      }
    }
  }

  // ripUp(vdd_) leaves the unmatched cut-layer BPin alone and rips swires.
  pdn_->ripUp(vdd_);
  EXPECT_TRUE(vdd_->getSWires().empty());
  ASSERT_EQ(block()->findBTerm("VDD"), vdd_bt);
  ASSERT_EQ(vdd_bt->getBPins().size(), 1);
  auto* surviving_box = *(*vdd_bt->getBPins().begin())->getBoxes().begin();
  EXPECT_EQ(surviving_box->getTechLayer(), v(1));
  EXPECT_EQ(surviving_box->getBox(), odb::Rect(5000, 5000, 5050, 5050));
  pdn_->ripUp(nullptr);
}

// ---------------------------------------------------------------------------
// 6. End-to-end: add_pins=false, dbObstruction, macro OBS & InstanceGrid
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, EndToEndObstructionsMultiGridAddPinsFalse)
{
  // Add a routing dbObstruction on M3 inside the core.
  const odb::Rect m3_obs_rect(8000, 8000, 12000, 12000);
  odb::dbObstruction::create(block(),
                             m(3),
                             m3_obs_rect.xMin(),
                             m3_obs_rect.yMin(),
                             m3_obs_rect.xMax(),
                             m3_obs_rect.yMax());

  // Create a FIRM BLOCK macro with M3 supply pins and an M2 macro OBS.
  odb::dbMaster* mac_m = odb::dbMaster::create(lib(), "RAM_OBS");
  mac_m->setType(odb::dbMasterType::BLOCK);
  mac_m->setWidth(3000);
  mac_m->setHeight(3000);
  for (auto [pname, sig, y0, y1] :
       std::vector<std::tuple<const char*, odb::dbSigType, int, int>>{
           {"VDD", odb::dbSigType::POWER, 400, 1000},
           {"VSS", odb::dbSigType::GROUND, 1800, 2400},
       }) {
    auto* mt = odb::dbMTerm::create(mac_m, pname, odb::dbIoType::INOUT, sig);
    auto* mp = odb::dbMPin::create(mt);
    odb::dbBox::create(mp, m(3), 200, y0, 2800, y1);
  }
  odb::dbBox::create(mac_m, m(2), 0, 0, 3000, 3000);  // M2 OBS
  mac_m->setFrozen();

  const odb::Rect mac_rect(4000, 11000, 7000, 14000);
  auto* mac_i = odb::dbInst::create(block(), mac_m, "u_ram");
  mac_i->setLocation(mac_rect.xMin(), mac_rect.yMin());
  mac_i->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  mac_i->findITerm("VDD")->connect(vdd_);
  mac_i->findITerm("VSS")->connect(vss_);

  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "core", StartsWith::kPower, {m(4)}, {}, nullptr, nullptr, "", {});
  Grid* cg = pdn_->findGrid("core")[0];
  pdn_->makeFollowpin(cg, m(1), 100, ExtensionMode::kCore);
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  4000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(3),
                  200,
                  200,
                  4000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(4),
                  200,
                  200,
                  2000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeConnect(cg, m(1), m(2), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(2), m(3), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->makeInstanceGrid(core,
                         "ram_grid",
                         StartsWith::kPower,
                         mac_i,
                         {0, 0, 0, 0},
                         false,
                         false,
                         {},
                         false);
  Grid* mg = pdn_->findGrid("ram_grid")[0];
  pdn_->makeConnect(mg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  EXPECT_NO_THROW(pdn_->checkSetup());
  pdn_->buildGrids(/*trim=*/true);
  pdn_->writeToDb(/*add_pins=*/false);

  // add_pins=false must create zero dbBTerms.
  EXPECT_TRUE(block()->getBTerms().empty());

  int wire_count = 0;
  int via_count = 0;
  int macro_vias = 0;
  for (odb::dbNet* net : {vdd_, vss_}) {
    ASSERT_FALSE(net->getSWires().empty());
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (box->isVia()) {
          ++via_count;
          if (mac_rect.intersects(box->getViaXY())) {
            ++macro_vias;
          }
        } else {
          ++wire_count;
          const odb::Rect r = box->getBox();
          if (box->getTechLayer() == m(3)) {
            EXPECT_FALSE(r.overlaps(m3_obs_rect));
          }
          if (box->getTechLayer() == m(2)) {
            EXPECT_FALSE(r.overlaps(mac_rect));
          }
        }
      }
    }
  }
  EXPECT_GT(wire_count, 0);
  EXPECT_GT(via_count, 0);
  EXPECT_GT(macro_vias, 0);
}

// ---------------------------------------------------------------------------
// 7. End-to-end: L-shaped polygon core/die & odb::lefin full-flow round-trip
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, EndToEndPolygonCoreRingAndStraps)
{
  // Part 1: L-shaped polygon die + L-shaped rows through full PdnGen pipeline.
  for (auto* r : block()->getRows()) {
    odb::dbRow::destroy(r);
  }
  const odb::Polygon l_die({
      odb::Point(0, 0),
      odb::Point(20000, 0),
      odb::Point(20000, 10000),
      odb::Point(10000, 10000),
      odb::Point(10000, 20000),
      odb::Point(0, 20000),
  });
  block()->setDieArea(l_die);
  for (int i = 0; i < 6; ++i) {
    odb::dbRow::create(
        block(),
        ("lbot_" + std::to_string(i)).c_str(),
        site_,
        2000,
        2000 + i * 1000,
        (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
        odb::dbRowDir::HORIZONTAL,
        160,
        100);
  }
  for (int i = 0; i < 10; ++i) {
    odb::dbRow::create(
        block(),
        ("ltop_" + std::to_string(i)).c_str(),
        site_,
        2000,
        8000 + i * 1000,
        (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
        odb::dbRowDir::HORIZONTAL,
        60,
        100);
  }

  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "l_core", StartsWith::kPower, {m(4)}, {}, nullptr, nullptr, "", {});
  Grid* cg = pdn_->findGrid("l_core")[0];
  pdn_->makeRing(cg,
                 m(3),
                 300,
                 200,
                 m(4),
                 300,
                 200,
                 StartsWith::kPower,
                 {200, 200, 200, 200},
                 {0, 0, 0, 0},
                 /*extend=*/false,
                 {},
                 {},
                 /*allow_out_of_die=*/false);
  pdn_->makeFollowpin(cg, m(1), 100, ExtensionMode::kCore);
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  4000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kRings,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(3),
                  200,
                  200,
                  4000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kRings,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(4),
                  200,
                  200,
                  4000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kRings,
                  {},
                  false);
  pdn_->makeConnect(cg, m(1), m(2), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(2), m(3), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  EXPECT_NO_THROW(pdn_->checkSetup());
  pdn_->buildGrids(/*trim=*/true);
  pdn_->writeToDb(/*add_pins=*/true);

  const odb::Rect die_notch(10001, 10001, 20000, 20000);
  int l_boxes = 0;
  for (odb::dbNet* net : {vdd_, vss_}) {
    ASSERT_FALSE(net->getSWires().empty());
    ASSERT_GT(net->getBTermCount(), 0);
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        ++l_boxes;
        EXPECT_FALSE(box->getBox().intersects(die_notch));
      }
    }
  }
  EXPECT_GT(l_boxes, 0);
}

// Full odb::lefin round-trip through PdnGen (ring + followpin + straps + macro
// grid + writeToDb + ripUp).
TEST_F(TestPdnGenSuite, EndToEndLefRoundTripAndRipUp)
{
  const std::string lef = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

SITE core_s
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
END core_s

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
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
  MINWIDTH 0.1 ;
  SPACING 0.1 ;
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
  MINWIDTH 0.1 ;
  SPACING 0.1 ;
  AREA 0.2 ;
END M3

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

VIARULE VR1 GENERATE
  LAYER M1 ; ENCLOSURE 0.01 0.01 ;
  LAYER M2 ; ENCLOSURE 0.01 0.01 ;
  LAYER V1 ; RECT -0.025 -0.025 0.025 0.025 ; SPACING 0.1 BY 0.1 ;
END VR1
VIARULE VR2 GENERATE
  LAYER M2 ; ENCLOSURE 0.01 0.01 ;
  LAYER M3 ; ENCLOSURE 0.01 0.01 ;
  LAYER V2 ; RECT -0.025 -0.025 0.025 0.025 ; SPACING 0.1 BY 0.1 ;
END VR2

MACRO STD_INV
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.4 BY 1.0 ;
  SITE core_s ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ; RECT 0.0 0.95 0.4 1.05 ;
    END
  END VDD
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ; RECT 0.0 -0.05 0.4 0.05 ;
    END
  END VSS
END STD_INV

MACRO LEF_RAM
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 3.0 BY 3.0 ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M2 ; RECT 0.4 0.2 1.0 2.8 ;
    END
  END VDD
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M2 ; RECT 1.8 0.2 2.4 2.8 ;
    END
  END VSS
END LEF_RAM

MACRO LEF_OBS_BLK
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 3.0 BY 3.0 ;
  OBS
    LAYER M1 ; RECT 0.0 0.0 3.0 3.0 ;
  END
END LEF_OBS_BLK

END LIBRARY
)";

  const auto lef_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_pdngen_test.lef";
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
  lblock->setCoreArea(odb::Rect(2000, 2000, 18000, 18000));

  auto* lsite = llib->findSite("core_s");
  for (int i = 0; i < 16; ++i) {
    odb::dbRow::create(
        lblock,
        ("lr_" + std::to_string(i)).c_str(),
        lsite,
        2000,
        2000 + i * 1000,
        (i % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
        odb::dbRowDir::HORIZONTAL,
        80,
        200);
  }
  auto* lm1 = ltech->findLayer("M1");
  auto* lm2 = ltech->findLayer("M2");
  auto* lm3 = ltech->findLayer("M3");

  auto* lvdd = odb::dbNet::create(lblock, "VDD");
  lvdd->setSigType(odb::dbSigType::POWER);
  lvdd->setSpecial();
  auto* lvss = odb::dbNet::create(lblock, "VSS");
  lvss->setSigType(odb::dbSigType::GROUND);
  lvss->setSpecial();

  const odb::Rect lram_rect(5000, 5000, 8000, 8000);
  auto* lram
      = odb::dbInst::create(lblock, llib->findMaster("LEF_RAM"), "u_lef_ram");
  lram->setLocation(lram_rect.xMin(), lram_rect.yMin());
  lram->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  lram->findITerm("VDD")->connect(lvdd);
  lram->findITerm("VSS")->connect(lvss);

  const odb::Rect lobs_rect(11000, 5000, 14000, 8000);
  auto* lobs = odb::dbInst::create(
      lblock, llib->findMaster("LEF_OBS_BLK"), "u_lef_obs");
  lobs->setLocation(lobs_rect.xMin(), lobs_rect.yMin());
  lobs->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  PdnGen lpdn(ldb.get(), getLogger());
  lpdn.setCoreDomain(lvdd, nullptr, lvss, {});
  VoltageDomain* ldom = lpdn.findDomain("Core");
  lpdn.makeCoreGrid(ldom,
                    "lef_core",
                    StartsWith::kPower,
                    {lm3},
                    {},
                    nullptr,
                    nullptr,
                    "",
                    {});
  Grid* lcg = lpdn.findGrid("lef_core")[0];
  lpdn.makeRing(lcg,
                lm3,
                300,
                200,
                lm2,
                300,
                200,
                StartsWith::kPower,
                {200, 200, 200, 200},
                {0, 0, 0, 0},
                false,
                {},
                {},
                false);
  lpdn.makeFollowpin(lcg, lm1, 0, ExtensionMode::kCore);
  lpdn.makeStrap(lcg,
                 lm2,
                 200,
                 200,
                 4000,
                 500,
                 0,
                 false,
                 StartsWith::kPower,
                 ExtensionMode::kRings,
                 {},
                 false);
  lpdn.makeStrap(lcg,
                 lm3,
                 200,
                 200,
                 2000,
                 500,
                 0,
                 false,
                 StartsWith::kPower,
                 ExtensionMode::kRings,
                 {},
                 false);
  lpdn.makeConnect(lcg, lm1, lm2, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  lpdn.makeConnect(lcg, lm2, lm3, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  lpdn.makeInstanceGrid(ldom,
                        "lef_ram_g",
                        StartsWith::kPower,
                        lram,
                        {0, 0, 0, 0},
                        false,
                        false,
                        {},
                        false);
  Grid* lmg = lpdn.findGrid("lef_ram_g")[0];
  lpdn.makeConnect(lmg, lm2, lm3, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  EXPECT_NO_THROW(lpdn.checkSetup());
  lpdn.buildGrids(/*trim=*/true);
  lpdn.writeToDb(/*add_pins=*/true);

  int ram_vias = 0;
  for (odb::dbNet* net : {lvdd, lvss}) {
    ASSERT_FALSE(net->getSWires().empty());
    ASSERT_GT(net->getBTermCount(), 0);
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (box->isVia()) {
          if (lram_rect.intersects(box->getViaXY())) {
            ++ram_vias;
          }
        } else if (box->getTechLayer() == lm1) {
          EXPECT_FALSE(box->getBox().overlaps(lobs_rect));
        }
      }
    }
  }
  EXPECT_GT(ram_vias, 0);

  // Full ripUp(nullptr) cleans up every SWire and BTerm created by writeToDb.
  lpdn.ripUp(nullptr);
  EXPECT_TRUE(lvdd->getSWires().empty());
  EXPECT_TRUE(lvss->getSWires().empty());
  EXPECT_TRUE(lblock->getBTerms().empty());
}

// ---------------------------------------------------------------------------
// 8. End-to-end macro halos: DEF vs explicit precedence, asymmetric MY halo
//    blocking core intermediate vias while cut-layer macro OBS does not block
//    adjacent core vias, and pg_pins_to_boundary strap extents
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, EndToEndMacroHaloPrecedenceAsymmetricBlockingAndCutObs)
{
  // Helper to check whether a dbSBox via contains a given cut layer.
  auto via_uses_cut = [](odb::dbSBox* box, odb::dbTechLayer* cut) -> bool {
    if (!box->isVia()) {
      return false;
    }
    if (auto* tv = box->getTechVia()) {
      for (auto* vb : tv->getBoxes()) {
        if (vb->getTechLayer() == cut) {
          return true;
        }
      }
    }
    if (auto* bv = box->getBlockVia()) {
      for (auto* vb : bv->getBoxes()) {
        if (vb->getTechLayer() == cut) {
          return true;
        }
      }
    }
    return false;
  };

  // Create a 4000x4000 BLOCK macro with inset M3 supply pins ([500..3500]) and
  // a V1 cut-layer OBS covering the whole macro.
  odb::dbMaster* mac_m = odb::dbMaster::create(lib(), "HALO_MAC");
  mac_m->setType(odb::dbMasterType::BLOCK);
  mac_m->setWidth(4000);
  mac_m->setHeight(4000);
  for (auto [pname, sig, y0, y1] :
       std::vector<std::tuple<const char*, odb::dbSigType, int, int>>{
           {"VDD", odb::dbSigType::POWER, 500, 1500},
           {"VSS", odb::dbSigType::GROUND, 2500, 3500},
       }) {
    auto* mt = odb::dbMTerm::create(mac_m, pname, odb::dbIoType::INOUT, sig);
    odb::dbBox::create(odb::dbMPin::create(mt), m(3), 500, y0, 3500, y1);
  }
  odb::dbBox::create(mac_m, v(1), 0, 0, 4000, 4000);  // V1 cut-layer OBS
  mac_m->setFrozen();

  // 1) Precedence check: DEF hard halo preserved when explicit halo is 0, and
  //    overridden when explicit halo is non-zero.
  auto* m_def = odb::dbInst::create(block(), mac_m, "u_def_halo");
  m_def->setLocation(12000, 12000);
  m_def->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  m_def->findITerm("VDD")->connect(vdd_);
  m_def->findITerm("VSS")->connect(vss_);
  odb::dbBox::create(m_def, 100, 200, 300, 400);

  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core = pdn_->findDomain("Core");
  pdn_->makeInstanceGrid(core,
                         "g_def_preserve",
                         StartsWith::kPower,
                         m_def,
                         {0, 0, 0, 0},
                         false,
                         true,
                         {},
                         false);
  EXPECT_EQ(pdn_->findGrid("g_def_preserve")[0]->getGridArea(),
            odb::Rect(11900, 11800, 16300, 16400));
  // Replace with non-zero explicit halo -> overrides DEF hard halo.
  pdn_->makeInstanceGrid(core,
                         "g_def_override",
                         StartsWith::kPower,
                         m_def,
                         {50, 60, 70, 80},
                         false,
                         false,
                         {},
                         false);
  EXPECT_EQ(pdn_->findGrid("g_def_override")[0]->getGridArea(),
            odb::Rect(11950, 11940, 16070, 16080));
  pdn_->reset();
  odb::dbInst::destroy(m_def);

  // 2) End-to-end MY-flipped macro at [6000..10000, 6000..10000] with master
  //    asymmetric halo {left=200, bottom=400, right=1000, top=600}.
  //    Under MY, placed halo is {left=1000, bottom=400, right=200, top=600} ->
  //    macro claims M3 across [5000..10200, 5600..10600]!
  auto* mac = odb::dbInst::create(block(), mac_m, "u_my_halo");
  mac->setOrient(odb::dbOrientType::MY);
  mac->setLocation(6000, 6000);
  mac->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  mac->findITerm("VDD")->connect(vdd_);
  mac->findITerm("VSS")->connect(vss_);
  odb::dbBox::create(mac, 50, 50, 50, 50);  // DEF halo overridden below

  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "core", StartsWith::kPower, {}, {}, nullptr, nullptr, "", {});
  Grid* cg = pdn_->findGrid("core")[0];
  pdn_->makeFollowpin(cg, m(1), 100, ExtensionMode::kCore);
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  1000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(5),
                  200,
                  200,
                  1000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeConnect(cg, m(1), m(2), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  // Core M2->M5 via stack passes through intermediate layer M3 (claimed by
  // macro across its haloed footprint).
  pdn_->makeConnect(cg, m(2), m(5), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->makeInstanceGrid(core,
                         "my_mac_g",
                         StartsWith::kPower,
                         mac,
                         {200, 400, 1000, 600},
                         /*pg_pins_to_boundary=*/false,
                         false,
                         {},
                         false);
  Grid* mg = pdn_->findGrid("my_mac_g")[0];
  // Add M4 macro straps so pg_pins_to_boundary=false bounds them to
  // [6500..9500] while M3->M4->M5 connects the macro pins.
  pdn_->makeStrap(mg,
                  m(4),
                  200,
                  200,
                  1500,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeConnect(mg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(mg, m(4), m(5), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->buildGrids(/*trim=*/true);
  pdn_->writeToDb(/*add_pins=*/false);

  const odb::Rect placed_halo_rect(5000, 5600, 10200, 10600);
  const odb::Rect left_halo_band(5000, 6000, 6000, 10000);
  const odb::Rect right_clear_band(10300, 6000, 11500, 10000);

  int v2_in_right_clear = 0;
  int v1_in_left_halo = 0;
  int m4_macro_wires = 0;
  for (odb::dbNet* net : {vdd_, vss_}) {
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (box->isVia()) {
          const odb::Point pt = box->getViaXY();
          if (via_uses_cut(box, v(2))) {
            // Core M2->M5 stack (uses V2) must NEVER land inside the MY-mapped
            // asymmetric halo [5000..10200, 5600..10600]!
            EXPECT_FALSE(placed_halo_rect.intersects(pt))
                << "Core V2 via illegally placed inside macro halo at ("
                << pt.x() << ", " << pt.y() << ")";
            if (right_clear_band.intersects(pt)) {
              ++v2_in_right_clear;
            }
          }
          if (via_uses_cut(box, v(1)) && left_halo_band.intersects(pt)) {
            ++v1_in_left_halo;
          }
        } else if (box->getTechLayer() == m(4)) {
          ++m4_macro_wires;
          // pg_pins_to_boundary=false -> macro M4 straps bounded to inset pin
          // Y range [6500..9500] (plus at most 100 via-repair extension to
          // cover M5 straps at y=6400..6600 / 9400..9600), strictly inset from
          // the full macro boundary [6000..10000].
          EXPECT_GE(box->getBox().yMin(), 6400);
          EXPECT_LE(box->getBox().yMax(), 9600);
        }
      }
    }
  }
  EXPECT_GT(v2_in_right_clear, 0);
  EXPECT_GT(v1_in_left_halo, 0);
  EXPECT_GT(m4_macro_wires, 0);
}

// ---------------------------------------------------------------------------
// 9. End-to-end L-shaped OVERLAP polygon macro WITH halo: blocks core vias
//    within outline + halo (including concave corner) while allowing core vias
//    inside the notch beyond the halo (polygon_macro_grid_halo equivalent)
// ---------------------------------------------------------------------------

TEST_F(TestPdnGenSuite, EndToEndPolygonMacroHaloBlocksConcaveCornerAllowsNotch)
{
  auto via_uses_cut = [](odb::dbSBox* box, odb::dbTechLayer* cut) -> bool {
    if (!box->isVia()) {
      return false;
    }
    if (auto* tv = box->getTechVia()) {
      for (auto* vb : tv->getBoxes()) {
        if (vb->getTechLayer() == cut) {
          return true;
        }
      }
    }
    if (auto* bv = box->getBlockVia()) {
      for (auto* vb : bv->getBoxes()) {
        if (vb->getTechLayer() == cut) {
          return true;
        }
      }
    }
    return false;
  };

  odb::dbTechLayer* overlap_l = odb::dbTechLayer::create(
      tech(), "OVERLAP", odb::dbTechLayerType::OVERLAP);
  odb::dbMaster* lmac = odb::dbMaster::create(lib(), "L_HALO_MAC");
  lmac->setType(odb::dbMasterType::BLOCK);
  lmac->setWidth(10000);
  lmac->setHeight(10000);
  // L-shape in master coords: bottom [0..10000, 0..4000], left [0..4000,
  // 4000..10000]; notch [4000..10000, 4000..10000].
  odb::dbBox::create(lmac, overlap_l, 0, 0, 10000, 4000);
  odb::dbBox::create(lmac, overlap_l, 0, 4000, 4000, 10000);
  for (auto [pname, sig, y0, y1] :
       std::vector<std::tuple<const char*, odb::dbSigType, int, int>>{
           {"VDD", odb::dbSigType::POWER, 400, 1600},
           {"VSS", odb::dbSigType::GROUND, 2200, 3400},
       }) {
    auto* mt = odb::dbMTerm::create(lmac, pname, odb::dbIoType::INOUT, sig);
    odb::dbBox::create(odb::dbMPin::create(mt), m(3), 400, y0, 9600, y1);
  }
  lmac->setFrozen();

  // Place at (4000, 4000):
  // - Bottom leg [4000..14000, 4000..8000]
  // - Left leg [4000..8000, 8000..14000]
  // - Notch [8000..14000, 8000..14000]
  // With halo 1000:
  // - Blocked region: [3000..15000, 3000..9000] U [3000..9000, 3000..15000]
  // - Free notch area beyond halo: [9000..14000, 9000..14000]
  auto* inst = odb::dbInst::create(block(), lmac, "u_l_halo");
  inst->setLocation(4000, 4000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  inst->findITerm("VDD")->connect(vdd_);
  inst->findITerm("VSS")->connect(vss_);

  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "core", StartsWith::kPower, {}, {}, nullptr, nullptr, "", {});
  Grid* cg = pdn_->findGrid("core")[0];
  pdn_->makeFollowpin(cg, m(1), 100, ExtensionMode::kCore);
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  2000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(cg,
                  m(5),
                  200,
                  200,
                  2000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeConnect(cg, m(1), m(2), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(cg, m(2), m(5), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->makeInstanceGrid(core,
                         "l_mac_g",
                         StartsWith::kPower,
                         inst,
                         {1000, 1000, 1000, 1000},
                         false,
                         false,
                         {},
                         false);
  Grid* mg = pdn_->findGrid("l_mac_g")[0];
  pdn_->makeStrap(mg,
                  m(4),
                  200,
                  200,
                  2000,
                  500,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeConnect(mg, m(3), m(4), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
  pdn_->makeConnect(mg, m(4), m(5), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->buildGrids(/*trim=*/true);
  pdn_->writeToDb(/*add_pins=*/false);

  const odb::Rect blocked_bot(3000, 3000, 15000, 9000);
  const odb::Rect blocked_left(3000, 3000, 9000, 15000);
  const odb::Rect free_notch(9100, 9100, 13900, 13900);

  int v2_in_notch = 0;
  for (odb::dbNet* net : {vdd_, vss_}) {
    for (auto* sw : net->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (via_uses_cut(box, v(2))) {
          const odb::Point pt = box->getViaXY();
          EXPECT_FALSE(blocked_bot.intersects(pt))
              << "Core V2 via illegally inside L-macro bottom halo at ("
              << pt.x() << ", " << pt.y() << ")";
          EXPECT_FALSE(blocked_left.intersects(pt))
              << "Core V2 via illegally inside L-macro left halo at (" << pt.x()
              << ", " << pt.y() << ")";
          if (free_notch.intersects(pt)) {
            ++v2_in_notch;
          }
        }
      }
    }
  }
  EXPECT_GT(v2_in_notch, 0);
}

// Covers remaining non-renderer branches in PdnGen.cc:
// - trimShapes vertical min-area containment clamping (deltay0/deltay1,
//   PdnGen.cc:240-244)
// - writeToDb floating-shape cleanup destroying both dbSBox and dbBPin dbBox
//   when !isLocked() && !hasInternalConnections() (PdnGen.cc:941-949)
// - ripUp skipping a dbBTerm pin box on a layer with no shapes on that net
//   (PdnGen.cc:1025-1026)
// - getGrids(exclude_dummy=true) skipping dummy grid in secondary domain
//   (PdnGen.cc:425-426)
TEST_F(TestPdnGenSuite, PdnGenCoverageGapsTrimVerticalWriteToDbCleanupAndRipUp)
{
  // 1) Floating-shape cleanup in writeToDb(add_pins=true) with trim=false:
  //    Build a core grid with M2 straps as pin_layer and NO connects (so every
  //    M2 strap is unlocked and has 0 internal connections). writeToDb writes
  //    both dbSBox and dbBPin dbBox, then destroys BOTH in the floating-shape
  //    cleanup loop and warns PDN-0213 on the empty swire!
  {
    pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
    VoltageDomain* core = pdn_->findDomain("Core");
    pdn_->makeCoreGrid(core,
                       "float_core",
                       StartsWith::kPower,
                       {m(2)},
                       {},
                       nullptr,
                       nullptr,
                       "",
                       {});
    Grid* cg = pdn_->findGrid("float_core")[0];
    pdn_->makeStrap(cg,
                    m(2),
                    200,
                    200,
                    4000,
                    500,
                    0,
                    false,
                    StartsWith::kPower,
                    ExtensionMode::kCore,
                    {},
                    false);
    // Pre-create VDD BTerm so writeToDb(add_pins=true) creates a dbBPin dbBox
    // alongside the dbSBox, then destroys BOTH during floating-shape cleanup!
    odb::dbBTerm* float_bt = odb::dbBTerm::create(vdd_, "VDD");
    float_bt->setSigType(odb::dbSigType::POWER);
    pdn_->buildGrids(/*trim=*/false);
    const std::string log
        = captureLog([&] { pdn_->writeToDb(/*add_pins=*/true); });
    EXPECT_THAT(log, HasSubstr("PDN-0213"));
    EXPECT_TRUE(vdd_->getSWires().empty());
    EXPECT_TRUE(vss_->getSWires().empty());
    odb::dbBTerm::destroy(float_bt);
    pdn_->reset();
  }

  // 2) Vertical strap trimShapes min-area clamping (deltay0/deltay1) +
  //    secondary domain DummyGrid in getGrids(exclude_dummy=true) +
  //    ripUp skipping BTerm pin box on an unrelated layer (m(4)):
  {
    // Place a single row at y=[2000..2400] so M1 followpins sit at y=2000
    // (VSS) and y=2400 (VDD), and place one M3 strap pair at y=2200..2800:
    // vertical M2 straps (width 200, y=[2000..18000]) connect M1 & M3 near the
    // bottom edge (min_rect height <= 800, area <= 160000 < 400000).
    // adjustToMinArea expands symmetrically below y=2000 -> trimShapes clamps
    // it back into [2000..18000] via the vertical deltay0/deltay1 branch!
    odb::dbSite* trim_site = odb::dbSite::create(lib(), "trim_v_site");
    trim_site->setWidth(200);
    trim_site->setHeight(400);
    trim_site->setClass(odb::dbSiteClass::CORE);
    odb::dbRow::create(block(),
                       "trim_v_row0",
                       trim_site,
                       2000,
                       2000,
                       odb::dbOrientType::R0,
                       odb::dbRowDir::HORIZONTAL,
                       80,
                       200);

    m(2)->setArea(400000);
    pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
    VoltageDomain* core = pdn_->findDomain("Core");
    pdn_->makeCoreGrid(core,
                       "trim_v_core",
                       StartsWith::kPower,
                       {m(3)},
                       {},
                       nullptr,
                       nullptr,
                       "",
                       {});
    Grid* cg = pdn_->findGrid("trim_v_core")[0];
    pdn_->makeFollowpin(cg, m(1), 100, ExtensionMode::kCore);
    pdn_->makeStrap(cg,
                    m(2),
                    200,
                    200,
                    4000,
                    500,
                    0,
                    false,
                    StartsWith::kPower,
                    ExtensionMode::kCore,
                    {},
                    false);
    pdn_->makeStrap(cg,
                    m(3),
                    200,
                    200,
                    4000,
                    200,
                    /*number_of_straps=*/1,
                    false,
                    StartsWith::kPower,
                    ExtensionMode::kBoundary,
                    {},
                    false);
    pdn_->makeConnect(cg, m(1), m(2), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
    pdn_->makeConnect(cg, m(2), m(3), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

    // Add a secondary voltage domain with a dummy (non-matching) instance grid
    // so getGrids(exclude_dummy=true) skips it in the domains_ loop!
    auto* reg = odb::dbRegion::create(block(), "sec_dummy_reg");
    odb::dbBox::create(reg, 12000, 12000, 16000, 16000);
    auto* vdd2 = makeSpecialNet("VDD2", odb::dbSigType::POWER);
    pdn_->makeRegionVoltageDomain("SecDom", vdd2, nullptr, vss_, {}, reg);
    VoltageDomain* sec_dom = pdn_->findDomain("SecDom");
    pdn_->makeDummyInstanceGrid(sec_dom, "sec_dummy");

    pdn_->buildGrids(/*trim=*/true);
    pdn_->writeToDb(/*add_pins=*/true);

    // Confirm vertical M2 straps were trimmed and kept inside core
    // y=[2000..18000] with length >= 2000 (min-area satisfied!).
    int m2_count = 0;
    for (auto* sw : vdd_->getSWires()) {
      for (auto* box : sw->getWires()) {
        if (!box->isVia() && box->getTechLayer() == m(2)) {
          ++m2_count;
          EXPECT_GE(box->getBox().yMin(), 2000);
          EXPECT_LE(box->getBox().yMax(), 18000);
          EXPECT_GE(box->getBox().area(), 400000);
        }
      }
    }
    EXPECT_GT(m2_count, 0);

    // Add an extra dbBPin on VDD on layer M4 (which has NO swire shapes on
    // VDD) so ripUp(vdd_) hits `!net_shapes.contains(layer)` and preserves it!
    odb::dbBTerm* vdd_bt = vdd_->getBTerms().empty()
                               ? odb::dbBTerm::create(vdd_, "VDD")
                               : *vdd_->getBTerms().begin();
    odb::dbBPin* m4_pin = odb::dbBPin::create(vdd_bt);
    m4_pin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbBox::create(m4_pin, m(4), 1000, 1000, 1200, 1200);

    pdn_->ripUp(vdd_);
    EXPECT_TRUE(vdd_->getSWires().empty());
    // The M4 BPin (not intersecting any VDD swire layer) survives ripUp!
    ASSERT_FALSE(vdd_->getBTerms().empty());
    EXPECT_EQ((*vdd_->getBTerms().begin())->getBPins().size(), 1u);
    m(2)->setArea(0);
  }
}

// Mutation-audit property test: trimShapes min-area shift containment on ALL
// four edges (H xMin/xMax and V yMin/yMax), plus StartsWith overrides on
// CoreGrid / makeRing / makeStrap.
TEST_F(TestPdnGenSuite, TrimShapesMinAreaAllFourEdgesAndStartsWithOverrides)
{
  // 1) Min-area trim on both horizontal M3 (near xMin=2200 & xMax=17800) and
  //    vertical M2 (near yMin=2200 & yMax=17800). With width=200 and
  //    min_area=400000 (min len=2000), a 200x200 crossing near an edge expands
  //    symmetrically past core [2000..18000] and must be shifted back inside
  //    without overshooting the original strap!
  m(2)->setArea(400000);
  m(3)->setArea(400000);
  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  VoltageDomain* core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "trim4", StartsWith::kPower, {}, {}, nullptr, nullptr, "", {});
  Grid* cg = pdn_->findGrid("trim4")[0];

  // Two M2 vertical straps at x=2200 and x=17800 (offset=200, pitch=15600),
  // and two M3 horizontal straps at y=2200 and y=17800 (offset=200,
  // pitch=15600), plus M4 at x=2200 and x=17800 so all 4 corners get single
  // vias near xMin, xMax, yMin, yMax!
  pdn_->makeStrap(cg,
                  m(2),
                  200,
                  200,
                  15600,
                  200,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {vdd_},
                  false);
  pdn_->makeStrap(cg,
                  m(3),
                  200,
                  200,
                  15600,
                  200,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {vdd_},
                  false);
  pdn_->makeConnect(cg, m(2), m(3), 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

  pdn_->buildGrids(/*trim=*/true);
  pdn_->writeToDb(/*add_pins=*/false);

  int m2_shapes = 0;
  int m3_shapes = 0;
  for (auto* sw : vdd_->getSWires()) {
    for (auto* sb : sw->getWires()) {
      if (sb->isVia()) {
        continue;
      }
      const odb::Rect r = sb->getBox();
      if (sb->getTechLayer() == m(2)) {
        ++m2_shapes;
        EXPECT_GE(r.yMin(), 2000);
        EXPECT_LE(r.yMax(), 18000);
        EXPECT_GE(r.area(), 400000);
      } else if (sb->getTechLayer() == m(3)) {
        ++m3_shapes;
        EXPECT_GE(r.xMin(), 2000);
        EXPECT_LE(r.xMax(), 18000);
        EXPECT_GE(r.area(), 400000);
      }
    }
  }
  EXPECT_GE(m2_shapes, 2);
  EXPECT_GE(m3_shapes, 2);
  m(2)->setArea(0);
  m(3)->setArea(0);

  // 2) StartsWith override test: CoreGrid defaults to kGround, while makeRing
  //    and makeStrap override to kPower (and a second strap keeps kGrid).
  pdn_->ripUp(nullptr);
  pdn_->reset();
  pdn_->setCoreDomain(vdd_, nullptr, vss_, {});
  core = pdn_->findDomain("Core");
  pdn_->makeCoreGrid(
      core, "sw_gnd", StartsWith::kGround, {}, {}, nullptr, nullptr, "", {});
  Grid* sg = pdn_->findGrid("sw_gnd")[0];
  EXPECT_FALSE(sg->startsWithPower());

  pdn_->makeRing(sg,
                 m(3),
                 400,
                 200,
                 m(4),
                 400,
                 200,
                 StartsWith::kPower,
                 {200, 200, 200, 200},
                 {0, 0, 0, 0},
                 false,
                 {},
                 {},
                 false);
  pdn_->makeStrap(sg,
                  m(2),
                  200,
                  200,
                  4000,
                  400,
                  0,
                  false,
                  StartsWith::kPower,
                  ExtensionMode::kCore,
                  {},
                  false);
  pdn_->makeStrap(sg,
                  m(1),
                  200,
                  200,
                  4000,
                  400,
                  0,
                  false,
                  StartsWith::kGrid,
                  ExtensionMode::kCore,
                  {},
                  false);

  ASSERT_EQ(sg->getRings().size(), 1u);
  EXPECT_EQ(sg->getRings()[0]->getNets().front(), vdd_);
  ASSERT_EQ(sg->getStraps().size(), 2u);
  EXPECT_EQ(sg->getStraps()[0]->getNets().front(), vdd_);
  EXPECT_EQ(sg->getStraps()[1]->getNets().front(), vss_);
}

}  // namespace
}  // namespace pdn
