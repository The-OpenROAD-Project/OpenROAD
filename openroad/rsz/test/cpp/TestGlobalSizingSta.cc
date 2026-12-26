// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "gtest/gtest.h"
#include "lr/DualMultipliers.hh"
#include "lr/LrState.hh"
#include "lr/LrSubproblem.hh"
#include "lr/ObjectivePower.hh"
#include "lr/SweepEngine.hh"
#include "lr/Termination.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/FuncExpr.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/PowerClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "tst/IntegratedFixture.h"
#include "tst/fixture.h"
#include "utl/ThreadPool.h"

namespace rsz {
namespace {

constexpr float kRelTol = 1e-5f;
constexpr float kVdd = 1.10f;
constexpr float kGridSlew = 0.0171859e-9f;
constexpr float kGridLoad = 3.709790e-15f;

PowerPin inputPin(const sta::LibertyCell* cell,
                  const char* name,
                  const float density,
                  const float duty,
                  const float fanin_density = 0.0f)
{
  return {
      .port = cell->findLibertyPort(name),
      .activity = {.density = density, .duty = duty},
      .slew = {kGridSlew, kGridSlew},
      .fanin_density = fanin_density,
      .fanin_voltage = kVdd,
  };
}

PowerPin outputPin(const sta::LibertyCell* cell,
                   const char* name,
                   const float density,
                   const float duty)
{
  return {
      .port = cell->findLibertyPort(name),
      .activity = {.density = density, .duty = duty},
      .load_cap = kGridLoad,
  };
}

class GlobalSizingStaTest : public tst::IntegratedFixture
{
 protected:
  GlobalSizingStaTest()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  void SetUp() override { readVerilogAndSetup("TestObjectivePower.v"); }

  sta::Instance* inst(const char* name)
  {
    return db_network_->dbToSta(block_->findInst(name));
  }

