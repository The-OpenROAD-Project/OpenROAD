// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "Clock.h"
#include "CtsOptions.h"
#include "HTreeBuilder.h"
#include "LatencyBalancer.h"
#include "TechChar.h"
#include "cts/TritonCTS.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"

namespace cts {

namespace {

// clock_gate_sinks.v: 48 flops on clk, plus CLKGATE_X1 gates icg_close
// (4 close flops), icg_spread (4 flops 100 um apart), icg_many (40 close
// flops), icg_one (1 flop) and icg_buf (a buffer driving 2 flops).
class ClockGateSinkTest : public tst::IntegratedFixture
{
 protected:
  ClockGateSinkTest()
      : tst::IntegratedFixture(tst::Technology::kNangate45,
                               "_main/openroad/cts/test/")
  {
  }

  void SetUp() override { build(); }

  // extra_flops more flops on clk push the tree past the sink count that
  // turns on sink clustering. edit runs on the placed design before CTS.
  void build(int extra_flops = 0,
             const std::function<void(TritonCTS&)>& edit = {})
  {
    readVerilogAndSetup("clock_gate_sinks.v", /*init_default_sdc=*/false);
    block_->setDieArea(odb::Rect(0, 0, um(400), um(400)));
    block_->setCoreArea(odb::Rect(um(10), um(10), um(390), um(390)));
    for (int i = 0; i < 48; i++) {
      place("ff" + std::to_string(i), 20 + (i % 8) * 40, 20 + (i / 8) * 40);
    }
    place("icg_close", 100, 300);
    for (int j = 0; j < 4; j++) {
      place("close" + std::to_string(j), 102 + j * 2, 302);
    }
    place("icg_spread", 200, 300);
    for (int j = 0; j < 4; j++) {
      place("spread" + std::to_string(j), 30 + j * 100, 360);
    }
    place("icg_many", 260, 240);
    for (int j = 0; j < 40; j++) {
      place("many" + std::to_string(j), 262 + (j % 8) * 2, 242 + (j / 8) * 2);
    }
    place("icg_one", 340, 100);
    place("one0", 342, 102);
    place("icg_buf", 60, 300);
    place("cbuf", 62, 302);
    place("buffered0", 64, 304);
    place("buffered1", 66, 304);
    odb::dbMaster* dff = db_->findMaster("DFF_X1");
    for (int i = 0; i < extra_flops; i++) {
      const std::string name = "xff" + std::to_string(i);
      odb::dbInst* ff = odb::dbInst::create(block_, dff, name.c_str());
      ff->findITerm("CK")->connect(block_->findNet("clk"));
      ff->findITerm("D")->connect(block_->findNet("d"));
      place(name, 20 + (i % 20) * 18, 30 + (i / 20) * 25);
    }

    // Nangate45.rc metal2
    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
    ep_.setHWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
    ep_.setVWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
    initStaDefaultSdc();
    runCts(edit);
  }

  void runCts(const std::function<void(TritonCTS&)>& edit = {})
  {
    TritonCTS cts(
        &logger_, db_.get(), db_network_, sta_.get(), &stt_, &resizer_, &ep_);
    cts.setBufferList("CLKBUF_X3");
    cts.setRootBuffer("CLKBUF_X3");
    cts.setSinkBuffer("");
    cts.getParms()->setWireSegmentUnit(20);
    cts.getParms()->setSinkClustering(true);
    cts.getParms()->setSimpleSegmentsEnabled(true);
    cts.getParms()->setBufferDistance(um(100));
    if (edit) {
      edit(cts);
    }
    cts.runTritonCts();
  }

  int um(double microns) const { return block_->micronsToDbu(microns); }

  void place(const std::string& name, int x, int y)
  {
    odb::dbInst* inst = block_->findInst(name.c_str());
    ASSERT_NE(inst, nullptr) << name;
    inst->setLocation(um(x), um(y));
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  // The gate and the clones split from it.
  std::vector<odb::dbInst*> copiesOf(const std::string& gate)
  {
    std::vector<odb::dbInst*> copies;
    for (odb::dbInst* inst : block_->getInsts()) {
      const std::string name = inst->getName();
      if (name == gate || name.starts_with("splitgate_" + gate + "_")) {
        copies.push_back(inst);
      }
    }
    return copies;
  }

  static bool isFlop(odb::dbITerm* iterm)
  {
    return iterm->getInst()->getMaster()->getName() == "DFF_X1";
  }

  // A clock gate sink drives flops only and shares its clock net with flops.
  static bool isSinkOfFlopTree(odb::dbInst* gate)
  {
    bool flops_on_clock = false;
    for (odb::dbITerm* iterm : gate->findITerm("CK")->getNet()->getITerms()) {
      flops_on_clock |= isFlop(iterm);
    }
    for (odb::dbITerm* iterm : gate->findITerm("GCK")->getNet()->getITerms()) {
      if (iterm->isInputSignal() && !isFlop(iterm)) {
        return false;
      }
    }
    return flops_on_clock;
  }

  static int loads(odb::dbInst* gate)
  {
    return gate->findITerm("GCK")->getNet()->getITermCount() - 1;
  }

  std::string clockDriver(const std::string& inst, const char* pin)
  {
    odb::dbNet* net = block_->findInst(inst.c_str())->findITerm(pin)->getNet();
    return net->getFirstOutput()->getInst()->getName();
  }
};

class ClockGateSinkClusteredTest : public ClockGateSinkTest
{
 protected:
  void SetUp() override { build(200); }
};

// Each test builds its own variant of the design.
class ClockGateSinkVariantTest : public ClockGateSinkTest
{
 protected:
  void SetUp() override {}

