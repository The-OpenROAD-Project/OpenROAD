// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "drt/PinAccessService.h"
#include "est/EstimateParasitics.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Scene.hh"
#include "sta/SdcClass.hh"
#include "sta/Search.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"
#include "utl/ServiceRegistry.h"

namespace est {
namespace {

class TestEstimateParasitics : public tst::IntegratedFixture
{
 protected:
  TestEstimateParasitics()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/est/test/")
  {
  }

  sta::Pin* findTopPin(const char* port_name) const
  {
    sta::Instance* top_inst = db_network_->topInstance();
    sta::Cell* top_cell = db_network_->cell(top_inst);
    if (top_cell == nullptr) {
      ADD_FAILURE() << "missing top cell";
      return nullptr;
    }

    sta::Port* port = db_network_->findPort(top_cell, port_name);
    if (port == nullptr) {
      ADD_FAILURE() << "missing top port " << port_name;
      return nullptr;
    }

    sta::Pin* pin = db_network_->findPin(top_inst, port);
    if (pin == nullptr) {
      ADD_FAILURE() << "missing top pin " << port_name;
      return nullptr;
    }
    return pin;
  }

  sta::Net* flatNet(sta::Pin* pin) const
  {
    odb::dbNet* db_net = nullptr;
    if (db_network_->isTopLevelPort(pin)) {
      db_net = db_network_->flatNet(db_network_->term(pin));
    } else {
      db_net = db_network_->flatNet(pin);
    }
    if (db_net == nullptr) {
      ADD_FAILURE() << "missing flat net for " << db_network_->pathName(pin);
      return nullptr;
    }

    sta::Net* net = db_network_->dbToSta(db_net);
    if (net == nullptr) {
      ADD_FAILURE() << "missing sta net for " << db_net->getName();
      return nullptr;
    }
    return net;
  }

  void makeClock(const char* clock_name, sta::Pin* pin) const
  {
    sta::PinSet pins(db_network_);
    pins.insert(pin);

    const double period = sta_->units()->timeUnit()->userToSta(1.0);
    sta::FloatSeq waveform;
    waveform.push_back(0.0);
    waveform.push_back(period / 2.0);

    sta_->makeClock(
        clock_name, pins, false, period, waveform, "", sta_->cmdMode());
  }

  void resizeDff(const char* inst_name)
  {
    odb::dbInst* db_inst = block_->findInst(inst_name);
    ASSERT_NE(db_inst, nullptr) << "missing instance " << inst_name;

    sta::Instance* inst = db_network_->dbToSta(db_inst);
    ASSERT_NE(inst, nullptr) << "missing sta instance " << inst_name;

    sta::LibertyCell* dff_x2 = sta_->network()->findLibertyCell("DFF_X2");
    ASSERT_NE(dff_x2, nullptr);
    ASSERT_TRUE(resizer_.replaceCell(inst, dff_x2));
  }

  // Give every instance and top port a legal location so that
  // estimateWireParasitics() can build Steiner trees (it skips unplaced nets).
  void placeDesign()
  {
    odb::dbTechLayer* layer = block_->getTech()->findRoutingLayer(1);
    ASSERT_NE(layer, nullptr);

    int x = 100;
    for (odb::dbInst* inst : block_->getInsts()) {
      inst->setLocation(x, x);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      x += 100;
    }

    int y = 50;
    for (odb::dbBTerm* bterm : block_->getBTerms()) {
      odb::dbBPin* bpin = odb::dbBPin::create(bterm);
      odb::dbBox::create(bpin, layer, y, y, y + 10, y + 10);
      bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      y += 100;
    }
  }

  // True if the net's driver has a reduced (pi-Elmore) parasitic, i.e. wire
  // parasitics were actually estimated for it.
  bool hasPi(sta::Net* net) const
  {
    sta::PinSet* drivers = db_network_->drivers(net);
    if (drivers == nullptr || drivers->empty()) {
      return false;
    }
    const sta::Pin* drvr = *drivers->begin();
    sta::Parasitics* par
        = sta_->scenes().front()->parasitics(sta::MinMax::max());
    return par->findPiElmore(drvr, sta::RiseFall::rise(), sta::MinMax::max())
           != nullptr;
  }

  std::vector<sta::Net*> setupPlacedBufferChain(const int count = 48)
  {
    readVerilogAndSetup("TestEstimateParasitics.v");
    odb::dbMaster* buf = db_->findMaster("BUF_X1");
    odb::dbNet* prev = block_->findNet("d");
    std::vector<sta::Net*> nets;
    for (int i = 0; i < count; ++i) {
      const std::string idx = std::to_string(i);
      auto* inst = odb::dbInst::create(block_, buf, ("par_buf_" + idx).c_str());
      auto* out = odb::dbNet::create(block_, ("par_net_" + idx).c_str());
      inst->findITerm("A")->connect(prev);
      inst->findITerm("Z")->connect(out);
      if (i > 0) {
        nets.push_back(db_network_->dbToSta(prev));
      }
      prev = out;
    }
    placeDesign();
    sta::Scene* scene = sta_->scenes().front();
    ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, scene, 2.0e3, 1.5e-10);
    return nets;
  }

  void updateNets(const std::vector<sta::Net*>& nets, const int threads)
  {
    sta_->setThreadCount(threads);
    for (sta::Net* net : nets) {
      ep_.parasiticsInvalid(net);
    }
    ep_.updateParasitics();
  }
};

// Verifies that a net whose driver pin is held at a logic constant is skipped
// by updateParasitics(): its wire parasitics are not re-estimated, while an
// ordinary net in the same invalidation set is. A pin that is constant in every
// mode carries no parasitic-dependent timing.
TEST_F(TestEstimateParasitics, ConstantNetSkipsParasiticEstimation)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();
  ep_.estimateWireParasitics();

  // Hold the top data port at a constant in the only mode.
  sta::Pin* d_pin = findTopPin("d");
  ASSERT_NE(d_pin, nullptr);
  sta_->setCaseAnalysis(d_pin, sta::LogicValue::zero, sta_->cmdMode());
  ASSERT_TRUE(sta_->isConstant(d_pin, sta_->cmdMode()));

  sta::Net* d_net = flatNet(d_pin);
  sta::Net* q0_net = flatNet(findTopPin("q0"));
  ASSERT_NE(d_net, nullptr);
  ASSERT_NE(q0_net, nullptr);

  // Start from a clean slate so re-estimation is observable per net.
  sta_->scenes().front()->parasitics(sta::MinMax::max())->deleteParasitics();
  ASSERT_FALSE(hasPi(d_net));
  ASSERT_FALSE(hasPi(q0_net));

  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(d_net);
  ep_.parasiticsInvalid(q0_net);
  ep_.updateParasitics();

  // The ordinary net is re-estimated; the constant net is skipped.
  EXPECT_TRUE(hasPi(q0_net));
  EXPECT_FALSE(hasPi(d_net));
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies that a net whose driver pin has a set_disable_timing constraint is
// skipped by updateParasitics(): its wire parasitics are not re-estimated,
// while an ordinary net in the same invalidation set is.
TEST_F(TestEstimateParasitics, DisabledConstraintNetSkipsParasiticEstimation)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();
  ep_.estimateWireParasitics();

  // Disable timing on the top data port so its net is a skip candidate.
  sta::Pin* d_pin = findTopPin("d");
  ASSERT_NE(d_pin, nullptr);
  sta_->disable(d_pin, sta_->cmdSdc());

  sta::Net* d_net = flatNet(d_pin);
  sta::Net* q0_net = flatNet(findTopPin("q0"));
  ASSERT_NE(d_net, nullptr);
  ASSERT_NE(q0_net, nullptr);

  // Start from a clean slate so re-estimation is observable per net.
  sta_->scenes().front()->parasitics(sta::MinMax::max())->deleteParasitics();
  ASSERT_FALSE(hasPi(d_net));
  ASSERT_FALSE(hasPi(q0_net));

  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(d_net);
  ep_.parasiticsInvalid(q0_net);
  ep_.updateParasitics();

