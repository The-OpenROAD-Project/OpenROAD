// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <string>
#include <vector>

#include "Clock.h"
#include "CtsOptions.h"
#include "HTreeBuilder.h"
#include "LatencyBalancer.h"
#include "TechChar.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"

namespace cts {

namespace {

class LatencyBalancerMultiOutputTest : public tst::IntegratedFixture
{
 protected:
  LatencyBalancerMultiOutputTest()
      : tst::IntegratedFixture(tst::Technology::kNangate45,
                               "_main/openroad/cts/test/")
  {
  }

  static int um(double v) { return static_cast<int>(v * 2000.0); }

  void SetUp() override
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "multi_output_cell");
    block_->setDefUnits(2000);
    block_->setDieArea(odb::Rect(0, 0, um(200), um(100)));
    block_->setCoreArea(odb::Rect(um(5), um(5), um(195), um(95)));

    clk_in_ = makeInputPort("clk", odb::dbSigType::CLOCK, 0, 0);
    en_net_ = makeInputPort("en", odb::dbSigType::SIGNAL, 0, 10);
    root_buf_ = makeInst("CLKBUF_X3", "root_buf", 20, 50);
    root_buf_->findITerm("A")->connect(clk_in_);
    top_net_ = makeNet("top_net", odb::dbSigType::CLOCK);
    root_buf_->findITerm("Z")->connect(top_net_);
  }

  odb::dbNet* makeNet(const char* name,
                      odb::dbSigType sig = odb::dbSigType::SIGNAL)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    net->setSigType(sig);
    return net;
  }

  odb::dbNet* makeInputPort(const char* name,
                            odb::dbSigType sig,
                            double x,
                            double y)
  {
    odb::dbNet* net = makeNet(name, sig);
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    bterm->setSigType(sig);
    bterm->setIoType(odb::dbIoType::INPUT);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbBox::create(bpin,
                       db_->getTech()->findLayer("metal5"),
                       um(x),
                       um(y),
                       um(x + 1),
                       um(y + 1));
    return net;
  }

  odb::dbInst* makeInst(const char* master_name,
                        const char* inst_name,
                        double x,
                        double y)
  {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << master_name;
    odb::dbInst* inst = odb::dbInst::create(block_, master, inst_name);
    inst->setLocation(um(x), um(y));
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  void initSta(bool case_zero_en = false)
  {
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
    for (sta::Clock* clk : sta_->cmdSdc()->clocks()) {
      sta_->setPropagatedClock(clk, sta_->cmdMode());
    }
    if (case_zero_en) {
      sta_->setCaseAnalysis(
          db_network_->findPin("en"), sta::LogicValue::zero, sta_->cmdMode());
    }
    ep_.setHWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
    ep_.setVWireClkRC(nullptr, sta_->cmdScene(), 3.574e6, 8.081e-11);
    sta_->ensureGraph();
    sta_->ensureLevelized();
    sta_->ensureClkNetwork(sta_->cmdMode());
    ep_.estimateWireParasitics();
  }

  int countDelayBuffersTo(odb::dbITerm* pin, odb::dbNet* expected_root)
  {
    int count = 0;
    odb::dbNet* net = pin->getNet();
    while (net != nullptr && net != expected_root && count < 64) {
      odb::dbITerm* driver = net->getFirstOutput();
      if (driver == nullptr
          || !driver->getInst()->getName().starts_with("delaybuf_")) {
        return -1;
      }
      ++count;
      net = driver->getInst()->findITerm("A")->getNet();
    }
    return net == expected_root ? count : -1;
  }

  double measureBufDelay()
  {
    CtsOptions options(&logger_, &stt_);
    TechChar tech_char(&options,
                       db_.get(),
                       sta_.get(),
                       &resizer_,
                       &ep_,
                       db_network_,
                       &logger_);
    tech_char.initCharBuffer({"CLKBUF_X3"});
    return tech_char.computeBufferDelay("CLKBUF_X3", "CLKBUF_X3", 0.0);
  }

  int runBalancer(bool useful_skew, const std::vector<HTreeBuilder*>& children)
  {
    CtsOptions options(&logger_, &stt_);
    options.setBufferList({"CLKBUF_X3"});
    options.setDlyBufferList({"CLKBUF_X3"});
    options.setRootBuffer("CLKBUF_X3");
    options.setSinkBuffer("CLKBUF_X3");
    options.setWireSegmentUnit(20);
    TechChar tech_char(&options,
                       db_.get(),
                       sta_.get(),
                       &resizer_,
                       &ep_,
                       db_network_,
                       &logger_);
    tech_char.initCharBuffer({"CLKBUF_X3"});

    Clock root_clock("clk", "clk", "clk", um(20), um(50));
    HTreeBuilder root(&options, root_clock, nullptr, &logger_, db_.get());
    root.setTechChar(tech_char);
    root.setTopInputNet(clk_in_);
    for (HTreeBuilder* child : children) {
      root.addChild(child);
    }

    sta::Scene* scene = sta_->cmdScene();
    const double cap_per_dbu
        = ep_.wireClkCapacitance(scene) * 1e-6 / block_->getDbUnitsPerMicron();
    const double res_per_dbu
        = ep_.wireClkResistance(scene) * 1e-6 / block_->getDbUnitsPerMicron();

    LatencyBalancer balancer(&root,
                             &options,
                             &logger_,
                             db_.get(),
                             db_network_,
                             sta_.get(),
                             &tech_char,
                             cap_per_dbu,
                             res_per_dbu,
                             useful_skew);
    return balancer.run();
  }

  odb::dbBlock* block_ = nullptr;
  odb::dbNet* clk_in_ = nullptr;
  odb::dbNet* en_net_ = nullptr;
  odb::dbInst* root_buf_ = nullptr;
  odb::dbNet* top_net_ = nullptr;
};