  odb::dbInst* inst(const char* name) { return block_->findInst(name); }

  void makeGeneratedClock(const char* gate)
  {
    sta::PinSet pins(db_network_);
    pins.insert(db_network_->dbToSta(inst(gate)->findITerm("GCK")));
    sta_->makeGeneratedClock("gclk",
                             pins,
                             /*add_to_pins=*/false,
                             db_network_->dbToSta(inst(gate)->findITerm("CK")),
                             sta_->cmdSdc()->findClock("clk"),
                             /*divide_by=*/1,
                             /*multiply_by=*/0,
                             /*duty_cycle=*/0,
                             /*invert=*/false,
                             /*combinational=*/false,
                             sta::IntSeq{},
                             sta::FloatSeq{},
                             /*comment=*/"",
                             sta_->cmdMode());
  }

  // The error CTS stops with, or "" when it completes.
  std::string buildError(const std::function<void(TritonCTS&)>& edit)
  {
    try {
      build(0, edit);
    } catch (const std::exception& e) {
      return e.what();
    }
    return "";
  }
};

TEST_F(ClockGateSinkTest, GateWithCloseFlopsIsSink)
{
  const std::vector<odb::dbInst*> copies = copiesOf("icg_close");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_TRUE(isSinkOfFlopTree(copies[0]));
  EXPECT_EQ(loads(copies[0]), 4);
}

TEST_F(ClockGateSinkTest, GateWithSpreadFlopsIsSplitIntoSinks)
{
  const std::vector<odb::dbInst*> copies = copiesOf("icg_spread");
  ASSERT_EQ(copies.size(), 4);
  for (odb::dbInst* copy : copies) {
    EXPECT_TRUE(isSinkOfFlopTree(copy)) << copy->getName();
    EXPECT_EQ(loads(copy), 1) << copy->getName();
    EXPECT_EQ(copy->findITerm("E")->getNet()->getName(), "en");
  }
}

TEST_F(ClockGateSinkTest, GateWithTooManyFlopsIsSplitIntoSinks)
{
  const std::vector<odb::dbInst*> copies = copiesOf("icg_many");
  ASSERT_EQ(copies.size(), 2);
  for (odb::dbInst* copy : copies) {
    EXPECT_TRUE(isSinkOfFlopTree(copy)) << copy->getName();
    EXPECT_EQ(loads(copy), 20) << copy->getName();
  }
}

// CTS can neither size nor clone a gate whose cells are all dont_use.
TEST_F(ClockGateSinkVariantTest, GateWithoutUsableCellKeepsItsTree)
{
  build(0, [this](TritonCTS&) {
    for (const char* name :
         {"CLKGATE_X1", "CLKGATE_X2", "CLKGATE_X4", "CLKGATE_X8"}) {
      resizer_.setDontUse(sta_->network()->findLibertyCell(name), true);
    }
  });
  EXPECT_FALSE(isSinkOfFlopTree(inst("icg_close")));
  EXPECT_EQ(copiesOf("icg_many").size(), 1);
}

TEST_F(ClockGateSinkVariantTest, GateWithGeneratedClockKeepsItsTree)
{
  build(0, [this](TritonCTS&) { makeGeneratedClock("icg_many"); });
  const std::vector<odb::dbInst*> copies = copiesOf("icg_many");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_FALSE(isSinkOfFlopTree(copies[0]));
}

// The generated clock is not a clock root here, so CTS leaves it alone.
TEST_F(ClockGateSinkVariantTest, GateWithGeneratedClockOffTheClockNetsIsKept)
{
  build(0, [this](TritonCTS& cts) {
    cts.setClockNets("clk");
    makeGeneratedClock("icg_many");
  });
  const std::vector<odb::dbInst*> copies = copiesOf("icg_many");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_EQ(copies[0]->getMaster()->getName(), "CLKGATE_X1");
}

TEST_F(ClockGateSinkTest, GateDrivingABufferKeepsItsTree)
{
  const std::vector<odb::dbInst*> copies = copiesOf("icg_buf");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_FALSE(isSinkOfFlopTree(copies[0]));
  EXPECT_EQ(copies[0]->getMaster()->getName(), "CLKGATE_X1");
}

TEST_F(ClockGateSinkTest, GateSinksAreResizedByLoad)
{
  EXPECT_EQ(copiesOf("icg_one")[0]->getMaster()->getName(), "CLKGATE_X1");
  for (odb::dbInst* copy : copiesOf("icg_many")) {
    EXPECT_NE(copy->getMaster()->getName(), "CLKGATE_X1") << copy->getName();
  }
}

TEST_F(ClockGateSinkClusteredTest, GateSinkSkipsLeafClustering)
{
  EXPECT_TRUE(clockDriver("xff0", "CK").starts_with("clkbuf_leaf_"));
  const std::vector<odb::dbInst*> copies = copiesOf("icg_close");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_FALSE(clockDriver("icg_close", "CK").starts_with("clkbuf_leaf_"));
}

// 198 flops alone stay under the sink count that turns on sink clustering;
// the gate sinks on clk push it over, as in CTS.
TEST_F(ClockGateSinkVariantTest, PredictedLeafNetsMatchCts)
{
  std::set<std::vector<std::string>> predicted;
  std::set<std::vector<std::string>> built;
  const auto addFlops = [](auto& groups, const auto& iterms) {
    std::vector<std::string> flops;
    for (odb::dbITerm* iterm : iterms) {
      if (isFlop(iterm)) {
        flops.push_back(iterm->getInst()->getName());
      }
    }
    if (!flops.empty()) {
      std::ranges::sort(flops);
      groups.insert(flops);
    }
  };

  build(150, [&](TritonCTS& cts) {
    // Off ff32's location, where CTS would merge the two sinks.
    place("xff120", 21, 180);
    std::vector<odb::dbNet*> nets;
    for (const char* name : {
             "clk",
             "gck_close",
             "gck_spread",
             "gck_many",
             "gck_one",
             "gck_buf",
             "bck",
         }) {
      nets.push_back(block_->findNet(name));
    }
    for (const std::vector<odb::dbITerm*>& cluster :
         cts.predictSinkClusters(nets)) {
      addFlops(predicted, cluster);
    }
  });

  // Nets that a leaf buffer or a clock gate sink drives.
  for (odb::dbNet* net : block_->getNets()) {
    odb::dbITerm* out = net->getFirstOutput();
    if (out != nullptr
        && (out->getInst()->getName().starts_with("clkbuf_leaf_")
            || out->getInst()->getMaster()->getName().starts_with("CLKGATE"))) {
      addFlops(built, net->getITerms());
    }
  }
  EXPECT_GT(predicted.size(), 8);
  EXPECT_EQ(predicted, built);
}

// Gate cloning leaves a gate with one flop where it is.
TEST_F(ClockGateSinkVariantTest, GateFarFromItsFlopMovesToIt)
{
  build(0, [this](TritonCTS&) { place("icg_one", 40, 200); });
  EXPECT_TRUE(isSinkOfFlopTree(inst("icg_one")));
  int x, y;
  inst("icg_one")->getLocation(x, y);
  EXPECT_LT(std::abs(x - um(342)) + std::abs(y - um(102)), um(50));
}

// CTS may neither move nor size a fixed gate.
TEST_F(ClockGateSinkVariantTest, FixedGateFarFromItsFlopsKeepsItsTree)
{
  build(0, [this](TritonCTS&) {
    place("icg_close", 300, 40);
    inst("icg_close")->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  });
  EXPECT_TRUE(clockDriver("close0", "CK").starts_with("clkbuf_"));
}

// CTS refuses to rewire a dont_touch flop; the split must not try first.
TEST_F(ClockGateSinkVariantTest, DontTouchFlopIsNotSplitOff)
{
  EXPECT_EQ(
      buildError([this](TritonCTS&) { inst("spread0")->setDoNotTouch(true); }),
      "CTS-0137");
  EXPECT_EQ(copiesOf("icg_spread").size(), 1);
}

// CTS refuses a dont_touch gate on its clock net; resizing must not try first.
TEST_F(ClockGateSinkVariantTest, DontTouchGateSinkIsNotResized)
{
  // A cluster size above 40 makes icg_many a sink without a split.
  EXPECT_EQ(buildError([this](TritonCTS& cts) {
              cts.getParms()->setSinkClusteringSize(64);
              inst("icg_many")->setDoNotTouch(true);
            }),
            "CTS-0137");
  EXPECT_EQ(inst("icg_many")->getMaster()->getName(), "CLKGATE_X1");
}

TEST_F(ClockGateSinkTest, SecondRunKeepsGateSinks)
{
  runCts();
  EXPECT_EQ(copiesOf("icg_spread").size(), 4);
  EXPECT_EQ(copiesOf("icg_many").size(), 2);
  EXPECT_TRUE(isSinkOfFlopTree(copiesOf("icg_close")[0]));
}

TEST_F(ClockGateSinkVariantTest, SinkClusteringOffKeepsGates)
{
  build(0, [](TritonCTS& cts) { cts.getParms()->setSinkClustering(false); });
  EXPECT_EQ(copiesOf("icg_spread").size(), 1);
  EXPECT_EQ(copiesOf("icg_many").size(), 1);
}

// A cluster size of 0 fits no flop, so no gate is split or becomes a sink.
TEST_F(ClockGateSinkVariantTest, ClusterSizeZeroKeepsGates)
{
  build(0, [](TritonCTS& cts) { cts.getParms()->setSinkClusteringSize(0); });
  EXPECT_EQ(copiesOf("icg_spread").size(), 1);
  EXPECT_EQ(copiesOf("icg_many").size(), 1);
  EXPECT_FALSE(isSinkOfFlopTree(inst("icg_many")));
}

TEST_F(ClockGateSinkVariantTest, GateDrivingASkippedNetIsKept)
{
  build(0, [this](TritonCTS& cts) {
    cts.getParms()->setSkipNets(block_->findNet("gck_many"));
  });
  const std::vector<odb::dbInst*> copies = copiesOf("icg_many");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_EQ(copies[0]->getMaster()->getName(), "CLKGATE_X1");
  EXPECT_EQ(clockDriver("many0", "CK"), "icg_many");
}

TEST_F(ClockGateSinkVariantTest, GateDrivingAClockRootKeepsItsTree)
{
  build(0, [](TritonCTS& cts) { cts.setClockNets("clk gck_many"); });
  const std::vector<odb::dbInst*> copies = copiesOf("icg_many");
  ASSERT_EQ(copies.size(), 1);
  EXPECT_FALSE(isSinkOfFlopTree(copies[0]));
}

}  // namespace

// Splitting a clock gate across a wide span stretches its enable net.
// CTS must repair that enable net via Resizer::repairNets before latency
// balancing.
TEST_F(ClockGateSinkVariantTest, SplitGateEnableNetIsRepaired)
{
  odb::dbNet* en_spread = nullptr;
  build(0, [&](TritonCTS&) {
    block_->setDieArea(odb::Rect(0, 0, um(1400), um(450)));
    block_->setCoreArea(odb::Rect(um(10), um(10), um(1390), um(440)));
    odb::dbMaster* buf = db_->findMaster("BUF_X1");
    ASSERT_NE(buf, nullptr);
    odb::dbInst* en_drv = odb::dbInst::create(block_, buf, "en_spread_drv");
    place("en_spread_drv", 20, 360);
    en_drv->findITerm("A")->connect(block_->findNet("en"));

    en_spread = odb::dbNet::create(block_, "en_spread");
    en_drv->findITerm("Z")->connect(en_spread);
    odb::dbITerm* icg_e = inst("icg_spread")->findITerm("E");
    icg_e->disconnect();
    icg_e->connect(en_spread);
    for (int j = 0; j < 4; ++j) {
      place("spread" + std::to_string(j), 100 + j * 400, 360);
    }
    sta_->postReadDef(block_);
    initStaDefaultSdc();
  });

  const std::vector<odb::dbInst*> copies = copiesOf("icg_spread");
  ASSERT_EQ(copies.size(), 4);
  int direct_loads = 0;
  for (odb::dbInst* copy : copies) {
    if (copy->findITerm("E")->getNet() == en_spread) {
      ++direct_loads;
    }
  }
  EXPECT_LT(direct_loads, 4)
      << "Expected repairClockGateEnableNets to buffer en_spread";
}

// When an SDC clock is defined on a buffer/mux/ICG output nested inside
// another clock's fan-out, LatencyBalancer::buildGraph must stop at the nested
// clock root so useful-skew delay buffers are realized once, not twice.
TEST_F(ClockGateSinkVariantTest, NestedClockRootRealizesUsefulSkewOnce)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "nested_useful_skew");
  block_->setDefUnits(2000);
  block_->setDieArea(odb::Rect(0, 0, um(200), um(100)));
  block_->setCoreArea(odb::Rect(um(5), um(5), um(195), um(95)));