  // The ordinary net is re-estimated; the disabled net is skipped.
  EXPECT_TRUE(hasPi(q0_net));
  EXPECT_FALSE(hasPi(d_net));
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies that skippability is combined per mode: a pin that is timing
// irrelevant in every mode is skipped even when the reason differs across
// modes. Here d is constant in function mode and disabled in test mode; it is
// irrelevant in both, so its net must be skipped. A per-reason (all_constant ||
// all_disabled) check would wrongly re-estimate it.
TEST_F(TestEstimateParasitics, MixedConstantDisabledNetSkipsParasiticEstimation)
{
  readVerilogAndSetup("TestEstimateParasitics.v", false);

  // Two modes: d is constant only in function mode, disabled only in test mode.
  sta_->setCmdMode("function");
  sta::Mode* function_mode = sta_->cmdMode();
  sta_->setCmdMode("test");
  sta::Mode* test_mode = sta_->cmdMode();

  // Build the graph before adding constraints: disable() invalidates delays
  // through the delay calculator, which requires an existing graph.
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  placeDesign();

  sta::Pin* d_pin = findTopPin("d");
  ASSERT_NE(d_pin, nullptr);
  sta_->setCaseAnalysis(d_pin, sta::LogicValue::zero, function_mode);
  sta_->disable(d_pin, test_mode->sdc());
  ep_.estimateWireParasitics();
  ASSERT_TRUE(sta_->isConstant(d_pin, function_mode));
  ASSERT_FALSE(sta_->isConstant(d_pin, test_mode));

  sta::Net* d_net = flatNet(d_pin);
  sta::Net* q0_net = flatNet(findTopPin("q0"));
  ASSERT_NE(d_net, nullptr);
  ASSERT_NE(q0_net, nullptr);

  // Start from a clean slate so re-estimation is observable per net.
  sta_->scenes().front()->parasitics(sta::MinMax::max())->deleteParasitics();
  ASSERT_FALSE(hasPi(d_net));
  ASSERT_FALSE(hasPi(q0_net));

  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(d_net);
  ep_.parasiticsInvalid(q0_net);
  ep_.updateParasitics();

  // The ordinary net is re-estimated; the mixed-reason net is skipped.
  EXPECT_TRUE(hasPi(q0_net));
  EXPECT_FALSE(hasPi(d_net));
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies that an ideal clock net can be present in the incremental
// parasitic invalidation set without forcing STA delay invalidation.
//
// DFF resizing may mark the clock net parasitics invalid. For an ideal clock,
// those parasitics do not contribute to clock arrival/slew, so updateParasitics
// should skip both RC re-estimation and delaysInvalidFromFanin() for that net.
TEST_F(TestEstimateParasitics, IdealClockNetSkipsStaInvalidation)
{
  // Build a small clocked design and seed valid timing/parasitic state.
  readVerilogAndSetup("TestEstimateParasitics.v");
  sta_->updateTiming(true);

  // Use the default ideal clock from IntegratedFixture::initStaDefaultSdc().
  sta::Pin* clk_pin = findTopPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  sta::Net* clk_net = flatNet(clk_pin);
  ASSERT_NE(clk_net, nullptr);

  // Model the ECO source: resizing a DFF is the class of netlist edit that can
  // make the clock net appear in the parasitic invalidation set.
  resizeDff("reg0");

  // Clear any ordinary resize-related STA invalidation so the assertions below
  // measure only updateParasitics() side effects.
  sta_->updateTiming(true);
  ASSERT_TRUE(sta_->search()->arrivalsValid());

  // Seed the exact condition under test: an ideal clock net is pending in
  // EstimateParasitics' incremental invalidation set.
  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(clk_net);
  ASSERT_TRUE(ep_.hasParasiticsInvalid());

  ep_.updateParasitics();

  // A regression calls sta_->delaysInvalidFromFanin(clk_net), which invalidates
  // the top clock port and every ideal CK load vertex.
  EXPECT_TRUE(sta_->search()->arrivalsValid());
  ep_.setIncrementalParasiticsEnabled(false);
}

// A supply net is never pending: removing or inserting a buffer touches its
// power pins, and updateParasitics() would then invalidate delays from the
// fanin of every power pin in the design, once per edit.
TEST_F(TestEstimateParasitics, SupplyNetIsNotInvalidated)
{
  readVerilogAndSetup("TestEstimateParasitics.v");

  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSpecial();
  vdd->setSigType(odb::dbSigType::POWER);
  int power_pins = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (iterm->getSigType() == odb::dbSigType::POWER) {
        iterm->connect(vdd);
        power_pins++;
      }
    }
  }
  ASSERT_GT(power_pins, 0);
  sta::Net* vdd_net = db_network_->dbToSta(vdd);
  ASSERT_NE(vdd_net, nullptr);

  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(vdd_net);
  EXPECT_FALSE(ep_.hasParasiticsInvalid());

  // A signal net is still pending.
  sta::Net* d_net = flatNet(findTopPin("d"));
  ASSERT_NE(d_net, nullptr);
  ep_.parasiticsInvalid(d_net);
  EXPECT_TRUE(ep_.hasParasiticsInvalid());
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies multi-mode ideal-clock classification for scan clocks.
//
// The original implementation rejected a pin if isIdealClock(pin, mode) was
// false in any mode. That is wrong for scan clocks that are only created in a
// test mode: the scan pin is not a clock in function mode, so that mode must be
// ignored. The fixed logic first checks isClock(pin, mode), then requires ideal
// status only in modes where the pin is actually a clock.
TEST_F(TestEstimateParasitics, ScanClockIdealOnlyInTestMode)
{
  // Do not create the default SDC. This test constructs function/test modes
  // explicitly so scan_clk is intentionally absent from function mode.
  readVerilogAndSetup("TestEstimateParasitics.v", false);

  // Create two modes, but create scan_clk only in test mode.
  sta_->setCmdMode("function");
  sta::Mode* function_mode = sta_->cmdMode();
  sta_->setCmdMode("test");
  sta::Mode* test_mode = sta_->cmdMode();

  sta::Pin* scan_clk_pin = findTopPin("scan_clk");
  ASSERT_NE(scan_clk_pin, nullptr);
  makeClock("scan_clk", scan_clk_pin);

  // This is the exact multi-mode condition being guarded:
  // scan_clk is not a function-mode clock, but it is an ideal test-mode clock.
  ASSERT_FALSE(sta_->isClock(scan_clk_pin, function_mode));
  ASSERT_TRUE(sta_->isClock(scan_clk_pin, test_mode));
  ASSERT_TRUE(sta_->isIdealClock(scan_clk_pin, test_mode));

  // Build timing/parasitics after the mode-specific clock setup is complete.
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Net* scan_clk_net = flatNet(scan_clk_pin);
  ASSERT_NE(scan_clk_net, nullptr);

  // Isolate the invalidation caused by updateParasitics().
  ASSERT_TRUE(sta_->search()->arrivalsValid());

  // Seed the scan clock net as invalid. A buggy all-modes ideal-clock check
  // treats this net as non-ideal because function mode has no scan clock.
  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(scan_clk_net);
  ASSERT_TRUE(ep_.hasParasiticsInvalid());

  ep_.updateParasitics();

  // If non-clock modes are not ignored, updateParasitics() invalidates the
  // scan clock port and scan_reg/CK through delaysInvalidFromFanin().
  EXPECT_TRUE(sta_->search()->arrivalsValid());
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies that the nets updateParasiticsForObserver() estimates early stay in
// pendingNetCount() until the next updateParasitics(), so an observer that
// reads timing between repair steps leaves the count a caller reads unchanged.
TEST_F(TestEstimateParasitics, ObserverUpdateKeepsNetsPending)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();
  ep_.estimateWireParasitics();

  sta::Net* d_net = flatNet(findTopPin("d"));
  sta::Net* q0_net = flatNet(findTopPin("q0"));
  ASSERT_NE(d_net, nullptr);
  ASSERT_NE(q0_net, nullptr);

  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  ep_.parasiticsInvalid(d_net);
  EXPECT_EQ(ep_.pendingNetCount(), 1u);

  // The observer estimates d, which stays pending.
  ep_.updateParasiticsForObserver();
  EXPECT_TRUE(ep_.parasiticsValid());
  EXPECT_EQ(ep_.pendingNetCount(), 1u);

  // A pending net invalid again counts once.
  ep_.parasiticsInvalid(d_net);
  ep_.parasiticsInvalid(q0_net);
  EXPECT_EQ(ep_.pendingNetCount(), 2u);
  ep_.updateParasiticsForObserver();
  EXPECT_EQ(ep_.pendingNetCount(), 2u);

  // ensureWireParasitic() settles a pending net as it settles an invalid one.
  sta::PinSet* q0_drivers = db_network_->drivers(q0_net);
  ASSERT_TRUE(q0_drivers != nullptr && !q0_drivers->empty());
  ep_.ensureWireParasitic(*q0_drivers->begin(), q0_net);
  EXPECT_EQ(ep_.pendingNetCount(), 1u);

  // updateParasitics() settles every pending net.
  ep_.updateParasitics();
  EXPECT_EQ(ep_.pendingNetCount(), 0u);
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies that wire RC values are stored per chip: chip-specific values take
// precedence over the defaults, and chips without an entry use the defaults.
TEST_F(TestEstimateParasitics, WireRcPerTech)
{
  readVerilogAndSetup("TestEstimateParasitics.v");

  sta::Scene* scene = sta_->scenes().front();
  odb::dbChip* chip1 = db_->getChip();
  ASSERT_NE(chip1, nullptr);

  // A null tech sets the default values used by techs without an entry.
  ep_.initChip(chip1);
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 2.0e3, 2.0e-10);
  ep_.setHWireClkRC(nullptr, scene, 5.0e3, 5.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 5.0e3, 5.0e-10);
  EXPECT_DOUBLE_EQ(ep_.wireSignalHResistance(scene), 1.0e3);
  EXPECT_DOUBLE_EQ(ep_.wireSignalVCapacitance(scene), 2.0e-10);

  // A second technology with tech-specific values, used by a second chip.
  loadTechAndLib(
      "tech2", "lib2", getFilePath("_main/test/Nangate45/Nangate45.lef"));
  odb::dbTech* tech2 = db_->findTech("tech2");
  ASSERT_NE(tech2, nullptr);
  odb::dbChip* chip2 = odb::dbChip::create(
      db_.get(), tech2, "chip2", odb::dbChip::ChipType::DIE);
  ASSERT_NE(chip2, nullptr);
  odb::dbBlock::create(chip2, "chip2_block");
  ep_.setHWireSignalRC(tech2, scene, 3.0e3, 3.0e-10);
  ep_.setVWireSignalRC(tech2, scene, 4.0e3, 4.0e-10);

  // The tech-specific values do not leak into the default-valued tech.
  EXPECT_DOUBLE_EQ(ep_.wireSignalHResistance(scene), 1.0e3);

  // Rebinding to the second chip resolves tech2's signal values; its unset
  // clock values fall back to the defaults independently.
  ep_.initChip(chip2);
  EXPECT_DOUBLE_EQ(ep_.wireSignalHResistance(scene), 3.0e3);
  EXPECT_DOUBLE_EQ(ep_.wireSignalVCapacitance(scene), 4.0e-10);
  EXPECT_DOUBLE_EQ(ep_.wireClkHResistance(scene), 5.0e3);

  // Rebinding back to a chip whose tech has no entry falls back to defaults.
  ep_.initChip(chip1);
  EXPECT_DOUBLE_EQ(ep_.wireSignalHResistance(scene), 1.0e3);
  EXPECT_DOUBLE_EQ(ep_.wireSignalVResistance(scene), 2.0e3);
}

// Verifies that restoring routing guides during ECO rollback (undoEco ->
// inDbNetPostGuideRestore) invalidates the net in EstimateParasitics so
// updateParasitics() re-extracts STA parasitics for the restored route rather
// than leaving stale parasitics from the rolled-back reroute.
TEST_F(TestEstimateParasitics, GuideRestoreUndoEcoUpdatesParasitics)
{
  readVerilogAndSetup("TestEstimateParasitics.v");

  odb::dbTech* tech = block_->getTech();
  const int dbu = tech->getDbUnitsPerMicron();
  const int die_w = 60 * dbu;
  const int die_h = 60 * dbu;
  block_->setDieArea(odb::Rect(0, 0, die_w, die_h));

  // Place instances far apart so routes have substantial wire resistance.
  auto placeInst = [&](const char* name, int x_um, int y_um) {
    odb::dbInst* inst = block_->findInst(name);
    ASSERT_NE(inst, nullptr);
    inst->setLocation(x_um * dbu, y_um * dbu);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placeInst("reg0", 5, 5);
  placeInst("reg1", 45, 45);
  placeInst("scan_reg", 45, 5);

  odb::dbTechLayer* m1 = tech->findRoutingLayer(1);
  ASSERT_NE(m1, nullptr);
  auto placePort = [&](const char* name, int x_um, int y_um) {
    odb::dbBTerm* bterm = block_->findBTerm(name);
    ASSERT_NE(bterm, nullptr);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbBox::create(
        bpin, m1, x_um * dbu, y_um * dbu, x_um * dbu + 200, y_um * dbu + 200);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placePort("d", 5, 45);
  placePort("q0", 50, 5);
  placePort("q1", 50, 45);
  placePort("qs", 50, 25);
  placePort("clk", 25, 5);
  placePort("scan_clk", 25, 45);

  // Create routing tracks on metal1..metal6 so global_route can run.
  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    const int pitch = std::max(layer->getPitch(), 280);
    odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, layer);
    grid->addGridPatternX(pitch / 2, die_w / pitch, pitch);
    grid->addGridPatternY(pitch / 2, die_h / pitch, pitch);
  }

  // Give lower layers 10x higher wire resistance than upper layers so
  // rerouting onto upper layers produces an unambiguous change in STA Elmore.
  sta::Scene* scene = sta_->scenes().front();
  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    const double res = (l <= 4) ? 1.0e8 : 1.0e7;  // Ohm/m
    ep_.setLayerRC(layer, scene, res, 1.0e-10);
    if (odb::dbTechLayer* cut = layer->getUpperLayer()) {
      ep_.setLayerRC(cut, scene, 1.0, 0.0);
    }
  }

  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(6);
  grt_.globalRoute(/*save_guides=*/true);
  ep_.estimateParasitics(ParasiticsSrc::kGlobalRouting);

