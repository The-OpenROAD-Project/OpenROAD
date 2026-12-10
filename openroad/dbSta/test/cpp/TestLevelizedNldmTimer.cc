// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/LevelizedNldmTimer.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"
#include "tst/IntegratedFixture.h"

namespace sta {

namespace {

constexpr float kValidTimeThreshold = 1.0e20f;

class TestLevelizedNldmTimer : public tst::IntegratedFixture
{
 protected:
  TestLevelizedNldmTimer()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/dbSta/test/")
  {
  }

  // Append a multi-level combinational chain with repeated cells and a
  // non-unate XOR2 gate between q1 and r2/D so template deduplication,
  // multi-input reconvergence, and non-unate arcs are all tested.
  void appendMultiLevelChain()
  {
    odb::dbMaster* buf_m = db_->findMaster("BUF_X1");
    odb::dbMaster* inv_m = db_->findMaster("INV_X1");
    odb::dbMaster* nand_m = db_->findMaster("NAND2_X1");
    odb::dbMaster* xor_m = db_->findMaster("XOR2_X1");
    ASSERT_NE(buf_m, nullptr);
    ASSERT_NE(inv_m, nullptr);
    ASSERT_NE(nand_m, nullptr);
    ASSERT_NE(xor_m, nullptr);

    odb::dbNet* n_q1 = block_->findNet("q1");
    odb::dbNet* n_n2 = block_->findNet("n2");
    odb::dbInst* r2 = block_->findInst("r2");
    ASSERT_NE(n_q1, nullptr);
    ASSERT_NE(n_n2, nullptr);
    ASSERT_NE(r2, nullptr);

    // Detach r2/D from n2 and route through a 5-stage reconvergent cone.
    odb::dbITerm* r2_d = r2->findITerm("D");
    ASSERT_NE(r2_d, nullptr);
    r2_d->disconnect();

    odb::dbNet* prev_a = n_n2;
    odb::dbNet* prev_b = n_q1;
    for (int stage = 0; stage < 3; ++stage) {
      const std::string s = std::to_string(stage);
      odb::dbInst* b_inst
          = odb::dbInst::create(block_, buf_m, ("chain_buf_" + s).c_str());
      odb::dbInst* i_inst
          = odb::dbInst::create(block_, inv_m, ("chain_inv_" + s).c_str());
      odb::dbNet* nb = odb::dbNet::create(block_, ("chain_nb_" + s).c_str());
      odb::dbNet* ni = odb::dbNet::create(block_, ("chain_ni_" + s).c_str());
      b_inst->findITerm("A")->connect(prev_a);
      b_inst->findITerm("Z")->connect(nb);
      i_inst->findITerm("A")->connect(prev_b);
      i_inst->findITerm("ZN")->connect(ni);
      prev_a = nb;
      prev_b = ni;
    }

    odb::dbInst* nand_inst = odb::dbInst::create(block_, nand_m, "chain_nand");
    odb::dbNet* n_nand = odb::dbNet::create(block_, "chain_n_nand");
    nand_inst->findITerm("A1")->connect(prev_a);
    nand_inst->findITerm("A2")->connect(prev_b);
    nand_inst->findITerm("ZN")->connect(n_nand);

    odb::dbInst* xor_inst = odb::dbInst::create(block_, xor_m, "chain_xor");
    odb::dbNet* n_xor = odb::dbNet::create(block_, "chain_n_xor");
    xor_inst->findITerm("A")->connect(n_nand);
    xor_inst->findITerm("B")->connect(prev_a);
    xor_inst->findITerm("Z")->connect(n_xor);

    r2_d->connect(n_xor);
  }

  void setTightClockPeriod(const float period_sec)
  {
    Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
    ASSERT_NE(clk, nullptr);
    const FloatSeq waveform{0.0f, 0.5f * period_sec};
    const PinSet pins(clk->pins());
    sta_->makeClock(
        "clk", pins, false, period_sec, waveform, "", sta_->cmdMode());
    sta_->updateTiming(true);
  }