  odb::dbMaster* dff = db_->findMaster("DFF_X1");
  odb::dbMaster* buf = db_->findMaster("BUF_X1");
  ASSERT_NE(dff, nullptr);
  ASSERT_NE(buf, nullptr);

  odb::dbNet* clk = odb::dbNet::create(block_, "clk");
  clk->setSigType(odb::dbSigType::CLOCK);
  odb::dbBTerm* clk_bt = odb::dbBTerm::create(clk, "clk");
  clk_bt->setSigType(odb::dbSigType::CLOCK);
  clk_bt->setIoType(odb::dbIoType::INPUT);
  odb::dbBPin* clk_bp = odb::dbBPin::create(clk_bt);
  clk_bp->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbBox::create(
      clk_bp, db_->getTech()->findLayer("metal5"), 0, 0, 2000, 2000);

  auto make_group
      = [&](odb::dbNet* clk_net, const std::string& prefix, double y0) {
          for (int c = 0; c < 4; ++c) {
            const double y = y0 + c * 6.0;
            odb::dbInst* r1 = odb::dbInst::create(
                block_, dff, (prefix + "r1_" + std::to_string(c)).c_str());
            odb::dbInst* r2 = odb::dbInst::create(
                block_, dff, (prefix + "r2_" + std::to_string(c)).c_str());
            odb::dbInst* r3 = odb::dbInst::create(
                block_, dff, (prefix + "r3_" + std::to_string(c)).c_str());
            place(r1->getName(), 10, y);
            place(r2->getName(), 180, y);
            place(r3->getName(), 190, y);
            for (odb::dbInst* ff : {r1, r2, r3}) {
              ff->findITerm("CK")->connect(clk_net);
            }
            odb::dbITerm* prev = r1->findITerm("Q");
            for (int i = 0; i < 16; ++i) {
              const std::string bname
                  = prefix + "u_" + std::to_string(c) + "_" + std::to_string(i);
              odb::dbInst* b = odb::dbInst::create(block_, buf, bname.c_str());
              place(bname, 20 + i * 10, y);
              odb::dbNet* n = odb::dbNet::create(
                  block_,
                  (prefix + "s1_" + std::to_string(c) + "_" + std::to_string(i))
                      .c_str());
              prev->connect(n);
              b->findITerm("A")->connect(n);
              prev = b->findITerm("Z");
            }
            odb::dbNet* s1_end = odb::dbNet::create(
                block_, (prefix + "s1l_" + std::to_string(c)).c_str());
            prev->connect(s1_end);
            r2->findITerm("D")->connect(s1_end);
            odb::dbNet* s2 = odb::dbNet::create(
                block_, (prefix + "s2_" + std::to_string(c)).c_str());
            r2->findITerm("Q")->connect(s2);
            r3->findITerm("D")->connect(s2);
          }
        };

