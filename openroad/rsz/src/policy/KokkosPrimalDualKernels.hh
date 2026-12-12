// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unified Kokkos CPU (OpenMP/Serial) + GPU (CUDA) topological primal-dual
// gate-sizing kernels. Both forward evaluation and reverse-level analytical
// adjoint sweeps use pre-transposed CSR adjacency lists so every kernel runs
// with zero atomics. Reduction sums accumulate in double to minimize
// cross-backend FP reduction-order drift.

#pragma once

#include <Kokkos_Core.hpp>
#include <cmath>
#include <cstdint>
#include <vector>

#include "PrimalDualGraph.hh"

namespace rsz::primal_dual {

inline constexpr uint8_t kWinSeed = 0;
inline constexpr uint8_t kWinWire = 1;
inline constexpr uint8_t kWinArc = 2;

inline constexpr float kCapNormFarad = 1.0e-14f;
inline constexpr float kSlewNormSec = 5.0e-11f;

// Empirically tuned warm-start logit bias at tau_start = 1.0: penalizes
// leakage per decade (~0.58x weight per 10x leakage) to avoid high-cap initial
// spikes while softly anchoring the current cell (~1.42x weight) without
// saturating softmax gradients.
inline constexpr float kInitLeakLogPenalty = 0.55f;
inline constexpr float kInitCurrentCellBias = 0.35f;

template <typename MemSpace, typename T>
Kokkos::View<T*, MemSpace> toDeviceView(const char* label,
                                        const std::vector<T>& host)
{
  Kokkos::View<T*, MemSpace> dev(label, host.size());
  if (!host.empty()) {
    const Kokkos::View<const T*, Kokkos::HostSpace, Kokkos::MemoryUnmanaged>
        host_view(host.data(), host.size());
    Kokkos::deep_copy(dev, host_view);
  }
  return dev;
}

template <typename MemSpace, typename T>
void copyToHost(const Kokkos::View<T*, MemSpace>& dev, std::vector<T>& host)
{
  host.resize(dev.extent(0));
  if (!host.empty()) {
    const Kokkos::View<T*, Kokkos::HostSpace, Kokkos::MemoryUnmanaged>
        host_view(host.data(), host.size());
    Kokkos::deep_copy(host_view, dev);
  }
}

template <typename MemSpace, typename T>
void copyFromHost(const std::vector<T>& host, Kokkos::View<T*, MemSpace>& dev)
{
  if (!host.empty()) {
    const Kokkos::View<const T*, Kokkos::HostSpace, Kokkos::MemoryUnmanaged>
        host_view(host.data(), host.size());
    Kokkos::deep_copy(dev, host_view);
  }
}

struct RefScales
{
  float tns_scale = 1.0e-9f;
  float t_clk = 1.0e-9f;
  float ref_leak = 1.0e-6f;
  float ref_cap = 1.0e-12f;
};

struct LossAccum
{
  float wns = kPdTimerInf;
  double tns = 0.0;
  int violating_endpoints = 0;
  int32_t worst_ep_v = -1;
  uint8_t worst_ep_rf = 0;

  KOKKOS_INLINE_FUNCTION void operator+=(const LossAccum& rhs)
  {
    tns += rhs.tns;
    violating_endpoints += rhs.violating_endpoints;
    if (rhs.wns < wns
        || (rhs.wns == wns && rhs.worst_ep_v >= 0
            && (worst_ep_v < 0 || rhs.worst_ep_v < worst_ep_v
                || (rhs.worst_ep_v == worst_ep_v
                    && rhs.worst_ep_rf < worst_ep_rf)))) {
      wns = rhs.wns;
      worst_ep_v = rhs.worst_ep_v;
      worst_ep_rf = rhs.worst_ep_rf;
    }
  }
};

struct ScalarAccum
{
  double total_leakage = 0.0;
  double total_cap = 0.0;
  double cap_violation = 0.0;
  double slew_violation = 0.0;
  double erc_loss = 0.0;
  double prox_sum_w2 = 0.0;

