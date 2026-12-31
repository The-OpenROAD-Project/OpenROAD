// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <memory>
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
#include "lr/SizingPowerCache.hh"
#include "lr/SweepEngine.hh"
#include "lr/Termination.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Delay.hh"
#include "sta/FuncExpr.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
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

  sta::Instance* addWiredInst(
      const char* master_name,
      const char* inst_name,
      const std::vector<std::pair<const char*, odb::dbNet*>>& conns)
  {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << master_name;
    odb::dbInst* db_inst = odb::dbInst::create(block_, master, inst_name);
    for (const auto& [term_name, net] : conns) {
      db_inst->findITerm(term_name)->connect(net);
    }
    return db_network_->dbToSta(db_inst);
  }

  // Adds multi-output (FA_X1 with distinct output loads), 6-input/7-port
  // combinational (AOI222_X1), and 8-port sequential fallback (SDFFRS_X1)
  // instances wired to active non-0.5-duty internal nets.
  void addSizingTestCells()
  {
    odb::dbNet* net_n1 = block_->findNet("n1");
    odb::dbNet* net_n2 = block_->findNet("n2");
    odb::dbNet* net_n3 = block_->findNet("n3");
    odb::dbNet* net_n5 = block_->findNet("n5");
    odb::dbNet* net_q = block_->findNet("q");
    odb::dbNet* net_qn = block_->findNet("qn");
    odb::dbNet* net_clk = block_->findNet("clk");
    ASSERT_NE(net_n1, nullptr);
    ASSERT_NE(net_n2, nullptr);
    ASSERT_NE(net_n3, nullptr);
    ASSERT_NE(net_n5, nullptr);
    ASSERT_NE(net_q, nullptr);
    ASSERT_NE(net_qn, nullptr);
    ASSERT_NE(net_clk, nullptr);

    odb::dbNet* fa_co = odb::dbNet::create(block_, "fa_co");
    odb::dbNet* fa_s = odb::dbNet::create(block_, "fa_s");
    addWiredInst("FA_X1",
                 "u_fa",
                 {
                     {"A", net_n1},
                     {"B", net_n2},
                     {"CI", net_n3},
                     {"CO", fa_co},
                     {"S", fa_s},
                 });
    // Give CO and S distinct fanout capacitances so swapping outputs fails.
    odb::dbNet* fa_co_sink = odb::dbNet::create(block_, "fa_co_sink");
    odb::dbNet* fa_s_sink = odb::dbNet::create(block_, "fa_s_sink");
    addWiredInst("INV_X1", "u_fa_load_co", {{"A", fa_co}, {"ZN", fa_co_sink}});
    addWiredInst("INV_X8", "u_fa_load_s", {{"A", fa_s}, {"ZN", fa_s_sink}});

    odb::dbNet* aoi6_zn = odb::dbNet::create(block_, "aoi6_zn");
    addWiredInst("AOI222_X1",
                 "u_aoi6",
                 {
                     {"A1", net_n1},
                     {"A2", net_n2},
                     {"B1", net_n3},
                     {"B2", net_n5},
                     {"C1", net_q},
                     {"C2", net_qn},
                     {"ZN", aoi6_zn},
                 });

    odb::dbNet* sdff_q = odb::dbNet::create(block_, "sdff_q");
    odb::dbNet* sdff_qn = odb::dbNet::create(block_, "sdff_qn");
    addWiredInst("SDFFRS_X1",
                 "u_sdff",
                 {
                     {"D", net_n1},
                     {"SE", net_n2},
                     {"SI", net_n3},
                     {"SN", net_n5},
                     {"RN", net_q},
                     {"CK", net_clk},
                     {"Q", sdff_q},
                     {"QN", sdff_qn},
                 });
  }

  void initLrState(LrState& state,
                   const GlobalSizingConfig& cfg,
                   const bool total_power,
                   const bool prepare_cache)
  {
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
    state.objective_power.setTotalPower(total_power);
    state.objective_power.cacheActivities(sta_.get(), sta_->cmdScene());
    if (prepare_cache) {
      state.objective_power.prepareForSizing(resizer_);
    }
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

TEST_F(GlobalSizingStaTest, CompiledSizingPowerMatchesGeneralPower)
{
  addSizingTestCells();
  resizer_.resizePreamble();
  sta_->updateTiming(false);
  const sta::Scene* scene = sta_->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();

  ObjectivePower model;
  model.setTotalPower(true);
  model.cacheActivities(sta_.get(), scene);
  EXPECT_FALSE(model.sizingCacheReady());

  model.prepareForSizing(resizer_);
  ASSERT_TRUE(model.sizingCacheReady());
  SizingPowerCache* cache = model.sizingCache();
  ASSERT_NE(cache, nullptr);

  // Confirm asymmetric non-0.5 propagated duties on the added cells' inputs.
  const PinActivity* n1_act
      = model.activity(db_network_->findPin(inst("u_nand"), "ZN"));
  const PinActivity* n2_act
      = model.activity(db_network_->findPin(inst("u_aoi"), "ZN"));
  ASSERT_NE(n1_act, nullptr);
  ASSERT_NE(n2_act, nullptr);
  EXPECT_NE(n1_act->duty, 0.5f);
  EXPECT_NE(n2_act->duty, 0.5f);

  // Multi-output FA_X1 and 6-input AOI222_X1 compile cleanly to the fast path;
  // 8-port SDFFRS_X1 references internal state through output ports outside
  // the 6-bit mask and falls back cleanly.
  sta::Instance* u_fa = inst("u_fa");
  sta::Instance* u_aoi6 = inst("u_aoi6");
  sta::Instance* u_sdff = inst("u_sdff");
  EXPECT_TRUE(cache->canFastEvaluate(u_fa, db_network_->libertyCell(u_fa)));
  EXPECT_EQ(cache->outputCount(u_fa), 2);
  EXPECT_TRUE(cache->canFastEvaluate(u_aoi6, db_network_->libertyCell(u_aoi6)));
  EXPECT_FALSE(
      cache->canFastEvaluate(u_sdff, db_network_->libertyCell(u_sdff)));
  EXPECT_FALSE(cache->canFastEvaluate(inst("u_nand"),
                                      db_network_->findLibertyCell("INV_X1")));

  constexpr std::array<float, 5> kTestLoads
      = {0.0f, 1e-16f, kGridLoad, 1.5e-14f, 1e-12f};

  for (odb::dbInst* db_inst : block_->getInsts()) {
    sta::Instance* instance = db_network_->dbToSta(db_inst);
    sta::LibertyCell* cell = db_network_->libertyCell(instance);
    const float leakage = resizer_.cellLeakage(cell).value_or(0.0f);
    const float general_live = model.power(
        cell, leakage, sizingPowerInputs(model, resizer_, instance, max));
    const float eval_live = model.evaluateInstanceForSizing(
        resizer_, instance, cell, leakage, max);
    EXPECT_NEAR(
        eval_live, general_live, std::max(general_live * kRelTol, 1e-12f))
        << db_inst->getName();

    sta::LibertyCellSeq cands = resizer_.getSwappableCells(cell);
    cands.push_back(cell);
    for (const float base_load : kTestLoads) {
      GatePowerInputs gate = sizingPowerInputs(model, resizer_, instance, max);
      std::vector<ObjectivePower::PortLoad> port_loads;
      size_t out_idx = 0;
      for (PowerPin& pin : gate.pins) {
        if (pin.port->direction()->isAnyOutput()) {
          // Assign distinct per-output loads so multi-output indexing
          // mismatches fail.
          const float distinct_load = base_load * (1.0f + 5.0f * out_idx)
                                      + static_cast<float>(out_idx) * 2e-15f;
          pin.load_cap = distinct_load;
          port_loads.push_back({.port = pin.port, .load_cap = distinct_load});
          ++out_idx;
        }
      }
      const ObjectivePower::EvalSnapshot snap = model.prepareSnapshot(
          resizer_, instance, cell, cands, port_loads, max);
      const float expected_cur = model.power(cell, leakage, gate);
      const float actual_cur = snap.evaluateCurrent(cell, leakage);
      EXPECT_NEAR(
          actual_cur, expected_cur, std::max(expected_cur * kRelTol, 1e-12f))
          << db_inst->getName();
      for (size_t i = 0; i < cands.size(); ++i) {
        const float cand_leak = resizer_.cellLeakage(cands[i]).value_or(0.0f);
        const float expected = model.power(cands[i], cand_leak, gate);
        const float actual = snap.evaluateCandidate(i, cands[i], cand_leak);
        EXPECT_NEAR(actual, expected, std::max(expected * kRelTol, 1e-12f))
            << db_inst->getName() << " -> " << cands[i]->name()
            << " load=" << base_load;
      }
    }
  }
}

TEST_F(GlobalSizingStaTest, SizingPowerCacheInvalidationAndLeakageMode)
{
  resizer_.resizePreamble();
  sta_->updateTiming(false);
  const sta::Scene* scene = sta_->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();

  sta::Instance* u_nand = inst("u_nand");
  sta::LibertyCell* nand_cell = db_network_->libertyCell(u_nand);
  const float leakage = resizer_.cellLeakage(nand_cell).value_or(0.0f);

  ObjectivePower model;
  model.setTotalPower(false);
  model.cacheActivities(sta_.get(), scene);
  model.prepareForSizing(resizer_);
  EXPECT_FALSE(model.sizingCacheReady());
  EXPECT_FLOAT_EQ(
      model.evaluateInstanceForSizing(resizer_, u_nand, nand_cell, 42.0f, max),
      42.0f);
  const ObjectivePower::EvalSnapshot leak_snap
      = model.prepareSnapshot(resizer_, u_nand, nand_cell, {}, {}, max);
  EXPECT_FLOAT_EQ(leak_snap.evaluateCurrent(nand_cell, 42.0f), 42.0f);

  model.setTotalPower(true);
  model.prepareForSizing(resizer_);
  EXPECT_TRUE(model.sizingCacheReady());
  const float expected = model.power(
      nand_cell, leakage, sizingPowerInputs(model, resizer_, u_nand, max));
  EXPECT_NEAR(model.evaluateInstanceForSizing(
                  resizer_, u_nand, nand_cell, leakage, max),
              expected,
              expected * kRelTol);

  // cacheActivities() invalidates the sizing cache and still evaluates cleanly
  // via the fallback path.
  model.cacheActivities(sta_.get(), scene);
  EXPECT_FALSE(model.sizingCacheReady());
  EXPECT_NEAR(model.evaluateInstanceForSizing(
                  resizer_, u_nand, nand_cell, leakage, max),
              expected,
              expected * kRelTol);
}

TEST_F(GlobalSizingStaTest, SubproblemFastPowerMatchesFallbackAndFixedCells)
{
  addSizingTestCells();
  // Add a FIXED NAND2_X1 alongside movable u_nand so both is_fixed=false and
  // is_fixed=true (VT-only) candidate groups are exercised.
  odb::dbNet* fixed_out = odb::dbNet::create(block_, "fixed_nand_out");
  sta::Instance* u_nand_fixed = addWiredInst("NAND2_X1",
                                             "u_nand_fixed",
                                             {
                                                 {"A1", block_->findNet("n1")},
                                                 {"A2", block_->findNet("n2")},
                                                 {"ZN", fixed_out},
                                             });
  block_->findInst("u_nand_fixed")
      ->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  resizer_.resizePreamble();
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();

  const sta::Scene* scene = sta_->cmdScene();
  std::vector<float> lambda(2048, 1.0f);
  std::vector<float> vertex_slack(sta_->graph()->vertexCount() + 1, 1.0f);

  ObjectivePower uncached;
  uncached.setTotalPower(true);
  uncached.cacheActivities(sta_.get(), scene);

  auto cached = std::make_unique<ObjectivePower>();
  cached->setTotalPower(true);
  cached->cacheActivities(sta_.get(), scene);
  cached->prepareForSizing(resizer_);

  LrSubproblem subproblem(&resizer_);
  auto evalWith = [&](ObjectivePower* power,
                      sta::Instance* target,
                      const bool power_phase_filter,
                      const float timing_weight) {
    const LrSubproblem::SnapshotInputs in{
        .lambda = lambda.data(),
        .lambda_size = static_cast<int>(lambda.size()),
        .size_registers = true,
        .objective_power = power,
        .power_phase_filter = power_phase_filter,
        .gamma = 1.0f,
        .vertex_slack = vertex_slack.data(),
        .vertex_slack_size = static_cast<int>(vertex_slack.size()),
    };
    LrSubproblem::GateSnapshot snap;
    EXPECT_TRUE(subproblem.snapshot(target, in, snap));
    return subproblem.evaluateSnapshot(
        snap, timing_weight, sta_->arcDelayCalc());
  };

  for (const char* name :
       {"u_nand", "u_aoi", "u_inv", "u_buf", "u_ff", "u_aoi6", "u_sdff"}) {
    sta::Instance* target = inst(name);
    for (const bool power_phase : {false, true}) {
      const auto ref = evalWith(&uncached, target, power_phase, 1e3f);
      const auto fast = evalWith(cached.get(), target, power_phase, 1e3f);
      EXPECT_EQ(fast.best_cell, ref.best_cell) << name;
      EXPECT_NEAR(fast.baseline_cost,
                  ref.baseline_cost,
                  std::max(ref.baseline_cost * kRelTol, 1e-12f))
          << name;
      EXPECT_NEAR(fast.best_cost,
                  ref.best_cost,
                  std::max(ref.best_cost * kRelTol, 1e-12f))
          << name;
    }
  }

  // Exercise distinct candidate sets on the same cell (and verify FIXED
  // placement status in LrSubproblem::snapshot).
  {
    sta::Instance* u_nand = inst("u_nand");
    sta::LibertyCell* x1 = db_network_->findLibertyCell("NAND2_X1");
    sta::LibertyCell* x2 = db_network_->findLibertyCell("NAND2_X2");
    sta::LibertyCell* x4 = db_network_->findLibertyCell("NAND2_X4");
    const std::array<sta::LibertyCell*, 2> movable_cands = {x2, x4};
    const std::array<sta::LibertyCell*, 1> vt_cands = {x4};
    const auto movable_snap = cached->prepareSnapshot(
        resizer_, u_nand, x1, movable_cands, {}, sta::MinMax::max());
    const auto fixed_snap = cached->prepareSnapshot(
        resizer_, u_nand, x1, vt_cands, {}, sta::MinMax::max());
    const float leak_x4 = resizer_.cellLeakage(x4).value_or(0.0f);
    EXPECT_FLOAT_EQ(fixed_snap.evaluateCandidate(0, x4, leak_x4),
                    movable_snap.evaluateCandidate(1, x4, leak_x4));

    const LrSubproblem::SnapshotInputs ref_in{
        .lambda = lambda.data(),
        .lambda_size = static_cast<int>(lambda.size()),
        .objective_power = &uncached,
        .gamma = 1.0f,
        .vertex_slack = vertex_slack.data(),
        .vertex_slack_size = static_cast<int>(vertex_slack.size()),
    };
    LrSubproblem::SnapshotInputs fast_in = ref_in;
    fast_in.objective_power = cached.get();
    LrSubproblem::GateSnapshot ref_snap;
    LrSubproblem::GateSnapshot fast_snap;
    EXPECT_EQ(subproblem.snapshot(u_nand_fixed, fast_in, fast_snap),
              subproblem.snapshot(u_nand_fixed, ref_in, ref_snap));
  }

  // Re-preparing, re-caching activities, and heap destroy+recreate cycles on
  // ObjectivePower must remain valid across repeated LrSubproblem calls.
  const auto ref_nand = evalWith(&uncached, inst("u_nand"), false, 1e3f);
  cached->prepareForSizing(resizer_);
  const auto re_prepared = evalWith(cached.get(), inst("u_nand"), false, 1e3f);
  EXPECT_EQ(re_prepared.best_cell, ref_nand.best_cell);
  EXPECT_NEAR(
      re_prepared.best_cost, ref_nand.best_cost, ref_nand.best_cost * kRelTol);

  cached->cacheActivities(sta_.get(), scene);
  const auto after_recache
      = evalWith(cached.get(), inst("u_nand"), false, 1e3f);
  EXPECT_EQ(after_recache.best_cell, ref_nand.best_cell);
  EXPECT_NEAR(after_recache.best_cost,
              ref_nand.best_cost,
              ref_nand.best_cost * kRelTol);

  for (int i = 0; i < 4; ++i) {
    cached.reset();
    cached = std::make_unique<ObjectivePower>();
    cached->setTotalPower(true);
    cached->cacheActivities(sta_.get(), scene);
    cached->prepareForSizing(resizer_);
    const auto rebound = evalWith(cached.get(), inst("u_nand"), false, 1e3f);
    EXPECT_EQ(rebound.best_cell, ref_nand.best_cell);
    EXPECT_NEAR(
        rebound.best_cost, ref_nand.best_cost, ref_nand.best_cost * kRelTol);
  }
}

TEST_F(GlobalSizingStaTest, MultiVoltageRefreshUpdatesFaninSwitchingPower)
{
  resizer_.initBlock();
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();
  const sta::Scene* scene = sta_->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();

  // Assign an alternate supply voltage to an uninstantiated cell (NAND2_X2)
  // before prepareForSizing() so upfront multi-voltage detection triggers even
  // though every currently instantiated cell uses 1.10V.
  sta::LibertyCell* nand2_x2 = db_network_->findLibertyCell("NAND2_X2");
  ASSERT_NE(nand2_x2, nullptr);
  sta::LibertyPort* zn_x2 = nand2_x2->findLibertyPort("ZN");
  ASSERT_NE(zn_x2, nullptr);
  sta::LibertyPort* pg_x2 = zn_x2->relatedPowerPort();
  ASSERT_NE(pg_x2, nullptr);
  nand2_x2->libertyLibrary()->addSupplyVoltage("VDD_HIGH", 1.25f);
  pg_x2->setVoltageName("VDD_HIGH");

  ObjectivePower model;
  model.setTotalPower(true);
  model.cacheActivities(sta_.get(), scene);
  model.prepareForSizing(resizer_);

  sta::Instance* u_nand = inst("u_nand");
  sta::Instance* u_aoi = inst("u_aoi");
  sta::LibertyCell* aoi_cell = db_network_->libertyCell(u_aoi);
  const float aoi_leak = resizer_.cellLeakage(aoi_cell).value_or(0.0f);
  const float power_before = model.evaluateInstanceForSizing(
      resizer_, u_aoi, aoi_cell, aoi_leak, max);

  // Swap driver u_nand to NAND2_X2, refresh fanin voltages, and check u_aoi's
  // switching power updates to 1.25V.
  ASSERT_TRUE(resizer_.replaceCell(u_nand, nand2_x2));
  model.refreshFaninVoltages();

  const float expected_after = model.power(
      aoi_cell, aoi_leak, sizingPowerInputs(model, resizer_, u_aoi, max));
  const float actual_after = model.evaluateInstanceForSizing(
      resizer_, u_aoi, aoi_cell, aoi_leak, max);
  EXPECT_GT(expected_after, power_before);
  EXPECT_NEAR(
      actual_after, expected_after, std::max(expected_after * kRelTol, 1e-12f));

  // Also verify SweepEngine::sweep() refreshes fanin voltages automatically
  // when a sweep moves u_nand from NAND2_X1 to NAND2_X2.
  ASSERT_TRUE(
      resizer_.replaceCell(u_nand, db_network_->findLibertyCell("NAND2_X1")));
  sta_->findRequireds();
  GlobalSizingConfig cfg;
  cfg.power_objective = GlobalSizingConfig::PowerObjective::kTotal;
  LrState state;
  initLrState(state, cfg, /*total_power=*/true, /*prepare_cache=*/true);
  utl::ThreadPool pool(1);
  SweepEngine engine(&resizer_, &pool);
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    const SweepEngine::Stats stats
        = engine.sweep(state, /*timing_weight=*/1e6f, /*power_phase=*/false);
    ASSERT_GT(stats.moves, 0);
  }
  const float expected_post_sweep = state.objective_power.power(
      aoi_cell,
      aoi_leak,
      sizingPowerInputs(state.objective_power, resizer_, u_aoi, max));
  const float actual_post_sweep
      = state.objective_power.evaluateInstanceForSizing(
          resizer_, u_aoi, aoi_cell, aoi_leak, max);
  EXPECT_NEAR(actual_post_sweep,
              expected_post_sweep,
              std::max(expected_post_sweep * kRelTol, 1e-12f));
}