  make_group(clk, "a_", 10.0);

  odb::dbInst* buf_b = odb::dbInst::create(block_, buf, "bufB");
  place("bufB", 8, 40);
  buf_b->findITerm("A")->connect(clk);
  odb::dbNet* clkb = odb::dbNet::create(block_, "clkb");
  clkb->setSigType(odb::dbSigType::CLOCK);
  buf_b->findITerm("Z")->connect(clkb);
  make_group(clkb, "b_", 50.0);

  sta_->postReadDef(block_);
  const float period = sta_->units()->timeUnit()->userToSta(0.30);
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  sta_->makeClock("clk",
                  clk_pins,
                  /*add_to_pins=*/false,
                  period,
                  {0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());
  sta::PinSet clkb_pins(db_network_);
  clkb_pins.insert(db_network_->dbToSta(buf_b->findITerm("Z")));
  sta_->makeClock("clkb",
                  clkb_pins,
                  /*add_to_pins=*/false,
                  period,
                  {0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setHWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setVWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  ep_.estimateWireParasitics();

  const float wns_before = sta_->worstSlack(sta::MinMax::max());
  ASSERT_LT(wns_before, -sta_->units()->timeUnit()->userToSta(0.10));

  runCts([](TritonCTS& cts) {
    cts.getParms()->setUsefulSkew(true);
    cts.getParms()->setSinkClusteringSize(8);
    cts.getParms()->setMaxDiameter(60);
  });

  for (sta::Clock* c : sta_->cmdSdc()->clocks()) {
    sta_->setPropagatedClock(c, sta_->cmdMode());
  }
  ep_.estimateWireParasitics();

  odb::dbDoubleProperty* prop
      = odb::dbDoubleProperty::find(inst("b_r2_0"), "useful_skew_target");
  ASSERT_NE(prop, nullptr);
  const double target = prop->getValue();
  ASSERT_GT(target, sta_->units()->timeUnit()->userToSta(0.10));

  auto ck_arrival = [&](const char* name) {
    sta::Pin* pin = db_network_->dbToSta(inst(name)->findITerm("CK"));
    sta::Vertex* v = sta_->graph()->pinLoadVertex(pin);
    return static_cast<double>(sta_->arrival(
        v, sta::RiseFallBoth::rise(), sta_->scenes(), sta::MinMax::max()));
  };
  const double realized_skew = ck_arrival("b_r2_0") - ck_arrival("b_r1_0");
  // Realized skew must track a single copy of target, not 2x target.
  EXPECT_LT(realized_skew, 1.5 * target);
  EXPECT_GT(realized_skew, 0.5 * target);

  const float wns_after = sta_->worstSlack(sta::MinMax::max());
  EXPECT_GT(wns_after, wns_before + sta_->units()->timeUnit()->userToSta(0.10));
}

// When solveDP overshoots dlyDiff on a higher-delay sibling group,
// balanceLatencies must carry the overshoot via [minResidual, maxResidual]
// instead of compounding extra buffer stages across siblings.
TEST_F(ClockGateSinkVariantTest, LatencyBalancerCarriesOvershootAcrossSiblings)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "overshoot_carry");
  block_->setDefUnits(2000);
  block_->setDieArea(odb::Rect(0, 0, um(200), um(200)));
  block_->setCoreArea(odb::Rect(um(5), um(5), um(195), um(195)));

  odb::dbMaster* clkbuf = db_->findMaster("CLKBUF_X3");
  odb::dbMaster* dff = db_->findMaster("DFF_X1");
  ASSERT_NE(clkbuf, nullptr);
  ASSERT_NE(dff, nullptr);

  odb::dbNet* clk_in = odb::dbNet::create(block_, "clk");
  clk_in->setSigType(odb::dbSigType::CLOCK);
  odb::dbBTerm* clk_bt = odb::dbBTerm::create(clk_in, "clk");
  clk_bt->setSigType(odb::dbSigType::CLOCK);
  clk_bt->setIoType(odb::dbIoType::INPUT);
  odb::dbBPin* clk_bp = odb::dbBPin::create(clk_bt);
  clk_bp->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbBox::create(
      clk_bp, db_->getTech()->findLayer("metal5"), 0, 0, 2000, 2000);

  odb::dbInst* root_buf = odb::dbInst::create(block_, clkbuf, "clkbuf_0");
  place("clkbuf_0", 50, 50);
  root_buf->findITerm("A")->connect(clk_in);

  odb::dbNet* leaf_net = odb::dbNet::create(block_, "clk_leaf");
  leaf_net->setSigType(odb::dbSigType::CLOCK);
  root_buf->findITerm("Z")->connect(leaf_net);

  // Five-step ladder {5, 4, 3, 2, 1, 0} * 0.65 * D. Without interval-midpoint
  // overshoot tracking, each 0.65*D diff inserts a ~1.0*D buffer, stacking 5
  // stages (5.0*D delivered vs 3.25*D target). Interval-midpoint tracking keeps
  // total buffers <= 4.
  std::vector<odb::dbInst*> ffs;
  for (int i = 0; i <= 5; ++i) {
    odb::dbInst* ff
        = odb::dbInst::create(block_, dff, ("ff_" + std::to_string(i)).c_str());
    place(ff->getName(), 50, 50);
    ff->findITerm("CK")->connect(leaf_net);
    ffs.push_back(ff);
  }

  sta_->postReadDef(block_);
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  const float period = sta_->units()->timeUnit()->userToSta(1.0);
  sta_->makeClock("clk",
                  clk_pins,
                  /*add_to_pins=*/false,
                  period,
                  {0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());
  sta_->setPropagatedClock(sta_->cmdSdc()->findClock("clk"), sta_->cmdMode());
  ep_.setHWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setVWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  sta_->ensureGraph();
  sta_->ensureLevelized();
  ep_.estimateWireParasitics();

  CtsOptions options(&logger_, &stt_);
  options.setBufferList({"CLKBUF_X3"});
  options.setDlyBufferList({"CLKBUF_X3"});
  options.setRootBuffer("CLKBUF_X3");
  options.setSinkBuffer("CLKBUF_X3");
  options.setWireSegmentUnit(20);
  TechChar tech_char(
      &options, db_.get(), sta_.get(), &resizer_, &ep_, db_network_, &logger_);
  tech_char.initCharBuffer({"CLKBUF_X3"});
  const double buf_delay
      = tech_char.computeBufferDelay("CLKBUF_X3", "CLKBUF_X3", 0.0);
  ASSERT_GT(buf_delay, 0.0);

  for (int i = 1; i <= 5; ++i) {
    odb::dbDoubleProperty::create(
        ffs[i], "useful_skew_target", i * 0.65 * buf_delay);
  }

  Clock clock("clk", "clk", "clk", um(50), um(50));
  HTreeBuilder root(&options, clock, nullptr, &logger_, db_.get());
  root.setTechChar(tech_char);
  root.setTopInputNet(clk_in);

  sta::Scene* corner = sta_->cmdScene();
  const double cap_per_dbu
      = ep_.wireClkCapacitance(corner) * 1e-6 / block_->getDbUnitsPerMicron();
  const double res_per_dbu
      = ep_.wireClkResistance(corner) * 1e-6 / block_->getDbUnitsPerMicron();

  LatencyBalancer balancer(&root,
                           &options,
                           &logger_,
                           db_.get(),
                           db_network_,
                           sta_.get(),
                           &tech_char,
                           cap_per_dbu,
                           res_per_dbu,
                           /*useful_skew=*/true);
  const int inserted = balancer.run();
  EXPECT_GE(inserted, 3);
  EXPECT_LE(inserted, 4);
  EXPECT_NE(ffs[5]->findITerm("CK")->getNet(), leaf_net);
  EXPECT_EQ(ffs[0]->findITerm("CK")->getNet(), leaf_net);
}

// Under -clk_nets without an SDC clock, an internal clock net between two
// cascaded clock gates starts with dbSigType::SIGNAL. Relocating the second
// gate must repair its real enable net without buffering the internal clock
// net as a signal net.
TEST_F(ClockGateSinkVariantTest,
       TwoLevelClockGateUnderClkNetsSkipsInternalClockNet)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "two_level_clk_nets");
  block_->setDefUnits(2000);
  block_->setDieArea(odb::Rect(0, 0, um(1400), um(200)));
  block_->setCoreArea(odb::Rect(um(10), um(10), um(1390), um(190)));