  void setActualSlewsAndLoads(const sta::Instance* instance,
                              const sta::Scene* scene,
                              GatePowerInputs& gate)
  {
    sta::Graph* graph = sta_->graph();
    const sta::ClkNetwork* clk_network = scene->mode()->clkNetwork();
    const sta::DcalcAPIndex ap
        = scene->dcalcAnalysisPtIndex(sta::MinMax::max());
    for (PowerPin& pin : gate.pins) {
      const sta::Pin* sta_pin
          = db_network_->findPin(instance, pin.port->name());
      if (pin.port->direction()->isAnyInput()) {
        const sta::Vertex* vertex = graph->pinLoadVertex(sta_pin);
        for (const sta::RiseFall* rf : sta::RiseFall::range()) {
          pin.slew[rf->index()]
              = clk_network->isIdealClock(sta_pin)
                    ? clk_network->idealClkSlew(sta_pin, rf, sta::MinMax::max())
                    : sta::delayAsFloat(graph->slew(vertex, rf, ap));
        }
      } else {
        pin.load_cap = sta_->graphDelayCalc()->loadCap(
            sta_pin, scene, sta::MinMax::max());
      }
    }
  }
};

TEST_F(GlobalSizingStaTest, Nand2PowerMatchesHandWorkedValues)
{
  sta::LibertyCell* nand2 = db_network_->findLibertyCell("NAND2_X1");
  const GatePowerInputs gate{
      .pins = {
          inputPin(nand2, "A1", 2e8f, 0.4f, 2e8f),
          inputPin(nand2, "A2", 1e8f, 0.7f, 1e8f),
          outputPin(nand2, "ZN", 1.5e8f, 0.5f),
      },
  };
  const double internal
      = 1.5e8 * (7.0 / 9.0 * 1.178736e-15 + 2.0 / 9.0 * 1.5048435e-15);
  const double switching
      = 0.5 * 1.10 * 1.10 * (1.599032e-15 * 2e8 + 1.664199e-15 * 1e8);
  const double leakage = 17.393360e-9;

  ObjectivePower model;
  model.setTotalPower(true);
  EXPECT_NEAR(model.internalPower(nand2, gate), internal, internal * kRelTol);
  EXPECT_NEAR(
      model.inputSwitchingPower(nand2, gate), switching, switching * kRelTol);
  const double total = leakage + internal + switching;
  EXPECT_NEAR(model.power(nand2, leakage, gate), total, total * kRelTol);
}

TEST_F(GlobalSizingStaTest, ExprDutiesAndRegisterState)
{
  sta::LibertyCell* aoi = db_network_->findLibertyCell("AOI21_X1");
  const GatePowerInputs aoi_gate{
      .pins = {
          inputPin(aoi, "A", 1e8f, 0.2f),
          inputPin(aoi, "B1", 1e8f, 0.3f),
          inputPin(aoi, "B2", 1e8f, 0.6f),
          outputPin(aoi, "ZN", 1e8f, 0.5f),
      },
  };
  const sta::FuncExpr* zn = aoi->findLibertyPort("ZN")->function();
  EXPECT_NEAR(exprDuty(zn, aoi_gate), 0.656f, 1e-6f);
  EXPECT_NEAR(
      exprDiffDuty(zn, aoi->findLibertyPort("A"), aoi_gate), 0.82f, 1e-6f);
  EXPECT_NEAR(
      exprDiffDuty(zn, aoi->findLibertyPort("B1"), aoi_gate), 0.48f, 1e-6f);

  sta::LibertyCell* dff = db_network_->findLibertyCell("DFF_X1");
  const sta::FuncExpr* iq = dff->findLibertyPort("Q")->function();
  const sta::FuncExpr* iqn = dff->findLibertyPort("QN")->function();
  GatePowerInputs dff_gate{
      .pins = {
          inputPin(dff, "D", 1e8f, 0.5f),
          inputPin(dff, "CK", 4e9f, 0.5f),
          outputPin(dff, "Q", 5e7f, 0.35f),
          outputPin(dff, "QN", 5e7f, 0.65f),
      },
  };
  EXPECT_FLOAT_EQ(exprDuty(iq, dff_gate), 0.35f);
  EXPECT_FLOAT_EQ(exprDuty(iqn, dff_gate), 0.65f);
  dff_gate.pins.resize(2);
  EXPECT_FLOAT_EQ(exprDuty(iq, dff_gate), 0.5f);
}

TEST_F(GlobalSizingStaTest, InternalPowerFaninAndCacheMatchOpenSta)
{
  const sta::Scene* scene = sta_->cmdScene();
  ObjectivePower model;
  model.cacheActivities(sta_.get(), scene);

  // Per-instance internal power parity with OpenSTA.
  for (odb::dbInst* db_inst : block_->getInsts()) {
    sta::Instance* i = db_network_->dbToSta(db_inst);
    const float expected = sta_->power(i, scene).internal();
    GatePowerInputs gate = model.gateInputs(i);
    setActualSlewsAndLoads(i, scene, gate);
    EXPECT_GT(expected, 0.0f);
    EXPECT_NEAR(model.internalPower(db_network_->libertyCell(i), gate),
                expected,
                expected * kRelTol)
        << db_inst->getName();
  }

  // Fanin activity/voltage: u_aoi/A driven by u_nand/ZN, B1/B2 by top ports.
  const float driver_density
      = sta_->activity(db_network_->findPin(inst("u_nand"), "ZN"), scene)
            .density();
  for (const PowerPin& pin : model.gateInputs(inst("u_aoi")).pins) {
    if (!pin.port->direction()->isInput()) {
      continue;
    }
    EXPECT_EQ(pin.fanin_density,
              pin.port->name() == "A" ? driver_density : 0.0f);
    EXPECT_FLOAT_EQ(pin.fanin_voltage, pin.port->name() == "A" ? kVdd : 0.0f);
  }

  // Activity cache persists across a cell swap and still matches fresh OpenSTA.
  sta::Instance* nand = inst("u_nand");
  resizer_.replaceCell(nand, db_network_->findLibertyCell("NAND2_X2"));
  for (const char* port : {"A1", "A2", "ZN"}) {
    const sta::Pin* pin = db_network_->findPin(nand, port);
    const PinActivity* cached = model.activity(pin);
    const sta::PwrActivity fresh = sta_->activity(pin, scene);
    EXPECT_FLOAT_EQ(cached->density, fresh.density());
    EXPECT_FLOAT_EQ(cached->duty, fresh.duty());
  }
}

TEST_F(GlobalSizingStaTest, PowerPhaseFilterSkipsHigherPowerCandidates)
{
  resizer_.resizePreamble();
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();
  std::vector<float> lambda(1024, 1.0f);
  std::vector<float> vertex_slack(sta_->graph()->vertexCount() + 1, 1.0f);
  LrSubproblem::SnapshotInputs in{
      .lambda = lambda.data(),
      .lambda_size = static_cast<int>(lambda.size()),
      .gamma = 1.0f,
      .vertex_slack = vertex_slack.data(),
      .vertex_slack_size = static_cast<int>(vertex_slack.size()),
  };

  LrSubproblem subproblem(&resizer_);
  sta::Instance* nand = inst("u_nand");
  sta::LibertyCell* nand2_x1 = db_network_->findLibertyCell("NAND2_X1");
  const auto eval_nand = [&](bool filter, float tw) {
    in.power_phase_filter = filter;
    LrSubproblem::GateSnapshot snap;
    subproblem.snapshot(nand, in, snap);
    return subproblem.evaluateSnapshot(snap, tw, sta_->arcDelayCalc())
        .best_cell;
  };
  EXPECT_GT(resizer_.cellLeakage(eval_nand(false, 1e6f)),
            resizer_.cellLeakage(nand2_x1));
  EXPECT_EQ(eval_nand(true, 1e6f), nullptr);

  resizer_.replaceCell(nand, db_network_->findLibertyCell("NAND2_X2"));
  EXPECT_EQ(eval_nand(false, 0.0f), nand2_x1);
  EXPECT_EQ(eval_nand(true, 0.0f), nand2_x1);

  // Under total power, CLKBUF_X3 has lower leakage than BUF_X2 but higher total
  // power, so the power-phase filter must reject it.
  ObjectivePower model;
  model.setTotalPower(true);
  model.cacheActivities(sta_.get(), sta_->cmdScene());
  in.objective_power = &model;

  sta::Instance* buf = inst("u_buf");
  sta::LibertyCell* clkbuf_x3 = db_network_->findLibertyCell("CLKBUF_X3");
  const std::vector<LrSubproblem::Candidate> clkbuf_cands
      = {{.cell = clkbuf_x3, .leakage = subproblem.leakageOrArea(clkbuf_x3)}};
  const auto eval_clkbuf = [&](bool filter) {
    in.power_phase_filter = filter;
    LrSubproblem::GateSnapshot snap;
    subproblem.snapshot(buf, in, snap);
    snap.upstream.clear();
    snap.outputs[0].load_cap = 30e-15f;
    snap.outputs[0].slew_factor = 0.0f;
    snap.candidates = &clkbuf_cands;
    return subproblem.evaluateSnapshot(snap, 1e6f, sta_->arcDelayCalc())
        .best_cell;
  };
  EXPECT_EQ(eval_clkbuf(false), clkbuf_x3);
  EXPECT_EQ(eval_clkbuf(true), nullptr);
}

TEST_F(GlobalSizingStaTest, ConsistentArcReadAndArcSlackMatchOpenSta)
{
  sta_->updateTiming(false);
  const sta::MinMax* max = sta::MinMax::max();
  LrState state;
  state.sta = sta_.get();
  state.graph = sta_->graph();
  constexpr float kTol = 1e-15f;

  for (const auto& [name, expected_edges] :
       {std::pair{"u_nand", 2}, std::pair{"u_inv", 1}}) {
    sta::Vertex* to_v
        = state.graph->pinDrvrVertex(db_network_->findPin(inst(name), "ZN"));
    const float a_to = sta::delayAsFloat(sta_->arrival(
        to_v, sta::RiseFallBoth::riseFall(), sta_->scenes(), max));
    float worst = -sta::INF;
    int edges = 0;
    sta::VertexInEdgeIterator it(to_v, state.graph);
    while (it.hasNext()) {
      sta::Edge* edge = it.next();
      sta::Vertex* from_v = edge->from(state.graph);
      const LrState::ConsistentArcRead r
          = state.consistentArcRead(edge, from_v, to_v);
      const float rise = sta::delayAsFloat(sta_->arrival(
          from_v, sta::RiseFallBoth::rise(), sta_->scenes(), max));
      const float fall = sta::delayAsFloat(sta_->arrival(
          from_v, sta::RiseFallBoth::fall(), sta_->scenes(), max));
      EXPECT_TRUE(r.a_from == rise || r.a_from == fall);
      EXPECT_FLOAT_EQ(r.a_to, a_to);
      EXPECT_LE(r.a_from + r.d, r.a_to + kTol);
      worst = std::max(worst, r.a_from + r.d);
      ++edges;
    }
    EXPECT_EQ(edges, expected_edges);
    EXPECT_NEAR(worst, a_to, kTol);
  }

  int pins = 0;
  sta::VertexIterator vit(state.graph);
  while (vit.hasNext()) {
    sta::Vertex* to_v = vit.next();
    const float slack_to = sta::delayAsFloat(sta_->slack(to_v, max));
    if (sta::fuzzyInf(slack_to)) {
      continue;
    }
    float least = sta::INF;
    sta::VertexInEdgeIterator eit(to_v, state.graph);
    while (eit.hasNext()) {
      sta::Edge* edge = eit.next();
      if (!LrState::isDataArc(edge)) {
        continue;
      }
      sta::Vertex* from_v = edge->from(state.graph);
      const float arc_slack = state.arcSlack(edge, from_v, to_v);
      EXPECT_GE(arc_slack, slack_to - kTol);
      const float slack_from = sta::delayAsFloat(sta_->slack(from_v, max));
      if (!sta::fuzzyInf(slack_from)) {
        EXPECT_GE(arc_slack, slack_from - kTol);
      }
      least = std::min(least, arc_slack);
    }
    if (!sta::fuzzyInf(least)) {
      EXPECT_NEAR(least, slack_to, kTol);
      ++pins;
    }
  }
  EXPECT_GT(pins, 20);

  // Unconstrained cell (no timing path reaching it) must yield INF, not 0.
  odb::dbMaster* inv_master = db_->findMaster("INV_X1");
  ASSERT_NE(inv_master, nullptr);
  odb::dbInst* free_db = odb::dbInst::create(block_, inv_master, "u_free");
  sta_->updateTiming(false);
  sta::Instance* free_inst = db_network_->dbToSta(free_db);
  sta::Vertex* free_out
      = state.graph->pinDrvrVertex(db_network_->findPin(free_inst, "ZN"));
  sta::VertexInEdgeIterator free_it(free_out, state.graph);
  ASSERT_TRUE(free_it.hasNext());
  sta::Edge* free_edge = free_it.next();
  const LrState::ConsistentArcRead free_r = state.consistentArcRead(
      free_edge, free_edge->from(state.graph), free_out);
  EXPECT_TRUE(sta::fuzzyInf(free_r.a_from));
  EXPECT_TRUE(sta::fuzzyInf(free_r.a_to));
}

class CarryAcrossSwapOnSta : public tst::Fixture
{
 protected:
  CarryAcrossSwapOnSta()
  {
    const std::string asap7 = "_main/openroad/rsz/test/asap7/";
    readLiberty(asap7 + "asap7sc7p5t_AO_RVT_FF_nldm_211120.lib.gz");
    odb::dbTech* tech
        = loadTechLef("asap7", asap7 + "asap7_tech_1x_201209.lef");
    loadLibaryLef(tech, "asap7sc", asap7 + "asap7sc7p5t_28_R_1x_220121a.lef");
    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "top");
    block_->setDieArea(odb::Rect(0, 0, 1000, 1000));
    db_network_ = sta_->getDbNetwork();
    sta_->postReadDef(block_);

