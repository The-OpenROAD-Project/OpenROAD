// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "DecomposeCandidate.hh"
#include "DecomposeMtCandidate.hh"
#include "ElectricalLimits.hh"
#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveTracker.hh"
#include "OptimizerTypes.hh"
#include "ParallelEvalState.hh"
#include "RepairSetupContext.hh"
#include "SetupDecomposePolicy.hh"
#include "SetupParallelEvalPolicy.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "decompose/BooleanFunc.hh"
#include "decompose/BoundarySlewWatch.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"
#include "est/EstimateParasitics.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "power/Power.hh"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/ExceptionPath.hh"
#include "sta/FuncExpr.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/PortDirection.hh"
#include "sta/PowerClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/StringUtil.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"
#include "sta/VerilogWriter.hh"
#include "tst/IntegratedFixture.h"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

namespace {

constexpr int kNumPrimaryInputs = 11;
constexpr uint32_t kNumTruthVectors
    = 1U << static_cast<uint32_t>(kNumPrimaryInputs);

const std::vector<const char*>& primaryInputNames()
{
  static const std::vector<const char*> kNames{
      "in_crit",
      "in1",
      "in2",
      "in3",
      "in4",
      "in5",
      "in6",
      "in7",
      "in8",
      "in9",
      "in10",
  };
  return kNames;
}

bool evalGateFunc(const sta::FuncExpr* expr,
                  const sta::Instance* inst,
                  sta::dbNetwork* db_network,
                  const std::unordered_map<const sta::Net*, bool>& net_vals)
{
  if (expr == nullptr) {
    return false;
  }
  switch (expr->op()) {
    case sta::FuncExpr::Op::zero:
      return false;
    case sta::FuncExpr::Op::one:
      return true;
    case sta::FuncExpr::Op::port: {
      const sta::Pin* pin = db_network->findPin(inst, expr->port());
      odb::dbNet* flat_net
          = pin != nullptr ? db_network->flatNet(pin) : nullptr;
      const sta::Net* net
          = flat_net != nullptr ? db_network->dbToSta(flat_net) : nullptr;
      const std::unordered_map<const sta::Net*, bool>::const_iterator it
          = net_vals.find(net);
      return it != net_vals.end() ? it->second : false;
    }
    case sta::FuncExpr::Op::not_:
      return !evalGateFunc(expr->left(), inst, db_network, net_vals);
    case sta::FuncExpr::Op::and_:
      return evalGateFunc(expr->left(), inst, db_network, net_vals)
             && evalGateFunc(expr->right(), inst, db_network, net_vals);
    case sta::FuncExpr::Op::or_:
      return evalGateFunc(expr->left(), inst, db_network, net_vals)
             || evalGateFunc(expr->right(), inst, db_network, net_vals);
    case sta::FuncExpr::Op::xor_:
      return evalGateFunc(expr->left(), inst, db_network, net_vals)
             != evalGateFunc(expr->right(), inst, db_network, net_vals);
  }
  return false;
}

bool ttBit(const std::vector<uint64_t>& tt, const uint32_t vec)
{
  return ((tt[vec >> 6U] >> (vec & 63U)) & 1ULL) != 0ULL;
}

bool truthTableDependsOnInput(const std::vector<uint64_t>& tt,
                              const int input_idx)
{
  const uint32_t bit = 1U << static_cast<uint32_t>(input_idx);
  for (uint32_t v = 0; v < kNumTruthVectors; ++v) {
    if ((v & bit) == 0U && ttBit(tt, v) != ttBit(tt, v | bit)) {
      return true;
    }
  }
  return false;
}

std::vector<DecompPlan> planInstancesWithPool(
    const LogicDecomposer& decomposer,
    const std::vector<sta::Instance*>& insts,
    const float min_gain,
    utl::ThreadPool& pool,
    const bool skew_safe = false,
    const bool allow_supergate = true)
{
  decomposer.setBatchUpstreamCacheEnabled(true);
  std::vector<std::shared_ptr<const DecompMtInput>> prepared;
  prepared.reserve(insts.size());
  for (sta::Instance* inst : insts) {
    prepared.push_back(
        decomposer.prepareInstance(inst, skew_safe, allow_supergate));
  }
  decomposer.setBatchUpstreamCacheEnabled(false);
  return pool.parallelMap(
      prepared, [&](const std::shared_ptr<const DecompMtInput>& item) {
        return item != nullptr ? decomposer.planPrepared(*item, min_gain)
                               : DecompPlan{};
      });
}

}  // namespace

// Reaches the private batch verdict of SetupParallelEvalPolicy.
class ResizerTestPeer
{
 public:
  // Misses an open batch of `records` whose first move carries `watch`.
  static void missBatch(SetupParallelEvalPolicy& policy,
                        const Resizer& resizer,
                        const BoundarySlewWatch& watch,
                        const std::vector<InstanceRecord>& records)
  {
    class TestBoundaryWatch final : public MovePostApplyWatch
    {
     public:
      TestBoundaryWatch(const Resizer& resizer, BoundarySlewWatch w)
          : resizer_(resizer), watch_(std::move(w))
      {
      }
      void recordAppliedResult(const MoveResult&) override {}
      bool active() const override { return watch_.active(); }
      bool violated() const override { return watch_.violated(resizer_); }

     private:
      const Resizer& resizer_;
      BoundarySlewWatch watch_;
    };

    policy.openBatchJournal();
    policy.batch_instances_ = records;
    policy.batch_watches_.push_back({
        .candidate = nullptr,
        .watch = std::make_unique<TestBoundaryWatch>(resizer, watch),
        .victim = records[0],
    });
    policy.settleMissedBatch(static_cast<int>(records.size()),
                             policy.evaluatePostApplyWatches().violated_moves);
  }
  static bool isTabu(SetupParallelEvalPolicy& policy, sta::Instance* inst)
  {
    return policy.tabu_.isTabu(inst);
  }
};

namespace {

class DecomposeTest : public tst::IntegratedFixture
{
 protected:
  DecomposeTest()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  // A Liberty or LEF fixture under rsz/test/cpp/decompose/.
  static std::filesystem::path decomposeFixture(const char* file_name)
  {
    return std::filesystem::path("_main/openroad/rsz/test/cpp/decompose")
           / file_name;
  }

  void createPlacementRows()
  {
    odb::dbSite* site = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site, nullptr);
    const int site_w = site->getWidth();
    const int site_h = site->getHeight();
    const int num_sites = 100000 / site_w;
    const int num_rows = 100000 / site_h;
    for (int r = 0; r < num_rows; ++r) {
      const odb::dbOrientType orient
          = (r % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX;
      const std::string rname = "ROW_" + std::to_string(r);
      odb::dbRow::create(block_,
                         rname.c_str(),
                         site,
                         0,
                         r * site_h,
                         orient,
                         odb::dbRowDir::HORIZONTAL,
                         num_sites,
                         site_w);
    }
  }

  void SetUp() override
  {
    readVerilogAndSetup("TestDecompose_0.v", /*init_default_sdc=*/false);
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
    createPlacementRows();

    odb::dbSite* site = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    const int row_y = site != nullptr ? site->getHeight() * 2 : 2800;
    int x = 1520;
    for (odb::dbInst* inst : block_->getInsts()) {
      inst->setLocation(x, row_y);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      x += 1900;
    }

    sta::Sdc* sdc = sta_->cmdMode()->sdc();
    sta::Pin* clk_pin = db_network_->findPin("clk");
    ASSERT_NE(clk_pin, nullptr);
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(clk_pin);
    const sta::FloatSeq waveform{0.0f, 0.10e-9f};
    sta_->makeClock("clk",
                    clk_pins,
                    /*add_to_pins=*/false,
                    /*period=*/0.20e-9f,
                    waveform,
                    /*comment=*/"",
                    sta_->cmdMode());

    sta::Clock* clk = sdc->findClock("clk");
    ASSERT_NE(clk, nullptr);
    for (const char* port_name : primaryInputNames()) {
      sta::Pin* pin = db_network_->findPin(port_name);
      ASSERT_NE(pin, nullptr);
      sta_->setInputDelay(pin,
                          sta::RiseFallBoth::riseFall(),
                          clk,
                          sta::RiseFall::rise(),
                          nullptr,
                          false,
                          false,
                          sta::MinMaxAll::all(),
                          false,
                          0.02e-9f,
                          sdc);
    }

    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.estimateWireParasitics();
    resizer_.runRepairSetupPreamble();
    sta_->updateTiming(true);
  }

  std::vector<uint64_t> evaluateNetTruthTable(const char* target_net_name
                                              = "n_d") const
  {
    std::vector<const sta::Net*> pi_nets;
    for (const char* name : primaryInputNames()) {
      const sta::Pin* bpin = db_network_->findPin(name);
      odb::dbNet* flat_net
          = bpin != nullptr ? db_network_->flatNet(bpin) : nullptr;
      pi_nets.push_back(flat_net != nullptr ? db_network_->dbToSta(flat_net)
                                            : nullptr);
    }
    odb::dbNet* target_db_net = block_->findNet(target_net_name);
    const sta::Net* target_net = target_db_net != nullptr
                                     ? db_network_->dbToSta(target_db_net)
                                     : nullptr;
    EXPECT_NE(target_net, nullptr);

    std::vector<uint64_t> tt(kNumTruthVectors / 64U, 0ULL);
    for (uint32_t mask = 0; mask < kNumTruthVectors; ++mask) {
      std::unordered_map<const sta::Net*, bool> net_vals;
      for (size_t i = 0; i < pi_nets.size(); ++i) {
        net_vals[pi_nets[i]] = ((mask >> i) & 1U) != 0U;
      }

      bool changed = true;
      for (int iter = 0; changed && iter < 48; ++iter) {
        changed = false;
        for (odb::dbInst* db_inst : block_->getInsts()) {
          const sta::Instance* inst = db_network_->dbToSta(db_inst);
          const sta::LibertyCell* cell = db_network_->libertyCell(inst);
          if (cell == nullptr || cell->isSequential()) {
            continue;
          }
          std::unique_ptr<sta::InstancePinIterator> pit(
              db_network_->pinIterator(inst));
          while (pit->hasNext()) {
            const sta::Pin* pin = pit->next();
            if (!db_network_->direction(pin)->isOutput()) {
              continue;
            }
            const sta::LibertyPort* port = db_network_->libertyPort(pin);
            if (port == nullptr || port->function() == nullptr) {
              continue;
            }
            odb::dbNet* out_db = db_network_->flatNet(pin);
            const sta::Net* out_net
                = out_db != nullptr ? db_network_->dbToSta(out_db) : nullptr;
            const bool val
                = evalGateFunc(port->function(), inst, db_network_, net_vals);
            if (!net_vals.contains(out_net) || net_vals[out_net] != val) {
              net_vals[out_net] = val;
              changed = true;
            }
          }
        }
      }
      if (net_vals[target_net]) {
        tt[mask >> 6U] |= (1ULL << (mask & 63U));
      }
    }
    return tt;
  }

  void expectNoDuplicateFaninNets() const
  {
    for (odb::dbInst* db_inst : block_->getInsts()) {
      const sta::Instance* inst = db_network_->dbToSta(db_inst);
      const sta::LibertyCell* cell = db_network_->libertyCell(inst);
      if (cell == nullptr || cell->isSequential()) {
        continue;
      }
      std::unordered_set<odb::dbNet*> seen_nets;
      for (odb::dbITerm* iterm : db_inst->getITerms()) {
        if (iterm->getSigType().isSupply()
            || iterm->getIoType() != odb::dbIoType::INPUT) {
          continue;
        }
        odb::dbNet* net = iterm->getNet();
        ASSERT_NE(net, nullptr);
        EXPECT_TRUE(seen_nets.insert(net).second)
            << "Duplicate fanin net " << net->getName() << " on "
            << db_inst->getName() << " (" << cell->name() << ")";
      }
    }
  }
};

TEST_F(DecomposeTest, DecomposesSkewedComplexConeAndPreservesTruthTable)
{
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  for (int i = 0; i < kNumPrimaryInputs; ++i) {
    EXPECT_TRUE(truthTableDependsOnInput(orig_tt, i))
        << "Primary input " << primaryInputNames()[i] << " was masked!";
  }
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  const DecompPlan aoi_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  EXPECT_TRUE(aoi_plan.valid());
  EXPECT_GT(aoi_plan.slack_gain, 0.0f);

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 0.0;
  SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  while (!policy.converged()) {
    policy.iterate();
  }
  policy.finish();

  ep_.updateParasitics();
  sta_->findRequireds();
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before + 5.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
}

TEST_F(DecomposeTest, EcoJournalUndoRestoresOriginalComplexGate)
{
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const size_t orig_inst_count = block_->getInsts().size();
  const size_t orig_net_count = block_->getNets().size();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  const DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan.valid());

  MoveCommitter committer(resizer_);
  committer.init();
  committer.beginJournal();
  Target target;
  target.driver_pin = db_network_->findPin(aoi_inst, plan.orig_out_port);
  DecomposeCandidate cand(resizer_, target, decomposer, plan);
  ASSERT_TRUE(committer.commit(cand).accepted);
  EXPECT_EQ(block_->findInst("u_aoi"), nullptr);
  EXPECT_GT(block_->getInsts().size(), orig_inst_count);

  committer.restoreJournal();
  resizer_.recountDesignAreaAfterUndo();
  const float wns_restored
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  EXPECT_EQ(block_->getInsts().size(), orig_inst_count);
  EXPECT_EQ(block_->getNets().size(), orig_net_count);
  EXPECT_NEAR(wns_restored, wns_before, 1.0e-15f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
}

TEST_F(DecomposeTest, PreservesScanEnableDriverDuringDecomposition)
{
  odb::dbScanChain* chain = odb::dbScanChain::create(block_->getDft());
  chain->setScanIn(block_->findBTerm("in_crit"));
  chain->setScanOut(block_->findBTerm("out_q"));
  chain->setScanEnable(block_->findInst("u_aoi")->findITerm("ZN"));

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  while (!policy.converged()) {
    policy.iterate();
  }
  policy.finish();

  odb::dbInst* driver = block_->findInst("u_aoi");
  ASSERT_NE(driver, nullptr);
  EXPECT_EQ(std::get<odb::dbITerm*>(chain->getScanEnable()),
            driver->findITerm("ZN"));
  EXPECT_EQ(block_->findInst("u_oai"), nullptr);
}

TEST_F(DecomposeTest, RespectsDontTouchGuard)
{
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  aoi_db->setDoNotTouch(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan
      = decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.1e-12f);
  EXPECT_FALSE(plan.valid());
}

TEST_F(DecomposeTest, DecomposesConvergentMultiInputGatesWithTriplesAndPairs)
{
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  for (size_t i = 1; i < primaryInputNames().size(); ++i) {
    sta::Pin* pin = db_network_->findPin(primaryInputNames()[i]);
    ASSERT_NE(pin, nullptr);
    sta_->setInputDelay(pin,
                        sta::RiseFallBoth::riseFall(),
                        clk,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        false,
                        0.15e-9f,
                        sdc);
  }
  sta_->updateTiming(true);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_TRUE(evalPrimOp(PrimOp::kNand3, true, true, false));
  EXPECT_FALSE(evalPrimOp(PrimOp::kNand3, true, true, true));
  EXPECT_TRUE(evalPrimOp(PrimOp::kNor3, false, false, false));
  EXPECT_FALSE(evalPrimOp(PrimOp::kNor3, false, true, false));

  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(oai_db, nullptr);
  const DecompPlan oai_plan
      = decomposer.planInstance(db_network_->dbToSta(oai_db), 0.5e-12f);
  EXPECT_TRUE(oai_plan.valid());

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 0.0;
  SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  while (!policy.converged()) {
    policy.iterate();
  }
  policy.finish();

  ep_.updateParasitics();
  sta_->findRequireds();
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before + 3.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
}

TEST_F(DecomposeTest, SkewSafeModeEnforcesDepthTwoAndUsesQuadPrimitives)
{
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  EXPECT_EQ(primOpArity(PrimOp::kNand3B), 3);
  EXPECT_EQ(primOpArity(PrimOp::kNor3B), 3);
  EXPECT_EQ(primOpArity(PrimOp::kNand4), 4);
  EXPECT_EQ(primOpArity(PrimOp::kAnd4), 4);
  EXPECT_EQ(primOpArity(PrimOp::kAoi22), 4);
  EXPECT_EQ(primOpArity(PrimOp::kOai22), 4);
  EXPECT_FALSE(evalPrimOp(PrimOp::kNand3B, false, true, true));
  EXPECT_TRUE(evalPrimOp(PrimOp::kNand3B, true, true, true));
  EXPECT_TRUE(evalPrimOp(PrimOp::kNor3B, true, false, false));
  EXPECT_FALSE(evalPrimOp(PrimOp::kNor3B, false, false, false));
  EXPECT_FALSE(evalPrimOp(PrimOp::kNand4, true, true, true, true));
  EXPECT_TRUE(evalPrimOp(PrimOp::kNand4, true, true, true, false));
  EXPECT_TRUE(evalPrimOp(PrimOp::kAnd4, true, true, true, true));
  EXPECT_FALSE(evalPrimOp(PrimOp::kAnd4, true, true, true, false));
  EXPECT_FALSE(evalPrimOp(PrimOp::kAoi22, true, true, false, false));
  EXPECT_TRUE(evalPrimOp(PrimOp::kAoi22, true, false, false, true));
  EXPECT_FALSE(evalPrimOp(PrimOp::kOai22, true, false, false, true));
  EXPECT_TRUE(evalPrimOp(PrimOp::kOai22, false, false, true, true));

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  const DecompPlan safe_plan
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/true);
  ASSERT_TRUE(safe_plan.valid());
  EXPECT_LE(maxPlanDepth(safe_plan, 6), 2);

  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(safe_plan, created));
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
  for (sta::Instance* c_inst : created) {
    EXPECT_FALSE(decomposer.isDecomposableInstance(c_inst));
    const DecompPlan skip_plan = decomposer.planInstance(c_inst, 0.01e-12f);
    EXPECT_FALSE(skip_plan.valid());
  }
}

TEST_F(DecomposeTest, SupergateDeMorganPhaseCancelsNor4Nand3AndUndoesCleanly)
{
  EXPECT_EQ(primPinCmosStages(PrimOp::kNand4, 0), 1);
  EXPECT_EQ(primPinCmosStages(PrimOp::kAnd4, 0), 2);
  EXPECT_EQ(primPinCmosStages(PrimOp::kMuxi2, 0), 1);
  EXPECT_EQ(primPinCmosStages(PrimOp::kMuxi2, 2), 2);

  sta::LibertyCell* nor4_cell = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_cell = db_network_->findLibertyCell("NAND3_X2");
  ASSERT_NE(nor4_cell, nullptr);
  ASSERT_NE(nand3_cell, nullptr);

  odb::dbInst* old_aoi = block_->findInst("u_aoi");
  odb::dbInst* old_nand = block_->findInst("u_nand");
  ASSERT_NE(old_aoi, nullptr);
  ASSERT_NE(old_nand, nullptr);
  sta::Instance* top_inst = db_network_->topInstance();
  sta::Net* net_c5 = db_network_->dbToSta(block_->findNet("c5"));
  sta::Net* net_e1 = db_network_->dbToSta(block_->findNet("e1"));
  sta::Net* net_e2 = db_network_->dbToSta(block_->findNet("e2"));
  sta::Net* net_e3 = db_network_->dbToSta(block_->findNet("e3"));
  sta::Net* net_e6 = db_network_->dbToSta(block_->findNet("e6"));
  sta::Net* net_e7 = db_network_->dbToSta(block_->findNet("e7"));
  sta::Net* net_mid = db_network_->dbToSta(block_->findNet("n_aoi"));
  sta::Net* net_out = db_network_->dbToSta(block_->findNet("n_nand"));

  for (odb::dbInst* dbi : {old_aoi, old_nand}) {
    sta::Instance* si = db_network_->dbToSta(dbi);
    std::vector<sta::Pin*> pins;
    std::unique_ptr<sta::InstancePinIterator> pit(db_network_->pinIterator(si));
    while (pit->hasNext()) {
      pins.push_back(pit->next());
    }
    for (sta::Pin* p : pins) {
      sta_->disconnectPin(p);
    }
    sta_->deleteInstance(si);
  }

  sta::Instance* u_nor4
      = resizer_.makeInstance(nor4_cell,
                              "u_nor4",
                              top_inst,
                              odb::Point(30400, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_nand3
      = resizer_.makeInstance(nand3_cell,
                              "u_nand3",
                              top_inst,
                              odb::Point(34200, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  ASSERT_NE(u_nor4, nullptr);
  ASSERT_NE(u_nand3, nullptr);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A1"), net_c5);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A2"), net_e1);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A3"), net_e2);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A4"), net_e3);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("ZN"), net_mid);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A1"), net_mid);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A2"), net_e6);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A3"), net_e7);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("ZN"), net_out);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  const std::vector<uint64_t> orig_super_tt = evaluateNetTruthTable("n_nand");
  const std::vector<uint64_t> orig_cone_tt = evaluateNetTruthTable("n_d");
  for (const int idx : {0, 1, 2, 3, 6, 7}) {
    EXPECT_TRUE(truthTableDependsOnInput(orig_super_tt, idx));
    EXPECT_TRUE(truthTableDependsOnInput(orig_cone_tt, idx));
  }
  const size_t orig_inst_count = block_->getInsts().size();
  const size_t orig_net_count = block_->getNets().size();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan splan = decomposer.planInstance(
      u_nor4, 0.5e-12f, /*skew_safe=*/true, /*allow_supergate=*/true);
  ASSERT_TRUE(splan.valid());
  EXPECT_EQ(splan.sink_inst, u_nand3);
  for (size_t i = 0; i < splan.input_bindings.size(); ++i) {
    EXPECT_LE(planPinCmosStages(splan,
                                static_cast<int>(splan.input_bindings.size()),
                                static_cast<int>(i)),
              2);
  }

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  committer.beginJournal();
  Target target;
  target.driver_pin = db_network_->findPin(u_nand3, splan.sink_out_port);
  DecomposeCandidate cand(resizer_, target, decomposer, splan);
  ASSERT_TRUE(committer.commit(cand).accepted);
  EXPECT_EQ(block_->findInst("u_nor4"), nullptr);
  EXPECT_EQ(block_->findInst("u_nand3"), nullptr);
  EXPECT_EQ(block_->findNet("n_aoi"), nullptr);
  ep_.updateParasitics();
  sta_->findRequireds();
  const float wns_mid = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_mid, wns_before + 3.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable("n_nand"), orig_super_tt);
  EXPECT_EQ(evaluateNetTruthTable("n_d"), orig_cone_tt);
  expectNoDuplicateFaninNets();

  committer.restoreJournal();
  resizer_.recountDesignAreaAfterUndo();
  const float wns_restored
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_NE(block_->findInst("u_nor4"), nullptr);
  EXPECT_NE(block_->findInst("u_nand3"), nullptr);
  EXPECT_NE(block_->findNet("n_aoi"), nullptr);
  EXPECT_EQ(block_->getInsts().size(), orig_inst_count);
  EXPECT_EQ(block_->getNets().size(), orig_net_count);
  EXPECT_NEAR(wns_restored, wns_before, 1.0e-15f);
  EXPECT_EQ(evaluateNetTruthTable("n_nand"), orig_super_tt);
  EXPECT_EQ(evaluateNetTruthTable("n_d"), orig_cone_tt);
}

TEST_F(DecomposeTest, IsolatesPostCtsFalsePathSlewBleedAndUndoesCleanly)
{
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->setPropagatedClock(clk, sta_->cmdMode());

  odb::dbInst* b_e10_db = block_->findInst("b_e10");
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(b_e10_db, nullptr);
  ASSERT_NE(oai_db, nullptr);
  sta::LibertyCell* oai_x1 = db_network_->findLibertyCell("OAI222_X1");
  ASSERT_NE(oai_x1, nullptr);
  sta_->replaceCell(db_network_->dbToSta(oai_db), oai_x1);

  sta::Pin* in10_pin = db_network_->findPin("in10");
  ASSERT_NE(in10_pin, nullptr);
  sta::Net* net_in10 = db_network_->dbToSta(db_network_->flatNet(in10_pin));
  ASSERT_NE(net_in10, nullptr);

  sta::Instance* b_e10_inst = db_network_->dbToSta(b_e10_db);
  std::vector<sta::Pin*> b_pins;
  std::unique_ptr<sta::InstancePinIterator> pit(
      db_network_->pinIterator(b_e10_inst));
  while (pit->hasNext()) {
    b_pins.push_back(pit->next());
  }
  for (sta::Pin* p : b_pins) {
    sta_->disconnectPin(p);
  }
  sta_->deleteInstance(b_e10_inst);

  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  sta::Pin* b2_pin
      = db_network_->findPin(oai_inst, oai_x1->findLibertyPort("B2"));
  ASSERT_NE(b2_pin, nullptr);
  sta_->disconnectPin(b2_pin);
  sta_->connectPin(oai_inst, oai_x1->findLibertyPort("B2"), net_in10);

  sta_->setInputDelay(in10_pin,
                      sta::RiseFallBoth::riseFall(),
                      clk,
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.90e-9f,
                      sdc);
  sta_->setInputSlew(db_network_->port(in10_pin),
                     sta::RiseFallBoth::riseFall(),
                     sta::MinMaxAll::all(),
                     1.20e-9f,
                     sdc);
  sta::PinSet* from_pins = new sta::PinSet(db_network_);
  from_pins->insert(in10_pin);
  sta::ExceptionFrom* from = sta_->makeExceptionFrom(
      from_pins, nullptr, nullptr, sta::RiseFallBoth::riseFall(), sdc);
  sta_->makeFalsePath(from, nullptr, nullptr, sta::MinMaxAll::all(), "", sdc);

  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  EXPECT_TRUE(truthTableDependsOnInput(orig_tt, 10));
  const size_t orig_inst_count = block_->getInsts().size();
  const size_t orig_net_count = block_->getNets().size();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));

  sta::Pin* oai_zn
      = db_network_->findPin(oai_inst, oai_x1->findLibertyPort("ZN"));
  sta::Vertex* oai_zn_v = sta_->graph()->pinDrvrVertex(oai_zn);
  ASSERT_NE(oai_zn_v, nullptr);
  const float slew_before
      = sta::delayAsFloat(sta_->slew(oai_zn_v,
                                     sta::RiseFallBoth::riseFall(),
                                     sta_->scenes(),
                                     sta::MinMax::max()));
  EXPECT_GT(slew_before, 80.0e-12f);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan = decomposer.planInstance(oai_inst,
                                                  1.0e-12f,
                                                  /*skew_safe=*/false,
                                                  /*allow_supergate=*/false);
  ASSERT_TRUE(plan.valid());

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  committer.beginJournal();
  Target target;
  target.driver_pin = oai_zn;
  DecomposeCandidate cand(resizer_, target, decomposer, plan);
  ASSERT_TRUE(committer.commit(cand).accepted);
  ep_.updateParasitics();
  sta_->findRequireds();

  const sta::Pin* ff_d = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("u_ff")),
      db_network_->findLibertyCell("DFF_X1")->findLibertyPort("D"));
  sta::Vertex* ff_d_v = sta_->graph()->pinLoadVertex(ff_d);
  ASSERT_NE(ff_d_v, nullptr);
  const float slew_mid
      = sta::delayAsFloat(sta_->slew(ff_d_v,
                                     sta::RiseFallBoth::riseFall(),
                                     sta_->scenes(),
                                     sta::MinMax::max()));
  const float wns_mid = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_LT(slew_mid, 0.5f * slew_before);
  EXPECT_GT(wns_mid, wns_before + 3.0e-12f);
  // Internal drivers fed solely by timed inputs must honor their own max slew.
  for (odb::dbInst* dbi : block_->getInsts()) {
    const std::string iname = dbi->getName();
    if (iname.find("u_oai_dg") == std::string::npos) {
      continue;
    }
    sta::Instance* c_inst = db_network_->dbToSta(dbi);
    bool fed_by_fp = false;
    sta::Pin* out_p = nullptr;
    std::unique_ptr<sta::InstancePinIterator> cpit(
        db_network_->pinIterator(c_inst));
    while (cpit->hasNext()) {
      sta::Pin* cp = cpit->next();
      if (db_network_->direction(cp)->isOutput()) {
        out_p = cp;
      } else if (db_network_->direction(cp)->isInput()
                 && db_network_->dbToSta(db_network_->flatNet(cp))
                        == net_in10) {
        fed_by_fp = true;
      }
    }
    if (!fed_by_fp && out_p != nullptr) {
      sta::Vertex* ov = sta_->graph()->pinDrvrVertex(out_p);
      const float oslew
          = sta::delayAsFloat(sta_->slew(ov,
                                         sta::RiseFallBoth::riseFall(),
                                         sta_->scenes(),
                                         sta::MinMax::max()));
      float lim = 0.0f;
      bool has_lim = false;
      sta_->findSlewLimit(db_network_->libertyPort(out_p),
                          sta_->cmdScene(),
                          sta::MinMax::max(),
                          lim,
                          has_lim);
      if (has_lim) {
        EXPECT_LE(oslew, lim);
      }
    }
  }
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);

  committer.restoreJournal();
  resizer_.recountDesignAreaAfterUndo();
  const float wns_restored
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_NE(block_->findInst("u_oai"), nullptr);
  EXPECT_EQ(block_->getInsts().size(), orig_inst_count);
  EXPECT_EQ(block_->getNets().size(), orig_net_count);
  EXPECT_NEAR(wns_restored, wns_before, 1.0e-15f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
}

TEST_F(DecomposeTest, DecomposesUnderPropagatedClockWithAsymmetricSkew)
{
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->setPropagatedClock(clk, sta_->cmdMode());
  sta::Pin* in_crit_pin = db_network_->findPin("in_crit");
  ASSERT_NE(in_crit_pin, nullptr);
  sta_->setInputDelay(in_crit_pin,
                      sta::RiseFallBoth::riseFall(),
                      clk,
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.08e-9f,
                      sdc);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  const DecompPlan plan = decomposer.planInstance(aoi_inst,
                                                  1.0e-12f,
                                                  /*skew_safe=*/false,
                                                  /*allow_supergate=*/false);
  ASSERT_TRUE(plan.valid());
  EXPECT_GT(plan.slack_gain, 1.0e-12f);

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  Target target;
  target.driver_pin = db_network_->findPin(aoi_inst, plan.orig_out_port);
  DecomposeCandidate cand(resizer_, target, decomposer, plan);
  ASSERT_TRUE(committer.commit(cand).accepted);
  ep_.updateParasitics();
  sta_->findRequireds();

  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before + 2.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
}

TEST_F(DecomposeTest, PreservesSdcThroughExceptionsAndSkipsConstrainedGates)
{
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  sta::Pin* aoi_zn = db_network_->findPin(aoi_inst, "ZN");
  ASSERT_NE(aoi_zn, nullptr);

  sta::PinSet* thru_pins = new sta::PinSet(db_network_);
  thru_pins->insert(aoi_zn);
  sta::ExceptionThru* thru = sta_->makeExceptionThru(
      thru_pins, nullptr, nullptr, sta::RiseFallBoth::riseFall(), sdc);
  sta::ExceptionThruSeq* thrus = new sta::ExceptionThruSeq;
  thrus->push_back(thru);
  sta_->makeMulticyclePath(nullptr,
                           thrus,
                           nullptr,
                           sta::MinMaxAll::max(),
                           /*use_end_clk=*/true,
                           /*path_multiplier=*/1,
                           /*comment=*/"",
                           sdc);
  sta_->updateTiming(true);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.1e-12f).valid());

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 0.0;
  SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  while (!policy.converged()) {
    policy.iterate();
  }
  policy.finish();

  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  EXPECT_TRUE(sdc->isConstrained(aoi_zn));
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
}

TEST_F(DecomposeTest,
       SkipsFixedDontTouchSupplyRegionAndGroupVictimsAndLeavesSuppliesOpen)
{
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(oai_db, nullptr);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  aoi_db->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  EXPECT_FALSE(decomposer.isDecomposableInstance(db_network_->dbToSta(aoi_db)));
  aoi_db->setPlacementStatus(odb::dbPlacementStatus::LOCKED);
  EXPECT_FALSE(decomposer.isDecomposableInstance(db_network_->dbToSta(aoi_db)));
  aoi_db->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Connect u_aoi VDD to a dont_touch POWER net -> safely skipped without
  // ODB-0372.
  odb::dbNet* vdd_lock = odb::dbNet::create(block_, "VDD_LOCKED");
  vdd_lock->setSigType(odb::dbSigType::POWER);
  vdd_lock->setSpecial();
  odb::dbITerm* aoi_vdd = aoi_db->findITerm("VDD");
  ASSERT_NE(aoi_vdd, nullptr);
  aoi_vdd->connect(vdd_lock);
  vdd_lock->setDoNotTouch(true);
  EXPECT_FALSE(decomposer.isDecomposableInstance(db_network_->dbToSta(aoi_db)));

  // A victim in a dbRegion or a dbGroup is skipped because replacement cells
  // get neither.
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  ASSERT_TRUE(decomposer.isDecomposableInstance(oai_inst));
  odb::dbRegion* region = odb::dbRegion::create(block_, "r_fast");
  odb::dbBox::create(region, 20000, 2800, 38000, 5600);
  region->addInst(oai_db);
  EXPECT_FALSE(decomposer.isDecomposableInstance(oai_inst));
  EXPECT_FALSE(decomposer.planInstance(oai_inst, 0.5e-12f).valid());
  region->removeInst(oai_db);
  odb::dbGroup* group = odb::dbGroup::create(block_, "g_fast");
  group->addInst(oai_db);
  EXPECT_FALSE(decomposer.isDecomposableInstance(oai_inst));
  EXPECT_FALSE(decomposer.planInstance(oai_inst, 0.5e-12f).valid());
  group->removeInst(oai_db);
  ASSERT_EQ(oai_db->getRegion(), nullptr);
  ASSERT_EQ(oai_db->getGroup(), nullptr);

  // Replacement cells of a victim on an editable supply net get no supply
  // connection, region or group; the existing flow connects supplies later.
  odb::dbNet* vdd_dom = odb::dbNet::create(block_, "VDD_DOM");
  vdd_dom->setSigType(odb::dbSigType::POWER);
  vdd_dom->setSpecial();
  odb::dbITerm* oai_vdd = oai_db->findITerm("VDD");
  ASSERT_NE(oai_vdd, nullptr);
  oai_vdd->connect(vdd_dom);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const DecompPlan oai_plan = decomposer.planInstance(oai_inst, 0.5e-12f);
  ASSERT_TRUE(oai_plan.valid());
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(oai_plan, created));
  ASSERT_FALSE(created.empty());
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  for (sta::Instance* c_inst : created) {
    odb::dbInst* c_db = db_network_->staToDb(c_inst);
    ASSERT_NE(c_db, nullptr);
    EXPECT_EQ(c_db->getRegion(), nullptr);
    EXPECT_EQ(c_db->getGroup(), nullptr);
    odb::dbITerm* c_vdd = c_db->findITerm("VDD");
    ASSERT_NE(c_vdd, nullptr);
    EXPECT_EQ(c_vdd->getNet(), nullptr);
  }
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
}

TEST_F(DecomposeTest, HandlesConstantLibertySubexpressionsWithoutCrash)
{
  sta::LibertyCell* aoi_cell = db_network_->findLibertyCell("AOI222_X4");
  ASSERT_NE(aoi_cell, nullptr);
  sta::LibertyPort* zn_port = aoi_cell->findLibertyPort("ZN");
  ASSERT_NE(zn_port, nullptr);
  sta::FuncExpr* orig_func = zn_port->function()->copy();

  // Build ((A1 ^ A2) ^ 1) & !(B1 | 0) & (B2 | (C1 & 1) | (C2 ^ 0))
  sta::LibertyPort* p_a1 = aoi_cell->findLibertyPort("A1");
  sta::LibertyPort* p_a2 = aoi_cell->findLibertyPort("A2");
  sta::LibertyPort* p_b1 = aoi_cell->findLibertyPort("B1");
  sta::LibertyPort* p_b2 = aoi_cell->findLibertyPort("B2");
  sta::LibertyPort* p_c1 = aoi_cell->findLibertyPort("C1");
  sta::LibertyPort* p_c2 = aoi_cell->findLibertyPort("C2");

  sta::FuncExpr* xnor_a = sta::FuncExpr::makeXor(
      sta::FuncExpr::makeXor(sta::FuncExpr::makePort(p_a1),
                             sta::FuncExpr::makePort(p_a2)),
      sta::FuncExpr::makeOne());
  sta::FuncExpr* not_b1 = sta::FuncExpr::makeNot(sta::FuncExpr::makeOr(
      sta::FuncExpr::makePort(p_b1), sta::FuncExpr::makeZero()));
  sta::FuncExpr* tail = sta::FuncExpr::makeOr(
      sta::FuncExpr::makePort(p_b2),
      sta::FuncExpr::makeOr(
          sta::FuncExpr::makeAnd(sta::FuncExpr::makePort(p_c1),
                                 sta::FuncExpr::makeOne()),
          sta::FuncExpr::makeXor(sta::FuncExpr::makePort(p_c2),
                                 sta::FuncExpr::makeZero())));
  sta::FuncExpr* custom_func
      = sta::FuncExpr::makeAnd(sta::FuncExpr::makeAnd(xnor_a, not_b1), tail);
  zn_port->setFunction(custom_func);
  sta_->updateTiming(true);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  for (int i = 0; i < 6; ++i) {
    EXPECT_TRUE(truthTableDependsOnInput(orig_tt, i));
  }

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  const DecompPlan plan = decomposer.planInstance(
      db_network_->dbToSta(aoi_db), -50.0e-12f, /*skew_safe=*/false);
  ASSERT_TRUE(plan.valid());
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(plan, created));
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();

  zn_port->setFunction(orig_func);
}