  odb::dbMaster* clkgate = db_->findMaster("CLKGATE_X1");
  odb::dbMaster* buf = db_->findMaster("BUF_X1");
  odb::dbMaster* dff = db_->findMaster("DFF_X1");
  ASSERT_NE(clkgate, nullptr);
  ASSERT_NE(buf, nullptr);
  ASSERT_NE(dff, nullptr);

  auto make_input_port = [&](const char* name, odb::dbSigType sig_type) {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    net->setSigType(sig_type);
    odb::dbBTerm* bt = odb::dbBTerm::create(net, name);
    bt->setSigType(sig_type);
    bt->setIoType(odb::dbIoType::INPUT);
    odb::dbBPin* bp = odb::dbBPin::create(bt);
    bp->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbBox::create(
        bp, db_->getTech()->findLayer("metal5"), 0, 0, 2000, 2000);
    return net;
  };

  odb::dbNet* clk = make_input_port("clk", odb::dbSigType::CLOCK);
  odb::dbNet* en_in = make_input_port("en_in", odb::dbSigType::SIGNAL);

  odb::dbInst* en_drv = odb::dbInst::create(block_, buf, "en_drv");
  place("en_drv", 20, 100);
  en_drv->findITerm("A")->connect(en_in);
  odb::dbNet* en2 = odb::dbNet::create(block_, "en2");
  en_drv->findITerm("Z")->connect(en2);