TEST_F(LatencyBalancerMultiOutputTest, SecondOutputBalancedWhenFirstUnconnected)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  // HA_X1 lists CO before S in LEF; leave CO unconnected and clock via S.
  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("S")->connect(s_net);

  odb::dbInst* skewed = makeInst("DFF_X1", "skewed_ff", 60, 40);
  skewed->findITerm("CK")->connect(s_net);

  initSta();
  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(skewed, "useful_skew_target", 2.0 * buf_delay);

  const int inserted = runBalancer(/*useful_skew=*/true, {});
  EXPECT_GE(inserted, 2);
  EXPECT_EQ(countDelayBuffersTo(anchor->findITerm("CK"), top_net_), 0);
  EXPECT_GE(countDelayBuffersTo(ha->findITerm("A"), top_net_), 2);
  EXPECT_EQ(countDelayBuffersTo(skewed->findITerm("CK"), s_net), 0);
}

TEST_F(LatencyBalancerMultiOutputTest, CaseAnalysisDisabledFirstOutputSkipped)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* co_net = makeNet("co_net", odb::dbSigType::CLOCK);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("CO")->connect(co_net);
  ha->findITerm("S")->connect(s_net);

  odb::dbInst* disabled = makeInst("DFF_X1", "disabled_ff", 60, 50);
  disabled->findITerm("CK")->connect(co_net);
  odb::dbInst* skewed = makeInst("DFF_X1", "skewed_ff", 60, 30);
  skewed->findITerm("CK")->connect(s_net);

  // With B tied to 0 by case analysis, CO is constant 0 and only S clocks.
  initSta(/*case_zero_en=*/true);
  ASSERT_TRUE(sta_->isConstant(db_network_->dbToSta(ha->findITerm("CO")),
                               sta_->cmdMode()));
  ASSERT_FALSE(sta_->isConstant(db_network_->dbToSta(ha->findITerm("S")),
                                sta_->cmdMode()));

  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(skewed, "useful_skew_target", 2.0 * buf_delay);

  const int inserted = runBalancer(/*useful_skew=*/true, {});
  EXPECT_GE(inserted, 2);
  EXPECT_EQ(countDelayBuffersTo(anchor->findITerm("CK"), top_net_), 0);
  EXPECT_GE(countDelayBuffersTo(ha->findITerm("A"), top_net_), 2);
  EXPECT_EQ(countDelayBuffersTo(disabled->findITerm("CK"), co_net), 0);
  EXPECT_EQ(countDelayBuffersTo(skewed->findITerm("CK"), s_net), 0);
}