TEST_F(DecomposeTest, EnforcesKeepVtAndCellFootprintConstraints)
{
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_lvt.lib"),
            nullptr);
  ASSERT_TRUE(
      updateLib(lib_, "_main/openroad/rsz/test/Nangate45/Nangate45_lvt.lef"));

  odb::dbBoolProperty::create(block_, "keep_sizing_vt", true);
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  EXPECT_TRUE(resizer_.sizingKeepVt());

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  const int orig_vt = resizer_.cellVTType(aoi_db->getMaster()).vt_index;

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan
      = decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f);
  ASSERT_TRUE(plan.valid());
  for (const DecompNode& node : plan.nodes) {
    odb::dbMaster* m = db_network_->staToDb(db_network_->cell(node.cell));
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(resizer_.cellVTType(m).vt_index, orig_vt);
  }
  odb::dbBoolProperty::find(block_, "keep_sizing_vt")->setValue(false);

  // Load a small synthetic library with distinct port names (A, B, Y) and
  // (I0, I1, I2, O) so 1-node remapping exercises true non-equivCells cells.
  const std::filesystem::path tmp_dir = testing::TempDir();
  const std::filesystem::path extra_lib = tmp_dir / "decompose_h2_extra.lib";
  const std::filesystem::path extra_lef = tmp_dir / "decompose_h2_extra.lef";
  const std::string and3_fp
      = db_network_->findLibertyCell("AND3_X1")->footprint();
  {
    std::ofstream lib_os(extra_lib);
    lib_os << R"LIB(library (DecomposeH2Extra) {
  technology (cmos);
  delay_model : table_lookup;
  time_unit : "1ns";
  leakage_power_unit : "1nW";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1,ff);
  nom_process : 1.0;
  nom_temperature : 25.0;
  nom_voltage : 1.1;
  default_max_transition : 0.20;
  lu_table_template(T2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.001, 0.200");
    index_2 ("0.100, 60.000");
  }
  cell (NAND2_CF_X4) {
    area : 2.128;
    cell_footprint : "fp_cf_nand2";
    cell_leakage_power : 120.0;
    pg_pin(VDD) { voltage_name : VDD; pg_type : primary_power; }
    pg_pin(VSS) { voltage_name : VSS; pg_type : primary_ground; }
    pin (A) { direction : input; capacitance : 1.5; }
    pin (B) { direction : input; capacitance : 1.5; }
    pin (Y) {
      direction : output;
      max_capacitance : 120.0;
      function : "!(A & B)";
      timing () {
        related_pin : "A";
        timing_sense : negative_unate;
        cell_rise(T2x2) { values ("0.004, 0.020", "0.008, 0.026"); }
        cell_fall(T2x2) { values ("0.004, 0.020", "0.008, 0.026"); }
        rise_transition(T2x2) { values ("0.003, 0.018", "0.006, 0.024"); }
        fall_transition(T2x2) { values ("0.003, 0.018", "0.006, 0.024"); }
      }
      timing () {
        related_pin : "B";
        timing_sense : negative_unate;
        cell_rise(T2x2) { values ("0.004, 0.020", "0.008, 0.026"); }
        cell_fall(T2x2) { values ("0.004, 0.020", "0.008, 0.026"); }
        rise_transition(T2x2) { values ("0.003, 0.018", "0.006, 0.024"); }
        fall_transition(T2x2) { values ("0.003, 0.018", "0.006, 0.024"); }
      }
    }
  }
  cell (AND3_ALT_X4) {
    area : 3.990;
    cell_footprint : ")LIB"
           << and3_fp << R"LIB(";
    cell_leakage_power : 220.0;
    pg_pin(VDD) { voltage_name : VDD; pg_type : primary_power; }
    pg_pin(VSS) { voltage_name : VSS; pg_type : primary_ground; }
    pin (I0) { direction : input; capacitance : 1.5; }
    pin (I1) { direction : input; capacitance : 1.5; }
    pin (I2) { direction : input; capacitance : 1.5; }
    pin (O) {
      direction : output;
      max_capacitance : 120.0;
      function : "(I0 & I1) & I2";
      timing () {
        related_pin : "I0";
        timing_sense : positive_unate;
        cell_rise(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        cell_fall(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        rise_transition(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        fall_transition(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
      }
      timing () {
        related_pin : "I1";
        timing_sense : positive_unate;
        cell_rise(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        cell_fall(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        rise_transition(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        fall_transition(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
      }
      timing () {
        related_pin : "I2";
        timing_sense : positive_unate;
        cell_rise(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        cell_fall(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        rise_transition(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
        fall_transition(T2x2) { values ("0.002, 0.008", "0.004, 0.011"); }
      }
    }
  }
}
)LIB";
    std::ofstream lef_os(extra_lef);
    lef_os << R"(VERSION 5.7 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO NAND2_CF_X4
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.52 BY 1.4 ;
  SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.1 0.4 0.2 0.7 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.4 0.4 0.5 0.7 ; END END B
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.8 0.4 0.9 0.7 ; END END Y
  PIN VDD DIRECTION INOUT ; USE POWER ; PORT LAYER metal1 ; RECT 0 1.3 1.52 1.4 ; END END VDD
  PIN VSS DIRECTION INOUT ; USE GROUND ; PORT LAYER metal1 ; RECT 0 0.0 1.52 0.1 ; END END VSS
END NAND2_CF_X4
MACRO AND3_ALT_X4
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 2.85 BY 1.4 ;
  SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN I0 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.1 0.4 0.2 0.7 ; END END I0
  PIN I1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.4 0.4 0.5 0.7 ; END END I1
  PIN I2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.7 0.4 0.8 0.7 ; END END I2
  PIN O DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 1.1 0.4 1.2 0.7 ; END END O
  PIN VDD DIRECTION INOUT ; USE POWER ; PORT LAYER metal1 ; RECT 0 1.3 2.85 1.4 ; END END VDD
  PIN VSS DIRECTION INOUT ; USE GROUND ; PORT LAYER metal1 ; RECT 0 0.0 2.85 0.1 ; END END VSS
END AND3_ALT_X4
END LIBRARY
)";
  }
  ASSERT_NE(
      loadLibaryLef(db_->getTech(), "DecomposeH2Extra", extra_lef.string()),
      nullptr);
  ASSERT_NE(readLiberty(extra_lib.string()), nullptr);

  // Mark NAND2_X2/X4 dont_use so NAND2_X1 is genuinely drive-starved in its
  // own equivCells family while NAND2_CF_X4(A, B, Y) has compatible empty
  // user_function_class.
  sta::LibertyCell* nand2_x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* nand2_x2 = db_network_->findLibertyCell("NAND2_X2");
  sta::LibertyCell* nand2_x4 = db_network_->findLibertyCell("NAND2_X4");
  sta::LibertyCell* buf_x4 = db_network_->findLibertyCell("BUF_X4");
  ASSERT_NE(nand2_x1, nullptr);
  ASSERT_NE(nand2_x2, nullptr);
  ASSERT_NE(nand2_x4, nullptr);
  ASSERT_NE(buf_x4, nullptr);
  resizer_.setDontUse(nand2_x2, true);
  resizer_.setDontUse(nand2_x4, true);
  resizer_.setDontUse(db_network_->findLibertyCell("NAND2_X2_LVT"), true);
  resizer_.setDontUse(db_network_->findLibertyCell("NAND2_X4_LVT"), true);
  resizer_.setDontUse(db_network_->findLibertyCell("AND3_X4_LVT"), true);

  odb::dbNet* c3_net = block_->findNet("c3");
  odb::dbNet* e1_net = block_->findNet("e1");
  odb::dbNet* c4_net = block_->findNet("c4");
  odb::dbInst* b_c4 = block_->findInst("b_c4");
  ASSERT_NE(c3_net, nullptr);
  ASSERT_NE(e1_net, nullptr);
  ASSERT_NE(c4_net, nullptr);
  ASSERT_NE(b_c4, nullptr);
  sta::Instance* b_c4_inst = db_network_->dbToSta(b_c4);
  sta_->disconnectPin(db_network_->findPin(b_c4_inst, "A"));
  sta_->disconnectPin(db_network_->findPin(b_c4_inst, "Z"));
  sta_->deleteInstance(b_c4_inst);

  sta::Instance* u_fp_nand2
      = resizer_.makeInstance(nand2_x1,
                              "u_fp_nand2",
                              db_network_->topInstance(),
                              odb::Point(9500, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  ASSERT_NE(u_fp_nand2, nullptr);
  sta_->connectPin(u_fp_nand2,
                   nand2_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(c3_net));
  sta_->connectPin(u_fp_nand2,
                   nand2_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(e1_net));
  sta_->connectPin(u_fp_nand2,
                   nand2_x1->findLibertyPort("ZN"),
                   db_network_->dbToSta(c4_net));
  for (int i = 0; i < 6; ++i) {
    const std::string lname = "u_fp_load_" + std::to_string(i);
    sta::Instance* ld
        = resizer_.makeInstance(buf_x4,
                                lname.c_str(),
                                db_network_->topInstance(),
                                odb::Point(9800, 2800 + i * 1400));
    sta_->connectPin(
        ld, buf_x4->findLibertyPort("A"), db_network_->dbToSta(c4_net));
  }
  odb::dbDoubleProperty::find(block_, "limit_sizing_area")->setValue(10.0);
  odb::dbDoubleProperty::find(block_, "limit_sizing_leakage")->setValue(20.0);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  // (a) Compatible cross-footprint 1-node remap succeeds when
  // -match_cell_footprint is false.
  resizer_.matchCellFootprint() = false;
  decomposer.prepareForPhase();
  const DecompPlan cross_fp_plan
      = decomposer.planInstance(u_fp_nand2, 0.5e-12f);
  EXPECT_TRUE(cross_fp_plan.valid());
  if (cross_fp_plan.valid()) {
    EXPECT_EQ(cross_fp_plan.nodes.size(), 1U);
    EXPECT_EQ(cross_fp_plan.nodes[0].cell->name(), "NAND2_CF_X4");
  }

  // (b) With -match_cell_footprint, cross-footprint 1-node remap is blocked.
  resizer_.matchCellFootprint() = true;
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(u_fp_nand2, 0.5e-12f).valid());

  // (c) Non-matching user_function_class blocks 1-node remap even without
  // -match_cell_footprint.
  resizer_.matchCellFootprint() = false;
  const std::string orig_ufc = nand2_x1->userFunctionClass();
  nand2_x1->setUserFunctionClass("cls_isolated_nand2_x1");
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(u_fp_nand2, 0.5e-12f).valid());
  nand2_x1->setUserFunctionClass(orig_ufc);

  // (d) Same-footprint 3-input 1-node remap (AND3_X1 -> AND3_ALT_X4) obeys
  // both limit_sizing_area and limit_sizing_leakage.
  sta::LibertyCell* and3_x1 = db_network_->findLibertyCell("AND3_X1");
  sta::LibertyCell* and3_x4 = db_network_->findLibertyCell("AND3_X4");
  ASSERT_NE(and3_x1, nullptr);
  ASSERT_NE(and3_x4, nullptr);
  resizer_.setDontUse(and3_x4, true);

  sta_->disconnectPin(db_network_->findPin(u_fp_nand2, "A1"));
  sta_->disconnectPin(db_network_->findPin(u_fp_nand2, "A2"));
  sta_->disconnectPin(db_network_->findPin(u_fp_nand2, "ZN"));
  sta_->deleteInstance(u_fp_nand2);

  sta::Instance* u_and3
      = resizer_.makeInstance(and3_x1,
                              "u_and3_lim",
                              db_network_->topInstance(),
                              odb::Point(9500, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(
      u_and3, and3_x1->findLibertyPort("A1"), db_network_->dbToSta(c3_net));
  sta_->connectPin(
      u_and3, and3_x1->findLibertyPort("A2"), db_network_->dbToSta(e1_net));
  sta_->connectPin(u_and3,
                   and3_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e2")));
  sta_->connectPin(
      u_and3, and3_x1->findLibertyPort("ZN"), db_network_->dbToSta(c4_net));
  ep_.estimateWireParasitics();
  resizer_.matchCellFootprint() = true;
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  decomposer.prepareForPhase();
  const DecompPlan unrestricted_and3
      = decomposer.planInstance(u_and3, 0.5e-12f);
  EXPECT_TRUE(unrestricted_and3.valid());
  if (unrestricted_and3.valid()) {
    EXPECT_EQ(unrestricted_and3.nodes.size(), 1U);
    EXPECT_EQ(unrestricted_and3.nodes[0].cell->name(), "AND3_ALT_X4");
  }

  // Tight area limit (2.0x < 3.0x area of AND3_ALT_X4) blocks the 1-node remap.
  odb::dbDoubleProperty::find(block_, "limit_sizing_area")->setValue(2.0);
  resizer_.runRepairSetupPreamble();
  decomposer.prepareForPhase();
  const DecompPlan area_blocked_and3
      = decomposer.planInstance(u_and3, 0.5e-12f);
  if (area_blocked_and3.valid()) {
    EXPECT_GT(area_blocked_and3.nodes.size(), 1U);
  }

  // Tight leakage limit (3.0x < ~8.3x leakage of AND3_ALT_X4 while AND3_X2
  // already provides a legal larger step) also blocks the 1-node remap.
  odb::dbDoubleProperty::find(block_, "limit_sizing_area")->setValue(10.0);
  odb::dbDoubleProperty::find(block_, "limit_sizing_leakage")->setValue(3.0);
  resizer_.runRepairSetupPreamble();
  decomposer.prepareForPhase();
  const DecompPlan leak_blocked_and3
      = decomposer.planInstance(u_and3, 0.5e-12f);
  if (leak_blocked_and3.valid()) {
    EXPECT_GT(leak_blocked_and3.nodes.size(), 1U);
  }
  resizer_.matchCellFootprint() = false;
}

TEST_F(DecomposeTest, EnforcesMultiCornerViolationOnNonCmdScene)
{
  sta_->makeScene("fast_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta_->makeScene("slow_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta::Scene* fast_sc = sta_->findScene("fast_sc");
  sta::Scene* slow_sc = sta_->findScene("slow_sc");
  ASSERT_NE(fast_sc, nullptr);
  ASSERT_NE(slow_sc, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_fast.lib",
                        fast_sc),
            nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        slow_sc),
            nullptr);
  sta_->setCmdScene(fast_sc);

  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }

  // Tune clock period so fast_sc (cmdScene!) is timing-clean while slow_sc
  // violates!
  sta::Pin* clk_pin = db_network_->findPin("clk");
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  const sta::FloatSeq waveform{0.0f, 0.24e-9f};
  sta_->makeClock(
      "clk", clk_pins, false, 0.48e-9f, waveform, "", sta_->cmdMode());
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  const sta::Pin* ff_d = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("u_ff")), "D");
  sta::Vertex* ff_d_v = sta_->graph()->pinLoadVertex(ff_d);
  ASSERT_NE(ff_d_v, nullptr);
  const sta::SceneSeq fast_only{fast_sc};
  const sta::SceneSeq slow_only{slow_sc};
  const float fast_slk = sta::delayAsFloat(sta_->slack(
      ff_d_v, sta::RiseFallBoth::riseFall(), fast_only, sta::MinMax::max()));
  const float slow_slk = sta::delayAsFloat(sta_->slack(
      ff_d_v, sta::RiseFallBoth::riseFall(), slow_only, sta::MinMax::max()));
  EXPECT_GT(fast_slk, 0.0f);
  ASSERT_LT(slow_slk, 0.0f);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));

  est::IncrementalParasiticsGuard guard(&ep_);
  MoveCommitter committer(resizer_);
  committer.init();
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 0.0;
  SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  while (!policy.converged()) {
    policy.iterate();
  }
  policy.finish();

  ep_.updateParasitics();
  sta_->findRequireds();
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before + 10.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
}

TEST_F(DecomposeTest, RollsBackDecompositionExceedingMaxUtilization)
{
  // Downsize victim complex gates to _X1 so any multi-gate primitive expansion
  // strictly increases cell area and would breach a zero-headroom utilization
  // cap.
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  sta::LibertyCell* nand_x1 = db_network_->findLibertyCell("NAND4_X1");
  sta::LibertyCell* oai_x1 = db_network_->findLibertyCell("OAI222_X1");
  ASSERT_NE(aoi_x1, nullptr);
  ASSERT_NE(nand_x1, nullptr);
  ASSERT_NE(oai_x1, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(
      db_network_->dbToSta(block_->findInst("u_aoi")), aoi_x1, true));
  ASSERT_TRUE(resizer_.replaceCell(
      db_network_->dbToSta(block_->findInst("u_nand")), nand_x1, true));
  ASSERT_TRUE(resizer_.replaceCell(
      db_network_->dbToSta(block_->findInst("u_oai")), oai_x1, true));

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  ASSERT_LT(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())),
            -100.0e-12f);

  const auto run_decompose = [&] {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.setup_slack_margin = 0.0;
    SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    while (!policy.converged()) {
      policy.iterate();
    }
    policy.finish();
  };
  resizer_.setMaxUtilization(resizer_.utilization() + 1.0e-7);
  run_decompose();
  EXPECT_FALSE(resizer_.overMaxArea());
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  EXPECT_NE(block_->findInst("u_oai"), nullptr);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);

  // A design already over the limit ends the phase with one warning instead
  // of converging silently.
  resizer_.setMaxUtilization(resizer_.utilization() * 0.5);
  testing::internal::CaptureStdout();
  run_decompose();
  const std::string log = testing::internal::GetCapturedStdout();
  EXPECT_NE(log.find("RSZ-0116"), std::string::npos);
  EXPECT_EQ(log.find("RSZ-0116"), log.rfind("RSZ-0116"));
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  resizer_.setMaxUtilization(0.0);
}

TEST_F(DecomposeTest, HonorsCleanDesignNoOpMaxIterMaxCapRepairTnsAndPathGroup)
{
  // Populate >200 spare placed buffers to exercise multi-hundred-instance
  // scans.
  sta::LibertyCell* buf_cell = db_network_->findLibertyCell("BUF_X1");
  ASSERT_NE(buf_cell, nullptr);
  for (int i = 0; i < 210; ++i) {
    const std::string bname = "spare_buf_" + std::to_string(i);
    resizer_.makeInstance(
        buf_cell,
        bname.c_str(),
        db_network_->topInstance(),
        odb::Point(1520 + (i % 40) * 1900, 14000 + (i / 40) * 2800),
        odb::dbNameUniquifyType::IF_NEEDED);
  }

  // (a) Clean design with relaxed 2.0 ns period -> 0 decompositions!
  sta::Pin* clk_pin = db_network_->findPin("clk");
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  sta_->makeClock("clk",
                  clk_pins,
                  false,
                  2.0e-9f,
                  sta::FloatSeq{0.0f, 1.0e-9f},
                  "",
                  sta_->cmdMode());
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  ASSERT_GT(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())), 0.0f);

  const size_t clean_inst_cnt = block_->getInsts().size();
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.setup_slack_margin = 0.0;
    SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    while (!policy.converged()) {
      policy.iterate();
    }
    policy.finish();
  }
  EXPECT_EQ(block_->getInsts().size(), clean_inst_cnt);

  // Restore tight 0.20 ns clock and input delays for remaining checks.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->makeClock("clk",
                  clk_pins,
                  false,
                  0.20e-9f,
                  sta::FloatSeq{0.0f, 0.10e-9f},
                  "",
                  sta_->cmdMode());
  sta::Clock* tight_clk = sdc->findClock("clk");
  for (const char* port_name : primaryInputNames()) {
    sta_->setInputDelay(db_network_->findPin(port_name),
                        sta::RiseFallBoth::riseFall(),
                        tight_clk,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        false,
                        0.02e-9f,
                        sdc);
  }
  sta_->updateTiming(true);

  // (b) Tight cell-level max_capacitance drives Resizer::maxCapIncrease() to 0
  // and blocks any input-net capacitance increase.
  sta::Cell* buf_x2_cell
      = db_network_->cell(db_network_->dbToSta(block_->findInst("b_c5")));
  ASSERT_NE(buf_x2_cell, nullptr);
  sta_->setCapacitanceLimit(buf_x2_cell, sta::MinMax::max(), 1.0e-16f, sdc);
  sta_->updateTiming(true);

  const std::array<const char*, 6> drv_names{
      "b_c5",
      "b_e1",
      "b_e2",
      "b_e3",
      "b_e4",
      "b_e5",
  };
  std::array<float, 6> cap_before{};
  for (size_t i = 0; i < drv_names.size(); ++i) {
    sta::Instance* bi = db_network_->dbToSta(block_->findInst(drv_names[i]));
    sta::Pin* zp = db_network_->findPin(bi, "Z");
    ASSERT_FLOAT_EQ(resizer_.maxCapIncrease(zp), 0.0f);
    cap_before[i] = sta_->graphDelayCalc()->loadCap(
        zp, sta_->cmdScene(), sta::MinMax::max());
  }
  {
    LogicDecomposer decomposer(resizer_);
    decomposer.prepareForPhase();
    const DecompPlan cap_plan = decomposer.planInstance(
        db_network_->dbToSta(block_->findInst("u_aoi")), 0.5e-12f);
    if (cap_plan.valid()) {
      est::IncrementalParasiticsGuard guard(&ep_);
      MoveCommitter committer(resizer_);
      committer.init();
      committer.beginJournal();
      Target target;
      target.driver_pin = db_network_->findPin(
          db_network_->dbToSta(block_->findInst("u_aoi")),
          cap_plan.orig_out_port);
      DecomposeCandidate cand(resizer_, target, decomposer, cap_plan);
      if (committer.commit(cand).accepted) {
        ep_.updateParasitics();
        for (size_t i = 0; i < drv_names.size(); ++i) {
          sta::Instance* bi
              = db_network_->dbToSta(block_->findInst(drv_names[i]));
          sta::Pin* zp = db_network_->findPin(bi, "Z");
          const float cap_after = sta_->graphDelayCalc()->loadCap(
              zp, sta_->cmdScene(), sta::MinMax::max());
          EXPECT_LE(cap_after, cap_before[i] + 1.0e-17f);
        }
        committer.restoreJournal();
        EXPECT_NE(block_->findInst("u_aoi"), nullptr);
      }
    }
  }
  sta_->setCapacitanceLimit(buf_x2_cell, sta::MinMax::max(), 1.0e-12f, sdc);
  sta_->updateTiming(true);
  {
    sta::Pin* zp = db_network_->findPin(
        db_network_->dbToSta(block_->findInst("b_c5")), "Z");
    ASSERT_GT(resizer_.maxCapIncrease(zp), 100.0e-15f);
    LogicDecomposer decomposer(resizer_);
    decomposer.prepareForPhase();
    EXPECT_TRUE(
        decomposer
            .planInstance(db_network_->dbToSta(block_->findInst("u_aoi")),
                          0.5e-12f)
            .valid());
  }

  // (c) -path_group reg2out (empty/clean here since only in2reg violates) ->
  // no-op!
  ASSERT_EQ(resizer_.resolvePathGroup("reg2out"), "reg2out");
  resizer_.repairSetup(/*setup_margin=*/0.0,
                       /*repair_tns_end_percent=*/1.0,
                       /*max_passes=*/10,
                       /*max_iterations=*/1,
                       /*max_repairs_per_pass=*/1,
                       /*match_cell_footprint=*/false,
                       /*verbose=*/false,
                       /*sequence=*/{},
                       /*phases=*/"DECOMPOSE",
                       /*path_group=*/"reg2out",
                       /*skip_pin_swap=*/false,
                       /*skip_gate_cloning=*/false,
                       /*skip_size_down_fanout=*/false,
                       /*skip_buffering=*/false,
                       /*skip_buffer_removal=*/false,
                       /*skip_buffer_to_inverters=*/false,
                       /*skip_last_gasp=*/false,
                       /*skip_vt_swap=*/false,
                       /*skip_crit_vt_swap=*/false);
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  EXPECT_NE(block_->findInst("u_oai"), nullptr);

  // (d) -max_iterations 1 with -path_group in2reg executes exactly 1 surgical
  // pass (decomposing 1 of the 2 conflicting series complex gates).
  ASSERT_EQ(resizer_.resolvePathGroup("in2reg"), "in2reg");
  sta_->setPropagatedClock(sdc->findClock("clk"), sta_->cmdMode());
  sta_->updateTiming(true);
  resizer_.repairSetup(/*setup_margin=*/0.0,
                       /*repair_tns_end_percent=*/0.0,
                       /*max_passes=*/10,
                       /*max_iterations=*/1,
                       /*max_repairs_per_pass=*/1,
                       /*match_cell_footprint=*/false,
                       /*verbose=*/false,
                       /*sequence=*/{},
                       /*phases=*/"DECOMPOSE",
                       /*path_group=*/"in2reg",
                       /*skip_pin_swap=*/false,
                       /*skip_gate_cloning=*/false,
                       /*skip_size_down_fanout=*/false,
                       /*skip_buffering=*/false,
                       /*skip_buffer_removal=*/false,
                       /*skip_buffer_to_inverters=*/false,
                       /*skip_last_gasp=*/false,
                       /*skip_vt_swap=*/false,
                       /*skip_crit_vt_swap=*/false);
  const bool aoi_alive = (block_->findInst("u_aoi") != nullptr);
  const bool oai_alive = (block_->findInst("u_oai") != nullptr);
  EXPECT_NE(aoi_alive, oai_alive);
}

TEST_F(DecomposeTest,
       SupportsParallelDeterminismUserDgNamesAndMoveSequencePolicies)
{
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();

  // Rename u_aoi to include "_dg0" to verify dbInst ID-based tracking rather
  // than name-suffix matching.
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(oai_db, nullptr);
  aoi_db->rename("user_sub_dg0_aoi");

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  std::vector<sta::Instance*> cands{
      db_network_->dbToSta(aoi_db),
      db_network_->dbToSta(oai_db),
  };
  EXPECT_TRUE(decomposer.isDecomposableInstance(cands[0]));

  // A pool without workers plans on the caller thread.
  utl::ThreadPool serial_pool(0);
  const std::vector<DecompPlan> serial_plans
      = planInstancesWithPool(decomposer, cands, 0.5e-12f, serial_pool, true);
  utl::ThreadPool shared_pool(4);
  const std::vector<DecompPlan> pool_plans
      = planInstancesWithPool(decomposer, cands, 0.5e-12f, shared_pool, true);
  ASSERT_EQ(serial_plans.size(), pool_plans.size());
  for (size_t i = 0; i < serial_plans.size(); ++i) {
    ASSERT_EQ(serial_plans[i].valid(), pool_plans[i].valid());
    EXPECT_FLOAT_EQ(serial_plans[i].slack_gain, pool_plans[i].slack_gain);
    ASSERT_EQ(serial_plans[i].nodes.size(), pool_plans[i].nodes.size());
    for (size_t n = 0; n < serial_plans[i].nodes.size(); ++n) {
      EXPECT_EQ(serial_plans[i].nodes[n].cell, pool_plans[i].nodes[n].cell);
    }
  }

  // Exercise PARALLEL_EVAL -sequence decompose across 4 worker threads!
  sta_->setThreadCount(4);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  resizer_.repairSetup(/*setup_margin=*/0.0,
                       /*repair_tns_end_percent=*/1.0,
                       /*max_passes=*/10,
                       /*max_iterations=*/5,
                       /*max_repairs_per_pass=*/10,
                       /*match_cell_footprint=*/false,
                       /*verbose=*/false,
                       /*sequence=*/{MoveType::kDecompose},
                       /*phases=*/"PARALLEL_EVAL",
                       /*path_group=*/"",
                       /*skip_pin_swap=*/false,
                       /*skip_gate_cloning=*/false,
                       /*skip_size_down_fanout=*/false,
                       /*skip_buffering=*/false,
                       /*skip_buffer_removal=*/false,
                       /*skip_buffer_to_inverters=*/false,
                       /*skip_last_gasp=*/false,
                       /*skip_vt_swap=*/false,
                       /*skip_crit_vt_swap=*/false);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after, wns_before + 5.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
}

TEST_F(DecomposeTest, LegacyMoveSequenceDecomposeCommitsAndImprovesSlack)
{
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));

  resizer_.repairSetup(/*setup_margin=*/0.0,
                       /*repair_tns_end_percent=*/1.0,
                       /*max_passes=*/10,
                       /*max_iterations=*/10,
                       /*max_repairs_per_pass=*/10,
                       /*match_cell_footprint=*/false,
                       /*verbose=*/false,
                       /*sequence=*/{MoveType::kDecompose},
                       /*phases=*/"LEGACY",
                       /*path_group=*/"",
                       /*skip_pin_swap=*/true,
                       /*skip_gate_cloning=*/true,
                       /*skip_size_down_fanout=*/true,
                       /*skip_buffering=*/true,
                       /*skip_buffer_removal=*/true,
                       /*skip_buffer_to_inverters=*/true,
                       /*skip_last_gasp=*/true,
                       /*skip_vt_swap=*/true,
                       /*skip_crit_vt_swap=*/true);

  int dg_cnt = 0;
  for (odb::dbInst* dbi : block_->getInsts()) {
    if (std::string(dbi->getName()).find("_dg") != std::string::npos) {
      ++dg_cnt;
    }
  }
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GE(dg_cnt, 1);
  EXPECT_GT(wns_after, wns_before + 5.0e-12f);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
}

TEST_F(DecomposeTest,
       EnforcesEffectiveDesignMaxCapTiedPinCapAndSharedFaninBatchCap)
{
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Cell* top_cell = db_network_->cell(db_network_->topInstance());
  sta::LibertyCell* buf_x4 = db_network_->findLibertyCell("BUF_X4");
  ASSERT_NE(top_cell, nullptr);
  ASSERT_NE(buf_x4, nullptr);

  // Warm the catalog first, then add 4 BUF_X4 loads onto n_aoi (~15 fF) while
  // upstream buffers b_c5..b_e5 stay lightly loaded (~3.6 fF). Setting a 9 fF
  // design-level max_capacitance leaves upstream input headroom positive while
  // blocking any candidate output driver on n_aoi via Resizer::outputMaxCap().
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  std::vector<sta::Instance*> extra_loads;
  for (int i = 0; i < 4; ++i) {
    const std::string lname = "u_m2_load_" + std::to_string(i);
    sta::Instance* ld
        = resizer_.makeInstance(buf_x4,
                                lname.c_str(),
                                db_network_->topInstance(),
                                odb::Point(10500, 2800 + i * 1400));
    sta_->connectPin(ld,
                     buf_x4->findLibertyPort("A"),
                     db_network_->dbToSta(block_->findNet("n_aoi")));
    extra_loads.push_back(ld);
  }
  ep_.estimateWireParasitics();
  sta_->setCapacitanceLimit(top_cell, sta::MinMax::max(), 9.0e-15f, sdc);
  sta_->updateTiming(true);

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  decomposer.prepareForPhase();
  EXPECT_FALSE(
      decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f).valid());

  // Raising design-level max_capacitance and calling prepareForPhase()
  // refreshes cached catalog scene views and re-enables decomposition.
  sta_->setCapacitanceLimit(top_cell, sta::MinMax::max(), 500.0e-15f, sdc);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_TRUE(
      decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f).valid());

  for (sta::Instance* ld : extra_loads) {
    sta_->disconnectPin(db_network_->findPin(ld, "A"));
    sta_->deleteInstance(ld);
  }

  // (b) Tied-pin & shared-fanin pre-CTS batch: downsize u_aoi to AOI222_X1 and
  // create a second violating AOI222_X1 cone sharing b_c5..b_e5 so each gate
  // individually fits upstream cap headroom while both together exceed it.
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  sta::LibertyCell* nand4_x4 = db_network_->findLibertyCell("NAND4_X4");
  sta::LibertyCell* oai_x4 = db_network_->findLibertyCell("OAI222_X4");
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(aoi_x1, nullptr);
  ASSERT_NE(nand4_x4, nullptr);
  ASSERT_NE(oai_x4, nullptr);
  ASSERT_NE(dff_x1, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(db_network_->dbToSta(aoi_db), aoi_x1, true));

  sta::Instance* top_inst = db_network_->topInstance();
  sta::Instance* u_aoi_b
      = resizer_.makeInstance(aoi_x1,
                              "u_aoi_b",
                              top_inst,
                              odb::Point(9500, 8400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_nand_b = resizer_.makeInstance(
      nand4_x4, "u_nand_b", top_inst, odb::Point(11000, 8400));
  sta::Instance* u_oai_b = resizer_.makeInstance(
      oai_x4, "u_oai_b", top_inst, odb::Point(12500, 8400));
  sta::Instance* u_ff_b = resizer_.makeInstance(
      dff_x1, "u_ff_b", top_inst, odb::Point(14000, 8400));
  sta::Net* n_aoi_b = sta_->makeNet("n_aoi_b", top_inst);
  sta::Net* n_nand_b = sta_->makeNet("n_nand_b", top_inst);
  sta::Net* n_d_b = sta_->makeNet("n_d_b", top_inst);
  sta::Net* n_q_b = sta_->makeNet("n_q_b", top_inst);
  const std::array<const char*, 6> aoi_ports{
      "A1",
      "A2",
      "B1",
      "B2",
      "C1",
      "C2",
  };
  const std::array<const char*, 6> b_nets{"c5", "e1", "e2", "e3", "e4", "e5"};
  for (size_t i = 0; i < 6; ++i) {
    sta_->connectPin(u_aoi_b,
                     aoi_x1->findLibertyPort(aoi_ports[i]),
                     db_network_->dbToSta(block_->findNet(b_nets[i])));
  }
  sta_->connectPin(u_aoi_b, aoi_x1->findLibertyPort("ZN"), n_aoi_b);
  sta_->connectPin(u_nand_b, nand4_x4->findLibertyPort("A1"), n_aoi_b);
  sta_->connectPin(u_nand_b,
                   nand4_x4->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e6")));
  sta_->connectPin(u_nand_b,
                   nand4_x4->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e7")));
  sta_->connectPin(u_nand_b,
                   nand4_x4->findLibertyPort("A4"),
                   db_network_->dbToSta(block_->findNet("e8")));
  sta_->connectPin(u_nand_b, nand4_x4->findLibertyPort("ZN"), n_nand_b);
  const std::array<sta::Net*, 6> oai_b_nets{
      n_nand_b,
      db_network_->dbToSta(block_->findNet("e9")),
      db_network_->dbToSta(block_->findNet("e6")),
      db_network_->dbToSta(block_->findNet("e10")),
      db_network_->dbToSta(block_->findNet("e7")),
      db_network_->dbToSta(block_->findNet("e8")),
  };
  for (size_t i = 0; i < 6; ++i) {
    sta_->connectPin(
        u_oai_b, oai_x4->findLibertyPort(aoi_ports[i]), oai_b_nets[i]);
  }
  sta_->connectPin(u_oai_b, oai_x4->findLibertyPort("ZN"), n_d_b);
  sta_->connectPin(u_ff_b, dff_x1->findLibertyPort("D"), n_d_b);
  sta_->connectPin(
      u_ff_b, dff_x1->findLibertyPort("CK"), db_network_->findNet("clk"));
  sta_->connectPin(u_ff_b, dff_x1->findLibertyPort("Q"), n_q_b);

  resizer_.setDontTouch(db_network_->dbToSta(block_->findInst("u_nand")), true);
  resizer_.setDontTouch(db_network_->dbToSta(block_->findInst("u_oai")), true);
  resizer_.setDontTouch(u_nand_b, true);
  resizer_.setDontTouch(u_oai_b, true);

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  decomposer.prepareForPhase();
  const DecompPlan p1 = decomposer.planInstance(
      db_network_->dbToSta(aoi_db), 0.5e-12f, /*skew_safe=*/true);
  const DecompPlan p2
      = decomposer.planInstance(u_aoi_b, 0.5e-12f, /*skew_safe=*/true);
  ASSERT_TRUE(p1.valid());
  ASSERT_TRUE(p2.valid());

  const std::array<const char*, 6> drv_names{
      "b_c5",
      "b_e1",
      "b_e2",
      "b_e3",
      "b_e4",
      "b_e5",
  };
  std::array<float, 6> pre_loads{};
  for (size_t i = 0; i < 6; ++i) {
    sta::Pin* zp = db_network_->findPin(
        db_network_->dbToSta(block_->findInst(drv_names[i])), "Z");
    pre_loads[i] = sta_->graphDelayCalc()->loadCap(
        zp, sta_->cmdScene(), sta::MinMax::max());
  }

  size_t best_idx = 0;
  float best_d_cap = 0.0f;
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    committer.beginJournal();
    Target t;
    t.driver_pin
        = db_network_->findPin(db_network_->dbToSta(aoi_db), p1.orig_out_port);
    DecomposeCandidate c(resizer_, t, decomposer, p1);
    ASSERT_TRUE(committer.commit(c).accepted);
    ep_.updateParasitics();
    for (size_t i = 0; i < 6; ++i) {
      sta::Pin* zp = db_network_->findPin(
          db_network_->dbToSta(block_->findInst(drv_names[i])), "Z");
      const float post = sta_->graphDelayCalc()->loadCap(
          zp, sta_->cmdScene(), sta::MinMax::max());
      if (post - pre_loads[i] > best_d_cap) {
        best_d_cap = post - pre_loads[i];
        best_idx = i;
      }
    }
    committer.restoreJournal();
  }
  ASSERT_NE(block_->findInst("u_aoi"), nullptr);
  ASSERT_NE(block_->findInst("u_aoi_b"), nullptr);
  ASSERT_GT(best_d_cap, 0.1e-15f);

  sta::Instance* tight_inst
      = db_network_->dbToSta(block_->findInst(drv_names[best_idx]));
  sta::LibertyCell* buf_x8 = db_network_->findLibertyCell("BUF_X8");
  ASSERT_NE(buf_x8, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(tight_inst, buf_x8, true));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta::Pin* tight_zp = db_network_->findPin(tight_inst, "Z");
  const float tight_pre = sta_->graphDelayCalc()->loadCap(
      tight_zp, sta_->cmdScene(), sta::MinMax::max());
  const float cap_limit = tight_pre + best_d_cap * 1.4f;
  sta_->setCapacitanceLimit(
      db_network_->cell(tight_inst), sta::MinMax::max(), cap_limit, sdc);
  sta_->updateTiming(true);
  ASSERT_NEAR(resizer_.maxCapIncrease(tight_zp), best_d_cap * 1.4f, 0.05e-15f);

  {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.setup_slack_margin = 0.0;
    config.max_iterations = 1;
    SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    while (!policy.converged()) {
      policy.iterate();
    }
    policy.finish();
    ep_.updateParasitics();
  }

  const float post_load = sta_->graphDelayCalc()->loadCap(
      tight_zp, sta_->cmdScene(), sta::MinMax::max());
  EXPECT_LE(post_load, cap_limit + 0.15e-15f);
  EXPECT_NE(block_->findInst("u_aoi") == nullptr,
            block_->findInst("u_aoi_b") == nullptr);
}

TEST_F(DecomposeTest,
       CoversMux2ReversedOrderDetailedRoutingSkipUnreachedEdgeAndIdLifecycle)
{
  // (a) Reversed-order 3-input MUX2 ((!S & B) | (S & A), mask 0xd8) is treated
  // as a fast 2-stack primitive rather than a decomposable complex gate.
  sta::LibertyCell* mux2_x1 = db_network_->findLibertyCell("MUX2_X1");
  ASSERT_NE(mux2_x1, nullptr);
  sta::LibertyPort* mux_z = mux2_x1->findLibertyPort("Z");
  ASSERT_NE(mux_z, nullptr);
  sta::FuncExpr* orig_mux_fn = mux_z->function()->copy();
  sta::LibertyPort* p_a = mux2_x1->findLibertyPort("A");
  sta::LibertyPort* p_b = mux2_x1->findLibertyPort("B");
  sta::LibertyPort* p_s = mux2_x1->findLibertyPort("S");
  sta::FuncExpr* rev_mux_fn = sta::FuncExpr::makeOr(
      sta::FuncExpr::makeAnd(
          sta::FuncExpr::makeNot(sta::FuncExpr::makePort(p_s)),
          sta::FuncExpr::makePort(p_b)),
      sta::FuncExpr::makeAnd(sta::FuncExpr::makePort(p_s),
                             sta::FuncExpr::makePort(p_a)));
  mux_z->setFunction(rev_mux_fn);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isEligibleCell(mux2_x1));
  mux_z->setFunction(orig_mux_fn);

  // (b) Negative rise-only input delay leaves fall arrival unreached; planner
  // must preserve the unreached sentinel rather than fabricating a 0.0 ns fall
  // arrival that dominates a negative rise arrival!
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  sta::Pin* in1_pin = db_network_->findPin("in1");
  ASSERT_NE(clk, nullptr);
  ASSERT_NE(in1_pin, nullptr);
  // Clear default all-transition input delay on in1 and set rise-only -0.15 ns.
  sta_->removeInputDelay(in1_pin,
                         sta::RiseFallBoth::riseFall(),
                         clk,
                         sta::RiseFall::rise(),
                         sta::MinMaxAll::all(),
                         sdc);
  sta_->setInputDelay(in1_pin,
                      sta::RiseFallBoth::rise(),
                      clk,
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      -0.15e-9f,
                      sdc);
  sta_->updateTiming(true);
  sta::Vertex* in1_v = sta_->graph()->pinDrvrVertex(in1_pin);
  ASSERT_NE(in1_v, nullptr);
  const float in1_rise_arr = sta::delayAsFloat(sta_->arrival(
      in1_v, sta::RiseFallBoth::rise(), sta_->scenes(), sta::MinMax::max()));
  const float in1_fall_arr = sta::delayAsFloat(sta_->arrival(
      in1_v, sta::RiseFallBoth::fall(), sta_->scenes(), sta::MinMax::max()));
  EXPECT_LT(in1_rise_arr, -0.10e-9f);
  EXPECT_GT(in1_rise_arr, -1.0f);
  EXPECT_GE(std::abs(in1_fall_arr), 1.0e19f);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  const DecompPlan edge_plan
      = decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f);
  EXPECT_TRUE(edge_plan.valid());

  // (c) Detailed-routing parasitics cleanly skips SetupDecomposePolicy without
  // aborting multi-phase pipelines.
  ep_.setParasiticsSrc(est::ParasiticsSrc::kDetailedRouting);
  {
    testing::internal::CaptureStdout();
    MoveCommitter drt_committer(resizer_);
    drt_committer.init();
    RepairSetupContext drt_context(resizer_);
    OptimizerRunConfig drt_cfg;
    SetupDecomposePolicy drt_policy(
        resizer_, drt_committer, drt_context, drt_cfg);
    EXPECT_TRUE(drt_policy.start());
    EXPECT_TRUE(drt_policy.converged());
    const std::string drt_log = testing::internal::GetCapturedStdout();
    EXPECT_NE(drt_log.find("RSZ-0112"), std::string::npos);
  }
  ep_.setParasiticsSrc(est::ParasiticsSrc::kPlacement);

  // Verify decomposed_inst_ids_ erases destroyed *_dg* IDs via inDbInstDestroy
  // so recycled dbIds remain eligible.
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(edge_plan, created));
  ASSERT_FALSE(created.empty());
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);

  sta::LibertyCell* aoi_x4 = db_network_->findLibertyCell("AOI222_X4");
  ASSERT_NE(aoi_x4, nullptr);
  sta::Instance* dg0 = created[0];
  odb::dbInst* dg0_db = db_network_->staToDb(dg0);
  ASSERT_NE(dg0_db, nullptr);
  const uint32_t old_id = dg0_db->getId();
  EXPECT_FALSE(decomposer.isDecomposableInstance(dg0));
  odb::dbInst::destroy(dg0_db);

  sta::Instance* reused = resizer_.makeInstance(aoi_x4,
                                                "u_reused_user_aoi",
                                                db_network_->topInstance(),
                                                odb::Point(0, 0));
  ASSERT_NE(reused, nullptr);
  odb::dbInst* reused_db = db_network_->staToDb(reused);
  ASSERT_NE(reused_db, nullptr);
  EXPECT_EQ(reused_db->getId(), old_id);
  const std::array<const char*, 6> reused_ports{
      "A1",
      "A2",
      "B1",
      "B2",
      "C1",
      "C2",
  };
  const std::array<const char*, 6> reused_nets{
      "c5",
      "e1",
      "e2",
      "e3",
      "e4",
      "e5",
  };
  for (size_t i = 0; i < reused_ports.size(); ++i) {
    sta_->connectPin(reused,
                     aoi_x4->findLibertyPort(reused_ports[i]),
                     db_network_->dbToSta(block_->findNet(reused_nets[i])));
  }
  sta::Net* n_reused = sta_->makeNet("n_reused", db_network_->topInstance());
  sta_->connectPin(reused, aoi_x4->findLibertyPort("ZN"), n_reused);
  EXPECT_TRUE(decomposer.isDecomposableInstance(reused));
}

