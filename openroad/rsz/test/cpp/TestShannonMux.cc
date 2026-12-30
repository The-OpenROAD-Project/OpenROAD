// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "ShannonCellIndex.hh"
#include "ShannonConePlanner.hh"
#include "ShannonMuxGenerator.hh"
#include "ShannonMuxMtGenerator.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"

namespace rsz {

namespace {

// Simulates the combinational sub-network driving `out_net` over all 2^n
// assignments (n <= 5) to the primary input nets.
uint32_t simulateCombinationalTruthTable(sta::dbNetwork* network,
                                         const std::vector<sta::Net*>& inputs,
                                         sta::Net* out_net)
{
  const int n = static_cast<int>(inputs.size());
  const uint32_t mask = ShannonCellIndex::fullMask(n);

  std::unordered_map<sta::Net*, uint32_t> net_val;
  for (int i = 0; i < n; ++i) {
    net_val[inputs[i]] = ShannonCellIndex::variableMask(i, n);
  }

  const auto eval_net = [&](auto&& self, sta::Net* net) -> uint32_t {
    if (auto it = net_val.find(net); it != net_val.end()) {
      return it->second;
    }
    const sta::Pin* drvr = nullptr;
    std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
        network->connectedPinIterator(net));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      if (!network->isHierarchical(pin) && network->isDriver(pin)) {
        drvr = pin;
        break;
      }
    }
    EXPECT_NE(drvr, nullptr);
    if (drvr == nullptr) {
      return 0;
    }
    sta::Instance* inst = network->instance(drvr);
    sta::LibertyPort* out_port = network->libertyPort(drvr);
    EXPECT_NE(inst, nullptr);
    EXPECT_NE(out_port, nullptr);
    if (inst == nullptr || out_port == nullptr) {
      return 0;
    }

    std::vector<std::pair<const sta::LibertyPort*, uint32_t>> port_masks;
    std::unique_ptr<sta::InstancePinIterator> ipit(network->pinIterator(inst));
    while (ipit->hasNext()) {
      sta::Pin* p = ipit->next();
      if (network->direction(p)->isInput()) {
        port_masks.emplace_back(network->libertyPort(p),
                                self(self, network->findFlatNet(p)));
      }
    }

    uint32_t val = 0;
    EXPECT_TRUE(ShannonCellIndex::evaluateFuncExpr(
        out_port->function(), port_masks, mask, val));
    net_val[net] = val;
    return val;
  };

  return eval_net(eval_net, out_net);
}

class ShannonMuxTest : public tst::IntegratedFixture
{
 protected:
  struct ConeDesign
  {
    std::vector<sta::Net*> inputs;
    sta::Net* n_out{nullptr};
  };

  struct ConeNets
  {
    odb::dbNet* clk{nullptr};
    odb::dbNet* in_x{nullptr};
    odb::dbNet* in_a{nullptr};
    odb::dbNet* in_b{nullptr};
    odb::dbNet* in_c{nullptr};
    odb::dbNet* out_q{nullptr};
    odb::dbNet* n1{nullptr};
    odb::dbNet* n2{nullptr};
    odb::dbNet* n_out{nullptr};
  };

  ShannonMuxTest()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  float ns(const double value) const
  {
    return static_cast<float>(sta_->units()->timeUnit()->userToSta(value));
  }