  // First-level gate drives internal clock net gck1 (default SIGNAL sigType).
  odb::dbInst* icg1 = odb::dbInst::create(block_, clkgate, "icg1");
  place("icg1", 20, 50);
  icg1->findITerm("CK")->connect(clk);
  icg1->findITerm("E")->connect(en_in);
  odb::dbNet* gck1 = odb::dbNet::create(block_, "gck1");
  icg1->findITerm("GCK")->connect(gck1);

  // Second-level gate starts far from its sinks so cloneClockGaters relocates
  // it across a >1000 um span, stretching both gck1 and en2.
  odb::dbInst* icg2 = odb::dbInst::create(block_, clkgate, "icg2");
  place("icg2", 1000, 50);
  icg2->findITerm("CK")->connect(gck1);
  icg2->findITerm("E")->connect(en2);
  odb::dbNet* gck2 = odb::dbNet::create(block_, "gck2");
  icg2->findITerm("GCK")->connect(gck2);

  for (int i = 0; i < 4; ++i) {
    odb::dbInst* ff
        = odb::dbInst::create(block_, dff, ("ff_" + std::to_string(i)).c_str());
    place(ff->getName(), 1200 + i * 10, 50);
    ff->findITerm("CK")->connect(gck2);
  }

  sta_->postReadDef(block_);
  // Intentionally no create_clock: CTS is driven solely via -clk_nets.
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setHWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setVWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  ep_.estimateWireParasitics();