  void checkParityWithOpenSta(const LevelizedNldmTimer& timer,
                              const float abs_tol_sec,
                              const float rel_tol)
  {
    const Scene* scene = sta_->cmdScene();
    const MinMax* min_max = MinMax::max();
    const SceneSeq scenes = {const_cast<Scene*>(scene)};
    Graph* graph = sta_->graph();
    const Mode* mode = scene->mode();

    int checked_pins = 0;
    VertexIterator vit(graph);
    while (vit.hasNext()) {
      Vertex* v = vit.next();
      const Pin* pin = v->pin();
      if (pin == nullptr || sta_->isClock(pin, mode) || v->isRegClk()
          || sta_->isConstant(pin, mode)) {
        continue;
      }
      for (const RiseFall* rf : RiseFall::range()) {
        const RiseFallBoth* rfb = rf->asRiseFallBoth();
        const float sta_at
            = delayAsFloat(sta_->arrival(v, rfb, scenes, min_max));
        const float sta_sl = delayAsFloat(sta_->slew(v, rfb, scenes, min_max));
        const float sta_rat
            = delayAsFloat(sta_->required(v, rfb, scenes, min_max));

        if (std::abs(sta_at) < kValidTimeThreshold) {
          const float got_at = timer.arrival(pin, rf);
          const float tol = std::max(abs_tol_sec, rel_tol * std::abs(sta_at));
          EXPECT_NEAR(got_at, sta_at, tol)
              << "arrival mismatch at " << db_network_->pathName(pin)
              << " rf=" << rf->name();
          ++checked_pins;
        }
        if (std::abs(sta_sl) < kValidTimeThreshold) {
          const float got_sl = timer.slew(pin, rf);
          const float tol = std::max(abs_tol_sec, rel_tol * std::abs(sta_sl));
          EXPECT_NEAR(got_sl, sta_sl, tol)
              << "slew mismatch at " << db_network_->pathName(pin)
              << " rf=" << rf->name();
        }
        if (std::abs(sta_rat) < kValidTimeThreshold) {
          const float got_rat = timer.required(pin, rf);
          const float tol = std::max(abs_tol_sec, rel_tol * std::abs(sta_rat));
          EXPECT_NEAR(got_rat, sta_rat, tol)
              << "required mismatch at " << db_network_->pathName(pin)
              << " rf=" << rf->name();
        }
        if (std::abs(sta_at) < kValidTimeThreshold
            && std::abs(sta_rat) < kValidTimeThreshold) {
          const float got_slack = timer.slack(pin, rf);
          const float exp_slack = sta_rat - sta_at;
          const float tol
              = std::max(abs_tol_sec, rel_tol * std::abs(exp_slack));
          EXPECT_NEAR(got_slack, exp_slack, tol)
              << "slack mismatch at " << db_network_->pathName(pin)
              << " rf=" << rf->name();
        }
      }
    }
    EXPECT_GT(checked_pins, 0);

    Slack sta_wns = 0.0f;
    Vertex* worst_v = nullptr;
    sta_->worstSlack(scene, min_max, sta_wns, worst_v);
    const float sta_wns_f = delayAsFloat(sta_wns);
    const float sta_tns_f
        = delayAsFloat(sta_->totalNegativeSlack(scene, min_max));

    const LevelizedTimerSummary sum = timer.summary();
    EXPECT_GT(sum.endpoint_count, 0);
    EXPECT_NEAR(sum.wns,
                sta_wns_f,
                std::max(abs_tol_sec, rel_tol * std::abs(sta_wns_f)));
    EXPECT_NEAR(sum.tns,
                sta_tns_f,
                std::max(abs_tol_sec, rel_tol * std::abs(sta_tns_f)));
  }
};

TEST_F(TestLevelizedNldmTimer, TemplateDeduplicationAndLumpedCapOpenStaParity)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  appendMultiLevelChain();
  setTightClockPeriod(0.10e-9f);  // 100 ps -> forces negative WNS/TNS.

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(sta_->cmdScene(), MinMax::max());
  ASSERT_TRUE(timer.isBuilt());
  EXPECT_FALSE(timer.isGpuActive());
  // Compacted level count matches the exact number of populated OpenSTA levels
  // (removing OpenSTA's level_space_=10 empty gaps).
  std::unordered_set<int> distinct_sta_levels;
  int max_sta_level = 0;
  VertexIterator lvit(sta_->graph());
  while (lvit.hasNext()) {
    const int lvl = static_cast<int>(lvit.next()->level());
    distinct_sta_levels.insert(lvl);
    max_sta_level = std::max(max_sta_level, lvl);
  }
  EXPECT_EQ(timer.numLevels(), static_cast<int>(distinct_sta_levels.size()));
  EXPECT_LT(timer.numLevels(), max_sta_level);
  EXPECT_GT(timer.numTemplates(), 0);
  // Repeated BUF_X1 / INV_X1 instances share templates rather than duplicating
  // LUTs per cell arc.
  EXPECT_LT(timer.numTemplates(), timer.numCellArcs());