  odb::dbNet* makePortNet(const char* name,
                          const odb::dbIoType& io_type,
                          const int x,
                          const int y)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    bterm->setIoType(io_type);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbBox::create(
        bpin, db_->getTech()->findLayer("metal1"), x, y, x + 100, y + 100);
    return net;
  }

  odb::dbInst* addGate(
      const char* name,
      const char* master_name,
      const int x,
      const int y,
      std::initializer_list<std::pair<const char*, odb::dbNet*>> pins,
      odb::dbModule* mod = nullptr)
  {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << "Missing master " << master_name;
    odb::dbInst* inst
        = mod != nullptr ? odb::dbInst::create(block_, master, name, false, mod)
                         : odb::dbInst::create(block_, master, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    for (const auto& [pin_name, net] : pins) {
      odb::dbITerm* iterm = inst->findITerm(pin_name);
      EXPECT_NE(iterm, nullptr) << "Missing pin " << pin_name << " on " << name;
      if (iterm != nullptr) {
        iterm->connect(net);
      }
    }
    return inst;
  }

  ConeNets createBaseBlockAndNets(const bool hierarchical = false)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "shannon_test");
    block_->setDefUnits(1000);
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    if (odb::dbSite* site
        = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O")) {
      for (int y = 0; y < 10; ++y) {
        odb::dbRow::create(block_,
                           ("row_" + std::to_string(y)).c_str(),
                           site,
                           0,
                           y * site->getHeight(),
                           odb::dbOrientType::R0,
                           odb::dbRowDir::HORIZONTAL,
                           200,
                           site->getWidth());
      }
    }
    if (hierarchical) {
      db_network_->setBlock(block_);
      sta_->postReadDef(block_);
    }
    return {
        .clk = makePortNet("clk", odb::dbIoType::INPUT, 0, 0),
        .in_x = makePortNet("in_x", odb::dbIoType::INPUT, 1000, 1000),
        .in_a = makePortNet("in_a", odb::dbIoType::INPUT, 1000, 3000),
        .in_b = makePortNet("in_b", odb::dbIoType::INPUT, 1000, 5000),
        .in_c = makePortNet("in_c", odb::dbIoType::INPUT, 1000, 7000),
        .out_q = makePortNet("out_q", odb::dbIoType::OUTPUT, 28000, 4000),
        .n1 = odb::dbNet::create(block_, hierarchical ? "u_sub/n1" : "n1"),
        .n2 = odb::dbNet::create(block_, hierarchical ? "u_sub/n2" : "n2"),
        .n_out = odb::dbNet::create(block_, "n_out"),
    };
  }

  void refreshTiming(const bool placement_parasitics = false)
  {
    sta_->ensureGraph();
    sta_->ensureLevelized();
    if (placement_parasitics) {
      ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
    } else {
      ep_.estimateWireParasitics();
    }
  }

  void addSideLoadReg(odb::dbNet* data_net,
                      const bool placement_parasitics = false)
  {
    odb::dbNet* side_q
        = makePortNet("side_q", odb::dbIoType::OUTPUT, 28000, 1000);
    addGate("reg_side",
            "DFF_X1",
            24000,
            1000,
            {{"D", data_net}, {"CK", block_->findNet("clk")}, {"Q", side_q}});
    refreshTiming(placement_parasitics);
  }

  ConeDesign finishDesign(const ConeNets& s,
                          const double period_ns,
                          const double late_delay_ns,
                          odb::dbNet* extra_in = nullptr)
  {
    if (block_->findInst("reg_out") == nullptr) {
      addGate("reg_out",
              "DFF_X1",
              24000,
              4000,
              {{"D", s.n_out}, {"CK", s.clk}, {"Q", s.out_q}});
    }
    sta_->postReadDef(block_);
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->findPin("clk"));
    const float period = ns(period_ns);
    sta_->makeClock("clk",
                    clk_pins,
                    /*add_to_pins=*/false,
                    period,
                    {0, period / 2},
                    /*comment=*/"",
                    sta_->cmdMode());
    sta::Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");

    std::vector<std::pair<const char*, double>> delays = {
        {"in_x", late_delay_ns},
        {"in_a", 0.05},
        {"in_b", 0.05},
        {"in_c", 0.05},
    };
    if (extra_in != nullptr) {
      delays.emplace_back(extra_in->getConstName(), 0.05);
    }
    for (const auto& [port_name, delay_ns] : delays) {
      sta::Pin* pin = db_network_->findPin(port_name);
      EXPECT_NE(pin, nullptr);
      sta_->setInputDelay(pin,
                          sta::RiseFallBoth::riseFall(),
                          clk,
                          sta::RiseFall::rise(),
                          /*ref_pin=*/nullptr,
                          /*source_latency_included=*/false,
                          /*network_latency_included=*/false,
                          sta::MinMaxAll::max(),
                          /*add=*/false,
                          ns(delay_ns),
                          sta_->cmdMode()->sdc());
    }
    sta_->ensureGraph();
    sta_->ensureLevelized();
    resizer_.initBlock();
    ep_.setHWireSignalRC(db_->getTech(), sta_->cmdScene(), 1.0e6, 1.0e-10);
    ep_.setVWireSignalRC(db_->getTech(), sta_->cmdScene(), 1.0e6, 1.0e-10);
    ep_.estimateWireParasitics();

    std::vector<sta::Net*> inputs = {
        db_network_->dbToSta(s.in_x),
        db_network_->dbToSta(s.in_a),
        db_network_->dbToSta(s.in_b),
        db_network_->dbToSta(s.in_c),
    };
    if (extra_in != nullptr) {
      inputs.push_back(db_network_->dbToSta(extra_in));
    }
    return {
        .inputs = std::move(inputs),
        .n_out = db_network_->dbToSta(s.n_out),
    };
  }

  ConeDesign buildLateXorCone(const bool trailing_inv = false)
  {
    const ConeNets s = createBaseBlockAndNets();
    odb::dbNet* g3_out
        = trailing_inv ? odb::dbNet::create(block_, "n3") : s.n_out;
    addGate("g1",
            "NAND2_X1",
            5000,
            2000,
            {{"A1", s.in_x}, {"A2", s.in_a}, {"ZN", s.n1}});
    addGate("g2",
            "XOR2_X1",
            10000,
            4000,
            {{"A", s.n1}, {"B", s.in_b}, {"Z", s.n2}});
    addGate("g3",
            "XOR2_X1",
            15000,
            4000,
            {{"A", s.n2}, {"B", s.in_c}, {"Z", g3_out}});
    if (trailing_inv) {
      addGate("g4", "INV_X1", 19000, 4000, {{"A", g3_out}, {"ZN", s.n_out}});
    }
    return finishDesign(s, trailing_inv ? 0.68 : 0.65, 0.60);
  }

  uint32_t truthTable(const ConeDesign& design, sta::Net* out = nullptr) const
  {
    return simulateCombinationalTruthTable(
        db_network_, design.inputs, out != nullptr ? out : design.n_out);
  }

  Target prepareManualTarget(sta::Pin* driver_pin)
  {
    resizer_.runRepairSetupPreamble();
    sta_->findRequireds();
    resizer_.ensureShannonCellIndex();
    Target target;
    target.driver_pin = driver_pin;
    EXPECT_NE(target.driver_pin, nullptr);
    return target;
  }

  Target prepareManualTarget(const char* pin_name)
  {
    return prepareManualTarget(db_network_->findPin(pin_name));
  }

  void runShannonRepairSetup(const char* phases,
                             const bool skip_shannon_mux = false,
                             const int max_passes = 10)
  {
    resizer_.repairSetup(/*setup_margin=*/0.0,
                         /*repair_tns_end_percent=*/1.0,
                         max_passes,
                         /*max_iterations=*/max_passes,
                         /*max_repairs_per_pass=*/1,
                         /*match_cell_footprint=*/false,
                         /*verbose=*/false,
                         resizer_.parseMoveSequence("shannon_mux"),
                         phases,
                         /*path_group=*/"",
                         /*skip_pin_swap=*/true,
                         /*skip_gate_cloning=*/true,
                         /*skip_size_down_fanout=*/true,
                         /*skip_buffering=*/true,
                         /*skip_buffer_removal=*/true,
                         /*skip_buffer_to_inverters=*/true,
                         skip_shannon_mux,
                         /*skip_last_gasp=*/true,
                         /*skip_vt_swap=*/true,
                         /*skip_crit_vt_swap=*/true);
  }

  void verifyRepairSetup(const ConeDesign& design,
                         const char* phases,
                         const bool expect_mux)
  {
    const uint32_t tt_before = truthTable(design);
    const float wns_before = worstSetupSlack();
    ASSERT_LT(wns_before, 0.0f);

    runShannonRepairSetup(phases);

    EXPECT_EQ(hasMux2Instance(), expect_mux);
    EXPECT_GT(worstSetupSlack(), wns_before);
    EXPECT_EQ(truthTable(design), tt_before);
  }

  void expectConesExcludeNet(
      const std::vector<std::shared_ptr<const ShannonConeSnapshot>>& cones,
      odb::dbNet* forbidden_net)
  {
    sta::Net* sta_net = db_network_->dbToSta(forbidden_net);
    for (const auto& snap : cones) {
      EXPECT_NE(snap->late_input.net, sta_net);
      for (const ShannonConeGate& cone_gate : snap->gates) {
        EXPECT_NE(cone_gate.out_net, sta_net);
      }
    }
  }

  float worstSetupSlack()
  {
    sta::Slack worst = 0.0;
    sta::Vertex* worst_v = nullptr;
    sta_->worstSlack(sta::MinMax::max(), worst, worst_v);
    return sta::delayAsFloat(worst);
  }

  bool hasMux2Instance() const
  {
    return std::ranges::any_of(block_->getInsts(), [](odb::dbInst* inst) {
      return inst->getMaster()->getName().find("MUX2") != std::string::npos;
    });
  }
};

}  // namespace