  odb::dbNet* q0_db_net = block_->findNet("q0");
  ASSERT_NE(q0_db_net, nullptr);
  sta::Net* q0_sta_net = db_network_->dbToSta(q0_db_net);
  ASSERT_NE(q0_sta_net, nullptr);
  sta::PinSet* drivers = db_network_->drivers(q0_sta_net);
  ASSERT_TRUE(drivers != nullptr && !drivers->empty());
  const sta::Pin* drvr_pin = *drivers->begin();
  const sta::Pin* load_pin = findTopPin("q0");
  ASSERT_NE(load_pin, nullptr);

  auto getElmore = [&]() -> float {
    sta::Parasitics* par = scene->parasitics(sta::MinMax::max());
    sta::Parasitic* pi = par->findPiElmore(
        drvr_pin, sta::RiseFall::rise(), sta::MinMax::max());
    EXPECT_NE(pi, nullptr);
    if (pi == nullptr) {
      return 0.0f;
    }
    float elmore = 0.0f;
    bool exists = false;
    par->findElmore(pi, load_pin, elmore, exists);
    EXPECT_TRUE(exists);
    return elmore;
  };

  const float elmore_orig = getElmore();
  ASSERT_GT(elmore_orig, 0.0f);

  {
    IncrementalParasiticsGuard guard(&ep_);
    odb::dbDatabase::beginEco(block_);

    // Reroute q0 onto upper low-resistance layers inside the ECO transaction.
    grt_.setResistanceAware(true);
    grt_.addDirtyNet(q0_db_net);
    grt_.setNetIsResAware(q0_db_net, true);
    ep_.parasiticsInvalid(q0_db_net);
    ep_.updateParasitics();

    const float elmore_rerouted = getElmore();
    ASSERT_GT(elmore_rerouted, 0.0f);
    EXPECT_LT(elmore_rerouted, elmore_orig * 0.5f);

    // Roll back the reroute via undoEco. The guide-restore callback must mark
    // the net invalid in EstimateParasitics.
    odb::dbDatabase::undoEco(block_);
    EXPECT_TRUE(ep_.hasParasiticsInvalid());

    // Re-extract parasitics from the restored guides and verify STA Elmore
    // delay is the pre-ECO route's: the restored route is the same route,
    // split into the same segments, so the estimate must not move.
    ep_.updateParasitics();
    EXPECT_FALSE(ep_.hasParasiticsInvalid());

    const float elmore_restored = getElmore();
    EXPECT_GT(elmore_restored, elmore_rerouted * 2.0f);
    EXPECT_FLOAT_EQ(elmore_restored, elmore_orig);
  }
}

// Verifies that makeWireParasitic() uses the clock layer RC when is_clk is set
// and the signal layer RC otherwise.
TEST_F(TestEstimateParasitics, MakeWireParasiticLayerRc)
{
  readVerilogAndSetup("TestEstimateParasitics.v");

  sta::Scene* scene = sta_->scenes().front();
  ep_.initChip(db_->getChip());
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setHWireClkRC(nullptr, scene, 2.0e2, 3.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 2.0e2, 3.0e-10);

  sta::Pin* drvr = db_network_->findPin("reg0/Q");
  ASSERT_NE(drvr, nullptr);
  sta::Pin* load = findTopPin("q0");
  ASSERT_NE(load, nullptr);
  sta::Net* net = flatNet(load);
  ASSERT_NE(net, nullptr);

  constexpr double kLength = 1.0e-4;  // meters
  sta::Parasitics* parasitics = scene->parasitics(sta::MinMax::max());

  // Total ground capacitance and resistance of a parasitic network.
  const auto totals
      = [&](const sta::Parasitic* network, double& cap, double& res) {
          cap = 0.0;
          res = 0.0;
          for (const sta::ParasiticNode* node : parasitics->nodes(network)) {
            cap += parasitics->nodeGndCap(node);
          }
          for (const sta::ParasiticResistor* resistor :
               parasitics->resistors(network)) {
            res += parasitics->value(resistor);
          }
        };

  double signal_cap = 0.0;
  double signal_res = 0.0;
  ep_.makeWireParasitic(net, drvr, load, kLength, scene);
  const sta::Parasitic* signal_network = parasitics->findParasiticNetwork(net);
  ASSERT_NE(signal_network, nullptr);
  totals(signal_network, signal_cap, signal_res);
  parasitics->deleteParasitics(net);

  double clk_cap = 0.0;
  double clk_res = 0.0;
  ep_.makeWireParasitic(net, drvr, load, kLength, scene, /*is_clk=*/true);
  const sta::Parasitic* clk_network = parasitics->findParasiticNetwork(net);
  ASSERT_NE(clk_network, nullptr);
  totals(clk_network, clk_cap, clk_res);
  parasitics->deleteParasitics(net);

  const double exp_signal_cap = kLength * ep_.wireSignalCapacitance(scene);
  const double exp_signal_res = kLength * ep_.wireSignalResistance(scene);
  const double exp_clk_cap = kLength * ep_.wireClkCapacitance(scene);
  const double exp_clk_res = kLength * ep_.wireClkResistance(scene);
  ASSERT_NE(exp_signal_cap, exp_clk_cap);
  ASSERT_NE(exp_signal_res, exp_clk_res);

  EXPECT_NEAR(signal_cap, exp_signal_cap, exp_signal_cap * 1e-6);
  EXPECT_NEAR(signal_res, exp_signal_res, exp_signal_res * 1e-6);
  EXPECT_NEAR(clk_cap, exp_clk_cap, exp_clk_cap * 1e-6);
  EXPECT_NEAR(clk_res, exp_clk_res, exp_clk_res * 1e-6);
}

// Verifies parallel updateParasitics() matches single-threaded PiElmore values.
TEST_F(TestEstimateParasitics, ParallelUpdateParasiticsMatchesSingleThreaded)
{
  const auto nets = setupPlacedBufferChain();
  sta::Parasitics* par = sta_->scenes().front()->parasitics(sta::MinMax::max());
  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  auto run = [&](const int threads) {
    par->deleteParasitics();
    updateNets(nets, threads);
    std::vector<std::tuple<float, float, float>> pi_vals;
    for (sta::Net* net : nets) {
      const sta::Pin* drvr = *db_network_->drivers(net)->begin();
      sta::Parasitic* pi
          = par->findPiElmore(drvr, sta::RiseFall::rise(), sta::MinMax::max());
      EXPECT_NE(pi, nullptr);
      std::tuple<float, float, float> v{0.0f, 0.0f, 0.0f};
      par->piModel(pi, std::get<0>(v), std::get<1>(v), std::get<2>(v));
      pi_vals.push_back(v);
    }
    return pi_vals;
  };
  EXPECT_EQ(run(1), run(4));
  ep_.setIncrementalParasiticsEnabled(false);
}