  const LevelizedTimerSummary sum = timer.updateTiming();
  EXPECT_LT(sum.wns, 0.0f);
  EXPECT_LT(sum.tns, 0.0f);
  EXPECT_GT(sum.violating_endpoints, 0);

  checkParityWithOpenSta(timer, /*abs_tol_sec=*/1.0e-12f, /*rel_tol=*/1.0e-4f);

  // Repeated updateTiming() and rebuild() must produce identical results.
  const LevelizedTimerSummary sum2 = timer.updateTiming();
  EXPECT_FLOAT_EQ(sum2.wns, sum.wns);
  EXPECT_FLOAT_EQ(sum2.tns, sum.tns);
  timer.build(sta_->cmdScene(), MinMax::max());
  const LevelizedTimerSummary sum3 = timer.updateTiming();
  EXPECT_FLOAT_EQ(sum3.wns, sum.wns);
  EXPECT_FLOAT_EQ(sum3.tns, sum.tns);
}

TEST_F(TestLevelizedNldmTimer, TemplateBilinearLookupMatchesGateTableModel)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  sta_->updateTiming(true);

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(sta_->cmdScene(), MinMax::max());
  ASSERT_GT(timer.numTemplates(), 0);

  // Verify packed template lookup matches OpenSTA GateTableModel across
  // interior, boundary, and extrapolated (slew, cap) points.
  const Pin* drvr_pin = db_network_->findPin("buf1/Z");
  ASSERT_NE(drvr_pin, nullptr);
  const Instance* inst = db_network_->instance(drvr_pin);
  const LibertyCell* cell = db_network_->libertyCell(inst);
  ASSERT_NE(cell, nullptr);
  const TimingArcSet* arc_set = cell->timingArcSets().front();
  ASSERT_NE(arc_set, nullptr);
  const TimingArc* arc = arc_set->arcs().front();
  ASSERT_NE(arc, nullptr);
  const GateTableModel* model
      = arc->gateTableModel(sta_->cmdScene(), MinMax::max());
  ASSERT_NE(model, nullptr);
  const Pvt* pvt = sta_->cmdScene()->sdc()->operatingConditions(MinMax::max());

  const float probe_s = 0.025e-9f;
  const float probe_c = 12.0e-15f;
  float ref_d = 0.0f;
  float ref_s = 0.0f;
  model->gateDelay(pvt, probe_s, probe_c, ref_d, ref_s);

  int matched_tpl = -1;
  for (int t = 0; t < timer.numTemplates(); ++t) {
    float got_d = 0.0f;
    float got_s = 0.0f;
    ASSERT_TRUE(timer.evaluateTemplate(t, probe_s, probe_c, got_d, got_s));
    if (std::abs(got_d - ref_d) < 1.0e-13f
        && std::abs(got_s - ref_s) < 1.0e-13f) {
      matched_tpl = t;
      break;
    }
  }
  ASSERT_GE(matched_tpl, 0) << "Expected BUF_X1 template in packed cache";

  const std::vector<float> test_slews
      = {0.001e-9f, 0.015e-9f, 0.055e-9f, 0.25e-9f, 1.0e-9f};
  const std::vector<float> test_caps
      = {0.1e-15f, 2.0e-15f, 15.0e-15f, 80.0e-15f, 400.0e-15f};
  for (const float s : test_slews) {
    for (const float c : test_caps) {
      float exp_d = 0.0f;
      float exp_s = 0.0f;
      model->gateDelay(pvt, s, c, exp_d, exp_s);
      float got_d = 0.0f;
      float got_s = 0.0f;
      ASSERT_TRUE(timer.evaluateTemplate(matched_tpl, s, c, got_d, got_s));
      EXPECT_NEAR(got_d, exp_d, std::max(1.0e-13f, 1.0e-5f * std::abs(exp_d)));
      EXPECT_NEAR(got_s, exp_s, std::max(1.0e-13f, 1.0e-5f * std::abs(exp_s)));
    }
  }
}