TEST_F(ShannonMuxTest, CellIndexBuildsMuxAndTruthTables)
{
  buildLateXorCone();
  resizer_.ensureShannonCellIndex();
  const ShannonCellIndex& index = resizer_.shannonCellIndex();

  ASSERT_TRUE(index.isBuilt());
  EXPECT_FALSE(index.muxCells().empty());

  const std::vector<std::pair<int, uint16_t>> queries = {
      {1, 0b01u},    // INV
      {2, 0b1000u},  // AND2
      {2, 0b0111u},  // NAND2
      {2, 0b1110u},  // OR2
      {2, 0b0001u},  // NOR2
      {2, 0b0110u},  // XOR2
  };
  for (const auto& [arity, tt] : queries) {
    auto match = index.findCell(arity, tt, 0.0f);
    ASSERT_TRUE(match.has_value());
    auto eval_tt = ShannonCellIndex::evaluatePortFunction(
        match->out_port, std::span(match->input_ports).first(arity));
    ASSERT_TRUE(eval_tt.has_value());
    EXPECT_EQ(*eval_tt, tt);

    auto compact
        = index.findCell(arity, tt, 0.0f, /*prefer_smallest_area=*/true);
    ASSERT_TRUE(compact.has_value());
    EXPECT_LE(compact->cell->area(), match->cell->area());
  }

  // Verify 4-input canonicalization visits all 24 permutations.
  std::array<uint8_t, kMaxIndexedTruthTableInputs> perm{};
  EXPECT_EQ(ShannonCellIndex::canonicalizeTruthTable(4, 0x0004u, perm),
            0x0002u);
  EXPECT_EQ(perm, (std::array<uint8_t, 4>{1, 0, 2, 3}));
  EXPECT_EQ(ShannonCellIndex::canonicalizeTruthTable(4, 0x0014u, perm),
            0x0006u);
  EXPECT_EQ(perm, (std::array<uint8_t, 4>{1, 2, 0, 3}));
}

TEST_F(ShannonMuxTest, SerialShannonExpansionImprovesWnsAndPreservesFunction)
{
  verifyRepairSetup(buildLateXorCone(), "LEGACY", /*expect_mux=*/true);
}

TEST_F(ShannonMuxTest,
       ParallelEvalShannonExpansionImprovesWnsAndPreservesFunction)
{
  verifyRepairSetup(buildLateXorCone(), "PARALLEL_EVAL", /*expect_mux=*/true);
}

TEST_F(ShannonMuxTest, DegenerateConstantCofactorAvoidsMuxAndPreservesFunction)
{
  // F(X=0) = 0, F(X=1) = A & B & C -> collapses to AND2(X, A&B&C), no MUX2.
  const ConeNets s = createBaseBlockAndNets();
  addGate("g1",
          "AND2_X1",
          5000,
          2000,
          {{"A1", s.in_x}, {"A2", s.in_a}, {"ZN", s.n1}});
  addGate("g2",
          "AND2_X1",
          10000,
          4000,
          {{"A1", s.n1}, {"A2", s.in_b}, {"ZN", s.n2}});
  addGate("g3",
          "AND2_X1",
          15000,
          4000,
          {{"A1", s.n2}, {"A2", s.in_c}, {"ZN", s.n_out}});
  verifyRepairSetup(
      finishDesign(s, 0.58, 0.55), "PARALLEL_EVAL", /*expect_mux=*/false);
}