    for (const char* in : {"A1", "A2", "B1", "B2", "C"}) {
      makeBTerm(block_, in);
    }
    makeBTerm(block_, "Y", {.io_type = odb::dbIoType::OUTPUT});
    makeInst(block_,
             db_->findMaster(kSmall),
             "u",
             {
                 .iterms = {
                     {.net_name = "A1", .term_name = "A1"},
                     {.net_name = "A2", .term_name = "A2"},
                     {.net_name = "B1", .term_name = "B1"},
                     {.net_name = "B2", .term_name = "B2"},
                     {.net_name = "C", .term_name = "C"},
                     {.net_name = "Y", .term_name = "Y"},
                 },
             });
  }

  std::vector<sta::Edge*> instanceEdges(const LrState& state) const
  {
    sta::Instance* u = db_network_->dbToSta(block_->findInst("u"));
    sta::Vertex* y = state.graph->pinDrvrVertex(db_network_->findPin(u, "Y"));
    std::vector<sta::Edge*> edges;
    sta::VertexInEdgeIterator it(y, state.graph);
    while (it.hasNext()) {
      edges.push_back(it.next());
    }
    return edges;
  }

  static constexpr const char* kSmall = "AOI221xp5_ASAP7_75t_R";
  static constexpr const char* kLarge = "AOI221x1_ASAP7_75t_R";
  odb::dbBlock* block_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
};

TEST_F(CarryAcrossSwapOnSta, NewEdgesShareTheirPinPairMultipliers)
{
  LrState state;
  state.sta = sta_.get();
  state.graph = sta_->ensureGraph();
  state.allocate();

  std::map<std::string, float> pin_sum;
  float value = 0.0f;
  for (sta::Edge* edge : instanceEdges(state)) {
    value += 1.0f;
    state.lambda[state.graph->id(edge)] = value;
    pin_sum[edge->from(state.graph)->name(db_network_)] += value;
  }

  sta::Vertex* port_c = state.graph->pinDrvrVertex(
      db_network_->dbToSta(block_->findBTerm("C")));
  sta::Edge* wire = sta::VertexOutEdgeIterator(port_c, state.graph).next();
  state.lambda[state.graph->id(wire)] = 0.125f;

  // AOI221xp5 <-> AOI221x1 changes C->Y from 10 to 9 arcs and back.
  for (const auto& [master, c_edges] :
       {std::pair{kLarge, 9}, std::pair{kSmall, 10}}) {
    block_->findInst("u")->swapMaster(db_->findMaster(master));
    state.edge_carry = {};
    state.refreshLiveEdges();
    EXPECT_GE(state.edge_carry.carried, c_edges);
    EXPECT_EQ(state.edge_carry.started_at_zero, 0);

    std::map<std::string, int> pin_edges;
    std::map<std::string, float> new_sum;
    for (sta::Edge* edge : instanceEdges(state)) {
      const std::string pin = edge->from(state.graph)->name(db_network_);
      const float lam = state.lambda[state.graph->id(edge)];
      ++pin_edges[pin];
      new_sum[pin] += lam;
      if (pin == "u/C") {
        const float share = pin_sum[pin] / c_edges;
        EXPECT_NEAR(lam, share, 1e-5f * share);
      }
    }
    EXPECT_EQ(pin_edges,
              (std::map<std::string, int>{{"u/A1", 4},
                                          {"u/A2", 4},
                                          {"u/B1", 4},
                                          {"u/B2", 4},
                                          {"u/C", c_edges}}));
    for (const auto& [pin, sum] : pin_sum) {
      EXPECT_NEAR(new_sum[pin], sum, 1e-5f * sum);
    }
    EXPECT_EQ(state.lambda[state.graph->id(wire)], 0.125f);
  }
}

TEST_F(GlobalSizingStaTest, BestTrackerRestoresUnclosableFallback)
{
  resizer_.initBlock();
  LrState state;
  state.resizer = &resizer_;
  state.network = db_network_;
  state.logger = &logger_;
  state.T = 1.0f;

  sta::Instance* u = inst("u_nand");
  sta::LibertyCell* x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* x2 = db_network_->findLibertyCell("NAND2_X2");
  sta::LibertyCell* x4 = db_network_->findLibertyCell("NAND2_X4");

  BestTracker tracker;
  // Unclosable iterates (|tns| >= 0.1 * T): tracker keeps the best-TNS state.
  ASSERT_TRUE(resizer_.replaceCell(u, x2));
  tracker.consider(state, 0, {.tns = -0.50f, .power = 2.0f});
  ASSERT_TRUE(resizer_.replaceCell(u, x4));
  tracker.consider(state, 1, {.tns = -0.30f, .power = 3.0f});
  // Degraded TNS with lower power must not overwrite the best-TNS fallback.
  ASSERT_TRUE(resizer_.replaceCell(u, x1));
  tracker.consider(state, 2, {.tns = -0.45f, .power = 1.0f});

  EXPECT_TRUE(tracker.restore(state));
  EXPECT_EQ(db_network_->libertyCell(u), x4);

  // Any timing-closed iterate (|tns| < 0.1 * T) beats the unclosable fallback,
  // and a subsequent unclosed iterate cannot overwrite it.
  ASSERT_TRUE(resizer_.replaceCell(u, x2));
  tracker.consider(state, 3, {.tns = 0.0f, .power = 2.5f});
  ASSERT_TRUE(resizer_.replaceCell(u, x1));
  tracker.consider(state, 4, {.tns = -0.20f, .power = 1.0f});

  EXPECT_TRUE(tracker.restore(state));
  EXPECT_EQ(db_network_->libertyCell(u), x2);
}

TEST_F(GlobalSizingStaTest, SweepRespectsMaxUtilization)
{
  // Give the verilog-only block a finite core area so setMaxUtilization sets a
  // max_area_ tight enough that any area-increasing upsize would exceed it.
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
  resizer_.initBlock();
  // Downsize BUF_X2 first so no downsize frees area during the sweep.
  ASSERT_TRUE(resizer_.replaceCell(inst("u_buf"),
                                   db_network_->findLibertyCell("BUF_X1")));
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();

  const double area_before = resizer_.designArea();
  resizer_.setMaxUtilization((area_before / resizer_.coreArea()) * 1.0001);
  ASSERT_FALSE(resizer_.overMaxArea());

  GlobalSizingConfig cfg;
  LrState state;
  state.resizer = &resizer_;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.logger = &logger_;
  state.config = &cfg;
  state.max = sta::MinMax::max();
  state.T = 1e-9f;
  state.allocate();
  std::ranges::fill(state.lambda, 1e3f);
  state.objective_power.cacheActivities(sta_.get(), sta_->cmdScene());

  utl::ThreadPool pool(1);
  SweepEngine engine(&resizer_, &pool);
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    engine.sweep(state, /*timing_weight=*/1e6f, /*power_phase=*/false);
    EXPECT_FALSE(resizer_.overMaxArea());
    EXPECT_DOUBLE_EQ(resizer_.designArea(), area_before);

    // Without the utilization cap, the same sweep grows cell area.
    resizer_.setMaxUtilization(0.0);
    engine.sweep(state, /*timing_weight=*/1e6f, /*power_phase=*/false);
    EXPECT_GT(resizer_.designArea(), area_before);
  }
}