// A driver-only net must keep the same prima network serially and in parallel.
TEST_F(TestEstimateParasitics, DriverOnlyNetSerialMatchesParallelPrima)
{
  const auto nets = setupPlacedBufferChain();
  sta_->setArcDelayCalc("prima");
  sta_->setThreadCount(1);
  ep_.estimateWireParasitics();
  sta::Parasitics* par = sta_->scenes().front()->parasitics(sta::MinMax::max());
  ep_.setIncrementalParasiticsEnabled(true);
  const sta::Pin* drvr
      = db_network_->dbToSta(block_->findInst("par_buf_10")->findITerm("Z"));
  block_->findInst("par_buf_11")->findITerm("A")->disconnect();
  ASSERT_NE(par->findParasiticNetwork(drvr), nullptr);
  updateNets(nets, 1);
  const bool serial = par->findParasiticNetwork(drvr) != nullptr;
  updateNets(nets, 4);
  const bool parallel = par->findParasiticNetwork(drvr) != nullptr;
  EXPECT_EQ(serial, parallel);
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies spefRead() resets stale parasitics_src_ and clears any nets marked
// invalid by netlist edits after an earlier estimate_parasitics call, so the
// next IncrementalParasiticsGuard does not fail with EST-0104.
TEST_F(TestEstimateParasitics, SpefReadClearsSourceAndInvalidNets)
{
  setupPlacedBufferChain();
  ep_.estimateParasitics(ParasiticsSrc::kPlacement);
  ASSERT_EQ(ep_.getParasiticsSrc(), ParasiticsSrc::kPlacement);

  // Trigger OdbCallBack::inDbITermPostDisconnect/Connect while db_cbk_ is
  // attached after estimateParasitics().
  odb::dbITerm* load_iterm = block_->findInst("par_buf_11")->findITerm("A");
  odb::dbNet* net = load_iterm->getNet();
  ASSERT_NE(net, nullptr);
  load_iterm->disconnect();
  load_iterm->connect(net);
  ASSERT_TRUE(ep_.hasParasiticsInvalid());

  // Also defer an ideal clock net via IncrementalParasiticsGuard so spefRead()
  // must clear deferred_ideal_clock_nets_ as well.
  sta::Scene* scene = sta_->scenes().front();
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta::Pin* clk_pin = findTopPin("clk");
  sta::Net* clk_net = flatNet(clk_pin);
  ASSERT_NE(clk_net, nullptr);
  {
    IncrementalParasiticsGuard guard(&ep_);
    ep_.parasiticsInvalid(clk_net);
    guard.update();
    ASSERT_FALSE(ep_.hasValidWireParasitic(clk_pin, clk_net));
    ep_.spefRead();
    EXPECT_TRUE(ep_.hasValidWireParasitic(clk_pin, clk_net));
  }
  EXPECT_EQ(ep_.getParasiticsSrc(), ParasiticsSrc::kNone);
  EXPECT_FALSE(ep_.hasParasiticsInvalid());
  EXPECT_EQ(ep_.pendingNetCount(), 0);
  EXPECT_TRUE(ep_.hasValidWireParasitic(clk_pin, clk_net));
  EXPECT_STREQ(ep_.parasiticsSource(), "spef");

  // IncrementalParasiticsGuard after spefRead() (no IncrementalGRoute) must
  // still flush dirty pin access on exit so post-DRT swaps do not leave
  // pin_access_idx_ == -1.
  struct StubPinAccessService : public drt::PinAccessService
  {
    int updates = 0;
    void updateDirtyPinAccess() override { ++updates; }
  } stub_pa;
  service_registry_.provide<drt::PinAccessService>(&stub_pa);
  EXPECT_NO_THROW({ IncrementalParasiticsGuard guard(&ep_); });
  EXPECT_EQ(stub_pa.updates, 1);

  // If spefRead() resets parasitics_src_ while an IncrementalParasiticsGuard
  // owns an IncrementalGRoute, the guard destructor must still free it.
  ep_.setParasiticsSrc(ParasiticsSrc::kDetailedRouting);
  {
    IncrementalParasiticsGuard guard(&ep_);
    ASSERT_NE(ep_.getIncrementalGRT(), nullptr);
    ep_.spefRead();
  }
  EXPECT_EQ(ep_.getIncrementalGRT(), nullptr);
  EXPECT_EQ(stub_pa.updates, 2);
  service_registry_.withdraw<drt::PinAccessService>(&stub_pa);
}

TEST_F(TestEstimateParasitics, ClearLayersReplacesAndPreservesFallback)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();
  sta_->setArcDelayCalc("prima");
  ep_.setParasiticsSrc(ParasiticsSrc::kPlacement);

  odb::dbTech* tech = block_->getTech();
  odb::dbTechLayer* m1 = tech->findLayer("metal1");
  odb::dbTechLayer* m2 = tech->findLayer("metal2");
  odb::dbTechLayer* m3 = tech->findLayer("metal3");
  odb::dbTechLayer* m4 = tech->findLayer("metal4");
  ASSERT_NE(m1, nullptr);
  ASSERT_NE(m2, nullptr);
  ASSERT_NE(m3, nullptr);
  ASSERT_NE(m4, nullptr);

  sta::Scene* scene = sta_->scenes().front();
  ep_.setLayerRC(m1, scene, 1.0e3, 1.0e-10);
  ep_.setLayerRC(tech->findLayer("via1"), scene, 10.0, 0.0);
  ep_.setLayerRC(tech->findLayer("via2"), scene, 100.0, 0.0);
  ep_.setLayerRC(tech->findLayer("via3"), scene, 1000.0, 0.0);
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setHWireClkRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 1.0e3, 1.0e-10);

  odb::dbNet* sig_db_net = block_->findNet("q0");
  odb::dbNet* clk_db_net = block_->findNet("q1");
  ASSERT_NE(sig_db_net, nullptr);
  ASSERT_NE(clk_db_net, nullptr);
  clk_db_net->setSigType(odb::dbSigType::CLOCK);
  sta::Net* sig_net = db_network_->dbToSta(sig_db_net);
  sta::Net* clk_net = db_network_->dbToSta(clk_db_net);
  sta::Pin* sig_pin = findTopPin("q0");
  sta::Pin* clk_pin = findTopPin("q1");

  auto pin_via_res = [&](sta::Net* net, const sta::Pin* pin) {
    ep_.estimateWireParasitics();
    sta::Parasitics* par = scene->parasitics(sta::MinMax::max());
    const sta::Parasitic* network = par->findParasiticNetwork(net);
    EXPECT_NE(network, nullptr);
    const sta::ParasiticNode* pin_node = par->findParasiticNode(network, pin);
    EXPECT_NE(pin_node, nullptr);
    for (const sta::ParasiticResistor* res : par->resistors(network)) {
      if (par->node1(res) == pin_node || par->node2(res) == pin_node) {
        return static_cast<double>(par->value(res));
      }
    }
    return -1.0;
  };

  ep_.clearSignalLayers(nullptr);
  ep_.clearClkLayers(nullptr);
  ep_.clearSignalLayers(tech);
  ep_.clearClkLayers(tech);

  ep_.addSignalLayer(nullptr, m2);
  ep_.addClkLayer(nullptr, m2);
  EXPECT_DOUBLE_EQ(pin_via_res(sig_net, sig_pin), 10.0);
  EXPECT_DOUBLE_EQ(pin_via_res(clk_net, clk_pin), 10.0);

  ep_.clearSignalLayers(nullptr);
  ep_.addSignalLayer(nullptr, m4);
  EXPECT_DOUBLE_EQ(pin_via_res(sig_net, sig_pin), 1110.0);
  EXPECT_DOUBLE_EQ(pin_via_res(clk_net, clk_pin), 10.0);

  ep_.clearClkLayers(nullptr);
  ep_.addClkLayer(nullptr, m3);
  EXPECT_DOUBLE_EQ(pin_via_res(sig_net, sig_pin), 1110.0);
  EXPECT_DOUBLE_EQ(pin_via_res(clk_net, clk_pin), 110.0);

  ep_.addSignalLayer(tech, m2);
  ep_.addClkLayer(tech, m2);
  EXPECT_DOUBLE_EQ(pin_via_res(sig_net, sig_pin), 10.0);
  EXPECT_DOUBLE_EQ(pin_via_res(clk_net, clk_pin), 10.0);
  ep_.clearSignalLayers(tech);
  EXPECT_DOUBLE_EQ(pin_via_res(sig_net, sig_pin), 1110.0);
  EXPECT_DOUBLE_EQ(pin_via_res(clk_net, clk_pin), 10.0);
  ep_.clearClkLayers(tech);
  EXPECT_DOUBLE_EQ(pin_via_res(sig_net, sig_pin), 1110.0);
  EXPECT_DOUBLE_EQ(pin_via_res(clk_net, clk_pin), 110.0);
}

// Verifies that estimateWireParasitics() estimates Steiner wire RC on ideal
// clock nets (up to the high-fanout term cap) using the same isNonLeafClock()
// RC selection as post-CTS (signal RC on leaf clock nets, clock RC on non-leaf
// USE CLOCK nets), while preserving identical ideal-clock timing.
TEST_F(TestEstimateParasitics, IdealClocksEstimateWireCapAndPreserveTiming)
{
  // Linked without hierarchy, because the clock buffer is added through the
  // flat nets alone.
  readVerilogAndSetup("TestEstimateParasitics.v",
                      /* init_default_sdc */ true,
                      /* hierarchy */ false);

  // Insert a clock buffer so clk (USE CLOCK, non-leaf) and clk_leaf (leaf) can
  // both be exercised as ideal clocks.
  odb::dbNet* clk_db_net = block_->findNet("clk");
  ASSERT_NE(clk_db_net, nullptr);
  clk_db_net->setSigType(odb::dbSigType::CLOCK);
  odb::dbNet* clk_leaf_db_net = odb::dbNet::create(block_, "clk_leaf");
  clk_leaf_db_net->setSigType(odb::dbSigType::CLOCK);
  for (const char* reg_name : {"reg0", "reg1"}) {
    odb::dbITerm* ck = block_->findInst(reg_name)->findITerm("CK");
    ck->disconnect();
    ck->connect(clk_leaf_db_net);
  }
  odb::dbMaster* buf_master = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_master, nullptr);
  odb::dbInst* clk_buf = odb::dbInst::create(block_, buf_master, "clk_buf");
  clk_buf->findITerm("A")->connect(clk_db_net);
  clk_buf->findITerm("Z")->connect(clk_leaf_db_net);

  placeDesign();

  sta::Scene* scene = sta_->scenes().front();
  sta::Pin* clk_pin = findTopPin("clk");
  sta::Pin* d_pin = findTopPin("d");
  ASSERT_NE(clk_pin, nullptr);
  ASSERT_NE(d_pin, nullptr);
  sta::Net* clk_net = flatNet(clk_pin);
  sta::Net* clk_leaf_net = db_network_->dbToSta(clk_leaf_db_net);
  sta::Net* d_net = flatNet(d_pin);
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(clk_leaf_net, nullptr);
  ASSERT_NE(d_net, nullptr);

  // Set distinct signal and clock wire capacitances so we can verify leaf ideal
  // clock nets use signal RC and non-leaf USE CLOCK nets use clock RC.
  const double sig_cap_per_m = 1.0e-10;
  const double clk_cap_per_m = 3.0e-10;
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, sig_cap_per_m);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e3, sig_cap_per_m);
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, clk_cap_per_m);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, clk_cap_per_m);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  const float wns_initial = sta_->worstSlack(sta::MinMax::max());
  EXPECT_TRUE(hasPi(clk_net));
  EXPECT_TRUE(hasPi(clk_leaf_net));
  EXPECT_TRUE(hasPi(d_net));

  float trunk_pin_cap = 0.0f;
  float trunk_wire_cap = 0.0f;
  sta_->connectedCap(
      clk_net, scene, sta::MinMax::max(), trunk_pin_cap, trunk_wire_cap);
  EXPECT_GT(trunk_wire_cap, 0.0f);

  float leaf_pin_cap = 0.0f;
  float leaf_wire_cap = 0.0f;
  sta_->connectedCap(
      clk_leaf_net, scene, sta::MinMax::max(), leaf_pin_cap, leaf_wire_cap);
  EXPECT_GT(leaf_wire_cap, 0.0f);

  // Double clock wire cap: only the non-leaf USE CLOCK net's wire cap doubles;
  // the leaf clock net keeps its signal RC wire cap, and ideal-clock timing is
  // unchanged.
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, 2.0 * clk_cap_per_m);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, 2.0 * clk_cap_per_m);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  EXPECT_FLOAT_EQ(sta_->worstSlack(sta::MinMax::max()), wns_initial);

  float trunk_wire_cap_2x = 0.0f;
  sta_->connectedCap(
      clk_net, scene, sta::MinMax::max(), trunk_pin_cap, trunk_wire_cap_2x);
  EXPECT_NEAR(trunk_wire_cap_2x, 2.0 * trunk_wire_cap, trunk_wire_cap * 1e-6);

  float leaf_wire_cap_after = 0.0f;
  sta_->connectedCap(clk_leaf_net,
                     scene,
                     sta::MinMax::max(),
                     leaf_pin_cap,
                     leaf_wire_cap_after);
  EXPECT_FLOAT_EQ(leaf_wire_cap_after, leaf_wire_cap);
}