TEST_F(ShannonMuxTest, FiveInputConeGateCofactorsAndPreservesFunction)
{
  // 5-input AOI221 driven by late signal in_x on B1 cofactors to <= 4 inputs
  // (AOI21 for X=0, AOI211 for X=1) and preserves all 32 truth-table rows.
  const ConeNets s = createBaseBlockAndNets();
  odb::dbNet* in_d = makePortNet("in_d", odb::dbIoType::INPUT, 1000, 9000);
  addGate("g1",
          "AOI221_X1",
          5000,
          2000,
          {
              {"A", s.in_a},
              {"B1", s.in_x},
              {"B2", s.in_b},
              {"C1", s.in_c},
              {"C2", in_d},
              {"ZN", s.n1},
          });
  addGate(
      "g2", "XOR2_X1", 10000, 4000, {{"A", s.n1}, {"B", s.in_b}, {"Z", s.n2}});
  addGate("g3",
          "XOR2_X1",
          15000,
          4000,
          {{"A", s.n2}, {"B", s.in_c}, {"Z", s.n_out}});
  verifyRepairSetup(
      finishDesign(s, 0.72, 0.62, in_d), "PARALLEL_EVAL", /*expect_mux=*/true);
}

TEST_F(ShannonMuxTest, EcoJournalRollbackRestoresOriginalNetlist)
{
  const ConeDesign design = buildLateXorCone();
  const uint32_t tt_before = truthTable(design);
  const size_t insts_before = block_->getInsts().size();

  const Target target = prepareManualTarget("g3/Z");
  const auto cones = extractShannonCones(resizer_, target);
  ASSERT_FALSE(cones.empty());
  const auto plan
      = planShannonExpansion(*cones.front(), resizer_.shannonCellIndex());
  ASSERT_TRUE(plan.has_value());

  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(applyShannonPlan(resizer_, *cones.front(), *plan).accepted);
  EXPECT_TRUE(hasMux2Instance());

  odb::dbDatabase::undoEco(block_);
  EXPECT_FALSE(hasMux2Instance());
  EXPECT_EQ(block_->getInsts().size(), insts_before);
  EXPECT_EQ(truthTable(design), tt_before);
}

TEST_F(ShannonMuxTest, InverterRootAndNetTimingCacheWorkCorrectly)
{
  const ConeDesign design = buildLateXorCone(/*trailing_inv=*/true);
  const Target target = prepareManualTarget("g4/ZN");

  ShannonNetTimingCache cache;
  const auto cones1
      = extractShannonCones(resizer_, target, {.net_cache = &cache});
  ASSERT_FALSE(cones1.empty());
  EXPECT_FALSE(cache.loads_by_net.empty());
  const auto cones2
      = extractShannonCones(resizer_, target, {.net_cache = &cache});
  ASSERT_EQ(cones1.size(), cones2.size());
  EXPECT_FLOAT_EQ(cones1.front()->late_input.arrival,
                  cones2.front()->late_input.arrival);

  verifyRepairSetup(design, "PARALLEL_EVAL", /*expect_mux=*/true);
}

TEST_F(ShannonMuxTest, RootEligibilityBuildsIndexLazilyAndKeptGateStaysSideLoad)
{
  const ConeDesign design = buildLateXorCone();
  odb::dbNet* n1 = block_->findNet("n1");
  addSideLoadReg(n1);

  resizer_.runRepairSetupPreamble();
  sta_->findRequireds();

  // Verify isShannonRootEligible works without prior startPhase() / build.
  sta::Pin* root_pin = db_network_->findPin("g3/Z");
  ASSERT_NE(root_pin, nullptr);
  ASSERT_TRUE(isShannonRootEligible(resizer_, db_network_->instance(root_pin)));

  Target target;
  target.driver_pin = root_pin;
  const auto cones = extractShannonCones(resizer_, target);
  const auto it = std::ranges::find_if(cones, [&](const auto& s) {
    return s->late_input.net == design.inputs.front();
  });
  ASSERT_NE(it, cones.end());
  const ShannonConeSnapshot& snap = **it;
  const sta::Pin* g1_a1 = db_network_->findPin("g1/A1");
  ASSERT_NE(snap.late_input.loads, nullptr);
  EXPECT_TRUE(std::ranges::any_of(
      snap.late_input.loads->side_loads,
      [&](const SideLoad& load) { return load.pin == g1_a1; }));
  EXPECT_EQ(std::ranges::find(snap.deleted_input_pins, g1_a1),
            snap.deleted_input_pins.end());

  // g1 drives external load reg_side/D so it stays live and preserves n1.
  sta::Instance* g1_sta = db_network_->dbToSta(block_->findInst("g1"));
  const auto g1_it = std::ranges::find_if(
      snap.gates, [&](const ShannonConeGate& cg) { return cg.inst == g1_sta; });
  ASSERT_NE(g1_it, snap.gates.end());
  EXPECT_FALSE(g1_it->will_delete);

  const uint32_t out_tt_before = truthTable(design);
  const uint32_t n1_tt_before = truthTable(design, db_network_->dbToSta(n1));
  const auto plan = planShannonExpansion(snap, resizer_.shannonCellIndex());
  ASSERT_TRUE(plan.has_value());
  ASSERT_TRUE(applyShannonPlan(resizer_, snap, *plan).accepted);
  EXPECT_NE(block_->findInst("g1"), nullptr);
  EXPECT_NE(block_->findNet("n1"), nullptr);
  EXPECT_EQ(truthTable(design), out_tt_before);
  EXPECT_EQ(truthTable(design, db_network_->dbToSta(n1)), n1_tt_before);
}