TEST_F(DecomposeTest, PreservesHierarchicalModNetsUnderDecomposition)
{
  odb::dbModule* sub_mod = odb::dbModule::create(block_, "SubMod");
  odb::dbModInst* sub_inst
      = odb::dbModInst::create(block_->getTopModule(), sub_mod, "u_sub_dg0");
  ASSERT_NE(sub_mod, nullptr);
  ASSERT_NE(sub_inst, nullptr);

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sub_mod->addInst(aoi_db);
  ASSERT_TRUE(aoi_db->rename("u_sub_dg0/u_aoi"));

  // Wire every signal pin of u_aoi cleanly across the SubMod boundary so the
  // netlist satisfies checkAxioms() before and after decomposition.
  struct PortSpec
  {
    const char* pin_name;
    const char* port_name;
    odb::dbIoType io_type;
  };
  const std::array<PortSpec, 7> port_specs{
      PortSpec{
          .pin_name = "A1",
          .port_name = "mod_c5",
          .io_type = odb::dbIoType::INPUT,
      },
      PortSpec{
          .pin_name = "A2",
          .port_name = "mod_e1",
          .io_type = odb::dbIoType::INPUT,
      },
      PortSpec{
          .pin_name = "B1",
          .port_name = "mod_e2",
          .io_type = odb::dbIoType::INPUT,
      },
      PortSpec{
          .pin_name = "B2",
          .port_name = "mod_e3",
          .io_type = odb::dbIoType::INPUT,
      },
      PortSpec{
          .pin_name = "C1",
          .port_name = "mod_e4",
          .io_type = odb::dbIoType::INPUT,
      },
      PortSpec{
          .pin_name = "C2",
          .port_name = "mod_e5",
          .io_type = odb::dbIoType::INPUT,
      },
      PortSpec{
          .pin_name = "ZN",
          .port_name = "mod_n_aoi",
          .io_type = odb::dbIoType::OUTPUT,
      },
  };

  std::unordered_map<std::string, odb::dbModNet*> sub_mod_nets;
  for (const PortSpec& spec : port_specs) {
    odb::dbITerm* iterm = aoi_db->findITerm(spec.pin_name);
    ASSERT_NE(iterm, nullptr);
    odb::dbModNet* top_mn = iterm->getModNet();
    ASSERT_NE(top_mn, nullptr);

    odb::dbModBTerm* bterm = odb::dbModBTerm::create(sub_mod, spec.port_name);
    ASSERT_NE(bterm, nullptr);
    bterm->setIoType(spec.io_type);
    odb::dbModNet* sub_mn = odb::dbModNet::create(sub_mod, spec.port_name);
    ASSERT_NE(sub_mn, nullptr);
    bterm->connect(sub_mn);

    odb::dbModITerm* miterm
        = odb::dbModITerm::create(sub_inst, spec.port_name, bterm);
    ASSERT_NE(miterm, nullptr);
    miterm->connect(top_mn);

    iterm->disconnectDbModNet();
    iterm->connect(sub_mn);
    sub_mod_nets.emplace(spec.port_name, sub_mn);
  }
  db_network_->registerHierModule(db_network_->dbToSta(sub_mod));
  ASSERT_EQ(db_network_->checkAxioms(), 0);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan
      = decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f);
  ASSERT_TRUE(plan.valid());
  ASSERT_GT(plan.nodes.size(), 1U);

  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(plan, created));
  ASSERT_EQ(created.size(), plan.nodes.size());

  std::unordered_set<odb::dbModNet*> seen_boundary_mod_nets;
  std::unordered_set<std::string> created_local_names;
  std::unordered_set<std::string> internal_local_net_names;
  for (sta::Instance* c_inst : created) {
    odb::dbInst* c_db = db_network_->staToDb(c_inst);
    ASSERT_NE(c_db, nullptr);
    EXPECT_EQ(c_db->getModule(), sub_mod);
    created_local_names.insert(db_network_->name(c_inst));
    for (odb::dbITerm* it : c_db->getITerms()) {
      if (it->getSigType().isSupply()) {
        continue;
      }
      if (odb::dbModNet* mn = it->getModNet()) {
        seen_boundary_mod_nets.insert(mn);
      } else if (odb::dbNet* fn = it->getNet()) {
        internal_local_net_names.insert(
            db_network_->name(db_network_->dbToSta(fn)));
      }
    }
  }
  for (const auto& [port_name, mn] : sub_mod_nets) {
    EXPECT_TRUE(seen_boundary_mod_nets.contains(mn)) << port_name;
  }
  EXPECT_EQ(internal_local_net_names.size(), plan.nodes.size() - 1U);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();

  // Flat-only intra-module internal nets satisfy checkAxioms() with zero
  // violations and zero lint warnings.
  EXPECT_EQ(db_network_->checkAxioms(), 0);

  // Hierarchical write_verilog emits every created gate and flat-only internal
  // net inside SubMod without leaking them into top.
  const std::filesystem::path vlog_path
      = std::filesystem::path(testing::TempDir())
        / "decompose_preserves_hier_modnets.v";
  sta::writeVerilog(vlog_path.c_str(), false, {}, sta_->network());
  std::ifstream vlog_in(vlog_path);
  ASSERT_TRUE(vlog_in.is_open());
  const std::string verilog((std::istreambuf_iterator<char>(vlog_in)),
                            std::istreambuf_iterator<char>());
  vlog_in.close();
  std::filesystem::remove(vlog_path);

  const size_t sub_start = verilog.find("module SubMod (");
  ASSERT_NE(sub_start, std::string::npos);
  const size_t sub_end = verilog.find("endmodule", sub_start);
  ASSERT_NE(sub_end, std::string::npos);
  const std::string sub_verilog
      = verilog.substr(sub_start, sub_end - sub_start);

  const size_t top_start = verilog.find("module top (");
  ASSERT_NE(top_start, std::string::npos);
  const size_t top_end = verilog.find("endmodule", top_start);
  ASSERT_NE(top_end, std::string::npos);
  const std::string top_verilog
      = verilog.substr(top_start, top_end - top_start);

  EXPECT_EQ(sub_verilog.find(" u_aoi ("), std::string::npos);
  for (const PortSpec& spec : port_specs) {
    EXPECT_NE(sub_verilog.find(spec.port_name), std::string::npos)
        << spec.port_name;
    EXPECT_NE(top_verilog.find(std::string(".") + spec.port_name + "("),
              std::string::npos)
        << spec.port_name;
  }
  for (const std::string& inst_name : created_local_names) {
    EXPECT_NE(sub_verilog.find(" " + inst_name + " ("), std::string::npos)
        << inst_name;
    EXPECT_EQ(top_verilog.find(inst_name), std::string::npos) << inst_name;
  }
  for (const std::string& net_name : internal_local_net_names) {
    EXPECT_NE(sub_verilog.find("wire " + net_name + ";"), std::string::npos)
        << net_name;
    EXPECT_NE(sub_verilog.find("(" + net_name + ")"), std::string::npos)
        << net_name;
    EXPECT_EQ(top_verilog.find(net_name), std::string::npos) << net_name;
  }
  EXPECT_NE(top_verilog.find("SubMod u_sub_dg0 ("), std::string::npos);
}

TEST_F(DecomposeTest, DecomposesInstanceWithModuleSupplyModNets)
{
  odb::dbModule* sub_mod = odb::dbModule::create(block_, "SupplySubMod");
  odb::dbModInst* sub_inst
      = odb::dbModInst::create(block_->getTopModule(), sub_mod, "u_supply_sub");
  ASSERT_NE(sub_mod, nullptr);
  ASSERT_NE(sub_inst, nullptr);

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sub_mod->addInst(aoi_db);

  odb::dbModNet* mod_vpwr = odb::dbModNet::create(sub_mod, "VPWR");
  odb::dbModNet* mod_vgnd = odb::dbModNet::create(sub_mod, "VGND");
  odb::dbNet* vdd_flat = odb::dbNet::create(block_, "VDD_HIER_FLAT");
  vdd_flat->setSigType(odb::dbSigType::POWER);
  vdd_flat->setSpecial();
  aoi_db->findITerm("VDD")->connect(vdd_flat);
  aoi_db->findITerm("VDD")->connect(mod_vpwr);
  // Connect VSS only to a hierarchical dbModNet (no flat dbNet) to verify
  // module-only supply connections do not block decomposition.
  aoi_db->findITerm("VSS")->connect(mod_vgnd);
  ASSERT_EQ(aoi_db->findITerm("VDD")->getModNet(), mod_vpwr);
  ASSERT_EQ(aoi_db->findITerm("VSS")->getNet(), nullptr);
  ASSERT_EQ(aoi_db->findITerm("VSS")->getModNet(), mod_vgnd);

  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan
      = decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f);
  ASSERT_TRUE(plan.valid());

  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(plan, created));
  ASSERT_FALSE(created.empty());
  for (sta::Instance* c_inst : created) {
    odb::dbInst* c_db = db_network_->staToDb(c_inst);
    ASSERT_NE(c_db, nullptr);
    EXPECT_EQ(c_db->getModule(), sub_mod);
    // Supplies are left to the existing flow.
    for (const char* supply : {"VDD", "VSS"}) {
      odb::dbITerm* supply_it = c_db->findITerm(supply);
      ASSERT_NE(supply_it, nullptr);
      EXPECT_EQ(supply_it->getNet(), nullptr);
      EXPECT_EQ(supply_it->getModNet(), nullptr);
    }
  }
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
  expectNoDuplicateFaninNets();
}

TEST_F(DecomposeTest, EvaluatesAllSupergateDriveVariantsAndTiedPinCapBudget)
{
  // (a) A victim with tied inputs (u_aoi A2, B1 and C1 on b_e1/Z) is not
  // decomposed, with or without cap headroom on the shared fanin.
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  ASSERT_NE(aoi_x1, nullptr);
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(resizer_.replaceCell(aoi_inst, aoi_x1, true));
  for (const char* tied_p : {"B1", "C1"}) {
    sta_->disconnectPin(db_network_->findPin(aoi_inst, tied_p));
    sta_->connectPin(aoi_inst,
                     aoi_x1->findLibertyPort(tied_p),
                     db_network_->dbToSta(block_->findNet("e1")));
  }
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  sta::Instance* b_e1_inst = db_network_->dbToSta(block_->findInst("b_e1"));
  sta::LibertyCell* buf_x8 = db_network_->findLibertyCell("BUF_X8");
  ASSERT_NE(buf_x8, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(b_e1_inst, buf_x8, true));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta::Pin* e1_z = db_network_->findPin(b_e1_inst, "Z");
  const float e1_pre = sta_->graphDelayCalc()->loadCap(
      e1_z, sta_->cmdScene(), sta::MinMax::max());
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  // Allow +1.2 fF total on b_e1/Z (~0.4 fF per tied pin).
  const float tied_limit = e1_pre + 1.2e-15f;
  sta_->setCapacitanceLimit(
      db_network_->cell(b_e1_inst), sta::MinMax::max(), tied_limit, sdc);
  sta_->updateTiming(true);
  ASSERT_NEAR(resizer_.maxCapIncrease(e1_z), 1.2e-15f, 0.2e-15f);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  EXPECT_FALSE(
      decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false).valid());
  sta_->setCapacitanceLimit(
      db_network_->cell(b_e1_inst), sta::MinMax::max(), 1.0e-12f, sdc);
  sta_->updateTiming(true);
  EXPECT_FALSE(
      decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false).valid());

  // (b) >6 swappable drive variants on g1 (NOR4): load 6 weaker intermediate
  // drives plus a fast strong drive NOR4_DRV7 (index >= 7 in getSwappableCells)
  // within the 2.5x pre-CTS area cap so linear baseline scoring evaluates all
  // variants instead of truncating at 6.
  const std::filesystem::path tmp_dir = testing::TempDir();
  const std::filesystem::path drv_lib = tmp_dir / "nor4_drives.lib";
  const std::filesystem::path drv_lef = tmp_dir / "nor4_drives.lef";
  const std::string nor4_fp
      = db_network_->findLibertyCell("NOR4_X1")->footprint();
  {
    std::ofstream lib_os(drv_lib);
    std::ofstream lef_os(drv_lef);
    lib_os << R"LIB(library (Nor4Drives) {
  technology (cmos); delay_model : table_lookup;
  time_unit : "1ns"; leakage_power_unit : "1nW"; voltage_unit : "1V";
  current_unit : "1mA"; pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1,ff);
  nom_process : 1.0; nom_temperature : 25.0; nom_voltage : 1.1;
  default_max_transition : 0.20;
  lu_table_template(T2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.001, 0.200"); index_2 ("0.100, 60.000");
  }
)LIB";
    lef_os << "VERSION 5.7 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n";
    for (int d = 1; d <= 7; ++d) {
      const int sites = 5 + (d - 1) / 2;
      const double w = 0.19 * sites;
      const double area = w * 1.4;
      const bool fast = (d == 7);
      const char* tvals = fast ? "(\"0.001, 0.002\", \"0.001, 0.002\")"
                               : "(\"0.060, 0.160\", \"0.090, 0.210\")";
      lib_os << "  cell (NOR4_DRV" << d << ") {\n"
             << "    area : " << area << ";\n"
             << "    cell_footprint : \"" << nor4_fp << "\";\n"
             << "    cell_leakage_power : " << (20.0 + d * 2.0) << ";\n"
             << "    pg_pin(VDD) { voltage_name : VDD; pg_type : "
                "primary_power; }\n"
             << "    pg_pin(VSS) { voltage_name : VSS; pg_type : "
                "primary_ground; }\n";
      for (const char* p : {"A1", "A2", "A3", "A4"}) {
        lib_os << "    pin (" << p
               << ") { direction : input; capacitance : 1.0; }\n";
      }
      lib_os << "    pin (ZN) { direction : output; max_capacitance : 90.0;\n"
             << "      function : \"!(((A1 | A2) | A3) | A4)\";\n";
      for (const char* p : {"A1", "A2", "A3", "A4"}) {
        lib_os << "      timing () { related_pin : \"" << p
               << "\"; timing_sense : negative_unate;\n"
               << "        cell_rise(T2) { values " << tvals << "; }\n"
               << "        cell_fall(T2) { values " << tvals << "; }\n"
               << "        rise_transition(T2) { values " << tvals << "; }\n"
               << "        fall_transition(T2) { values " << tvals << "; }\n"
               << "      }\n";
      }
      lib_os << "    }\n  }\n";
      lef_os << "MACRO NOR4_DRV" << d << "\n"
             << "  CLASS CORE ; ORIGIN 0 0 ; SIZE " << w
             << " BY 1.4 ; SYMMETRY X Y ;\n"
             << "  SITE FreePDK45_38x28_10R_NP_162NW_34O ;\n"
             << "  PIN A1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; "
                "RECT 0.05 0.4 0.1 0.7 ; END END A1\n"
             << "  PIN A2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; "
                "RECT 0.15 0.4 0.2 0.7 ; END END A2\n"
             << "  PIN A3 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; "
                "RECT 0.25 0.4 0.3 0.7 ; END END A3\n"
             << "  PIN A4 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; "
                "RECT 0.35 0.4 0.4 0.7 ; END END A4\n"
             << "  PIN ZN DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; "
                "RECT 0.45 0.4 0.5 0.7 ; END END ZN\n"
             << "  PIN VDD DIRECTION INOUT ; USE POWER ; PORT LAYER metal1 ; "
                "RECT 0 1.3 "
             << w << " 1.4 ; END END VDD\n"
             << "  PIN VSS DIRECTION INOUT ; USE GROUND ; PORT LAYER metal1 ; "
                "RECT 0 0.0 "
             << w << " 0.1 ; END END VSS\n"
             << "END NOR4_DRV" << d << "\n";
    }
    lib_os << "}\n";
    lef_os << "END LIBRARY\n";
  }
  ASSERT_NE(loadLibaryLef(db_->getTech(), "Nor4Drives", drv_lef.string()),
            nullptr);
  ASSERT_NE(readLiberty(drv_lib.string()), nullptr);
  if (odb::dbDoubleProperty* prop
      = odb::dbDoubleProperty::find(block_, "limit_sizing_area")) {
    prop->setValue(10.0);
  } else {
    odb::dbDoubleProperty::create(block_, "limit_sizing_area", 10.0);
  }
  if (odb::dbDoubleProperty* prop
      = odb::dbDoubleProperty::find(block_, "limit_sizing_leakage")) {
    prop->setValue(10.0);
  } else {
    odb::dbDoubleProperty::create(block_, "limit_sizing_leakage", 10.0);
  }

  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(oai_db, nullptr);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  for (const char* p : {"A1", "A2", "B1", "B2", "C1", "C2", "ZN"}) {
    sta_->disconnectPin(db_network_->findPin(oai_inst, p));
  }
  sta_->deleteInstance(oai_inst);

  sta::LibertyCell* nor4_x1 = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_x2 = db_network_->findLibertyCell("NAND3_X2");
  sta::Instance* u_sg1
      = resizer_.makeInstance(nor4_x1,
                              "u_sg1",
                              db_network_->topInstance(),
                              odb::Point(11000, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_sg2
      = resizer_.makeInstance(nand3_x2,
                              "u_sg2",
                              db_network_->topInstance(),
                              odb::Point(12500, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_mid = sta_->makeNet("n_m5_mid", db_network_->topInstance());
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(block_->findNet("n_nand")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e6")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e7")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A4"),
                   db_network_->dbToSta(block_->findNet("e8")));
  sta_->connectPin(u_sg1, nor4_x1->findLibertyPort("ZN"), n_mid);
  sta_->connectPin(u_sg2, nand3_x2->findLibertyPort("A1"), n_mid);
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e9")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e10")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("ZN"),
                   db_network_->dbToSta(block_->findNet("n_d")));
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  decomposer.prepareForPhase();
  // Measure slack when simply upsizing u_sg1 to NOR4_DRV7; any accepted
  // supergate plan must actually outscore that swappable baseline!
  sta::LibertyCell* nor4_drv7 = db_network_->findLibertyCell("NOR4_DRV7");
  ASSERT_NE(nor4_drv7, nullptr);
  ASSERT_GT(resizer_.getSwappableCells(nor4_x1).size(), 6U);
  const DecompPlan sg_plan = decomposer.planInstance(
      u_sg1, 1.0e-12f, true, /*allow_supergate=*/true);
  if (sg_plan.valid() && sg_plan.sink_inst != nullptr) {
    ASSERT_TRUE(resizer_.replaceCell(u_sg1, nor4_drv7, true));
    ep_.estimateWireParasitics();
    sta_->updateTiming(true);
    const float drv7_wns
        = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
    ASSERT_TRUE(resizer_.replaceCell(u_sg1, nor4_x1, true));
    ep_.estimateWireParasitics();
    sta_->updateTiming(true);

    std::vector<sta::Instance*> sg_created;
    ASSERT_TRUE(decomposer.applyPlan(sg_plan, sg_created));
    ep_.estimateWireParasitics();
    sta_->updateTiming(true);
    const float sg_wns
        = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
    EXPECT_GE(sg_wns, drv7_wns - 1.0e-12f);
  }
}

TEST_F(DecomposeTest, SkipsLibraryLevelDisabledTimingArcsAndRestoresOnUnset)
{
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  ASSERT_NE(sdc, nullptr);
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(oai_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);

  sta::LibertyCell* oai_cell = db_network_->findLibertyCell("OAI222_X4");
  ASSERT_NE(oai_cell, nullptr);
  sta_->disable(oai_cell,
                oai_cell->findLibertyPort("A1"),
                oai_cell->findLibertyPort("ZN"),
                sdc);

  const std::vector<const char*> disabled_prims{
      "NAND2_X1",
      "NAND2_X2",
      "NAND2_X4",
      "NAND2_X1_LVT",
      "NAND2_X2_LVT",
      "NAND2_X4_LVT",
      "NOR2_X1",
      "NOR2_X2",
      "NOR2_X4",
      "NOR2_X1_LVT",
      "NOR2_X2_LVT",
      "NOR2_X4_LVT",
  };
  std::unordered_set<const sta::LibertyCell*> disabled_set;
  for (const char* cname : disabled_prims) {
    if (sta::LibertyCell* c = db_network_->findLibertyCell(cname)) {
      sta_->disable(c, c->findLibertyPort("A1"), c->findLibertyPort("ZN"), sdc);
      disabled_set.insert(c);
    }
  }
  sta_->updateTiming(true);
  decomposer.prepareForPhase();

  // Victim whose LibertyCell has disabled timing arcs must not be decomposed.
  EXPECT_FALSE(decomposer.isDecomposableInstance(oai_inst));
  EXPECT_FALSE(decomposer.planInstance(oai_inst, 0.5e-12f).valid());

  // Catalog must exclude library-disabled NAND2/NOR2 cells even after warming.
  const DecompPlan aoi_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  if (aoi_plan.valid()) {
    for (const DecompNode& node : aoi_plan.nodes) {
      EXPECT_EQ(disabled_set.count(node.cell), 0U) << node.cell->name();
    }
  }

  // Library-port disable also blocks victim eligibility.
  sta::LibertyCell* aoi_cell = db_network_->findLibertyCell("AOI222_X4");
  ASSERT_NE(aoi_cell, nullptr);
  sta_->disable(aoi_cell->findLibertyPort("A1"), sdc);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  sta_->removeDisable(aoi_cell->findLibertyPort("A1"), sdc);

  // unset_disable_timing leaves an empty DisabledCellPorts entry in OpenSTA;
  // verify eligibility and catalog primitives are cleanly restored.
  sta_->removeDisable(oai_cell,
                      oai_cell->findLibertyPort("A1"),
                      oai_cell->findLibertyPort("ZN"),
                      sdc);
  for (const char* cname : disabled_prims) {
    if (sta::LibertyCell* c = db_network_->findLibertyCell(cname)) {
      sta_->removeDisable(
          c, c->findLibertyPort("A1"), c->findLibertyPort("ZN"), sdc);
    }
  }
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.isDecomposableInstance(oai_inst));
  EXPECT_TRUE(decomposer.planInstance(oai_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, SkipsVictimsWithDisabledClockGatingChecks)
{
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  LogicDecomposer decomposer(resizer_);

  // Instance-, pin-, and cell-level set_disable_clock_gating_check protect
  // victim cells and exclude disabled library primitives.
  sta::Instance* aoi_sta = db_network_->dbToSta(aoi_db);
  sta_->disableClockGatingCheck(aoi_sta, sta_->cmdMode()->sdc());
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_sta));
  EXPECT_FALSE(decomposer.planInstance(aoi_sta, 0.1e-12f).valid());
  sta_->removeDisableClockGatingCheck(aoi_sta, sta_->cmdMode()->sdc());
  sta::Pin* aoi_a1 = db_network_->findPin(aoi_sta, "A1");
  ASSERT_NE(aoi_a1, nullptr);
  sta_->disableClockGatingCheck(aoi_a1, sta_->cmdMode()->sdc());
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_sta));
  sta_->removeDisableClockGatingCheck(aoi_a1, sta_->cmdMode()->sdc());
  sta::LibertyCell* aoi_lib = db_network_->libertyCell(aoi_sta);
  ASSERT_NE(aoi_lib, nullptr);
  sta_->disableClockGatingCheck(aoi_lib, sta_->cmdMode()->sdc());
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_sta));
  sta_->removeDisableClockGatingCheck(aoi_lib, sta_->cmdMode()->sdc());
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_sta));
}

TEST_F(
    DecomposeTest,
    OptimizerReportsDecomposeFixesWhenLegacyFindsCleanDesignAndRecountsUndoArea)
{
  // (a) MoveCommitter::restoreJournal() recounts Resizer::design_area_ after
  // rolling back an ECO decomposition under -max_utilization.
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  ASSERT_NE(aoi_x1, nullptr);
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(resizer_.replaceCell(aoi_inst, aoi_x1, true));
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  {
    LogicDecomposer decomposer(resizer_);
    decomposer.prepareForPhase();
    const DecompPlan plan
        = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false);
    ASSERT_TRUE(plan.valid());
    ASSERT_GT(plan.area_delta, 0.0f);
    const double core_area = block_->getCoreArea().area()
                             * resizer_.dbuToMeters(1)
                             * resizer_.dbuToMeters(1);
    resizer_.setMaxUtilization(resizer_.utilization()
                               + (1.2 * plan.area_delta) / core_area);
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    committer.beginJournal();
    Target target;
    target.driver_pin = db_network_->findPin(aoi_inst, plan.orig_out_port);
    DecomposeCandidate cand1(resizer_, target, decomposer, plan);
    ASSERT_TRUE(committer.commit(cand1).accepted);
    committer.restoreJournal();

    // Without recounting design_area_ on restoreJournal(), a subsequent move of
    // +1.0 * area_delta would exceed the +1.2 * area_delta budget and fail.
    aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
    ASSERT_NE(aoi_inst, nullptr);
    committer.beginJournal();
    target.driver_pin = db_network_->findPin(aoi_inst, plan.orig_out_port);
    DecomposeCandidate cand2(resizer_, target, decomposer, plan);
    EXPECT_TRUE(committer.commit(cand2).accepted);
    committer.restoreJournal();
  }
  resizer_.setMaxUtilization(0.0);

  // (b) When DECOMPOSE fixes all setup violations in `-phases "DECOMPOSE
  // LEGACY"`, repairSetup returns true and emits RSZ-0440 (regime, passes and
  // WNS), the RSZ-0111 move total and the final summary row; a subsequent
  // call on the already-clean design returns false.
  const float cur_wns = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(cur_wns, -20.0e-12f);
  const float tuned_period = 0.20e-9f - cur_wns - 8.0e-12f;
  sta::Pin* clk_pin = db_network_->findPin("clk");
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  const sta::FloatSeq tuned_wf{0.0f, tuned_period * 0.5f};
  sta_->makeClock(
      "clk", clk_pins, false, tuned_period, tuned_wf, "", sta_->cmdMode());
  sta_->updateTiming(true);
  ASSERT_LT(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())), -1.0e-12f);

  testing::internal::CaptureStdout();
  const bool modified1
      = resizer_.repairSetup(0.0,
                             1.0,
                             100,
                             -1,
                             1,
                             false,
                             false,
                             {MoveType::kBuffer, MoveType::kSizeUp},
                             "DECOMPOSE LEGACY",
                             "",
                             false,
                             false,
                             false,
                             false,
                             false,
                             false,
                             false,
                             false,
                             false);
  const std::string log1 = testing::internal::GetCapturedStdout();
  EXPECT_TRUE(modified1);
  EXPECT_GE(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())), 0.0f);
  EXPECT_NE(log1.find("RSZ-0440"), std::string::npos);
  EXPECT_NE(log1.find("RSZ-0111"), std::string::npos);
  EXPECT_NE(log1.find("final"), std::string::npos);

  testing::internal::CaptureStdout();
  const bool modified2
      = resizer_.repairSetup(0.0,
                             1.0,
                             100,
                             -1,
                             1,
                             false,
                             false,
                             {MoveType::kBuffer, MoveType::kSizeUp},
                             "DECOMPOSE LEGACY",
                             "",
                             false,
                             false,
                             false,
                             false,
                             false,
                             false,
                             false,
                             false,
                             false);
  const std::string log2 = testing::internal::GetCapturedStdout();
  EXPECT_FALSE(modified2);
  EXPECT_EQ(log2.find("RSZ-0440"), std::string::npos);
  EXPECT_EQ(log2.find("RSZ-0111"), std::string::npos);

  // (c) Detailed-routing parasitics warn when kDecompose runs in LEGACY.
  const sta::FloatSeq tight_wf{0.0f, 0.10e-9f};
  sta_->makeClock(
      "clk", clk_pins, false, 0.20e-9f, tight_wf, "", sta_->cmdMode());
  sta_->updateTiming(true);
  ep_.setParasiticsSrc(est::ParasiticsSrc::kDetailedRouting);
  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       1.0,
                       1,
                       5,
                       1,
                       false,
                       false,
                       {MoveType::kDecompose},
                       "LEGACY",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  const std::string drt_log = testing::internal::GetCapturedStdout();
  EXPECT_NE(drt_log.find("RSZ-0113"), std::string::npos);
  ep_.setParasiticsSrc(est::ParasiticsSrc::kPlacement);
}

TEST_F(DecomposeTest,
       DetectsPortAndInternalPinPropagatedClocksAndMultiSceneMaxCap)
{
  // (a) Port-form and internal clock-pin `set_propagated_clock` detection.
  LogicDecomposer decomposer(resizer_);
  EXPECT_FALSE(hasPropagatedClockInSta(sta_.get()));

  sta::Pin* clk_pin = db_network_->findPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  sta_->setPropagatedClock(clk_pin, sta_->cmdMode());
  sta_->updateTiming(true);
  EXPECT_TRUE(hasPropagatedClockInSta(sta_.get()));
  sta_->removePropagatedClock(clk_pin, sta_->cmdMode());
  sta_->updateTiming(true);
  EXPECT_FALSE(hasPropagatedClockInSta(sta_.get()));

  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(buf_x2, nullptr);
  sta::Instance* u_ff = db_network_->dbToSta(block_->findInst("u_ff"));
  ASSERT_NE(u_ff, nullptr);
  sta::Pin* ff_ck = db_network_->findPin(u_ff, "CK");
  sta::Net* clk_net = db_network_->dbToSta(block_->findNet("clk"));
  sta::Net* clk_leaf
      = sta_->makeNet("clk_leaf_net", db_network_->topInstance());
  sta::Instance* u_clk_buf = resizer_.makeInstance(
      buf_x2, "u_clk_buf", db_network_->topInstance(), odb::Point(1000, 1400));
  sta_->disconnectPin(ff_ck);
  sta_->connectPin(u_clk_buf, buf_x2->findLibertyPort("A"), clk_net);
  sta_->connectPin(u_clk_buf, buf_x2->findLibertyPort("Z"), clk_leaf);
  sta_->connectPin(u_ff, db_network_->libertyPort(ff_ck), clk_leaf);
  sta_->updateTiming(true);

  sta::Pin* clk_buf_z = db_network_->findPin(u_clk_buf, "Z");
  ASSERT_NE(clk_buf_z, nullptr);
  sta_->setPropagatedClock(clk_buf_z, sta_->cmdMode());
  sta_->updateTiming(true);
  EXPECT_TRUE(hasPropagatedClockInSta(sta_.get()));

  sta_->removePropagatedClock(clk_buf_z, sta_->cmdMode());
  sta_->disconnectPin(ff_ck);
  sta_->connectPin(u_ff, db_network_->libertyPort(ff_ck), clk_net);
  sta_->disconnectPin(db_network_->findPin(u_clk_buf, "A"));
  sta_->disconnectPin(clk_buf_z);
  sta_->deleteInstance(u_clk_buf);
  sta_->deleteNet(clk_leaf);
  sta_->updateTiming(true);

  // (b) Unrelated BUF_X2 in the same (site, VT) bucket must not suppress the
  // single-step next_larger leakage exception for Boolean-equivalent NAND2.
  const std::filesystem::path tmp_dir = testing::TempDir();
  const std::filesystem::path cf_lib = tmp_dir / "nand2_leak_cf.lib";
  const std::filesystem::path cf_lef = tmp_dir / "nand2_leak_cf.lef";
  {
    std::ofstream lib_os(cf_lib);
    lib_os << R"LIB(library (Nand2LeakCf) {
  technology (cmos); delay_model : table_lookup;
  time_unit : "1ns"; leakage_power_unit : "1nW"; voltage_unit : "1V";
  current_unit : "1mA"; pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1,ff);
  nom_process : 1.0; nom_temperature : 25.0; nom_voltage : 1.1;
  default_max_transition : 0.20;
  lu_table_template(T2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.001, 0.200"); index_2 ("0.100, 60.000");
  }
  cell (NAND2_CF_LEAK_X4) {
    area : 2.128;
    cell_footprint : "NAND2_CF_FP";
    cell_leakage_power : 400.0;
    pg_pin(VDD) { voltage_name : VDD; pg_type : primary_power; }
    pg_pin(VSS) { voltage_name : VSS; pg_type : primary_ground; }
    pin (A) { direction : input; capacitance : 1.5; }
    pin (B) { direction : input; capacitance : 1.5; }
    pin (Y) { direction : output; max_capacitance : 120.0;
      function : "!(A & B)";
      timing () { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.004, 0.015", "0.004, 0.018"); }
        cell_fall(T2) { values ("0.004, 0.015", "0.004, 0.018"); }
        rise_transition(T2) { values ("0.004, 0.015", "0.004, 0.020"); }
        fall_transition(T2) { values ("0.004, 0.015", "0.004, 0.020"); }
      }
      timing () { related_pin : "B"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.004, 0.015", "0.004, 0.018"); }
        cell_fall(T2) { values ("0.004, 0.015", "0.004, 0.018"); }
        rise_transition(T2) { values ("0.004, 0.015", "0.004, 0.020"); }
        fall_transition(T2) { values ("0.004, 0.015", "0.004, 0.020"); }
      }
    }
  }
}
)LIB";
    std::ofstream lef_os(cf_lef);
    lef_os << R"LEF(VERSION 5.7 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO NAND2_CF_LEAK_X4
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.52 BY 1.4 ; SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.1 0.4 0.2 0.7 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.4 0.4 0.5 0.7 ; END END B
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.8 0.4 0.9 0.7 ; END END Y
  PIN VDD DIRECTION INOUT ; USE POWER ; PORT LAYER metal1 ; RECT 0 1.3 1.52 1.4 ; END END VDD
  PIN VSS DIRECTION INOUT ; USE GROUND ; PORT LAYER metal1 ; RECT 0 0.0 1.52 0.1 ; END END VSS