  runCts([](TritonCTS& cts) {
    cts.setClockNets("gck2");
    cts.getParms()->setSinkClustering(false);
  });

  // gck1 is an internal clock net and must NOT be buffered by repairNets.
  EXPECT_EQ(icg2->findITerm("CK")->getNet(), gck1);
  // en2 is a real enable net stretched by icg2's relocation and MUST be
  // repaired.
  EXPECT_NE(icg2->findITerm("E")->getNet(), en2);
}

// When a nested generated-clock source shares an intermediate clock buffer
// with a sibling flop needing positive useful skew, LatencyBalancer must
// anchor the nested clock source at 0 ps so the sibling's delay buffers are
// placed on the sibling branch rather than hoisted upstream onto the generated
// clock domain.
TEST_F(ClockGateSinkVariantTest,
       NestedClockSourceAnchorsUsefulSkewAgainstSiblingHoisting)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "nested_clock_anchor");
  block_->setDefUnits(2000);
  block_->setDieArea(odb::Rect(0, 0, um(200), um(200)));
  block_->setCoreArea(odb::Rect(um(5), um(5), um(195), um(195)));

  odb::dbMaster* clkbuf = db_->findMaster("CLKBUF_X3");
  odb::dbMaster* dff = db_->findMaster("DFF_X1");
  ASSERT_NE(clkbuf, nullptr);
  ASSERT_NE(dff, nullptr);

  odb::dbNet* clk_in = odb::dbNet::create(block_, "clk");
  clk_in->setSigType(odb::dbSigType::CLOCK);
  odb::dbBTerm* clk_bt = odb::dbBTerm::create(clk_in, "clk");
  clk_bt->setSigType(odb::dbSigType::CLOCK);
  clk_bt->setIoType(odb::dbIoType::INPUT);
  odb::dbBPin* clk_bp = odb::dbBPin::create(clk_bt);
  clk_bp->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbBox::create(
      clk_bp, db_->getTech()->findLayer("metal5"), 0, 0, 2000, 2000);

  odb::dbInst* root_buf = odb::dbInst::create(block_, clkbuf, "root_buf");
  place("root_buf", 50, 50);
  root_buf->findITerm("A")->connect(clk_in);
  odb::dbNet* top_net = odb::dbNet::create(block_, "top_net");
  top_net->setSigType(odb::dbSigType::CLOCK);
  root_buf->findITerm("Z")->connect(top_net);

  odb::dbInst* anchor_ff = odb::dbInst::create(block_, dff, "anchor_ff");
  place("anchor_ff", 50, 60);
  anchor_ff->findITerm("CK")->connect(top_net);

  odb::dbInst* shared_buf = odb::dbInst::create(block_, clkbuf, "shared_buf");
  place("shared_buf", 60, 50);
  shared_buf->findITerm("A")->connect(top_net);
  odb::dbNet* sub_net = odb::dbNet::create(block_, "sub_net");
  sub_net->setSigType(odb::dbSigType::CLOCK);
  shared_buf->findITerm("Z")->connect(sub_net);

  odb::dbInst* skewed_ff = odb::dbInst::create(block_, dff, "skewed_ff");
  place("skewed_ff", 70, 50);
  skewed_ff->findITerm("CK")->connect(sub_net);

  odb::dbInst* gen_clk_buf = odb::dbInst::create(block_, clkbuf, "gen_clk_buf");
  place("gen_clk_buf", 70, 60);
  gen_clk_buf->findITerm("A")->connect(sub_net);
  odb::dbNet* gen_net = odb::dbNet::create(block_, "gen_net");
  gen_net->setSigType(odb::dbSigType::CLOCK);
  gen_clk_buf->findITerm("Z")->connect(gen_net);

  odb::dbInst* gen_ff = odb::dbInst::create(block_, dff, "gen_ff");
  place("gen_ff", 80, 60);
  gen_ff->findITerm("CK")->connect(gen_net);

  sta_->postReadDef(block_);
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  const float period = sta_->units()->timeUnit()->userToSta(1.0);
  sta_->makeClock("clk",
                  clk_pins,
                  /*add_to_pins=*/false,
                  period,
                  {0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());
  sta::PinSet gen_pins(db_network_);
  gen_pins.insert(db_network_->dbToSta(gen_clk_buf->findITerm("Z")));
  sta_->makeGeneratedClock("gen_clk",
                           gen_pins,
                           /*add_to_pins=*/false,
                           db_network_->dbToSta(gen_clk_buf->findITerm("A")),
                           sta_->cmdSdc()->findClock("clk"),
                           /*divide_by=*/1,
                           /*multiply_by=*/0,
                           /*duty_cycle=*/0.0f,
                           /*invert=*/false,
                           /*combinational=*/false,
                           sta::IntSeq{},
                           sta::FloatSeq{},
                           /*comment=*/"",
                           sta_->cmdMode());
  for (sta::Clock* c : sta_->cmdSdc()->clocks()) {
    sta_->setPropagatedClock(c, sta_->cmdMode());
  }
  ep_.setHWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  ep_.setVWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
  sta_->ensureGraph();
  sta_->ensureLevelized();
  ep_.estimateWireParasitics();

  CtsOptions options(&logger_, &stt_);
  options.setBufferList({"CLKBUF_X3"});
  options.setDlyBufferList({"CLKBUF_X3"});
  options.setRootBuffer("CLKBUF_X3");
  options.setSinkBuffer("CLKBUF_X3");
  options.setWireSegmentUnit(20);
  TechChar tech_char(
      &options, db_.get(), sta_.get(), &resizer_, &ep_, db_network_, &logger_);
  tech_char.initCharBuffer({"CLKBUF_X3"});
  const double buf_delay
      = tech_char.computeBufferDelay("CLKBUF_X3", "CLKBUF_X3", 0.0);
  ASSERT_GT(buf_delay, 0.0);

  odb::dbDoubleProperty::create(
      skewed_ff, "useful_skew_target", 2.0 * buf_delay);

  Clock clock("clk", "clk", "clk", um(50), um(50));
  HTreeBuilder root(&options, clock, nullptr, &logger_, db_.get());
  root.setTechChar(tech_char);
  root.setTopInputNet(clk_in);

  sta::Scene* corner = sta_->cmdScene();
  const double cap_per_dbu
      = ep_.wireClkCapacitance(corner) * 1e-6 / block_->getDbUnitsPerMicron();
  const double res_per_dbu
      = ep_.wireClkResistance(corner) * 1e-6 / block_->getDbUnitsPerMicron();

  LatencyBalancer balancer(&root,
                           &options,
                           &logger_,
                           db_.get(),
                           db_network_,
                           sta_.get(),
                           &tech_char,
                           cap_per_dbu,
                           res_per_dbu,
                           /*useful_skew=*/true);
  const int inserted = balancer.run();
  EXPECT_GE(inserted, 2);
  // Delay must stay on skewed_ff's branch and NOT be hoisted upstream of
  // shared_buf or placed onto the nested generated-clock source.
  EXPECT_EQ(shared_buf->findITerm("A")->getNet(), top_net);
  EXPECT_EQ(gen_clk_buf->findITerm("A")->getNet(), sub_net);
  EXPECT_NE(skewed_ff->findITerm("CK")->getNet(), sub_net);
}

}  // namespace cts