TEST_F(TestLevelizedNldmTimer, ConditionalTimingArcsAoi21Parity)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");

  // AOI21_X1 in Nangate45 has multiple conditional ("when") timing arc sets
  // for A -> ZN with distinct NLDM LUTs; keying templates by TimingArc* must
  // keep them distinct and match OpenSTA exactly.
  odb::dbMaster* aoi_m = db_->findMaster("AOI21_X1");
  ASSERT_NE(aoi_m, nullptr);
  odb::dbNet* n_q1 = block_->findNet("q1");
  odb::dbNet* n_n1 = block_->findNet("n1");
  odb::dbNet* n_n2 = block_->findNet("n2");
  odb::dbInst* r2 = block_->findInst("r2");
  ASSERT_NE(n_q1, nullptr);
  ASSERT_NE(n_n1, nullptr);
  ASSERT_NE(n_n2, nullptr);
  ASSERT_NE(r2, nullptr);

  odb::dbITerm* r2_d = r2->findITerm("D");
  ASSERT_NE(r2_d, nullptr);
  r2_d->disconnect();

  odb::dbInst* aoi_inst = odb::dbInst::create(block_, aoi_m, "u_aoi21");
  odb::dbNet* n_aoi = odb::dbNet::create(block_, "n_aoi21");
  aoi_inst->findITerm("A")->connect(n_n2);
  aoi_inst->findITerm("B1")->connect(n_q1);
  aoi_inst->findITerm("B2")->connect(n_n1);
  aoi_inst->findITerm("ZN")->connect(n_aoi);
  r2_d->connect(n_aoi);

  sta_->updateTiming(true);

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(sta_->cmdScene(), MinMax::max());
  timer.updateTiming();

  checkParityWithOpenSta(timer, /*abs_tol_sec=*/1.0e-12f, /*rel_tol=*/1.0e-4f);
}

TEST_F(TestLevelizedNldmTimer, DisableTimingCaseAnalysisAndAnnotatedDelayParity)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  appendMultiLevelChain();
  setTightClockPeriod(0.50e-9f);

  // 1) Annotate an explicit cell delay on chain_buf_0/A -> chain_buf_0/Z.
  Graph* graph = sta_->ensureGraph();
  const Pin* b0_a = db_network_->findPin("chain_buf_0/A");
  const Pin* b0_z = db_network_->findPin("chain_buf_0/Z");
  ASSERT_NE(b0_a, nullptr);
  ASSERT_NE(b0_z, nullptr);
  ASSERT_TRUE(sta_->setAnnotatedDelay(graph->pinLoadVertex(b0_a),
                                      graph->pinDrvrVertex(b0_z),
                                      RiseFallBoth::riseFall(),
                                      sta_->cmdMode(),
                                      MinMaxAll::all(),
                                      0.25e-9f));

  // 2) Disable the timing-critical arc into chain_xor (A -> Z) via
  // set_disable_timing so chain_xor/Z must take the shorter B -> Z path and
  // chain_nand/ZN becomes unconstrained (unset RAT).
  Instance* xor_inst = db_network_->findInstance("chain_xor");
  ASSERT_NE(xor_inst, nullptr);
  LibertyCell* xor_cell = db_network_->libertyCell(xor_inst);
  ASSERT_NE(xor_cell, nullptr);
  sta_->disable(xor_inst,
                xor_cell->findLibertyPort("A"),
                xor_cell->findLibertyPort("Z"),
                sta_->cmdSdc());

  // 3) Apply set_case_analysis on chain_nand/A2 (constant 1 cuts A2 -> ZN,
  // leaving chain_inv_2/ZN with unset RAT).
  Pin* nand_a2 = db_network_->findPin("chain_nand/A2");
  ASSERT_NE(nand_a2, nullptr);
  sta_->setCaseAnalysis(nand_a2, LogicValue::one, sta_->cmdMode());
  sta_->updateTiming(true);

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(sta_->cmdScene(), MinMax::max());
  timer.updateTiming();

  // Verify annotated delay is honored (chain_buf_0/Z arrival >= 0.25 ns).
  EXPECT_GT(timer.arrival(b0_z, RiseFall::rise()), 0.24e-9f);

  // Discriminate set_disable_timing on chain_xor A -> Z: chain_nand/ZN has
  // chain_xor/A as its sole fanout, so disabling A -> Z must leave its RAT
  // unset while chain_xor/Z still matches OpenSTA via B -> Z.
  const Pin* nand_zn = db_network_->findPin("chain_nand/ZN");
  ASSERT_NE(nand_zn, nullptr);
  EXPECT_GE(timer.required(nand_zn, RiseFall::rise()), kValidTimeThreshold);
  EXPECT_GE(timer.required(nand_zn, RiseFall::fall()), kValidTimeThreshold);

  // Discriminate set_case_analysis on chain_nand/A2: chain_inv_2/ZN must have
  // unset RAT because its sole fanout arc is blocked by the constant.
  const Pin* inv2_zn = db_network_->findPin("chain_inv_2/ZN");
  ASSERT_NE(inv2_zn, nullptr);
  EXPECT_GE(timer.required(inv2_zn, RiseFall::rise()), kValidTimeThreshold);
  EXPECT_GE(timer.required(inv2_zn, RiseFall::fall()), kValidTimeThreshold);

  checkParityWithOpenSta(timer, /*abs_tol_sec=*/1.0e-12f, /*rel_tol=*/1.0e-4f);
}