TEST_F(GlobalSizingStaTest, ParallelSweepWithCompiledPowerMatchesUncached)
{
  resizer_.initBlock();
  sta_->findRequireds();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();

  auto runSweep = [&](const bool use_cache, const int threads) {
    GlobalSizingConfig cfg;
    cfg.power_objective = GlobalSizingConfig::PowerObjective::kTotal;
    LrState state;
    initLrState(state, cfg, /*total_power=*/true, use_cache);

    utl::ThreadPool pool(threads);
    SweepEngine engine(&resizer_, &pool);
    const float tw = engine.computeTimingWeightBase(state);
    est::IncrementalParasiticsGuard guard(&ep_);
    const SweepEngine::Stats stats
        = engine.sweep(state, tw, /*power_phase=*/false);
    std::map<std::string, std::string> cells;
    for (odb::dbInst* db_inst : block_->getInsts()) {
      cells[db_inst->getName()] = db_inst->getMaster()->getName();
    }
    return std::pair{stats.moves, cells};
  };

  odb::dbDatabase::beginEco(block_);
  const auto uncached_1t = runSweep(/*use_cache=*/false, /*threads=*/1);
  odb::dbDatabase::undoEco(block_);
  sta_->findRequireds();

  const auto cached_4t = runSweep(/*use_cache=*/true, /*threads=*/4);
  EXPECT_EQ(cached_4t.first, uncached_1t.first);
  EXPECT_EQ(cached_4t.second, uncached_1t.second);
}

}  // namespace
}  // namespace rsz
