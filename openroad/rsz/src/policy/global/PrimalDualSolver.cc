// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "policy/global/PrimalDualSolver.hh"

#include <Kokkos_Core.hpp>  // NOLINT(misc-include-cleaner): umbrella header
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "policy/global/KokkosPrimalDualKernels.hh"
#include "policy/global/PrimalDualGraph.hh"

namespace rsz {

namespace {

using CpuExecSpace
    = Kokkos::DefaultHostExecutionSpace;  // NOLINT(misc-include-cleaner)
#ifdef ENABLE_GPU
using GpuExecSpace = Kokkos::DefaultExecutionSpace;
#endif

bool isGpuEnvEnabled()
{
  static const bool enabled = [] {
    const char* env = std::getenv("ENABLE_GPU");
    if (env == nullptr) {
      return true;
    }
    std::string value(env);
    for (char& c : value) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return !(value.empty() || value == "0" || value == "off" || value == "false"
             || value == "no");
  }();
  return enabled;
}

void ensureKokkosInitialized()
{
  static std::once_flag once;
  std::call_once(once, [] {
    if (Kokkos::is_finalized()) {  // NOLINT(misc-include-cleaner)
      throw std::runtime_error("Kokkos has already been finalized");
    }
    if (Kokkos::is_initialized()) {  // NOLINT(misc-include-cleaner)
      return;
    }
    Kokkos::InitializationSettings settings;  // NOLINT(misc-include-cleaner)
    settings.set_disable_warnings(true);
    Kokkos::initialize(settings);  // NOLINT(misc-include-cleaner)
    std::atexit([] {
      if (Kokkos::is_initialized()       // NOLINT(misc-include-cleaner)
          && !Kokkos::is_finalized()) {  // NOLINT(misc-include-cleaner)
        Kokkos::finalize();              // NOLINT(misc-include-cleaner)
      }
    });
  });
}

void validateDiscreteK(const PrimalDualGraphData& host,
                       const std::vector<int32_t>& k_idx)
{
  if (k_idx.size() != static_cast<size_t>(host.num_sizable)) {
    throw std::invalid_argument("k_idx size does not match num_sizable");
  }
  for (int32_t i = 0; i < host.num_sizable; ++i) {
    const int32_t k_cnt = host.inst_cand_off[i + 1] - host.inst_cand_off[i];
    if (k_idx[i] < 0 || k_idx[i] >= k_cnt) {
      throw std::invalid_argument("k_idx entry out of candidate range");
    }
  }
}

primal_dual::RefScales buildRefScales(const PrimalDualMetrics& m0,
                                      const float clock_period_sec)
{
  primal_dual::RefScales s;
  s.t_clk = std::max(clock_period_sec, 1.0e-12f);
  s.tns_scale = std::max(0.65f * std::abs(m0.tns), s.t_clk);
  s.ref_leak = std::max(m0.total_leakage, 1.0e-12f);
  s.ref_cap = std::max(m0.total_cap, 1.0e-15f);
  return s;
}

float discreteObjective(const PrimalDualMetrics& m,
                        const PrimalDualConfig& cfg,
                        const primal_dual::RefScales& scales)
{
  float obj = cfg.w_tns * (-m.tns) / scales.tns_scale
              + cfg.w_wns * std::max(0.0f, -m.wns) / scales.t_clk
              + cfg.w_leak * m.total_leakage / scales.ref_leak
              + cfg.w_dyn_cap * m.total_cap / scales.ref_cap;
  if (m.cap_violation > 0.0f || m.slew_violation > 0.0f) {
    obj += 500.0f + 100.0f * (m.cap_violation / primal_dual::kCapNormFarad)
           + 20.0f * (m.slew_violation / primal_dual::kSlewNormSec);
  }
  return obj;
}

template <typename ExecSpace>
PrimalDualMetrics evalDiscreteAssignment(
    primal_dual::KokkosPrimalDualState<ExecSpace>& state,
    const std::vector<int32_t>& k_host,
    const PrimalDualConfig& cfg,
    const primal_dual::RefScales& scales)
{
  primal_dual::copyFromHost(k_host, state.d_k_cur);
  state.setOneHotFromK(state.d_k_cur);
  return state.evaluateCurrentWeights(cfg, scales, /*beta_prox=*/0.0f);
}

// Guarded discrete max-cap repair aggregating all output pins of each sizable
// instance so multi-output cells do not oscillate across output pins.
template <typename ExecSpace>
void repairDiscreteCapViolations(
    primal_dual::KokkosPrimalDualState<ExecSpace>& state,
    const PrimalDualGraphData& host,
    const PrimalDualConfig& cfg,
    const primal_dual::RefScales& scales,
    std::vector<int32_t>& k_cur,
    PrimalDualMetrics& m_cur)
{
  if (host.num_drv_checks == 0 || cfg.erc_repair_iters <= 0) {
    return;
  }
  // Synchronize device net capacitances to k_cur before inspecting violations.
  m_cur = evalDiscreteAssignment(state, k_cur, cfg, scales);
  std::vector<int32_t> k_work = k_cur;
  PrimalDualMetrics m_work = m_cur;
  std::vector<float> h_cap_r;
  std::vector<float> h_cap_f;

  for (int iter = 0; iter < cfg.erc_repair_iters; ++iter) {
    primal_dual::copyToHost(state.d_net_cap_r, h_cap_r);
    primal_dual::copyToHost(state.d_net_cap_f, h_cap_f);
    bool changed = false;

    for (int32_t i = 0; i < host.num_sizable; ++i) {
      const int32_t d0 = host.inst_drv_off[i];
      const int32_t d1 = host.inst_drv_off[i + 1];
      if (d0 >= d1) {
        continue;
      }
      const int32_t c0 = host.inst_cand_off[i];
      const int32_t k_cnt = host.inst_cand_off[i + 1] - c0;
      const int32_t cur_k = k_work[i];

      bool violated = false;
      float cur_excess = 0.0f;
      for (int32_t p = d0; p < d1; ++p) {
        const int32_t d = host.inst_drv_idx[p];
        const int32_t n = host.drv_net[d];
        const float load = std::max(h_cap_r[n], h_cap_f[n]);
        const float mc = host.drv_cand_maxcap[host.drv_maxcap_off[d] + cur_k];
        if (mc > 0.0f && load > cfg.cap_guard * mc) {
          violated = true;
          cur_excess = std::max({cur_excess, 0.0f, load - mc});
        }
      }
      if (!violated) {
        continue;
      }

      int32_t best_k = -1;
      float best_leak = kPdTimerInf;
      int32_t fallback_k = cur_k;
      float fallback_excess = cur_excess;
      float fallback_leak = host.cand_leakage[c0 + cur_k];
      for (int32_t k = 0; k < k_cnt; ++k) {
        bool all_ok = true;
        float max_excess = 0.0f;
        for (int32_t p = d0; p < d1; ++p) {
          const int32_t d = host.inst_drv_idx[p];
          const int32_t n = host.drv_net[d];
          const float load = std::max(h_cap_r[n], h_cap_f[n]);
          const float mc = host.drv_cand_maxcap[host.drv_maxcap_off[d] + k];
          if (mc > 0.0f && load > cfg.cap_guard * mc) {
            all_ok = false;
            max_excess = std::max({max_excess, 0.0f, load - mc});
          }
        }
        const float lk = host.cand_leakage[c0 + k];
        if (all_ok && lk < best_leak) {
          best_leak = lk;
          best_k = k;
        } else if (max_excess < fallback_excess - 1.0e-18f
                   || (std::abs(max_excess - fallback_excess) <= 1.0e-18f
                       && lk < fallback_leak)) {
          fallback_excess = max_excess;
          fallback_leak = lk;
          fallback_k = k;
        }
      }
      int32_t chosen_k = cur_k;
      if (best_k >= 0) {
        chosen_k = best_k;
      } else if (fallback_excess < cur_excess - 1.0e-18f) {
        chosen_k = fallback_k;
      }
      if (chosen_k != cur_k) {
        k_work[i] = chosen_k;
        changed = true;
      }
    }
    if (!changed) {
      break;
    }
    m_work = evalDiscreteAssignment(state, k_work, cfg, scales);
    if (m_work.cap_violation < m_cur.cap_violation - 1.0e-18f
        || discreteObjective(m_work, cfg, scales)
               < discreteObjective(m_cur, cfg, scales)) {
      k_cur = k_work;
      m_cur = m_work;
    }
  }
}

template <typename ExecSpace>
int runKktDiscretePolish(primal_dual::KokkosPrimalDualState<ExecSpace>& state,
                         const PrimalDualGraphData& host,
                         const PrimalDualConfig& cfg,
                         const primal_dual::RefScales& scales,
                         std::vector<int32_t>& k_cur,
                         PrimalDualMetrics& m_cur)
{
  if (host.num_sizable == 0 || cfg.kkt_polish_iters <= 0) {
    return 0;
  }
  Kokkos::deep_copy(ExecSpace(), state.d_mu_cap, 12.0f);
  Kokkos::deep_copy(ExecSpace(), state.d_mu_slew, 12.0f);
  float best_obj = discreteObjective(m_cur, cfg, scales);
  int accepted = 0;
  std::vector<float> h_grad_w;

  for (int it = 0; it < cfg.kkt_polish_iters; ++it) {
    primal_dual::copyFromHost(k_cur, state.d_k_cur);
    state.setOneHotFromK(state.d_k_cur);
    primal_dual::LossAccum ep;
    state.evaluateCurrentWeights(cfg, scales, /*beta_prox=*/0.0f, &ep);
    state.runBackwardAdjoint(cfg, scales, ep, /*beta_prox=*/0.0f);
    primal_dual::copyToHost(state.d_grad_w, h_grad_w);

    struct Move
    {
      int32_t sidx;
      int32_t cand_k;
      float rc;
    };
    std::vector<Move> moves;
    moves.reserve(host.num_sizable);
    for (int32_t i = 0; i < host.num_sizable; ++i) {
      const int32_t c0 = host.inst_cand_off[i];
      const int32_t k_cnt = host.inst_cand_off[i + 1] - c0;
      const float g_cur = h_grad_w[c0 + k_cur[i]];
      int32_t best_k = k_cur[i];
      float best_rc = 0.0f;
      for (int32_t k = 0; k < k_cnt; ++k) {
        const float rc = h_grad_w[c0 + k] - g_cur;
        if (rc < best_rc) {
          best_rc = rc;
          best_k = k;
        }
      }
      if (best_rc < -1.0e-4f && best_k != k_cur[i]) {
        moves.push_back(Move{.sidx = i, .cand_k = best_k, .rc = best_rc});
      }
    }
    if (moves.empty()) {
      break;
    }
    std::ranges::sort(moves, [](const Move& a, const Move& b) {
      return (a.rc != b.rc) ? (a.rc < b.rc) : (a.sidx < b.sidx);
    });

    bool improved = false;
    size_t prev_take = 0;
    for (const float frac : {0.40f, 0.15f, 0.05f, 0.01f}) {
      const size_t take = std::min(
          moves.size(),
          std::max<size_t>(
              1, static_cast<size_t>(std::lround(frac * moves.size()))));
      if (take == prev_take) {
        continue;
      }
      prev_take = take;
      std::vector<int32_t> k_try = k_cur;
      for (size_t j = 0; j < take; ++j) {
        k_try[moves[j].sidx] = moves[j].cand_k;
      }
      const PrimalDualMetrics m_try
          = evalDiscreteAssignment(state, k_try, cfg, scales);
      const bool no_new_erc
          = (m_try.cap_violation <= m_cur.cap_violation + 1.0e-18f)
            && (m_try.slew_violation <= m_cur.slew_violation + 1.0e-15f);
      const float obj_try = discreteObjective(m_try, cfg, scales);
      if (no_new_erc && obj_try < best_obj - 1.0e-4f) {
        k_cur = std::move(k_try);
        m_cur = m_try;
        best_obj = obj_try;
        ++accepted;
        improved = true;
        break;
      }
    }
    if (!improved) {
      break;
    }
  }
  return accepted;
}

template <typename ExecSpace>
void resetDualMultipliers(primal_dual::KokkosPrimalDualState<ExecSpace>& state)
{
  if (state.num_drv_checks > 0) {
    Kokkos::deep_copy(ExecSpace(), state.d_mu_cap, 0.0f);
  }
  if (state.num_vertices > 0) {
    Kokkos::deep_copy(ExecSpace(), state.d_mu_slew, 0.0f);
  }
  ExecSpace().fence();
}

template <typename ExecSpace>
PrimalDualResult solveOnBackend(
    primal_dual::KokkosPrimalDualState<ExecSpace>& state,
    const PrimalDualGraphData& host,
    const PrimalDualConfig& cfg)
{
  PrimalDualResult res;
  res.best_k = host.inst_init_k;
  resetDualMultipliers(state);
  if (host.num_vertices == 0 || host.num_sizable == 0) {
    res.init_metrics = evalDiscreteAssignment(
        state, res.best_k, cfg, primal_dual::RefScales{});
    res.final_metrics = res.init_metrics;
    return res;
  }

  const primal_dual::RefScales unit_scales;
  res.init_metrics
      = evalDiscreteAssignment(state, res.best_k, cfg, unit_scales);
  const primal_dual::RefScales scales
      = buildRefScales(res.init_metrics, host.clock_period_sec);
  res.init_metrics = evalDiscreteAssignment(state, res.best_k, cfg, scales);

  PrimalDualMetrics best_m = res.init_metrics;
  float best_obj = discreteObjective(best_m, cfg, scales);

  if (cfg.num_steps > 0) {
    state.initLogitsAndDuals();
    std::vector<int32_t> k_cand(host.num_sizable, 0);
    const int dual_int = std::max(1, cfg.dual_update_interval);
    const int ckpt_int = std::max(1, cfg.checkpoint_interval);
    const float tau_s = std::max(cfg.tau_start, 1.0e-4f);
    const float tau_e = std::max(cfg.tau_end, 1.0e-4f);

    for (int step = 0; step < cfg.num_steps; ++step) {
      const float frac = (cfg.num_steps > 1)
                             ? static_cast<float>(step)
                                   / static_cast<float>(cfg.num_steps - 1)
                             : 1.0f;
      const float tau = tau_s * std::pow(tau_e / tau_s, frac);
      const float beta_prox
          = (frac < 0.5f)
                ? 0.0f
                : cfg.beta_prox_max * std::pow((frac - 0.5f) / 0.5f, 1.5f);

      state.computeSoftmaxWeights(tau);
      primal_dual::LossAccum ep;
      state.evaluateCurrentWeights(cfg, scales, beta_prox, &ep);
      state.runBackwardAdjoint(cfg, scales, ep, beta_prox);
      state.computeLogitGradsFromWeightGrads(tau);
      state.applyAdamStep(cfg.lr, step + 1);
      ++res.steps_run;

      if ((step + 1) % dual_int == 0) {
        state.updateDualMultipliers(cfg.dual_lr, cfg.dual_max);
      }

      if ((step + 1) % ckpt_int == 0 || step + 1 == cfg.num_steps) {
        state.argmaxLogitsToK(state.d_k_cur);
        primal_dual::copyToHost(state.d_k_cur, k_cand);
        const PrimalDualMetrics mc
            = evalDiscreteAssignment(state, k_cand, cfg, scales);
        const float obj_c = discreteObjective(mc, cfg, scales);
        if (obj_c < best_obj) {
          best_obj = obj_c;
          res.best_k = k_cand;
          best_m = mc;
        }
      }
    }
  }

  repairDiscreteCapViolations(state, host, cfg, scales, res.best_k, best_m);
  res.kkt_passes_accepted
      = runKktDiscretePolish(state, host, cfg, scales, res.best_k, best_m);
  resetDualMultipliers(state);
  res.final_metrics = evalDiscreteAssignment(state, res.best_k, cfg, scales);

  int changed = 0;
  for (int32_t i = 0; i < host.num_sizable; ++i) {
    if (res.best_k[i] != host.inst_init_k[i]) {
      ++changed;
    }
  }
  res.cells_changed = changed;
  return res;
}

template <typename ExecSpace>
PrimalDualMetrics evaluateLossAndGradOnBackend(
    primal_dual::KokkosPrimalDualState<ExecSpace>& state,
    const PrimalDualGraphData& host,
    const std::vector<float>& logits,
    const PrimalDualConfig& cfg,
    const float tau,
    const float beta_prox,
    const std::vector<float>& mu_cap,
    const std::vector<float>& mu_slew,
    std::vector<float>& grad_logits)
{
  if (logits.size() != static_cast<size_t>(state.total_cands)) {
    throw std::invalid_argument("logits size does not match total_cands");
  }
  if (!mu_cap.empty()
      && mu_cap.size() != static_cast<size_t>(state.num_drv_checks)) {
    throw std::invalid_argument("mu_cap size does not match num_drv_checks");
  }
  if (!mu_slew.empty()
      && mu_slew.size() != static_cast<size_t>(state.num_vertices)) {
    throw std::invalid_argument("mu_slew size does not match num_vertices");
  }

  const primal_dual::RefScales unit_scales;
  const PrimalDualMetrics m0
      = evalDiscreteAssignment(state, host.inst_init_k, cfg, unit_scales);
  const primal_dual::RefScales scales
      = buildRefScales(m0, host.clock_period_sec);

  primal_dual::copyFromHost(logits, state.d_logits);
  if (!mu_cap.empty()) {
    primal_dual::copyFromHost(mu_cap, state.d_mu_cap);
  } else {
    Kokkos::deep_copy(ExecSpace(), state.d_mu_cap, 0.0f);
  }
  if (!mu_slew.empty()) {
    primal_dual::copyFromHost(mu_slew, state.d_mu_slew);
  } else {
    Kokkos::deep_copy(ExecSpace(), state.d_mu_slew, 0.0f);
  }

  const float eff_tau = std::max(tau, 1.0e-4f);
  state.computeSoftmaxWeights(eff_tau);
  primal_dual::LossAccum ep;
  const PrimalDualMetrics m
      = state.evaluateCurrentWeights(cfg, scales, beta_prox, &ep);
  state.runBackwardAdjoint(cfg, scales, ep, beta_prox);
  state.computeLogitGradsFromWeightGrads(eff_tau);
  primal_dual::copyToHost(state.d_grad_logits, grad_logits);
  return m;
}

}  // namespace

struct PrimalDualSolver::Impl
{
  bool use_gpu = false;
  bool loaded = false;
  PrimalDualGraphData host;
  std::unique_ptr<primal_dual::KokkosPrimalDualState<CpuExecSpace>> cpu_state;
#ifdef ENABLE_GPU
  std::unique_ptr<primal_dual::KokkosPrimalDualState<GpuExecSpace>> gpu_state;
#endif
};

PrimalDualSolver::PrimalDualSolver(
    [[maybe_unused]] const PrimalDualBackend backend)
    : impl_(std::make_unique<Impl>())
{
#ifdef ENABLE_GPU
  if (backend == PrimalDualBackend::kGpu) {
    impl_->use_gpu = true;
  } else if (backend == PrimalDualBackend::kAuto) {
    impl_->use_gpu = isGpuEnvEnabled();
  } else {
    impl_->use_gpu = false;
  }
#else
  impl_->use_gpu = false;
#endif
}

PrimalDualSolver::~PrimalDualSolver() = default;

bool PrimalDualSolver::gpuCompiledIn()
{
#ifdef ENABLE_GPU
  return true;
#else
  return false;
#endif
}

bool PrimalDualSolver::gpuRuntimeEnabled()
{
  return gpuCompiledIn() && isGpuEnvEnabled();
}

void PrimalDualSolver::load(const PrimalDualGraphData& host)
{
  ensureKokkosInitialized();
  impl_->host = host;
  impl_->loaded = false;
#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    impl_->cpu_state.reset();
    impl_->gpu_state
        = std::make_unique<primal_dual::KokkosPrimalDualState<GpuExecSpace>>();
    impl_->gpu_state->upload(impl_->host);
    impl_->loaded = true;
    return;
  }
  impl_->gpu_state.reset();
#endif
  impl_->cpu_state
      = std::make_unique<primal_dual::KokkosPrimalDualState<CpuExecSpace>>();
  impl_->cpu_state->upload(impl_->host);
  impl_->loaded = true;
}