TEST_F(ShannonMuxTest, RespectsDontTouchFixedAndSkipFlag)
{
  buildLateXorCone();
  resizer_.runRepairSetupPreamble();
  sta_->findRequireds();

  odb::dbInst* g3 = block_->findInst("g3");
  sta::Instance* g3_sta = db_network_->dbToSta(g3);
  EXPECT_TRUE(isShannonRootEligible(resizer_, g3_sta));

  g3->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  EXPECT_FALSE(isShannonRootEligible(resizer_, g3_sta));
  g3->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  g3->setDoNotTouch(true);
  EXPECT_FALSE(isShannonRootEligible(resizer_, g3_sta));
  g3->setDoNotTouch(false);

  for (const char* phases : {"LEGACY", "PARALLEL_EVAL"}) {
    runShannonRepairSetup(phases, /*skip_shannon_mux=*/true, /*max_passes=*/5);
    EXPECT_FALSE(hasMux2Instance()) << "phases=" << phases;
  }
}

TEST_F(ShannonMuxTest, DontUseInvalidatesIndexAndSkipsUnavailableMux)
{
  const ConeDesign design = buildLateXorCone();
  resizer_.ensureShannonCellIndex();
  ASSERT_FALSE(resizer_.shannonCellIndex().muxCells().empty());

  std::vector<sta::LibertyCell*> mux_cells;
  for (const auto* list : {
           &resizer_.shannonCellIndex().muxCells(),
           &resizer_.shannonCellIndex().invMuxCells(),
       }) {
    for (const ShannonMuxCell& mux : *list) {
      mux_cells.push_back(mux.cell);
    }
  }
  for (sta::LibertyCell* mux_cell : mux_cells) {
    resizer_.setDontUse(mux_cell, true);
  }
  EXPECT_FALSE(resizer_.shannonCellIndex().isBuilt());
  resizer_.ensureShannonCellIndex();
  EXPECT_TRUE(resizer_.shannonCellIndex().muxCells().empty());
  EXPECT_TRUE(resizer_.shannonCellIndex().invMuxCells().empty());

  // Nangate45 lacks non-inverting AO22, so planning cleanly returns nullopt.
  const Target target = prepareManualTarget("g3/Z");
  const auto cones = extractShannonCones(resizer_, target);
  ASSERT_FALSE(cones.empty());
  EXPECT_FALSE(
      selectBestShannonPlan(cones, resizer_.shannonCellIndex()).has_value());

  resizer_.resetDontUse();
  EXPECT_FALSE(resizer_.shannonCellIndex().isBuilt());
  verifyRepairSetup(design, "PARALLEL_EVAL", /*expect_mux=*/true);
}

TEST_F(ShannonMuxTest, MtGeneratorWorkerIsolationAreaAndImpact)
{
  buildLateXorCone();
  Target target = prepareManualTarget("g3/Z");
  const sta::Path* drvr_path = sta_->vertexWorstSlackPath(
      resizer_.graph()->pinDrvrVertex(target.driver_pin), sta::MinMax::max());
  ASSERT_NE(drvr_path, nullptr);
  target.views = kPathDriverView;
  target.endpoint_path = drvr_path;
  target.driver_path = drvr_path;
  target.path_index = 0;

  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  ShannonMuxGenerator serial_generator({
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  });
  const auto serial_cands = serial_generator.generate(target);
  ASSERT_EQ(serial_cands.size(), 1u);
  // Regression guard: candidate->target() must bind to caller's Target, not a
  // stack-local copy inside generate().
  EXPECT_EQ(&serial_cands.front()->target(), &target);

  ShannonMuxMtGenerator generator({
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  });
  generator.startPhase(/*worker_count=*/1);
  ASSERT_TRUE(generator.isApplicable(target));
  generator.prepareInputs(target);
  ASSERT_FALSE(target.shannon_mux_inputs.empty());

  const auto cands = generator.generate(target);
  ASSERT_EQ(cands.size(), 1u);

  // Worker-thread isolation: generate() reads only target.shannon_mux_inputs
  // and the immutable cell index without touching STA or OpenDB.
  Target bare;
  bare.shannon_mux_inputs = target.shannon_mux_inputs;
  const auto bare_cands = generator.generate(bare);
  ASSERT_EQ(bare_cands.size(), 1u);
  EXPECT_FLOAT_EQ(bare_cands.front()->estimate().score,
                  cands.front()->estimate().score);

  const MoveImpact impact = cands.front()->impact();
  EXPECT_TRUE(impact.complete);
  const auto expect_contains = [](const auto& vec, const auto* elem) {
    EXPECT_NE(std::ranges::find(vec, elem), vec.end());
  };
  expect_contains(impact.write_instances, db_network_->findInstance("g3"));
  expect_contains(impact.reconnect_instances, db_network_->findInstance("g3"));
  expect_contains(impact.write_nets,
                  db_network_->dbToSta(block_->findNet("in_x")));
  expect_contains(impact.write_nets,
                  db_network_->dbToSta(block_->findNet("n_out")));

  ASSERT_TRUE(cands.front()->apply().accepted);
  const double incremental_area = resizer_.designArea();
  EXPECT_GT(incremental_area, 0.0);
  EXPECT_NEAR(incremental_area, resizer_.computeDesignArea(), 1e-16);
  generator.finishPhase();
}

