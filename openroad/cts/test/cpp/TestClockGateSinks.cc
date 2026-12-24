// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "CtsOptions.h"
#include "cts/TritonCTS.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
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

  static odb::Point pinAvgXY(odb::dbITerm* iterm)
  {
    int x = 0;
    int y = 0;
    unsigned count = 0;
    odb::dbITermShapeItr itr;
    odb::dbShape shape;
    for (itr.begin(iterm); itr.next(shape);) {
      if (!shape.isVia()) {
        x += shape.xMin() + (shape.xMax() - shape.xMin()) / 2;
        y += shape.yMin() + (shape.yMax() - shape.yMin()) / 2;
        ++count;
      }
    }
    return count > 0 ? odb::Point(x / static_cast<int>(count),
                                  y / static_cast<int>(count))
                     : odb::Point(0, 0);
  }

  // Shifts moved so its CK pin shares the exact DBU coordinate of target's CK.
  void alignClockPin(odb::dbInst* moved, odb::dbInst* target)
  {
    const odb::Point target_pt = pinAvgXY(target->findITerm("CK"));
    const odb::Point moved_pt = pinAvgXY(moved->findITerm("CK"));
    int x = 0;
    int y = 0;
    moved->getLocation(x, y);
    moved->setLocation(x + target_pt.x() - moved_pt.x(),
                       y + target_pt.y() - moved_pt.y());
    moved->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  bool reachesClockPort(odb::dbInst* inst_obj, const char* pin_name = "CK")
  {
    odb::dbNet* net = inst_obj->findITerm(pin_name)->getNet();
    for (int depth = 0; depth < 32 && net != nullptr; ++depth) {
      for (odb::dbBTerm* bterm : net->getBTerms()) {
        if (bterm->getName() == "clk") {
          return true;
        }
      }
      odb::dbITerm* driver = net->getFirstOutput();
      if (driver == nullptr) {
        return false;
      }
      odb::dbITerm* next_in = nullptr;
      for (odb::dbITerm* iterm : driver->getInst()->getITerms()) {
        if (iterm->isInputSignal() && iterm->getNet() != nullptr) {
          next_in = iterm;
          break;
        }
      }
      net = next_in ? next_in->getNet() : nullptr;
    }
    return false;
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

// A clustered flop sharing its clock-pin coordinate with an unclustered clock
// gate sink must stay on its leaf buffer while the gate is driven by the H-tree
// (not dropped with CTS-0138 or doubled onto both subnets).
TEST_F(ClockGateSinkVariantTest, CoincidentFlopAndGateSinkBothConnected)
{
  build(200, [this](TritonCTS&) {
    // xff199 precedes icg_one in clk->getITerms() (LIFO), exercising
    // [flop, gate] order in mapLocationToSink_.
    alignClockPin(inst("xff199"), inst("icg_one"));
    // icg_extra is created after ff0, exercising [gate, flop] order.
    odb::dbMaster* icg_master = db_->findMaster("CLKGATE_X1");
    odb::dbMaster* dff_master = db_->findMaster("DFF_X1");
    odb::dbNet* gck_extra = odb::dbNet::create(block_, "gck_extra");
    odb::dbInst* icg_extra
        = odb::dbInst::create(block_, icg_master, "icg_extra");
    icg_extra->findITerm("CK")->connect(block_->findNet("clk"));
    icg_extra->findITerm("E")->connect(block_->findNet("en"));
    icg_extra->findITerm("GCK")->connect(gck_extra);
    place("icg_extra", 220, 120);
    odb::dbInst* extra_ff
        = odb::dbInst::create(block_, dff_master, "extra_ff0");
    extra_ff->findITerm("CK")->connect(gck_extra);
    extra_ff->findITerm("D")->connect(block_->findNet("d"));
    place("extra_ff0", 222, 122);
    alignClockPin(inst("ff0"), icg_extra);
  });

  EXPECT_EQ(inst("icg_one")->getMaster()->getName(), "CLKGATE_X1");
  EXPECT_EQ(inst("icg_extra")->getMaster()->getName(), "CLKGATE_X1");
  EXPECT_TRUE(clockDriver("ff0", "CK").starts_with("clkbuf_leaf_"));
  EXPECT_TRUE(clockDriver("xff199", "CK").starts_with("clkbuf_leaf_"));
  EXPECT_FALSE(clockDriver("icg_one", "CK").starts_with("clkbuf_leaf_"));
  EXPECT_FALSE(clockDriver("icg_extra", "CK").starts_with("clkbuf_leaf_"));
  EXPECT_TRUE(reachesClockPort(inst("ff0")));
  EXPECT_TRUE(reachesClockPort(inst("xff199")));
  EXPECT_TRUE(reachesClockPort(inst("icg_one")));
  EXPECT_TRUE(reachesClockPort(inst("icg_extra")));
}

// Two clock-gate sinks (and a clustered flop) sharing a clock-pin coordinate
// must all stay connected when second-level sink clustering runs.
TEST_F(ClockGateSinkVariantTest, CoincidentGateSinksSecondLevelClustering)
{
  build(900, [this](TritonCTS& cts) {
    cts.getParms()->setSinkClusteringSize(2);
    cts.getParms()->setSinkClusteringLevels(1);
    odb::dbMaster* icg_master = db_->findMaster("CLKGATE_X1");
    odb::dbMaster* dff_master = db_->findMaster("DFF_X1");
    odb::dbNet* gck_twin = odb::dbNet::create(block_, "gck_twin");
    odb::dbInst* icg_twin
        = odb::dbInst::create(block_, icg_master, "icg_one_twin");
    icg_twin->findITerm("CK")->connect(block_->findNet("clk"));
    icg_twin->findITerm("E")->connect(block_->findNet("en"));
    icg_twin->findITerm("GCK")->connect(gck_twin);
    place("icg_one_twin", 340, 100);
    odb::dbInst* twin_ff = odb::dbInst::create(block_, dff_master, "twin_ff0");
    twin_ff->findITerm("CK")->connect(gck_twin);
    twin_ff->findITerm("D")->connect(block_->findNet("d"));
    place("twin_ff0", 342, 102);
    alignClockPin(icg_twin, inst("icg_one"));
    alignClockPin(inst("ff0"), inst("icg_one"));
  });

  EXPECT_TRUE(reachesClockPort(inst("ff0")));
  EXPECT_TRUE(reachesClockPort(inst("icg_one")));
  EXPECT_TRUE(reachesClockPort(inst("icg_one_twin")));
}

// When sink clustering runs and the resulting sink region is too small for an
// H-tree level, the single-buffer clock net must drive the leaf buffers and
// unclustered gate sinks rather than re-attaching clustered flops directly.
TEST_F(ClockGateSinkVariantTest, SingleBufferClockNetAfterSinkClustering)
{
  build(200, [this](TritonCTS& cts) {
    cts.getParms()->setSinkClusteringSize(10);
    cts.getParms()->setEnableFakeLutEntries(false);
    // Pack every sink into a 10 um x 10 um square (< minLengthSinkRegion_).
    for (odb::dbInst* inst_obj : block_->getInsts()) {
      place(inst_obj->getName(), 100 + (inst_obj->getId() % 5) * 2, 100);
    }
    alignClockPin(inst("xff199"), inst("icg_one"));
  });

  odb::dbInst* root_buf = inst("clkbuf_0_clk_regs");
  ASSERT_NE(root_buf, nullptr);
  int leaf_buf_count = 0;
  for (odb::dbInst* inst_obj : block_->getInsts()) {
    if (inst_obj->getName().starts_with("clkbuf_leaf_")) {
      ++leaf_buf_count;
      ASSERT_NE(inst_obj->findITerm("A")->getNet(), nullptr)
          << inst_obj->getName();
      EXPECT_EQ(clockDriver(inst_obj->getName(), "A"), "clkbuf_0_clk_regs");
    }
  }
  EXPECT_GT(leaf_buf_count, 0);
  EXPECT_TRUE(clockDriver("xff199", "CK").starts_with("clkbuf_leaf_"));
  EXPECT_EQ(clockDriver("icg_one", "CK"), "clkbuf_0_clk_regs");
  EXPECT_TRUE(reachesClockPort(inst("xff199")));
  EXPECT_TRUE(reachesClockPort(inst("icg_one")));
}

}  // namespace

}  // namespace cts