TEST_F(GlobalSizingStaTest, RegisterSnapshotSkipsIdealClockMaxCapBudget)
{
  resizer_.initBlock();
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();

  LrState state;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.allocate();
  std::ranges::fill(state.lambda, 1.0f);

  LrSubproblem sub(&resizer_);
  const std::vector<float> slacks(sta_->graph()->vertexCount(), 0.0f);
  const LrSubproblem::SnapshotInputs in{
      .lambda = state.lambda.data(),
      .lambda_size = static_cast<int>(state.lambda.size()),
      .size_registers = true,
      .vertex_slack = slacks.data(),
      .vertex_slack_size = static_cast<int>(slacks.size()),
  };
  LrSubproblem::GateSnapshot snap;
  ASSERT_TRUE(sub.snapshot(inst("u_ff"), in, snap));
  // clk is an ideal clock in TestObjectivePower.v: CK must be exempted from
  // fanin max-cap budgets while D is still checked.
  bool has_ck = false;
  bool has_d = false;
  for (const Resizer::InputCapBudget& budget : snap.inputs) {
    if (budget.port->name() == "CK") {
      has_ck = true;
    } else if (budget.port->name() == "D") {
      has_d = true;
    }
  }
  EXPECT_FALSE(has_ck);
  EXPECT_TRUE(has_d);

  // Latches are excluded even when size_registers is true.
  odb::dbMaster* latch_master = db_->findMaster("DLH_X1");
  ASSERT_NE(latch_master, nullptr);
  odb::dbInst* latch_db_inst
      = odb::dbInst::create(block_, latch_master, "u_latch");
  LrSubproblem::GateSnapshot latch_snap;
  EXPECT_FALSE(
      sub.snapshot(db_network_->dbToSta(latch_db_inst), in, latch_snap));
}