// Verifies that incremental updateParasitics() re-estimates ideal clock wire RC
// after a clock sink edit (so report_power after repair_design/repair_timing
// still sees clock wire cap) while still skipping ideal clock STA delay
// invalidation.
TEST_F(TestEstimateParasitics,
       IdealClocksUpdateParasiticsReestimatesAndSkipsStaInvalidation)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();

  sta::Scene* scene = sta_->scenes().front();
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Pin* clk_pin = findTopPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  sta::Net* clk_net = flatNet(clk_pin);
  ASSERT_NE(clk_net, nullptr);
  ASSERT_TRUE(hasPi(clk_net));

  ep_.setIncrementalParasiticsEnabled(true);
  resizeDff("reg0");
  // Resizing a clock sink invalidates clk_net; updateParasitics() restores its
  // reduced parasitics so subsequent report_power still counts clock wire cap.
  ep_.updateParasitics();
  EXPECT_TRUE(hasPi(clk_net));
  sta_->updateTiming(true);
  ASSERT_TRUE(sta_->search()->arrivalsValid());

  ep_.parasiticsInvalid(clk_net);
  ASSERT_TRUE(ep_.hasParasiticsInvalid());

  ep_.updateParasitics();
  EXPECT_TRUE(hasPi(clk_net));
  EXPECT_TRUE(sta_->search()->arrivalsValid());
  ep_.setIncrementalParasiticsEnabled(false);
}

// Verifies that inside IncrementalParasiticsGuard, intermediate
// updateParasitics() calls defer ideal clock re-estimation (avoiding repeated
// Steiner/RC rebuilds on every DFF resize) while flushing deferred ideal clock
// nets once when the guard exits so subsequent report_power still counts clock
// wire cap.
TEST_F(TestEstimateParasitics, IdealClocksDeferInGuardAndFlushOnGuardExit)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();

  sta::Scene* scene = sta_->scenes().front();
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Net* clk_net = flatNet(findTopPin("clk"));
  sta::Net* d_net = flatNet(findTopPin("d"));
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(d_net, nullptr);
  ASSERT_TRUE(hasPi(clk_net));

  {
    IncrementalParasiticsGuard guard(&ep_);
    resizeDff("reg0");
    // Mid-pass update rebuilds signal nets immediately but defers clk_net.
    guard.update();
    EXPECT_TRUE(hasPi(d_net));
    EXPECT_FALSE(hasPi(clk_net));
  }
  // Guard exit flushes deferred ideal clock nets once.
  EXPECT_TRUE(hasPi(clk_net));
}

// Verifies that very high-fanout ideal clock nets (e.g., ungated pre-CTS clock
// trunks) are skipped by estimateWireParasitics() to avoid Steiner/reduction
// runtime blowups, while ordinary nets are still estimated.
TEST_F(TestEstimateParasitics, IdealClocksSkipHighFanout)
{
  readVerilogAndSetup("TestEstimateParasitics.v");

  odb::dbMaster* dff_master = db_->findMaster("DFF_X1");
  ASSERT_NE(dff_master, nullptr);
  odb::dbNet* clk_db_net = block_->findNet("clk");
  ASSERT_NE(clk_db_net, nullptr);
  for (int i = 0; i < 2001; ++i) {
    odb::dbInst* inst = odb::dbInst::create(
        block_, dff_master, ("hf_ff_" + std::to_string(i)).c_str());
    inst->findITerm("CK")->connect(clk_db_net);
  }
  placeDesign();

  sta::Scene* scene = sta_->scenes().front();
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);

  ep_.estimateWireParasitics();

  sta::Net* clk_net = flatNet(findTopPin("clk"));
  sta::Net* d_net = flatNet(findTopPin("d"));
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(d_net, nullptr);
  EXPECT_FALSE(hasPi(clk_net));
  EXPECT_TRUE(hasPi(d_net));
}

TEST_F(TestEstimateParasitics, HasValidWireParasiticMatchesEnsureNoOp)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  placeDesign();
  sta::Net* net = flatNet(findTopPin("q0"));
  ASSERT_NE(net, nullptr);
  const sta::Pin* drvr = *db_network_->drivers(net)->begin();

  // Before estimation, parasitics are absent.
  EXPECT_FALSE(ep_.hasValidWireParasitic(drvr, net));

  sta::Scene* scene = sta_->scenes().front();
  ep_.setHWireSignalRC(nullptr, scene, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scene, 2.0e3, 1.5e-10);
  ep_.estimateParasitics(ParasiticsSrc::kPlacement);
  ep_.setIncrementalParasiticsEnabled(true);
  EXPECT_TRUE(ep_.hasValidWireParasitic(drvr, net));
  EXPECT_FALSE(ep_.ensureWireParasitic(drvr, net));

  // Clearing reduced parasitics keeps the container non-null without pi-Elmore.
  sta_->scenes().front()->parasitics(sta::MinMax::max())->deleteParasitics();
  EXPECT_FALSE(ep_.hasValidWireParasitic(drvr, net));
  EXPECT_TRUE(ep_.ensureWireParasitic(drvr, net));
  EXPECT_TRUE(ep_.hasValidWireParasitic(drvr, net));

  // Observer-estimated nets still need ensureWireParasitic() to clear tracking.
  ep_.parasiticsInvalid(net);
  ep_.updateParasiticsForObserver();
  EXPECT_FALSE(ep_.hasValidWireParasitic(drvr, net));
  EXPECT_FALSE(ep_.ensureWireParasitic(drvr, net));
  EXPECT_TRUE(ep_.hasValidWireParasitic(drvr, net));

  // Invalidated nets are re-estimated by ensureWireParasitic().
  ep_.parasiticsInvalid(net);
  EXPECT_FALSE(ep_.hasValidWireParasitic(drvr, net));
  EXPECT_TRUE(ep_.ensureWireParasitic(drvr, net));
  EXPECT_TRUE(ep_.hasValidWireParasitic(drvr, net));
  ep_.setIncrementalParasiticsEnabled(false);

  // Deferred ideal clock nets keep their old pi-Elmore until flushed.
  ep_.setHWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.setVWireClkRC(nullptr, scene, 5.0e2, 2.0e-10);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta::Pin* clk_pin = findTopPin("clk");
  sta::Net* clk_net = flatNet(clk_pin);
  ASSERT_NE(clk_net, nullptr);
  ASSERT_TRUE(hasPi(clk_net));
  {
    IncrementalParasiticsGuard guard(&ep_);
    ep_.parasiticsInvalid(clk_net);
    guard.update();
    ASSERT_TRUE(hasPi(clk_net));
    EXPECT_FALSE(ep_.hasValidWireParasitic(clk_pin, clk_net));
    EXPECT_TRUE(ep_.ensureWireParasitic(clk_pin, clk_net));
    EXPECT_TRUE(ep_.hasValidWireParasitic(clk_pin, clk_net));
  }
}