END NAND2_CF_LEAK_X4
END LIBRARY
)LEF";
  }
  ASSERT_NE(loadLibaryLef(db_->getTech(), "Nand2LeakCf", cf_lef.string()),
            nullptr);
  ASSERT_NE(readLiberty(cf_lib.string()), nullptr);

  for (const char* cname :
       {"NAND2_X2", "NAND2_X4", "NAND2_X2_LVT", "NAND2_X4_LVT"}) {
    if (sta::LibertyCell* c = db_network_->findLibertyCell(cname)) {
      resizer_.setDontUse(c, true);
    }
  }
  sta::LibertyCell* nand2_x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* buf_x4 = db_network_->findLibertyCell("BUF_X4");
  ASSERT_NE(nand2_x1, nullptr);
  ASSERT_NE(buf_x4, nullptr);
  odb::dbInst* b_c4 = block_->findInst("b_c4");
  ASSERT_NE(b_c4, nullptr);
  sta::Instance* b_c4_inst = db_network_->dbToSta(b_c4);
  sta_->disconnectPin(db_network_->findPin(b_c4_inst, "A"));
  sta_->disconnectPin(db_network_->findPin(b_c4_inst, "Z"));
  sta_->deleteInstance(b_c4_inst);

  sta::Instance* u_leak_nand2
      = resizer_.makeInstance(nand2_x1,
                              "u_leak_nand2",
                              db_network_->topInstance(),
                              odb::Point(9500, 1400));
  sta_->connectPin(u_leak_nand2,
                   nand2_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(block_->findNet("c3")));
  sta_->connectPin(u_leak_nand2,
                   nand2_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e1")));
  sta_->connectPin(u_leak_nand2,
                   nand2_x1->findLibertyPort("ZN"),
                   db_network_->dbToSta(block_->findNet("c4")));
  std::vector<sta::Instance*> extra_loads;
  for (int i = 0; i < 6; ++i) {
    const std::string lname = "u_leak_ld_" + std::to_string(i);
    sta::Instance* ld
        = resizer_.makeInstance(buf_x4,
                                lname.c_str(),
                                db_network_->topInstance(),
                                odb::Point(9800, 2800 + i * 1400));
    sta_->connectPin(ld,
                     buf_x4->findLibertyPort("A"),
                     db_network_->dbToSta(block_->findNet("c4")));
    extra_loads.push_back(ld);
  }
  odb::dbDoubleProperty::create(block_, "limit_sizing_area", 10.0);
  odb::dbDoubleProperty::create(block_, "limit_sizing_leakage", 1.5);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  const DecompPlan leak_plan = decomposer.planInstance(u_leak_nand2, 0.5e-12f);
  EXPECT_TRUE(leak_plan.valid());
  if (leak_plan.valid()) {
    EXPECT_EQ(leak_plan.nodes.size(), 1U);
    EXPECT_EQ(std::string(leak_plan.nodes[0].cell->name()), "NAND2_CF_LEAK_X4");
  }

  for (const char* cname :
       {"NAND2_X2", "NAND2_X4", "NAND2_X2_LVT", "NAND2_X4_LVT"}) {
    if (sta::LibertyCell* c = db_network_->findLibertyCell(cname)) {
      resizer_.setDontUse(c, false);
    }
  }
  odb::dbDoubleProperty::find(block_, "limit_sizing_leakage")->setValue(100.0);

  // (c) Multi-scene output max_capacitance enforcement on non-worst scene.
  sta_->makeScene("slow_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta_->makeScene("fast_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta::Scene* slow_sc = sta_->findScene("slow_sc");
  sta::Scene* fast_sc = sta_->findScene("fast_sc");
  ASSERT_NE(slow_sc, nullptr);
  ASSERT_NE(fast_sc, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        slow_sc),
            nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_fast.lib",
                        fast_sc),
            nullptr);
  sta_->setCmdScene(slow_sc);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }

  // Tighten max_capacitance to 0.3 fF ONLY on _X1 primitives in fast_sc (the
  // setup-clean scene), forcing multi-scene sizing to pick >= _X2 drives.
  for (const char* x1_name : {
           "INV_X1",
           "BUF_X1",
           "NAND2_X1",
           "NOR2_X1",
           "NAND3_X1",
           "NOR3_X1",
           "AND2_X1",
           "OR2_X1",
       }) {
    if (sta::LibertyCell* base_c = db_network_->findLibertyCell(x1_name)) {
      if (sta::LibertyCell* fast_c
          = base_c->sceneCell(fast_sc, sta::MinMax::max())) {
        for (const char* out_n : {"ZN", "Z"}) {
          if (sta::LibertyPort* p = fast_c->findLibertyPort(out_n)) {
            p->setCapacitanceLimit(0.3e-15f, sta::MinMax::max());
          }
        }
      }
    }
  }

  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  const sta::FloatSeq waveform{0.0f, 0.24e-9f};
  sta_->makeClock(
      "clk", clk_pins, false, 0.48e-9f, waveform, "", sta_->cmdMode());
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  decomposer.prepareForPhase();
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  const DecompPlan mc_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(mc_plan.valid());
  std::vector<sta::Instance*> mc_created;
  ASSERT_TRUE(decomposer.applyPlan(mc_plan, mc_created));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  for (sta::Instance* c_inst : mc_created) {
    sta::LibertyCell* base_c = db_network_->libertyCell(c_inst);
    ASSERT_NE(base_c, nullptr);
    sta::LibertyCell* fast_c = base_c->sceneCell(fast_sc, sta::MinMax::max());
    if (fast_c == nullptr) {
      continue;
    }
    for (const char* out_n : {"ZN", "Z"}) {
      sta::LibertyPort* fast_p = fast_c->findLibertyPort(out_n);
      if (fast_p == nullptr) {
        continue;
      }
      float fast_limit = 0.0f;
      bool has_limit = false;
      fast_p->capacitanceLimit(sta::MinMax::max(), fast_limit, has_limit);
      if (has_limit) {
        sta::Pin* out_pin = db_network_->findPin(c_inst, out_n);
        ASSERT_NE(out_pin, nullptr);
        const float fast_load = sta_->graphDelayCalc()->loadCap(
            out_pin, fast_sc, sta::MinMax::max());
        EXPECT_LE(fast_load, fast_limit + 0.05e-15f) << base_c->name();
      }
    }
  }
}

TEST_F(DecomposeTest, EnforcesMultiSceneSharedFaninCapBudget)
{
  sta_->makeScene("slow_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta_->makeScene("fast_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta::Scene* slow_sc = sta_->findScene("slow_sc");
  sta::Scene* fast_sc = sta_->findScene("fast_sc");
  ASSERT_NE(slow_sc, nullptr);
  ASSERT_NE(fast_sc, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        slow_sc),
            nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_fast.lib",
                        fast_sc),
            nullptr);
  sta_->setCmdScene(slow_sc);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }

  // Inflate primitive input capacitances ONLY in fast_sc (non-worst setup
  // scene) so single-scene load checks in slow_sc miss shared-fanin load
  // growth unless applyPlan(..., check_live_max_cap=true) enforces every scene.
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* base_c = cell_iter.next();
      if (base_c == nullptr || std::string(base_c->name()).starts_with("AOI222")
          || std::string(base_c->name()).starts_with("BUF_")) {
        continue;
      }
      sta::LibertyCell* fast_c = base_c->sceneCell(fast_sc, sta::MinMax::max());
      if (fast_c == nullptr || fast_c == base_c) {
        continue;
      }
      sta::LibertyCellPortIterator p_iter(fast_c);
      while (p_iter.hasNext()) {
        sta::LibertyPort* fp = p_iter.next();
        if (fp != nullptr && fp->direction()->isInput()) {
          fp->setCapacitance(fp->capacitance() + 6.0e-15f);
        }
      }
    }
  }

  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(aoi_x1, nullptr);
  ASSERT_NE(dff_x1, nullptr);
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(db_network_->dbToSta(aoi_db), aoi_x1, true));

  sta::Instance* top = db_network_->topInstance();
  sta::Instance* u_aoi_b
      = resizer_.makeInstance(aoi_x1, "u_aoi_b", top, odb::Point(9500, 4200));
  sta::Instance* u_ff_b
      = resizer_.makeInstance(dff_x1, "u_ff_b", top, odb::Point(15000, 4200));
  sta::Net* n_aoi_b = sta_->makeNet("n_aoi_b", top);
  sta::Net* n_q_b = sta_->makeNet("n_q_b", top);
  const std::array<const char*, 6> aoi_ports{
      "A1",
      "A2",
      "B1",
      "B2",
      "C1",
      "C2",
  };
  const std::array<const char*, 6> b_nets{"c5", "e1", "e2", "e3", "e4", "e5"};
  for (size_t i = 0; i < 6; ++i) {
    sta_->connectPin(u_aoi_b,
                     aoi_x1->findLibertyPort(aoi_ports[i]),
                     db_network_->dbToSta(block_->findNet(b_nets[i])));
  }
  sta_->connectPin(u_aoi_b, aoi_x1->findLibertyPort("ZN"), n_aoi_b);
  sta_->connectPin(u_ff_b, dff_x1->findLibertyPort("D"), n_aoi_b);
  sta_->connectPin(
      u_ff_b, dff_x1->findLibertyPort("CK"), db_network_->findNet("clk"));
  sta_->connectPin(u_ff_b, dff_x1->findLibertyPort("Q"), n_q_b);

  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  const sta::FloatSeq wf{0.0f, 0.12e-9f};
  sta_->makeClock("clk", clk_pins, false, 0.24e-9f, wf, "", sta_->cmdMode());
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  const DecompPlan probe_p1
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/true);
  ASSERT_TRUE(probe_p1.valid());

  // Measure the actual fast_sc load increase on shared fanin driver b_e4/Z.
  sta::Instance* b_e4 = db_network_->dbToSta(block_->findInst("b_e4"));
  ASSERT_NE(b_e4, nullptr);
  const sta::Pin* b_e4_z = db_network_->findPin(b_e4, "Z");
  ASSERT_NE(b_e4_z, nullptr);
  sta::GraphDelayCalc* dcalc = sta_->graphDelayCalc();
  const float pre_fast_cap
      = dcalc->loadCap(b_e4_z, fast_sc, sta::MinMax::max());
  {
    odb::dbDatabase::beginEco(block_);
    std::vector<sta::Instance*> probe_created;
    ASSERT_TRUE(decomposer.applyPlan(probe_p1, probe_created));
    resizer_.updateParasiticsAndTiming();
    const float post_fast_cap
        = dcalc->loadCap(b_e4_z, fast_sc, sta::MinMax::max());
    resizer_.undoEcoAndUpdateTiming();
    const float delta_fast_cap = post_fast_cap - pre_fast_cap;
    ASSERT_GT(delta_fast_cap, 4.5e-15f);

    // Give b_e4/Z in fast_sc enough headroom for one plan, not two sharing the
    // fanin net; slow_sc remains unconstrained.
    sta::LibertyCell* b_e4_fast = db_network_->libertyCell(b_e4)->sceneCell(
        fast_sc, sta::MinMax::max());
    ASSERT_NE(b_e4_fast, nullptr);
    sta::LibertyPort* b_e4_fast_z = b_e4_fast->findLibertyPort("Z");
    ASSERT_NE(b_e4_fast_z, nullptr);
    b_e4_fast_z->setCapacitanceLimit(pre_fast_cap + 1.5f * delta_fast_cap,
                                     sta::MinMax::max());
  }
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  const DecompPlan p1
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/true);
  const DecompPlan p2
      = decomposer.planInstance(u_aoi_b, 0.5e-12f, /*skew_safe=*/true);
  ASSERT_TRUE(p1.valid());
  ASSERT_TRUE(p2.valid());

  // First plan fits inside fast_sc headroom; second plan sharing b_e4/Z must
  // be rejected by live multi-scene max_cap checking.
  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created1;
  EXPECT_TRUE(decomposer.applyPlan(p1, created1, /*check_live_max_cap=*/true));
  std::vector<sta::Instance*> created2;
  EXPECT_FALSE(decomposer.applyPlan(p2, created2, /*check_live_max_cap=*/true));
  EXPECT_TRUE(created2.empty());
  resizer_.undoEcoAndUpdateTiming();
}

TEST_F(DecomposeTest, DecomposesVictimsAndSupergateMidNetsCarryingDbProperties)
{
  // Replace u_oai with a supergate pair u_sg1 + u_sg2 connected via n_sg_mid.
  sta::LibertyCell* nor4_x1 = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_x2 = db_network_->findLibertyCell("NAND3_X2");
  ASSERT_NE(nor4_x1, nullptr);
  ASSERT_NE(nand3_x2, nullptr);
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(oai_db, nullptr);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  for (const char* pname : {"A1", "A2", "B1", "B2", "C1", "C2", "ZN"}) {
    sta_->disconnectPin(db_network_->findPin(oai_inst, pname));
  }
  sta_->deleteInstance(oai_inst);

  sta::Instance* u_sg1
      = resizer_.makeInstance(nor4_x1,
                              "u_sg1",
                              db_network_->topInstance(),
                              odb::Point(11000, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_sg2
      = resizer_.makeInstance(nand3_x2,
                              "u_sg2",
                              db_network_->topInstance(),
                              odb::Point(12500, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_sg_mid = sta_->makeNet("n_sg_mid", db_network_->topInstance());
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(block_->findNet("n_nand")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e6")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e7")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A4"),
                   db_network_->dbToSta(block_->findNet("e8")));
  sta_->connectPin(u_sg1, nor4_x1->findLibertyPort("ZN"), n_sg_mid);
  sta_->connectPin(u_sg2, nand3_x2->findLibertyPort("A1"), n_sg_mid);
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e9")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e10")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("ZN"),
                   db_network_->dbToSta(block_->findNet("n_d")));
  odb::dbNet* mid_db = db_network_->flatNet(db_network_->findPin(u_sg1, "ZN"));
  ASSERT_NE(mid_db, nullptr);
  const std::string mid_net_name = mid_db->getName();

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();

  // (a) A dbProperty on the intermediate net does not block supergate fusion.
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  ASSERT_NE(odb::dbIntProperty::create(mid_db, "mid_net_tag", 99), nullptr);
  const DecompPlan sg_plan = decomposer.planInstance(
      u_sg1, 0.5e-12f, /*skew_safe=*/true, /*allow_supergate=*/true);
  ASSERT_TRUE(sg_plan.valid());
  ASSERT_EQ(sg_plan.sink_inst, u_sg2);

  // (b) Nested milestone rollback (outer begin -> inner begin -> supergate
  // DecomposeMtCandidate -> inner commit -> outer restore) restores both
  // supergate victims and the deleted intermediate net.
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    committer.beginJournal();  // outer milestone
    committer.beginJournal();  // inner trial
    Target target;
    target.driver_pin = db_network_->findPin(u_sg2, sg_plan.sink_out_port);
    DecomposeMtCandidate mt_cand(
        resizer_, target, decomposer, std::make_shared<DecompPlan>(sg_plan));
    ASSERT_TRUE(committer.commit(mt_cand).accepted);
    ASSERT_EQ(block_->findInst("u_sg1"), nullptr);
    ASSERT_EQ(block_->findInst("u_sg2"), nullptr);
    ASSERT_EQ(block_->findNet(mid_net_name.c_str()), nullptr);
    committer.commitJournal(/*update_timing=*/false);  // merge into outer
    committer.restoreJournal();                        // rollback outer
  }

  EXPECT_NE(block_->findInst("u_sg1"), nullptr);
  EXPECT_NE(block_->findInst("u_sg2"), nullptr);
  odb::dbNet* restored_mid = block_->findNet(mid_net_name.c_str());
  ASSERT_NE(restored_mid, nullptr);
  // Journal undo restores the net without its property.
  EXPECT_EQ(odb::dbIntProperty::find(restored_mid, "mid_net_tag"), nullptr);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);

  // (c) A dbProperty on the victim instance or one of its ITerms does not
  // block decomposition.
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(odb::dbStringProperty::create(aoi_db, "src", "top.v:42"), nullptr);
  ASSERT_NE(odb::dbStringProperty::create(
                aoi_db->findITerm("A1"), "pin_tag", "crit_in"),
            nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
  const DecompPlan aoi_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(aoi_plan.valid());
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(aoi_plan, created));
  EXPECT_EQ(block_->findInst("u_aoi"), nullptr);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);
}

TEST_F(DecomposeTest, DoesNotFuseSupergatePairOnDifferentSupplyNets)
{
  // Replace u_oai with a supergate pair u_sg1 + u_sg2 connected via n_sg_mid.
  sta::LibertyCell* nor4_x1 = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_x2 = db_network_->findLibertyCell("NAND3_X2");
  ASSERT_NE(nor4_x1, nullptr);
  ASSERT_NE(nand3_x2, nullptr);
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(oai_db, nullptr);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  for (const char* pname : {"A1", "A2", "B1", "B2", "C1", "C2", "ZN"}) {
    sta_->disconnectPin(db_network_->findPin(oai_inst, pname));
  }
  sta_->deleteInstance(oai_inst);
  sta::Instance* u_sg1
      = resizer_.makeInstance(nor4_x1,
                              "u_sg1",
                              db_network_->topInstance(),
                              odb::Point(11000, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_sg2
      = resizer_.makeInstance(nand3_x2,
                              "u_sg2",
                              db_network_->topInstance(),
                              odb::Point(12500, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_sg_mid = sta_->makeNet("n_sg_mid", db_network_->topInstance());
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(block_->findNet("n_nand")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e6")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e7")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A4"),
                   db_network_->dbToSta(block_->findNet("e8")));
  sta_->connectPin(u_sg1, nor4_x1->findLibertyPort("ZN"), n_sg_mid);
  sta_->connectPin(u_sg2, nand3_x2->findLibertyPort("A1"), n_sg_mid);
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e9")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e10")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("ZN"),
                   db_network_->dbToSta(block_->findNet("n_d")));

  // Put the two gates on different power nets.
  odb::dbNet* vdd_a = odb::dbNet::create(block_, "VDD_A");
  vdd_a->setSigType(odb::dbSigType::POWER);
  odb::dbNet* vdd_b = odb::dbNet::create(block_, "VDD_B");
  vdd_b->setSigType(odb::dbSigType::POWER);
  odb::dbITerm* sg1_vdd = db_network_->staToDb(u_sg1)->findITerm("VDD");
  odb::dbITerm* sg2_vdd = db_network_->staToDb(u_sg2)->findITerm("VDD");
  ASSERT_NE(sg1_vdd, nullptr);
  ASSERT_NE(sg2_vdd, nullptr);
  sg1_vdd->connect(vdd_a);
  sg2_vdd->connect(vdd_b);

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  // (a) Different power nets on the two gates block fusion.
  EXPECT_EQ(decomposer
                .planInstance(u_sg1,
                              0.5e-12f,
                              /*skew_safe=*/true,
                              /*allow_supergate=*/true)
                .sink_inst,
            nullptr);

  // (b) A connected supply does not match an unconnected one.
  sg2_vdd->disconnect();
  EXPECT_EQ(decomposer
                .planInstance(u_sg1,
                              0.5e-12f,
                              /*skew_safe=*/true,
                              /*allow_supergate=*/true)
                .sink_inst,
            nullptr);

  // (c) The same power net on both gates allows fusion.
  sg2_vdd->connect(vdd_a);
  const DecompPlan same_plan = decomposer.planInstance(
      u_sg1, 0.5e-12f, /*skew_safe=*/true, /*allow_supergate=*/true);
  ASSERT_TRUE(same_plan.valid());
  EXPECT_EQ(same_plan.sink_inst, u_sg2);
}

TEST_F(DecomposeTest, TwoModeFalsePathAndClockDataPathSlewLimitEnforced)
{
  // Create two distinct modes ("func_mode" + "scan_mode") so an input
  // false-pathed only in func_mode remains timed in scan_mode.
  sta_->setCmdMode("func_mode");
  sta_->setCmdMode("scan_mode");
  sta_->makeScene("func_sc", "func_mode", {}, {}, "", "");
  sta_->makeScene("scan_sc", "scan_mode", {}, {}, "", "");
  sta::Scene* func_sc = sta_->findScene("func_sc");
  sta::Scene* scan_sc = sta_->findScene("scan_sc");
  ASSERT_NE(func_sc, nullptr);
  ASSERT_NE(scan_sc, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        func_sc),
            nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        scan_sc),
            nullptr);
  sta_->setCmdScene(func_sc);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }

  sta::Pin* clk_pin = db_network_->findPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  for (sta::Scene* sc : {func_sc, scan_sc}) {
    sta::Mode* mode = sc->mode();
    sta::Sdc* sdc = mode->sdc();
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(clk_pin);
    const sta::FloatSeq wf{0.0f, 0.24e-9f};
    sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", mode);
    sta::Clock* m_clk = sdc->findClock("clk");
    ASSERT_NE(m_clk, nullptr);
    for (const char* in_name : primaryInputNames()) {
      sta::Pin* ip = db_network_->findPin(in_name);
      const float idly
          = std::string(in_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
      sta_->setInputDelay(ip,
                          sta::RiseFallBoth::riseFall(),
                          m_clk,
                          sta::RiseFall::rise(),
                          nullptr,
                          false,
                          false,
                          sta::MinMaxAll::all(),
                          false,
                          idly,
                          sdc);
    }
  }

  // (a) Connect in10 directly to u_oai/B2 with a huge 2.0 ns transition in
  // both modes, false-path in10 ONLY in func_sc's mode, and tighten primitive
  // max_transition in scan_sc so borrowing func_sc's false-path slew exemption
  // in scan_sc would accept an illegal internal slew.
  odb::dbInst* oai_db = block_->findInst("u_oai");
  sta::LibertyCell* oai_x1 = db_network_->findLibertyCell("OAI222_X1");
  ASSERT_NE(oai_db, nullptr);
  ASSERT_NE(oai_x1, nullptr);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  ASSERT_TRUE(resizer_.replaceCell(oai_inst, oai_x1, true));
  sta::Pin* in10_pin = db_network_->findPin("in10");
  ASSERT_NE(in10_pin, nullptr);
  sta_->disconnectPin(db_network_->findPin(oai_inst, "B2"));
  sta_->connectPin(oai_inst,
                   oai_x1->findLibertyPort("B2"),
                   db_network_->dbToSta(block_->findNet("in10")));
  for (sta::Scene* sc : {func_sc, scan_sc}) {
    sta_->setInputSlew(db_network_->port(in10_pin),
                       sta::RiseFallBoth::riseFall(),
                       sta::MinMaxAll::all(),
                       2.00e-9f,
                       sc->mode()->sdc());
  }
  sta::PinSet* fp_pins = new sta::PinSet(db_network_);
  fp_pins->insert(in10_pin);
  sta::ExceptionFrom* fp_from
      = sta_->makeExceptionFrom(fp_pins,
                                nullptr,
                                nullptr,
                                sta::RiseFallBoth::riseFall(),
                                func_sc->mode()->sdc());
  sta_->makeFalsePath(fp_from,
                      nullptr,
                      nullptr,
                      sta::MinMaxAll::all(),
                      "",
                      func_sc->mode()->sdc());

  for (const char* pname : {
           "INV_X1",
           "INV_X2",
           "INV_X4",
           "NAND2_X1",
           "NAND2_X2",
           "NAND2_X4",
           "NOR2_X1",
           "NOR2_X2",
           "NOR2_X4",
           "AND2_X1",
           "AND2_X2",
           "OR2_X1",
           "OR2_X2",
           "OAI21_X1",
           "OAI21_X2",
           "AOI21_X1",
           "AOI21_X2",
       }) {
    if (sta::LibertyCell* bc = db_network_->findLibertyCell(pname)) {
      if (sta::LibertyCell* sc_cell
          = bc->sceneCell(scan_sc, sta::MinMax::max())) {
        for (const char* oname : {"ZN", "Z"}) {
          if (sta::LibertyPort* op = sc_cell->findLibertyPort(oname)) {
            op->setSlewLimit(0.055e-9f, sta::MinMax::max());
          }
        }
      }
    }
  }

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan oai_plan
      = decomposer.planInstance(oai_inst, 0.5e-12f, /*skew_safe=*/false);
  if (oai_plan.valid() && oai_plan.nodes.size() > 1U) {
    std::vector<sta::Instance*> created;
    ASSERT_TRUE(decomposer.applyPlan(oai_plan, created));
    ep_.estimateWireParasitics();
    sta_->updateTiming(true);
    const sta::SceneSeq scan_seq{scan_sc};
    for (sta::Instance* c_inst : created) {
      sta::LibertyCell* bc = db_network_->libertyCell(c_inst);
      sta::LibertyCell* sc_c = bc->sceneCell(scan_sc, sta::MinMax::max());
      for (const char* oname : {"ZN", "Z"}) {
        sta::LibertyPort* sp
            = sc_c != nullptr ? sc_c->findLibertyPort(oname) : nullptr;
        if (sp == nullptr) {
          continue;
        }
        float lim = 0.0f;
        bool exists = false;
        sp->slewLimit(sta::MinMax::max(), lim, exists);
        if (exists) {
          sta::Vertex* v = sta_->graph()->pinDrvrVertex(
              db_network_->findPin(c_inst, oname));
          const float slw = sta::delayAsFloat(sta_->slew(
              v, sta::RiseFallBoth::riseFall(), scan_seq, sta::MinMax::max()));
          EXPECT_LE(slw, lim + 5.0e-12f) << bc->name();
        }
      }
    }
  }

  // (b) Tight set_max_transition -data_path on clk blocks replacement cells
  // whose output slew exceeds the clock data-path ceiling; relaxing it
  // re-enables planning.
  sta::Clock* func_clk = func_sc->mode()->sdc()->findClock("clk");
  ASSERT_NE(func_clk, nullptr);
  sta_->setSlewLimit(func_clk,
                     sta::RiseFallBoth::riseFall(),
                     sta::PathClkOrData::data,
                     sta::MinMax::max(),
                     4.0e-12f,
                     func_sc->mode()->sdc());
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  sta_->setSlewLimit(func_clk,
                     sta::RiseFallBoth::riseFall(),
                     sta::PathClkOrData::data,
                     sta::MinMax::max(),
                     500.0e-12f,
                     func_sc->mode()->sdc());
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, TopPortImpactOmitsTopInstance)
{
  // Connecting u_aoi/A2 directly to top-level port net "in1" keeps in1's
  // top-level pin in reconnect_pins while omitting topInstance() from the
  // parallel batch conflict instance sets.
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  sta::LibertyCell* aoi_cell = db_network_->libertyCell(aoi_inst);
  ASSERT_NE(aoi_cell, nullptr);
  sta_->disconnectPin(db_network_->findPin(aoi_inst, "A2"));
  sta_->connectPin(aoi_inst,
                   aoi_cell->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("in1")));
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  const DecompPlan aoi_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(aoi_plan.valid());
  Target target;
  target.driver_pin = db_network_->findPin(aoi_inst, aoi_plan.orig_out_port);
  DecomposeMtCandidate mt_cand(
      resizer_, target, decomposer, std::make_shared<DecompPlan>(aoi_plan));
  const MoveImpact imp = mt_cand.impact();
  const sta::Instance* top_inst = db_network_->topInstance();
  const sta::Pin* in1_pin = db_network_->findPin("in1");
  ASSERT_NE(in1_pin, nullptr);
  EXPECT_NE(std::ranges::find(imp.reconnect_pins, in1_pin),
            imp.reconnect_pins.end());
  EXPECT_EQ(std::ranges::find(imp.reconnect_instances, top_inst),
            imp.reconnect_instances.end());
  EXPECT_EQ(std::ranges::find(imp.timing_effect_instances, top_inst),
            imp.timing_effect_instances.end());
  EXPECT_EQ(std::ranges::find(imp.timing_dependency_instances, top_inst),
            imp.timing_dependency_instances.end());
}

