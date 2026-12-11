// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

#include "MoveCommitter.hh"
#include "Optimizer.hh"
#include "OptimizerTypes.hh"
#include "PrimalDualGraph.hh"
#include "PrimalDualGraphBuilder.hh"
#include "PrimalDualPolicy.hh"
#include "PrimalDualSolver.hh"
#include "RepairSetupContext.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/defin.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"

namespace rsz {

namespace {

class TestPrimalDualPolicy : public tst::IntegratedFixture
{
 protected:
  TestPrimalDualPolicy()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  float ns(const double value) const
  {
    return sta_->units()->timeUnit()->userToSta(value);
  }

  void loadRepairSetup2(const double period_ns = 0.1)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    def_reader.readChip(
        search_libs,
        getFilePath("_main/openroad/rsz/test/repair_setup2.def").c_str(),
        chip);
    block_ = db_->getChip()->getBlock();
    sta_->postReadDef(block_);

    sta::PinSet clk_pins(db_network_);
    sta::Pin* clk_pin = db_network_->findPin("clk");
    ASSERT_NE(clk_pin, nullptr);
    clk_pins.insert(clk_pin);
    const float period = ns(period_ns);
    sta_->makeClock("clk",
                    clk_pins,
                    /*add_to_pins=*/false,
                    period,
                    {0.0f, 0.5f * period},
                    /*comment=*/"",
                    sta_->cmdMode());
    sta::Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
    ASSERT_NE(clk, nullptr);

    for (const char* in_name : {"a1", "a2", "a3"}) {
      sta::Pin* pin = db_network_->findPin(in_name);
      ASSERT_NE(pin, nullptr);
      sta_->setInputDelay(pin,
                          sta::RiseFallBoth::riseFall(),
                          clk,
                          sta::RiseFall::rise(),
                          /*ref_pin=*/nullptr,
                          /*source_latency_included=*/false,
                          /*network_latency_included=*/false,
                          sta::MinMaxAll::all(),
                          /*add=*/false,
                          ns(0.02),
                          sta_->cmdMode()->sdc());
    }
    for (const char* out_name : {"y1", "y2"}) {
      sta::Pin* pin = db_network_->findPin(out_name);
      ASSERT_NE(pin, nullptr);
      sta_->setOutputDelay(pin,
                           sta::RiseFallBoth::riseFall(),
                           clk,
                           sta::RiseFall::rise(),
                           /*ref_pin=*/nullptr,
                           /*source_latency_included=*/false,
                           /*network_latency_included=*/false,
                           sta::MinMaxAll::all(),
                           /*add=*/false,
                           ns(0.02),
                           sta_->cmdMode()->sdc());
    }

    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.estimateWireParasitics();
    resizer_.runRepairSetupPreamble();
    sta_->updateTiming(true);
    sta_->findRequireds();
  }
};

TEST_F(TestPrimalDualPolicy, DiscreteForwardMatchesOpenSta)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  const float sta_wns = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  const float sta_tns
      = sta::delayAsFloat(sta_->totalNegativeSlack(sta::MinMax::max()));
  ASSERT_LT(sta_wns, 0.0f);

  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_vertices, 0);
  ASSERT_GT(built.graph.num_sizable, 0);
  ASSERT_GT(built.graph.templates.num_templates, 0);

  PrimalDualSolver solver(PrimalDualBackend::kCpu);
  solver.load(built.graph);
  ASSERT_TRUE(solver.isLoaded());
  EXPECT_FALSE(solver.isGpuActive());

  const PrimalDualMetrics m = solver.evaluateDiscrete(built.graph.inst_init_k);
  EXPECT_NEAR(m.wns, sta_wns, 1.0e-11f);
  EXPECT_NEAR(m.tns, sta_tns, 2.0e-11f);
  EXPECT_GT(m.total_leakage, 0.0f);
  EXPECT_GT(m.total_cap, 0.0f);
}