TEST_F(LatencyBalancerMultiOutputTest, DisabledTimingArcFirstOutputSkipped)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* co_net = makeNet("co_net", odb::dbSigType::CLOCK);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("CO")->connect(co_net);
  ha->findITerm("S")->connect(s_net);

  odb::dbInst* disabled = makeInst("DFF_X1", "disabled_ff", 60, 50);
  disabled->findITerm("CK")->connect(co_net);
  odb::dbInst* skewed = makeInst("DFF_X1", "skewed_ff", 60, 30);
  skewed->findITerm("CK")->connect(s_net);

  initSta();
  sta::Instance* sta_ha = db_network_->dbToSta(ha);
  sta::LibertyCell* ha_cell = db_network_->libertyCell(sta_ha);
  sta_->disable(sta_ha,
                ha_cell->findLibertyPort("A"),
                ha_cell->findLibertyPort("CO"),
                sta_->cmdSdc());

  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(skewed, "useful_skew_target", 2.0 * buf_delay);

  const int inserted = runBalancer(/*useful_skew=*/true, {});
  EXPECT_GE(inserted, 2);
  EXPECT_EQ(countDelayBuffersTo(anchor->findITerm("CK"), top_net_), 0);
  EXPECT_GE(countDelayBuffersTo(ha->findITerm("A"), top_net_), 2);
  EXPECT_EQ(countDelayBuffersTo(disabled->findITerm("CK"), co_net), 0);
  EXPECT_EQ(countDelayBuffersTo(skewed->findITerm("CK"), s_net), 0);
}

TEST_F(LatencyBalancerMultiOutputTest, SiblingClockDisabledArcNotContaminated)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  odb::dbNet* clk2_in = makeInputPort("clk2", odb::dbSigType::CLOCK, 0, 20);
  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(clk2_in);
  odb::dbNet* co_net = makeNet("co_net", odb::dbSigType::CLOCK);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("CO")->connect(co_net);
  ha->findITerm("S")->connect(s_net);

  odb::dbInst* co_ff = makeInst("DFF_X1", "co_ff", 60, 50);
  co_ff->findITerm("CK")->connect(co_net);
  odb::dbInst* s_ff = makeInst("DFF_X1", "s_ff", 60, 30);
  s_ff->findITerm("CK")->connect(s_net);

  initSta();
  sta::PinSet clk2_pins(db_network_);
  clk2_pins.insert(db_network_->findPin("clk2"));
  const float period = sta_->units()->timeUnit()->userToSta(1.0);
  sta_->makeClock("clk2",
                  clk2_pins,
                  /*add_to_pins=*/false,
                  period,
                  {0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());
  sta::Instance* sta_ha = db_network_->dbToSta(ha);
  sta::LibertyCell* ha_cell = db_network_->libertyCell(sta_ha);
  sta_->disable(sta_ha,
                ha_cell->findLibertyPort("A"),
                ha_cell->findLibertyPort("CO"),
                sta_->cmdSdc());

  // CO is still clocked by clk2 via B, but A->CO is disabled, so clk's
  // balancing must ignore co_ff and hoist s_ff's delay onto ha/A.
  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(s_ff, "useful_skew_target", 2.0 * buf_delay);

  const int inserted = runBalancer(/*useful_skew=*/true, {});
  EXPECT_GE(inserted, 2);
  EXPECT_GE(countDelayBuffersTo(ha->findITerm("A"), top_net_), 2);
  EXPECT_EQ(countDelayBuffersTo(co_ff->findITerm("CK"), co_net), 0);
  EXPECT_EQ(countDelayBuffersTo(s_ff->findITerm("CK"), s_net), 0);
}

