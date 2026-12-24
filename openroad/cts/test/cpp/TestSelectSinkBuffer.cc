// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <string>
#include <vector>

#include "CtsOptions.h"
#include "cts/TritonCTS.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "sta/Clock.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"

namespace cts {

namespace {

// Tests cluster-load and slew-aware sink buffer selection in
// TritonCTS::selectSinkBuffer().
class SelectSinkBufferTest : public tst::IntegratedFixture
{
 protected:
  SelectSinkBufferTest()
      : tst::IntegratedFixture(tst::Technology::kNangate45,
                               "_main/openroad/cts/test/")
  {
  }

  void SetUp() override
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib_->getTech());
    std::vector<odb::dbLib*> libs{lib_};
    odb::defin reader(db_.get(), &logger_);
    const std::string def = getFilePath(test_root_path_ + "check_buffers.def");
    ASSERT_TRUE(reader.readChip(libs, def.c_str(), chip));
    block_ = chip->getBlock();
    sta_->postReadDef(block_);

    constexpr float kPeriod = 5e-9;
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->dbToSta(block_->findBTerm("clk")));
    sta_->makeClock("clk",
                    clk_pins,
                    false,
                    kPeriod,
                    {0, kPeriod / 2},
                    "",
                    sta_->cmdScene()->mode());
    clk_ = sta_->cmdScene()->mode()->sdc()->findClock("clk");
    ASSERT_NE(clk_, nullptr);
    setClockWireCap(2e-10);  // 0.2 fF/um

    cts_ = std::make_unique<TritonCTS>(
        &logger_, db_.get(), db_network_, sta_.get(), &stt_, &resizer_, &ep_);
    cts_->getParms()->setSinkClustering(true);
    cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
    cts_->setRootBuffer("CLKBUF_X3");
  }

  void setClockWireCap(double cap_per_meter)
  {
    constexpr double kRes = 2.5e5;
    ep_.setHWireClkRC(db_->getTech(), sta_->cmdScene(), kRes, cap_per_meter);
    ep_.setVWireClkRC(db_->getTech(), sta_->cmdScene(), kRes, cap_per_meter);
  }

  void setSignalWireCap(double cap_per_meter)
  {
    constexpr double kRes = 2.5e5;
    ep_.setHWireSignalRC(db_->getTech(), sta_->cmdScene(), kRes, cap_per_meter);
    ep_.setVWireSignalRC(db_->getTech(), sta_->cmdScene(), kRes, cap_per_meter);
  }

  std::string selectSinkFor(unsigned cluster_size,
                            double max_diameter_um,
                            const char* sink_buffers = "")
  {
    cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
    cts_->setRootBuffer("CLKBUF_X3");
    cts_->setSinkBuffer(sink_buffers);
    cts_->getParms()->setWireSegmentUnit(0);
    cts_->getParms()->setSinkClusteringSize(cluster_size);
    cts_->getParms()->setMaxDiameter(max_diameter_um);
    cts_->runTritonCts();
    return cts_->getParms()->getSinkBuffer();
  }

  std::string selectSinkAutoDiameter(unsigned cluster_size)
  {
    cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
    cts_->setRootBuffer("CLKBUF_X3");
    cts_->setSinkBuffer("");
    cts_->getParms()->setWireSegmentUnit(0);
    cts_->getParms()->setSinkClusteringSize(cluster_size);
    cts_->getParms()->resetMaxDiameter();
    cts_->runTritonCts();
    return cts_->getParms()->getSinkBuffer();
  }

  sta::Clock* clk_ = nullptr;
  std::unique_ptr<TritonCTS> cts_;
};

// Enlarging the die/core area 10x without changing cluster parameters must not
// inflate the leaf sink buffer.
TEST_F(SelectSinkBufferTest, CoreSpanDoesNotInflateSinkBuffer)
{
  const std::string small_die_buf = selectSinkFor(/*cluster_size=*/4,
                                                  /*max_diameter_um=*/15.0);
  EXPECT_EQ(small_die_buf, "CLKBUF_X1");

  const int dbu = block_->getDbUnitsPerMicron();
  const odb::Rect big_area(0, 0, 2000 * dbu, 2000 * dbu);
  block_->setDieArea(big_area);
  block_->setCoreArea(big_area);

  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            small_die_buf);
}

// Growing the cluster size and diameter scales the sink buffer up accordingly.
TEST_F(SelectSinkBufferTest, ClusterLoadScalesSinkBuffer)
{
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            "CLKBUF_X1");
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/10, /*max_diameter_um=*/30.0),
            "CLKBUF_X2");
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/30, /*max_diameter_um=*/50.0),
            "CLKBUF_X3");
}

// Clock wire capacitance (without signal wire RC) drives sink buffer sizing.
TEST_F(SelectSinkBufferTest, UsesClockWireCapacitance)
{
  setClockWireCap(1e-11);
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/20.0),
            "CLKBUF_X1");

  setClockWireCap(1.5e-9);
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/20.0),
            "CLKBUF_X3");
}

// When clock wire capacitance is unset, sizing falls back to signal wire cap.
TEST_F(SelectSinkBufferTest, FallsBackToSignalWireCapacitance)
{
  setClockWireCap(0.0);
  setSignalWireCap(1e-11);
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/20.0),
            "CLKBUF_X1");

  setSignalWireCap(1.5e-9);
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/20.0),
            "CLKBUF_X3");
}

// Tightening the SDC clock-path slew limit upsizes the sink buffer.
TEST_F(SelectSinkBufferTest, RespectsSdcClockSlewLimit)
{
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            "CLKBUF_X1");

  sta::Sdc* sdc = sta_->cmdScene()->mode()->sdc();
  sdc->setSlewLimit(clk_,
                    sta::RiseFallBoth::riseFall(),
                    sta::PathClkOrData::clk,
                    sta::MinMax::max(),
                    1.0e-11f);  // 10 ps
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            "CLKBUF_X3");
}