TEST_F(TestPrimalDualPolicy, AnalyticalAdjointMatchesFiniteDifferences)
{
  loadRepairSetup2(/*period_ns=*/0.1);

  // Add tight slew limit and external output load so both max-slew and max-cap
  // ERC adjoint paths are actively exercised during finite-difference checks.
  sta::Network* network = sta_->network();
  sta_->setSlewLimit(network->cell(network->topInstance()),
                     sta::MinMax::max(),
                     ns(0.02),
                     sta_->cmdMode()->sdc());
  sta::Pin* y1_pin = db_network_->findPin("y1");
  ASSERT_NE(y1_pin, nullptr);
  sta_->setPortExtPinCap(network->port(y1_pin),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         5.0e-13f,
                         sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  sta_->findRequireds();

  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_sizable, 0);

  PrimalDualSolver solver(PrimalDualBackend::kCpu);
  solver.load(built.graph);

  const size_t total_cands = built.graph.cand_leakage.size();
  std::vector<float> logits(total_cands, 0.0f);
  for (size_t c = 0; c < total_cands; ++c) {
    logits[c] = 0.25f * std::sin(static_cast<float>(c + 1) * 1.13f);
  }
  const std::vector<float> mu_cap(built.graph.num_drv_checks, 2.5f);
  const std::vector<float> mu_slew(built.graph.num_vertices, 1.75f);

  PrimalDualConfig cfg;
  cfg.cap_guard = 0.50f;
  cfg.slew_guard = 0.75f;
  const float tau = 0.70f;
  const float beta_prox = 3.5f;

  std::vector<float> grad_ana;
  const PrimalDualMetrics m_base = solver.evaluateLossAndGrad(
      logits, cfg, tau, beta_prox, mu_cap, mu_slew, grad_ana);
  ASSERT_EQ(grad_ana.size(), total_cands);
  ASSERT_TRUE(std::isfinite(m_base.loss));
  // Verify both ERC violation channels are active so their adjoints are tested.
  EXPECT_GT(m_base.cap_violation, 0.0f);
  EXPECT_GT(m_base.slew_violation, 0.0f);

  const float eps = 2.0e-3f;
  std::vector<float> dummy_grad;
  for (size_t c = 0; c < total_cands; ++c) {
    std::vector<float> lp = logits;
    std::vector<float> lm = logits;
    lp[c] += eps;
    lm[c] -= eps;
    const float loss_p
        = solver
              .evaluateLossAndGrad(
                  lp, cfg, tau, beta_prox, mu_cap, mu_slew, dummy_grad)
              .loss;
    const float loss_m
        = solver
              .evaluateLossAndGrad(
                  lm, cfg, tau, beta_prox, mu_cap, mu_slew, dummy_grad)
              .loss;
    const float fd = (loss_p - loss_m) / (2.0f * eps);
    const float ana = grad_ana[c];
    const float tol = 5.0e-3f + 2.0e-2f * std::max(std::abs(fd), std::abs(ana));
    EXPECT_NEAR(ana, fd, tol) << "Mismatch at candidate index " << c;
  }
}

TEST_F(TestPrimalDualPolicy, PolicyImprovesTimingAndComposesWithParallelEval)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  OptimizerRunConfig cfg;
  cfg.phases = "PRIMAL_DUAL";
  Optimizer opt(&resizer_);
  opt.configure(cfg);
  opt.run();

  const float wns_after_pd
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GT(wns_after_pd, wns_before);

  // Compose PRIMAL_DUAL followed by PARALLEL_EVAL in a single Optimizer run.
  OptimizerRunConfig combo_cfg;
  combo_cfg.phases = "PRIMAL_DUAL PARALLEL_EVAL";
  Optimizer combo_opt(&resizer_);
  combo_opt.configure(combo_cfg);
  combo_opt.run();

  const float wns_after_combo
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  EXPECT_GE(wns_after_combo, wns_after_pd - 1.0e-12f);
}

TEST_F(TestPrimalDualPolicy, DiscreteCapRepairResolvesLoadViolation)
{
  loadRepairSetup2(/*period_ns=*/1.0);
  sta::Network* network = sta_->network();
  sta::Pin* y1_pin = db_network_->findPin("y1");
  ASSERT_NE(y1_pin, nullptr);
  // Load large enough to exceed X1 drive max_cap but within larger BUF/INV.
  sta_->setPortExtPinCap(network->port(y1_pin),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         1.5e-13f,
                         sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  sta_->findRequireds();

  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_sizable, 0);

  PrimalDualSolver solver(PrimalDualBackend::kCpu);
  solver.load(built.graph);
  PrimalDualConfig cfg;
  cfg.num_steps = 0;
  cfg.kkt_polish_iters = 0;
  cfg.erc_repair_iters = 5;
  const PrimalDualResult res = solver.solve(cfg);
  EXPECT_GT(res.init_metrics.cap_violation, 0.0f);
  EXPECT_LT(res.final_metrics.cap_violation, res.init_metrics.cap_violation);
}