void setupSmallRoutedDesign(odb::dbBlock* block,
                            sta::dbSta* sta,
                            grt::GlobalRouter& grt,
                            EstimateParasitics& ep,
                            const bool set_wire_signal_rc)
{
  odb::dbTech* tech = block->getTech();
  const int dbu = tech->getDbUnitsPerMicron();
  const int die_w = 60 * dbu;
  const int die_h = 60 * dbu;
  block->setDieArea(odb::Rect(0, 0, die_w, die_h));

  auto placeInst = [&](const char* name, int x_um, int y_um) {
    odb::dbInst* inst = block->findInst(name);
    ASSERT_NE(inst, nullptr);
    inst->setLocation(x_um * dbu, y_um * dbu);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placeInst("reg0", 5, 5);
  placeInst("reg1", 45, 45);
  placeInst("scan_reg", 45, 5);

  odb::dbTechLayer* m1 = tech->findRoutingLayer(1);
  ASSERT_NE(m1, nullptr);
  auto placePort = [&](const char* name, int x_um, int y_um) {
    odb::dbBTerm* bterm = block->findBTerm(name);
    ASSERT_NE(bterm, nullptr);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbBox::create(
        bpin, m1, x_um * dbu, y_um * dbu, x_um * dbu + 200, y_um * dbu + 200);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placePort("d", 5, 45);
  placePort("q0", 50, 5);
  placePort("q1", 50, 45);
  placePort("qs", 50, 25);
  placePort("clk", 25, 5);
  placePort("scan_clk", 25, 45);

  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    const int pitch = std::max(layer->getPitch(), 280);
    odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block, layer);
    grid->addGridPatternX(pitch / 2, die_w / pitch, pitch);
    grid->addGridPatternY(pitch / 2, die_h / pitch, pitch);
  }

  for (sta::Scene* scene : sta->scenes()) {
    for (int l = 1; l <= 6; ++l) {
      odb::dbTechLayer* layer = tech->findRoutingLayer(l);
      ASSERT_NE(layer, nullptr);
      ep.setLayerRC(layer, scene, 1.0e7, 1.0e-10);
      if (odb::dbTechLayer* cut = layer->getUpperLayer()) {
        ep.setLayerRC(cut, scene, 1.0, 0.0);
      }
    }
    if (set_wire_signal_rc) {
      ep.setHWireSignalRC(nullptr, scene, 1.0e7, 1.0e-10);
      ep.setVWireSignalRC(nullptr, scene, 1.0e7, 1.0e-10);
    }
  }

  grt.setMinRoutingLayer(2);
  grt.setMaxRoutingLayer(6);
  grt.globalRoute(/*save_guides=*/true);
  ep.estimateParasitics(ParasiticsSrc::kGlobalRouting);
}

TEST_F(TestEstimateParasitics, DeferredGrtGuardRequiresWireSignalRc)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/false);

  IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
  EXPECT_FALSE(ep_.isDeferringGrtUpdates());
}

TEST_F(TestEstimateParasitics, DeferredGrtGuardRequiresWireSignalRcOnAllScenes)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  sta_->makeScene("fast", "default", {}, {}, "", "");
  sta_->makeScene("slow", "default", {}, {}, "", "");
  ASSERT_EQ(sta_->scenes().size(), 2u);
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/false);

  // Setting wire signal RC only on cmdScene() must not enable deferral.
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e7, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e7, 1.0e-10);
  EXPECT_FALSE(ep_.canDeferGrtUpdates());
  {
    IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
    EXPECT_FALSE(ep_.isDeferringGrtUpdates());
  }

  // Once every scene has wire signal RC, deferral activates.
  for (sta::Scene* scene : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, scene, 1.0e7, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, scene, 1.0e7, 1.0e-10);
  }
  EXPECT_TRUE(ep_.canDeferGrtUpdates());
}

TEST_F(TestEstimateParasitics, WireRcGettersBoundsCheckSceneAddedAfterSet)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  sta_->makeScene("fast", "default", {}, {}, "", "");
  ASSERT_EQ(sta_->scenes().size(), 1u);
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/true);

  sta::Scene* fast = sta_->scenes().front();
  ep_.setHWireClkRC(nullptr, fast, 2.0e7, 2.0e-10);
  ep_.setVWireClkRC(nullptr, fast, 3.0e7, 3.0e-10);

  // Adding a scene after set_wire_rc leaves its index past the RC vectors.
  sta_->makeScene("slow", "default", {}, {}, "", "");
  ASSERT_EQ(sta_->scenes().size(), 2u);
  sta::Scene* slow = sta_->scenes().back();
  ASSERT_EQ(slow->index(), 1u);

  EXPECT_DOUBLE_EQ(ep_.wireSignalResistance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireSignalHResistance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireSignalVResistance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireSignalCapacitance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireSignalHCapacitance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireSignalVCapacitance(slow), 0.0);
  double res = -1.0;
  double cap = -1.0;
  ep_.wireSignalRC(slow, res, cap);
  EXPECT_DOUBLE_EQ(res, 0.0);
  EXPECT_DOUBLE_EQ(cap, 0.0);

  EXPECT_DOUBLE_EQ(ep_.wireClkResistance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireClkHResistance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireClkVResistance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireClkCapacitance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireClkHCapacitance(slow), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireClkVCapacitance(slow), 0.0);

  // Existing scene values stay intact, and deferred GRT stays disabled until
  // the added scene also has wire signal capacitance configured.
  EXPECT_GT(ep_.wireSignalCapacitance(fast), 0.0);
  EXPECT_DOUBLE_EQ(ep_.wireClkHResistance(fast), 2.0e7);
  EXPECT_DOUBLE_EQ(ep_.wireClkVResistance(fast), 3.0e7);
  EXPECT_DOUBLE_EQ(ep_.wireClkHCapacitance(fast), 2.0e-10);
  EXPECT_DOUBLE_EQ(ep_.wireClkVCapacitance(fast), 3.0e-10);
  EXPECT_FALSE(ep_.canDeferGrtUpdates());
  {
    IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
    EXPECT_FALSE(ep_.isDeferringGrtUpdates());
  }

  ep_.setHWireSignalRC(nullptr, slow, 1.0e7, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, slow, 1.0e7, 1.0e-10);
  EXPECT_TRUE(ep_.canDeferGrtUpdates());
}

TEST_F(TestEstimateParasitics, DeferredGrtGuardTracksDeferredIdealClockNets)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/true);

  sta::Pin* clk_pin = findTopPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  sta::Net* clk_net = flatNet(clk_pin);
  ASSERT_NE(clk_net, nullptr);

  IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
  ASSERT_TRUE(ep_.isDeferringGrtUpdates());
  ep_.parasiticsInvalid(clk_net);
  guard.update();
  EXPECT_TRUE(ep_.hasDeferredGrtUpdate(clk_net));
}

TEST_F(TestEstimateParasitics, DeferredGrtGuardDefersRoutesUntilExit)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/true);

  const int dbu = block_->getTech()->getDbUnitsPerMicron();
  sta::Scene* scene = sta_->scenes().front();
  odb::dbNet* q0_db_net = block_->findNet("q0");
  ASSERT_NE(q0_db_net, nullptr);
  sta::Net* q0_sta_net = db_network_->dbToSta(q0_db_net);
  sta::Pin* q0_drvr = db_network_->findPin("reg0/Q");
  ASSERT_NE(q0_drvr, nullptr);
  ASSERT_TRUE(hasPi(q0_sta_net));

  odb::dbNet* split_db_net = nullptr;
  sta::Net* split_sta_net = nullptr;
  {
    IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
    ASSERT_TRUE(ep_.isDeferringGrtUpdates());

    odb::dbMaster* buf = db_->findMaster("BUF_X1");
    ASSERT_NE(buf, nullptr);
    odb::dbInst* buf_inst = odb::dbInst::create(block_, buf, "defer_buf");
    buf_inst->setLocation(25 * dbu, 5 * dbu);
    buf_inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    split_db_net = odb::dbNet::create(block_, "q0_split");
    split_sta_net = db_network_->dbToSta(split_db_net);

    odb::dbBTerm* q0_bterm = block_->findBTerm("q0");
    ASSERT_NE(q0_bterm, nullptr);
    q0_bterm->disconnect();
    buf_inst->findITerm("A")->connect(q0_db_net);
    buf_inst->findITerm("Z")->connect(split_db_net);
    q0_bterm->connect(split_db_net);

    EXPECT_TRUE(ep_.hasDeferredGrtUpdate(q0_sta_net));
    EXPECT_TRUE(ep_.hasDeferredGrtUpdate(split_sta_net));

    sta::Pin* buf_out = db_network_->findPin("defer_buf/Z");
    ASSERT_NE(buf_out, nullptr);
    EXPECT_TRUE(ep_.ensureWireParasitic(q0_drvr, q0_sta_net));
    EXPECT_TRUE(ep_.ensureWireParasitic(buf_out, split_sta_net));
    EXPECT_TRUE(hasPi(q0_sta_net));
    EXPECT_TRUE(hasPi(split_sta_net));

    // Incremental GRT stays deferred: the new net has no route yet.
    const auto& routes_mid = grt_.getRoutes();
    auto it_mid = routes_mid.find(split_db_net);
    EXPECT_TRUE(it_mid == routes_mid.end() || it_mid->second.empty());

    // BufferedNet falls back to Steiner for deferred nets.
    resizer_.initBlock();
    EXPECT_NE(resizer_.makeBufferedNet(buf_out, scene), nullptr);
  }

  // On guard exit, deferred nets are routed once and restored to GRT RC.
  EXPECT_FALSE(ep_.isDeferringGrtUpdates());
  EXPECT_FALSE(ep_.hasParasiticsInvalid());
  EXPECT_FALSE(ep_.hasDeferredGrtUpdate(q0_sta_net));
  EXPECT_FALSE(ep_.hasDeferredGrtUpdate(split_sta_net));
  const auto& routes_post = grt_.getRoutes();
  auto it_post = routes_post.find(split_db_net);
  ASSERT_NE(it_post, routes_post.end());
  EXPECT_FALSE(it_post->second.empty());
  EXPECT_TRUE(hasPi(q0_sta_net));
  EXPECT_TRUE(hasPi(split_sta_net));
}