TEST_F(TestLevelizedNldmTimer, PropagatedClockParity)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  appendMultiLevelChain();
  Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->setPropagatedClock(clk, sta_->cmdMode());
  sta_->updateTiming(true);

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(sta_->cmdScene(), MinMax::max());
  timer.updateTiming();

  checkParityWithOpenSta(timer, /*abs_tol_sec=*/1.0e-12f, /*rel_tol=*/1.0e-4f);
}

TEST_F(TestLevelizedNldmTimer, MatchesOpenStaWithPiParasiticsCpu)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  appendMultiLevelChain();

  const Scene* scene = sta_->cmdScene();
  const MinMax* min_max = MinMax::max();
  Parasitics* parasitics = scene->parasitics(min_max);
  ASSERT_NE(parasitics, nullptr);

  const Pin* drvr_pin = db_network_->findPin("buf1/Z");
  const Pin* load_pin = db_network_->findPin("inv1/A");
  ASSERT_NE(drvr_pin, nullptr);
  ASSERT_NE(load_pin, nullptr);
  const Net* net = db_network_->net(drvr_pin);
  ASSERT_NE(net, nullptr);

  Parasitic* pnet = parasitics->makeParasiticNetwork(net, false);
  ParasiticNode* n_drv
      = parasitics->ensureParasiticNode(pnet, drvr_pin, db_network_);
  ParasiticNode* n_ld
      = parasitics->ensureParasiticNode(pnet, load_pin, db_network_);
  parasitics->incrCap(n_drv, 6.0e-15f);
  parasitics->incrCap(n_ld, 8.0e-15f);
  parasitics->makeResistor(pnet, 1, 120.0f, n_drv, n_ld);
  sta_->updateTiming(true);

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(scene, min_max);
  EXPECT_GT(timer.numWireArcs(), 0);
  timer.updateTiming();

  // With Pi-model RC parasitics, OpenSTA uses DMP effective capacitance while
  // the levelized NLDM timer uses total lumped cap + wire Elmore delay.
  checkParityWithOpenSta(timer, /*abs_tol_sec=*/5.0e-12f, /*rel_tol=*/5.0e-2f);
}