TEST_F(TestPrimalDualPolicy, JournalRollbackPreservesNetlistOnOverMaxArea)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  std::vector<std::string> masters_before;
  for (odb::dbInst* inst : block_->getInsts()) {
    masters_before.push_back(inst->getMaster()->getName());
  }

  // Set max_utilization just above initial utilization so overMaxArea() starts
  // false, tentative upsizing crosses the limit, and journal rollback must
  // restore both the netlist and design_area_ (overMaxArea() == false).
  const double init_area = resizer_.designArea();
  const double core_area = resizer_.coreArea();
  ASSERT_GT(init_area, 0.0);
  ASSERT_GT(core_area, 0.0);
  resizer_.setMaxUtilization((init_area / core_area) * 1.01);
  ASSERT_FALSE(resizer_.overMaxArea());
  est::IncrementalParasiticsGuard parasitics_guard(&ep_);
  MoveCommitter committer(resizer_);
  RepairSetupContext ctx(resizer_);
  OptimizerRunConfig run_cfg;
  PrimalDualPolicy policy(
      resizer_, committer, ctx, run_cfg, PrimalDualBackend::kCpu);
  ASSERT_TRUE(policy.start());
  policy.iterate();
  EXPECT_TRUE(policy.converged());
  EXPECT_FALSE(resizer_.overMaxArea());

  std::vector<std::string> masters_after;
  for (odb::dbInst* inst : block_->getInsts()) {
    masters_after.push_back(inst->getMaster()->getName());
  }
  EXPECT_EQ(masters_after, masters_before);
}

TEST_F(TestPrimalDualPolicy, DeterministicAcrossRepeatedSolves)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_sizable, 0);

  PrimalDualConfig cfg;
  PrimalDualSolver solver1(PrimalDualBackend::kCpu);
  solver1.load(built.graph);
  const PrimalDualMetrics eval_before
      = solver1.evaluateDiscrete(built.graph.inst_init_k);
  const PrimalDualResult r1 = solver1.solve(cfg);
  const PrimalDualMetrics eval_after
      = solver1.evaluateDiscrete(built.graph.inst_init_k);
  const PrimalDualResult r1_repeat = solver1.solve(cfg);

  PrimalDualSolver solver2(PrimalDualBackend::kCpu);
  solver2.load(built.graph);
  const PrimalDualResult r2 = solver2.solve(cfg);

  EXPECT_EQ(r1.best_k, r2.best_k);
  EXPECT_EQ(r1.best_k, r1_repeat.best_k);
  EXPECT_FLOAT_EQ(eval_before.loss, eval_after.loss);
  EXPECT_FLOAT_EQ(r1.init_metrics.loss, r1_repeat.init_metrics.loss);
  EXPECT_FLOAT_EQ(r1.final_metrics.loss, r1_repeat.final_metrics.loss);
  EXPECT_FLOAT_EQ(r1.final_metrics.wns, r2.final_metrics.wns);
  EXPECT_FLOAT_EQ(r1.final_metrics.tns, r2.final_metrics.tns);
  EXPECT_FLOAT_EQ(r1.final_metrics.total_leakage,
                  r2.final_metrics.total_leakage);
}

TEST_F(TestPrimalDualPolicy, FixedDriverMaxCapPenalizesSizableFanout)
{
  loadRepairSetup2(/*period_ns=*/0.1);
  sta::Network* network = sta_->network();
  // Mark U3 dont_touch so it is non-sizable while still driving sizable
  // fanout U4 over net n1. Adding external wire load pushes n1 over U3's
  // max_capacitance and must emit a fixed-driver check (drv_sidx == -1).
  sta::Instance* u3 = network->findInstance("U3");
  ASSERT_NE(u3, nullptr);
  resizer_.setDontTouch(u3, true);
  sta::Net* n1 = network->findNet("n1");
  ASSERT_NE(n1, nullptr);
  sta_->setNetWireCap(
      n1, false, sta::MinMaxAll::all(), 5.0e-13f, sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  sta_->findRequireds();

  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_sizable, 0);
  bool found_fixed_drv = false;
  for (const int32_t sidx : built.graph.drv_sidx) {
    if (sidx < 0) {
      found_fixed_drv = true;
      break;
    }
  }
  EXPECT_TRUE(found_fixed_drv);

  PrimalDualSolver solver(PrimalDualBackend::kCpu);
  solver.load(built.graph);
  PrimalDualConfig cfg;
  cfg.w_tns = 0.0f;
  cfg.w_wns = 0.0f;
  cfg.w_leak = 0.0f;
  cfg.w_dyn_cap = 0.0f;
  cfg.rho_cap = 10.0f;
  cfg.rho_slew = 0.0f;
  const std::vector<float> logits(built.graph.cand_leakage.size(), 0.0f);
  std::vector<float> grad;
  const PrimalDualMetrics m = solver.evaluateLossAndGrad(
      logits, cfg, /*tau=*/1.0f, /*beta_prox=*/0.0f, {}, {}, grad);
  EXPECT_GT(m.cap_violation, 0.0f);
  float max_abs_grad = 0.0f;
  for (const float g : grad) {
    max_abs_grad = std::max(max_abs_grad, std::abs(g));
  }
  EXPECT_GT(max_abs_grad, 0.0f);
}

