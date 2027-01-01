// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "gtest/gtest.h"
#include "lr/LrState.hh"
#include "lr/LrSubproblem.hh"
#include "lr/ObjectivePower.hh"
#include "lr/SweepEngine.hh"
#include "lr/Termination.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/ClkNetwork.hh"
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

float relTol(const float ref, const float floor = 1e-15f)
{
  return std::max(std::abs(ref) * kRelTol, floor);
}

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

  void prepareTiming()
  {
    resizer_.resizePreamble();
    sta_->checkCapacitancesPreamble(sta_->scenes());
    sta_->updateTiming(false);
  }

  struct SweepEnv
  {
    std::vector<float> lambda;
    std::vector<float> slacks;

    LrSubproblem::SnapshotInputs inputs(const bool use_sweep_cache = true) const
    {
      return {
          .lambda = lambda.data(),
          .lambda_size = static_cast<int>(lambda.size()),
          .gamma = 1.0f,
          .vertex_slack = slacks.data(),
          .vertex_slack_size = static_cast<int>(slacks.size()),
          .use_sweep_cache = use_sweep_cache,
      };
    }
  };

  SweepEnv makeSweepEnv(const float lam, const float slack)
  {
    const size_t vcount = static_cast<size_t>(sta_->graph()->vertexCount());
    return {
        .lambda = std::vector<float>(vcount * 8 + 1, lam),
        .slacks = std::vector<float>(vcount + 1, slack),
    };
  }

  LrSubproblem::GateSnapshot snapshotGate(
      LrSubproblem& sub,
      sta::Instance* target,
      const LrSubproblem::SnapshotInputs& in)
  {
    LrSubproblem::GateSnapshot snap;
    EXPECT_TRUE(sub.snapshot(target, in, snap));
    return snap;
  }

  void swapAndRefresh(LrSubproblem& sub,
                      sta::Instance* target,
                      const char* cell_name,
                      const bool update_parasitics = false)
  {
    sta::LibertyCell* cell = db_network_->findLibertyCell(cell_name);
    ASSERT_NE(cell, nullptr) << cell_name;
    ASSERT_TRUE(resizer_.replaceCell(target, cell));
    if (update_parasitics) {
      resizer_.estimateParasitics()->updateParasitics();
    }
    sub.invalidateMovedInstances({target});
    sub.beginSweep();
  }

  std::map<sta::Instance*, sta::LibertyCell*> captureCells() const
  {
    std::map<sta::Instance*, sta::LibertyCell*> cells;
    for (odb::dbInst* db_inst : block_->getInsts()) {
      sta::Instance* inst_ptr = db_network_->dbToSta(db_inst);
      cells[inst_ptr] = db_network_->libertyCell(inst_ptr);
    }
    return cells;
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

TEST_F(GlobalSizingStaTest,
       PortDelayModelMatchesResizerGateDelayAndRespectsUnitDelayCalc)
{
  prepareTiming();
  const sta::Scene* scene = sta_->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();
  const auto refDelay = [&](const sta::LibertyPort* port, const float load) {
    return sta::delayAsFloat(resizer_.gateDelay(port, load, scene, max));
  };

  LrSubproblem sub(&resizer_);
  const std::array<float, 6> loads
      = {0.0f, 1e-16f, 2e-15f, 1e-14f, 5e-14f, 5e-13f};
  for (const char* cell_name :
       {"NAND2_X1", "NAND2_X2", "NAND2_X4", "INV_X1", "INV_X2"}) {
    const sta::LibertyPort* port
        = db_network_->findLibertyCell(cell_name)->findLibertyPort("ZN");
    ASSERT_NE(port, nullptr) << cell_name;
    const LrSubproblem::PortDelayModel* model
        = sub.getPortDelayModel(port, scene);
    ASSERT_NE(model, nullptr);
    EXPECT_TRUE(model->valid) << cell_name;
    for (const float load : loads) {
      const float expected = refDelay(port, load);
      EXPECT_NEAR(
          sub.fastGateDelay(port, load, scene), expected, relTol(expected))
          << cell_name << " load=" << load;
    }
  }

  // Warm caches before switching delay calculators to verify atomic clearing.
  const SweepEnv env = makeSweepEnv(1.0f, -10e-12f);
  sub.beginSweep();
  sta::Instance* u_nand = inst("u_nand");
  const auto snap_before = snapshotGate(sub, u_nand, env.inputs());
  static_cast<void>(
      sub.evaluateSnapshot(snap_before, 1e6f, sta_->arcDelayCalc()));

  const sta::LibertyPort* zn
      = db_network_->findLibertyCell("NAND2_X1")->findLibertyPort("ZN");
  const std::string orig_dcalc(sta_->arcDelayCalc()->name());
  sta_->setArcDelayCalc("unit");
  const LrSubproblem::PortDelayModel* unit_model
      = sub.getPortDelayModel(zn, scene);
  ASSERT_NE(unit_model, nullptr);
  EXPECT_FALSE(unit_model->valid);
  EXPECT_FLOAT_EQ(sub.fastGateDelay(zn, 1e-14f, scene), refDelay(zn, 1e-14f));
  sub.beginSweep();
  const auto snap_unit = snapshotGate(sub, u_nand, env.inputs());
  EXPECT_FLOAT_EQ(snap_unit.outputs[0].d_cur,
                  refDelay(zn, snap_unit.outputs[0].load_cap));
  sta_->setArcDelayCalc(orig_dcalc);

  // Annotated input slews must bypass both the 1D slice and sweep driver cache.
  sub.beginSweep();
  const auto snap_unannotated = snapshotGate(sub, u_nand, env.inputs());
  const float target_slew_delay = sub.fastGateDelay(zn, 1e-14f, scene);
  resizer_.annotateInputSlews(u_nand, scene, max);
  ASSERT_TRUE(resizer_.hasAnnotatedInputSlews());
  const float annotated_delay = refDelay(zn, 1e-14f);
  EXPECT_NE(annotated_delay, target_slew_delay);
  EXPECT_FLOAT_EQ(sub.fastGateDelay(zn, 1e-14f, scene), annotated_delay);
  const auto snap_annotated = snapshotGate(sub, u_nand, env.inputs());
  EXPECT_FLOAT_EQ(snap_annotated.outputs[0].d_cur,
                  refDelay(zn, snap_annotated.outputs[0].load_cap));
  resizer_.resetInputSlews();
  const auto snap_restored = snapshotGate(sub, u_nand, env.inputs());
  EXPECT_FLOAT_EQ(snap_restored.outputs[0].d_cur,
                  snap_unannotated.outputs[0].d_cur);
}

TEST_F(GlobalSizingStaTest,
       SweepCacheInvalidatesFaninDriversMaxCapAndLambdaEpoch)
{
  prepareTiming();
  est::IncrementalParasiticsGuard guard(&ep_);

  SweepEnv env = makeSweepEnv(1.0f, -50e-12f);
  LrSubproblem sub(&resizer_);
  sub.beginSweep();

  const auto assertSnapParity = [&](sta::Instance* target) {
    const auto a = snapshotGate(sub, target, env.inputs(true));
    const auto b = snapshotGate(sub, target, env.inputs(false));
    EXPECT_EQ(a.outputs.size(), b.outputs.size());
    for (size_t i = 0; i < std::min(a.outputs.size(), b.outputs.size()); ++i) {
      EXPECT_FLOAT_EQ(a.outputs[i].load_cap, b.outputs[i].load_cap);
      EXPECT_FLOAT_EQ(a.outputs[i].d_cur, b.outputs[i].d_cur);
      EXPECT_FLOAT_EQ(a.outputs[i].lambda_sum, b.outputs[i].lambda_sum);
      EXPECT_NEAR(a.outputs[i].slew_factor,
                  b.outputs[i].slew_factor,
                  relTol(b.outputs[i].slew_factor, 1e-6f));
    }
    EXPECT_EQ(a.upstream.size(), b.upstream.size());
    for (size_t i = 0; i < std::min(a.upstream.size(), b.upstream.size());
         ++i) {
      EXPECT_FLOAT_EQ(a.upstream[i].load_U_cur, b.upstream[i].load_U_cur);
      EXPECT_FLOAT_EQ(a.upstream[i].d_drv_cur, b.upstream[i].d_drv_cur);
      EXPECT_FLOAT_EQ(a.upstream[i].lambda_U_drv, b.upstream[i].lambda_U_drv);
    }
    EXPECT_EQ(a.inputs.size(), b.inputs.size());
    for (size_t i = 0; i < std::min(a.inputs.size(), b.inputs.size()); ++i) {
      EXPECT_FLOAT_EQ(a.inputs[i].current_cap, b.inputs[i].current_cap);
      EXPECT_FLOAT_EQ(a.inputs[i].max_cap_increase,
                      b.inputs[i].max_cap_increase);
    }
    return a;
  };

  sta::Instance* u_nand = inst("u_nand");  // Drives n1 -> u_aoi, u_xor, u_oai.
  sta::Instance* u_aoi = inst("u_aoi");
  sta::Instance* u_xor = inst("u_xor");
  const auto nand_before = assertSnapParity(u_nand);
  assertSnapParity(u_aoi);
  assertSnapParity(u_xor);

  // Swap sink u_aoi and double lambda: driver u_nand and sibling u_xor refresh.
  for (float& l : env.lambda) {
    l *= 2.0f;
  }
  swapAndRefresh(sub, u_aoi, "AOI21_X4", /*update_parasitics=*/true);
  const auto nand_after = assertSnapParity(u_nand);
  EXPECT_GT(nand_after.outputs[0].load_cap, nand_before.outputs[0].load_cap);
  EXPECT_FLOAT_EQ(nand_after.outputs[0].lambda_sum,
                  nand_before.outputs[0].lambda_sum * 2.0f);
  assertSnapParity(u_xor);

  // Swap driver u_nand: sink u_xor refreshes fanin max_cap and driver delay.
  swapAndRefresh(sub, u_nand, "NAND2_X4", /*update_parasitics=*/true);
  assertSnapParity(u_nand);
  assertSnapParity(u_xor);
}

TEST_F(GlobalSizingStaTest, CandidateDrcOkAndEvaluateCellFastMatchFallback)
{
  prepareTiming();

  SweepEnv env = makeSweepEnv(1e3f, 0.0f);
  LrSubproblem sub(&resizer_);
  sub.beginSweep();

  const auto assertEvalParity = [&](const LrSubproblem::GateSnapshot& snap_fast,
                                    const float timing_weight) {
    LrSubproblem::GateSnapshot snap_slow = snap_fast;
    snap_slow.neighbor_pack = nullptr;
    const auto d_fast
        = sub.evaluateSnapshot(snap_fast, timing_weight, sta_->arcDelayCalc());
    const auto d_slow
        = sub.evaluateSnapshot(snap_slow, timing_weight, sta_->arcDelayCalc());
    EXPECT_EQ(d_fast.best_cell, d_slow.best_cell);
    EXPECT_NEAR(d_fast.baseline_cost,
                d_slow.baseline_cost,
                relTol(d_slow.baseline_cost, 1e-12f));
    EXPECT_NEAR(
        d_fast.best_cost, d_slow.best_cost, relTol(d_slow.best_cost, 1e-12f));
    return d_fast;
  };

  // (1) Upstream load cost + input-cap DRC blocks upsizing on u_aoi.
  sta::Instance* u_aoi = inst("u_aoi");
  auto snap_aoi = snapshotGate(sub, u_aoi, env.inputs());
  ASSERT_FALSE(snap_aoi.upstream.empty());
  ASSERT_FALSE(snap_aoi.inputs.empty());
  assertEvalParity(snap_aoi, 1e6f);
  assertEvalParity(snap_aoi, 0.0f);
  for (Resizer::InputCapBudget& budget : snap_aoi.inputs) {
    budget.max_cap_increase = 1e-18f;
  }
  EXPECT_EQ(assertEvalParity(snap_aoi, 1e6f).best_cell, nullptr);

  // (2) Negative input-cap budget still permits downsizing (cap_delta <= 0).
  std::ranges::fill(env.slacks, 1e-9f);
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI21_X1");
  swapAndRefresh(sub, u_aoi, "AOI21_X2");
  auto snap_aoi_x2 = snapshotGate(sub, u_aoi, env.inputs());
  for (Resizer::InputCapBudget& budget : snap_aoi_x2.inputs) {
    budget.max_cap_increase = -1e-15f;
  }
  EXPECT_EQ(assertEvalParity(snap_aoi_x2, 0.0f).best_cell, aoi_x1);

  // (3) Flach local-slack veto blocks downsizing when slack is negative.
  std::ranges::fill(env.slacks, -100e-12f);
  auto snap_veto = snapshotGate(sub, u_aoi, env.inputs());
  EXPECT_EQ(assertEvalParity(snap_veto, 0.0f).best_cell, nullptr);
  snap_veto.gamma = 100.0f;
  EXPECT_EQ(assertEvalParity(snap_veto, 0.0f).best_cell, aoi_x1);
  std::ranges::fill(env.slacks, 1e-9f);

  // (4) Isolated output max_cap and max_slew each block NAND2_X2 -> NAND2_X1.
  sta::Instance* u_nand = inst("u_nand");
  sta::LibertyCell* nand_x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* nand_x2 = db_network_->findLibertyCell("NAND2_X2");
  swapAndRefresh(sub, u_nand, "NAND2_X2");
  const auto snap_nand_x2 = snapshotGate(sub, u_nand, env.inputs());
  const sta::LibertyPort* x1_zn = nand_x1->findLibertyPort("ZN");
  const sta::LibertyPort* x2_zn = nand_x2->findLibertyPort("ZN");

  const auto capLimit = [](const sta::LibertyPort* port) {
    float limit = 0.0f;
    bool exists = false;
    port->capacitanceLimit(sta::MinMax::max(), limit, exists);
    EXPECT_TRUE(exists);
    return limit;
  };
  const auto snapWithOutput = [&](const float load, const float slew_factor) {
    auto snap = snap_nand_x2;
    snap.outputs[0].load_cap = load;
    snap.outputs[0].d_cur
        = sub.fastGateDelay(snap.outputs[0].port, load, snap.scene);
    snap.outputs[0].slew_factor = slew_factor;
    return snap;
  };

  const float x1_max_cap = capLimit(x1_zn);
  const float x2_max_cap = capLimit(x2_zn);
  EXPECT_NE(assertEvalParity(
                snapWithOutput(0.5f * (x1_max_cap + x2_max_cap), 0.0f), 0.0f)
                .best_cell,
            nand_x1);

  float x1_max_slew = 0.0f;
  bool slew_ok = false;
  sta_->findSlewLimit(
      x1_zn, snap_nand_x2.scene, sta::MinMax::max(), x1_max_slew, slew_ok);
  ASSERT_TRUE(slew_ok);
  const float tiny_load = 0.25f * x1_max_cap;
  const auto slewThresh = [&](const sta::LibertyPort* port) {
    return x1_max_slew / (port->driveResistance() * tiny_load);
  };
  EXPECT_NE(assertEvalParity(
                snapWithOutput(tiny_load,
                               0.5f * (slewThresh(x1_zn) + slewThresh(x2_zn))),
                0.0f)
                .best_cell,
            nand_x1);
}

TEST_F(GlobalSizingStaTest, SweepEngineMultiSweepMatchesFreshCache)
{
  prepareTiming();
  est::IncrementalParasiticsGuard guard(&ep_);

  GlobalSizingConfig cfg;
  LrState state;
  state.resizer = &resizer_;
  state.sta = sta_.get();
  state.network = db_network_;
  state.graph = sta_->graph();
  state.logger = &logger_;
  state.max = sta::MinMax::max();
  state.config = &cfg;
  state.allocate();
  std::ranges::fill(state.lambda, 1e3f);

  utl::ThreadPool pool(2);
  SweepEngine warm(&resizer_, &pool);
  ASSERT_GT(warm.sweep(state, 1e6f, /*power_phase=*/false).moves, 0);
  const auto post_sweep1 = captureCells();

  for (size_t i = 0; i < state.lambda.size(); ++i) {
    state.lambda[i] = (i % 2 == 0) ? 10.0f : 5e2f;
  }
  const auto runSweep2 = [&](SweepEngine& engine) {
    resizer_.estimateParasitics()->updateParasitics();
    sta_->updateTiming(false);
    return engine.sweep(state, 1e4f, /*power_phase=*/false);
  };

  const auto warm_s2 = runSweep2(warm);
  const auto warm_cells = captureCells();

  for (const auto& [inst_ptr, cell] : post_sweep1) {
    if (db_network_->libertyCell(inst_ptr) != cell) {
      ASSERT_TRUE(resizer_.replaceCell(inst_ptr, cell));
    }
  }
  SweepEngine cold(&resizer_, &pool);
  const auto cold_s2 = runSweep2(cold);

  EXPECT_EQ(warm_s2.moves, cold_s2.moves);
  EXPECT_EQ(warm_s2.upsizes, cold_s2.upsizes);
  EXPECT_EQ(warm_s2.downsizes, cold_s2.downsizes);
  EXPECT_EQ(warm_s2.cap_reverts, cold_s2.cap_reverts);
  EXPECT_EQ(warm_cells, captureCells());
}

}  // namespace
}  // namespace rsz