TEST_F(GlobalSizingStaTest, AlreadyViolatingOutputCanStepUpWithoutDeadlock)
{
  resizer_.initBlock();
  sta::Instance* u_nand = inst("u_nand");
  sta::LibertyCell* x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* x2 = db_network_->findLibertyCell("NAND2_X2");
  ASSERT_TRUE(resizer_.replaceCell(u_nand, x1));
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();

  LrState state;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.allocate();
  std::ranges::fill(state.lambda, 1e3f);

  LrSubproblem sub(&resizer_);
  const std::vector<float> slacks(sta_->graph()->vertexCount(), 0.0f);
  const LrSubproblem::SnapshotInputs in{
      .lambda = state.lambda.data(),
      .lambda_size = static_cast<int>(state.lambda.size()),
      .vertex_slack = slacks.data(),
      .vertex_slack_size = static_cast<int>(slacks.size()),
  };
  float x2_max_cap = 0.0f;
  bool x2_cap_exists = false;
  x2->findLibertyPort("ZN")->capacitanceLimit(
      sta::MinMax::max(), x2_max_cap, x2_cap_exists);
  ASSERT_TRUE(x2_cap_exists);
  const auto setViolatingLoad = [&](LrSubproblem::GateSnapshot& s) {
    ASSERT_EQ(s.outputs.size(), 1);
    s.upstream.clear();
    s.outputs[0].load_cap = x2_max_cap * 2.0f;
    s.outputs[0].d_cur = sta::delayAsFloat(resizer_.gateDelay(
        s.outputs[0].port, s.outputs[0].load_cap, s.scene, sta::MinMax::max()));
    s.outputs[0].slew_factor = 1e6f;
  };

  // Despite still violating both max_cap and max_slew, NAND2_X1 -> NAND2_X2
  // strictly improves max_cap and drive resistance, so it must not deadlock.
  LrSubproblem::GateSnapshot snap_x1;
  ASSERT_TRUE(sub.snapshot(u_nand, in, snap_x1));
  setViolatingLoad(snap_x1);
  const LrSubproblem::GateDecision d_up
      = sub.evaluateSnapshot(snap_x1, 1e6f, sta_->arcDelayCalc());
  EXPECT_EQ(d_up.best_cell, x2);

  // Conversely, a pre-violating NAND2_X2 must not downsize to NAND2_X1
  // (worsening max_cap and drive resistance) even under pure power pressure.
  ASSERT_TRUE(resizer_.replaceCell(u_nand, x2));
  LrSubproblem::GateSnapshot snap_x2;
  ASSERT_TRUE(sub.snapshot(u_nand, in, snap_x2));
  setViolatingLoad(snap_x2);
  const LrSubproblem::GateDecision d_down
      = sub.evaluateSnapshot(snap_x2, 0.0f, sta_->arcDelayCalc());
  EXPECT_NE(d_down.best_cell, x1);
}