TEST_F(DecomposeTest, AsymmetricRiseFallPortCapEnforcesPerTransitionMaxCap)
{
  // Give AOI222_X1 input ports {rise=1.0fF, fall=4.5fF} (scalar max = 4.5fF)
  // and all non-AOI222/non-BUF primitives {rise=4.0fF, fall=1.0fF} (scalar max
  // = 4.0fF). Scalar maxPortCap delta would look negative (-0.5fF), whereas
  // rise capacitance actually increases by +3.0fF!
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  ASSERT_NE(aoi_x1, nullptr);
  for (const char* cname : {"AOI222_X2", "AOI222_X4"}) {
    if (sta::LibertyCell* c = db_network_->findLibertyCell(cname)) {
      resizer_.setDontUse(c, true);
    }
  }
  sta::LibertyCellPortIterator aoi_pit(aoi_x1);
  while (aoi_pit.hasNext()) {
    sta::LibertyPort* p = aoi_pit.next();
    if (p != nullptr && p->direction()->isInput()) {
      p->setCapacitance(sta::RiseFall::rise(), sta::MinMax::max(), 1.0e-15f);
      p->setCapacitance(sta::RiseFall::rise(), sta::MinMax::min(), 1.0e-15f);
      p->setCapacitance(sta::RiseFall::fall(), sta::MinMax::max(), 4.5e-15f);
      p->setCapacitance(sta::RiseFall::fall(), sta::MinMax::min(), 4.5e-15f);
    }
  }

  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* c = cell_iter.next();
      if (c == nullptr || std::string(c->name()).starts_with("AOI222")
          || std::string(c->name()).starts_with("BUF_")
          || std::string(c->name()).starts_with("DFF_")) {
        continue;
      }
      sta::LibertyCellPortIterator pit(c);
      while (pit.hasNext()) {
        sta::LibertyPort* p = pit.next();
        if (p != nullptr && p->direction()->isInput()) {
          p->setCapacitance(
              sta::RiseFall::rise(), sta::MinMax::max(), 4.0e-15f);
          p->setCapacitance(
              sta::RiseFall::rise(), sta::MinMax::min(), 4.0e-15f);
          p->setCapacitance(
              sta::RiseFall::fall(), sta::MinMax::max(), 1.0e-15f);
          p->setCapacitance(
              sta::RiseFall::fall(), sta::MinMax::min(), 1.0e-15f);
        }
      }
    }
  }

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(resizer_.replaceCell(aoi_inst, aoi_x1, true));

  sta::Instance* b_e1_inst = db_network_->dbToSta(block_->findInst("b_e1"));
  sta::LibertyCell* buf_x8 = db_network_->findLibertyCell("BUF_X8");
  ASSERT_NE(buf_x8, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(b_e1_inst, buf_x8, true));
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  sta::Pin* e1_z = db_network_->findPin(b_e1_inst, "Z");
  const float e1_pre_rise = sta_->graphDelayCalc()->loadCap(
      e1_z, sta::RiseFall::rise(), sta_->cmdScene(), sta::MinMax::max());
  const float e1_pre_fall = sta_->graphDelayCalc()->loadCap(
      e1_z, sta::RiseFall::fall(), sta_->cmdScene(), sta::MinMax::max());
  EXPECT_NEAR(e1_pre_fall - e1_pre_rise, 3.5e-15f, 0.2e-15f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  // At limit = e1_pre_fall + 1.0fF, per-transition headroom is +4.5fF on rise
  // and +1.0fF on fall. Swapping {1.0, 4.5} -> {4.0, 1.0} (+3.0fF rise, -3.5fF
  // fall) improves worst capacitance slack (+1.0fF -> +1.5fF) and is legal.
  sta_->setCapacitanceLimit(db_network_->cell(b_e1_inst),
                            sta::MinMax::max(),
                            e1_pre_fall + 1.0e-15f,
                            sdc);
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // Raise primitive rise port capacitance to 6.0fF (+5.0fF rise delta > +4.5fF
  // rise headroom) while keeping fall at 1.0fF; now rise truly violates maxCap.
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter2(
      db_network_->libertyLibraryIterator());
  while (lib_iter2->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter2->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* c = cell_iter.next();
      if (c == nullptr || std::string(c->name()).starts_with("AOI222")
          || std::string(c->name()).starts_with("BUF_")
          || std::string(c->name()).starts_with("DFF_")) {
        continue;
      }
      sta::LibertyCellPortIterator pit(c);
      while (pit.hasNext()) {
        sta::LibertyPort* p = pit.next();
        if (p != nullptr && p->direction()->isInput()) {
          p->setCapacitance(
              sta::RiseFall::rise(), sta::MinMax::max(), 6.0e-15f);
          p->setCapacitance(
              sta::RiseFall::rise(), sta::MinMax::min(), 6.0e-15f);
        }
      }
    }
  }
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  sta_->setCapacitanceLimit(db_network_->cell(b_e1_inst),
                            sta::MinMax::max(),
                            e1_pre_fall + 50.0e-15f,
                            sdc);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // When only fall exceeds max_capacitance (limit = e1_pre_fall - 1.0fF ->
  // +2.5fF rise headroom, 0.0fF fall headroom), a replacement with {2.5fF,
  // 1.0fF} (+1.5fF rise <= +2.5fF, -3.5fF fall relieves overload) is accepted,
  // whereas {2.5fF, 5.0fF} (+0.5fF on overloaded fall) is rejected.
  auto set_prim_port_caps = [&](const float rise_cap, const float fall_cap) {
    std::unique_ptr<sta::LibertyLibraryIterator> it(
        db_network_->libertyLibraryIterator());
    while (it->hasNext()) {
      sta::LibertyLibrary* lib = it->next();
      sta::LibertyCellIterator cit(lib);
      while (cit.hasNext()) {
        sta::LibertyCell* c = cit.next();
        if (c == nullptr || std::string(c->name()).starts_with("AOI222")
            || std::string(c->name()).starts_with("BUF_")
            || std::string(c->name()).starts_with("DFF_")) {
          continue;
        }
        sta::LibertyCellPortIterator pit(c);
        while (pit.hasNext()) {
          sta::LibertyPort* p = pit.next();
          if (p != nullptr && p->direction()->isInput()) {
            p->setCapacitance(
                sta::RiseFall::rise(), sta::MinMax::max(), rise_cap);
            p->setCapacitance(
                sta::RiseFall::rise(), sta::MinMax::min(), rise_cap);
            p->setCapacitance(
                sta::RiseFall::fall(), sta::MinMax::max(), fall_cap);
            p->setCapacitance(
                sta::RiseFall::fall(), sta::MinMax::min(), fall_cap);
          }
        }
      }
    }
  };
  sta_->setCapacitanceLimit(db_network_->cell(b_e1_inst),
                            sta::MinMax::max(),
                            e1_pre_fall - 1.0e-15f,
                            sdc);
  set_prim_port_caps(2.5e-15f, 1.0e-15f);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  set_prim_port_caps(2.5e-15f, 5.0e-15f);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, SingleEdgeOutReqAndParallelFaninCache)
{
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(dff_x1, nullptr);
  LogicDecomposer decomposer(resizer_);

  // (a) Single-edge output required time (set_false_path -fall_to [endpoint/D])
  // keeps the constrained transition repairable on both single gates and FO=1
  // supergates.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  odb::dbInst* ff_db = block_->findInst("u_ff");
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(ff_db, nullptr);
  ASSERT_NE(oai_db, nullptr);
  sta::LibertyCell* nor4_x1 = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_x1 = db_network_->findLibertyCell("NAND3_X1");
  ASSERT_NE(nor4_x1, nullptr);
  ASSERT_NE(nand3_x1, nullptr);
  sta::Instance* u_sg_fp1
      = resizer_.makeInstance(nor4_x1,
                              "u_sg_fp1",
                              db_network_->topInstance(),
                              odb::Point(19000, 5600),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_sg_fp2
      = resizer_.makeInstance(nand3_x1,
                              "u_sg_fp2",
                              db_network_->topInstance(),
                              odb::Point(20520, 5600),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* ff_sg_fp
      = resizer_.makeInstance(dff_x1,
                              "ff_sg_fp",
                              db_network_->topInstance(),
                              odb::Point(22040, 5600),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_sg_mid = sta_->makeNet("n_sg_fp_mid", db_network_->topInstance());
  sta::Net* n_sg_out = sta_->makeNet("n_sg_fp_out", db_network_->topInstance());
  sta_->connectPin(u_sg_fp1,
                   nor4_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(block_->findNet("c5")));
  sta_->connectPin(u_sg_fp1,
                   nor4_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e6")));
  sta_->connectPin(u_sg_fp1,
                   nor4_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e7")));
  sta_->connectPin(u_sg_fp1,
                   nor4_x1->findLibertyPort("A4"),
                   db_network_->dbToSta(block_->findNet("e8")));
  sta_->connectPin(u_sg_fp1, nor4_x1->findLibertyPort("ZN"), n_sg_mid);
  sta_->connectPin(u_sg_fp2, nand3_x1->findLibertyPort("A1"), n_sg_mid);
  sta_->connectPin(u_sg_fp2,
                   nand3_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e9")));
  sta_->connectPin(u_sg_fp2,
                   nand3_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e10")));
  sta_->connectPin(u_sg_fp2, nand3_x1->findLibertyPort("ZN"), n_sg_out);
  sta_->connectPin(ff_sg_fp, dff_x1->findLibertyPort("D"), n_sg_out);
  sta_->connectPin(ff_sg_fp,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));
  ep_.estimateWireParasitics();

  sta::Pin* ff_d = db_network_->findPin(db_network_->dbToSta(ff_db), "D");
  sta::Pin* ff_sg_d = db_network_->findPin(ff_sg_fp, "D");
  ASSERT_NE(ff_d, nullptr);
  ASSERT_NE(ff_sg_d, nullptr);
  sta::PinSet* to_pins = new sta::PinSet(db_network_);
  to_pins->insert(ff_d);
  sta::ExceptionTo* fall_to
      = sta_->makeExceptionTo(to_pins,
                              nullptr,
                              nullptr,
                              sta::RiseFallBoth::fall(),
                              sta::RiseFallBoth::riseFall(),
                              sdc);
  sta_->makeFalsePath(
      nullptr, nullptr, fall_to, sta::MinMaxAll::all(), "", sdc);
  // NOR4 4-PMOS rise feeds NAND3 fall; false-pathing rise_to [ff_sg_fp/D]
  // leaves u_sg_fp2/ZN rise INF and fall violating.
  sta::PinSet* sg_to_pins = new sta::PinSet(db_network_);
  sg_to_pins->insert(ff_sg_d);
  sta::ExceptionTo* sg_rise_to
      = sta_->makeExceptionTo(sg_to_pins,
                              nullptr,
                              nullptr,
                              sta::RiseFallBoth::rise(),
                              sta::RiseFallBoth::riseFall(),
                              sdc);
  sta_->makeFalsePath(
      nullptr, nullptr, sg_rise_to, sta::MinMaxAll::all(), "", sdc);
  sta_->updateTiming(true);

  sta::Pin* oai_zn = db_network_->findPin(db_network_->dbToSta(oai_db), "ZN");
  sta::Vertex* oai_v = sta_->graph()->pinDrvrVertex(oai_zn);
  ASSERT_NE(oai_v, nullptr);
  const float oai_req_r = sta::delayAsFloat(sta_->required(
      oai_v, sta::RiseFallBoth::rise(), sta_->scenes(), sta::MinMax::max()));
  const float oai_req_f = sta::delayAsFloat(sta_->required(
      oai_v, sta::RiseFallBoth::fall(), sta_->scenes(), sta::MinMax::max()));
  EXPECT_LT(std::abs(oai_req_r), 1.0e10f);
  EXPECT_GE(std::abs(oai_req_f), 1.0e19f);

  sta::Pin* sg_zn = db_network_->findPin(u_sg_fp2, "ZN");
  sta::Vertex* sg_v = sta_->graph()->pinDrvrVertex(sg_zn);
  ASSERT_NE(sg_v, nullptr);
  const float sg_req_r = sta::delayAsFloat(sta_->required(
      sg_v, sta::RiseFallBoth::rise(), sta_->scenes(), sta::MinMax::max()));
  const float sg_req_f = sta::delayAsFloat(sta_->required(
      sg_v, sta::RiseFallBoth::fall(), sta_->scenes(), sta::MinMax::max()));
  EXPECT_GE(std::abs(sg_req_r), 1.0e19f);
  EXPECT_LT(std::abs(sg_req_f), 1.0e10f);

  decomposer.prepareForPhase();
  EXPECT_TRUE(
      decomposer.planInstance(db_network_->dbToSta(oai_db), 0.5e-12f).valid());
  const DecompPlan sg_fp_plan = decomposer.planInstance(
      u_sg_fp1, 0.5e-12f, /*skew_safe=*/true, /*allow_supergate=*/true);
  EXPECT_TRUE(sg_fp_plan.valid());
  EXPECT_EQ(sg_fp_plan.sink_inst, u_sg_fp2);

  sta::PinSet* rst_pins = new sta::PinSet(db_network_);
  rst_pins->insert(ff_d);
  sta::ExceptionTo* rst_to
      = sta_->makeExceptionTo(rst_pins,
                              nullptr,
                              nullptr,
                              sta::RiseFallBoth::fall(),
                              sta::RiseFallBoth::riseFall(),
                              sdc);
  sta_->resetPath(nullptr, nullptr, rst_to, sta::MinMaxAll::all(), sdc);
  sta::PinSet* sg_rst_pins = new sta::PinSet(db_network_);
  sg_rst_pins->insert(ff_sg_d);
  sta::ExceptionTo* sg_rst_to
      = sta_->makeExceptionTo(sg_rst_pins,
                              nullptr,
                              nullptr,
                              sta::RiseFallBoth::rise(),
                              sta::RiseFallBoth::riseFall(),
                              sdc);
  sta_->resetPath(nullptr, nullptr, sg_rst_to, sta::MinMaxAll::all(), sdc);
  sta_->updateTiming(true);

  // (b) Shared high-fanout upstream cache during parallel batch planning
  // produces identical plans to uncached per-instance planning.
  sta::LibertyCell* aoi_x4 = db_network_->findLibertyCell("AOI222_X4");
  sta::LibertyCell* buf_x8 = db_network_->findLibertyCell("BUF_X8");
  ASSERT_NE(aoi_x4, nullptr);
  ASSERT_NE(buf_x8, nullptr);
  for (const char* bname : {"b_c5", "b_e1", "b_e2", "b_e3", "b_e4", "b_e5"}) {
    ASSERT_TRUE(resizer_.replaceCell(
        db_network_->dbToSta(block_->findInst(bname)), buf_x8, true));
  }
  std::vector<sta::Instance*> fanout_cands;
  for (int idx = 0; idx < 6; ++idx) {
    const std::string g_name = "u_hf_aoi_" + std::to_string(idx);
    const std::string f_name = "ff_hf_" + std::to_string(idx);
    const std::string n_name = "n_hf_" + std::to_string(idx);
    sta::Instance* g_inst
        = resizer_.makeInstance(aoi_x4,
                                g_name.c_str(),
                                db_network_->topInstance(),
                                odb::Point(3800 + idx * 1900, 8400),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta::Instance* f_inst
        = resizer_.makeInstance(dff_x1,
                                f_name.c_str(),
                                db_network_->topInstance(),
                                odb::Point(4560 + idx * 1900, 8400),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta::Net* out_n = sta_->makeNet(n_name.c_str(), db_network_->topInstance());
    const std::array<const char*, 6> in_nets{
        "c5",
        "e1",
        "e2",
        "e3",
        "e4",
        "e5",
    };
    const std::array<const char*, 6> in_ports{
        "A1",
        "A2",
        "B1",
        "B2",
        "C1",
        "C2",
    };
    for (size_t p = 0; p < 6; ++p) {
      sta_->connectPin(g_inst,
                       aoi_x4->findLibertyPort(in_ports[p]),
                       db_network_->dbToSta(block_->findNet(in_nets[p])));
    }
    sta_->connectPin(g_inst, aoi_x4->findLibertyPort("ZN"), out_n);
    sta_->connectPin(f_inst, dff_x1->findLibertyPort("D"), out_n);
    sta_->connectPin(f_inst,
                     dff_x1->findLibertyPort("CK"),
                     db_network_->dbToSta(block_->findNet("clk")));
    fanout_cands.push_back(g_inst);
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  decomposer.prepareForPhase();

  utl::ThreadPool pool(4);
  const std::vector<DecompPlan> batch_plans
      = planInstancesWithPool(decomposer,
                              fanout_cands,
                              0.5e-12f,
                              pool,
                              /*skew_safe=*/false,
                              /*allow_supergate=*/true);
  ASSERT_EQ(batch_plans.size(), fanout_cands.size());
  for (size_t i = 0; i < fanout_cands.size(); ++i) {
    const DecompPlan solo = decomposer.planInstance(fanout_cands[i],
                                                    0.5e-12f,
                                                    /*skew_safe=*/false,
                                                    /*allow_supergate=*/true);
    EXPECT_EQ(batch_plans[i].valid(), solo.valid());
    ASSERT_TRUE(batch_plans[i].valid());
    EXPECT_EQ(batch_plans[i].nodes.size(), solo.nodes.size());
    EXPECT_NEAR(batch_plans[i].slack_gain, solo.slack_gain, 1.0e-15f);
  }
}

TEST_F(DecomposeTest, EnclosingEcoTnsDisabledArcAndImpactDedup)
{
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  LogicDecomposer decomposer(resizer_);

  // (a) DecomposeMtCandidate::impact() produces duplicate-free boundary sets
  // even when several boundary nets reach one instance: u_nand drives n_nand
  // and loads e6, e7 and e8, all inputs of u_oai.
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(oai_db, nullptr);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  const DecompPlan oai_plan = decomposer.planInstance(oai_inst, 0.5e-12f);
  ASSERT_TRUE(oai_plan.valid());
  {
    Target target;
    target.driver_pin = db_network_->findPin(oai_inst, oai_plan.orig_out_port);
    DecomposeMtCandidate mt_cand(
        resizer_, target, decomposer, std::make_shared<DecompPlan>(oai_plan));
    const MoveImpact imp = mt_cand.impact();
    auto expect_unique = [](const auto& vec) {
      std::unordered_set<typename std::decay_t<decltype(vec)>::value_type> seen(
          vec.begin(), vec.end());
      EXPECT_EQ(seen.size(), vec.size());
    };
    expect_unique(imp.write_nets);
    expect_unique(imp.timing_effect_nets);
    expect_unique(imp.timing_dependency_nets);
    expect_unique(imp.reconnect_pins);
    expect_unique(imp.reconnect_instances);
    expect_unique(imp.timing_effect_instances);
    expect_unique(imp.timing_dependency_instances);
  }

  // (b) Enclosing caller OpenDB ECO around MoveCommitter::commitJournal()
  // restores single-gate and supergate victims and the deleted mid net on
  // outer odb::dbDatabase::undoEco().

  sta::LibertyCell* nor4_x1 = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_x2 = db_network_->findLibertyCell("NAND3_X2");
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(nor4_x1, nullptr);
  ASSERT_NE(nand3_x2, nullptr);
  ASSERT_NE(dff_x1, nullptr);
  sta::Instance* u_sg1
      = resizer_.makeInstance(nor4_x1,
                              "u_sg_eco1",
                              db_network_->topInstance(),
                              odb::Point(15200, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_sg2
      = resizer_.makeInstance(nand3_x2,
                              "u_sg_eco2",
                              db_network_->topInstance(),
                              odb::Point(16720, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* ff_sg
      = resizer_.makeInstance(dff_x1,
                              "ff_sg_eco",
                              db_network_->topInstance(),
                              odb::Point(18240, 1400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_sg_mid
      = sta_->makeNet("n_sg_eco_mid", db_network_->topInstance());
  sta::Net* n_sg_out
      = sta_->makeNet("n_sg_eco_out", db_network_->topInstance());
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A1"),
                   db_network_->dbToSta(block_->findNet("n_nand")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e6")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e7")));
  sta_->connectPin(u_sg1,
                   nor4_x1->findLibertyPort("A4"),
                   db_network_->dbToSta(block_->findNet("e8")));
  sta_->connectPin(u_sg1, nor4_x1->findLibertyPort("ZN"), n_sg_mid);
  sta_->connectPin(u_sg2, nand3_x2->findLibertyPort("A1"), n_sg_mid);
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("e9")));
  sta_->connectPin(u_sg2,
                   nand3_x2->findLibertyPort("A3"),
                   db_network_->dbToSta(block_->findNet("e10")));
  sta_->connectPin(u_sg2, nand3_x2->findLibertyPort("ZN"), n_sg_out);
  sta_->connectPin(ff_sg, dff_x1->findLibertyPort("D"), n_sg_out);
  sta_->connectPin(ff_sg,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));
  odb::dbNet* mid_db = db_network_->flatNet(db_network_->findPin(u_sg1, "ZN"));
  ASSERT_NE(mid_db, nullptr);
  const std::string mid_net_name = mid_db->getName();

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);
  const std::vector<uint64_t> orig_tt = evaluateNetTruthTable();
  decomposer.prepareForPhase();
  const DecompPlan aoi_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  const DecompPlan sg_plan = decomposer.planInstance(
      u_sg1, 0.5e-12f, /*skew_safe=*/true, /*allow_supergate=*/true);
  ASSERT_TRUE(aoi_plan.valid());
  ASSERT_TRUE(sg_plan.valid());

  odb::dbDatabase::beginEco(block_);
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    committer.beginJournal();
    Target t_aoi;
    t_aoi.driver_pin = db_network_->findPin(aoi_inst, aoi_plan.orig_out_port);
    DecomposeCandidate aoi_cand(resizer_, t_aoi, decomposer, aoi_plan);
    ASSERT_TRUE(committer.commit(aoi_cand).accepted);
    Target t_sg;
    t_sg.driver_pin = db_network_->findPin(u_sg2, sg_plan.sink_out_port);
    DecomposeMtCandidate sg_cand(
        resizer_, t_sg, decomposer, std::make_shared<DecompPlan>(sg_plan));
    ASSERT_TRUE(committer.commit(sg_cand).accepted);
    committer.commitJournal();
  }
  ASSERT_EQ(block_->findInst("u_aoi"), nullptr);
  ASSERT_EQ(block_->findInst("u_sg_eco1"), nullptr);
  ASSERT_EQ(block_->findInst("u_sg_eco2"), nullptr);
  ASSERT_EQ(block_->findNet(mid_net_name.c_str()), nullptr);

  odb::dbDatabase::undoEco(block_);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  EXPECT_NE(block_->findInst("u_sg_eco1"), nullptr);
  EXPECT_NE(block_->findInst("u_sg_eco2"), nullptr);
  EXPECT_NE(block_->findNet(mid_net_name.c_str()), nullptr);
  EXPECT_EQ(evaluateNetTruthTable(), orig_tt);

  // (c) -repair_tns 0 backward cone traversal stops at timing-disabled arcs
  // rather than bleeding across disabled arcs into unrelated endpoints' cones.
  sta::LibertyCell* buf_x1 = db_network_->findLibertyCell("BUF_X1");
  sta::LibertyCell* or2_x1 = db_network_->findLibertyCell("OR2_X1");
  ASSERT_NE(buf_x1, nullptr);
  ASSERT_NE(or2_x1, nullptr);
  sta::Instance* ff_launch
      = resizer_.makeInstance(dff_x1,
                              "ff_tns_launch",
                              db_network_->topInstance(),
                              odb::Point(3800, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* cur_net = sta_->makeNet("n_tns_0", db_network_->topInstance());
  sta_->connectPin(ff_launch,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));
  sta_->connectPin(ff_launch, dff_x1->findLibertyPort("Q"), cur_net);
  for (int i = 0; i < 12; ++i) {
    const std::string bname = "b_tns_" + std::to_string(i);
    const std::string nname = "n_tns_" + std::to_string(i + 1);
    sta::Instance* b_inst
        = resizer_.makeInstance(buf_x1,
                                bname.c_str(),
                                db_network_->topInstance(),
                                odb::Point(5320 + i * 1140, 11200),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta::Net* nxt_net
        = sta_->makeNet(nname.c_str(), db_network_->topInstance());
    sta_->connectPin(b_inst, buf_x1->findLibertyPort("A"), cur_net);
    sta_->connectPin(b_inst, buf_x1->findLibertyPort("Z"), nxt_net);
    cur_net = nxt_net;
  }
  sta::Instance* u_bridge
      = resizer_.makeInstance(or2_x1,
                              "u_tns_bridge",
                              db_network_->topInstance(),
                              odb::Point(19380, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* ff_worse
      = resizer_.makeInstance(dff_x1,
                              "ff_tns_worse",
                              db_network_->topInstance(),
                              odb::Point(20900, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_worse_d = sta_->makeNet("n_tns_d", db_network_->topInstance());
  sta_->connectPin(u_bridge, or2_x1->findLibertyPort("A1"), cur_net);
  sta_->connectPin(u_bridge,
                   or2_x1->findLibertyPort("A2"),
                   db_network_->dbToSta(block_->findNet("n_aoi")));
  sta_->connectPin(u_bridge, or2_x1->findLibertyPort("ZN"), n_worse_d);
  sta_->connectPin(ff_worse, dff_x1->findLibertyPort("D"), n_worse_d);
  sta_->connectPin(ff_worse,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));
  sta_->disable(u_bridge,
                or2_x1->findLibertyPort("A2"),
                or2_x1->findLibertyPort("ZN"),
                sta_->cmdMode()->sdc());
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  const float worse_slack
      = sta::delayAsFloat(sta_->slack(db_network_->findPin(ff_worse, "D"),
                                      sta::RiseFallBoth::riseFall(),
                                      sta_->scenes(),
                                      sta::MinMax::max()));
  const float u_ff_slack = sta::delayAsFloat(sta_->slack(
      db_network_->findPin(db_network_->dbToSta(block_->findInst("u_ff")), "D"),
      sta::RiseFallBoth::riseFall(),
      sta_->scenes(),
      sta::MinMax::max()));
  ASSERT_LT(worse_slack, u_ff_slack - 0.05e-9f);

  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       /*repair_tns_end_percent=*/0.0,
                       100,
                       -1,
                       1,
                       false,
                       false,
                       {MoveType::kBuffer},
                       "DECOMPOSE",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  testing::internal::GetCapturedStdout();
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);

  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       /*repair_tns_end_percent=*/1.0,
                       100,
                       -1,
                       1,
                       false,
                       false,
                       {MoveType::kBuffer},
                       "DECOMPOSE",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  testing::internal::GetCapturedStdout();
  EXPECT_EQ(block_->findInst("u_aoi"), nullptr);
}

TEST_F(DecomposeTest, HierWireDisableScanInstInputSlewAreaBaselineAndModeTns)
{
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  LogicDecomposer decomposer(resizer_);

  // (1) Explicit input port max_transition on replacement primitives prevents
  // slew-violating decompositions while leaving unconstrained planning valid.
  decomposer.prepareForPhase();
  const DecompPlan base_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(base_plan.valid());
  std::vector<sta::LibertyPort*> capped_ports;
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* c = cell_iter.next();
      if (c == nullptr || std::string(c->name()).starts_with("AOI222")
          || std::string(c->name()).starts_with("BUF_")
          || std::string(c->name()).starts_with("DFF_")) {
        continue;
      }
      sta::LibertyCellPortIterator pit(c);
      while (pit.hasNext()) {
        sta::LibertyPort* p = pit.next();
        if (p != nullptr && p->direction()->isInput()) {
          p->setSlewLimit(1.0e-12f, sta::MinMax::max());
          capped_ports.push_back(p);
        }
      }
    }
  }
  {
    LogicDecomposer slew_decomp(resizer_);
    slew_decomp.prepareForPhase();
    EXPECT_FALSE(slew_decomp.planInstance(aoi_inst, 0.5e-12f).valid());
  }
  for (sta::LibertyPort* p : capped_ports) {
    p->setSlewLimit(1.0e-6f, sta::MinMax::max());
  }

  // (2) Unaffordable upsize baseline (AOI222_BIG larger than max_area_
  // headroom) suppresses decomposition when unconstrained, but must NOT
  // suppress an area-fitting decomposition under -max_utilization.
  const std::filesystem::path tmp_dir = testing::TempDir();
  const std::filesystem::path big_lib = tmp_dir / "aoi222_big.lib";
  const std::filesystem::path big_lef = tmp_dir / "aoi222_big.lef";
  {
    std::ofstream lib_os(big_lib);
    lib_os << R"LIB(library (BigEquivLib) {
  delay_model : table_lookup;
  time_unit : "1ns";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  leakage_power_unit : "1nW";
  capacitive_load_unit (1, ff);
  nom_process : 1.0; nom_temperature : 25.0; nom_voltage : 1.1;
  slew_lower_threshold_pct_rise : 30.0; slew_upper_threshold_pct_rise : 70.0;
  slew_lower_threshold_pct_fall : 30.0; slew_upper_threshold_pct_fall : 70.0;
  input_threshold_pct_rise : 50.0; input_threshold_pct_fall : 50.0;
  output_threshold_pct_rise : 50.0; output_threshold_pct_fall : 50.0;
  lu_table_template (TBIG) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.001, 0.50");
    index_2 ("0.10, 80.0");
  }
  cell (AOI222_BIG) {
    area : 8.512; cell_leakage_power : 50.0;
    pg_pin(VDD) { voltage_name : VDD; pg_type : primary_power; }
    pg_pin(VSS) { voltage_name : VSS; pg_type : primary_ground; }
    pin (A1) { direction : input; capacitance : 0.5; }
    pin (A2) { direction : input; capacitance : 0.5; }
    pin (B1) { direction : input; capacitance : 0.5; }
    pin (B2) { direction : input; capacitance : 0.5; }
    pin (C1) { direction : input; capacitance : 0.5; }
    pin (C2) { direction : input; capacitance : 0.5; }
    pin (ZN) { direction : output; max_capacitance : 200.0;
      function : "!(!(!(((A1 & A2) | (B1 & B2)) | (C1 & C2))))";
      timing () { related_pin : "A1"; timing_sense : negative_unate;
        cell_rise(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        cell_fall(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        rise_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        fall_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
      }
      timing () { related_pin : "A2"; timing_sense : negative_unate;
        cell_rise(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        cell_fall(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        rise_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        fall_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
      }
      timing () { related_pin : "B1"; timing_sense : negative_unate;
        cell_rise(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        cell_fall(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        rise_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        fall_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
      }
      timing () { related_pin : "B2"; timing_sense : negative_unate;
        cell_rise(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        cell_fall(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        rise_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        fall_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
      }
      timing () { related_pin : "C1"; timing_sense : negative_unate;
        cell_rise(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        cell_fall(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        rise_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        fall_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
      }
      timing () { related_pin : "C2"; timing_sense : negative_unate;
        cell_rise(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        cell_fall(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        rise_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
        fall_transition(TBIG) { values ("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
}
)LIB";
    std::ofstream lef_os(big_lef);
    lef_os << R"LEF(VERSION 5.7 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO AOI222_BIG
  CLASS CORE ; ORIGIN 0 0 ; SIZE 6.08 BY 1.4 ; SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN A1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.1 0.4 0.2 0.7 ; END END A1
  PIN A2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.3 0.4 0.4 0.7 ; END END A2
  PIN B1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.5 0.4 0.6 0.7 ; END END B1
  PIN B2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.7 0.4 0.8 0.7 ; END END B2
  PIN C1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.9 0.4 1.0 0.7 ; END END C1
  PIN C2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 1.1 0.4 1.2 0.7 ; END END C2
  PIN ZN DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 1.3 0.4 1.4 0.7 ; END END ZN
  PIN VDD DIRECTION INOUT ; USE POWER ; PORT LAYER metal1 ; RECT 0 1.3 6.08 1.4 ; END END VDD
  PIN VSS DIRECTION INOUT ; USE GROUND ; PORT LAYER metal1 ; RECT 0 0.0 6.08 0.1 ; END END VSS
  OBS LAYER metal1 ; RECT 1.5 0.15 1.6 1.2 ; END
END AOI222_BIG
END LIBRARY
)LEF";
  }
  ASSERT_NE(readLiberty(big_lib.string()), nullptr);
  ASSERT_NE(loadLibaryLef(db_->getTech(), "BigEquivLib", big_lef.string()),
            nullptr);
  resizer_.postReadLiberty();
  sta::LibertyCell* aoi_big = db_network_->findLibertyCell("AOI222_BIG");
  ASSERT_NE(aoi_big, nullptr);
  resizer_.makeEquivCells();
  resizer_.runRepairSetupPreamble();
  resizer_.setMaxUtilization(0.0);
  {
    LogicDecomposer unlim_decomp(resizer_);
    unlim_decomp.prepareForPhase();
    EXPECT_FALSE(unlim_decomp.planInstance(aoi_inst, 0.5e-12f).valid());
  }
  const double cur_design_area = resizer_.computeDesignArea();
  const double core_area = block_->getCoreArea().area()
                           / static_cast<double>(block_->getDbUnitsPerMicron())
                           / static_cast<double>(block_->getDbUnitsPerMicron())
                           * 1.0e-12;
  ASSERT_GT(core_area, 0.0);
  const double tight_budget
      = cur_design_area
        + std::max(0.0, static_cast<double>(base_plan.area_delta)) + 0.5e-12;
  resizer_.setMaxUtilization(std::min(0.99, tight_budget / core_area));
  {
    LogicDecomposer area_decomp(resizer_);
    area_decomp.prepareForPhase();
    EXPECT_TRUE(area_decomp.planInstance(aoi_inst, 0.5e-12f).valid());
  }
  resizer_.setDontUse(aoi_big, true);
  resizer_.makeEquivCells();
  resizer_.setMaxUtilization(0.0);

  // (3) Two modes disabling opposite serial arcs on a bridge from n_aoi into a
  // worse endpoint (with a leftover sceneless default mode) must not stitch
  // across modes under -repair_tns 0.
  odb::dbNet* n_aoi_flat = block_->findNet("n_aoi");
  ASSERT_NE(n_aoi_flat, nullptr);
  sta_->setCmdMode("mode1");
  sta_->setCmdMode("mode2");
  sta_->makeScene("m1_sc", "mode1", {}, {}, "", "");
  sta_->makeScene("m2_sc", "mode2", {}, {}, "", "");
  sta_->setCmdMode("orphan_mode");
  sta::Scene* m1_sc = sta_->findScene("m1_sc");
  sta::Scene* m2_sc = sta_->findScene("m2_sc");
  ASSERT_NE(m1_sc, nullptr);
  ASSERT_NE(m2_sc, nullptr);
  ASSERT_NE(sta_->findMode("orphan_mode"), nullptr);
  ASSERT_TRUE(sta_->findMode("orphan_mode")->scenes().empty());
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        m1_sc),
            nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        m2_sc),
            nullptr);
  sta_->setCmdScene(m1_sc);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }
  sta::Pin* clk_pin = db_network_->findPin("clk");
  ASSERT_NE(clk_pin, nullptr);
  for (sta::Scene* sc : {m1_sc, m2_sc}) {
    sta::Mode* m = sc->mode();
    sta::Sdc* m_sdc = m->sdc();
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(clk_pin);
    const sta::FloatSeq wf{0.0f, 0.24e-9f};
    sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", m);
    sta::Clock* m_clk = m_sdc->findClock("clk");
    ASSERT_NE(m_clk, nullptr);
    for (const char* port_name : primaryInputNames()) {
      const float idly
          = std::string(port_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
      sta_->setInputDelay(db_network_->findPin(port_name),
                          sta::RiseFallBoth::riseFall(),
                          m_clk,
                          sta::RiseFall::rise(),
                          nullptr,
                          false,
                          false,
                          sta::MinMaxAll::all(),
                          false,
                          idly,
                          m_sdc);
    }
  }
  sta::Sdc* sdc1 = m1_sc->mode()->sdc();
  sta::Mode* mode2 = m2_sc->mode();

  sta::LibertyCell* buf_x1 = db_network_->findLibertyCell("BUF_X1");
  sta::LibertyCell* or2_x1 = db_network_->findLibertyCell("OR2_X1");
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(buf_x1, nullptr);
  ASSERT_NE(or2_x1, nullptr);
  ASSERT_NE(dff_x1, nullptr);
  sta::Instance* ff_m_launch
      = resizer_.makeInstance(dff_x1,
                              "ff_mode_launch",
                              db_network_->topInstance(),
                              odb::Point(3800, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* cur_net = db_network_->makeNet("n_mode_0",
                                           db_network_->topInstance(),
                                           odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(ff_m_launch,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));
  sta_->connectPin(ff_m_launch, dff_x1->findLibertyPort("Q"), cur_net);
  for (int i = 0; i < 28; ++i) {
    const std::string bname = "b_mode_" + std::to_string(i);
    const std::string nname = "n_mode_hop_" + std::to_string(i);
    sta::Instance* b_inst
        = resizer_.makeInstance(buf_x1,
                                bname.c_str(),
                                db_network_->topInstance(),
                                odb::Point(5320 + i * 570, 11200),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta::Net* nxt_net = db_network_->makeNet(
        nname, db_network_->topInstance(), odb::dbNameUniquifyType::IF_NEEDED);
    sta_->connectPin(b_inst, buf_x1->findLibertyPort("A"), cur_net);
    sta_->connectPin(b_inst, buf_x1->findLibertyPort("Z"), nxt_net);
    cur_net = nxt_net;
  }
  sta::Instance* b_serial
      = resizer_.makeInstance(buf_x1,
                              "b_mode_serial",
                              db_network_->topInstance(),
                              odb::Point(18000, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_serial = db_network_->makeNet("n_mode_serial",
                                            db_network_->topInstance(),
                                            odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(
      b_serial, buf_x1->findLibertyPort("A"), db_network_->dbToSta(n_aoi_flat));
  sta_->connectPin(b_serial, buf_x1->findLibertyPort("Z"), n_serial);

  sta::Instance* u_m_bridge
      = resizer_.makeInstance(or2_x1,
                              "u_mode_bridge",
                              db_network_->topInstance(),
                              odb::Point(19380, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* ff_m_worse
      = resizer_.makeInstance(dff_x1,
                              "ff_mode_worse",
                              db_network_->topInstance(),
                              odb::Point(20900, 11200),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_m_d = db_network_->makeNet("n_mode_d",
                                         db_network_->topInstance(),
                                         odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_m_bridge, or2_x1->findLibertyPort("A1"), cur_net);
  sta_->connectPin(u_m_bridge, or2_x1->findLibertyPort("A2"), n_serial);
  sta_->connectPin(u_m_bridge, or2_x1->findLibertyPort("ZN"), n_m_d);
  sta_->connectPin(ff_m_worse, dff_x1->findLibertyPort("D"), n_m_d);
  sta_->connectPin(ff_m_worse,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));

  // Disable hop 1 in mode1 and hop 2 in mode2: neither mode has an active
  // path from u_aoi/ZN to ff_mode_worse/D!
  sta_->disable(b_serial,
                buf_x1->findLibertyPort("A"),
                buf_x1->findLibertyPort("Z"),
                sdc1);
  sta_->disable(u_m_bridge,
                or2_x1->findLibertyPort("A2"),
                or2_x1->findLibertyPort("ZN"),
                mode2->sdc());
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  const float worse_m_slack
      = sta::delayAsFloat(sta_->slack(db_network_->findPin(ff_m_worse, "D"),
                                      sta::RiseFallBoth::riseFall(),
                                      sta_->scenes(),
                                      sta::MinMax::max()));
  const float u_ff_m_slack = sta::delayAsFloat(sta_->slack(
      db_network_->findPin(db_network_->dbToSta(block_->findInst("u_ff")), "D"),
      sta::RiseFallBoth::riseFall(),
      sta_->scenes(),
      sta::MinMax::max()));
  ASSERT_LT(worse_m_slack, u_ff_m_slack - 0.05e-9f);
  decomposer.prepareForPhase();
  ASSERT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       /*repair_tns_end_percent=*/0.0,
                       100,
                       -1,
                       1,
                       false,
                       false,
                       {MoveType::kBuffer},
                       "DECOMPOSE",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  testing::internal::GetCapturedStdout();
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);

  // (4) Hierarchical pin set_disable_timing (Sdc::isDisabledWire) preserves
  // victim so OpenSTA pin deletion cannot erase disabled_wire_edges_.
  odb::dbModNet* top_n_aoi_mn
      = odb::dbModNet::create(block_->getTopModule(), "top_n_aoi_mn");
  for (odb::dbITerm* it : n_aoi_flat->getITerms()) {
    if (it->getInst()->getModule() == block_->getTopModule()) {
      it->connect(top_n_aoi_mn);
    }
  }
  odb::dbModule* obs_mod = odb::dbModule::create(block_, "ObsHierMod");
  odb::dbModBTerm* obs_in_bt = odb::dbModBTerm::create(obs_mod, "IN");
  obs_in_bt->setIoType(odb::dbIoType::INPUT);
  odb::dbMaster* buf_master = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_master, nullptr);
  odb::dbInst* obs_leaf = odb::dbInst::create(
      block_, buf_master, "obs_hier/u_leaf", false, obs_mod);
  obs_leaf->setLocation(15200, 8400);
  obs_leaf->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbModNet* obs_inner_mn = odb::dbModNet::create(obs_mod, "in_mn");
  obs_in_bt->connect(obs_inner_mn);
  obs_leaf->findITerm("A")->connect(n_aoi_flat, obs_inner_mn);
  odb::dbModInst* obs_mi
      = odb::dbModInst::create(block_->getTopModule(), obs_mod, "obs_hier");
  odb::dbModITerm* obs_mit = odb::dbModITerm::create(obs_mi, "IN", obs_in_bt);
  obs_mit->connect(top_n_aoi_mn);
  db_network_->registerHierModule(db_network_->dbToSta(obs_mod));

  sta::Pin* hier_in_pin = db_network_->dbToSta(obs_mit);
  ASSERT_NE(hier_in_pin, nullptr);
  ASSERT_TRUE(db_network_->isHierarchical(hier_in_pin));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  ASSERT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  sta_->disable(hier_in_pin, sdc1);
  sta::Pin* aoi_zn = db_network_->findPin(aoi_inst, "ZN");
  sta::Pin* obs_leaf_a
      = db_network_->findPin(db_network_->dbToSta(obs_leaf), "A");
  ASSERT_TRUE(sdc1->isDisabledWire(aoi_zn, obs_leaf_a));
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
  EXPECT_TRUE(sdc1->isDisabledWire(aoi_zn, obs_leaf_a));
  sta_->removeDisable(hier_in_pin, sdc1);
  ASSERT_FALSE(sdc1->isDisabledWire(aoi_zn, obs_leaf_a));
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  ASSERT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // (5) Combinational dbScanInst membership skips victim cleanly without
  // ODB-0505.
  odb::dbScanChain* chain = odb::dbScanChain::create(block_->getDft());
  // Like every DEF or insert_dft chain, it has a scan-in and a scan-out.
  chain->setScanIn(block_->findBTerm("in_crit"));
  chain->setScanOut(block_->findBTerm("out_q"));
  odb::dbScanPartition* part = odb::dbScanPartition::create(chain);
  odb::dbScanList* scan_list = odb::dbScanList::create(part);
  odb::dbScanInst* scan_inst = odb::dbScanInst::create(scan_list, aoi_db);
  scan_inst->setBits(0);
  ASSERT_NE(aoi_db->getScanInst(), nullptr);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, SkipsVictimWithTwoInputsOnOneNet)
{
  // With u_aoi B1 and B2 both on e2, a replacement NAND2 would get both of
  // its pins on e2.
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  sta::LibertyCell* aoi_cell = db_network_->libertyCell(aoi_inst);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
  sta_->disconnectPin(db_network_->findPin(aoi_inst, "B2"));
  sta_->connectPin(aoi_inst,
                   aoi_cell->findLibertyPort("B2"),
                   db_network_->dbToSta(block_->findNet("e2")));
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
}

TEST_F(DecomposeTest, GuardsOdbHaloWeightBlockageAndSdc)
{
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  odb::dbInst* nand_db = block_->findInst("u_nand");
  odb::dbInst* oai_db = block_->findInst("u_oai");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(nand_db, nullptr);
  ASSERT_NE(oai_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  sta::Instance* nand_inst = db_network_->dbToSta(nand_db);
  sta::Instance* oai_inst = db_network_->dbToSta(oai_db);
  ASSERT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
  ASSERT_TRUE(decomposer.isDecomposableInstance(nand_inst));
  ASSERT_TRUE(decomposer.isDecomposableInstance(oai_inst));

  // (1) Instance weight and halo metadata protect victims from lossy rewrite.
  aoi_db->setWeight(4);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  aoi_db->setWeight(0);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  oai_db->setHalo(100, 100, 100, 100, /*is_soft=*/false);
  EXPECT_FALSE(decomposer.isDecomposableInstance(oai_inst));

  // (2) A component-owned dbBlockage protects its owner instance.
  odb::dbBlockage* bkg
      = odb::dbBlockage::create(block_, 0, 0, 1000, 1000, aoi_db);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  odb::dbBlockage::destroy(bkg);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  // (3) Extended SDC constraints: set_clock_sense, set_voltage on net,
  // set_input_delay -reference_pin, and create_generated_clock -source pin.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);

  sta::PinSet* sense_pins = new sta::PinSet(db_network_);
  sense_pins->insert(db_network_->findPin(aoi_inst, "A1"));
  sta_->setClockSense(sense_pins, nullptr, sta::ClockSense::positive, sdc);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));

  sta::Instance* b_e2 = db_network_->dbToSta(block_->findInst("b_e2"));
  sta::Instance* b_e3 = db_network_->dbToSta(block_->findInst("b_e3"));
  ASSERT_TRUE(decomposer.isDecomposableInstance(b_e2));
  ASSERT_TRUE(decomposer.isDecomposableInstance(b_e3));
  sta_->setVoltage(db_network_->dbToSta(block_->findNet("e2")),
                   sta::MinMax::max(),
                   0.9f,
                   sdc);
  EXPECT_FALSE(decomposer.isDecomposableInstance(b_e2));

  sta_->setInputDelay(db_network_->findPin("in10"),
                      sta::RiseFallBoth::riseFall(),
                      clk,
                      sta::RiseFall::rise(),
                      db_network_->findPin(b_e3, "Z"),
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      true,
                      0.01e-9f,
                      sdc);
  // The SDC object caches are rebuilt at each phase start.
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(b_e3));

  sta::PinSet gen_pins(db_network_);
  gen_pins.insert(db_network_->findPin("out_q"));
  const sta::IntSeq gen_edges;
  const sta::FloatSeq gen_shifts;
  sta_->makeGeneratedClock("gclk_src_pin",
                           gen_pins,
                           false,
                           db_network_->findPin(nand_inst, "ZN"),
                           clk,
                           2,
                           0,
                           0.0f,
                           false,
                           false,
                           gen_edges,
                           gen_shifts,
                           "",
                           sta_->cmdMode());
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.isDecomposableInstance(nand_inst));
}

TEST_F(DecomposeTest, GuardsAnnotationsFanoutBoundarySlewAndWnsOnly)
{
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
  sta::Pin* aoi_a1 = db_network_->findPin(aoi_inst, "A1");
  sta::Pin* aoi_zn = db_network_->findPin(aoi_inst, "ZN");
  ASSERT_NE(aoi_a1, nullptr);
  ASSERT_NE(aoi_zn, nullptr);
  sta::Graph* graph = sta_->graph();
  const sta::DcalcAPIndex ap
      = sta_->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max());

  // (1) User pin power activity, annotated slew, annotated cell arc delay, and
  // annotated incident wire delay all protect the victim.
  sta_->power()->setUserActivity(
      aoi_a1, 0.25f, 0.5f, sta::PwrActivityOrigin::user);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  sta_->power()->unsetUserActivity(aoi_a1);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  sta::Vertex* a1_v = graph->pinLoadVertex(aoi_a1);
  sta_->setAnnotatedSlew(aoi_a1,
                         sta_->cmdMode(),
                         sta::MinMaxAll::all(),
                         sta::RiseFallBoth::riseFall(),
                         12.0e-12f);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  sta_->unsetAnnotatedSlew(aoi_a1,
                           sta_->cmdMode(),
                           sta::MinMaxAll::all(),
                           sta::RiseFallBoth::riseFall());
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  sta::Vertex* zn_v = graph->pinDrvrVertex(aoi_zn);
  sta::Edge* cell_edge = nullptr;
  {
    sta::VertexInEdgeIterator eit(zn_v, graph);
    while (eit.hasNext()) {
      sta::Edge* e = eit.next();
      if (!e->isWire()) {
        cell_edge = e;
        break;
      }
    }
  }
  ASSERT_NE(cell_edge, nullptr);
  const sta::TimingArc* cell_arc = cell_edge->timingArcSet()->arcs().front();
  graph->setArcDelayAnnotated(cell_edge, cell_arc, ap, true);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  graph->setArcDelayAnnotated(cell_edge, cell_arc, ap, false);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  sta::Edge* wire_edge = nullptr;
  {
    sta::VertexInEdgeIterator eit(a1_v, graph);
    while (eit.hasNext()) {
      sta::Edge* e = eit.next();
      if (e->isWire()) {
        wire_edge = e;
        break;
      }
    }
  }
  ASSERT_NE(wire_edge, nullptr);
  graph->setWireDelayAnnotated(wire_edge, sta::RiseFall::rise(), ap, true);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  graph->setWireDelayAnnotated(wire_edge, sta::RiseFall::rise(), ap, false);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  // (2) Weighted Liberty fanout_load > max_fanout rejects both planning and
  // live applyPlan.
  const DecompPlan pre_fo_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(pre_fo_plan.valid());
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Instance* b_e1_inst = db_network_->dbToSta(block_->findInst("b_e1"));
  ASSERT_NE(b_e1_inst, nullptr);
  sta_->setFanoutLimit(
      db_network_->cell(b_e1_inst), sta::MinMax::max(), 2.0f, sdc);
  auto set_prim_fanout_load = [&](const float fo_load) {
    std::unique_ptr<sta::LibertyLibraryIterator> it(
        db_network_->libertyLibraryIterator());
    while (it->hasNext()) {
      sta::LibertyLibrary* lib = it->next();
      sta::LibertyCellIterator cit(lib);
      while (cit.hasNext()) {
        sta::LibertyCell* c = cit.next();
        if (c == nullptr || std::string(c->name()).starts_with("AOI222")
            || std::string(c->name()).starts_with("BUF_")
            || std::string(c->name()).starts_with("DFF_")) {
          continue;
        }
        sta::LibertyCellPortIterator pit(c);
        while (pit.hasNext()) {
          sta::LibertyPort* p = pit.next();
          if (p != nullptr && p->direction()->isInput()) {
            p->setFanoutLoad(fo_load);
          }
        }
      }
    }
  };
  set_prim_fanout_load(3.0f);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
  std::vector<sta::Instance*> created;
  EXPECT_FALSE(decomposer.applyPlan(pre_fo_plan, created));
  set_prim_fanout_load(1.0f);
  sta_->setFanoutLimit(
      db_network_->cell(b_e1_inst), sta::MinMax::max(), 20.0f, sdc);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  ASSERT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // (3) Downstream top-level BTerm output port set_max_transition blocks
  // planning and rolls back a slower replacement via DecomposeCandidate::apply.
  odb::dbNet* n_aoi_db = block_->findNet("n_aoi");
  ASSERT_NE(n_aoi_db, nullptr);
  odb::dbBTerm* slew_bterm = odb::dbBTerm::create(n_aoi_db, "out_slew_probe");
  ASSERT_NE(slew_bterm, nullptr);
  slew_bterm->setIoType(odb::dbIoType::OUTPUT);
  sta::Pin* slew_bpin = db_network_->dbToSta(slew_bterm);
  sta::Port* slew_port = db_network_->port(slew_bpin);
  ASSERT_NE(slew_port, nullptr);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta_->setSlewLimit(slew_port, sta::MinMax::max(), 4.0e-12f, sdc);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // Force a pre-built plan with a smaller X1 root driver onto n_aoi while
  // out_slew_probe enforces 4 ps max_transition; DecomposeCandidate::apply
  // must detect the worsened receiver slew and undo cleanly.
  DecompPlan slower_root_plan = pre_fo_plan;
  sta::LibertyCell* nand2_x1 = db_network_->findLibertyCell("NAND2_X1");
  sta::LibertyCell* inv_x1 = db_network_->findLibertyCell("INV_X1");
  if (slower_root_plan.nodes.back().op == PrimOp::kInv && inv_x1 != nullptr) {
    slower_root_plan.nodes.back().cell = inv_x1;
    slower_root_plan.nodes.back().out_port = inv_x1->findLibertyPort("ZN");
    slower_root_plan.nodes.back().in_ports[0] = inv_x1->findLibertyPort("A");
  } else if (slower_root_plan.nodes.back().op == PrimOp::kNand2
             && nand2_x1 != nullptr) {
    slower_root_plan.nodes.back().cell = nand2_x1;
    slower_root_plan.nodes.back().out_port = nand2_x1->findLibertyPort("ZN");
    slower_root_plan.nodes.back().in_ports[0] = nand2_x1->findLibertyPort("A1");
    slower_root_plan.nodes.back().in_ports[1] = nand2_x1->findLibertyPort("A2");
  }
  Target cand_target;
  cand_target.driver_pin = aoi_zn;
  DecomposeCandidate guarded_cand(
      resizer_, cand_target, decomposer, slower_root_plan);
  if (!guarded_cand.apply().accepted) {
    EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  } else {
    // If the replacement root did not worsen receiver slew, undo before step 4.
    FAIL() << "Expected slower root replacement to fail boundary slew guard.";
  }

  sta_->setSlewLimit(slew_port, sta::MinMax::max(), 500.0e-12f, sdc);
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  ASSERT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // (4) Under -repair_tns 0, SetupDecomposePolicy must NOT admit u_aoi through
  // a false-path branch into a worse endpoint nor ratchet on u_ff's secondary
  // TNS improvement.
  sta::LibertyCell* buf_x1 = db_network_->findLibertyCell("BUF_X1");
  sta::LibertyCell* or2_x1 = db_network_->findLibertyCell("OR2_X1");
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(buf_x1, nullptr);
  ASSERT_NE(or2_x1, nullptr);
  ASSERT_NE(dff_x1, nullptr);

  sta::Net* chain_net = db_network_->dbToSta(block_->findNet("c5"));
  for (int i = 0; i < 12; ++i) {
    const std::string bname = "b_wns0_slow_" + std::to_string(i);
    const std::string nname = "n_wns0_slow_" + std::to_string(i);
    sta::Instance* bi
        = resizer_.makeInstance(buf_x1,
                                bname.c_str(),
                                db_network_->topInstance(),
                                odb::Point(20000 + i * 760, 8400),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta::Net* ni = db_network_->makeNet(
        nname, db_network_->topInstance(), odb::dbNameUniquifyType::IF_NEEDED);
    sta_->connectPin(bi, buf_x1->findLibertyPort("A"), chain_net);
    sta_->connectPin(bi, buf_x1->findLibertyPort("Z"), ni);
    chain_net = ni;
  }
  sta::Instance* b_fp
      = resizer_.makeInstance(buf_x1,
                              "b_wns0_fp",
                              db_network_->topInstance(),
                              odb::Point(26000, 8400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_fp = db_network_->makeNet("n_wns0_fp",
                                        db_network_->topInstance(),
                                        odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(
      b_fp, buf_x1->findLibertyPort("A"), db_network_->dbToSta(n_aoi_db));
  sta_->connectPin(b_fp, buf_x1->findLibertyPort("Z"), n_fp);

  sta::Instance* u_merge
      = resizer_.makeInstance(or2_x1,
                              "u_wns0_merge",
                              db_network_->topInstance(),
                              odb::Point(27520, 8400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* ff_bad
      = resizer_.makeInstance(dff_x1,
                              "ff_wns0_bad",
                              db_network_->topInstance(),
                              odb::Point(29040, 8400),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_bad_d = db_network_->makeNet("n_wns0_bad_d",
                                           db_network_->topInstance(),
                                           odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_merge, or2_x1->findLibertyPort("A1"), chain_net);
  sta_->connectPin(u_merge, or2_x1->findLibertyPort("A2"), n_fp);
  sta_->connectPin(u_merge, or2_x1->findLibertyPort("ZN"), n_bad_d);
  sta_->connectPin(ff_bad, dff_x1->findLibertyPort("D"), n_bad_d);
  sta_->connectPin(ff_bad,
                   dff_x1->findLibertyPort("CK"),
                   db_network_->dbToSta(block_->findNet("clk")));

  sta::PinSet* thru_pins = new sta::PinSet(db_network_);
  thru_pins->insert(db_network_->findPin(b_fp, "A"));
  sta::ExceptionThru* thru = sta_->makeExceptionThru(
      thru_pins, nullptr, nullptr, sta::RiseFallBoth::riseFall(), sdc);
  sta::ExceptionThruSeq* thrus = new sta::ExceptionThruSeq;
  thrus->push_back(thru);
  sta::PinSet* to_pins = new sta::PinSet(db_network_);
  to_pins->insert(db_network_->findPin(ff_bad, "D"));
  sta::ExceptionTo* to_ep = sta_->makeExceptionTo(to_pins,
                                                  nullptr,
                                                  nullptr,
                                                  sta::RiseFallBoth::riseFall(),
                                                  sta::RiseFallBoth::riseFall(),
                                                  sdc);
  sta_->makeFalsePath(nullptr, thrus, to_ep, sta::MinMaxAll::all(), "", sdc);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  const float bad_slk
      = sta::delayAsFloat(sta_->slack(db_network_->findPin(ff_bad, "D"),
                                      sta::RiseFallBoth::riseFall(),
                                      sta_->scenes(),
                                      sta::MinMax::max()));
  const float sec_slk = sta::delayAsFloat(sta_->slack(
      db_network_->findPin(db_network_->dbToSta(block_->findInst("u_ff")), "D"),
      sta::RiseFallBoth::riseFall(),
      sta_->scenes(),
      sta::MinMax::max()));
  ASSERT_LT(bad_slk, sec_slk - 0.05e-9f);

  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       /*repair_tns_end_percent=*/0.0,
                       100,
                       -1,
                       1,
                       false,
                       false,
                       {MoveType::kBuffer},
                       "DECOMPOSE",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  testing::internal::GetCapturedStdout();
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
}

TEST_F(DecomposeTest, RejectsVictimWithUnmodeledPhysicalSignalPin)
{
  const std::filesystem::path tmp_dir = testing::TempDir();
  const std::filesystem::path aux_lib = tmp_dir / "aux_unmodeled.lib";
  const std::filesystem::path aux_lef = tmp_dir / "aux_unmodeled.lef";
  {
    std::ofstream lib_os(aux_lib);
    lib_os << R"LIB(library (AuxUnmodeledLib) {
  technology (cmos); delay_model : table_lookup;
  time_unit : "1ns"; leakage_power_unit : "1nW"; voltage_unit : "1V";
  current_unit : "1mA"; pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1,ff);
  nom_process : 1.0; nom_temperature : 25.0; nom_voltage : 1.1;
  default_max_transition : 0.20;
  lu_table_template(T2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.001, 0.200"); index_2 ("0.100, 60.000");
  }
  cell (NOR3_AUX_OUT) {
    area : 2.128; cell_leakage_power : 25.0;
    pin (A1) { direction : input; capacitance : 1.5; }
    pin (A2) { direction : input; capacitance : 1.5; }
    pin (A3) { direction : input; capacitance : 1.5; }
    pin (ZN) { direction : output; max_capacitance : 90.0;
      function : "!((A1 | A2) | A3)";
      timing () { related_pin : "A1"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        cell_fall(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        rise_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
        fall_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
      }
      timing () { related_pin : "A2"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        cell_fall(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        rise_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
        fall_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
      }
      timing () { related_pin : "A3"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        cell_fall(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        rise_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
        fall_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
      }
    }
  }
  cell (NOR3_AUX_IN) {
    area : 2.128; cell_leakage_power : 25.0;
    pin (A1) { direction : input; capacitance : 1.5; }
    pin (A2) { direction : input; capacitance : 1.5; }
    pin (A3) { direction : input; capacitance : 1.5; }
    pin (ZN) { direction : output; max_capacitance : 90.0;
      function : "!((A1 | A2) | A3)";
      timing () { related_pin : "A1"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        cell_fall(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        rise_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
        fall_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
      }
      timing () { related_pin : "A2"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        cell_fall(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        rise_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
        fall_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
      }
      timing () { related_pin : "A3"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        cell_fall(T2) { values ("0.080, 0.140", "0.100, 0.180"); }
        rise_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
        fall_transition(T2) { values ("0.040, 0.090", "0.060, 0.120"); }
      }
    }
  }
}
)LIB";
    std::ofstream lef_os(aux_lef);
    lef_os << R"LEF(VERSION 5.7 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO NOR3_AUX_OUT
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.52 BY 1.4 ; SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN A1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.1 0.4 0.2 0.7 ; END END A1
  PIN A2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.3 0.4 0.4 0.7 ; END END A2
  PIN A3 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.5 0.4 0.6 0.7 ; END END A3
  PIN ZN DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.7 0.4 0.8 0.7 ; END END ZN
  PIN AUX DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.9 0.4 1.0 0.7 ; END END AUX
END NOR3_AUX_OUT
MACRO NOR3_AUX_IN
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.52 BY 1.4 ; SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN A1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.1 0.4 0.2 0.7 ; END END A1
  PIN A2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.3 0.4 0.4 0.7 ; END END A2
  PIN A3 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.5 0.4 0.6 0.7 ; END END A3
  PIN ZN DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.7 0.4 0.8 0.7 ; END END ZN
  PIN AUX DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.9 0.4 1.0 0.7 ; END END AUX
END NOR3_AUX_IN
END LIBRARY
)LEF";
  }
  ASSERT_NE(loadLibaryLef(db_->getTech(), "AuxUnmodeledLib", aux_lef.string()),
            nullptr);
  ASSERT_NE(readLiberty(aux_lib.string()), nullptr);

  sta::LibertyCell* aux_out_cell = db_network_->findLibertyCell("NOR3_AUX_OUT");
  sta::LibertyCell* aux_in_cell = db_network_->findLibertyCell("NOR3_AUX_IN");
  sta::LibertyCell* dff_x1 = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(aux_out_cell, nullptr);
  ASSERT_NE(aux_in_cell, nullptr);

  auto wire_aux_inst = [&](sta::LibertyCell* cell,
                           const char* name,
                           const char* out_net_name,
                           const char* aux_net_name,
                           const int x) -> odb::dbInst* {
    sta::Instance* inst
        = resizer_.makeInstance(cell,
                                name,
                                db_network_->topInstance(),
                                odb::Point(x, 5600),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta::Net* n_out = db_network_->makeNet(out_net_name,
                                           db_network_->topInstance(),
                                           odb::dbNameUniquifyType::IF_NEEDED);
    sta_->connectPin(inst,
                     cell->findLibertyPort("A1"),
                     db_network_->dbToSta(block_->findNet("c5")));
    sta_->connectPin(inst,
                     cell->findLibertyPort("A2"),
                     db_network_->dbToSta(block_->findNet("e1")));
    sta_->connectPin(inst,
                     cell->findLibertyPort("A3"),
                     db_network_->dbToSta(block_->findNet("e2")));
    sta_->connectPin(inst, cell->findLibertyPort("ZN"), n_out);
    odb::dbInst* dbi = db_network_->staToDb(inst);
    odb::dbNet* aux_db = odb::dbNet::create(block_, aux_net_name);
    dbi->findITerm("AUX")->connect(aux_db);
    sta::Instance* ff
        = resizer_.makeInstance(dff_x1,
                                (std::string("ff_") + name).c_str(),
                                db_network_->topInstance(),
                                odb::Point(x + 1900, 5600),
                                odb::dbNameUniquifyType::IF_NEEDED);
    sta_->connectPin(ff, dff_x1->findLibertyPort("D"), n_out);
    sta_->connectPin(ff,
                     dff_x1->findLibertyPort("CK"),
                     db_network_->dbToSta(block_->findNet("clk")));
    return dbi;
  };
  odb::dbInst* u_aux_out = wire_aux_inst(
      aux_out_cell, "u_aux_out", "n_aux_out", "net_aux_o", 9120);
  odb::dbInst* u_aux_in
      = wire_aux_inst(aux_in_cell, "u_aux_in", "n_aux_in", "net_aux_i", 13300);
  odb::dbBTerm* aux_bterm
      = odb::dbBTerm::create(block_->findNet("net_aux_o"), "out_aux_pin");
  aux_bterm->setIoType(odb::dbIoType::OUTPUT);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  ASSERT_EQ(db_network_->libertyPort(
                db_network_->dbToSta(u_aux_out->findITerm("AUX"))),
            nullptr);
  ASSERT_EQ(db_network_->libertyPort(
                db_network_->dbToSta(u_aux_in->findITerm("AUX"))),
            nullptr);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  EXPECT_FALSE(
      decomposer.isDecomposableInstance(db_network_->dbToSta(u_aux_out)));
  EXPECT_FALSE(
      decomposer.isDecomposableInstance(db_network_->dbToSta(u_aux_in)));
  EXPECT_FALSE(
      decomposer.planInstance(db_network_->dbToSta(u_aux_out), 0.5e-12f)
          .valid());
  EXPECT_FALSE(decomposer.planInstance(db_network_->dbToSta(u_aux_in), 0.5e-12f)
                   .valid());
  EXPECT_EQ(block_->findNet("net_aux_o")->getITerms().size(), 1U);
  EXPECT_EQ(block_->findNet("net_aux_i")->getITerms().size(), 1U);
}

TEST_F(DecomposeTest,
       BoundarySlewWatchProtectsFaninDriversSiblingsAndMultiScene)
{
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  sta::LibertyCell* buf_x1 = db_network_->findLibertyCell("BUF_X1");
  sta::LibertyCell* aoi22_x1 = db_network_->findLibertyCell("AOI22_X1");
  ASSERT_NE(buf_x2, nullptr);
  ASSERT_NE(buf_x1, nullptr);
  ASSERT_NE(aoi22_x1, nullptr);

  // Add a surviving sibling receiver u_side on fanin net e4.
  sta::Instance* u_side
      = resizer_.makeInstance(buf_x1,
                              "u_side_slew",
                              db_network_->topInstance(),
                              odb::Point(15200, 5600),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_side_out
      = db_network_->makeNet("n_side_slew_out",
                             db_network_->topInstance(),
                             odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_side,
                   buf_x1->findLibertyPort("A"),
                   db_network_->dbToSta(block_->findNet("e4")));
  sta_->connectPin(u_side, buf_x1->findLibertyPort("Z"), n_side_out);

  // Set up two scenes slew_s1 and slew_s2 before scaling primitive input caps.
  sta_->setCmdMode("slew_m1");
  sta_->setCmdMode("slew_m2");
  sta_->makeScene("slew_s1", "slew_m1", {}, {}, "", "");
  sta_->makeScene("slew_s2", "slew_m2", {}, {}, "", "");
  sta::Scene* s1 = sta_->findScene("slew_s1");
  sta::Scene* s2 = sta_->findScene("slew_s2");
  ASSERT_NE(s1, nullptr);
  ASSERT_NE(s2, nullptr);
  ASSERT_NE(
      readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib", s1),
      nullptr);
  ASSERT_NE(
      readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib", s2),
      nullptr);
  sta_->setCmdScene(s1);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }
  auto define_mode_timing = [&](sta::Mode* m) {
    sta::Sdc* m_sdc = m->sdc();
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->findPin("clk"));
    const sta::FloatSeq wf{0.0f, 0.24e-9f};
    sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", m);
    sta::Clock* m_clk = m_sdc->findClock("clk");
    ASSERT_NE(m_clk, nullptr);
    for (const char* port_name : primaryInputNames()) {
      const float idly
          = std::string(port_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
      sta_->setInputDelay(db_network_->findPin(port_name),
                          sta::RiseFallBoth::riseFall(),
                          m_clk,
                          sta::RiseFall::rise(),
                          nullptr,
                          false,
                          false,
                          sta::MinMaxAll::all(),
                          false,
                          idly,
                          m_sdc);
    }
  };
  define_mode_timing(s1->mode());
  define_mode_timing(s2->mode());
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  const sta::Pin* b_e4_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e4")), "Z");
  const sta::Pin* u_side_a = db_network_->findPin(u_side, "A");
  ASSERT_NE(b_e4_z, nullptr);
  ASSERT_NE(u_side_a, nullptr);

  // Plan before scaling replacement input caps so we obtain a real valid plan
  // for u_aoi, then scale all candidate primitive cells' input caps on every
  // scene so applying the plan measurably increases e4 load/slew.
  decomposer.prepareForPhase();
  DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan.valid());
  for (const DecompNode& node : plan.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    for (sta::Scene* sc : sta_->scenes()) {
      sta::LibertyCell* sc_cell = node.cell->sceneCell(sc, sta::MinMax::max());
      if (sc_cell == nullptr) {
        continue;
      }
      sta::LibertyCellPortIterator sc_pit(sc_cell);
      while (sc_pit.hasNext()) {
        sta::LibertyPort* p = sc_pit.next();
        if (p != nullptr && p->direction()->isInput()) {
          p->setCapacitance(p->capacitance() * 12.0f);
        }
      }
    }
  }
  sta_->updateTiming(true);

  const float pre_e4_slew
      = sta::delayAsFloat(sta_->slew(sta_->graph()->pinDrvrVertex(b_e4_z),
                                     sta::RiseFallBoth::riseFall(),
                                     {s2},
                                     sta::MinMax::max()));
  const float pre_side_slew
      = sta::delayAsFloat(sta_->slew(sta_->graph()->pinLoadVertex(u_side_a),
                                     sta::RiseFallBoth::riseFall(),
                                     {s2},
                                     sta::MinMax::max()));
  ASSERT_GT(pre_e4_slew, 0.0f);
  ASSERT_GT(pre_side_slew, 0.0f);

  // Probe the exact post-apply e4 driver and sibling slews with wide limits.
  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(plan, created));
  resizer_.updateParasiticsAndTiming();
  const float post_e4_slew
      = sta::delayAsFloat(sta_->slew(sta_->graph()->pinDrvrVertex(b_e4_z),
                                     sta::RiseFallBoth::riseFall(),
                                     {s2},
                                     sta::MinMax::max()));
  const float post_side_slew
      = sta::delayAsFloat(sta_->slew(sta_->graph()->pinLoadVertex(u_side_a),
                                     sta::RiseFallBoth::riseFall(),
                                     {s2},
                                     sta::MinMax::max()));
  resizer_.undoEcoAndUpdateTiming();
  ASSERT_GT(post_e4_slew, pre_e4_slew + 1.0e-12f);
  ASSERT_GT(post_side_slew, pre_side_slew + 1.0e-12f);

  // (1) Make s1 already violate heavily on b_e4/Z while s2 has a tight legal
  // limit strictly between pre_e4_slew and post_e4_slew.
  sta::LibertyPort* buf_z_s1
      = buf_x2->findLibertyPort("Z")->scenePort(s1, sta::MinMax::max());
  sta::LibertyPort* buf_z_s2
      = buf_x2->findLibertyPort("Z")->scenePort(s2, sta::MinMax::max());
  ASSERT_NE(buf_z_s1, nullptr);
  ASSERT_NE(buf_z_s2, nullptr);
  buf_z_s1->setSlewLimit(pre_e4_slew * 0.25f, sta::MinMax::max());
  buf_z_s2->setSlewLimit((pre_e4_slew + post_e4_slew) * 0.5f,
                         sta::MinMax::max());
  sta_->updateTiming(true);

  const BoundarySlewWatch drvr_watch
      = BoundarySlewWatch::capture(resizer_, plan);
  ASSERT_TRUE(drvr_watch.active());
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(plan, created));
  resizer_.updateParasiticsAndTiming();
  EXPECT_TRUE(drvr_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();

  // (2) Relax b_e4/Z limits and instead put a tight input slew limit ONLY on
  // surviving sibling receiver u_side_slew/A in s2 (while s1 violates heavily).
  buf_z_s1->setSlewLimit(1.0e-6f, sta::MinMax::max());
  buf_z_s2->setSlewLimit(1.0e-6f, sta::MinMax::max());
  sta::LibertyPort* side_a_s1
      = buf_x1->findLibertyPort("A")->scenePort(s1, sta::MinMax::max());
  sta::LibertyPort* side_a_s2
      = buf_x1->findLibertyPort("A")->scenePort(s2, sta::MinMax::max());
  ASSERT_NE(side_a_s1, nullptr);
  ASSERT_NE(side_a_s2, nullptr);
  side_a_s1->setSlewLimit(pre_side_slew * 0.25f, sta::MinMax::max());
  side_a_s2->setSlewLimit((pre_side_slew + post_side_slew) * 0.5f,
                          sta::MinMax::max());
  sta_->updateTiming(true);

  const BoundarySlewWatch sib_watch
      = BoundarySlewWatch::capture(resizer_, plan);
  ASSERT_TRUE(sib_watch.active());
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(plan, created));
  resizer_.updateParasiticsAndTiming();
  EXPECT_TRUE(sib_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();

  // (3) Verify end-to-end DECOMPOSE does not introduce a new s2 slew violation
  // on surviving sibling receiver u_side_slew/A.
  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       100.0,
                       100,
                       -1,
                       1,
                       false,
                       false,
                       {MoveType::kBuffer},
                       "DECOMPOSE",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  testing::internal::GetCapturedStdout();
  sta_->checkSlewsPreamble();
  sta::Slew slew = 0.0f;
  float lim = 0.0f;
  float slk = 0.0f;
  const sta::RiseFall* rf = nullptr;
  const sta::Scene* sc_out = nullptr;
  sta_->checkSlew(
      u_side_a, {s2}, sta::MinMax::max(), true, slew, lim, slk, rf, sc_out);
  ASSERT_NE(sc_out, nullptr);
  EXPECT_GE(slk, -1.0e-15f);
}

TEST_F(DecomposeTest, CountsLefOnlyReceiverInRootFanoutLimit)
{
  const std::filesystem::path tmp_dir = testing::TempDir();
  const std::filesystem::path lef_only_path = tmp_dir / "lef_only_load.lef";
  {
    std::ofstream lef_os(lef_only_path);
    lef_os << R"LEF(VERSION 5.7 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO LEF_ONLY_LOAD
  CLASS CORE ANTENNACELL ; ORIGIN 0 0 ; SIZE 0.19 BY 1.4 ; SYMMETRY X Y ;
  SITE FreePDK45_38x28_10R_NP_162NW_34O ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER metal1 ; RECT 0.06 0.42 0.13 0.75 ; END END A
END LEF_ONLY_LOAD
END LIBRARY
)LEF";
  }
  ASSERT_NE(
      loadLibaryLef(db_->getTech(), "LefOnlyLoadLib", lef_only_path.string()),
      nullptr);
  odb::dbMaster* lef_master = db_->findMaster("LEF_ONLY_LOAD");
  ASSERT_NE(lef_master, nullptr);
  odb::dbInst* u_lef = odb::dbInst::create(block_, lef_master, "u_lef_load");
  ASSERT_NE(u_lef, nullptr);
  u_lef->setLocation(19000, 2800);
  u_lef->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbNet* n_aoi_db = block_->findNet("n_aoi");
  ASSERT_NE(n_aoi_db, nullptr);
  if (odb::dbModNet* n_aoi_mod = block_->getTopModule()->getModNet("n_aoi")) {
    u_lef->findITerm("A")->connect(n_aoi_db, n_aoi_mod);
  } else {
    u_lef->findITerm("A")->connect(n_aoi_db);
  }
  ASSERT_EQ(
      db_network_->libertyPort(db_network_->dbToSta(u_lef->findITerm("A"))),
      nullptr);

  // Set max_fanout = 1 on every primitive cell except AOI222_* / NAND4_* /
  // BUF_* / DFF_*. n_aoi now has 1 Liberty load (u_nand/A1) + 1 LEF-only load
  // (u_lef_load/A) = 2.0.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  std::unique_ptr<sta::LibertyLibraryIterator> it(
      db_network_->libertyLibraryIterator());
  while (it->hasNext()) {
    sta::LibertyLibrary* lib = it->next();
    sta::LibertyCellIterator cit(lib);
    while (cit.hasNext()) {
      sta::LibertyCell* c = cit.next();
      if (c == nullptr || std::string(c->name()).starts_with("AOI222")
          || std::string(c->name()).starts_with("NAND4")
          || std::string(c->name()).starts_with("BUF_")
          || std::string(c->name()).starts_with("DFF_")) {
        continue;
      }
      sta_->setFanoutLimit(db_network_->cell(c), sta::MinMax::max(), 1.0f, sdc);
    }
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // Removing the LEF-only load brings fanout load back to 1.0, allowing repair.
  odb::dbInst::destroy(u_lef);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, EnforcesPerModeRootFanoutLimitsWithoutCrossModeMasking)
{
  sta::LibertyCell* nand4 = db_network_->findLibertyCell("NAND4_X4");
  sta::LibertyCell* aoi222 = db_network_->findLibertyCell("AOI222_X4");
  ASSERT_NE(nand4, nullptr);
  ASSERT_NE(aoi222, nullptr);
  nand4->findLibertyPort("A1")->setFanoutLoad(4.0f);

  sta_->setCmdMode("fo_m1");
  sta_->setCmdMode("fo_m2");
  sta_->makeScene("fo_s1", "fo_m1", {}, {}, "", "");
  sta_->makeScene("fo_s2", "fo_m2", {}, {}, "", "");
  sta::Scene* s1 = sta_->findScene("fo_s1");
  sta::Scene* s2 = sta_->findScene("fo_s2");
  ASSERT_NE(s1, nullptr);
  ASSERT_NE(s2, nullptr);
  ASSERT_NE(
      readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib", s1),
      nullptr);
  ASSERT_NE(
      readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib", s2),
      nullptr);
  sta_->setCmdScene(s1);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }
  auto define_clks = [&](sta::Mode* m) {
    sta::Sdc* m_sdc = m->sdc();
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->findPin("clk"));
    const sta::FloatSeq wf{0.0f, 0.24e-9f};
    sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", m);
    sta::Clock* m_clk = m_sdc->findClock("clk");
    ASSERT_NE(m_clk, nullptr);
    for (const char* port_name : primaryInputNames()) {
      const float idly
          = std::string(port_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
      sta_->setInputDelay(db_network_->findPin(port_name),
                          sta::RiseFallBoth::riseFall(),
                          m_clk,
                          sta::RiseFall::rise(),
                          nullptr,
                          false,
                          false,
                          sta::MinMaxAll::all(),
                          false,
                          idly,
                          m_sdc);
    }
  };
  define_clks(s1->mode());
  define_clks(s2->mode());

  // Mode 1: AOI222_X4 violates (limit 2 vs load 4).
  // Mode 2: AOI222_X4 is clean, but every candidate root cell has limit 3 (<
  // 4).
  sta_->setFanoutLimit(
      db_network_->cell(aoi222), sta::MinMax::max(), 2.0f, s1->mode()->sdc());
  std::unique_ptr<sta::LibertyLibraryIterator> it(
      db_network_->libertyLibraryIterator());
  while (it->hasNext()) {
    sta::LibertyLibrary* lib = it->next();
    sta::LibertyCellIterator cit(lib);
    while (cit.hasNext()) {
      sta::LibertyCell* c = cit.next();
      if (c == nullptr || std::string(c->name()).starts_with("AOI222")
          || std::string(c->name()).starts_with("NAND4")
          || std::string(c->name()).starts_with("BUF_")
          || std::string(c->name()).starts_with("DFF_")) {
        continue;
      }
      sta_->setFanoutLimit(
          db_network_->cell(c), sta::MinMax::max(), 3.0f, s2->mode()->sdc());
    }
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  // If mode 2 ALSO already violated at limit 3 on AOI222_X4, replacement with
  // limit 3 does not worsen mode 2 and is allowed.
  sta_->setFanoutLimit(
      db_network_->cell(aoi222), sta::MinMax::max(), 3.0f, s2->mode()->sdc());
  decomposer.prepareForPhase();
  EXPECT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, ProtectsComponentOwnedRoutingObstructionsAcrossMutations)
{
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  odb::dbInst* nand_db = block_->findInst("u_nand");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(nand_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  sta::Instance* nand_inst = db_network_->dbToSta(nand_db);
  ASSERT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
  ASSERT_TRUE(decomposer.isDecomposableInstance(nand_inst));

  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  odb::dbObstruction* obs1 = odb::dbObstruction::create(
      block_, metal2, 1000, 1000, 2000, 2000, aoi_db);
  ASSERT_NE(obs1, nullptr);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  EXPECT_TRUE(decomposer.isDecomposableInstance(nand_inst));

  // Destroy obs1 and immediately create obs2 on u_nand (same total count = 1)
  // to verify callback-based cache invalidation catches count-preserving swaps.
  odb::dbObstruction::destroy(obs1);
  odb::dbObstruction* obs2 = odb::dbObstruction::create(
      block_, metal2, 1000, 1000, 2000, 2000, nand_db);
  ASSERT_NE(obs2, nullptr);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
  EXPECT_FALSE(decomposer.isDecomposableInstance(nand_inst));

  odb::dbObstruction::destroy(obs2);
  EXPECT_TRUE(decomposer.isDecomposableInstance(nand_inst));
}

TEST_F(DecomposeTest, PreservesSupergateMidNetWeightXtalkTrackAndGlobalConnect)
{
  sta::LibertyCell* nor4_cell = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_cell = db_network_->findLibertyCell("NAND3_X2");
  ASSERT_NE(nor4_cell, nullptr);
  ASSERT_NE(nand3_cell, nullptr);

  odb::dbInst* old_aoi = block_->findInst("u_aoi");
  odb::dbInst* old_nand = block_->findInst("u_nand");
  ASSERT_NE(old_aoi, nullptr);
  ASSERT_NE(old_nand, nullptr);
  sta::Instance* top_inst = db_network_->topInstance();
  sta::Net* net_c5 = db_network_->dbToSta(block_->findNet("c5"));
  sta::Net* net_e1 = db_network_->dbToSta(block_->findNet("e1"));
  sta::Net* net_e2 = db_network_->dbToSta(block_->findNet("e2"));
  sta::Net* net_e3 = db_network_->dbToSta(block_->findNet("e3"));
  sta::Net* net_e6 = db_network_->dbToSta(block_->findNet("e6"));
  sta::Net* net_e7 = db_network_->dbToSta(block_->findNet("e7"));
  odb::dbNet* mid_db = block_->findNet("n_aoi");
  sta::Net* net_mid = db_network_->dbToSta(mid_db);
  sta::Net* net_out = db_network_->dbToSta(block_->findNet("n_nand"));

  for (odb::dbInst* dbi : {old_aoi, old_nand}) {
    sta::Instance* si = db_network_->dbToSta(dbi);
    std::vector<sta::Pin*> pins;
    std::unique_ptr<sta::InstancePinIterator> pit(db_network_->pinIterator(si));
    while (pit->hasNext()) {
      pins.push_back(pit->next());
    }
    for (sta::Pin* p : pins) {
      sta_->disconnectPin(p);
    }
    sta_->deleteInstance(si);
  }
  sta::Instance* u_nor4
      = resizer_.makeInstance(nor4_cell,
                              "u_nor4_mid",
                              top_inst,
                              odb::Point(30400, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_nand3
      = resizer_.makeInstance(nand3_cell,
                              "u_nand3_mid",
                              top_inst,
                              odb::Point(34200, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A1"), net_c5);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A2"), net_e1);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A3"), net_e2);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A4"), net_e3);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("ZN"), net_mid);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A1"), net_mid);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A2"), net_e6);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A3"), net_e7);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("ZN"), net_out);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  const DecompPlan baseline = decomposer.planInstance(
      u_nor4, 0.5e-12f, /*skew_safe=*/false, /*allow_supergate=*/true);
  ASSERT_TRUE(baseline.valid());
  ASSERT_FALSE(baseline.sink_inst_name.empty());
  std::vector<sta::Instance*> created;

  // (1) Nondefault net weight blocks supergate removal (both plan and apply).
  mid_db->setWeight(27);
  EXPECT_TRUE(
      decomposer.planInstance(u_nor4, 0.5e-12f, false, /*allow_supergate=*/true)
          .sink_inst_name.empty());
  EXPECT_FALSE(decomposer.applyPlan(baseline, created));
  mid_db->setWeight(1);

  // (2) Nondefault XTALK class blocks supergate removal.
  mid_db->setXTalkClass(3);
  EXPECT_TRUE(
      decomposer.planInstance(u_nor4, 0.5e-12f, false, /*allow_supergate=*/true)
          .sink_inst_name.empty());
  EXPECT_FALSE(decomposer.applyPlan(baseline, created));
  mid_db->setXTalkClass(0);

  // (3) Net track metadata blocks supergate removal.
  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  ASSERT_NE(
      odb::dbNetTrack::create(mid_db, metal2, odb::Rect(100, 100, 200, 200)),
      nullptr);
  EXPECT_TRUE(
      decomposer.planInstance(u_nor4, 0.5e-12f, false, /*allow_supergate=*/true)
          .sink_inst_name.empty());
  EXPECT_FALSE(decomposer.applyPlan(baseline, created));
  mid_db->clearTracks();

  // (4) Unmatched dbGlobalConnect rule targeting mid_net blocks supergate.
  odb::dbGlobalConnect* mid_gc
      = odb::dbGlobalConnect::create(mid_db, nullptr, "no_such_.*", "NO_PIN");
  ASSERT_NE(mid_gc, nullptr);
  EXPECT_TRUE(
      decomposer.planInstance(u_nor4, 0.5e-12f, false, /*allow_supergate=*/true)
          .sink_inst_name.empty());
  EXPECT_FALSE(decomposer.applyPlan(baseline, created));
  odb::dbGlobalConnect::destroy(mid_gc);

  // Once all four attributes are default/cleared, supergate planning succeeds.
  EXPECT_FALSE(
      decomposer.planInstance(u_nor4, 0.5e-12f, false, /*allow_supergate=*/true)
          .sink_inst_name.empty());
}

TEST_F(DecomposeTest, RejectsReplacementMissingTimingArcsOrLefPinMismatch)
{
  const std::filesystem::path lib_path = decomposeFixture("bad_prims.lib");
  const std::filesystem::path lef_path = decomposeFixture("bad_prims.lef");
  ASSERT_NE(loadLibaryLef(db_->getTech(), "BadPrimsLib", lef_path.string()),
            nullptr);
  ASSERT_NE(readLiberty(lib_path.string()), nullptr);

  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan.valid());
  bool used_cond_ok = false;
  for (const DecompNode& node : plan.nodes) {
    ASSERT_NE(node.cell, nullptr);
    const std::string cname = node.cell->name();
    EXPECT_NE(cname, "AND2_NO_A2_ARC");
    EXPECT_NE(cname, "NAND2_MISSING_LEF");
    EXPECT_NE(cname, "NAND2_EXTRA_LEF");
    if (cname == "AOI22_COND_OK") {
      used_cond_ok = true;
    }
  }
  EXPECT_TRUE(used_cond_ok);
  std::vector<sta::Instance*> created;
  EXPECT_TRUE(decomposer.applyPlan(plan, created));
  EXPECT_FALSE(created.empty());
}

TEST_F(DecomposeTest, SkipsReplacementWhoseNameFindsAnotherMaster)
{
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);

  // Collect the cells of the plan built with one LEF library.
  std::vector<std::string> plan_cells;
  {
    LogicDecomposer decomposer(resizer_);
    decomposer.prepareForPhase();
    const DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
    ASSERT_TRUE(plan.valid());
    for (const DecompNode& node : plan.nodes) {
      plan_cells.push_back(node.cell->name());
    }
  }
  std::ranges::sort(plan_cells);
  plan_cells.erase(std::ranges::unique(plan_cells).begin(), plan_cells.end());

  // A second LEF library defines those masters again on the same site.
  // Liberty now links the cells to the second masters, while instance
  // creation by name still finds the first ones.
  const std::filesystem::path lef_path
      = std::filesystem::path(testing::TempDir()) / "dup_masters.lef";
  {
    const double dbu = db_->getTech()->getDbUnitsPerMicron();
    std::ofstream lef_os(lef_path);
    lef_os << "VERSION 5.7 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n";
    for (const std::string& name : plan_cells) {
      odb::dbMaster* master = db_->findMaster(name.c_str());
      ASSERT_NE(master, nullptr);
      lef_os << "MACRO " << name << "\n  CLASS CORE ; ORIGIN 0 0 ; SIZE "
             << master->getWidth() / dbu << " BY " << master->getHeight() / dbu
             << " ;\n  SITE FreePDK45_38x28_10R_NP_162NW_34O ;\n";
      int pin_index = 0;
      for (odb::dbMTerm* mterm : master->getMTerms()) {
        if (mterm->getSigType().isSupply()) {
          continue;
        }
        const double x = 0.02 + 0.1 * pin_index++;
        lef_os << "  PIN " << mterm->getName() << " DIRECTION "
               << (mterm->getIoType() == odb::dbIoType::OUTPUT ? "OUTPUT"
                                                               : "INPUT")
               << " ; USE SIGNAL ; PORT LAYER metal1 ; RECT " << x << " 0.4 "
               << x + 0.05 << " 0.7 ; END END " << mterm->getName() << "\n";
      }
      lef_os << "END " << name << "\n";
    }
    lef_os << "END LIBRARY\n";
  }
  ASSERT_NE(loadLibaryLef(db_->getTech(), "DupMastersLib", lef_path.string()),
            nullptr);

  // Every replacement is created on the master the catalog validated.
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan.valid());
  for (const DecompNode& node : plan.nodes) {
    odb::dbMaster* validated
        = db_network_->staToDb(db_network_->cell(node.cell));
    EXPECT_EQ(db_->findMaster(node.cell->name().c_str()), validated)
        << node.cell->name();
  }
  std::vector<sta::Instance*> created;
  EXPECT_TRUE(decomposer.applyPlan(plan, created));
  EXPECT_FALSE(created.empty());
}

TEST_F(DecomposeTest, PreCtsSlewCompressionPreservesElectricalInputSlewLegality)
{
  // Connect primary input in2 directly to u_aoi/B1 with early arrival (-0.10ns)
  // and 90ps input slew, while limiting all AOI22_X1 input pins to 30ps.
  odb::dbInst* u_aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(u_aoi_db, nullptr);
  odb::dbNet* in2_db = block_->findNet("in2");
  ASSERT_NE(in2_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(u_aoi_db);
  sta::Pin* b1_pin = db_network_->findPin(aoi_inst, "B1");
  ASSERT_NE(b1_pin, nullptr);
  sta_->disconnectPin(b1_pin);
  sta_->connectPin(aoi_inst,
                   db_network_->libertyCell(aoi_inst)->findLibertyPort("B1"),
                   db_network_->dbToSta(in2_db));

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta::Pin* in2_pin = db_network_->findPin("in2");
  sta::Port* in2_port = db_network_->port(in2_pin);
  ASSERT_NE(in2_pin, nullptr);
  ASSERT_NE(in2_port, nullptr);
  sta_->setInputDelay(in2_pin,
                      sta::RiseFallBoth::riseFall(),
                      clk,
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      -0.10e-9f,
                      sdc);
  sta_->setInputSlew(in2_port,
                     sta::RiseFallBoth::riseFall(),
                     sta::MinMaxAll::all(),
                     0.090e-9f,
                     sdc);

  sta::LibertyCell* aoi22_x1 = db_network_->findLibertyCell("AOI22_X1");
  ASSERT_NE(aoi22_x1, nullptr);
  sta::LibertyCellPortIterator pit(aoi22_x1);
  while (pit.hasNext()) {
    sta::LibertyPort* p = pit.next();
    if (p != nullptr && p->direction()->isInput()) {
      p->setSlewLimit(0.030e-9f, sta::MinMax::max());
    }
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  testing::internal::CaptureStdout();
  resizer_.repairSetup(0.0,
                       100.0,
                       100,
                       -1,
                       1,
                       false,
                       false,
                       {MoveType::kBuffer},
                       "DECOMPOSE",
                       "",
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false,
                       false);
  testing::internal::GetCapturedStdout();

  sta_->checkSlewsPreamble();
  for (odb::dbITerm* iterm : in2_db->getITerms()) {
    const sta::Pin* pin = db_network_->dbToSta(iterm);
    if (pin == nullptr || !db_network_->isLoad(pin)) {
      continue;
    }
    sta::Slew slew = 0.0f;
    float lim = 0.0f;
    float slk = 0.0f;
    const sta::RiseFall* rf = nullptr;
    const sta::Scene* sc_out = nullptr;
    sta_->checkSlew(pin,
                    sta_->scenes(),
                    sta::MinMax::max(),
                    true,
                    slew,
                    lim,
                    slk,
                    rf,
                    sc_out);
    if (sc_out != nullptr) {
      EXPECT_GE(slk, -1.0e-15f);
    }
  }
}

TEST_F(DecomposeTest,
       PostEcoCapWatchRejectsNewViolationsAndAllowsImprovingPreExisting)
{
  // (1) Scale replacement primitive input capacitance on fanin net e4 so
  // decomposition deterministically increases b_e4/Z load capacitance across a
  // tight design max_capacitance; BoundarySlewWatch::violated must reject it.
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  const sta::Pin* b_e4_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e4")), "Z");
  const sta::Pin* b_e1_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e1")), "Z");
  ASSERT_NE(b_e4_z, nullptr);
  ASSERT_NE(b_e1_z, nullptr);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta::GraphDelayCalc* dcalc = sta_->graphDelayCalc();

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan probe = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(probe.valid());
  std::vector<std::pair<sta::LibertyPort*, float>> saved_caps;
  std::unordered_set<sta::LibertyPort*> scaled_ports;
  for (const DecompNode& node : probe.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    sta::LibertyCell* sc_cell
        = node.cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
    if (sc_cell == nullptr) {
      sc_cell = node.cell;
    }
    sta::LibertyCellPortIterator pit(sc_cell);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isInput()
          && scaled_ports.insert(p).second) {
        saved_caps.emplace_back(p, p->capacitance());
        p->setCapacitance(p->capacitance() * 12.0f);
      }
    }
  }
  sta_->updateTiming(true);
  const float pre_e4_cap
      = dcalc->loadCap(b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  resizer_.updateParasiticsAndTiming();
  const float post_e4_cap
      = dcalc->loadCap(b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  resizer_.undoEcoAndUpdateTiming();
  ASSERT_GT(post_e4_cap, pre_e4_cap + 1.0e-18f);

  const float tight_lim = (pre_e4_cap + post_e4_cap) * 0.5f;
  sta::Cell* top_cell = db_network_->cell(db_network_->topInstance());
  sta_->setCapacitanceLimit(
      top_cell, sta::MinMax::max(), tight_lim, sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  BoundarySlewWatch cap_watch = BoundarySlewWatch::capture(resizer_, probe);
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  cap_watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  EXPECT_TRUE(cap_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();

  // Restore replacement input caps and raise victim AOI222_X4 input cap so
  // decomposing u_aoi deterministically reduces load capacitance on all fanin
  // drivers including b_e1/Z.
  for (const auto& [port, orig_cap] : saved_caps) {
    port->setCapacitance(orig_cap);
  }
  sta::LibertyCell* aoi_cell = db_network_->libertyCell(aoi_inst);
  ASSERT_NE(aoi_cell, nullptr);
  sta::LibertyCell* aoi_sc
      = aoi_cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
  if (aoi_sc == nullptr) {
    aoi_sc = aoi_cell;
  }
  sta::LibertyCellPortIterator aoi_pit(aoi_sc);
  while (aoi_pit.hasNext()) {
    sta::LibertyPort* p = aoi_pit.next();
    if (p != nullptr && p->direction()->isInput()) {
      p->setCapacitance(p->capacitance() * 6.0f);
    }
  }
  sta_->setCapacitanceLimit(
      top_cell, sta::MinMax::max(), 1.0e-9f, sta_->cmdMode()->sdc());
  sta_->updateTiming(true);

  // (2) Pre-existing cap violation on a fanin driver (b_e1/Z) that IMPROVES
  // after decomposition must NOT be falsely rejected by BoundarySlewWatch.
  const float pre_e1_cap
      = dcalc->loadCap(b_e1_z, sta_->cmdScene(), sta::MinMax::max());
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(buf_x2, nullptr);
  buf_x2->findLibertyPort("Z")->setCapacitanceLimit(pre_e1_cap * 0.8f,
                                                    sta::MinMax::max());
  sta_->updateTiming(true);
  BoundarySlewWatch pre_viol_watch
      = BoundarySlewWatch::capture(resizer_, probe);
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  pre_viol_watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  const float post_e1_cap
      = dcalc->loadCap(b_e1_z, sta_->cmdScene(), sta::MinMax::max());
  ASSERT_LT(post_e1_cap, pre_e1_cap);
  EXPECT_FALSE(pre_viol_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();
}

TEST_F(DecomposeTest, SkipsSignalNetsWithOpenDbExtractionObjects)
{
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  odb::dbNet* n_aoi_db = block_->findNet("n_aoi");
  ASSERT_NE(aoi_db, nullptr);
  ASSERT_NE(n_aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  odb::dbCapNode* cap_node = odb::dbCapNode::create(n_aoi_db, 0, false);
  ASSERT_NE(cap_node, nullptr);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  odb::dbCapNode::destroy(cap_node);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));

  odb::dbRSeg* rseg = odb::dbRSeg::create(n_aoi_db, 0, 0, 0, true);
  ASSERT_NE(rseg, nullptr);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  odb::dbRSeg::destroy(rseg, n_aoi_db);
  EXPECT_TRUE(decomposer.isDecomposableInstance(aoi_inst));
}

TEST_F(DecomposeTest, SupergatePreservesMidNetNdr)
{
  sta::LibertyCell* nor4_cell = db_network_->findLibertyCell("NOR4_X1");
  sta::LibertyCell* nand3_cell = db_network_->findLibertyCell("NAND3_X2");
  ASSERT_NE(nor4_cell, nullptr);
  ASSERT_NE(nand3_cell, nullptr);

  odb::dbInst* old_aoi = block_->findInst("u_aoi");
  odb::dbInst* old_nand = block_->findInst("u_nand");
  ASSERT_NE(old_aoi, nullptr);
  ASSERT_NE(old_nand, nullptr);
  sta::Instance* top_inst = db_network_->topInstance();
  sta::Net* net_c5 = db_network_->dbToSta(block_->findNet("c5"));
  sta::Net* net_e1 = db_network_->dbToSta(block_->findNet("e1"));
  sta::Net* net_e2 = db_network_->dbToSta(block_->findNet("e2"));
  sta::Net* net_e3 = db_network_->dbToSta(block_->findNet("e3"));
  sta::Net* net_e6 = db_network_->dbToSta(block_->findNet("e6"));
  sta::Net* net_e7 = db_network_->dbToSta(block_->findNet("e7"));
  odb::dbNet* mid_db = block_->findNet("n_aoi");
  sta::Net* net_mid = db_network_->dbToSta(mid_db);
  sta::Net* net_out = db_network_->dbToSta(block_->findNet("n_nand"));

  for (odb::dbInst* dbi : {old_aoi, old_nand}) {
    sta::Instance* si = db_network_->dbToSta(dbi);
    std::vector<sta::Pin*> pins;
    std::unique_ptr<sta::InstancePinIterator> pit(db_network_->pinIterator(si));
    while (pit->hasNext()) {
      pins.push_back(pit->next());
    }
    for (sta::Pin* p : pins) {
      sta_->disconnectPin(p);
    }
    sta_->deleteInstance(si);
  }
  sta::Instance* u_nor4
      = resizer_.makeInstance(nor4_cell,
                              "u_nor4_ndr",
                              top_inst,
                              odb::Point(30400, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Instance* u_nand3
      = resizer_.makeInstance(nand3_cell,
                              "u_nand3_ndr",
                              top_inst,
                              odb::Point(34200, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A1"), net_c5);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A2"), net_e1);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A3"), net_e2);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("A4"), net_e3);
  sta_->connectPin(u_nor4, nor4_cell->findLibertyPort("ZN"), net_mid);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A1"), net_mid);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A2"), net_e6);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("A3"), net_e7);
  sta_->connectPin(u_nand3, nand3_cell->findLibertyPort("ZN"), net_out);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan baseline = decomposer.planInstance(
      u_nor4, 0.5e-12f, /*skew_safe=*/false, /*allow_supergate=*/true);
  ASSERT_TRUE(baseline.valid());
  ASSERT_FALSE(baseline.sink_inst_name.empty());
  std::vector<sta::Instance*> created;

  // Explicit NDR on intermediate net blocks supergate fusion.
  odb::dbTechNonDefaultRule* ndr
      = odb::dbTechNonDefaultRule::create(block_, "WIDE_MID");
  ASSERT_NE(ndr, nullptr);
  mid_db->setNonDefaultRule(ndr);
  EXPECT_TRUE(
      decomposer.planInstance(u_nor4, 0.5e-12f, false, /*allow_supergate=*/true)
          .sink_inst_name.empty());
  EXPECT_FALSE(decomposer.applyPlan(baseline, created));
  mid_db->setNonDefaultRule(nullptr);
}

TEST_F(DecomposeTest,
       CatalogRejectsMissingLinkArcsBinateGapsAndPartialDelayTables)
{
  const std::filesystem::path link_lib_path
      = decomposeFixture("arc_link_prims.lib");
  const std::filesystem::path scene_lib_path
      = decomposeFixture("arc_scene_prims.lib");
  const std::filesystem::path lef_path = decomposeFixture("arc_prims.lef");
  ASSERT_NE(loadLibaryLef(db_->getTech(), "ArcPrimsLib", lef_path.string()),
            nullptr);
  // Load link library (NAND2_LINK_NO_A2 missing A2->ZN on link cell) and
  // load complete scene library into a dedicated setup scene.
  ASSERT_NE(readLiberty(link_lib_path.string()), nullptr);
  sta_->setCmdMode("arc_m");
  sta_->makeScene("arc_s", "arc_m", {}, {}, "", "");
  sta::Scene* arc_s = sta_->findScene("arc_s");
  ASSERT_NE(arc_s, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        arc_s),
            nullptr);
  ASSERT_NE(readLiberty(scene_lib_path.string(), arc_s), nullptr);
  sta_->setCmdScene(arc_s);
  ep_.setHWireSignalRC(nullptr, arc_s, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, arc_s, 1.0e3, 1.0e-10);
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  const sta::FloatSeq wf{0.0f, 0.24e-9f};
  sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", arc_s->mode());
  sta::Clock* m_clk = arc_s->mode()->sdc()->findClock("clk");
  ASSERT_NE(m_clk, nullptr);
  for (const char* port_name : primaryInputNames()) {
    const float idly
        = std::string(port_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
    sta_->setInputDelay(db_network_->findPin(port_name),
                        sta::RiseFallBoth::riseFall(),
                        m_clk,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        false,
                        idly,
                        arc_s->mode()->sdc());
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan aoi_plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(aoi_plan.valid());
  bool used_complete_nand = false;
  for (const DecompNode& node : aoi_plan.nodes) {
    ASSERT_NE(node.cell, nullptr);
    const std::string cname = node.cell->name();
    EXPECT_NE(cname, "NAND2_LINK_NO_A2");
    EXPECT_NE(cname, "NAND2_NO_DELAY_TBL");
    EXPECT_NE(cname, "MUX2_HALF_SEL");
    if (cname == "NAND2_COMPLETE_FAST") {
      used_complete_nand = true;
    }
  }
  EXPECT_TRUE(used_complete_nand);

  // Replace u_aoi with slow 4-input MUX_AND2_SLOW ((!S & (A1 & A2)) | (S & B))
  // whose Shannon decomposition wrt late select S uses PrimOp::kMux2; verify
  // MUX2_HALF_SEL (missing negative-unate S->Z arc) is rejected while
  // MUX2_COMPLETE_FAST is admitted.
  sta::LibertyCell* mux_slow = db_network_->findLibertyCell("MUX_AND2_SLOW");
  ASSERT_NE(mux_slow, nullptr);
  sta::Net* net_c5 = db_network_->dbToSta(block_->findNet("c5"));
  sta::Net* net_e1 = db_network_->dbToSta(block_->findNet("e1"));
  sta::Net* net_e2 = db_network_->dbToSta(block_->findNet("e2"));
  sta::Net* net_e3 = db_network_->dbToSta(block_->findNet("e3"));
  sta::Net* net_aoi = db_network_->dbToSta(block_->findNet("n_aoi"));
  std::vector<sta::Pin*> aoi_pins;
  std::unique_ptr<sta::InstancePinIterator> pit(
      db_network_->pinIterator(aoi_inst));
  while (pit->hasNext()) {
    aoi_pins.push_back(pit->next());
  }
  for (sta::Pin* p : aoi_pins) {
    sta_->disconnectPin(p);
  }
  sta_->deleteInstance(aoi_inst);
  sta::Instance* u_mux
      = resizer_.makeInstance(mux_slow,
                              "u_mux_binate",
                              db_network_->topInstance(),
                              odb::Point(30400, 2800),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_mux, mux_slow->findLibertyPort("A1"), net_e1);
  sta_->connectPin(u_mux, mux_slow->findLibertyPort("A2"), net_e2);
  sta_->connectPin(u_mux, mux_slow->findLibertyPort("B"), net_e3);
  sta_->connectPin(u_mux, mux_slow->findLibertyPort("S"), net_c5);
  sta_->connectPin(u_mux, mux_slow->findLibertyPort("Z"), net_aoi);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  const DecompPlan mux_plan = decomposer.planInstance(u_mux, 0.5e-12f);
  ASSERT_TRUE(mux_plan.valid());
  bool used_complete_mux = false;
  for (const DecompNode& node : mux_plan.nodes) {
    ASSERT_NE(node.cell, nullptr);
    EXPECT_NE(std::string(node.cell->name()), "MUX2_HALF_SEL");
    if (std::string(node.cell->name()) == "MUX2_COMPLETE_FAST") {
      used_complete_mux = true;
    }
  }
  EXPECT_TRUE(used_complete_mux);
}

TEST_F(DecomposeTest, SkipsDecompositionOnSpefParasitics)
{
  const std::filesystem::path aoi_spef
      = std::filesystem::path(testing::TempDir()) / "aoi_out.spef";
  {
    std::ofstream os(aoi_spef);
    os << R"SPEF(*SPEF "IEEE 1481-1998"
*DESIGN "top"
*DATE "2026"
*VENDOR "OpenROAD"
*PROGRAM "TestDecompose"
*VERSION "1.0"
*DESIGN_FLOW "EXTERNAL_LOADS"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET n_aoi 6.0
*CONN
*I u_aoi:ZN O
*I u_nand:A1 I
*CAP
1 u_aoi:ZN 3.0
2 u_nand:A1 3.0
*RES
1 u_aoi:ZN u_nand:A1 30.0
*END
)SPEF";
  }

  // The Tcl read_spef trace marks est as SPEF-annotated after a good read.
  ASSERT_TRUE(sta_->readSpef("",
                             aoi_spef.string(),
                             db_network_->topInstance(),
                             nullptr,
                             sta::MinMaxAll::minMax(),
                             false,
                             true,
                             1.0f,
                             /*reduce=*/false,
                             /*replace=*/true));
  ep_.spefRead();
  sta_->updateTiming(true);
  ASSERT_LT(sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max())), 0.0f);

  auto run_setup
      = [&](const std::vector<MoveType>& sequence, const char* phases) {
          testing::internal::CaptureStdout();
          resizer_.repairSetup(0.0,
                               1.0,
                               10,
                               10,
                               10,
                               false,
                               false,
                               sequence,
                               phases,
                               "",
                               true,
                               true,
                               true,
                               true,
                               true,
                               true,
                               true,
                               true,
                               true);
          return testing::internal::GetCapturedStdout();
        };
  auto count_of = [](const std::string& log, const std::string& id) {
    int count = 0;
    for (size_t pos = log.find(id); pos != std::string::npos;
         pos = log.find(id, pos + id.size())) {
      ++count;
    }
    return count;
  };

  // (1) The DECOMPOSE phase warns once and leaves the netlist unchanged.
  const std::string phase_log = run_setup({MoveType::kBuffer}, "DECOMPOSE");
  EXPECT_EQ(count_of(phase_log, "RSZ-0114"), 1);
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);

  // (2) The decompose move warns once per LEGACY or PARALLEL_EVAL phase and
  // is never applied.
  const std::string legacy_log = run_setup({MoveType::kDecompose}, "LEGACY");
  EXPECT_EQ(count_of(legacy_log, "RSZ-0115"), 1);
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);
  const std::string pe_log = run_setup({MoveType::kDecompose}, "PARALLEL_EVAL");
  EXPECT_EQ(count_of(pe_log, "RSZ-0115"), 1);
  EXPECT_NE(block_->findInst("u_aoi"), nullptr);

  // (3) Estimating parasitics again enables decomposition.
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  ASSERT_FALSE(ep_.spefWasRead());
  sta_->updateTiming(true);
  const std::string est_log = run_setup({MoveType::kBuffer}, "DECOMPOSE");
  EXPECT_EQ(est_log.find("RSZ-0114"), std::string::npos);
  EXPECT_EQ(block_->findInst("u_aoi"), nullptr);
}

TEST_F(DecomposeTest, BoundarySlewWatchTracksRiseAndFallEdgesIndependently)
{
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  const sta::Pin* b_e4_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e4")), "Z");
  sta::LibertyCell* buf_x1 = db_network_->findLibertyCell("BUF_X1");
  ASSERT_NE(aoi_inst, nullptr);
  ASSERT_NE(b_e4_z, nullptr);
  ASSERT_NE(buf_x1, nullptr);

  // Add a surviving sibling receiver on e4 with large rise capacitance so
  // b_e4/Z stays the sole pin violating the clock data rise limit both before
  // and after decomposition (while strictly improving on rise).
  sta::Instance* u_side
      = resizer_.makeInstance(buf_x1,
                              "u_side_rf_edge",
                              db_network_->topInstance(),
                              odb::Point(15200, 5600),
                              odb::dbNameUniquifyType::IF_NEEDED);
  sta::Net* n_side_out
      = db_network_->makeNet("n_side_rf_edge_out",
                             db_network_->topInstance(),
                             odb::dbNameUniquifyType::IF_NEEDED);
  sta_->connectPin(u_side,
                   buf_x1->findLibertyPort("A"),
                   db_network_->dbToSta(block_->findNet("e4")));
  sta_->connectPin(u_side, buf_x1->findLibertyPort("Z"), n_side_out);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan probe = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(probe.valid());

  sta::LibertyCell* buf_x1_sc
      = buf_x1->sceneCell(sta_->cmdScene(), sta::MinMax::max());
  if (buf_x1_sc == nullptr) {
    buf_x1_sc = buf_x1;
  }
  sta::LibertyPort* side_a = buf_x1_sc->findLibertyPort("A");
  ASSERT_NE(side_a, nullptr);
  const float side_base_c = side_a->capacitance();
  side_a->setCapacitance(
      sta::RiseFall::rise(), sta::MinMax::max(), side_base_c * 50.0f);
  side_a->setCapacitance(
      sta::RiseFall::fall(), sta::MinMax::max(), side_base_c * 0.5f);

  // Make victim AOI222_X4 rise input cap large while replacement cells have
  // smaller rise cap (so rise slew strictly improves) and much larger fall cap
  // (so fall slew strictly degrades).
  sta::LibertyCell* aoi_cell = db_network_->libertyCell(aoi_inst);
  sta::LibertyCell* aoi_sc
      = aoi_cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
  if (aoi_sc == nullptr) {
    aoi_sc = aoi_cell;
  }
  {
    sta::LibertyCellPortIterator pit(aoi_sc);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isInput()) {
        const float base_c = p->capacitance();
        p->setCapacitance(
            sta::RiseFall::rise(), sta::MinMax::max(), base_c * 10.0f);
        p->setCapacitance(
            sta::RiseFall::fall(), sta::MinMax::max(), base_c * 0.5f);
      }
    }
  }
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(buf_x2, nullptr);
  buf_x2->findLibertyPort("Z")->setCapacitanceLimit(1.0e-9f,
                                                    sta::MinMax::max());
  std::unordered_set<sta::LibertyPort*> scaled_ports;
  for (const DecompNode& node : probe.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    sta::LibertyCell* sc_cell
        = node.cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
    if (sc_cell == nullptr) {
      sc_cell = node.cell;
    }
    sta::LibertyCellPortIterator pit(sc_cell);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isOutput()) {
        p->setCapacitanceLimit(1.0e-9f, sta::MinMax::max());
      } else if (p != nullptr && p->direction()->isInput()
                 && scaled_ports.insert(p).second) {
        const float base_c = p->capacitance();
        p->setCapacitance(
            sta::RiseFall::rise(), sta::MinMax::max(), base_c * 0.4f);
        p->setCapacitance(
            sta::RiseFall::fall(), sta::MinMax::max(), base_c * 5.0f);
      }
    }
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Vertex* e4_v = sta_->graph()->pinDrvrVertex(b_e4_z);
  ASSERT_NE(e4_v, nullptr);
  const sta::DcalcAPIndex ap
      = sta_->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max());
  const float pre_rise
      = sta::delayAsFloat(sta_->graph()->slew(e4_v, sta::RiseFall::rise(), ap));
  const float pre_fall
      = sta::delayAsFloat(sta_->graph()->slew(e4_v, sta::RiseFall::fall(), ap));

  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  resizer_.updateParasiticsAndTiming();
  const float post_rise
      = sta::delayAsFloat(sta_->graph()->slew(e4_v, sta::RiseFall::rise(), ap));
  const float post_fall
      = sta::delayAsFloat(sta_->graph()->slew(e4_v, sta::RiseFall::fall(), ap));
  float max_other_rise = 0.0f;
  odb::dbNet* e4_db = block_->findNet("e4");
  for (odb::dbInst* inst : block_->getInsts()) {
    for (odb::dbITerm* it : inst->getITerms()) {
      if (it->getSigType().isSupply() || it->getNet() == e4_db) {
        continue;
      }
      const sta::Pin* pin = db_network_->dbToSta(it);
      if (pin == nullptr) {
        continue;
      }
      if (sta::Vertex* v = sta_->graph()->pinDrvrVertex(pin)) {
        max_other_rise = std::max(max_other_rise,
                                  sta::delayAsFloat(sta_->graph()->slew(
                                      v, sta::RiseFall::rise(), ap)));
      }
      if (sta::Vertex* v = sta_->graph()->pinLoadVertex(pin)) {
        max_other_rise = std::max(max_other_rise,
                                  sta::delayAsFloat(sta_->graph()->slew(
                                      v, sta::RiseFall::rise(), ap)));
      }
    }
  }
  resizer_.undoEcoAndUpdateTiming();

  ASSERT_LT(post_rise, pre_rise - 1.0e-12f);
  ASSERT_GT(post_fall, pre_fall + 1.0e-12f);
  ASSERT_GT(post_rise, max_other_rise + 5.0e-12f);

  // Set asymmetric clock data slew limits:
  // - rise limit between max_other_rise and post_rise so only e4 pins violate
  //   rise, and rise slack strictly improves after decomposition while
  //   remaining more negative than fall slack.
  // - fall limit strictly between pre_fall and post_fall so fall crosses from
  //   positive to negative slack.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  const float rise_lim = (max_other_rise + post_rise) * 0.5f;
  const float fall_lim = (pre_fall + post_fall) * 0.5f;
  sta_->setSlewLimit(clk,
                     sta::RiseFallBoth::rise(),
                     sta::PathClkOrData::data,
                     sta::MinMax::max(),
                     rise_lim,
                     sdc);
  sta_->setSlewLimit(clk,
                     sta::RiseFallBoth::fall(),
                     sta::PathClkOrData::data,
                     sta::MinMax::max(),
                     fall_lim,
                     sdc);
  sta_->updateTiming(true);

  BoundarySlewWatch watch = BoundarySlewWatch::capture(resizer_, probe);
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  EXPECT_TRUE(watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();

  // Positive control: relax fall limit well above all pins so rise still
  // improves from a pre-existing violation and fall remains clean; watch
  // passes.
  sta_->setSlewLimit(clk,
                     sta::RiseFallBoth::fall(),
                     sta::PathClkOrData::data,
                     sta::MinMax::max(),
                     1.0e-9f,
                     sdc);
  sta_->updateTiming(true);
  BoundarySlewWatch ok_watch = BoundarySlewWatch::capture(resizer_, probe);
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  ok_watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  EXPECT_FALSE(ok_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();
}

TEST_F(DecomposeTest, HonorsExplicitSdcPinMaxCapAndTracksDecomposeMoves)
{
  // (1) Explicit SDC pin set_max_capacitance on surviving fanin driver b_e4/Z
  // must be enforced by both BoundarySlewWatch and planner cap headroom even
  // when Liberty and design capacitance limits are relaxed.
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  const sta::Pin* b_e4_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e4")), "Z");
  ASSERT_NE(aoi_inst, nullptr);
  ASSERT_NE(b_e4_z, nullptr);
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(buf_x2, nullptr);
  buf_x2->findLibertyPort("Z")->setCapacitanceLimit(1.0e-9f,
                                                    sta::MinMax::max());
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan probe = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(probe.valid());
  std::vector<std::pair<sta::LibertyPort*, float>> saved_caps;
  std::unordered_set<sta::LibertyPort*> scaled_ports;
  for (const DecompNode& node : probe.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    sta::LibertyCell* sc_cell
        = node.cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
    if (sc_cell == nullptr) {
      sc_cell = node.cell;
    }
    sta::LibertyCellPortIterator pit(sc_cell);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isInput()
          && scaled_ports.insert(p).second) {
        saved_caps.emplace_back(p, p->capacitance());
        p->setCapacitance(p->capacitance() * 12.0f);
      }
    }
  }
  sta_->updateTiming(true);
  sta::GraphDelayCalc* dcalc = sta_->graphDelayCalc();
  const float pre_e4_cap
      = dcalc->loadCap(b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  resizer_.updateParasiticsAndTiming();
  const float post_e4_cap
      = dcalc->loadCap(b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  resizer_.undoEcoAndUpdateTiming();
  ASSERT_GT(post_e4_cap, pre_e4_cap + 1.0e-18f);

  const float tight_pin_cap = (pre_e4_cap + post_e4_cap) * 0.5f;
  sta_->setCapacitanceLimit(const_cast<sta::Pin*>(b_e4_z),
                            sta::MinMax::max(),
                            tight_pin_cap,
                            sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  BoundarySlewWatch pin_cap_watch = BoundarySlewWatch::capture(resizer_, probe);
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  pin_cap_watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  EXPECT_TRUE(pin_cap_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();

  // Restore caps and pin limit for MoveTracker tests below.
  for (const auto& [port, orig_cap] : saved_caps) {
    port->setCapacitance(orig_cap);
  }
  sta_->setCapacitanceLimit(const_cast<sta::Pin*>(b_e4_z),
                            sta::MinMax::max(),
                            1.0e-9f,
                            sta_->cmdMode()->sdc());
  sta_->updateTiming(true);

  // (2) Standalone DECOMPOSE policy records MoveTracker attempts and commits.
  resizer_.logger()->setDebugLevel(utl::RSZ, "move_tracker", 2);
  {
    est::IncrementalParasiticsGuard guard(&ep_);
    MoveCommitter committer(resizer_);
    committer.init();
    RepairSetupContext setup_context(resizer_);
    OptimizerRunConfig config;
    config.setup_slack_margin = 0.0;
    SetupDecomposePolicy policy(resizer_, committer, setup_context, config);
    ASSERT_TRUE(policy.start());
    while (!policy.converged()) {
      policy.iterate();
    }
    policy.finish();
    EXPECT_GT(committer.tracker().getTotalAttempts(), 0);
    EXPECT_GT(committer.tracker().getTotalCommits(), 0);
    // The reports name the decomposed victims' pins as they were tracked,
    // not as the reused OpenDB ITerm addresses (such as a new cell's VSS)
    // resolve after the victims were deleted.
    testing::internal::CaptureStdout();
    committer.printSuccessReport("Decompose Success Report");
    committer.printFailureReport("Decompose Failure Report");
    const std::string reports = testing::internal::GetCapturedStdout();
    EXPECT_EQ(reports.find("/VSS"), std::string::npos);
    EXPECT_NE(reports.find("u_aoi/ZN"), std::string::npos);
    EXPECT_NE(reports.find("u_oai/ZN"), std::string::npos);
  }

  // (3) MoveCommitter::rejectTrackedMoveAttempt marks a locally rejected
  // decompose attempt as ATTEMPT_REJECT without leaving it pending to commit.
  {
    MoveCommitter committer(resizer_);
    committer.init();
    committer.beginJournal();
    committer.trackViolator(b_e4_z);
    committer.trackMoveAttempt(b_e4_z, MoveType::kDecompose);
    committer.rejectTrackedMoveAttempt(b_e4_z, MoveType::kDecompose);
    committer.commitJournal(/*update_timing=*/false);
    ASSERT_EQ(committer.tracker().moveLog().size(), 1U);
    EXPECT_EQ(committer.tracker().moveLog().front().state,
              MoveStateType::ATTEMPT_REJECT);
    committer.printTrackerPhaseSummary("Reject Test Summary", nullptr, false);
    EXPECT_EQ(committer.tracker().getTotalAttempts(), 1);
    EXPECT_EQ(committer.tracker().getTotalCommits(), 0);
    EXPECT_EQ(committer.tracker().getTotalRejects(), 1);
  }
  resizer_.logger()->setDebugLevel(utl::RSZ, "move_tracker", 0);
}

TEST_F(DecomposeTest,
       CatalogRejectsUnmappedSceneArcsAndPartialConditionalWhenGroups)
{
  const std::filesystem::path link_lib_path
      = decomposeFixture("map_when_link.lib");
  const std::filesystem::path scene_lib_path
      = decomposeFixture("map_when_scene.lib");
  const std::filesystem::path lef_path = decomposeFixture("map_when.lef");
  ASSERT_NE(loadLibaryLef(db_->getTech(), "MapWhenLib", lef_path.string()),
            nullptr);
  ASSERT_NE(readLiberty(link_lib_path.string()), nullptr);
  sta_->setCmdMode("mw_m");
  sta_->makeScene("mw_s", "mw_m", {}, {}, "", "");
  sta::Scene* mw_s = sta_->findScene("mw_s");
  ASSERT_NE(mw_s, nullptr);
  ASSERT_NE(
      readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib", mw_s),
      nullptr);
  ASSERT_NE(readLiberty(scene_lib_path.string(), mw_s), nullptr);
  sta_->setCmdScene(mw_s);
  ep_.setHWireSignalRC(nullptr, mw_s, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, mw_s, 1.0e3, 1.0e-10);
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  const sta::FloatSeq wf{0.0f, 0.24e-9f};
  sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", mw_s->mode());
  sta::Clock* m_clk = mw_s->mode()->sdc()->findClock("clk");
  ASSERT_NE(m_clk, nullptr);
  for (const char* port_name : primaryInputNames()) {
    const float idly
        = std::string(port_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
    sta_->setInputDelay(db_network_->findPin(port_name),
                        sta::RiseFallBoth::riseFall(),
                        m_clk,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        false,
                        idly,
                        mw_s->mode()->sdc());
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan.valid());
  bool used_complete_aoi21 = false;
  for (const DecompNode& node : plan.nodes) {
    ASSERT_NE(node.cell, nullptr);
    const std::string cname = node.cell->name();
    EXPECT_NE(cname, "NAND2_UNMAPPED_WHEN");
    EXPECT_NE(cname, "AOI21_PARTIAL_WHEN");
    if (cname == "AOI21_COMPLETE_WHEN") {
      used_complete_aoi21 = true;
    }
  }
  EXPECT_TRUE(used_complete_aoi21);
}

TEST_F(DecomposeTest, BoundaryCapWatchRejectsZeroMaxCapFaninDriver)
{
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  const sta::Pin* b_e4_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e4")), "Z");
  ASSERT_NE(aoi_inst, nullptr);
  ASSERT_NE(b_e4_z, nullptr);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan baseline = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(baseline.valid());

  // Explicit set_max_capacitance 0 on surviving fanin driver b_e4/Z must
  // reject any replacement plan that worsens b_e4/Z load capacitance.
  sta::LibertyCell* buf_x2 = db_network_->findLibertyCell("BUF_X2");
  ASSERT_NE(buf_x2, nullptr);
  buf_x2->findLibertyPort("Z")->setCapacitanceLimit(1.0e-9f,
                                                    sta::MinMax::max());
  std::unordered_set<sta::LibertyPort*> scaled_ports;
  for (const DecompNode& node : baseline.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    sta::LibertyCell* sc_cell
        = node.cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
    if (sc_cell == nullptr) {
      sc_cell = node.cell;
    }
    sta::LibertyCellPortIterator pit(sc_cell);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isInput()
          && scaled_ports.insert(p).second) {
        p->setCapacitance(p->capacitance() * 12.0f);
      }
    }
  }
  sta_->setCapacitanceLimit(const_cast<sta::Pin*>(b_e4_z),
                            sta::MinMax::max(),
                            0.0f,
                            sta_->cmdMode()->sdc());
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  sta::GraphDelayCalc* dcalc = sta_->graphDelayCalc();
  const float pre_cap
      = dcalc->loadCap(b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  BoundarySlewWatch zero_watch = BoundarySlewWatch::capture(resizer_, baseline);
  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(baseline, created));
  zero_watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  const float post_cap
      = dcalc->loadCap(b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  ASSERT_GT(post_cap, pre_cap + 1.0e-18f);
  EXPECT_TRUE(zero_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();
}

TEST_F(DecomposeTest, BoundarySlewWatchTracksInoutLoadVertexSlew)
{
  // (1) Expose e4 as a bidirectional (inout) port with a large pre-existing
  // driver-vertex slew violation (120 ps); verify BoundarySlewWatch tracks the
  // load vertex independently and rejects when load-vertex slew crosses limit.
  odb::dbNet* e4_net = block_->findNet("e4");
  ASSERT_NE(e4_net, nullptr);
  odb::dbBTerm* io_bterm = odb::dbBTerm::create(e4_net, "io_e4");
  ASSERT_NE(io_bterm, nullptr);
  io_bterm->setIoType(odb::dbIoType::INOUT);
  io_bterm->setSigType(odb::dbSigType::SIGNAL);
  sta_->networkChangedNonSdc();
  sta_->ensureGraph();
  const sta::Pin* io_pin = db_network_->dbToSta(io_bterm);
  ASSERT_NE(io_pin, nullptr);
  sta::Port* io_port = db_network_->port(io_pin);
  ASSERT_NE(io_port, nullptr);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setInputSlew(io_port,
                     sta::RiseFallBoth::riseFall(),
                     sta::MinMaxAll::all(),
                     0.120e-9f,
                     sdc);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan probe = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(probe.valid());
  std::unordered_set<sta::LibertyPort*> scaled_ports;
  for (const DecompNode& node : probe.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    sta::LibertyCell* sc_cell
        = node.cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
    if (sc_cell == nullptr) {
      sc_cell = node.cell;
    }
    sta::LibertyCellPortIterator pit(sc_cell);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isInput()
          && scaled_ports.insert(p).second) {
        p->setCapacitance(p->capacitance() * 12.0f);
      }
    }
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Vertex* ord_v = nullptr;
  sta::Vertex* bidir_v = nullptr;
  sta_->graph()->pinVertices(io_pin, ord_v, bidir_v);
  ASSERT_NE(ord_v, nullptr);
  ASSERT_NE(bidir_v, nullptr);
  const sta::DcalcAPIndex ap
      = sta_->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max());
  const float pre_load_rise = sta::delayAsFloat(
      sta_->graph()->slew(ord_v, sta::RiseFall::rise(), ap));
  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  resizer_.updateParasiticsAndTiming();
  const float post_load_rise = sta::delayAsFloat(
      sta_->graph()->slew(ord_v, sta::RiseFall::rise(), ap));
  resizer_.undoEcoAndUpdateTiming();
  ASSERT_GT(post_load_rise, pre_load_rise + 1.0e-12f);

  const float io_lim = (pre_load_rise + post_load_rise) * 0.5f;
  sta_->setSlewLimit(io_port, sta::MinMax::max(), io_lim, sdc);
  sta_->updateTiming(true);
  BoundarySlewWatch io_watch = BoundarySlewWatch::capture(resizer_, probe);
  odb::dbDatabase::beginEco(block_);
  ASSERT_TRUE(decomposer.applyPlan(probe, created));
  io_watch.recordCreatedInsts(resizer_, created);
  resizer_.updateParasiticsAndTiming();
  EXPECT_TRUE(io_watch.violated(resizer_));
  resizer_.undoEcoAndUpdateTiming();
}

TEST_F(DecomposeTest, RejectsMissingMaxSceneCellDisabledCondDefaultAndChipBump)
{
  const std::filesystem::path lef_path
      = decomposeFixture("scene_cond_bump.lef");
  const std::filesystem::path link_lib
      = decomposeFixture("scene_cond_link.lib");
  const std::filesystem::path max_lib = decomposeFixture("scene_cond_max.lib");

  ASSERT_NE(
      loadLibaryLef(db_->getTech(), "SceneCondBumpLef", lef_path.string()),
      nullptr);
  ASSERT_NE(readLiberty(link_lib.string()), nullptr);
  sta_->setCmdMode("scb_m");
  sta_->makeScene("scb_s", "scb_m", {}, {}, "", "");
  sta::Scene* scb_s = sta_->findScene("scb_s");
  ASSERT_NE(scb_s, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        scb_s),
            nullptr);
  ASSERT_NE(readLiberty(max_lib.string(), scb_s), nullptr);
  sta_->setCmdScene(scb_s);
  ep_.setHWireSignalRC(nullptr, scb_s, 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, scb_s, 1.0e3, 1.0e-10);
  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->findPin("clk"));
  const sta::FloatSeq wf{0.0f, 0.24e-9f};
  sta_->makeClock("clk", clk_pins, false, 0.48e-9f, wf, "", scb_s->mode());
  sta::Clock* m_clk = scb_s->mode()->sdc()->findClock("clk");
  ASSERT_NE(m_clk, nullptr);
  for (const char* port_name : primaryInputNames()) {
    const float idly
        = std::string(port_name) == "in_crit" ? 0.20e-9f : 0.02e-9f;
    sta_->setInputDelay(db_network_->findPin(port_name),
                        sta::RiseFallBoth::riseFall(),
                        m_clk,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        false,
                        idly,
                        scb_s->mode()->sdc());
  }
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  LogicDecomposer decomposer(resizer_);

  // (1) AND2_LINK_ONLY_FAST is absent from the max scene library and must be
  // rejected; AOI22_DEF_ARC_FAST relies on a conditional-default arc and must
  // be rejected when cond_default_arcs_enabled=false and accepted when true.
  sta_->setCondDefaultArcsEnabled(false);
  decomposer.prepareForPhase();
  const DecompPlan plan_no_def = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan_no_def.valid());
  for (const DecompNode& node : plan_no_def.nodes) {
    ASSERT_NE(node.cell, nullptr);
    EXPECT_NE(node.cell->name(), "AND2_LINK_ONLY_FAST");
    EXPECT_NE(node.cell->name(), "AOI22_DEF_ARC_FAST");
  }

  sta_->setCondDefaultArcsEnabled(true);
  decomposer.prepareForPhase();
  const DecompPlan plan_with_def = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan_with_def.valid());
  bool used_def_arc_cell = false;
  for (const DecompNode& node : plan_with_def.nodes) {
    ASSERT_NE(node.cell, nullptr);
    EXPECT_NE(node.cell->name(), "AND2_LINK_ONLY_FAST");
    if (node.cell->name() == "AOI22_DEF_ARC_FAST") {
      used_def_arc_cell = true;
    }
  }
  EXPECT_TRUE(used_def_arc_cell);

  // (2) Explicit zero Liberty max_capacitance on a replacement cell (AND2_X2)
  // must cause planning to skip that variant and still find a legal repair.
  sta::LibertyCell* and2_x2 = db_network_->findLibertyCell("AND2_X2");
  ASSERT_NE(and2_x2, nullptr);
  sta::LibertyPort* and2_x2_zn = and2_x2->findLibertyPort("ZN");
  ASSERT_NE(and2_x2_zn, nullptr);
  and2_x2_zn->setCapacitanceLimit(0.0f, sta::MinMax::max());
  decomposer.prepareForPhase();
  const DecompPlan plan_zero_cap = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(plan_zero_cap.valid());
  for (const DecompNode& node : plan_zero_cap.nodes) {
    ASSERT_NE(node.cell, nullptr);
    EXPECT_NE(node.cell->name(), "AND2_X2");
  }

  // (3) An instance with an attached dbChipBump must be rejected before any
  // pin disconnect (preventing ODB-0546 in all repair modes).
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  odb::dbChipRegion* bump_reg = odb::dbChipRegion::create(
      db_->getChip(), "bump_reg", odb::dbChipRegion::Side::FRONT, nullptr);
  ASSERT_NE(bump_reg, nullptr);
  odb::dbChipBump* bump = odb::dbChipBump::create(bump_reg, aoi_db);
  ASSERT_NE(bump, nullptr);
  EXPECT_FALSE(decomposer.isDecomposableInstance(aoi_inst));
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
  EXPECT_NE(aoi_db->findITerm("A1")->getNet(), nullptr);
}

TEST_F(DecomposeTest, ParallelEvalSlewMissBlamesOnlyTheViolatingDecompose)
{
  const std::vector<InstanceRecord> records{
      {
          .inst = db_network_->findInstance("u_aoi"),
          .name = "u_aoi",
          .extra_victims = {},
      },
      {
          .inst = db_network_->findInstance("u_oai"),
          .name = "u_oai",
          .extra_victims = {},
      },
  };
  MoveCommitter committer(resizer_);
  committer.init();
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());

  // An inactive watch never fails, so the missed batch blames every move.
  const BoundarySlewWatch empty_watch;
  ResizerTestPeer::missBatch(policy, resizer_, empty_watch, records);
  EXPECT_TRUE(ResizerTestPeer::isTabu(policy, records[0].inst));
  EXPECT_TRUE(ResizerTestPeer::isTabu(policy, records[1].inst));
  policy.finish();

  // A tight design max_transition fails the decompose move's watch on its
  // created instance u_nand; only that move is blamed for the miss.
  sta::Cell* top_cell = db_network_->cell(db_network_->topInstance());
  sta_->setSlewLimit(
      top_cell, sta::MinMax::max(), 1.0e-13f, sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  BoundarySlewWatch watch;
  watch.created_inst_ids.push_back(block_->findInst("u_nand")->getId());
  ASSERT_TRUE(watch.violated(resizer_));
  SetupParallelEvalPolicy slew_policy(
      resizer_, committer, setup_context, config);
  ASSERT_TRUE(slew_policy.start());
  ResizerTestPeer::missBatch(slew_policy, resizer_, watch, records);
  EXPECT_TRUE(ResizerTestPeer::isTabu(slew_policy, records[0].inst));
  EXPECT_FALSE(ResizerTestPeer::isTabu(slew_policy, records[1].inst));
  slew_policy.finish();
}

TEST_F(DecomposeTest,
       LocalPaddedDensityHeadroomBlocksMultiNodeExpansionAtHighPaddedUtil)
{
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  ASSERT_NE(aoi_x1, nullptr);
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(resizer_.replaceCell(aoi_inst, aoi_x1, true));
  aoi_db->setLocation(10000, 5600);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan roomy_plan
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false);
  ASSERT_TRUE(roomy_plan.valid());
  ASSERT_GT(roomy_plan.nodes.size(), 1U);

  // Fill the local DPL window [0..900 sites] x [0..180 rows] to ~74% raw
  // density so unpadded decomposition still fits (< 91.5%), whereas enabling
  // 1-site left/right DPL padding (+2 sites per BUF_X1 = +66% width) pushes
  // local padded utilization past 91.5% and blocks multi-node expansion.
  odb::dbSite* site = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
  ASSERT_NE(site, nullptr);
  odb::dbMaster* buf_master = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_master, nullptr);
  const int site_w = site->getWidth();
  const int row_h = site->getHeight();
  const int num_rows = 100000 / row_h;
  const int buf_w = static_cast<int>(buf_master->getWidth());
  const int step_x = buf_w + 2 * site_w;  // ~67% raw, ~100% with +2 site pad
  std::vector<odb::dbInst*> crowd;
  for (int r = 0; r < num_rows; ++r) {
    for (int x = 0; x + buf_w <= 100000; x += step_x) {
      const std::string name
          = "crowd_" + std::to_string(r) + "_" + std::to_string(x);
      odb::dbInst* inst = odb::dbInst::create(block_, buf_master, name.c_str());
      inst->setLocation(x, r * row_h);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      crowd.push_back(inst);
    }
  }

  ASSERT_NE(resizer_.opendp(), nullptr);
  resizer_.opendp()->setPaddingGlobal(0, 0);
  const DecompPlan unpadded_plan
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false);
  EXPECT_TRUE(unpadded_plan.valid());

  resizer_.opendp()->setPaddingGlobal(1, 1);
  const DecompPlan padded_plan
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false);
  EXPECT_TRUE(!padded_plan.valid() || padded_plan.nodes.size() == 1U);

  std::vector<sta::Instance*> created;
  EXPECT_FALSE(decomposer.applyPlan(roomy_plan, created));
  EXPECT_TRUE(created.empty());

  resizer_.opendp()->setPaddingGlobal(0, 0);
  for (odb::dbInst* inst : crowd) {
    odb::dbInst::destroy(inst);
  }
}

TEST_F(DecomposeTest, HandlesUnmappedMultiScenePortSlewLimitsWithoutCrash)
{
  // Create a secondary scene loaded with a minimal library that omits cells
  // present on the design (e.g. AOI222_X1 / DFF_X1) so scenePort() returns
  // nullptr.  Planning must not dereference null in OpenSTA findSlewLimit().
  const std::filesystem::path partial_lib
      = std::filesystem::path(testing::TempDir())
        / "decompose_partial_scene_test.lib";
  {
    std::ofstream out(partial_lib);
    out << R"(library(partial_scene_lib) {
  delay_model : table_lookup;
  time_unit : "1ns";
  voltage_unit : "1V";
  current_unit : "1mA";
  capacitive_load_unit(1, ff);
  nom_process : 1;
  nom_temperature : 25;
  nom_voltage : 1.1;
  default_max_transition : 0.25;
  lu_table_template(t2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 0.1");
    index_2 ("1.0, 10.0");
  }
  cell(INV_X1) {
    area : 0.532;
    pin(A) { direction : input; capacitance : 1.0; }
    pin(ZN) {
      direction : output;
      function : "!A";
      max_capacitance : 50.0;
      timing() {
        related_pin : "A";
        timing_sense : negative_unate;
        cell_rise(t2) { values("0.01, 0.02", "0.02, 0.03"); }
        rise_transition(t2) { values("0.01, 0.02", "0.02, 0.03"); }
        cell_fall(t2) { values("0.01, 0.02", "0.02, 0.03"); }
        fall_transition(t2) { values("0.01, 0.02", "0.02, 0.03"); }
      }
    }
  }
}
)";
  }

  sta_->makeScene("slow_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta_->makeScene("partial_sc", sta_->cmdMode()->name(), {}, {}, "", "");
  sta::Scene* slow_sc = sta_->findScene("slow_sc");
  sta::Scene* partial_sc = sta_->findScene("partial_sc");
  ASSERT_NE(slow_sc, nullptr);
  ASSERT_NE(partial_sc, nullptr);
  ASSERT_NE(readLiberty("_main/openroad/rsz/test/Nangate45/Nangate45_slow.lib",
                        slow_sc),
            nullptr);
  ASSERT_NE(readLiberty(partial_lib.string(), partial_sc), nullptr);
  std::filesystem::remove(partial_lib);
  sta_->setCmdScene(slow_sc);
  for (sta::Scene* sc : sta_->scenes()) {
    ep_.setHWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sc, 1.0e3, 1.0e-10);
  }

  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  ASSERT_NE(aoi_inst, nullptr);
  sta::LibertyCell* aoi_cell = db_network_->libertyCell(aoi_inst);
  ASSERT_NE(aoi_cell, nullptr);
  ASSERT_NE(aoi_cell->sceneCell(slow_sc, sta::MinMax::max()), nullptr);
  ASSERT_EQ(aoi_cell->sceneCell(partial_sc, sta::MinMax::max()), nullptr);
  sta::LibertyPort* aoi_zn = aoi_cell->findLibertyPort("ZN");
  ASSERT_NE(aoi_zn, nullptr);
  ASSERT_EQ(aoi_zn->scenePort(partial_sc, sta::MinMax::max()), nullptr);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  // Must complete without crashing when querying output and connected-load
  // slew limits across partial_sc.
  const DecompPlan plan = decomposer.planInstance(aoi_inst, 0.5e-12f);
  (void) plan;
}

TEST_F(DecomposeTest, ScanChainUnsetOptionalPinsAndTestModeProtection)
{
  odb::dbDft* dft = block_->getDft();
  ASSERT_NE(dft, nullptr);

  // Unset optional scan-chain pins must safely return null instead of crashing
  // inside _dbScanChain::getPin().
  odb::dbScanChain* empty_chain = odb::dbScanChain::create(dft);
  empty_chain->setName("empty_chain");
  for (const auto& pin : {
           empty_chain->getScanIn(),
           empty_chain->getScanOut(),
           empty_chain->getScanEnable(),
           empty_chain->getTestMode(),
       }) {
    const auto* bterm = std::get_if<odb::dbBTerm*>(&pin);
    ASSERT_NE(bterm, nullptr);
    EXPECT_EQ(*bterm, nullptr);
  }

  // A combinational gate owning a scan chain's test_mode ITerm must be
  // protected from decomposition.
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  odb::dbITerm* aoi_out = aoi_db->findITerm("ZN");
  ASSERT_NE(aoi_out, nullptr);
  empty_chain->setTestMode(aoi_out);

  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan blocked
      = decomposer.planInstance(db_network_->dbToSta(aoi_db), 0.5e-12f);
  EXPECT_FALSE(blocked.valid());
}

TEST_F(DecomposeTest,
       PaddedDensityGridTracksMasterPaddingAndHavePaddingFastPath)
{
  dpl::Opendp* opendp = resizer_.opendp();
  ASSERT_NE(opendp, nullptr);
  opendp->setPaddingGlobal(0, 0);
  EXPECT_FALSE(opendp->havePadding());
  opendp->setPaddingGlobal(1, 0);
  EXPECT_TRUE(opendp->havePadding());
  opendp->setPaddingGlobal(0, 0);
  EXPECT_FALSE(opendp->havePadding());

  odb::dbMaster* nand_master = db_->findMaster("NAND2_X1");
  ASSERT_NE(nand_master, nullptr);
  opendp->setPadding(nand_master, 3, 2);
  EXPECT_TRUE(opendp->havePadding());
  EXPECT_EQ(opendp->padLeft(nand_master), 3);
  EXPECT_EQ(opendp->padRight(nand_master), 2);

  opendp->setPadding(nand_master, 0, 0);
  EXPECT_EQ(opendp->padLeft(nand_master), 0);
  EXPECT_EQ(opendp->padRight(nand_master), 0);

  // With zero global padding but large per-master padding on replacement
  // primitives in a crowded window, multi-node expansion must account for the
  // replacement masters' padding (not 0).
  sta::LibertyCell* aoi_x1 = db_network_->findLibertyCell("AOI222_X1");
  ASSERT_NE(aoi_x1, nullptr);
  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  ASSERT_TRUE(resizer_.replaceCell(aoi_inst, aoi_x1, true));
  aoi_db->setLocation(10000, 5600);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan base_plan
      = decomposer.planInstance(aoi_inst, 0.5e-12f, /*skew_safe=*/false);
  ASSERT_TRUE(base_plan.valid());
  ASSERT_GT(base_plan.nodes.size(), 1U);

  // Crowd the local window to ~75% raw density with zero global padding and
  // zero padding on placed instances.
  odb::dbSite* site = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
  ASSERT_NE(site, nullptr);
  odb::dbMaster* buf_master = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_master, nullptr);
  const int site_w = site->getWidth();
  const int row_h = site->getHeight();
  const int num_rows = 100000 / row_h;
  const int buf_w = static_cast<int>(buf_master->getWidth());
  const int step_x = buf_w + site_w;  // ~75% raw density (< 91.5%)
  std::vector<odb::dbInst*> crowd;
  for (int r = 0; r < num_rows; ++r) {
    for (int x = 0; x + buf_w <= 100000; x += step_x) {
      const std::string name
          = "mpad_crowd_" + std::to_string(r) + "_" + std::to_string(x);
      odb::dbInst* inst = odb::dbInst::create(block_, buf_master, name.c_str());
      inst->setLocation(x, r * row_h);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      crowd.push_back(inst);
    }
  }

  // Positive control: with 0 padding on placed cells and modest 1-site padding
  // on an unrelated unplaced master (so havePadding() is true), ~75% density
  // stays well under 91.5% and applyPlan() succeeds.
  odb::dbMaster* unused_master = db_->findMaster("XNOR2_X1");
  ASSERT_NE(unused_master, nullptr);
  opendp->setPadding(unused_master, 1, 0);
  {
    odb::dbDatabase::beginEco(block_);
    std::vector<sta::Instance*> ok_created;
    EXPECT_TRUE(decomposer.applyPlan(base_plan, ok_created));
    EXPECT_FALSE(ok_created.empty());
    resizer_.undoEcoAndUpdateTiming();
  }

  // Out-of-core instances must be skipped rather than clamped into core edge
  // bins, so placing extra cells outside the core leaves headroom intact.
  std::vector<odb::dbInst*> out_of_core;
  for (int i = 0; i < 400; ++i) {
    const std::string name = "ooc_buf_" + std::to_string(i);
    odb::dbInst* inst = odb::dbInst::create(block_, buf_master, name.c_str());
    inst->setLocation(-50000, -50000);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    out_of_core.push_back(inst);
  }
  {
    odb::dbDatabase::beginEco(block_);
    std::vector<sta::Instance*> ooc_created;
    EXPECT_TRUE(decomposer.applyPlan(base_plan, ooc_created));
    EXPECT_FALSE(ooc_created.empty());
    resizer_.undoEcoAndUpdateTiming();
  }
  for (odb::dbInst* inst : out_of_core) {
    odb::dbInst::destroy(inst);
  }
  opendp->setPadding(unused_master, 0, 0);

  // Replacement-master-only padding (zero global padding AND zero padding on
  // all currently placed instances): ensureReady() must keep has_padding_
  // active and block applyPlan().
  std::vector<odb::dbMaster*> padded_masters;
  for (const DecompNode& node : base_plan.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    odb::dbMaster* m = db_network_->staToDb(db_network_->cell(node.cell));
    if (m != nullptr) {
      opendp->setPadding(m, 5000, 5000);
      padded_masters.push_back(m);
    }
  }
  std::vector<sta::Instance*> created;
  EXPECT_FALSE(decomposer.applyPlan(base_plan, created));
  EXPECT_TRUE(created.empty());

  for (odb::dbMaster* m : padded_masters) {
    opendp->setPadding(m, 0, 0);
  }
  for (odb::dbInst* inst : crowd) {
    odb::dbInst::destroy(inst);
  }
}

TEST_F(DecomposeTest, PreservesPlanMaxCapRejectsWorseningPreExistingViolation)
{
  sta::Instance* aoi_inst = db_network_->dbToSta(block_->findInst("u_aoi"));
  const sta::Pin* b_e4_z = db_network_->findPin(
      db_network_->dbToSta(block_->findInst("b_e4")), "Z");
  ASSERT_NE(aoi_inst, nullptr);
  ASSERT_NE(b_e4_z, nullptr);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  const DecompPlan probe = decomposer.planInstance(aoi_inst, 0.5e-12f);
  ASSERT_TRUE(probe.valid());

  // Scale replacement input caps up so probe increases b_e4/Z load cap.
  std::vector<std::pair<sta::LibertyPort*, float>> saved_caps;
  std::unordered_set<sta::LibertyPort*> scaled_ports;
  for (const DecompNode& node : probe.nodes) {
    if (node.cell == nullptr) {
      continue;
    }
    sta::LibertyCell* sc_cell
        = node.cell->sceneCell(sta_->cmdScene(), sta::MinMax::max());
    if (sc_cell == nullptr) {
      sc_cell = node.cell;
    }
    sta::LibertyCellPortIterator pit(sc_cell);
    while (pit.hasNext()) {
      sta::LibertyPort* p = pit.next();
      if (p != nullptr && p->direction()->isInput()
          && scaled_ports.insert(p).second) {
        saved_caps.emplace_back(p, p->capacitance());
        p->setCapacitance(p->capacitance() * 12.0f);
      }
    }
  }
  sta_->updateTiming(true);
  const float cur_cap = sta_->graphDelayCalc()->loadCap(
      b_e4_z, sta_->cmdScene(), sta::MinMax::max());
  ASSERT_GT(cur_cap, 0.0f);

  // Set pin max_capacitance strictly BELOW cur_cap (pre-existing violation).
  // applyPlan with check_live_max_cap=true must reject worsening it further.
  sta_->setCapacitanceLimit(const_cast<sta::Pin*>(b_e4_z),
                            sta::MinMax::max(),
                            cur_cap * 0.5f,
                            sta_->cmdMode()->sdc());
  sta_->updateTiming(true);

  odb::dbDatabase::beginEco(block_);
  std::vector<sta::Instance*> created;
  EXPECT_FALSE(
      decomposer.applyPlan(probe, created, /*check_live_max_cap=*/true));
  EXPECT_TRUE(created.empty());
  resizer_.undoEcoAndUpdateTiming();

  for (const auto& [p, cap] : saved_caps) {
    p->setCapacitance(cap);
  }
}

TEST_F(DecomposeTest,
       SetupDecomposePolicyStartChecksParasiticsAndCleanTimingBeforeMaxArea)
{
  const odb::Rect core(0, 0, 200000, 200000);
  block_->setDieArea(core);
  block_->setCoreArea(core);
  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  resizer_.setMaxUtilization(1.0e-6);
  ASSERT_TRUE(resizer_.overMaxArea());

  // Under detailed-routing parasitics + overMaxArea, start() must warn
  // RSZ-0112 rather than misleading RSZ-0116 (max utilization).
  ep_.setParasiticsSrc(est::ParasiticsSrc::kDetailedRouting);
  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  SetupDecomposePolicy drt_policy(resizer_, committer, setup_context, config);
  testing::internal::CaptureStdout();
  const bool drt_ok = drt_policy.start();
  const std::string drt_out = testing::internal::GetCapturedStdout();
  ASSERT_TRUE(drt_ok);
  EXPECT_TRUE(drt_policy.converged());
  EXPECT_NE(drt_out.find("RSZ-0112"), std::string::npos);
  EXPECT_EQ(drt_out.find("RSZ-0116"), std::string::npos);
  drt_policy.finish();

  // With placement parasitics and clean timing (huge negative setup margin),
  // start() must converge cleanly without emitting RSZ-0116.
  ep_.setParasiticsSrc(est::ParasiticsSrc::kPlacement);
  ep_.estimateWireParasitics();
  ep_.setIncrementalParasiticsEnabled(true);
  config.setup_slack_margin = -10.0;
  SetupDecomposePolicy clean_policy(resizer_, committer, setup_context, config);
  testing::internal::CaptureStdout();
  const bool clean_ok = clean_policy.start();
  const std::string clean_out = testing::internal::GetCapturedStdout();
  ep_.setIncrementalParasiticsEnabled(false);
  ASSERT_TRUE(clean_ok);
  EXPECT_TRUE(clean_policy.converged());
  EXPECT_EQ(clean_out.find("RSZ-0116"), std::string::npos);
  clean_policy.finish();
}

TEST_F(DecomposeTest, ProtectsHierarchicalInputAndOutputDelayLeafPins)
{
  // Place u_aoi inside a hierarchical submodule with hierarchical input and
  // output ports connected to u_aoi/A1 and u_aoi/ZN so OpenSTA expands
  // hierarchical set_input_delay / set_output_delay onto u_aoi's leaf pins.
  odb::dbModule* sub_mod = odb::dbModule::create(block_, "HierDelaySub");
  odb::dbModInst* sub_mi
      = odb::dbModInst::create(block_->getTopModule(), sub_mod, "u_hsub");
  ASSERT_NE(sub_mod, nullptr);
  ASSERT_NE(sub_mi, nullptr);

  odb::dbInst* aoi_db = block_->findInst("u_aoi");
  ASSERT_NE(aoi_db, nullptr);
  sub_mod->addInst(aoi_db);

  odb::dbITerm* aoi_a1 = aoi_db->findITerm("A1");
  odb::dbITerm* aoi_zn = aoi_db->findITerm("ZN");
  ASSERT_NE(aoi_a1, nullptr);
  ASSERT_NE(aoi_zn, nullptr);

  odb::dbModBTerm* h_in_bt = odb::dbModBTerm::create(sub_mod, "h_in");
  h_in_bt->setIoType(odb::dbIoType::INPUT);
  odb::dbModNet* h_in_mn = odb::dbModNet::create(sub_mod, "h_in_mn");
  h_in_bt->connect(h_in_mn);
  aoi_a1->connect(h_in_mn);
  odb::dbModITerm* h_in_mit = odb::dbModITerm::create(sub_mi, "h_in", h_in_bt);
  odb::dbModNet* top_in_mn
      = odb::dbModNet::create(block_->getTopModule(), "top_in_mn");
  h_in_mit->connect(top_in_mn);

  odb::dbModBTerm* h_out_bt = odb::dbModBTerm::create(sub_mod, "h_out");
  h_out_bt->setIoType(odb::dbIoType::OUTPUT);
  odb::dbModNet* h_out_mn = odb::dbModNet::create(sub_mod, "h_out_mn");
  h_out_bt->connect(h_out_mn);
  aoi_zn->connect(h_out_mn);
  odb::dbModITerm* h_out_mit
      = odb::dbModITerm::create(sub_mi, "h_out", h_out_bt);
  odb::dbModNet* top_out_mn
      = odb::dbModNet::create(block_->getTopModule(), "top_out_mn");
  h_out_mit->connect(top_out_mn);

  db_network_->registerHierModule(db_network_->dbToSta(sub_mod));
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  sta::Instance* aoi_inst = db_network_->dbToSta(aoi_db);
  sta::Pin* aoi_a1_pin = db_network_->dbToSta(aoi_a1);
  sta::Pin* aoi_zn_pin = db_network_->dbToSta(aoi_zn);
  sta::Pin* h_in_pin = db_network_->dbToSta(h_in_mit);
  sta::Pin* h_out_pin = db_network_->dbToSta(h_out_mit);
  ASSERT_NE(h_in_pin, nullptr);
  ASSERT_NE(h_out_pin, nullptr);

  // Positive control: without hierarchical delays, u_aoi is decomposable.
  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();
  ASSERT_TRUE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);

  // (1) set_input_delay on hierarchical pin u_hsub/h_in expands onto leaf pin
  // u_aoi/A1 (hasInputDelay == true, isConstrained == false) and must block
  // decomposition.
  sta_->setInputDelay(h_in_pin,
                      sta::RiseFallBoth::riseFall(),
                      clk,
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.25e-9f,
                      sdc);
  sta_->updateTiming(true);
  ASSERT_TRUE(sdc->hasInputDelay(aoi_a1_pin));
  ASSERT_FALSE(sdc->isConstrained(aoi_a1_pin));
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());

  sta_->removeInputDelay(h_in_pin,
                         sta::RiseFallBoth::riseFall(),
                         clk,
                         sta::RiseFall::rise(),
                         sta::MinMaxAll::all(),
                         sdc);
  sta_->updateTiming(true);
  ASSERT_FALSE(sdc->hasInputDelay(aoi_a1_pin));

  // (2) set_output_delay on hierarchical pin u_hsub/h_out expands onto leaf
  // pin u_aoi/ZN (hasOutputDelay == true, isConstrained == false) and must
  // block decomposition.
  sta_->setOutputDelay(h_out_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       false,
                       0.15e-9f,
                       sdc);
  sta_->updateTiming(true);
  ASSERT_TRUE(sdc->hasOutputDelay(aoi_zn_pin));
  ASSERT_FALSE(sdc->isConstrained(aoi_zn_pin));
  decomposer.prepareForPhase();
  EXPECT_FALSE(decomposer.planInstance(aoi_inst, 0.5e-12f).valid());
}

TEST_F(DecomposeTest, CatalogRejectsForeignDbMaster)
{
  // Mark existing inverters dont-use so only FOREIGN_INV could populate kInv
  // and move fo4TimeScale() above the 1.0f empty-catalog default.
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyCellIterator cell_iter(lib_iter->next());
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      if (cell != nullptr && cell->isInverter()) {
        cell->setDontUse(true);
      }
    }
  }

  const std::filesystem::path lib_path
      = std::filesystem::path(testing::TempDir()) / "foreign_inv.lib";
  {
    std::ofstream lib_os(lib_path);
    lib_os << R"(library (ForeignInvLib) {
  technology (cmos); delay_model : table_lookup;
  time_unit : "1ns"; leakage_power_unit : "1nW"; voltage_unit : "1V";
  current_unit : "1mA"; pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1,ff);
  nom_process : 1.0; nom_temperature : 25.0; nom_voltage : 1.1;
  default_max_transition : 0.50;
  lu_table_template(T2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.001, 0.500"); index_2 ("0.100, 60.000");
  }
  cell (FOREIGN_INV) {
    area : 0.532; cell_leakage_power : 1.0;
    pin (A) { direction : input; capacitance : 1.0; }
    pin (ZN) { direction : output; max_capacitance : 90.0;
      function : "!A";
      timing () { related_pin : "A"; timing_sense : negative_unate;
        cell_rise(T2) { values ("0.16, 0.16", "0.16, 0.16"); }
        cell_fall(T2) { values ("0.16, 0.16", "0.16, 0.16"); }
        rise_transition(T2) { values ("0.02, 0.02", "0.02, 0.02"); }
        fall_transition(T2) { values ("0.02, 0.02", "0.02, 0.02"); }
      }
    }
  }
}
)";
  }
  ASSERT_NE(readLiberty(lib_path.string()), nullptr);
  sta::LibertyCell* foreign_cell = db_network_->findLibertyCell("FOREIGN_INV");
  ASSERT_NE(foreign_cell, nullptr);
  ASSERT_EQ(db_->findMaster("FOREIGN_INV"), nullptr);

  // Clear placement rows so allowed_sites is empty and site filtering does not
  // mask the active-database master lookup check.
  while (!block_->getRows().empty()) {
    odb::dbRow::destroy(*block_->getRows().begin());
  }

  std::unique_ptr<odb::dbDatabase, decltype(&odb::dbDatabase::destroy)>
      foreign_db(odb::dbDatabase::create(), &odb::dbDatabase::destroy);
  odb::dbTech* foreign_tech = odb::dbTech::create(foreign_db.get(), "foreign");
  odb::dbLib* foreign_lib
      = odb::dbLib::create(foreign_db.get(), "foreign_lib", foreign_tech);
  odb::dbSite* foreign_site = odb::dbSite::create(foreign_lib, "foreign_site");
  foreign_site->setClass(odb::dbSiteClass::CORE);
  foreign_site->setWidth(380);
  foreign_site->setHeight(2800);

  odb::dbMaster* foreign_master
      = odb::dbMaster::create(foreign_lib, "FOREIGN_INV");
  foreign_master->setType(odb::dbMasterType::CORE);
  foreign_master->setSite(foreign_site);
  foreign_master->setWidth(760);
  foreign_master->setHeight(2800);
  odb::dbMTerm::create(
      foreign_master, "A", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMTerm::create(
      foreign_master, "ZN", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
  foreign_master->setFrozen();

  // Bind the Liberty cell to a master from a different dbDatabase. The catalog
  // must look up by name in the active database rather than calling
  // master->getDb()->findMaster(), and reject the foreign master.
  foreign_cell->setExtCell(foreign_master);

  LogicDecomposer decomposer(resizer_);
  decomposer.prepareForPhase();

  foreign_cell->setExtCell(nullptr);

  EXPECT_FLOAT_EQ(decomposer.fo4TimeScale(), 1.0f);
}

}  // namespace

}  // namespace rsz