TEST_F(TestLevelizedNldmTimer, EdgeCasesAndErrorHandling)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  const Pin* buf1_z = db_network_->findPin("buf1/Z");
  ASSERT_NE(buf1_z, nullptr);

  // Unbuilt timer returns safe defaults/sentinels.
  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  EXPECT_FALSE(timer.isBuilt());
  EXPECT_EQ(timer.numVertices(), 0);
  EXPECT_LE(timer.arrival(buf1_z, RiseFall::rise()), -kValidTimeThreshold);
  EXPECT_FLOAT_EQ(timer.slew(buf1_z, RiseFall::rise()), 0.0f);
  EXPECT_GE(timer.required(buf1_z, RiseFall::rise()), kValidTimeThreshold);
  EXPECT_GE(timer.slack(buf1_z, RiseFall::rise()), kValidTimeThreshold);
  float d = 0.0f;
  float s = 0.0f;
  EXPECT_FALSE(timer.evaluateTemplate(0, 0.01e-9f, 5.0e-15f, d, s));

  // MinMax::min() is explicitly rejected rather than silently running max.
  EXPECT_THROW(timer.build(sta_->cmdScene(), MinMax::min()),
               std::invalid_argument);

  // After build() but before updateTiming(), queries still return sentinels.
  timer.build(sta_->cmdScene(), MinMax::max());
  ASSERT_TRUE(timer.isBuilt());
  EXPECT_LE(timer.arrival(buf1_z, RiseFall::rise()), -kValidTimeThreshold);
  EXPECT_FLOAT_EQ(timer.slew(buf1_z, RiseFall::rise()), 0.0f);
  EXPECT_GE(timer.required(buf1_z, RiseFall::rise()), kValidTimeThreshold);
  EXPECT_GE(timer.slack(buf1_z, RiseFall::rise()), kValidTimeThreshold);

  // Out-of-range template id returns false cleanly.
  EXPECT_FALSE(timer.evaluateTemplate(-1, 0.01e-9f, 5.0e-15f, d, s));
  EXPECT_FALSE(
      timer.evaluateTemplate(timer.numTemplates(), 0.01e-9f, 5.0e-15f, d, s));

  // Moved-from timer handles queries without dereferencing null Impl.
  LevelizedNldmTimer moved = std::move(timer);
  EXPECT_FALSE(timer.isBuilt());
  EXPECT_EQ(timer.numVertices(), 0);
  EXPECT_LE(timer.arrival(buf1_z, RiseFall::rise()), -kValidTimeThreshold);
  EXPECT_TRUE(moved.isBuilt());

  // Zero-endpoint netlist completes updateTiming() cleanly.
  Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->removeClock(clk, sta_->cmdSdc());
  sta_->updateTiming(true);
  moved.build(sta_->cmdScene(), MinMax::max());
  EXPECT_EQ(moved.numEndpoints(), 0);
  const LevelizedTimerSummary zero_sum = moved.updateTiming();
  EXPECT_EQ(zero_sum.endpoint_count, 0);
  EXPECT_FLOAT_EQ(zero_sum.wns, 0.0f);
  EXPECT_FLOAT_EQ(zero_sum.tns, 0.0f);
}

TEST_F(TestLevelizedNldmTimer, ConcurrentConstQueriesThreadSafety)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  appendMultiLevelChain();
  setTightClockPeriod(0.10e-9f);

  LevelizedNldmTimer timer(sta_.get(), TimerBackend::kCpu);
  timer.build(sta_->cmdScene(), MinMax::max());
  timer.updateTiming();

  std::vector<const Pin*> pins;
  Graph* graph = sta_->graph();
  VertexIterator vit(graph);
  while (vit.hasNext()) {
    const Pin* pin = vit.next()->pin();
    if (pin != nullptr) {
      pins.push_back(pin);
    }
  }
  ASSERT_FALSE(pins.empty());

  // Launch multiple reader threads before any host query has populated the
  // lazy host cache to exercise cache_mutex synchronization directly.
  constexpr int kNumThreads = 8;
  std::vector<std::vector<float>> results(kNumThreads);
  std::atomic<int> ready{0};
  std::atomic<bool> start{false};
  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&, t] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      auto& out = results[t];
      out.reserve(pins.size() * 8);
      for (const Pin* pin : pins) {
        for (const RiseFall* rf : RiseFall::range()) {
          out.push_back(timer.arrival(pin, rf));
          out.push_back(timer.slew(pin, rf));
          out.push_back(timer.required(pin, rf));
          out.push_back(timer.slack(pin, rf));
        }
      }
    });
  }
  while (ready.load(std::memory_order_acquire) < kNumThreads) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  for (std::thread& th : threads) {
    th.join();
  }
  bool has_finite_timing = false;
  for (const float val : results[0]) {
    if (std::abs(val) < kValidTimeThreshold && val != 0.0f) {
      has_finite_timing = true;
      break;
    }
  }
  EXPECT_TRUE(has_finite_timing);
  for (int t = 1; t < kNumThreads; ++t) {
    EXPECT_EQ(results[t], results[0]);
  }
}