TEST_F(GlobalSizingStaTest, PositiveSetupMarginShiftsSlacksAndTns)
{
  resizer_.initBlock();
  sta_->findRequireds();
  const float raw_wns = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_GT(raw_wns, 0.0f);

  // Pick a setup_slack_margin above raw_wns so 0 < raw_wns < margin.
  const float margin = raw_wns + 50e-12f;
  LrState state;
  state.resizer = &resizer_;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.logger = &logger_;
  state.max = sta::MinMax::max();
  state.setup_slack_margin = margin;
  state.allocate();

  // Margin-adjusted TNS must be strictly negative even though raw TNS is 0.
  EXPECT_FLOAT_EQ(
      sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max())), 0.0f);
  EXPECT_LT(state.effectiveTns(), 0.0f);

  // Arc slack on the register data path must also be shifted negative by
  // setup_slack_margin so dual updates grow multipliers rather than decaying.
  sta::Vertex* zn
      = state.graph->pinDrvrVertex(db_network_->findPin(inst("u_nand"), "ZN"));
  float worst_arc_slack = sta::INF;
  sta::VertexInEdgeIterator it(zn, state.graph);
  while (it.hasNext()) {
    sta::Edge* e = it.next();
    const float slack = state.arcSlack(e, e->from(state.graph), zn);
    worst_arc_slack = std::min(worst_arc_slack, slack);
  }
  EXPECT_LT(worst_arc_slack, 0.0f);

  // BestTracker must reject a worse-effective-TNS state even when raw TNS == 0.
  BestTracker tracker;
  sta::LibertyCell* x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* x2 = db_network_->findLibertyCell("NAND2_X2");
  ASSERT_TRUE(resizer_.replaceCell(inst("u_nand"), x2));
  const float eff_tns_pre = state.effectiveTns();
  tracker.consider(
      state, -1, {.wns = raw_wns, .tns = eff_tns_pre, .power = 2.0f});
  ASSERT_TRUE(resizer_.replaceCell(inst("u_nand"), x1));
  tracker.consider(
      state,
      0,
      {.wns = raw_wns - 10e-12f, .tns = eff_tns_pre - 10e-12f, .power = 1.0f});
  EXPECT_TRUE(tracker.restore(state));
  EXPECT_EQ(db_network_->libertyCell(inst("u_nand")), x2);
}