TEST_F(TestEstimateParasitics, ParallelUpdateParasiticsGlobalRouting)
{
  readVerilogAndSetup("TestEstimateParasitics.v");

  odb::dbTech* tech = block_->getTech();
  const int dbu = tech->getDbUnitsPerMicron();
  const int die_w = 120 * dbu;
  const int die_h = 120 * dbu;
  block_->setDieArea(odb::Rect(0, 0, die_w, die_h));

  odb::dbMaster* buf = db_->findMaster("BUF_X1");
  ASSERT_NE(buf, nullptr);
  odb::dbNet* prev = block_->findNet("d");
  ASSERT_NE(prev, nullptr);
  std::vector<sta::Net*> chain_nets;
  constexpr int kChainLen = 40;
  for (int i = 0; i < kChainLen; ++i) {
    const std::string idx = std::to_string(i);
    odb::dbInst* inst
        = odb::dbInst::create(block_, buf, ("grt_buf_" + idx).c_str());
    odb::dbNet* out = odb::dbNet::create(block_, ("grt_net_" + idx).c_str());
    inst->findITerm("A")->connect(prev);
    inst->findITerm("Z")->connect(out);
    const int x_um = 10 + (i % 10) * 10;
    const int y_um = 15 + (i / 10) * 20;
    inst->setLocation(x_um * dbu, y_um * dbu);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    if (i > 0) {
      chain_nets.push_back(db_network_->dbToSta(prev));
    }
    prev = out;
  }

  auto placeInst = [&](const char* name, int x_um, int y_um) {
    odb::dbInst* inst = block_->findInst(name);
    ASSERT_NE(inst, nullptr);
    inst->setLocation(x_um * dbu, y_um * dbu);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placeInst("reg0", 5, 5);
  placeInst("reg1", 105, 105);
  placeInst("scan_reg", 105, 5);

  odb::dbTechLayer* m1 = tech->findRoutingLayer(1);
  ASSERT_NE(m1, nullptr);
  auto placePort = [&](const char* name, int x_um, int y_um) {
    odb::dbBTerm* bterm = block_->findBTerm(name);
    ASSERT_NE(bterm, nullptr);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbBox::create(
        bpin, m1, x_um * dbu, y_um * dbu, x_um * dbu + 200, y_um * dbu + 200);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placePort("d", 5, 105);
  placePort("q0", 110, 5);
  placePort("q1", 110, 105);
  placePort("qs", 110, 55);
  placePort("clk", 55, 5);
  placePort("scan_clk", 55, 105);

  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    const int pitch = std::max(layer->getPitch(), 280);
    odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, layer);
    grid->addGridPatternX(pitch / 2, die_w / pitch, pitch);
    grid->addGridPatternY(pitch / 2, die_h / pitch, pitch);
  }

  sta::Scene* scene = sta_->scenes().front();
  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    ep_.setLayerRC(layer, scene, 1.0e7, 1.0e-10);
    if (odb::dbTechLayer* cut = layer->getUpperLayer()) {
      ep_.setLayerRC(cut, scene, 1.0, 0.0);
    }
  }

  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(6);
  grt_.globalRoute(/*save_guides=*/true);
  ep_.estimateParasitics(ParasiticsSrc::kGlobalRouting);

  sta::Parasitics* par = scene->parasitics(sta::MinMax::max());
  auto collectPiModels = [&] {
    std::vector<std::tuple<float, float, float>> pi_models;
    pi_models.reserve(chain_nets.size());
    for (sta::Net* net : chain_nets) {
      const sta::Pin* drvr = *db_network_->drivers(net)->begin();
      sta::Parasitic* pi
          = par->findPiElmore(drvr, sta::RiseFall::rise(), sta::MinMax::max());
      EXPECT_NE(pi, nullptr);
      float c2 = 0.0f;
      float rpi = 0.0f;
      float c1 = 0.0f;
      if (pi != nullptr) {
        par->piModel(pi, c2, rpi, c1);
      }
      pi_models.emplace_back(c2, rpi, c1);
    }
    return pi_models;
  };

  par->deleteParasitics();
  sta_->setThreadCount(1);
  {
    IncrementalParasiticsGuard guard(&ep_);
    for (sta::Net* net : chain_nets) {
      ep_.parasiticsInvalid(net);
    }
    guard.update();
  }
  const std::vector<std::tuple<float, float, float>> serial_pi
      = collectPiModels();

  par->deleteParasitics();
  sta_->setThreadCount(4);
  {
    IncrementalParasiticsGuard guard(&ep_);
    for (sta::Net* net : chain_nets) {
      ep_.parasiticsInvalid(net);
    }
    guard.update();
  }
  const std::vector<std::tuple<float, float, float>> parallel_pi
      = collectPiModels();
  EXPECT_EQ(parallel_pi, serial_pi);
}

TEST_F(TestEstimateParasitics,
       ParallelUpdateParasiticsHierarchicalAndMultiDriver)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  db_network_->setHierarchy();

  odb::dbTech* tech = block_->getTech();
  const int dbu = tech->getDbUnitsPerMicron();
  const int die_w = 160 * dbu;
  const int die_h = 160 * dbu;
  block_->setDieArea(odb::Rect(0, 0, die_w, die_h));

  odb::dbMaster* buf = db_->findMaster("BUF_X1");
  odb::dbMaster* tbuf = db_->findMaster("TBUF_X1");
  ASSERT_NE(buf, nullptr);
  ASSERT_NE(tbuf, nullptr);

  odb::dbModule* top_mod = block_->getTopModule();
  odb::dbModule* sub_mod = odb::dbModule::create(block_, "SUB_MOD");
  odb::dbModInst* sub_inst = odb::dbModInst::create(top_mod, sub_mod, "u_sub");
  odb::dbNet* en_net = block_->findNet("d");
  ASSERT_NE(en_net, nullptr);

  constexpr int kNumNets = 40;
  std::vector<odb::dbNet*> bus_nets;
  std::vector<sta::Net*> bus_sta_nets;
  std::vector<sta::Pin*> all_drvrs;
  std::vector<std::pair<odb::dbInst*, odb::dbInst*>> spare_drvrs;
  bus_nets.reserve(kNumNets);
  bus_sta_nets.reserve(kNumNets);
  spare_drvrs.reserve(kNumNets);

  for (int i = 0; i < kNumNets; ++i) {
    const std::string idx = std::to_string(i);
    odb::dbNet* flat_net
        = odb::dbNet::create(block_, ("hier_bus_" + idx).c_str());
    odb::dbNet* sink_out
        = odb::dbNet::create(block_, ("hier_out_" + idx).c_str());

    // Create a hierarchical port crossing into SUB_MOD backed by flat_net.
    odb::dbModBTerm* mb
        = odb::dbModBTerm::create(sub_mod, ("p_" + idx).c_str());
    mb->setIoType(odb::dbIoType::INPUT);
    odb::dbModNet* sub_mnet
        = odb::dbModNet::create(sub_mod, ("p_" + idx).c_str());
    mb->connect(sub_mnet);
    odb::dbModITerm* mi
        = odb::dbModITerm::create(sub_inst, ("p_" + idx).c_str(), mb);
    odb::dbModNet* top_mnet
        = odb::dbModNet::create(top_mod, ("hier_bus_" + idx).c_str());
    mi->connect(top_mnet);

    // Primary tristate driver at top level.
    odb::dbInst* drv1
        = odb::dbInst::create(block_, tbuf, ("tbuf_a_" + idx).c_str());
    drv1->findITerm("A")->connect(en_net);
    drv1->findITerm("EN")->connect(en_net);
    drv1->findITerm("Z")->connect(flat_net, top_mnet);

    // Pre-existing spare tristate drivers whose Z pins stay unconnected during
    // the initial estimateParasitics(kGlobalRouting) so drvr_parasitic_map_
    // does not contain them yet when they are later connected to flat_net.
    odb::dbInst* drv2
        = odb::dbInst::create(block_, tbuf, ("tbuf_b_" + idx).c_str());
    drv2->findITerm("A")->connect(en_net);
    drv2->findITerm("EN")->connect(en_net);
    odb::dbInst* drv3
        = odb::dbInst::create(block_, tbuf, ("tbuf_c_" + idx).c_str());
    drv3->findITerm("A")->connect(en_net);
    drv3->findITerm("EN")->connect(en_net);

    // Hierarchical load inside SUB_MOD.
    odb::dbInst* load = odb::dbInst::create(
        block_, buf, ("sub_load_" + idx).c_str(), false, sub_mod);
    load->findITerm("A")->connect(flat_net, sub_mnet);
    load->findITerm("Z")->connect(sink_out);

    const int x_um = 12 + (i % 10) * 14;
    const int y_um = 15 + (i / 10) * 32;
    drv1->setLocation(x_um * dbu, y_um * dbu);
    drv1->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    drv2->setLocation((x_um + 6) * dbu, y_um * dbu);
    drv2->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    drv3->setLocation((x_um + 8) * dbu, y_um * dbu);
    drv3->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    load->setLocation((x_um + 4) * dbu, (y_um + 10) * dbu);
    load->setPlacementStatus(odb::dbPlacementStatus::PLACED);

    bus_nets.push_back(flat_net);
    bus_sta_nets.push_back(db_network_->dbToSta(flat_net));
    all_drvrs.push_back(db_network_->dbToSta(drv1->findITerm("Z")));
    spare_drvrs.emplace_back(drv2, drv3);
  }

  auto placeInst = [&](const char* name, int x_um, int y_um) {
    odb::dbInst* inst = block_->findInst(name);
    ASSERT_NE(inst, nullptr);
    inst->setLocation(x_um * dbu, y_um * dbu);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placeInst("reg0", 5, 5);
  placeInst("reg1", 145, 145);
  placeInst("scan_reg", 145, 5);

  odb::dbTechLayer* m1 = tech->findRoutingLayer(1);
  ASSERT_NE(m1, nullptr);
  auto placePort = [&](const char* name, int x_um, int y_um) {
    odb::dbBTerm* bterm = block_->findBTerm(name);
    ASSERT_NE(bterm, nullptr);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbBox::create(
        bpin, m1, x_um * dbu, y_um * dbu, x_um * dbu + 200, y_um * dbu + 200);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  };
  placePort("d", 5, 145);
  placePort("q0", 150, 5);
  placePort("q1", 150, 145);
  placePort("qs", 150, 75);
  placePort("clk", 75, 5);
  placePort("scan_clk", 75, 145);

  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    const int pitch = std::max(layer->getPitch(), 280);
    odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, layer);
    grid->addGridPatternX(pitch / 2, die_w / pitch, pitch);
    grid->addGridPatternY(pitch / 2, die_h / pitch, pitch);
  }

  sta::Scene* scene = sta_->scenes().front();
  for (int l = 1; l <= 6; ++l) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(l);
    ASSERT_NE(layer, nullptr);
    ep_.setLayerRC(layer, scene, 1.0e7, 1.0e-10);
    if (odb::dbTechLayer* cut = layer->getUpperLayer()) {
      ep_.setLayerRC(cut, scene, 1.0, 0.0);
    }
  }

  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(6);
  grt_.globalRoute(/*save_guides=*/true);
  ep_.estimateParasitics(ParasiticsSrc::kGlobalRouting);

  // Connect the pre-existing spare tristate drivers onto each already-estimated
  // hierarchical net inside a 4T incremental update, exercising the existing-
  // parasitic-network branch of ensureParasiticsForThreads() with multiple
  // driver pins absent from drvr_parasitic_map_. Also create brand-new nets to
  // exercise the missing-parasitic-network branch in the same parallel pass.
  sta_->setThreadCount(4);
  {
    IncrementalParasiticsGuard guard(&ep_);
    for (int i = 0; i < kNumNets; ++i) {
      auto [drv2, drv3] = spare_drvrs[i];
      drv2->findITerm("Z")->connect(bus_nets[i]);
      drv3->findITerm("Z")->connect(bus_nets[i]);
      all_drvrs.push_back(db_network_->dbToSta(drv2->findITerm("Z")));
      all_drvrs.push_back(db_network_->dbToSta(drv3->findITerm("Z")));
    }
    for (int i = 0; i < 8; ++i) {
      const std::string idx = std::to_string(i);
      odb::dbNet* new_net
          = odb::dbNet::create(block_, ("hier_new_" + idx).c_str());
      odb::dbNet* new_out
          = odb::dbNet::create(block_, ("hier_new_out_" + idx).c_str());
      odb::dbInst* ndrv
          = odb::dbInst::create(block_, buf, ("new_drv_" + idx).c_str());
      odb::dbInst* nload
          = odb::dbInst::create(block_, buf, ("new_load_" + idx).c_str());
      ndrv->findITerm("A")->connect(en_net);
      ndrv->findITerm("Z")->connect(new_net);
      nload->findITerm("A")->connect(new_net);
      nload->findITerm("Z")->connect(new_out);
      const int x_um = 15 + i * 16;
      ndrv->setLocation(x_um * dbu, 140 * dbu);
      ndrv->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      nload->setLocation((x_um + 4) * dbu, 146 * dbu);
      nload->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      bus_sta_nets.push_back(db_network_->dbToSta(new_net));
      all_drvrs.push_back(db_network_->dbToSta(ndrv->findITerm("Z")));
    }
    guard.update();
  }

  sta::Parasitics* par = scene->parasitics(sta::MinMax::max());
  auto collectAllDrvrPiModels = [&] {
    std::vector<std::tuple<float, float, float>> pi_models;
    pi_models.reserve(all_drvrs.size());
    for (const sta::Pin* drvr : all_drvrs) {
      sta::Parasitic* pi
          = par->findPiElmore(drvr, sta::RiseFall::rise(), sta::MinMax::max());
      EXPECT_NE(pi, nullptr);
      float c2 = 0.0f;
      float rpi = 0.0f;
      float c1 = 0.0f;
      if (pi != nullptr) {
        par->piModel(pi, c2, rpi, c1);
      }
      pi_models.emplace_back(c2, rpi, c1);
    }
    return pi_models;
  };

  const std::vector<std::tuple<float, float, float>> parallel_pi
      = collectAllDrvrPiModels();

  par->deleteParasitics();
  sta_->setThreadCount(1);
  {
    IncrementalParasiticsGuard guard(&ep_);
    for (sta::Net* net : bus_sta_nets) {
      ep_.parasiticsInvalid(net);
    }
    guard.update();
  }
  const std::vector<std::tuple<float, float, float>> serial_pi
      = collectAllDrvrPiModels();
  EXPECT_EQ(parallel_pi, serial_pi);
}