TEST_F(ShannonMuxTest, RejectsMultiDriverConeNets)
{
  buildLateXorCone();
  odb::dbNet* n1 = block_->findNet("n1");
  addGate("co_drvr",
          "INV_X1",
          6000,
          1000,
          {{"A", block_->findNet("in_a")}, {"ZN", n1}});
  refreshTiming();
  expectConesExcludeNet(
      extractShannonCones(resizer_, prepareManualTarget("g3/Z")), n1);
}

TEST_F(ShannonMuxTest,
       RejectsBuffersClockCellsSpecialNetsAndInvalidatesOnPostReadDb)
{
  buildLateXorCone();
  resizer_.ensureShannonCellIndex();
  const ShannonCellIndex& index = resizer_.shannonCellIndex();

  // Clock buffers remain readable in cell info for existing cones, but must
  // never be indexed for synthesis (even when all regular buffers are
  // dont_use).
  sta::LibertyCell* clkbuf = db_network_->findLibertyCell("CLKBUF_X1");
  ASSERT_NE(clkbuf, nullptr);
  EXPECT_NE(index.findCellInfo(clkbuf), nullptr);
  for (const bool smallest : {false, true}) {
    const auto buf_match = index.findCell(1, 0b10u, 0.0f, smallest);
    ASSERT_TRUE(buf_match.has_value());
    EXPECT_NE(resizer_.getBufferUse(buf_match->cell), BufferUse::CLOCK);
  }
  for (const char* buf_name :
       {"BUF_X1", "BUF_X2", "BUF_X4", "BUF_X8", "BUF_X16", "BUF_X32"}) {
    if (sta::LibertyCell* buf_cell = db_network_->findLibertyCell(buf_name)) {
      resizer_.setDontUse(buf_cell, true);
    }
  }
  resizer_.ensureShannonCellIndex();
  EXPECT_FALSE(
      resizer_.shannonCellIndex().findCell(1, 0b10u, 0.0f).has_value());
  resizer_.resetDontUse();
  resizer_.ensureShannonCellIndex();

  // Buffers are ineligible as roots and excluded from extracted cones.
  odb::dbNet* n_buf = odb::dbNet::create(block_, "n_buf");
  odb::dbInst* buf = addGate("b_mid",
                             "BUF_X1",
                             8000,
                             3000,
                             {{"A", block_->findNet("in_a")}, {"Z", n_buf}});
  odb::dbInst* g1 = block_->findInst("g1");
  g1->findITerm("A2")->disconnect();
  g1->findITerm("A2")->connect(n_buf);
  refreshTiming();

  EXPECT_FALSE(isShannonRootEligible(resizer_, db_network_->dbToSta(buf)));
  const Target target = prepareManualTarget("g3/Z");
  const auto cones = extractShannonCones(resizer_, target);
  EXPECT_FALSE(cones.empty());
  expectConesExcludeNet(cones, n_buf);

  odb::dbNet* n1 = block_->findNet("n1");
  n1->setSpecial();
  expectConesExcludeNet(extractShannonCones(resizer_, target), n1);
}

TEST_F(ShannonMuxTest, SetupMarginPenalizesSideSlackLossAndErasesParasitics)
{
  buildLateXorCone();
  sta::Port* in_a_port = db_network_->findPort(
      db_network_->cell(db_network_->topInstance()), "in_a");
  ASSERT_NE(in_a_port, nullptr);
  sta_->setDriveResistance(in_a_port,
                           sta::RiseFallBoth::riseFall(),
                           sta::MinMaxAll::all(),
                           1000.0f,
                           sta_->cmdMode()->sdc());
  addSideLoadReg(block_->findNet("in_a"), /*placement_parasitics=*/true);

  Target target = prepareManualTarget("g3/Z");
  // Populate estimator_context with default slack_margin=0 to pin that
  // PARALLEL_EVAL does not clobber options.slack_margin.
  target.estimator_context.emplace();
  target.estimator_context->side_slack_floor = -ns(1.0);
  const auto plan_zero = selectBestShannonPlan(
      extractShannonCones(resizer_, target, {.slack_margin = 0.0f}),
      resizer_.shannonCellIndex());
  const auto plan_margin = selectBestShannonPlan(
      extractShannonCones(resizer_, target, {.slack_margin = ns(1.05)}),
      resizer_.shannonCellIndex());
  ASSERT_TRUE(plan_zero.has_value());
  ASSERT_TRUE(plan_margin.has_value());
  EXPECT_EQ(plan_zero->plan.estimate.side_loss, 0.0f);
  EXPECT_GT(plan_margin->plan.estimate.side_loss, 0.0f);

  // Verify applyShannonPlan erases stale parasitic networks on modified nets
  // even when haveEstimatedParasitics() is false (external SPEF), preventing
  // Prima/CCS from reading a driver-less ParasiticNetwork on reused root_net.
  resizer_.estimateParasitics()->setParasiticsSrc(est::ParasiticsSrc::kNone);
  ASSERT_FALSE(resizer_.estimateParasitics()->haveEstimatedParasitics());
  sta::Parasitics* parasitics
      = sta_->cmdScene()->parasitics(sta::MinMax::max());
  ASSERT_NE(parasitics, nullptr);
  const auto populate_network = [&](const sta::Net* net, const sta::Pin* pin) {
    sta::Parasitic* pnet = parasitics->makeParasiticNetwork(net, false);
    parasitics->makeResistor(
        pnet,
        1,
        10.0f,
        parasitics->ensureParasiticNode(pnet, pin, db_network_),
        parasitics->ensureParasiticNode(pnet, net, 1, db_network_));
  };
  populate_network(plan_zero->snapshot->rootNet(),
                   plan_zero->snapshot->root_pin);
  populate_network(plan_zero->snapshot->late_input.net,
                   plan_zero->snapshot->late_input.drvrPin());
  ASSERT_NE(parasitics->findParasiticNetwork(plan_zero->snapshot->root_pin),
            nullptr);
  ASSERT_NE(parasitics->findParasiticNetwork(
                plan_zero->snapshot->late_input.drvrPin()),
            nullptr);

  const MoveResult applied
      = applyShannonPlan(resizer_, *plan_zero->snapshot, plan_zero->plan);
  ASSERT_TRUE(applied.accepted);
  sta::Pin* new_root_pin = db_network_->findPin(
      applied.touched_instances.back(), plan_zero->plan.gates.back().out_port);
  ASSERT_NE(new_root_pin, nullptr);
  EXPECT_EQ(parasitics->findParasiticNetwork(new_root_pin), nullptr);
  EXPECT_EQ(parasitics->findParasiticNetwork(
                plan_zero->snapshot->late_input.drvrPin()),
            nullptr);
}