  KOKKOS_INLINE_FUNCTION void operator+=(const ScalarAccum& rhs)
  {
    total_leakage += rhs.total_leakage;
    total_cap += rhs.total_cap;
    cap_violation += rhs.cap_violation;
    slew_violation += rhs.slew_violation;
    erc_loss += rhs.erc_loss;
    prox_sum_w2 += rhs.prox_sum_w2;
  }
};

template <typename IntView, typename FloatView>
struct TemplateViews
{
  IntView n_slew;
  IntView n_cap;
  IntView slew_off;
  IntView cap_off;
  IntView tab_off;
  FloatView slew_axes;
  FloatView cap_axes;
  FloatView delay_tables;
  FloatView slew_tables;
};

// Bilinear NLDM lookup with linear extrapolation (matching OpenSTA
// Table::findValueOrder2) and exact analytical partial derivatives.
template <typename IntView, typename FloatView>
KOKKOS_INLINE_FUNCTION void evalTemplateWithGrad(
    const TemplateViews<IntView, FloatView>& tpl,
    const int32_t tpl_id,
    const float in_slew,
    const float load_cap,
    float& out_delay,
    float& out_slew,
    float& dd_dslew,
    float& dd_dcap,
    float& ds_dslew,
    float& ds_dcap)
{
  const int32_t ns = tpl.n_slew(tpl_id);
  const int32_t nc = tpl.n_cap(tpl_id);
  const int32_t s_off = tpl.slew_off(tpl_id);
  const int32_t c_off = tpl.cap_off(tpl_id);
  const int32_t t_off = tpl.tab_off(tpl_id);

  int32_t i = 0;
  float u = 0.0f;
  float inv_ds = 0.0f;
  if (ns > 1) {
    while (i + 2 < ns && in_slew >= tpl.slew_axes(s_off + i + 1)) {
      ++i;
    }
    const float ds = tpl.slew_axes(s_off + i + 1) - tpl.slew_axes(s_off + i);
    if (Kokkos::fabs(ds) > 1.0e-30f) {
      inv_ds = 1.0f / ds;
      u = (in_slew - tpl.slew_axes(s_off + i)) * inv_ds;
    }
  }

  int32_t j = 0;
  float v = 0.0f;
  float inv_dc = 0.0f;
  if (nc > 1) {
    while (j + 2 < nc && load_cap >= tpl.cap_axes(c_off + j + 1)) {
      ++j;
    }
    const float dc = tpl.cap_axes(c_off + j + 1) - tpl.cap_axes(c_off + j);
    if (Kokkos::fabs(dc) > 1.0e-30f) {
      inv_dc = 1.0f / dc;
      v = (load_cap - tpl.cap_axes(c_off + j)) * inv_dc;
    }
  }

  const int32_t i1 = (ns > 1) ? (i + 1) : 0;
  const int32_t j1 = (nc > 1) ? (j + 1) : 0;
  const int32_t p00 = t_off + i * nc + j;
  const int32_t p10 = t_off + i1 * nc + j;
  const int32_t p01 = t_off + i * nc + j1;
  const int32_t p11 = t_off + i1 * nc + j1;

  const float om_u = 1.0f - u;
  const float om_v = 1.0f - v;
  const float d00 = tpl.delay_tables(p00);
  const float d10 = tpl.delay_tables(p10);
  const float d01 = tpl.delay_tables(p01);
  const float d11 = tpl.delay_tables(p11);
  out_delay = om_u * om_v * d00 + u * om_v * d10 + om_u * v * d01 + u * v * d11;
  dd_dslew = (om_v * (d10 - d00) + v * (d11 - d01)) * inv_ds;
  dd_dcap = (om_u * (d01 - d00) + u * (d11 - d10)) * inv_dc;

  const float s00 = tpl.slew_tables(p00);
  const float s10 = tpl.slew_tables(p10);
  const float s01 = tpl.slew_tables(p01);
  const float s11 = tpl.slew_tables(p11);
  const float raw_slew
      = om_u * om_v * s00 + u * om_v * s10 + om_u * v * s01 + u * v * s11;
  if (raw_slew > 0.0f) {
    out_slew = raw_slew;
    ds_dslew = (om_v * (s10 - s00) + v * (s11 - s01)) * inv_ds;
    ds_dcap = (om_u * (s01 - s00) + u * (s11 - s10)) * inv_dc;
  } else {
    out_slew = 0.0f;
    ds_dslew = 0.0f;
    ds_dcap = 0.0f;
  }
}

template <typename FloatView>
struct TimingViews
{
  FloatView at_r;
  FloatView at_f;
  FloatView slew_r;
  FloatView slew_f;
};

template <typename IntView, typename U8View>
struct WinnerViews
{
  U8View at_wt_r;
  U8View at_wt_f;
  IntView at_wi_r;
  IntView at_wi_f;
  U8View sl_wt_r;
  U8View sl_wt_f;
  IntView sl_wi_r;
  IntView sl_wi_f;
};

template <typename FloatView>
struct ArcCacheViews
{
  FloatView in_slew;
  FloatView load_cap;
  FloatView dd_ds;
  FloatView dd_dc;
  FloatView ds_ds;
  FloatView ds_dc;
};

struct VertexFwdAccum
{
  float at_r = -kPdTimerInf;
  float at_f = -kPdTimerInf;
  float slew_r = 0.0f;
  float slew_f = 0.0f;
  uint8_t at_wt_r = kWinSeed;
  uint8_t at_wt_f = kWinSeed;
  int32_t at_wi_r = -1;
  int32_t at_wi_f = -1;
  uint8_t sl_wt_r = kWinSeed;
  uint8_t sl_wt_f = kWinSeed;
  int32_t sl_wi_r = -1;
  int32_t sl_wi_f = -1;
};

template <typename IntView, typename FloatView>
KOKKOS_INLINE_FUNCTION void accumulateIncomingWires(
    const int32_t v,
    const IntView& iw_off,
    const IntView& w_from,
    const FloatView& w_dr,
    const FloatView& w_df,
    const FloatView& w_sr,
    const FloatView& w_sf,
    const TimingViews<FloatView>& timing,
    VertexFwdAccum& acc)
{
  const int32_t w0 = iw_off(v);
  const int32_t w1 = iw_off(v + 1);
  for (int32_t we = w0; we < w1; ++we) {
    const int32_t u = w_from(we);
    const float uar = timing.at_r(u);
    if (uar > -kPdValidThreshold) {
      const float car = uar + w_dr(we);
      const float usr = timing.slew_r(u);
      const float wsr = w_sr(we);
      const float csr = (wsr > 0.0f) ? Kokkos::hypot(usr, wsr) : usr;
      if (car > acc.at_r) {
        acc.at_r = car;
        acc.at_wt_r = kWinWire;
        acc.at_wi_r = we;
      }
      if (csr > acc.slew_r) {
        acc.slew_r = csr;
        acc.sl_wt_r = kWinWire;
        acc.sl_wi_r = we;
      }
    }
    const float uaf = timing.at_f(u);
    if (uaf > -kPdValidThreshold) {
      const float caf = uaf + w_df(we);
      const float usf = timing.slew_f(u);
      const float wsf = w_sf(we);
      const float csf = (wsf > 0.0f) ? Kokkos::hypot(usf, wsf) : usf;
      if (caf > acc.at_f) {
        acc.at_f = caf;
        acc.at_wt_f = kWinWire;
        acc.at_wi_f = we;
      }
      if (csf > acc.slew_f) {
        acc.slew_f = csf;
        acc.sl_wt_f = kWinWire;
        acc.sl_wi_f = we;
      }
    }
  }
}

template <typename IntView, typename FloatView>
KOKKOS_INLINE_FUNCTION void evalArcValueAndGrad(
    const int32_t a,
    const float in_sl,
    const float lcap,
    const IntView& a_sidx,
    const IntView& a_tploff,
    const FloatView& a_fd,
    const FloatView& a_fs,
    const IntView& a_ctpls,
    const IntView& cand_off,
    const FloatView& w,
    const TemplateViews<IntView, FloatView>& tpl,
    float& d,
    float& s,
    float& ddds,
    float& dddc,
    float& dsds,
    float& dsdc)
{
  d = 0.0f;
  s = 0.0f;
  ddds = 0.0f;
  dddc = 0.0f;
  dsds = 0.0f;
  dsdc = 0.0f;
  const int32_t sidx = a_sidx(a);
  if (sidx < 0) {
    const int32_t tid = a_tploff(a);
    if (tid >= 0) {
      evalTemplateWithGrad(tpl, tid, in_sl, lcap, d, s, ddds, dddc, dsds, dsdc);
    } else {
      d = a_fd(a);
      s = a_fs(a);
    }
    return;
  }
  const int32_t c0 = cand_off(sidx);
  const int32_t k_cnt = cand_off(sidx + 1) - c0;
  const int32_t toff = a_tploff(a);
  for (int32_t k = 0; k < k_cnt; ++k) {
    const float wk = w(c0 + k);
    if (wk == 0.0f) {
      continue;
    }
    const int32_t tid = a_ctpls(toff + k);
    float dk = a_fd(a);
    float sk = a_fs(a);
    float dds_k = 0.0f;
    float ddc_k = 0.0f;
    float sds_k = 0.0f;
    float sdc_k = 0.0f;
    if (tid >= 0) {
      evalTemplateWithGrad(
          tpl, tid, in_sl, lcap, dk, sk, dds_k, ddc_k, sds_k, sdc_k);
    }
    d += wk * dk;
    s += wk * sk;
    ddds += wk * dds_k;
    dddc += wk * ddc_k;
    dsds += wk * sds_k;
    dsdc += wk * sdc_k;
  }
}

template <typename IntView, typename FloatView, typename U8View>
KOKKOS_INLINE_FUNCTION void accumulateIncomingArcs(
    const int32_t v,
    const IntView& ia_off,
    const IntView& a_from,
    const IntView& a_net,
    const IntView& a_sidx,
    const IntView& a_tploff,
    const U8View& a_frf,
    const U8View& a_trf,
    const FloatView& a_fd,
    const FloatView& a_fs,
    const IntView& a_ctpls,
    const IntView& cand_off,
    const FloatView& w,
    const TimingViews<FloatView>& timing,
    const FloatView& ncap_r,
    const FloatView& ncap_f,
    const TemplateViews<IntView, FloatView>& tpl,
    const ArcCacheViews<FloatView>& cache,
    VertexFwdAccum& acc)
{
  const int32_t a0 = ia_off(v);
  const int32_t a1 = ia_off(v + 1);
  for (int32_t a = a0; a < a1; ++a) {
    const int32_t u = a_from(a);
    const bool from_r = (a_frf(a) == 0);
    const bool to_r = (a_trf(a) == 0);
    const float in_at = from_r ? timing.at_r(u) : timing.at_f(u);
    const float in_sl = from_r ? timing.slew_r(u) : timing.slew_f(u);
    const int32_t net = a_net(a);
    const float lcap = (net >= 0) ? (to_r ? ncap_r(net) : ncap_f(net)) : 0.0f;

    float d = 0.0f;
    float s = 0.0f;
    float ddds = 0.0f;
    float dddc = 0.0f;
    float dsds = 0.0f;
    float dsdc = 0.0f;
    evalArcValueAndGrad(a,
                        in_sl,
                        lcap,
                        a_sidx,
                        a_tploff,
                        a_fd,
                        a_fs,
                        a_ctpls,
                        cand_off,
                        w,
                        tpl,
                        d,
                        s,
                        ddds,
                        dddc,
                        dsds,
                        dsdc);
    cache.in_slew(a) = in_sl;
    cache.load_cap(a) = lcap;
    cache.dd_ds(a) = ddds;
    cache.dd_dc(a) = dddc;
    cache.ds_ds(a) = dsds;
    cache.ds_dc(a) = dsdc;

    if (in_at <= -kPdValidThreshold) {
      continue;
    }
    const float cand_at = in_at + d;
    if (to_r) {
      if (cand_at > acc.at_r) {
        acc.at_r = cand_at;
        acc.at_wt_r = kWinArc;
        acc.at_wi_r = a;
      }
      if (s > acc.slew_r) {
        acc.slew_r = s;
        acc.sl_wt_r = kWinArc;
        acc.sl_wi_r = a;
      }
    } else {
      if (cand_at > acc.at_f) {
        acc.at_f = cand_at;
        acc.at_wt_f = kWinArc;
        acc.at_wi_f = a;
      }
      if (s > acc.slew_f) {
        acc.slew_f = s;
        acc.sl_wt_f = kWinArc;
        acc.sl_wi_f = a;
      }
    }
  }
}

template <typename IntView, typename FloatView, typename U8View>
KOKKOS_INLINE_FUNCTION void accumulateOutgoingWireAdjoints(
    const int32_t u,
    const float usr,
    const float usf,
    const IntView& ow_off,
    const IntView& ow_to,
    const IntView& ow_fwd,
    const FloatView& w_sr,
    const FloatView& w_sf,
    const WinnerViews<IntView, U8View>& win,
    const TimingViews<FloatView>& timing,
    const TimingViews<FloatView>& adj,
    float& gar,
    float& gaf,
    float& gsr,
    float& gsf)
{
  const int32_t w0 = ow_off(u);
  const int32_t w1 = ow_off(u + 1);
  for (int32_t p = w0; p < w1; ++p) {
    const int32_t v = ow_to(p);
    const int32_t we = ow_fwd(p);
    if (win.at_wt_r(v) == kWinWire && win.at_wi_r(v) == we) {
      gar += adj.at_r(v);
    }
    if (win.sl_wt_r(v) == kWinWire && win.sl_wi_r(v) == we) {
      const float wsr = w_sr(we);
      if (wsr > 0.0f) {
        const float vsr = timing.slew_r(v);
        if (vsr > 1.0e-18f) {
          gsr += adj.slew_r(v) * (usr / vsr);
        }
      } else {
        gsr += adj.slew_r(v);
      }
    }
    if (win.at_wt_f(v) == kWinWire && win.at_wi_f(v) == we) {
      gaf += adj.at_f(v);
    }
    if (win.sl_wt_f(v) == kWinWire && win.sl_wi_f(v) == we) {
      const float wsf = w_sf(we);
      if (wsf > 0.0f) {
        const float vsf = timing.slew_f(v);
        if (vsf > 1.0e-18f) {
          gsf += adj.slew_f(v) * (usf / vsf);
        }
      } else {
        gsf += adj.slew_f(v);
      }
    }
  }
}

template <typename IntView, typename FloatView, typename U8View>
KOKKOS_INLINE_FUNCTION void accumulateOutgoingArcAdjoints(
    const int32_t u,
    const IntView& oa_off,
    const IntView& oa_to,
    const IntView& oa_fwd,
    const U8View& a_frf,
    const U8View& a_trf,
    const FloatView& a_ddds,
    const FloatView& a_dsds,
    const WinnerViews<IntView, U8View>& win,
    const TimingViews<FloatView>& adj,
    float& gar,
    float& gaf,
    float& gsr,
    float& gsf)
{
  const int32_t a0 = oa_off(u);
  const int32_t a1 = oa_off(u + 1);
  for (int32_t p = a0; p < a1; ++p) {
    const int32_t v = oa_to(p);
    const int32_t a = oa_fwd(p);
    const bool to_r = (a_trf(a) == 0);
    const bool won_at
        = to_r ? (win.at_wt_r(v) == kWinArc && win.at_wi_r(v) == a)
               : (win.at_wt_f(v) == kWinArc && win.at_wi_f(v) == a);
    const bool won_sl
        = to_r ? (win.sl_wt_r(v) == kWinArc && win.sl_wi_r(v) == a)
               : (win.sl_wt_f(v) == kWinArc && win.sl_wi_f(v) == a);
    const float ga_v = won_at ? (to_r ? adj.at_r(v) : adj.at_f(v)) : 0.0f;
    const float gs_v = won_sl ? (to_r ? adj.slew_r(v) : adj.slew_f(v)) : 0.0f;
    if (a_frf(a) == 0) {
      gar += ga_v;
      gsr += ga_v * a_ddds(a) + gs_v * a_dsds(a);
    } else {
      gaf += ga_v;
      gsf += ga_v * a_ddds(a) + gs_v * a_dsds(a);
    }
  }
}

template <typename IntView, typename FloatView, typename U8View>
KOKKOS_INLINE_FUNCTION void accumulateInstArcGrads(
    const int32_t i,
    const int32_t c0,
    const int32_t k_cnt,
    const IntView& iarc_off,
    const IntView& iarc_idx,
    const IntView& a_to,
    const U8View& a_trf,
    const IntView& a_tploff,
    const IntView& a_ctpls,
    const FloatView& a_fd,
    const FloatView& a_fs,
    const ArcCacheViews<FloatView>& cache,
    const WinnerViews<IntView, U8View>& win,
    const TimingViews<FloatView>& adj,
    const TemplateViews<IntView, FloatView>& tpl,
    const FloatView& grad_w)
{
  for (int32_t p = iarc_off(i); p < iarc_off(i + 1); ++p) {
    const int32_t a = iarc_idx(p);
    const int32_t v = a_to(a);
    const bool to_r = (a_trf(a) == 0);
    const bool won_at
        = to_r ? (win.at_wt_r(v) == kWinArc && win.at_wi_r(v) == a)
               : (win.at_wt_f(v) == kWinArc && win.at_wi_f(v) == a);
    const bool won_sl
        = to_r ? (win.sl_wt_r(v) == kWinArc && win.sl_wi_r(v) == a)
               : (win.sl_wt_f(v) == kWinArc && win.sl_wi_f(v) == a);
    const float ga_v = won_at ? (to_r ? adj.at_r(v) : adj.at_f(v)) : 0.0f;
    const float gs_v = won_sl ? (to_r ? adj.slew_r(v) : adj.slew_f(v)) : 0.0f;
    if (ga_v == 0.0f && gs_v == 0.0f) {
      continue;
    }
    const float in_sl = cache.in_slew(a);
    const float lcap = cache.load_cap(a);
    const int32_t toff = a_tploff(a);
    for (int32_t k = 0; k < k_cnt; ++k) {
      const int32_t tid = a_ctpls(toff + k);
      float dk = a_fd(a);
      float sk = a_fs(a);
      if (tid >= 0) {
        float u1 = 0.0f;
        float u2 = 0.0f;
        float u3 = 0.0f;
        float u4 = 0.0f;
        evalTemplateWithGrad(tpl, tid, in_sl, lcap, dk, sk, u1, u2, u3, u4);
      }
      grad_w(c0 + k) += ga_v * dk + gs_v * sk;
    }
  }
}

template <typename ExecSpace>
struct KokkosPrimalDualState
{
  using MemSpace = typename ExecSpace::memory_space;
  using IntView = Kokkos::View<int32_t*, MemSpace>;
  using FloatView = Kokkos::View<float*, MemSpace>;
  using U8View = Kokkos::View<uint8_t*, MemSpace>;