PrimalDualResult PrimalDualSolver::solve(const PrimalDualConfig& config)
{
  if (!impl_->loaded) {
    return PrimalDualResult{};
  }
#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    return solveOnBackend(*impl_->gpu_state, impl_->host, config);
  }
#endif
  return solveOnBackend(*impl_->cpu_state, impl_->host, config);
}

PrimalDualMetrics PrimalDualSolver::evaluateDiscrete(
    const std::vector<int32_t>& k_idx)
{
  if (!impl_->loaded) {
    return PrimalDualMetrics{};
  }
  validateDiscreteK(impl_->host, k_idx);
  const PrimalDualConfig cfg;
  const primal_dual::RefScales unit_scales;
#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    resetDualMultipliers(*impl_->gpu_state);
    return evalDiscreteAssignment(*impl_->gpu_state, k_idx, cfg, unit_scales);
  }
#endif
  resetDualMultipliers(*impl_->cpu_state);
  return evalDiscreteAssignment(*impl_->cpu_state, k_idx, cfg, unit_scales);
}

PrimalDualMetrics PrimalDualSolver::evaluateLossAndGrad(
    const std::vector<float>& logits,
    const PrimalDualConfig& config,
    const float tau,
    const float beta_prox,
    const std::vector<float>& mu_cap,
    const std::vector<float>& mu_slew,
    std::vector<float>& grad_logits)
{
  if (!impl_->loaded) {
    grad_logits.clear();
    return PrimalDualMetrics{};
  }
#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    return evaluateLossAndGradOnBackend(*impl_->gpu_state,
                                        impl_->host,
                                        logits,
                                        config,
                                        tau,
                                        beta_prox,
                                        mu_cap,
                                        mu_slew,
                                        grad_logits);
  }
#endif
  return evaluateLossAndGradOnBackend(*impl_->cpu_state,
                                      impl_->host,
                                      logits,
                                      config,
                                      tau,
                                      beta_prox,
                                      mu_cap,
                                      mu_slew,
                                      grad_logits);
}

bool PrimalDualSolver::isLoaded() const
{
  return impl_->loaded;
}

bool PrimalDualSolver::isGpuActive() const
{
  return impl_->use_gpu;
}

const char* PrimalDualSolver::backendName() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    return GpuExecSpace::name();
  }
#endif
  return CpuExecSpace::name();
}

}  // namespace rsz