TEST_F(ShannonMuxTest, DegenerateRedundantLateSignalAndSequenceAlias)
{
  EXPECT_EQ(resizer_.parseMoveSequence("shannon"),
            (std::vector<MoveType>{MoveType::kShannonMux}));

  // F(X, A, B, C) = (A | (X & A)) & B = A & B (X is redundant: Case 1).
  const ConeNets s = createBaseBlockAndNets();
  addGate("g1",
          "AND2_X1",
          8000,
          2000,
          {{"A1", s.in_x}, {"A2", s.in_a}, {"ZN", s.n1}});
  addGate("g2",
          "OR2_X1",
          14000,
          3000,
          {{"A1", s.n1}, {"A2", s.in_a}, {"ZN", s.n2}});
  addGate("g3",
          "AND2_X1",
          20000,
          4000,
          {{"A1", s.n2}, {"A2", s.in_b}, {"ZN", s.n_out}});
  verifyRepairSetup(
      finishDesign(s, 0.80, 0.68), "PARALLEL_EVAL", /*expect_mux=*/false);
}

TEST_F(ShannonMuxTest, HierarchicalSubmoduleRewriteAndUndoEco)
{
  const ConeNets s = createBaseBlockAndNets(/*hierarchical=*/true);
  odb::dbModule* top_mod = block_->getTopModule();
  odb::dbModule* sub_mod = odb::dbModule::create(block_, "SUB");
  odb::dbModInst* u_sub = odb::dbModInst::create(top_mod, sub_mod, "u_sub");

  const auto wire_port
      = [&](const char* name, const odb::dbIoType& io_type) -> odb::dbModNet* {
    odb::dbModBTerm* bterm = odb::dbModBTerm::create(sub_mod, name);
    bterm->setIoType(io_type);
    odb::dbModNet* sub_mnet = odb::dbModNet::create(sub_mod, name);
    bterm->connect(sub_mnet);
    odb::dbModITerm* iterm = odb::dbModITerm::create(u_sub, name, bterm);
    odb::dbModNet* top_mnet = odb::dbModNet::create(top_mod, name);
    iterm->connect(top_mnet);
    if (odb::dbBTerm* top_bt = block_->findBTerm(name)) {
      top_bt->connect(top_mnet);
    }
    return sub_mnet;
  };
  const auto add_sub_gate
      = [&](const char* name,
            const char* master,
            const int x,
            const int y,
            std::initializer_list<
                std::tuple<const char*, odb::dbNet*, odb::dbModNet*>> pins) {
          odb::dbInst* inst = addGate(name, master, x, y, {}, sub_mod);
          for (const auto& [pin, net, mnet] : pins) {
            inst->findITerm(pin)->connect(net, mnet);
          }
          return inst;
        };

  odb::dbModNet* mx = wire_port("in_x", odb::dbIoType::INPUT);
  odb::dbModNet* ma = wire_port("in_a", odb::dbIoType::INPUT);
  odb::dbModNet* mb = wire_port("in_b", odb::dbIoType::INPUT);
  odb::dbModNet* mc = wire_port("in_c", odb::dbIoType::INPUT);
  odb::dbModNet* mout = wire_port("n_out", odb::dbIoType::OUTPUT);
  odb::dbModNet* mn1 = odb::dbModNet::create(sub_mod, "n1");
  odb::dbModNet* mn2 = odb::dbModNet::create(sub_mod, "n2");

  add_sub_gate("g1",
               "NAND2_X1",
               8000,
               2000,
               {{"A1", s.in_x, mx}, {"A2", s.in_a, ma}, {"ZN", s.n1, mn1}});
  add_sub_gate("g2",
               "NOR2_X1",
               14000,
               3000,
               {{"A1", s.n1, mn1}, {"A2", s.in_b, mb}, {"ZN", s.n2, mn2}});
  odb::dbInst* g3 = add_sub_gate(
      "g3",
      "XOR2_X1",
      20000,
      4000,
      {{"A", s.n2, mn2}, {"B", s.in_c, mc}, {"Z", s.n_out, mout}});

  odb::dbInst* reg_out = addGate("reg_out", "DFF_X1", 26000, 4000, {});
  reg_out->findITerm("D")->connect(s.n_out, top_mod->getModNet("n_out"));
  const std::vector<std::tuple<const char*, const char*, odb::dbNet*>>
      top_reg_pins = {
          {"CK", "clk", s.clk},
          {"Q", "out_q", s.out_q},
  };
  for (const auto& [pin, port, net] : top_reg_pins) {
    odb::dbModNet* top_mnet = odb::dbModNet::create(top_mod, port);
    block_->findBTerm(port)->connect(top_mnet);
    reg_out->findITerm(pin)->connect(net, top_mnet);
  }

  const ConeDesign design = finishDesign(s, 0.80, 0.65);
  const uint32_t tt_before = truthTable(design);
  const size_t sub_insts_before = sub_mod->getInsts().size();

  const Target target = prepareManualTarget(
      db_network_->findPin(db_network_->dbToSta(g3), "Z"));
  const auto plan = selectBestShannonPlan(extractShannonCones(resizer_, target),
                                          resizer_.shannonCellIndex());
  ASSERT_TRUE(plan.has_value());

  odb::dbDatabase::beginEco(block_);
  const MoveResult applied
      = applyShannonPlan(resizer_, *plan->snapshot, plan->plan);
  ASSERT_TRUE(applied.accepted);
  EXPECT_TRUE(hasMux2Instance());
  for (sta::Instance* inst : applied.touched_instances) {
    EXPECT_EQ(db_network_->staToDb(inst)->getModule(), sub_mod);
  }
  for (odb::dbModNet* in_mnet : {mx, ma, mb, mc}) {
    EXPECT_FALSE(in_mnet->getITerms().empty());
  }
  EXPECT_EQ(sub_mod->getModNet("n1"), nullptr);
  EXPECT_EQ(sub_mod->getModNet("n2"), nullptr);
  ASSERT_NE(sub_mod->getModNet("n_out"), nullptr);
  EXPECT_EQ(sub_mod->getModNet("n_out")->getITerms().size(), 1u);
  EXPECT_EQ(truthTable(design), tt_before);

  odb::dbDatabase::undoEco(block_);
  EXPECT_FALSE(hasMux2Instance());
  EXPECT_EQ(sub_mod->getInsts().size(), sub_insts_before);
  EXPECT_NE(sub_mod->getModNet("n1"), nullptr);
  EXPECT_NE(sub_mod->getModNet("n2"), nullptr);
  EXPECT_EQ(truthTable(design), tt_before);
}