  int num_vertices = 0;
  int num_nets = 0;
  int num_levels = 0;
  int num_sizable = 0;
  int num_drv_checks = 0;
  int total_cands = 0;
  int num_arcs = 0;
  int num_endpoints = 0;
  float clock_period_sec = 1.0e-9f;
  float fixed_leakage = 0.0f;
  std::vector<int32_t> h_level_vertex_off;

  TemplateViews<IntView, FloatView> d_tpl;
  IntView d_inst_cand_off;
  IntView d_inst_init_k;
  FloatView d_cand_leakage;
  FloatView d_cand_area;

  FloatView d_seed_at_r;
  FloatView d_seed_at_f;
  FloatView d_seed_slew_r;
  FloatView d_seed_slew_f;
  FloatView d_seed_rat_r;
  FloatView d_seed_rat_f;
  FloatView d_vertex_max_slew;
  IntView d_endpoints;

  FloatView d_net_wire_cap_r;
  FloatView d_net_wire_cap_f;
  IntView d_net_sink_off;
  IntView d_net_sink_vertex;
  FloatView d_vertex_pin_cap_r;
  FloatView d_vertex_pin_cap_f;
  IntView d_vertex_sizable_inst;
  IntView d_vertex_sink_cap_off;
  FloatView d_sink_cand_cap_r;
  FloatView d_sink_cand_cap_f;

  IntView d_drv_sidx;
  IntView d_drv_net;
  IntView d_drv_maxcap_off;
  FloatView d_drv_cand_maxcap;
  IntView d_net_drv_chk_off;
  IntView d_net_drv_chk_idx;

  IntView d_level_vertices;
  IntView d_v_in_wire_off;
  IntView d_wire_from;
  FloatView d_wire_delay_r;
  FloatView d_wire_delay_f;
  FloatView d_wire_slew_r;
  FloatView d_wire_slew_f;
  IntView d_v_out_wire_off;
  IntView d_out_wire_to;
  IntView d_out_wire_fwd_idx;

  IntView d_v_in_arc_off;
  IntView d_arc_from;
  IntView d_arc_to;
  IntView d_arc_out_net;
  IntView d_arc_sizable_inst;
  IntView d_arc_tpl_off;
  U8View d_arc_from_rf;
  U8View d_arc_to_rf;
  FloatView d_arc_fixed_delay;
  FloatView d_arc_fixed_slew;
  IntView d_arc_cand_tpl_ids;

  IntView d_v_out_arc_off;
  IntView d_out_arc_to;
  IntView d_out_arc_fwd_idx;
  IntView d_net_drv_arc_off;
  IntView d_net_drv_arc_idx;

  IntView d_inst_arc_off;
  IntView d_inst_arc_idx;
  IntView d_inst_sink_off;
  IntView d_inst_sink_vertex;
  IntView d_inst_sink_net;
  IntView d_inst_drv_off;
  IntView d_inst_drv_idx;

  // Optimization & forward/adjoint working buffers
  FloatView d_logits;
  FloatView d_w;
  FloatView d_grad_w;
  FloatView d_grad_logits;
  FloatView d_adam_m;
  FloatView d_adam_v;
  IntView d_k_cur;

  FloatView d_net_cap_r;
  FloatView d_net_cap_f;
  FloatView d_at_r;
  FloatView d_at_f;
  FloatView d_slew_r;
  FloatView d_slew_f;
  U8View d_at_wt_r;
  U8View d_at_wt_f;
  IntView d_at_wi_r;
  IntView d_at_wi_f;
  U8View d_sl_wt_r;
  U8View d_sl_wt_f;
  IntView d_sl_wi_r;
  IntView d_sl_wi_f;

  FloatView d_arc_in_slew;
  FloatView d_arc_load_cap;
  FloatView d_arc_dd_ds;
  FloatView d_arc_dd_dc;
  FloatView d_arc_ds_ds;
  FloatView d_arc_ds_dc;

  FloatView d_mu_cap;
  FloatView d_mu_slew;
  FloatView d_v_cap;
  U8View d_drv_cap_rf_win;
  FloatView d_v_slew_r;
  FloatView d_v_slew_f;

  FloatView d_adj_at_r;
  FloatView d_adj_at_f;
  FloatView d_adj_slew_r;
  FloatView d_adj_slew_f;
  FloatView d_adj_cap_r;
  FloatView d_adj_cap_f;

  TimingViews<FloatView> timingViews() const
  {
    return {d_at_r, d_at_f, d_slew_r, d_slew_f};
  }
  TimingViews<FloatView> adjointViews() const
  {
    return {d_adj_at_r, d_adj_at_f, d_adj_slew_r, d_adj_slew_f};
  }
  WinnerViews<IntView, U8View> winnerViews() const
  {
    return {d_at_wt_r,
            d_at_wt_f,
            d_at_wi_r,
            d_at_wi_f,
            d_sl_wt_r,
            d_sl_wt_f,
            d_sl_wi_r,
            d_sl_wi_f};
  }
  ArcCacheViews<FloatView> arcCacheViews() const
  {
    return {d_arc_in_slew,
            d_arc_load_cap,
            d_arc_dd_ds,
            d_arc_dd_dc,
            d_arc_ds_ds,
            d_arc_ds_dc};
  }

  void upload(const PrimalDualGraphData& host);
  void uploadTemplates(const PrimalDualTemplateData& t);
  void uploadCandidateAndSeedViews(const PrimalDualGraphData& host);
  void uploadNetAndEdgeViews(const PrimalDualGraphData& host);
  void allocateWorkBuffers();

  void initLogitsAndDuals();
  void computeSoftmaxWeights(float tau);
  void setOneHotFromK(const IntView& k_view);
  void argmaxLogitsToK(IntView& k_out);

  void computeNetLoadCaps();
  void runForwardLevel(int lvl);
  void runForwardPass();

  LossAccum computeEndpointTiming(float margin);
  ScalarAccum accumPowerAndCap();
  ScalarAccum accumCapErc(const PrimalDualConfig& cfg);
  ScalarAccum accumSlewErc(const PrimalDualConfig& cfg);
  PrimalDualMetrics evaluateCurrentWeights(const PrimalDualConfig& cfg,
                                           const RefScales& scales,
                                           float beta_prox,
                                           LossAccum* out_ep = nullptr);