// A faster clock period tightens the derived slew target and upsizes the leaf
// sink buffer.
TEST_F(SelectSinkBufferTest, ClockPeriodLimitsTargetSlew)
{
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            "CLKBUF_X1");

  constexpr float kFastPeriod = 1.0e-10f;  // 100 ps
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->dbToSta(block_->findBTerm("clk")));
  sta_->makeClock("clk",
                  clk_pins,
                  false,
                  kFastPeriod,
                  {0, kFastPeriod / 2},
                  "",
                  sta_->cmdScene()->mode());
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            "CLKBUF_X2");
}

// In automatic clustering mode, empty die growth preserves the buffer, sparse
// register spread upsizes it, and subtracting macro footprints lowers it back.
TEST_F(SelectSinkBufferTest, AutoClusteringScalesWithDensityAndMacroArea)
{
  setClockWireCap(1e-10);  // 0.1 fF/um
  const std::string dense_buf = selectSinkAutoDiameter(/*cluster_size=*/10);
  EXPECT_EQ(dense_buf, "CLKBUF_X2");

  const int dbu = block_->getDbUnitsPerMicron();
  const odb::Rect big_area(0, 0, 2000 * dbu, 2000 * dbu);
  block_->setDieArea(big_area);
  block_->setCoreArea(big_area);
  EXPECT_EQ(selectSinkAutoDiameter(/*cluster_size=*/10), dense_buf);

  odb::Rect sinks_bbox;
  sinks_bbox.mergeInit();
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->isPlaced() && !inst->isBlock()) {
      int x = 0;
      int y = 0;
      inst->getLocation(x, y);
      inst->setLocation(x * 4, y * 4);
      sinks_bbox.merge(inst->getLocation());
    }
  }
  EXPECT_EQ(selectSinkAutoDiameter(/*cluster_size=*/10), "CLKBUF_X3");

  // Cover most of the sparse register bounding box with a placed macro so the
  // available standard-cell area shrinks back toward dense register spacing.
  odb::dbMaster* macro = odb::dbMaster::create(lib_, "SYNTH_MACRO");
  macro->setType(odb::dbMasterType::BLOCK);
  macro->setWidth(static_cast<int>(sinks_bbox.dx() * 0.95));
  macro->setHeight(static_cast<int>(sinks_bbox.dy() * 0.95));
  macro->setFrozen();
  db_network_->readLefAfter(lib_);
  odb::dbInst* macro_inst = odb::dbInst::create(block_, macro, "u_macro");
  macro_inst->setLocation(sinks_bbox.xMin(), sinks_bbox.yMin());
  macro_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  EXPECT_EQ(selectSinkAutoDiameter(/*cluster_size=*/10), dense_buf);
}

// Inverter-based sink buffer lists evaluate inverting rise/fall slew arcs,
// selecting a mid-sized inverter rather than collapsing to INV_X1 (zero slew)
// or falling back to INV_X8 (infinite slew / missing arcs).
TEST_F(SelectSinkBufferTest, HandlesInverterBufferList)
{
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/10,
                          /*max_diameter_um=*/30.0,
                          "INV_X1 INV_X2 INV_X4 INV_X8"),
            "INV_X2");
}

// Passing the documented default derate matches implicit default behavior for
// both root and sink buffers, and tightening it forces a stronger sink buffer.
TEST_F(SelectSinkBufferTest, ExplicitDefaultDerateMatchesImplicitDefault)
{
  cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
  cts_->setRootBuffer("");
  cts_->getParms()->setWireSegmentUnit(0);
  cts_->getParms()->setSinkClusteringSize(4);
  cts_->getParms()->setMaxDiameter(15.0);
  cts_->runTritonCts();
  const std::string implicit_root = cts_->getParms()->getRootBuffer();
  const std::string implicit_sink = cts_->getParms()->getSinkBuffer();
  EXPECT_EQ(implicit_sink, "CLKBUF_X1");

  cts_->getParms()->setSinkBufferMaxCapDerate(
      cts_->getParms()->getSinkBufferMaxCapDerate());
  cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
  cts_->setRootBuffer("");
  cts_->getParms()->setWireSegmentUnit(0);
  cts_->runTritonCts();
  EXPECT_EQ(cts_->getParms()->getRootBuffer(), implicit_root);
  EXPECT_EQ(cts_->getParms()->getSinkBuffer(), implicit_sink);

  cts_->getParms()->setSinkBufferMaxCapDerate(0.01);
  EXPECT_EQ(selectSinkFor(/*cluster_size=*/4, /*max_diameter_um=*/15.0),
            "CLKBUF_X3");

  // Tightening derate also scales inferred root buffer selection (0.01 *
  // derate).
  setSignalWireCap(2e-11);
  cts_->getParms()->setSinkBufferMaxCapDerate(1.0);
  cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
  cts_->setRootBuffer("");
  cts_->setSinkBuffer("");
  cts_->getParms()->setWireSegmentUnit(0);
  cts_->runTritonCts();
  EXPECT_EQ(cts_->getParms()->getRootBuffer(), "CLKBUF_X2");

  cts_->getParms()->setSinkBufferMaxCapDerate(0.1);
  cts_->setBufferList("CLKBUF_X1 CLKBUF_X2 CLKBUF_X3");
  cts_->setRootBuffer("");
  cts_->setSinkBuffer("");
  cts_->getParms()->setWireSegmentUnit(0);
  cts_->runTritonCts();
  EXPECT_EQ(cts_->getParms()->getRootBuffer(), "CLKBUF_X3");
}

}  // namespace

}  // namespace cts