TEST_F(GlobalSizingStaTest, TimingCacheMatchesOpenStaAndInvalidatesOnSweep)
{
  resizer_.initBlock();
  // Add an unconstrained cell so the cache also covers INF vertices.
  odb::dbMaster* inv_master = db_->findMaster("INV_X1");
  ASSERT_NE(inv_master, nullptr);
  odb::dbInst::create(block_, inv_master, "u_free");

  // Deliberately omit findRequireds() to verify refreshTimingCache() ensures
  // required times exist before populating cached_requireds and slacks.
  sta_->updateTiming(false);
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();

  GlobalSizingConfig cfg;
  LrState state;
  state.resizer = &resizer_;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.logger = &logger_;
  state.config = &cfg;
  state.max = sta::MinMax::max();
  state.setup_slack_margin = 50e-12f;
  state.allocate();
  EXPECT_FALSE(state.hasTimingCache());

  state.refreshTimingCache();
  ASSERT_TRUE(state.hasTimingCache());
  EXPECT_FALSE(state.has_generated_clocks);

  const sta::SceneSeq& scenes = state.scene_queries[0].scenes;
  sta::VertexIterator vit(state.graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    const sta::VertexId vid = state.graph->id(v);
    for (const sta::RiseFall* rf : {
             sta::RiseFall::rise(),
             sta::RiseFall::fall(),
             static_cast<const sta::RiseFall*>(nullptr),
         }) {
      const sta::RiseFallBoth* rfb = rf != nullptr
                                         ? rf->asRiseFallBoth()
                                         : sta::RiseFallBoth::riseFall();
      EXPECT_EQ(state.cachedArrival(vid, 0, rf),
                sta::delayAsFloat(sta_->arrival(v, rfb, scenes, state.max)));
      EXPECT_EQ(state.cachedRequired(vid, 0, rf),
                sta::delayAsFloat(sta_->required(v, rfb, scenes, state.max)));
    }
    const float raw_slack = sta::delayAsFloat(sta_->slack(v, state.max));
    const float expected_slack = sta::fuzzyInf(raw_slack)
                                     ? raw_slack
                                     : raw_slack - state.setup_slack_margin;
    EXPECT_EQ(state.cached_vertex_slacks[vid], expected_slack);
  }

  // Compare consistentArcRead, arcSlack, and seedStateAdaptive cached vs live.
  seedStateAdaptive(state);
  const std::vector<float> cached_seed = state.lambda;
  std::vector<LrState::ConsistentArcRead> cached_reads;
  std::vector<float> cached_arc_slacks;
  {
    sta::VertexIterator it(state.graph);
    while (it.hasNext()) {
      sta::Vertex* v = it.next();
      sta::VertexOutEdgeIterator eit(v, state.graph);
      while (eit.hasNext()) {
        sta::Edge* e = eit.next();
        if (LrState::isDataArc(e)) {
          cached_reads.push_back(
              state.consistentArcRead(e, v, e->to(state.graph)));
          cached_arc_slacks.push_back(state.arcSlack(e, v, e->to(state.graph)));
        }
      }
    }
  }

  state.invalidateTimingCache();
  EXPECT_FALSE(state.hasTimingCache());
  std::ranges::fill(state.lambda, 0.0f);
  seedStateAdaptive(state);
  EXPECT_EQ(state.lambda, cached_seed);
  size_t edge_idx = 0;
  {
    sta::VertexIterator it(state.graph);
    while (it.hasNext()) {
      sta::Vertex* v = it.next();
      sta::VertexOutEdgeIterator eit(v, state.graph);
      while (eit.hasNext()) {
        sta::Edge* e = eit.next();
        if (LrState::isDataArc(e)) {
          const LrState::ConsistentArcRead live_read
              = state.consistentArcRead(e, v, e->to(state.graph));
          EXPECT_EQ(cached_reads[edge_idx].a_from, live_read.a_from);
          EXPECT_EQ(cached_reads[edge_idx].d, live_read.d);
          EXPECT_EQ(cached_reads[edge_idx].a_to, live_read.a_to);
          EXPECT_EQ(cached_arc_slacks[edge_idx],
                    state.arcSlack(e, v, e->to(state.graph)));
          ++edge_idx;
        }
      }
    }
  }
  EXPECT_GT(edge_idx, 0);

  // SweepEngine::sweep() invalidates the timing cache before mutating cells.
  state.refreshTimingCache();
  ASSERT_TRUE(state.hasTimingCache());
  utl::ThreadPool pool(1);
  SweepEngine engine(&resizer_, &pool);
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    engine.sweep(state, /*timing_weight=*/1.0f, /*power_phase=*/false);
  }
  EXPECT_FALSE(state.hasTimingCache());
}