TEST_F(TestEstimateParasitics, FlushDeferredGrtUpdatesRoutesAndReturnsNets)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/true);

  const int dbu = block_->getTech()->getDbUnitsPerMicron();
  odb::dbNet* q0_db_net = block_->findNet("q0");
  ASSERT_NE(q0_db_net, nullptr);
  sta::Net* q0_sta_net = db_network_->dbToSta(q0_db_net);
  sta::Pin* q0_drvr = db_network_->findPin("reg0/Q");
  ASSERT_NE(q0_drvr, nullptr);

  sta::Pin* clk_pin = findTopPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  sta::Net* clk_net = flatNet(clk_pin);
  ASSERT_NE(clk_net, nullptr);

  IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
  ASSERT_TRUE(ep_.isDeferringGrtUpdates());

  odb::dbMaster* buf = db_->findMaster("BUF_X1");
  ASSERT_NE(buf, nullptr);
  odb::dbInst* buf_inst = odb::dbInst::create(block_, buf, "flush_buf");
  buf_inst->setLocation(25 * dbu, 5 * dbu);
  buf_inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbNet* split_db_net = odb::dbNet::create(block_, "q0_flush_split");
  sta::Net* split_sta_net = db_network_->dbToSta(split_db_net);

  odb::dbBTerm* q0_bterm = block_->findBTerm("q0");
  ASSERT_NE(q0_bterm, nullptr);
  q0_bterm->disconnect();
  buf_inst->findITerm("A")->connect(q0_db_net);
  buf_inst->findITerm("Z")->connect(split_db_net);
  q0_bterm->connect(split_db_net);

  // Move q0 into deferred_grt_nets_, leave split_sta_net in
  // parasitics_invalid_, and dirty the ideal clock net (which must be skipped).
  EXPECT_TRUE(ep_.ensureWireParasitic(q0_drvr, q0_sta_net));
  ep_.parasiticsInvalid(clk_net);

  const std::vector<const sta::Net*> flushed = guard.flushDeferredGrtUpdates();
  EXPECT_FALSE(ep_.isDeferringGrtUpdates());
  EXPECT_FALSE(ep_.hasParasiticsInvalid());
  EXPECT_NE(std::ranges::find(flushed, q0_sta_net), flushed.end());
  EXPECT_NE(std::ranges::find(flushed, split_sta_net), flushed.end());
  EXPECT_EQ(std::ranges::find(flushed, clk_net), flushed.end());

  const auto& routes = grt_.getRoutes();
  auto it = routes.find(split_db_net);
  ASSERT_NE(it, routes.end());
  EXPECT_FALSE(it->second.empty());
  EXPECT_TRUE(hasPi(q0_sta_net));
  EXPECT_TRUE(hasPi(split_sta_net));

  // Flushing again after leaving deferred mode is a no-op.
  EXPECT_TRUE(guard.flushDeferredGrtUpdates().empty());
}

TEST_F(TestEstimateParasitics, MasterSwapKeepsDeferredGrtRoute)
{
  readVerilogAndSetup("TestEstimateParasitics.v");
  setupSmallRoutedDesign(
      block_, sta_.get(), grt_, ep_, /*set_wire_signal_rc=*/true);

  sta::Scene* scene = sta_->scenes().front();
  // Make placement wire-RC 10x smaller than GRT layer cap so Steiner fallback
  // is unmistakably distinct from reusing the existing GRT route.
  ep_.setHWireSignalRC(nullptr, scene, 1.0e6, 1.0e-11);
  ep_.setVWireSignalRC(nullptr, scene, 1.0e6, 1.0e-11);

  odb::dbNet* q0_db_net = block_->findNet("q0");
  ASSERT_NE(q0_db_net, nullptr);
  sta::Net* q0_sta_net = db_network_->dbToSta(q0_db_net);
  sta::Pin* q0_drvr = db_network_->findPin("reg0/Q");
  ASSERT_NE(q0_drvr, nullptr);

  auto piTotalCap = [&] {
    sta::Parasitics* par = scene->parasitics(sta::MinMax::max());
    sta::Parasitic* pi
        = par->findPiElmore(q0_drvr, sta::RiseFall::rise(), sta::MinMax::max());
    EXPECT_NE(pi, nullptr);
    float c2 = 0.0f;
    float rpi = 0.0f;
    float c1 = 0.0f;
    if (pi != nullptr) {
      par->piModel(pi, c2, rpi, c1);
    }
    return c1 + c2;
  };

  const float grt_cap = piTotalCap();
  ASSERT_GT(grt_cap, 0.0f);

  odb::dbInst* reg0 = block_->findInst("reg0");
  odb::dbMaster* dff_x2 = db_->findMaster("DFF_X2");
  ASSERT_NE(reg0, nullptr);
  ASSERT_NE(dff_x2, nullptr);

  {
    IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
    ASSERT_TRUE(ep_.isDeferringGrtUpdates());

    reg0->swapMaster(dff_x2);
    EXPECT_FALSE(ep_.hasDeferredGrtUpdate(q0_sta_net));
    EXPECT_TRUE(ep_.ensureWireParasitic(q0_drvr, q0_sta_net));
    EXPECT_FALSE(ep_.hasDeferredGrtUpdate(q0_sta_net));
    EXPECT_NEAR(piTotalCap(), grt_cap, grt_cap * 0.05f);

    // updateParasitics() in deferred mode must also reuse the valid GRT route.
    odb::dbMaster* dff_x1 = db_->findMaster("DFF_X1");
    ASSERT_NE(dff_x1, nullptr);
    reg0->swapMaster(dff_x1);
    reg0->swapMaster(dff_x2);
    guard.update();
    EXPECT_FALSE(ep_.hasDeferredGrtUpdate(q0_sta_net));
    EXPECT_NEAR(piTotalCap(), grt_cap, grt_cap * 0.05f);

    // Flushing must refresh the swapped net so its post-flush RC matches a
    // fresh global-route estimate with the updated pin geometry.
    const std::vector<const sta::Net*> flushed
        = guard.flushDeferredGrtUpdates();
    EXPECT_NE(std::ranges::find(flushed, q0_sta_net), flushed.end());
  }
  const float flushed_cap = piTotalCap();
  ep_.estimateGlobalRouteRC();
  EXPECT_FLOAT_EQ(flushed_cap, piTotalCap());

  // A topology edit marks the route stale and falls back to wire-RC Steiner.
  IncrementalParasiticsGuard guard(&ep_, GrtUpdateMode::kDeferred);
  ASSERT_TRUE(ep_.isDeferringGrtUpdates());
  ep_.parasiticsInvalid(q0_sta_net);
  EXPECT_TRUE(ep_.hasDeferredGrtUpdate(q0_sta_net));
  EXPECT_TRUE(ep_.ensureWireParasitic(q0_drvr, q0_sta_net));
  EXPECT_LT(piTotalCap(), grt_cap * 0.5f);
}

}  // namespace
}  // namespace est