TEST_F(TestPrimalDualPolicy, EdgeCasesAndInputValidation)
{
  // Unloaded solver returns safe empty defaults.
  PrimalDualSolver empty_solver(PrimalDualBackend::kCpu);
  EXPECT_FALSE(empty_solver.isLoaded());
  const PrimalDualResult empty_res = empty_solver.solve(PrimalDualConfig{});
  EXPECT_TRUE(empty_res.best_k.empty());
  EXPECT_EQ(empty_res.steps_run, 0);

  // Empty graph (0 vertices, 0 sizable) loads and solves cleanly.
  PrimalDualGraphData empty_graph;
  empty_graph.inst_cand_off = {0};
  empty_graph.level_vertex_off = {0};
  empty_graph.net_sink_off = {0};
  empty_graph.v_in_wire_off = {0};
  empty_graph.v_out_wire_off = {0};
  empty_graph.v_in_arc_off = {0};
  empty_graph.v_out_arc_off = {0};
  empty_graph.net_drv_arc_off = {0};
  empty_graph.inst_arc_off = {0};
  empty_graph.inst_sink_off = {0};
  empty_graph.inst_drv_off = {0};
  empty_solver.load(empty_graph);
  EXPECT_TRUE(empty_solver.isLoaded());
  const PrimalDualResult zero_g_res = empty_solver.solve(PrimalDualConfig{});
  EXPECT_TRUE(zero_g_res.best_k.empty());
  EXPECT_FLOAT_EQ(zero_g_res.final_metrics.wns, 0.0f);

  loadRepairSetup2(/*period_ns=*/0.1);
  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_sizable, 0);

  PrimalDualSolver solver(PrimalDualBackend::kCpu);
  solver.load(built.graph);

  // Mismatched sizes and out-of-range indices throw std::invalid_argument.
  EXPECT_THROW(solver.evaluateDiscrete({}), std::invalid_argument);
  std::vector<int32_t> bad_k = built.graph.inst_init_k;
  bad_k[0] = 99999;
  EXPECT_THROW(solver.evaluateDiscrete(bad_k), std::invalid_argument);
  std::vector<float> dummy;
  EXPECT_THROW(solver.evaluateLossAndGrad(
                   {}, PrimalDualConfig{}, 1.0f, 0.0f, {}, {}, dummy),
               std::invalid_argument);
  const std::vector<float> valid_logits(built.graph.cand_leakage.size(), 0.0f);
  const std::vector<float> bad_mu_cap(built.graph.num_drv_checks + 1, 1.0f);
  EXPECT_THROW(
      solver.evaluateLossAndGrad(
          valid_logits, PrimalDualConfig{}, 1.0f, 0.0f, bad_mu_cap, {}, dummy),
      std::invalid_argument);

  // Zero-step config preserves initial assignment cleanly.
  PrimalDualConfig zero_cfg;
  zero_cfg.num_steps = 0;
  zero_cfg.kkt_polish_iters = 0;
  zero_cfg.erc_repair_iters = 0;
  const PrimalDualResult zero_res = solver.solve(zero_cfg);
  EXPECT_EQ(zero_res.steps_run, 0);
  EXPECT_EQ(zero_res.best_k, built.graph.inst_init_k);

  // Fixing every instance leaves num_sizable == 0 and policy exits cleanly.
  for (odb::dbInst* inst : block_->getInsts()) {
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  }
  MoveCommitter committer(resizer_);
  RepairSetupContext ctx(resizer_);
  OptimizerRunConfig run_cfg;
  PrimalDualPolicy policy(
      resizer_, committer, ctx, run_cfg, PrimalDualBackend::kCpu);
  ASSERT_TRUE(policy.start());
  policy.iterate();
  EXPECT_TRUE(policy.converged());
}