TEST_F(TestLevelizedNldmTimer, CpuGpuParity)
{
  const char* require_gpu_env = std::getenv("LEVELIZED_TIMER_REQUIRE_GPU");
  const bool require_gpu
      = (require_gpu_env != nullptr && std::string(require_gpu_env) == "1");
  if (!LevelizedNldmTimer::gpuCompiledIn()) {
    if (require_gpu) {
      FAIL() << "LEVELIZED_TIMER_REQUIRE_GPU=1 but built without --config=gpu";
    }
    GTEST_SKIP() << "Built without --config=gpu; skipping CUDA parity check.";
  }
  if (!require_gpu && !LevelizedNldmTimer::gpuRuntimeEnabled()) {
    GTEST_SKIP() << "ENABLE_GPU disabled in CPU test target; run "
                    "levelized_nldm_timer_gpu_test for CUDA parity.";
  }

  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");
  appendMultiLevelChain();
  setTightClockPeriod(0.10e-9f);

  LevelizedNldmTimer cpu_timer(sta_.get(), TimerBackend::kCpu);
  LevelizedNldmTimer gpu_timer(sta_.get(), TimerBackend::kGpu);
  cpu_timer.build(sta_->cmdScene(), MinMax::max());
  gpu_timer.build(sta_->cmdScene(), MinMax::max());

  ASSERT_FALSE(cpu_timer.isGpuActive());
  ASSERT_TRUE(gpu_timer.isGpuActive());
  EXPECT_EQ(cpu_timer.numVertices(), gpu_timer.numVertices());
  EXPECT_EQ(cpu_timer.numTemplates(), gpu_timer.numTemplates());
  EXPECT_EQ(cpu_timer.numLevels(), gpu_timer.numLevels());
  EXPECT_EQ(cpu_timer.numCellArcs(), gpu_timer.numCellArcs());

  const LevelizedTimerSummary cpu_sum = cpu_timer.updateTiming();
  const LevelizedTimerSummary gpu_sum = gpu_timer.updateTiming();

  EXPECT_EQ(cpu_sum.endpoint_count, gpu_sum.endpoint_count);
  EXPECT_EQ(cpu_sum.violating_endpoints, gpu_sum.violating_endpoints);
  EXPECT_NEAR(gpu_sum.wns,
              cpu_sum.wns,
              std::max(1.0e-13f, 1.0e-6f * std::abs(cpu_sum.wns)));
  EXPECT_NEAR(gpu_sum.tns,
              cpu_sum.tns,
              std::max(1.0e-13f, 1.0e-6f * std::abs(cpu_sum.tns)));

  Graph* graph = sta_->graph();
  VertexIterator vit(graph);
  int compared = 0;
  while (vit.hasNext()) {
    Vertex* v = vit.next();
    const Pin* pin = v->pin();
    if (pin == nullptr) {
      continue;
    }
    for (const RiseFall* rf : RiseFall::range()) {
      const float c_at = cpu_timer.arrival(pin, rf);
      const float g_at = gpu_timer.arrival(pin, rf);
      if (c_at > -kValidTimeThreshold) {
        EXPECT_NEAR(g_at, c_at, std::max(1.0e-13f, 1.0e-6f * std::abs(c_at)));
        ++compared;
      }
      const float c_sl = cpu_timer.slew(pin, rf);
      const float g_sl = gpu_timer.slew(pin, rf);
      EXPECT_NEAR(g_sl, c_sl, std::max(1.0e-13f, 1.0e-6f * std::abs(c_sl)));

      const float c_rat = cpu_timer.required(pin, rf);
      const float g_rat = gpu_timer.required(pin, rf);
      if (c_rat < kValidTimeThreshold) {
        EXPECT_NEAR(
            g_rat, c_rat, std::max(1.0e-13f, 1.0e-6f * std::abs(c_rat)));
      }
    }
  }
  EXPECT_GT(compared, 0);

  // Also verify GPU directly matches OpenSTA.
  checkParityWithOpenSta(
      gpu_timer, /*abs_tol_sec=*/1.0e-12f, /*rel_tol=*/1.0e-4f);
}

}  // namespace
}  // namespace sta