TEST_F(LatencyBalancerMultiOutputTest, NestedClockRootFirstOutputSkipped)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* co_net = makeNet("co_net", odb::dbSigType::CLOCK);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("CO")->connect(co_net);
  ha->findITerm("S")->connect(s_net);

  odb::dbInst* co_ff = makeInst("DFF_X1", "co_ff", 60, 50);
  co_ff->findITerm("CK")->connect(co_net);
  odb::dbInst* s_ff = makeInst("DFF_X1", "s_ff", 60, 30);
  s_ff->findITerm("CK")->connect(s_net);

  initSta();
  sta::PinSet co_pins(db_network_);
  co_pins.insert(db_network_->dbToSta(ha->findITerm("CO")));
  const float period = sta_->units()->timeUnit()->userToSta(1.0);
  sta_->makeClock("co_clk",
                  co_pins,
                  /*add_to_pins=*/false,
                  period,
                  {0.0f, period / 2.0f},
                  /*comment=*/"",
                  sta_->cmdMode());

  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(s_ff, "useful_skew_target", 2.0 * buf_delay);

  const int inserted = runBalancer(/*useful_skew=*/true, {});
  EXPECT_GE(inserted, 2);
  EXPECT_GE(countDelayBuffersTo(ha->findITerm("A"), top_net_), 2);
  EXPECT_EQ(countDelayBuffersTo(co_ff->findITerm("CK"), co_net), 0);
  EXPECT_EQ(countDelayBuffersTo(s_ff->findITerm("CK"), s_net), 0);
}

TEST_F(LatencyBalancerMultiOutputTest,
       FloatingFirstOutputWithDisabledSecondOutputSkipped)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  // CO is floating (1 connected output, 2 total outputs) and A->S is disabled.
  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("S")->connect(s_net);
  odb::dbInst* s_ff = makeInst("DFF_X1", "s_ff", 60, 40);
  s_ff->findITerm("CK")->connect(s_net);

  initSta();
  sta::Instance* sta_ha = db_network_->dbToSta(ha);
  sta::LibertyCell* ha_cell = db_network_->libertyCell(sta_ha);
  sta_->disable(sta_ha,
                ha_cell->findLibertyPort("A"),
                ha_cell->findLibertyPort("S"),
                sta_->cmdSdc());

  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(s_ff, "useful_skew_target", 2.0 * buf_delay);

  const int inserted = runBalancer(/*useful_skew=*/true, {});
  EXPECT_EQ(inserted, 0);
  EXPECT_EQ(countDelayBuffersTo(ha->findITerm("A"), top_net_), 0);
  EXPECT_EQ(countDelayBuffersTo(s_ff->findITerm("CK"), s_net), 0);
}

TEST_F(LatencyBalancerMultiOutputTest,
       BothActiveOutputsBalancedAndCommonDelayHoisted)
{
  odb::dbInst* anchor = makeInst("DFF_X1", "anchor_ff", 40, 60);
  anchor->findITerm("CK")->connect(top_net_);

  odb::dbInst* ha = makeInst("HA_X1", "ha", 40, 40);
  ha->findITerm("A")->connect(top_net_);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* co_net = makeNet("co_net", odb::dbSigType::CLOCK);
  odb::dbNet* s_net = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("CO")->connect(co_net);
  ha->findITerm("S")->connect(s_net);

  odb::dbInst* co_ff = makeInst("DFF_X1", "co_ff", 60, 50);
  co_ff->findITerm("CK")->connect(co_net);
  odb::dbInst* s_ff1 = makeInst("DFF_X1", "s_ff1", 60, 30);
  s_ff1->findITerm("CK")->connect(s_net);
  odb::dbInst* s_ff2 = makeInst("DFF_X1", "s_ff2", 60, 20);
  s_ff2->findITerm("CK")->connect(s_net);

  initSta();
  const double buf_delay = measureBufDelay();
  ASSERT_GT(buf_delay, 0.0);
  odb::dbDoubleProperty::create(co_ff, "useful_skew_target", 2.0 * buf_delay);
  odb::dbDoubleProperty::create(s_ff1, "useful_skew_target", 4.0 * buf_delay);
  odb::dbDoubleProperty::create(s_ff2, "useful_skew_target", 6.0 * buf_delay);

  runBalancer(/*useful_skew=*/true, {});
  EXPECT_EQ(countDelayBuffersTo(anchor->findITerm("CK"), top_net_), 0);
  EXPECT_GE(countDelayBuffersTo(ha->findITerm("A"), top_net_), 2);
  EXPECT_EQ(countDelayBuffersTo(co_ff->findITerm("CK"), co_net), 0);
  const int s1_bufs = countDelayBuffersTo(s_ff1->findITerm("CK"), s_net);
  const int s2_bufs = countDelayBuffersTo(s_ff2->findITerm("CK"), s_net);
  EXPECT_GE(s1_bufs, 2);
  EXPECT_GT(s2_bufs, s1_bufs);
}