TEST_F(TestPrimalDualPolicy, CpuGpuParity)
{
  const char* req_env = std::getenv("PRIMAL_DUAL_REQUIRE_GPU");
  const bool require_gpu = (req_env != nullptr && std::string(req_env) == "1");
  if (!PrimalDualSolver::gpuCompiledIn()) {
    if (require_gpu) {
      FAIL() << "PRIMAL_DUAL_REQUIRE_GPU=1 but built without --config=gpu";
    }
    GTEST_SKIP() << "Built without --config=gpu; run "
                    "primal_dual_policy_gpu_test for CUDA parity.";
  }
  if (!require_gpu && !PrimalDualSolver::gpuRuntimeEnabled()) {
    GTEST_SKIP() << "GPU disabled via ENABLE_GPU environment variable.";
  }

  loadRepairSetup2(/*period_ns=*/0.1);
  // Enable both max-slew and max-cap ERC channels so GPU parity covers active
  // ERC adjoint paths as well as timing and power gradients.
  sta::Network* network = sta_->network();
  sta_->setSlewLimit(network->cell(network->topInstance()),
                     sta::MinMax::max(),
                     ns(0.02),
                     sta_->cmdMode()->sdc());
  sta::Pin* y1_pin = db_network_->findPin("y1");
  ASSERT_NE(y1_pin, nullptr);
  sta_->setPortExtPinCap(network->port(y1_pin),
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         5.0e-13f,
                         sta_->cmdMode()->sdc());
  sta_->updateTiming(true);
  sta_->findRequireds();

  const PrimalDualBuildResult built
      = buildPrimalDualGraph(resizer_, sta_->cmdScene());
  ASSERT_GT(built.graph.num_sizable, 0);

  PrimalDualSolver cpu_solver(PrimalDualBackend::kCpu);
  PrimalDualSolver gpu_solver(PrimalDualBackend::kGpu);
  cpu_solver.load(built.graph);
  gpu_solver.load(built.graph);
  EXPECT_FALSE(cpu_solver.isGpuActive());
  EXPECT_TRUE(gpu_solver.isGpuActive());

  // 1. Discrete forward parity.
  const PrimalDualMetrics m_cpu
      = cpu_solver.evaluateDiscrete(built.graph.inst_init_k);
  const PrimalDualMetrics m_gpu
      = gpu_solver.evaluateDiscrete(built.graph.inst_init_k);
  EXPECT_NEAR(m_gpu.wns, m_cpu.wns, 1.0e-13f);
  EXPECT_NEAR(m_gpu.tns, m_cpu.tns, 1.0e-13f);
  EXPECT_NEAR(m_gpu.total_leakage,
              m_cpu.total_leakage,
              1.0e-6f * std::max(1.0f, m_cpu.total_leakage));

  // 2. Analytical reverse-level adjoint gradient parity (including active ERC).
  std::vector<float> logits(built.graph.cand_leakage.size(), 0.0f);
  for (size_t c = 0; c < logits.size(); ++c) {
    logits[c] = 0.25f * std::sin(static_cast<float>(c + 1) * 1.13f);
  }
  const std::vector<float> mu_cap(built.graph.num_drv_checks, 2.0f);
  const std::vector<float> mu_slew(built.graph.num_vertices, 1.5f);
  PrimalDualConfig cfg;
  cfg.cap_guard = 0.50f;
  cfg.slew_guard = 0.75f;
  std::vector<float> g_cpu;
  std::vector<float> g_gpu;
  const PrimalDualMetrics l_cpu = cpu_solver.evaluateLossAndGrad(
      logits, cfg, 0.7f, 2.5f, mu_cap, mu_slew, g_cpu);
  const PrimalDualMetrics l_gpu = gpu_solver.evaluateLossAndGrad(
      logits, cfg, 0.7f, 2.5f, mu_cap, mu_slew, g_gpu);
  EXPECT_GT(l_cpu.cap_violation, 0.0f);
  EXPECT_GT(l_cpu.slew_violation, 0.0f);
  EXPECT_NEAR(
      l_gpu.loss, l_cpu.loss, 1.0e-4f * std::max(1.0f, std::abs(l_cpu.loss)));
  ASSERT_EQ(g_gpu.size(), g_cpu.size());
  for (size_t c = 0; c < g_cpu.size(); ++c) {
    EXPECT_NEAR(g_gpu[c], g_cpu[c], 1.0e-4f + 1.0e-4f * std::abs(g_cpu[c]))
        << "Gradient mismatch at candidate " << c;
  }

  // 3. Full solve parity.
  const PrimalDualResult r_cpu = cpu_solver.solve(cfg);
  const PrimalDualResult r_gpu = gpu_solver.solve(cfg);
  EXPECT_EQ(r_gpu.best_k, r_cpu.best_k);
  EXPECT_NEAR(r_gpu.final_metrics.wns, r_cpu.final_metrics.wns, 1.0e-12f);
  EXPECT_NEAR(r_gpu.final_metrics.tns, r_cpu.final_metrics.tns, 1.0e-12f);
}

}  // namespace

}  // namespace rsz