  void seedVertexAdjoints(const PrimalDualConfig& cfg,
                          const RefScales& scales,
                          const LossAccum& ep);
  void runBackwardLevel(int lvl);
  void propagateReverseLevels();
  void accumulateNetCapAdjoints(const PrimalDualConfig& cfg,
                                const RefScales& scales);
  void accumulateInstanceWeightGrads(const PrimalDualConfig& cfg,
                                     const RefScales& scales,
                                     float beta_prox);
  void runBackwardAdjoint(const PrimalDualConfig& cfg,
                          const RefScales& scales,
                          const LossAccum& ep,
                          float beta_prox);

  void computeLogitGradsFromWeightGrads(float tau);
  void applyAdamStep(float lr, int step_1based);
  void updateDualMultipliers(float dual_lr, float dual_max);
};

// === Out-of-line template member definitions =================================

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::upload(const PrimalDualGraphData& host)
{
  num_vertices = host.num_vertices;
  num_nets = host.num_nets;
  num_levels = host.num_levels;
  num_sizable = host.num_sizable;
  num_drv_checks = host.num_drv_checks;
  total_cands = static_cast<int>(host.cand_leakage.size());
  num_arcs = static_cast<int>(host.arc_from_vertex.size());
  num_endpoints = static_cast<int>(host.endpoint_vertices.size());
  clock_period_sec = host.clock_period_sec;
  fixed_leakage = host.fixed_leakage;
  h_level_vertex_off = host.level_vertex_off;

  uploadTemplates(host.templates);
  uploadCandidateAndSeedViews(host);
  uploadNetAndEdgeViews(host);
  allocateWorkBuffers();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::uploadTemplates(
    const PrimalDualTemplateData& t)
{
  d_tpl.n_slew = toDeviceView<MemSpace>("pd_tpl_ns", t.n_slew);
  d_tpl.n_cap = toDeviceView<MemSpace>("pd_tpl_nc", t.n_cap);
  d_tpl.slew_off = toDeviceView<MemSpace>("pd_tpl_soff", t.slew_axis_off);
  d_tpl.cap_off = toDeviceView<MemSpace>("pd_tpl_coff", t.cap_axis_off);
  d_tpl.tab_off = toDeviceView<MemSpace>("pd_tpl_toff", t.table_off);
  d_tpl.slew_axes = toDeviceView<MemSpace>("pd_tpl_saxes", t.slew_axes);
  d_tpl.cap_axes = toDeviceView<MemSpace>("pd_tpl_caxes", t.cap_axes);
  d_tpl.delay_tables = toDeviceView<MemSpace>("pd_tpl_dtbl", t.delay_tables);
  d_tpl.slew_tables = toDeviceView<MemSpace>("pd_tpl_stbl", t.slew_tables);
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::uploadCandidateAndSeedViews(
    const PrimalDualGraphData& host)
{
  d_inst_cand_off = toDeviceView<MemSpace>("pd_cand_off", host.inst_cand_off);
  d_inst_init_k = toDeviceView<MemSpace>("pd_init_k", host.inst_init_k);
  d_cand_leakage = toDeviceView<MemSpace>("pd_cand_leak", host.cand_leakage);
  d_cand_area = toDeviceView<MemSpace>("pd_cand_area", host.cand_area);

  d_seed_at_r = toDeviceView<MemSpace>("pd_seed_at_r", host.seed_at_r);
  d_seed_at_f = toDeviceView<MemSpace>("pd_seed_at_f", host.seed_at_f);
  d_seed_slew_r = toDeviceView<MemSpace>("pd_seed_sr", host.seed_slew_r);
  d_seed_slew_f = toDeviceView<MemSpace>("pd_seed_sf", host.seed_slew_f);
  d_seed_rat_r = toDeviceView<MemSpace>("pd_seed_rat_r", host.seed_rat_r);
  d_seed_rat_f = toDeviceView<MemSpace>("pd_seed_rat_f", host.seed_rat_f);
  d_vertex_max_slew
      = toDeviceView<MemSpace>("pd_max_slew", host.vertex_max_slew);
  d_endpoints = toDeviceView<MemSpace>("pd_endpoints", host.endpoint_vertices);

  d_net_wire_cap_r = toDeviceView<MemSpace>("pd_wcap_r", host.net_wire_cap_r);
  d_net_wire_cap_f = toDeviceView<MemSpace>("pd_wcap_f", host.net_wire_cap_f);
  d_net_sink_off = toDeviceView<MemSpace>("pd_nsink_off", host.net_sink_off);
  d_net_sink_vertex
      = toDeviceView<MemSpace>("pd_nsink_v", host.net_sink_vertex);
  d_vertex_pin_cap_r
      = toDeviceView<MemSpace>("pd_pcap_r", host.vertex_pin_cap_r);
  d_vertex_pin_cap_f
      = toDeviceView<MemSpace>("pd_pcap_f", host.vertex_pin_cap_f);
  d_vertex_sizable_inst
      = toDeviceView<MemSpace>("pd_v_sidx", host.vertex_sizable_inst);
  d_vertex_sink_cap_off
      = toDeviceView<MemSpace>("pd_v_scoff", host.vertex_sink_cap_off);
  d_sink_cand_cap_r = toDeviceView<MemSpace>("pd_scap_r", host.sink_cand_cap_r);
  d_sink_cand_cap_f = toDeviceView<MemSpace>("pd_scap_f", host.sink_cand_cap_f);

  d_drv_sidx = toDeviceView<MemSpace>("pd_drv_sidx", host.drv_sidx);
  d_drv_net = toDeviceView<MemSpace>("pd_drv_net", host.drv_net);
  d_drv_maxcap_off
      = toDeviceView<MemSpace>("pd_drv_mcoff", host.drv_maxcap_off);
  d_drv_cand_maxcap
      = toDeviceView<MemSpace>("pd_drv_mcap", host.drv_cand_maxcap);

  std::vector<std::vector<int32_t>> net_chks(num_nets);
  for (int32_t d = 0; d < num_drv_checks; ++d) {
    const int32_t n = host.drv_net[d];
    if (n >= 0 && n < num_nets) {
      net_chks[n].push_back(d);
    }
  }
  std::vector<int32_t> chk_off;
  std::vector<int32_t> chk_idx;
  chk_off.reserve(num_nets + 1);
  chk_off.push_back(0);
  for (int32_t n = 0; n < num_nets; ++n) {
    chk_idx.insert(chk_idx.end(), net_chks[n].begin(), net_chks[n].end());
    chk_off.push_back(static_cast<int32_t>(chk_idx.size()));
  }
  d_net_drv_chk_off = toDeviceView<MemSpace>("pd_nchk_off", chk_off);
  d_net_drv_chk_idx = toDeviceView<MemSpace>("pd_nchk_idx", chk_idx);
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::uploadNetAndEdgeViews(
    const PrimalDualGraphData& host)
{
  d_level_vertices = toDeviceView<MemSpace>("pd_lvl_v", host.level_vertices);
  d_v_in_wire_off = toDeviceView<MemSpace>("pd_iw_off", host.v_in_wire_off);
  d_wire_from = toDeviceView<MemSpace>("pd_w_from", host.wire_from_vertex);
  d_wire_delay_r = toDeviceView<MemSpace>("pd_w_dr", host.wire_delay_r);
  d_wire_delay_f = toDeviceView<MemSpace>("pd_w_df", host.wire_delay_f);
  d_wire_slew_r = toDeviceView<MemSpace>("pd_w_sr", host.wire_slew_r);
  d_wire_slew_f = toDeviceView<MemSpace>("pd_w_sf", host.wire_slew_f);
  d_v_out_wire_off = toDeviceView<MemSpace>("pd_ow_off", host.v_out_wire_off);
  d_out_wire_to = toDeviceView<MemSpace>("pd_ow_to", host.out_wire_to_vertex);
  d_out_wire_fwd_idx
      = toDeviceView<MemSpace>("pd_ow_fwd", host.out_wire_fwd_idx);

  d_v_in_arc_off = toDeviceView<MemSpace>("pd_ia_off", host.v_in_arc_off);
  d_arc_from = toDeviceView<MemSpace>("pd_a_from", host.arc_from_vertex);
  d_arc_to = toDeviceView<MemSpace>("pd_a_to", host.arc_to_vertex);
  d_arc_out_net = toDeviceView<MemSpace>("pd_a_net", host.arc_out_net);
  d_arc_sizable_inst
      = toDeviceView<MemSpace>("pd_a_sidx", host.arc_sizable_inst);
  d_arc_tpl_off = toDeviceView<MemSpace>("pd_a_tploff", host.arc_tpl_off);
  d_arc_from_rf = toDeviceView<MemSpace>("pd_a_frf", host.arc_from_rf);
  d_arc_to_rf = toDeviceView<MemSpace>("pd_a_trf", host.arc_to_rf);
  d_arc_fixed_delay = toDeviceView<MemSpace>("pd_a_fd", host.arc_fixed_delay);
  d_arc_fixed_slew = toDeviceView<MemSpace>("pd_a_fs", host.arc_fixed_slew);
  d_arc_cand_tpl_ids
      = toDeviceView<MemSpace>("pd_a_ctpls", host.arc_cand_tpl_ids);

  d_v_out_arc_off = toDeviceView<MemSpace>("pd_oa_off", host.v_out_arc_off);
  d_out_arc_to = toDeviceView<MemSpace>("pd_oa_to", host.out_arc_to_vertex);
  d_out_arc_fwd_idx = toDeviceView<MemSpace>("pd_oa_fwd", host.out_arc_fwd_idx);
  d_net_drv_arc_off
      = toDeviceView<MemSpace>("pd_nda_off", host.net_drv_arc_off);
  d_net_drv_arc_idx
      = toDeviceView<MemSpace>("pd_nda_idx", host.net_drv_arc_idx);

  d_inst_arc_off = toDeviceView<MemSpace>("pd_iarc_off", host.inst_arc_off);
  d_inst_arc_idx = toDeviceView<MemSpace>("pd_iarc_idx", host.inst_arc_idx);
  d_inst_sink_off = toDeviceView<MemSpace>("pd_isink_off", host.inst_sink_off);
  d_inst_sink_vertex
      = toDeviceView<MemSpace>("pd_isink_v", host.inst_sink_vertex);
  d_inst_sink_net = toDeviceView<MemSpace>("pd_isink_net", host.inst_sink_net);
  d_inst_drv_off = toDeviceView<MemSpace>("pd_idrv_off", host.inst_drv_off);
  d_inst_drv_idx = toDeviceView<MemSpace>("pd_idrv_idx", host.inst_drv_idx);
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::allocateWorkBuffers()
{
  d_logits = FloatView("pd_logits", total_cands);
  d_w = FloatView("pd_w", total_cands);
  d_grad_w = FloatView("pd_grad_w", total_cands);
  d_grad_logits = FloatView("pd_grad_logits", total_cands);
  d_adam_m = FloatView("pd_adam_m", total_cands);
  d_adam_v = FloatView("pd_adam_v", total_cands);
  d_k_cur = IntView("pd_k_cur", num_sizable);

  d_net_cap_r = FloatView("pd_ncap_r", num_nets);
  d_net_cap_f = FloatView("pd_ncap_f", num_nets);
  d_at_r = FloatView("pd_at_r", num_vertices);
  d_at_f = FloatView("pd_at_f", num_vertices);
  d_slew_r = FloatView("pd_slew_r", num_vertices);
  d_slew_f = FloatView("pd_slew_f", num_vertices);
  d_at_wt_r = U8View("pd_at_wt_r", num_vertices);
  d_at_wt_f = U8View("pd_at_wt_f", num_vertices);
  d_at_wi_r = IntView("pd_at_wi_r", num_vertices);
  d_at_wi_f = IntView("pd_at_wi_f", num_vertices);
  d_sl_wt_r = U8View("pd_sl_wt_r", num_vertices);
  d_sl_wt_f = U8View("pd_sl_wt_f", num_vertices);
  d_sl_wi_r = IntView("pd_sl_wi_r", num_vertices);
  d_sl_wi_f = IntView("pd_sl_wi_f", num_vertices);

  d_arc_in_slew = FloatView("pd_a_ins", num_arcs);
  d_arc_load_cap = FloatView("pd_a_lcap", num_arcs);
  d_arc_dd_ds = FloatView("pd_a_ddds", num_arcs);
  d_arc_dd_dc = FloatView("pd_a_dddc", num_arcs);
  d_arc_ds_ds = FloatView("pd_a_dsds", num_arcs);
  d_arc_ds_dc = FloatView("pd_a_dsdc", num_arcs);

  d_mu_cap = FloatView("pd_mu_cap", num_drv_checks);
  d_mu_slew = FloatView("pd_mu_slew", num_vertices);
  d_v_cap = FloatView("pd_v_cap", num_drv_checks);
  d_drv_cap_rf_win = U8View("pd_drv_rfw", num_drv_checks);
  d_v_slew_r = FloatView("pd_v_sr", num_vertices);
  d_v_slew_f = FloatView("pd_v_sf", num_vertices);

  d_adj_at_r = FloatView("pd_adj_atr", num_vertices);
  d_adj_at_f = FloatView("pd_adj_atf", num_vertices);
  d_adj_slew_r = FloatView("pd_adj_sr", num_vertices);
  d_adj_slew_f = FloatView("pd_adj_sf", num_vertices);
  d_adj_cap_r = FloatView("pd_adj_cr", num_nets);
  d_adj_cap_f = FloatView("pd_adj_cf", num_nets);
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::initLogitsAndDuals()
{
  const auto cand_off = d_inst_cand_off;
  const auto init_k = d_inst_init_k;
  const auto leak = d_cand_leakage;
  auto logits = d_logits;
  auto adam_m = d_adam_m;
  auto adam_v = d_adam_v;

  Kokkos::parallel_for(
      "pd_init_logits",
      Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
      KOKKOS_LAMBDA(const int32_t i) {
        const int32_t c0 = cand_off(i);
        const int32_t c1 = cand_off(i + 1);
        float min_l = kPdTimerInf;
        for (int32_t c = c0; c < c1; ++c) {
          const float lv = Kokkos::fmax(leak(c), 1.0e-15f);
          if (lv < min_l) {
            min_l = lv;
          }
        }
        const int32_t k0 = init_k(i);
        for (int32_t c = c0; c < c1; ++c) {
          const float lv = Kokkos::fmax(leak(c), 1.0e-15f);
          const float pen = Kokkos::log10(Kokkos::fmax(lv / min_l, 1.0f));
          float val = -kInitLeakLogPenalty * pen;
          if ((c - c0) == k0) {
            val += kInitCurrentCellBias;
          }
          logits(c) = val;
          adam_m(c) = 0.0f;
          adam_v(c) = 0.0f;
        }
      });
  Kokkos::deep_copy(ExecSpace(), d_mu_cap, 0.0f);
  Kokkos::deep_copy(ExecSpace(), d_mu_slew, 0.0f);
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::computeSoftmaxWeights(const float tau)
{
  const auto cand_off = d_inst_cand_off;
  const auto logits = d_logits;
  auto w = d_w;
  const float inv_tau = 1.0f / Kokkos::fmax(tau, 1.0e-4f);

  Kokkos::parallel_for(
      "pd_softmax",
      Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
      KOKKOS_LAMBDA(const int32_t i) {
        const int32_t c0 = cand_off(i);
        const int32_t c1 = cand_off(i + 1);
        float max_z = -kPdTimerInf;
        for (int32_t c = c0; c < c1; ++c) {
          const float z = logits(c) * inv_tau;
          if (z > max_z) {
            max_z = z;
          }
        }
        float sum_e = 0.0f;
        for (int32_t c = c0; c < c1; ++c) {
          const float e = Kokkos::exp(logits(c) * inv_tau - max_z);
          w(c) = e;
          sum_e += e;
        }
        const float inv_s = 1.0f / Kokkos::fmax(sum_e, 1.0e-30f);
        for (int32_t c = c0; c < c1; ++c) {
          w(c) *= inv_s;
        }
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::setOneHotFromK(const IntView& k_view)
{
  const auto cand_off = d_inst_cand_off;
  auto w = d_w;
  Kokkos::parallel_for(
      "pd_onehot",
      Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
      KOKKOS_LAMBDA(const int32_t i) {
        const int32_t c0 = cand_off(i);
        const int32_t c1 = cand_off(i + 1);
        const int32_t k = k_view(i);
        for (int32_t c = c0; c < c1; ++c) {
          w(c) = ((c - c0) == k) ? 1.0f : 0.0f;
        }
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::argmaxLogitsToK(IntView& k_out)
{
  const auto cand_off = d_inst_cand_off;
  const auto logits = d_logits;
  Kokkos::parallel_for(
      "pd_argmax",
      Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
      KOKKOS_LAMBDA(const int32_t i) {
        const int32_t c0 = cand_off(i);
        const int32_t c1 = cand_off(i + 1);
        int32_t best_k = 0;
        float best_val = -kPdTimerInf;
        for (int32_t c = c0; c < c1; ++c) {
          if (logits(c) > best_val) {
            best_val = logits(c);
            best_k = c - c0;
          }
        }
        k_out(i) = best_k;
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::computeNetLoadCaps()
{
  const auto wire_r = d_net_wire_cap_r;
  const auto wire_f = d_net_wire_cap_f;
  const auto sink_off = d_net_sink_off;
  const auto sink_v = d_net_sink_vertex;
  const auto pin_r = d_vertex_pin_cap_r;
  const auto pin_f = d_vertex_pin_cap_f;
  const auto v_sidx = d_vertex_sizable_inst;
  const auto v_scoff = d_vertex_sink_cap_off;
  const auto cand_off = d_inst_cand_off;
  const auto scap_r = d_sink_cand_cap_r;
  const auto scap_f = d_sink_cand_cap_f;
  const auto w = d_w;
  auto cap_r = d_net_cap_r;
  auto cap_f = d_net_cap_f;

  Kokkos::parallel_for(
      "pd_net_caps",
      Kokkos::RangePolicy<ExecSpace>(0, num_nets),
      KOKKOS_LAMBDA(const int32_t n) {
        float cr = wire_r(n);
        float cf = wire_f(n);
        const int32_t p0 = sink_off(n);
        const int32_t p1 = sink_off(n + 1);
        for (int32_t p = p0; p < p1; ++p) {
          const int32_t v = sink_v(p);
          const int32_t sidx = v_sidx(v);
          const int32_t scoff = v_scoff(v);
          if (sidx >= 0 && scoff >= 0) {
            const int32_t c0 = cand_off(sidx);
            const int32_t k_cnt = cand_off(sidx + 1) - c0;
            for (int32_t k = 0; k < k_cnt; ++k) {
              const float wk = w(c0 + k);
              cr += wk * scap_r(scoff + k);
              cf += wk * scap_f(scoff + k);
            }
          } else {
            cr += pin_r(v);
            cf += pin_f(v);
          }
        }
        cap_r(n) = cr;
        cap_f(n) = cf;
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::runForwardLevel(const int lvl)
{
  const int32_t lb = h_level_vertex_off[lvl];
  const int32_t le = h_level_vertex_off[lvl + 1];
  if (le <= lb) {
    return;
  }
  const auto lvl_v = d_level_vertices;
  const auto seed_ar = d_seed_at_r;
  const auto seed_af = d_seed_at_f;
  const auto seed_sr = d_seed_slew_r;
  const auto seed_sf = d_seed_slew_f;
  const auto iw_off = d_v_in_wire_off;
  const auto w_from = d_wire_from;
  const auto w_dr = d_wire_delay_r;
  const auto w_df = d_wire_delay_f;
  const auto w_sr = d_wire_slew_r;
  const auto w_sf = d_wire_slew_f;
  const auto ia_off = d_v_in_arc_off;
  const auto a_from = d_arc_from;
  const auto a_net = d_arc_out_net;
  const auto a_sidx = d_arc_sizable_inst;
  const auto a_tploff = d_arc_tpl_off;
  const auto a_frf = d_arc_from_rf;
  const auto a_trf = d_arc_to_rf;
  const auto a_fd = d_arc_fixed_delay;
  const auto a_fs = d_arc_fixed_slew;
  const auto a_ctpls = d_arc_cand_tpl_ids;
  const auto cand_off = d_inst_cand_off;
  const auto w = d_w;
  const auto ncap_r = d_net_cap_r;
  const auto ncap_f = d_net_cap_f;
  const auto tpl = d_tpl;
  const auto timing = timingViews();
  const auto win = winnerViews();
  const auto cache = arcCacheViews();

  Kokkos::parallel_for(
      "pd_fwd_level",
      Kokkos::RangePolicy<ExecSpace>(0, le - lb),
      KOKKOS_LAMBDA(const int32_t idx) {
        const int32_t v = lvl_v(lb + idx);
        VertexFwdAccum acc;
        acc.at_r = seed_ar(v);
        acc.at_f = seed_af(v);
        acc.slew_r = seed_sr(v);
        acc.slew_f = seed_sf(v);

        accumulateIncomingWires(
            v, iw_off, w_from, w_dr, w_df, w_sr, w_sf, timing, acc);
        accumulateIncomingArcs(v,
                               ia_off,
                               a_from,
                               a_net,
                               a_sidx,
                               a_tploff,
                               a_frf,
                               a_trf,
                               a_fd,
                               a_fs,
                               a_ctpls,
                               cand_off,
                               w,
                               timing,
                               ncap_r,
                               ncap_f,
                               tpl,
                               cache,
                               acc);

        timing.at_r(v) = acc.at_r;
        timing.at_f(v) = acc.at_f;
        timing.slew_r(v) = acc.slew_r;
        timing.slew_f(v) = acc.slew_f;
        win.at_wt_r(v) = acc.at_wt_r;
        win.at_wt_f(v) = acc.at_wt_f;
        win.at_wi_r(v) = acc.at_wi_r;
        win.at_wi_f(v) = acc.at_wi_f;
        win.sl_wt_r(v) = acc.sl_wt_r;
        win.sl_wt_f(v) = acc.sl_wt_f;
        win.sl_wi_r(v) = acc.sl_wi_r;
        win.sl_wi_f(v) = acc.sl_wi_f;
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::runForwardPass()
{
  computeNetLoadCaps();
  for (int lvl = 0; lvl < num_levels; ++lvl) {
    runForwardLevel(lvl);
  }
}

template <typename ExecSpace>
LossAccum KokkosPrimalDualState<ExecSpace>::computeEndpointTiming(
    const float margin)
{
  LossAccum res;
  if (num_endpoints == 0) {
    res.wns = 0.0f;
    return res;
  }
  const auto eps = d_endpoints;
  const auto at_r = d_at_r;
  const auto at_f = d_at_f;
  const auto rat_r = d_seed_rat_r;
  const auto rat_f = d_seed_rat_f;

  Kokkos::parallel_reduce(
      "pd_ep_timing",
      Kokkos::RangePolicy<ExecSpace>(0, num_endpoints),
      KOKKOS_LAMBDA(const int32_t i, LossAccum& acc) {
        const int32_t v = eps(i);
        float ep_min = kPdTimerInf;
        uint8_t ep_rf = 0;
        if (at_r(v) > -kPdValidThreshold && rat_r(v) < kPdValidThreshold) {
          const float sl = (rat_r(v) - margin) - at_r(v);
          ep_min = sl;
          ep_rf = 0;
        }
        if (at_f(v) > -kPdValidThreshold && rat_f(v) < kPdValidThreshold) {
          const float sl = (rat_f(v) - margin) - at_f(v);
          if (sl < ep_min) {
            ep_min = sl;
            ep_rf = 1;
          }
        }
        if (ep_min >= kPdValidThreshold) {
          return;
        }
        if (ep_min < 0.0f) {
          acc.tns += ep_min;
          acc.violating_endpoints += 1;
        }
        if (ep_min < acc.wns
            || (ep_min == acc.wns
                && (acc.worst_ep_v < 0 || v < acc.worst_ep_v
                    || (v == acc.worst_ep_v && ep_rf < acc.worst_ep_rf)))) {
          acc.wns = ep_min;
          acc.worst_ep_v = v;
          acc.worst_ep_rf = ep_rf;
        }
      },
      res);
  ExecSpace().fence();
  if (res.wns >= kPdValidThreshold) {
    res.wns = 0.0f;
  }
  return res;
}

template <typename ExecSpace>
ScalarAccum KokkosPrimalDualState<ExecSpace>::accumPowerAndCap()
{
  ScalarAccum total;
  if (num_sizable > 0) {
    const auto cand_off = d_inst_cand_off;
    const auto leak = d_cand_leakage;
    const auto w = d_w;
    ScalarAccum acc_i;
    Kokkos::parallel_reduce(
        "pd_power_prox",
        Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
        KOKKOS_LAMBDA(const int32_t i, ScalarAccum& a) {
          const int32_t c0 = cand_off(i);
          const int32_t c1 = cand_off(i + 1);
          for (int32_t c = c0; c < c1; ++c) {
            const float wc = w(c);
            a.total_leakage += static_cast<double>(wc) * leak(c);
            a.prox_sum_w2 += static_cast<double>(wc) * wc;
          }
        },
        acc_i);
    total += acc_i;
  }
  total.total_leakage += fixed_leakage;

  if (num_nets > 0) {
    const auto cap_r = d_net_cap_r;
    const auto cap_f = d_net_cap_f;
    double cap_sum = 0.0;
    Kokkos::parallel_reduce(
        "pd_total_cap",
        Kokkos::RangePolicy<ExecSpace>(0, num_nets),
        KOKKOS_LAMBDA(const int32_t n, double& s) {
          s += 0.5 * (static_cast<double>(cap_r(n)) + cap_f(n));
        },
        cap_sum);
    total.total_cap = cap_sum;
  }
  return total;
}

template <typename ExecSpace>
ScalarAccum KokkosPrimalDualState<ExecSpace>::accumCapErc(
    const PrimalDualConfig& cfg)
{
  ScalarAccum acc_c;
  if (num_drv_checks == 0) {
    return acc_c;
  }
  const auto d_s = d_drv_sidx;
  const auto d_n = d_drv_net;
  const auto d_moff = d_drv_maxcap_off;
  const auto d_mcap = d_drv_cand_maxcap;
  const auto cand_off = d_inst_cand_off;
  const auto w = d_w;
  const auto ncap_r = d_net_cap_r;
  const auto ncap_f = d_net_cap_f;
  const auto mu_c = d_mu_cap;
  auto v_c = d_v_cap;
  auto rf_win = d_drv_cap_rf_win;
  const float guard = cfg.cap_guard;
  const float rho = cfg.rho_cap;
  Kokkos::parallel_reduce(
      "pd_erc_cap",
      Kokkos::RangePolicy<ExecSpace>(0, num_drv_checks),
      KOKKOS_LAMBDA(const int32_t d, ScalarAccum& a) {
        const int32_t sidx = d_s(d);
        const int32_t n = d_n(d);
        const int32_t moff = d_moff(d);
        float max_c = 0.0f;
        if (sidx >= 0) {
          const int32_t c0 = cand_off(sidx);
          const int32_t k_cnt = cand_off(sidx + 1) - c0;
          for (int32_t k = 0; k < k_cnt; ++k) {
            max_c += w(c0 + k) * d_mcap(moff + k);
          }
        } else {
          max_c = d_mcap(moff);
        }
        const float cr = ncap_r(n);
        const float cf = ncap_f(n);
        const uint8_t win_rf = (cr >= cf) ? 0 : 1;
        rf_win(d) = win_rf;
        const float c_obs = (win_rf == 0) ? cr : cf;
        if (max_c > 0.0f && c_obs > max_c) {
          a.cap_violation += (c_obs - max_c);
        }
        const float excess
            = (max_c > 0.0f) ? Kokkos::fmax(0.0f, c_obs - guard * max_c) : 0.0f;
        const float vn = excess / kCapNormFarad;
        v_c(d) = vn;
        if (vn > 0.0f) {
          a.erc_loss += static_cast<double>(mu_c(d)) * vn
                        + 0.5 * static_cast<double>(rho) * vn * vn;
        }
      },
      acc_c);
  return acc_c;
}

template <typename ExecSpace>
ScalarAccum KokkosPrimalDualState<ExecSpace>::accumSlewErc(
    const PrimalDualConfig& cfg)
{
  ScalarAccum acc_s;
  if (num_vertices == 0) {
    return acc_s;
  }
  const auto sl_r = d_slew_r;
  const auto sl_f = d_slew_f;
  const auto max_sl = d_vertex_max_slew;
  const auto mu_s = d_mu_slew;
  auto v_sr = d_v_slew_r;
  auto v_sf = d_v_slew_f;
  const float guard = cfg.slew_guard;
  const float rho = cfg.rho_slew;
  Kokkos::parallel_reduce(
      "pd_erc_slew",
      Kokkos::RangePolicy<ExecSpace>(0, num_vertices),
      KOKKOS_LAMBDA(const int32_t v, ScalarAccum& a) {
        const float lim = max_sl(v);
        if (lim <= 0.0f) {
          v_sr(v) = 0.0f;
          v_sf(v) = 0.0f;
          return;
        }
        const float sr = sl_r(v);
        const float sf = sl_f(v);
        const float smax = Kokkos::fmax(sr, sf);
        if (smax > lim) {
          a.slew_violation += (smax - lim);
        }
        const float vr = Kokkos::fmax(0.0f, sr - guard * lim) / kSlewNormSec;
        const float vf = Kokkos::fmax(0.0f, sf - guard * lim) / kSlewNormSec;
        v_sr(v) = vr;
        v_sf(v) = vf;
        const double mu = mu_s(v);
        if (vr > 0.0f) {
          a.erc_loss += mu * vr + 0.5 * static_cast<double>(rho) * vr * vr;
        }
        if (vf > 0.0f) {
          a.erc_loss += mu * vf + 0.5 * static_cast<double>(rho) * vf * vf;
        }
      },
      acc_s);
  return acc_s;
}

template <typename ExecSpace>
PrimalDualMetrics KokkosPrimalDualState<ExecSpace>::evaluateCurrentWeights(
    const PrimalDualConfig& cfg,
    const RefScales& scales,
    const float beta_prox,
    LossAccum* out_ep)
{
  runForwardPass();
  const LossAccum ep = computeEndpointTiming(cfg.setup_slack_margin);
  ScalarAccum sp = accumPowerAndCap();
  sp += accumCapErc(cfg);
  sp += accumSlewErc(cfg);
  ExecSpace().fence();
  if (out_ep != nullptr) {
    *out_ep = ep;
  }

  PrimalDualMetrics m;
  m.wns = ep.wns;
  m.tns = static_cast<float>(ep.tns);
  m.violating_endpoints = ep.violating_endpoints;
  m.total_leakage = static_cast<float>(sp.total_leakage);
  m.total_cap = static_cast<float>(sp.total_cap);
  m.cap_violation = static_cast<float>(sp.cap_violation);
  m.slew_violation = static_cast<float>(sp.slew_violation);

  const double tns_loss = cfg.w_tns * (-ep.tns) / scales.tns_scale;
  const double wns_loss = cfg.w_wns * std::max(0.0f, -ep.wns) / scales.t_clk;
  const double leak_loss = cfg.w_leak * sp.total_leakage / scales.ref_leak;
  const double cap_loss = cfg.w_dyn_cap * sp.total_cap / scales.ref_cap;
  const double prox_loss
      = (num_sizable > 0)
            ? beta_prox
                  * (1.0 - sp.prox_sum_w2 / static_cast<double>(num_sizable))
            : 0.0;
  m.loss = static_cast<float>(tns_loss + wns_loss + leak_loss + cap_loss
                              + sp.erc_loss + prox_loss);
  return m;
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::seedVertexAdjoints(
    const PrimalDualConfig& cfg,
    const RefScales& scales,
    const LossAccum& ep)
{
  Kokkos::deep_copy(ExecSpace(), d_adj_at_r, 0.0f);
  Kokkos::deep_copy(ExecSpace(), d_adj_at_f, 0.0f);

  if (num_endpoints > 0) {
    const auto eps = d_endpoints;
    const auto at_r = d_at_r;
    const auto at_f = d_at_f;
    const auto rat_r = d_seed_rat_r;
    const auto rat_f = d_seed_rat_f;
    auto adj_ar = d_adj_at_r;
    auto adj_af = d_adj_at_f;
    const float margin = cfg.setup_slack_margin;
    const float tns_coeff = cfg.w_tns / scales.tns_scale;
    const float wns_coeff = (ep.wns < 0.0f) ? (cfg.w_wns / scales.t_clk) : 0.0f;
    const int32_t worst_v = ep.worst_ep_v;
    const uint8_t worst_rf = ep.worst_ep_rf;

    Kokkos::parallel_for(
        "pd_seed_adj_at",
        Kokkos::RangePolicy<ExecSpace>(0, num_endpoints),
        KOKKOS_LAMBDA(const int32_t i) {
          const int32_t v = eps(i);
          float ep_min = kPdTimerInf;
          uint8_t ep_rf = 0;
          if (at_r(v) > -kPdValidThreshold && rat_r(v) < kPdValidThreshold) {
            ep_min = (rat_r(v) - margin) - at_r(v);
            ep_rf = 0;
          }
          if (at_f(v) > -kPdValidThreshold && rat_f(v) < kPdValidThreshold) {
            const float sl_f = (rat_f(v) - margin) - at_f(v);
            if (sl_f < ep_min) {
              ep_min = sl_f;
              ep_rf = 1;
            }
          }
          if (ep_min >= 0.0f) {
            return;
          }
          float g = tns_coeff;
          if (v == worst_v && ep_rf == worst_rf) {
            g += wns_coeff;
          }
          if (ep_rf == 0) {
            adj_ar(v) = g;
          } else {
            adj_af(v) = g;
          }
        });
  }

  const auto mu_s = d_mu_slew;
  const auto v_sr = d_v_slew_r;
  const auto v_sf = d_v_slew_f;
  auto adj_sr = d_adj_slew_r;
  auto adj_sf = d_adj_slew_f;
  const float rho = cfg.rho_slew;
  const float inv_snorm = 1.0f / kSlewNormSec;
  Kokkos::parallel_for(
      "pd_seed_adj_slew",
      Kokkos::RangePolicy<ExecSpace>(0, num_vertices),
      KOKKOS_LAMBDA(const int32_t v) {
        const float mu = mu_s(v);
        const float vr = v_sr(v);
        const float vf = v_sf(v);
        adj_sr(v) = (vr > 0.0f) ? (mu + rho * vr) * inv_snorm : 0.0f;
        adj_sf(v) = (vf > 0.0f) ? (mu + rho * vf) * inv_snorm : 0.0f;
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::runBackwardLevel(const int lvl)
{
  const int32_t lb = h_level_vertex_off[lvl];
  const int32_t le = h_level_vertex_off[lvl + 1];
  if (le <= lb) {
    return;
  }
  const auto lvl_v = d_level_vertices;
  const auto ow_off = d_v_out_wire_off;
  const auto ow_to = d_out_wire_to;
  const auto ow_fwd = d_out_wire_fwd_idx;
  const auto w_sr = d_wire_slew_r;
  const auto w_sf = d_wire_slew_f;
  const auto oa_off = d_v_out_arc_off;
  const auto oa_to = d_out_arc_to;
  const auto oa_fwd = d_out_arc_fwd_idx;
  const auto a_frf = d_arc_from_rf;
  const auto a_trf = d_arc_to_rf;
  const auto a_ddds = d_arc_dd_ds;
  const auto a_dsds = d_arc_ds_ds;
  const auto win = winnerViews();
  const auto timing = timingViews();
  const auto adj = adjointViews();

  Kokkos::parallel_for(
      "pd_bwd_level",
      Kokkos::RangePolicy<ExecSpace>(0, le - lb),
      KOKKOS_LAMBDA(const int32_t idx) {
        const int32_t u = lvl_v(lb + idx);
        float gar = adj.at_r(u);
        float gaf = adj.at_f(u);
        float gsr = adj.slew_r(u);
        float gsf = adj.slew_f(u);
        const float usr = timing.slew_r(u);
        const float usf = timing.slew_f(u);

        accumulateOutgoingWireAdjoints(u,
                                       usr,
                                       usf,
                                       ow_off,
                                       ow_to,
                                       ow_fwd,
                                       w_sr,
                                       w_sf,
                                       win,
                                       timing,
                                       adj,
                                       gar,
                                       gaf,
                                       gsr,
                                       gsf);
        accumulateOutgoingArcAdjoints(u,
                                      oa_off,
                                      oa_to,
                                      oa_fwd,
                                      a_frf,
                                      a_trf,
                                      a_ddds,
                                      a_dsds,
                                      win,
                                      adj,
                                      gar,
                                      gaf,
                                      gsr,
                                      gsf);

        adj.at_r(u) = gar;
        adj.at_f(u) = gaf;
        adj.slew_r(u) = gsr;
        adj.slew_f(u) = gsf;
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::propagateReverseLevels()
{
  for (int lvl = num_levels - 1; lvl >= 0; --lvl) {
    runBackwardLevel(lvl);
  }
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::accumulateNetCapAdjoints(
    const PrimalDualConfig& cfg,
    const RefScales& scales)
{
  const auto nda_off = d_net_drv_arc_off;
  const auto nda_idx = d_net_drv_arc_idx;
  const auto a_to = d_arc_to;
  const auto a_trf = d_arc_to_rf;
  const auto a_dddc = d_arc_dd_dc;
  const auto a_dsdc = d_arc_ds_dc;
  const auto at_wt_r = d_at_wt_r;
  const auto at_wt_f = d_at_wt_f;
  const auto at_wi_r = d_at_wi_r;
  const auto at_wi_f = d_at_wi_f;
  const auto sl_wt_r = d_sl_wt_r;
  const auto sl_wt_f = d_sl_wt_f;
  const auto sl_wi_r = d_sl_wi_r;
  const auto sl_wi_f = d_sl_wi_f;
  const auto adj_ar = d_adj_at_r;
  const auto adj_af = d_adj_at_f;
  const auto adj_sr = d_adj_slew_r;
  const auto adj_sf = d_adj_slew_f;
  const auto nchk_off = d_net_drv_chk_off;
  const auto nchk_idx = d_net_drv_chk_idx;
  const auto mu_c = d_mu_cap;
  const auto v_c = d_v_cap;
  const auto rf_win = d_drv_cap_rf_win;
  auto adj_cr = d_adj_cap_r;
  auto adj_cf = d_adj_cap_f;
  const float dyn_half = 0.5f * cfg.w_dyn_cap / scales.ref_cap;
  const float rho = cfg.rho_cap;
  const float inv_cnorm = 1.0f / kCapNormFarad;

  Kokkos::parallel_for(
      "pd_adj_net_cap",
      Kokkos::RangePolicy<ExecSpace>(0, num_nets),
      KOKKOS_LAMBDA(const int32_t n) {
        float gcr = dyn_half;
        float gcf = dyn_half;

        const int32_t a0 = nda_off(n);
        const int32_t a1 = nda_off(n + 1);
        for (int32_t p = a0; p < a1; ++p) {
          const int32_t a = nda_idx(p);
          const int32_t v = a_to(a);
          if (a_trf(a) == 0) {
            if (at_wt_r(v) == kWinArc && at_wi_r(v) == a) {
              gcr += adj_ar(v) * a_dddc(a);
            }
            if (sl_wt_r(v) == kWinArc && sl_wi_r(v) == a) {
              gcr += adj_sr(v) * a_dsdc(a);
            }
          } else {
            if (at_wt_f(v) == kWinArc && at_wi_f(v) == a) {
              gcf += adj_af(v) * a_dddc(a);
            }
            if (sl_wt_f(v) == kWinArc && sl_wi_f(v) == a) {
              gcf += adj_sf(v) * a_dsdc(a);
            }
          }
        }

        const int32_t d0 = nchk_off(n);
        const int32_t d1 = nchk_off(n + 1);
        for (int32_t p = d0; p < d1; ++p) {
          const int32_t d = nchk_idx(p);
          const float vn = v_c(d);
          if (vn > 0.0f) {
            const float dldc = (mu_c(d) + rho * vn) * inv_cnorm;
            if (rf_win(d) == 0) {
              gcr += dldc;
            } else {
              gcf += dldc;
            }
          }
        }
        adj_cr(n) = gcr;
        adj_cf(n) = gcf;
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::accumulateInstanceWeightGrads(
    const PrimalDualConfig& cfg,
    const RefScales& scales,
    const float beta_prox)
{
  const auto cand_off = d_inst_cand_off;
  const auto leak = d_cand_leakage;
  const auto w = d_w;
  const auto iarc_off = d_inst_arc_off;
  const auto iarc_idx = d_inst_arc_idx;
  const auto a_to = d_arc_to;
  const auto a_trf = d_arc_to_rf;
  const auto a_tploff = d_arc_tpl_off;
  const auto a_ctpls = d_arc_cand_tpl_ids;
  const auto a_fd = d_arc_fixed_delay;
  const auto a_fs = d_arc_fixed_slew;
  const auto cache = arcCacheViews();
  const auto win = winnerViews();
  const auto adj = adjointViews();
  const auto isink_off = d_inst_sink_off;
  const auto isink_v = d_inst_sink_vertex;
  const auto isink_net = d_inst_sink_net;
  const auto v_scoff = d_vertex_sink_cap_off;
  const auto scap_r = d_sink_cand_cap_r;
  const auto scap_f = d_sink_cand_cap_f;
  const auto adj_cr = d_adj_cap_r;
  const auto adj_cf = d_adj_cap_f;
  const auto idrv_off = d_inst_drv_off;
  const auto idrv_idx = d_inst_drv_idx;
  const auto drv_moff = d_drv_maxcap_off;
  const auto drv_mcap = d_drv_cand_maxcap;
  const auto mu_c = d_mu_cap;
  const auto v_c = d_v_cap;
  const auto tpl = d_tpl;
  auto grad_w = d_grad_w;

  const float leak_coeff = cfg.w_leak / scales.ref_leak;
  const float prox_coeff
      = (num_sizable > 0)
            ? (-2.0f * beta_prox / static_cast<float>(num_sizable))
            : 0.0f;
  const float guard_over_cnorm = cfg.cap_guard / kCapNormFarad;
  const float rho_c = cfg.rho_cap;

  Kokkos::parallel_for(
      "pd_grad_w",
      Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
      KOKKOS_LAMBDA(const int32_t i) {
        const int32_t c0 = cand_off(i);
        const int32_t k_cnt = cand_off(i + 1) - c0;
        for (int32_t k = 0; k < k_cnt; ++k) {
          grad_w(c0 + k) = leak_coeff * leak(c0 + k) + prox_coeff * w(c0 + k);
        }
        accumulateInstArcGrads(i,
                               c0,
                               k_cnt,
                               iarc_off,
                               iarc_idx,
                               a_to,
                               a_trf,
                               a_tploff,
                               a_ctpls,
                               a_fd,
                               a_fs,
                               cache,
                               win,
                               adj,
                               tpl,
                               grad_w);
        for (int32_t p = isink_off(i); p < isink_off(i + 1); ++p) {
          const int32_t v = isink_v(p);
          const int32_t n = isink_net(p);
          const int32_t scoff = v_scoff(v);
          if (n < 0 || scoff < 0) {
            continue;
          }
          const float gcr = adj_cr(n);
          const float gcf = adj_cf(n);
          for (int32_t k = 0; k < k_cnt; ++k) {
            grad_w(c0 + k) += gcr * scap_r(scoff + k) + gcf * scap_f(scoff + k);
          }
        }
        for (int32_t p = idrv_off(i); p < idrv_off(i + 1); ++p) {
          const int32_t d = idrv_idx(p);
          const float vn = v_c(d);
          if (vn <= 0.0f) {
            continue;
          }
          const float coeff = -(mu_c(d) + rho_c * vn) * guard_over_cnorm;
          const int32_t moff = drv_moff(d);
          for (int32_t k = 0; k < k_cnt; ++k) {
            grad_w(c0 + k) += coeff * drv_mcap(moff + k);
          }
        }
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::runBackwardAdjoint(
    const PrimalDualConfig& cfg,
    const RefScales& scales,
    const LossAccum& ep,
    const float beta_prox)
{
  seedVertexAdjoints(cfg, scales, ep);
  propagateReverseLevels();
  accumulateNetCapAdjoints(cfg, scales);
  accumulateInstanceWeightGrads(cfg, scales, beta_prox);
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::computeLogitGradsFromWeightGrads(
    const float tau)
{
  const auto cand_off = d_inst_cand_off;
  const auto w = d_w;
  const auto gw = d_grad_w;
  auto gl = d_grad_logits;
  const float inv_tau = 1.0f / Kokkos::fmax(tau, 1.0e-4f);

  Kokkos::parallel_for(
      "pd_softmax_bwd",
      Kokkos::RangePolicy<ExecSpace>(0, num_sizable),
      KOKKOS_LAMBDA(const int32_t i) {
        const int32_t c0 = cand_off(i);
        const int32_t c1 = cand_off(i + 1);
        float dot = 0.0f;
        for (int32_t c = c0; c < c1; ++c) {
          dot += w(c) * gw(c);
        }
        for (int32_t c = c0; c < c1; ++c) {
          gl(c) = w(c) * (gw(c) - dot) * inv_tau;
        }
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::applyAdamStep(const float lr,
                                                     const int step_1based)
{
  auto logits = d_logits;
  const auto gl = d_grad_logits;
  auto m = d_adam_m;
  auto v = d_adam_v;
  const float beta1 = 0.9f;
  const float beta2 = 0.999f;
  const float eps = 1.0e-8f;
  const float bc1 = 1.0f - std::pow(beta1, static_cast<float>(step_1based));
  const float bc2 = 1.0f - std::pow(beta2, static_cast<float>(step_1based));

  Kokkos::parallel_for(
      "pd_adam",
      Kokkos::RangePolicy<ExecSpace>(0, total_cands),
      KOKKOS_LAMBDA(const int32_t c) {
        const float g = gl(c);
        const float m_new = beta1 * m(c) + (1.0f - beta1) * g;
        const float v_new = beta2 * v(c) + (1.0f - beta2) * g * g;
        m(c) = m_new;
        v(c) = v_new;
        const float m_hat = m_new / bc1;
        const float v_hat = v_new / bc2;
        logits(c) -= lr * m_hat / (Kokkos::sqrt(v_hat) + eps);
      });
  ExecSpace().fence();
}

template <typename ExecSpace>
void KokkosPrimalDualState<ExecSpace>::updateDualMultipliers(
    const float dual_lr,
    const float dual_max)
{
  if (num_drv_checks > 0) {
    auto mu_c = d_mu_cap;
    const auto v_c = d_v_cap;
    Kokkos::parallel_for(
        "pd_dual_cap",
        Kokkos::RangePolicy<ExecSpace>(0, num_drv_checks),
        KOKKOS_LAMBDA(const int32_t d) {
          const float next = mu_c(d) + dual_lr * v_c(d);
          mu_c(d) = Kokkos::fmin(Kokkos::fmax(next, 0.0f), dual_max);
        });
  }
  if (num_vertices > 0) {
    auto mu_s = d_mu_slew;
    const auto v_sr = d_v_slew_r;
    const auto v_sf = d_v_slew_f;
    Kokkos::parallel_for(
        "pd_dual_slew",
        Kokkos::RangePolicy<ExecSpace>(0, num_vertices),
        KOKKOS_LAMBDA(const int32_t v) {
          const float vmax = Kokkos::fmax(v_sr(v), v_sf(v));
          const float next = mu_s(v) + dual_lr * vmax;
          mu_s(v) = Kokkos::fmin(Kokkos::fmax(next, 0.0f), dual_max);
        });
  }
  ExecSpace().fence();
}

}  // namespace rsz::primal_dual