TEST_F(LatencyBalancerMultiOutputTest, ComputeSinkArrivalTraversesSecondOutput)
{
  odb::dbInst* fast_buf = makeInst("CLKBUF_X3", "fast_buf", 40, 60);
  fast_buf->findITerm("A")->connect(top_net_);
  odb::dbNet* fast_net = makeNet("fast_net", odb::dbSigType::CLOCK);
  fast_buf->findITerm("Z")->connect(fast_net);
  odb::dbInst* fast_ff = makeInst("DFF_X1", "fast_ff", 60, 60);
  fast_ff->findITerm("CK")->connect(fast_net);

  odb::dbInst* slow_buf = makeInst("CLKBUF_X3", "slow_buf", 40, 40);
  slow_buf->findITerm("A")->connect(top_net_);
  odb::dbNet* slow_net = makeNet("slow_net", odb::dbSigType::CLOCK);
  slow_buf->findITerm("Z")->connect(slow_net);

  odb::dbInst* ha = makeInst("HA_X1", "ha", 50, 40);
  ha->findITerm("A")->connect(slow_net);
  ha->findITerm("B")->connect(en_net_);
  odb::dbNet* prev = makeNet("s_net", odb::dbSigType::CLOCK);
  ha->findITerm("S")->connect(prev);
  for (int i = 0; i < 4; ++i) {
    odb::dbInst* dly = makeInst(
        "CLKBUF_X1", ("dly_" + std::to_string(i)).c_str(), 60 + i * 5, 40);
    dly->findITerm("A")->connect(prev);
    prev = makeNet(("dly_net_" + std::to_string(i)).c_str(),
                   odb::dbSigType::CLOCK);
    dly->findITerm("Z")->connect(prev);
  }
  odb::dbInst* slow_ff = makeInst("DFF_X1", "slow_ff", 90, 40);
  slow_ff->findITerm("CK")->connect(prev);

  initSta();
  CtsOptions options(&logger_, &stt_);
  Clock fast_clk("clk", "clk", "clk", um(40), um(60));
  fast_clk.addSink("fast_ff", um(60), um(60), fast_ff->findITerm("CK"), 0.0f);
  HTreeBuilder fast_tree(&options, fast_clk, nullptr, &logger_, db_.get());
  fast_tree.setTopBufferName("fast_buf");
  fast_tree.setTopInputNet(clk_in_);

  Clock slow_clk("clk", "clk", "clk", um(40), um(40));
  slow_clk.addSink("ha", um(50), um(40), ha->findITerm("A"), 0.0f);
  HTreeBuilder slow_tree(&options, slow_clk, nullptr, &logger_, db_.get());
  slow_tree.setTopBufferName("slow_buf");
  slow_tree.setTopInputNet(clk_in_);

  const int inserted
      = runBalancer(/*useful_skew=*/false, {&fast_tree, &slow_tree});
  EXPECT_GT(inserted, 0);
  EXPECT_GT(countDelayBuffersTo(fast_buf->findITerm("A"), top_net_), 0);
  EXPECT_EQ(countDelayBuffersTo(slow_buf->findITerm("A"), top_net_), 0);
}

}  // namespace

}  // namespace cts