TEST_F(ShannonMuxTest, MultiSiteRowsFilterIndexAndColdExtractionWorks)
{
  buildLateXorCone();
  addSideLoadReg(block_->findNet("in_a"), /*placement_parasitics=*/true);

  // Cold extraction without calling sta_->findRequireds() first exercises the
  // fallback findRequired(root_vertex) + single-epoch findRequireds() path.
  resizer_.runRepairSetupPreamble();
  Target target;
  target.driver_pin = db_network_->findPin("g3/Z");
  ASSERT_NE(target.driver_pin, nullptr);

  ShannonNetTimingCache cache;
  const auto cones
      = extractShannonCones(resizer_, target, {.net_cache = &cache});
  ASSERT_FALSE(cones.empty());
  EXPECT_TRUE(cache.requireds_ensured);
  EXPECT_TRUE(cache.design_max_cap.has_value());

  // Replacing floorplan rows with an unrelated site triggers index rebuild and
  // excludes cells on other sites from synthesis while preserving cell info.
  ASSERT_FALSE(resizer_.shannonCellIndex().muxCells().empty());
  while (!block_->getRows().empty()) {
    odb::dbRow::destroy(*block_->getRows().begin());
  }
  odb::dbSite* alt_site = odb::dbSite::create(lib_, "alt_test_site");
  alt_site->setClass(odb::dbSiteClass::CORE);
  alt_site->setWidth(1000);
  alt_site->setHeight(1000);
  odb::dbRow::create(block_,
                     "alt_row",
                     alt_site,
                     0,
                     0,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     10,
                     1000);
  resizer_.ensureShannonCellIndex();
  EXPECT_TRUE(resizer_.shannonCellIndex().muxCells().empty());
  EXPECT_TRUE(resizer_.shannonCellIndex().invMuxCells().empty());
  EXPECT_NE(resizer_.shannonCellIndex().findCellInfo(
                db_network_->findLibertyCell("AND2_X1")),
            nullptr);
  EXPECT_FALSE(resizer_.shannonCellIndex().findCell(2, 0b1000u).has_value());
}

TEST_F(ShannonMuxTest, TransparentLatchStopsDataPathBacktrack)
{
  const ConeNets s = createBaseBlockAndNets();
  odb::dbNet* latch_q = odb::dbNet::create(block_, "latch_q");
  // Insert an active-high transparent latch on the late signal path before g1.
  addGate("lat_x",
          "DLH_X1",
          4000,
          1000,
          {{"D", s.in_x}, {"G", s.clk}, {"Q", latch_q}});
  addGate("g1",
          "XOR2_X1",
          8000,
          2000,
          {{"A", latch_q}, {"B", s.in_a}, {"Z", s.n1}});
  addGate("g2",
          "NAND2_X1",
          14000,
          3000,
          {{"A1", s.n1}, {"A2", s.in_b}, {"ZN", s.n2}});
  addGate("g3",
          "XOR2_X1",
          20000,
          4000,
          {{"A", s.n2}, {"B", s.in_c}, {"Z", s.n_out}});
  finishDesign(s, 0.80, 0.65);

  // `in_x` sits behind the transparent latch D->Q arc and must never be
  // selected as a late_net across the latch boundary.
  const auto cones = extractShannonCones(resizer_, prepareManualTarget("g3/Z"));
  EXPECT_FALSE(cones.empty());
  expectConesExcludeNet(cones, s.in_x);
  EXPECT_TRUE(std::ranges::any_of(cones, [&](const auto& snap) {
    return snap->late_input.net == db_network_->dbToSta(latch_q);
  }));
}

}  // namespace rsz