TEST_F(GlobalSizingStaTest, TimingCacheMatchesOpenStaWithGeneratedClock)
{
  resizer_.initBlock();
  sta::PinSet gen_pins(db_network_);
  gen_pins.insert(db_network_->findPin(inst("u_ff"), "Q"));
  sta::Clock* master = sta_->cmdMode()->sdc()->findClock("clk");
  ASSERT_NE(master, nullptr);
  sta_->makeGeneratedClock("gen_clk",
                           gen_pins,
                           /*add_to_pins=*/false,
                           /*src_pin=*/db_network_->findPin("clk"),
                           /*master_clk=*/master,
                           /*divide_by=*/2,
                           /*multiply_by=*/0,
                           /*duty_cycle=*/0.0,
                           /*invert=*/false,
                           /*combinational=*/false,
                           /*edges=*/{},
                           /*edge_shifts=*/{},
                           /*comment=*/"",
                           sta_->cmdMode());
  sta_->findRequireds();

  LrState state;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.allocate();
  EXPECT_TRUE(state.has_generated_clocks);
  state.refreshTimingCache();
  ASSERT_TRUE(state.hasTimingCache());

  const sta::SceneSeq& scenes = state.scene_queries[0].scenes;
  sta::VertexIterator vit(state.graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    const sta::VertexId vid = state.graph->id(v);
    for (const sta::RiseFall* rf : {
             sta::RiseFall::rise(),
             sta::RiseFall::fall(),
             static_cast<const sta::RiseFall*>(nullptr),
         }) {
      const sta::RiseFallBoth* rfb = rf != nullptr
                                         ? rf->asRiseFallBoth()
                                         : sta::RiseFallBoth::riseFall();
      EXPECT_EQ(state.cachedArrival(vid, 0, rf),
                sta::delayAsFloat(sta_->arrival(v, rfb, scenes, state.max)));
      EXPECT_EQ(state.cachedRequired(vid, 0, rf),
                sta::delayAsFloat(sta_->required(v, rfb, scenes, state.max)));
    }
  }
}

}  // namespace
}  // namespace rsz
