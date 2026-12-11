// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unified Kokkos CPU (OpenMP/Serial) + GPU (CUDA) levelized NLDM timing
// kernels. Every kernel is parameterized on ExecSpace and uses per-vertex CSR
// ownership so both forward arrival/slew propagation and reverse-level
// required-time propagation execute with zero atomics and deterministic
// results across backends.

#pragma once

#include <Kokkos_Core.hpp>
#include <cstdint>
#include <vector>

#include "NldmTemplateTable.hh"
#include "db_sta/LevelizedNldmTimer.hh"

namespace sta::levelized_timer {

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

template <typename IntView, typename FloatView>
struct WireInViews
{
  IntView v_off;
  IntView from_vertex;
  FloatView delay_r;
  FloatView delay_f;
  FloatView slew_r;
  FloatView slew_f;
};

template <typename IntView, typename UInt8View, typename FloatView>
struct CellArcInViews
{
  IntView v_off;
  IntView from_vertex;
  IntView out_net;
  IntView tpl_id;
  UInt8View from_rf;
  UInt8View to_rf;
  FloatView fixed_delay;
  FloatView fixed_slew;
};

// Exact 0D/1D/2D bilinear NLDM lookup with linear extrapolation at both axis
// ends, matching OpenSTA Table::findValueOrder2 semantics.
template <typename IntView, typename FloatView>
KOKKOS_INLINE_FUNCTION void evalTemplateBilinear(
    const TemplateViews<IntView, FloatView>& tpl,
    const int32_t id,
    const float in_slew,
    const float load_cap,
    float& out_delay,
    float& out_slew)
{
  const int32_t n_slew = tpl.n_slew(id);
  const int32_t n_cap = tpl.n_cap(id);
  const int32_t s_off = tpl.slew_off(id);
  const int32_t c_off = tpl.cap_off(id);
  const int32_t t_off = tpl.tab_off(id);

  int32_t i = 0;
  float u = 0.0f;
  if (n_slew > 1) {
    for (int32_t k = 1; k < n_slew - 1; ++k) {
      i += (in_slew >= tpl.slew_axes(s_off + k)) ? 1 : 0;
    }
    const float s0 = tpl.slew_axes(s_off + i);
    const float s1 = tpl.slew_axes(s_off + i + 1);
    const float ds = s1 - s0;
    u = (Kokkos::fabs(ds) > 1.0e-30f) ? ((in_slew - s0) / ds) : 0.0f;
  }

  int32_t j = 0;
  float v = 0.0f;
  if (n_cap > 1) {
    for (int32_t k = 1; k < n_cap - 1; ++k) {
      j += (load_cap >= tpl.cap_axes(c_off + k)) ? 1 : 0;
    }
    const float c0 = tpl.cap_axes(c_off + j);
    const float c1 = tpl.cap_axes(c_off + j + 1);
    const float dc = c1 - c0;
    v = (Kokkos::fabs(dc) > 1.0e-30f) ? ((load_cap - c0) / dc) : 0.0f;
  }

  const int32_t i1 = (n_slew > 1) ? (i + 1) : 0;
  const int32_t j1 = (n_cap > 1) ? (j + 1) : 0;
  const int32_t idx00 = t_off + i * n_cap + j;
  const int32_t idx10 = t_off + i1 * n_cap + j;
  const int32_t idx01 = t_off + i * n_cap + j1;
  const int32_t idx11 = t_off + i1 * n_cap + j1;

  const float d00 = tpl.delay_tables(idx00);
  const float d10 = tpl.delay_tables(idx10);
  const float d01 = tpl.delay_tables(idx01);
  const float d11 = tpl.delay_tables(idx11);
  const float df0 = d00 + u * (d10 - d00);
  const float df1 = d01 + u * (d11 - d01);
  out_delay = df0 + v * (df1 - df0);

  const float r00 = tpl.slew_tables(idx00);
  const float r10 = tpl.slew_tables(idx10);
  const float r01 = tpl.slew_tables(idx01);
  const float r11 = tpl.slew_tables(idx11);
  const float rf0 = r00 + u * (r10 - r00);
  const float rf1 = r01 + u * (r11 - r01);
  const float raw_slew = rf0 + v * (rf1 - rf0);
  out_slew = (raw_slew > 0.0f) ? raw_slew : 0.0f;
}

template <typename IntView, typename FloatView>
KOKKOS_INLINE_FUNCTION void accumulateIncomingWires(
    const int w_begin,
    const int w_end,
    const WireInViews<IntView, FloatView>& wires,
    const FloatView& at_r,
    const FloatView& at_f,
    const FloatView& slew_r,
    const FloatView& slew_f,
    float& best_at_r,
    float& best_at_f,
    float& best_sl_r,
    float& best_sl_f)
{
  for (int w = w_begin; w < w_end; ++w) {
    const int u = wires.from_vertex(w);
    const float u_ar = at_r(u);
    if (u_ar > -kTimerValidThreshold) {
      const float cand = u_ar + wires.delay_r(w);
      if (cand > best_at_r) {
        best_at_r = cand;
      }
      const float u_sr = slew_r(u);
      const float ws = wires.slew_r(w);
      const float cand_s
          = (ws > 0.0f) ? Kokkos::sqrt(u_sr * u_sr + ws * ws) : u_sr;
      if (cand_s > best_sl_r) {
        best_sl_r = cand_s;
      }
    }
    const float u_af = at_f(u);
    if (u_af > -kTimerValidThreshold) {
      const float cand = u_af + wires.delay_f(w);
      if (cand > best_at_f) {
        best_at_f = cand;
      }
      const float u_sf = slew_f(u);
      const float ws = wires.slew_f(w);
      const float cand_s
          = (ws > 0.0f) ? Kokkos::sqrt(u_sf * u_sf + ws * ws) : u_sf;
      if (cand_s > best_sl_f) {
        best_sl_f = cand_s;
      }
    }
  }
}

template <typename IntView, typename UInt8View, typename FloatView>
KOKKOS_INLINE_FUNCTION void accumulateIncomingCellArcs(
    const int a_begin,
    const int a_end,
    const CellArcInViews<IntView, UInt8View, FloatView>& arcs,
    const TemplateViews<IntView, FloatView>& tpl,
    const FloatView& net_load_cap_r,
    const FloatView& net_load_cap_f,
    const FloatView& at_r,
    const FloatView& at_f,
    const FloatView& slew_r,
    const FloatView& slew_f,
    const FloatView& arc_delay,
    float& best_at_r,
    float& best_at_f,
    float& best_sl_r,
    float& best_sl_f)
{
  for (int a = a_begin; a < a_end; ++a) {
    const int u = arcs.from_vertex(a);
    const uint8_t frf = arcs.from_rf(a);
    const uint8_t trf = arcs.to_rf(a);
    const float src_at = (frf == 0) ? at_r(u) : at_f(u);
    const bool src_valid = (src_at > -kTimerValidThreshold);
    const float src_sl
        = src_valid ? ((frf == 0) ? slew_r(u) : slew_f(u)) : 0.0f;
    const int net_id = arcs.out_net(a);
    const float cap = (net_id >= 0) ? ((trf == 0) ? net_load_cap_r(net_id)
                                                  : net_load_cap_f(net_id))
                                    : 0.0f;
    const int tpl_id = arcs.tpl_id(a);
    float dly = 0.0f;
    float slw = 0.0f;
    if (tpl_id >= 0) {
      evalTemplateBilinear(tpl, tpl_id, src_sl, cap, dly, slw);
    } else {
      dly = arcs.fixed_delay(a);
      slw = arcs.fixed_slew(a);
    }
    // Always record arc_delay so backward RAT propagation subtracts the true
    // cell delay even if this source pin had no forward arrival seed.
    arc_delay(a) = dly;
    if (!src_valid) {
      continue;
    }
    const float cand_at = src_at + dly;
    if (trf == 0) {
      if (cand_at > best_at_r) {
        best_at_r = cand_at;
      }
      if (slw > best_sl_r) {
        best_sl_r = slw;
      }
    } else {
      if (cand_at > best_at_f) {
        best_at_f = cand_at;
      }
      if (slw > best_sl_f) {
        best_sl_f = slw;
      }
    }
  }
}

template <typename ExecSpace>
struct KokkosTimerState
{
  using MemSpace = typename ExecSpace::memory_space;
  using FloatView = Kokkos::View<float*, MemSpace>;
  using IntView = Kokkos::View<int32_t*, MemSpace>;
  using UInt8View = Kokkos::View<uint8_t*, MemSpace>;

  int num_vertices = 0;
  int num_nets = 0;
  int num_levels = 0;
  int num_templates = 0;
  int num_cell_arcs = 0;
  int num_wire_arcs = 0;
  int num_endpoints = 0;

  // Host-side level offsets so the host drives one launch per topological
  // level.
  std::vector<int32_t> h_level_vertex_off;

  // Device/space-resident template tables and incoming graph CSRs.
  TemplateViews<IntView, FloatView> d_tpl;
  WireInViews<IntView, FloatView> d_in_wires;
  CellArcInViews<IntView, UInt8View, FloatView> d_in_arcs;

  // Seeds, net load CSRs, and outgoing edge CSRs.
  FloatView d_seed_at_r;
  FloatView d_seed_at_f;
  FloatView d_seed_slew_r;
  FloatView d_seed_slew_f;
  FloatView d_seed_rat_r;
  FloatView d_seed_rat_f;
  IntView d_endpoint_vertices;

  FloatView d_net_wire_cap_r;
  FloatView d_net_wire_cap_f;
  IntView d_net_sink_off;
  IntView d_net_sink_vertex;
  FloatView d_vertex_pin_cap_r;
  FloatView d_vertex_pin_cap_f;
  IntView d_level_vertices;

  IntView d_v_out_wire_off;
  IntView d_out_wire_to_vertex;
  FloatView d_out_wire_delay_r;
  FloatView d_out_wire_delay_f;

  IntView d_v_out_arc_off;
  IntView d_out_arc_to_vertex;
  IntView d_out_arc_fwd_idx;
  UInt8View d_out_arc_from_rf;
  UInt8View d_out_arc_to_rf;

  // Dynamic timing state computed in updateTiming().
  FloatView d_net_load_cap_r;
  FloatView d_net_load_cap_f;
  FloatView d_arc_delay;
  FloatView d_at_r;
  FloatView d_at_f;
  FloatView d_slew_r;
  FloatView d_slew_f;
  FloatView d_rat_r;
  FloatView d_rat_f;
  FloatView d_ep_slack;

  void upload(const LevelizedGraphHostData& host)
  {
    num_vertices = host.num_vertices;
    num_nets = host.num_nets;
    num_levels = host.num_levels;
    num_templates = host.templates.num_templates;
    num_cell_arcs = static_cast<int>(host.arc_from_vertex.size());
    num_wire_arcs = static_cast<int>(host.wire_from_vertex.size());
    num_endpoints = static_cast<int>(host.endpoint_vertices.size());
    h_level_vertex_off = host.level_vertex_off;

    const NldmTemplateHostData& t = host.templates;
    d_tpl.n_slew = toDeviceView<MemSpace>("nldm_tpl_ns", t.n_slew);
    d_tpl.n_cap = toDeviceView<MemSpace>("nldm_tpl_nc", t.n_cap);
    d_tpl.slew_off = toDeviceView<MemSpace>("nldm_tpl_soff", t.slew_axis_off);
    d_tpl.cap_off = toDeviceView<MemSpace>("nldm_tpl_coff", t.cap_axis_off);
    d_tpl.tab_off = toDeviceView<MemSpace>("nldm_tpl_toff", t.table_off);
    d_tpl.slew_axes = toDeviceView<MemSpace>("nldm_tpl_saxes", t.slew_axes);
    d_tpl.cap_axes = toDeviceView<MemSpace>("nldm_tpl_caxes", t.cap_axes);
    d_tpl.delay_tables
        = toDeviceView<MemSpace>("nldm_tpl_dtbl", t.delay_tables);
    d_tpl.slew_tables = toDeviceView<MemSpace>("nldm_tpl_stbl", t.slew_tables);

    d_seed_at_r = toDeviceView<MemSpace>("nldm_seed_at_r", host.seed_at_r);
    d_seed_at_f = toDeviceView<MemSpace>("nldm_seed_at_f", host.seed_at_f);
    d_seed_slew_r = toDeviceView<MemSpace>("nldm_seed_sl_r", host.seed_slew_r);
    d_seed_slew_f = toDeviceView<MemSpace>("nldm_seed_sl_f", host.seed_slew_f);
    d_seed_rat_r = toDeviceView<MemSpace>("nldm_seed_rat_r", host.seed_rat_r);
    d_seed_rat_f = toDeviceView<MemSpace>("nldm_seed_rat_f", host.seed_rat_f);
    d_endpoint_vertices
        = toDeviceView<MemSpace>("nldm_ep_v", host.endpoint_vertices);

    d_net_wire_cap_r
        = toDeviceView<MemSpace>("nldm_net_wc_r", host.net_wire_cap_r);
    d_net_wire_cap_f
        = toDeviceView<MemSpace>("nldm_net_wc_f", host.net_wire_cap_f);
    d_net_sink_off = toDeviceView<MemSpace>("nldm_net_soff", host.net_sink_off);
    d_net_sink_vertex
        = toDeviceView<MemSpace>("nldm_net_sv", host.net_sink_vertex);
    d_vertex_pin_cap_r
        = toDeviceView<MemSpace>("nldm_v_pc_r", host.vertex_pin_cap_r);
    d_vertex_pin_cap_f
        = toDeviceView<MemSpace>("nldm_v_pc_f", host.vertex_pin_cap_f);
    d_level_vertices
        = toDeviceView<MemSpace>("nldm_lvl_v", host.level_vertices);

    d_in_wires.v_off
        = toDeviceView<MemSpace>("nldm_in_woff", host.v_in_wire_off);
    d_in_wires.from_vertex
        = toDeviceView<MemSpace>("nldm_w_from", host.wire_from_vertex);
    d_in_wires.delay_r = toDeviceView<MemSpace>("nldm_w_dr", host.wire_delay_r);
    d_in_wires.delay_f = toDeviceView<MemSpace>("nldm_w_df", host.wire_delay_f);
    d_in_wires.slew_r = toDeviceView<MemSpace>("nldm_w_sr", host.wire_slew_r);
    d_in_wires.slew_f = toDeviceView<MemSpace>("nldm_w_sf", host.wire_slew_f);

    d_v_out_wire_off
        = toDeviceView<MemSpace>("nldm_out_woff", host.v_out_wire_off);
    d_out_wire_to_vertex
        = toDeviceView<MemSpace>("nldm_ow_to", host.out_wire_to_vertex);
    d_out_wire_delay_r
        = toDeviceView<MemSpace>("nldm_ow_dr", host.out_wire_delay_r);
    d_out_wire_delay_f
        = toDeviceView<MemSpace>("nldm_ow_df", host.out_wire_delay_f);

    d_in_arcs.v_off = toDeviceView<MemSpace>("nldm_in_aoff", host.v_in_arc_off);
    d_in_arcs.from_vertex
        = toDeviceView<MemSpace>("nldm_a_from", host.arc_from_vertex);
    d_in_arcs.out_net = toDeviceView<MemSpace>("nldm_a_net", host.arc_out_net);
    d_in_arcs.tpl_id = toDeviceView<MemSpace>("nldm_a_tpl", host.arc_tpl_id);
    d_in_arcs.from_rf = toDeviceView<MemSpace>("nldm_a_frf", host.arc_from_rf);
    d_in_arcs.to_rf = toDeviceView<MemSpace>("nldm_a_trf", host.arc_to_rf);
    d_in_arcs.fixed_delay
        = toDeviceView<MemSpace>("nldm_a_fd", host.arc_fixed_delay);
    d_in_arcs.fixed_slew
        = toDeviceView<MemSpace>("nldm_a_fs", host.arc_fixed_slew);

    d_v_out_arc_off
        = toDeviceView<MemSpace>("nldm_out_aoff", host.v_out_arc_off);
    d_out_arc_to_vertex
        = toDeviceView<MemSpace>("nldm_oa_to", host.out_arc_to_vertex);
    d_out_arc_fwd_idx
        = toDeviceView<MemSpace>("nldm_oa_idx", host.out_arc_fwd_idx);
    d_out_arc_from_rf
        = toDeviceView<MemSpace>("nldm_oa_frf", host.out_arc_from_rf);
    d_out_arc_to_rf = toDeviceView<MemSpace>("nldm_oa_trf", host.out_arc_to_rf);

    d_net_load_cap_r = FloatView("nldm_net_cap_r", num_nets);
    d_net_load_cap_f = FloatView("nldm_net_cap_f", num_nets);
    d_arc_delay = FloatView("nldm_arc_delay", num_cell_arcs);
    d_at_r = FloatView("nldm_at_r", num_vertices);
    d_at_f = FloatView("nldm_at_f", num_vertices);
    d_slew_r = FloatView("nldm_slew_r", num_vertices);
    d_slew_f = FloatView("nldm_slew_f", num_vertices);
    d_rat_r = FloatView("nldm_rat_r", num_vertices);
    d_rat_f = FloatView("nldm_rat_f", num_vertices);
    d_ep_slack = FloatView("nldm_ep_slack", num_endpoints);
  }

  void computeNetLoadCaps() const
  {
    if (num_nets == 0) {
      return;
    }
    const auto net_wire_cap_r = d_net_wire_cap_r;
    const auto net_wire_cap_f = d_net_wire_cap_f;
    const auto net_sink_off = d_net_sink_off;
    const auto net_sink_vertex = d_net_sink_vertex;
    const auto vertex_pin_cap_r = d_vertex_pin_cap_r;
    const auto vertex_pin_cap_f = d_vertex_pin_cap_f;
    const auto net_load_cap_r = d_net_load_cap_r;
    const auto net_load_cap_f = d_net_load_cap_f;

    Kokkos::parallel_for(
        "nldm_net_load_cap",
        Kokkos::RangePolicy<ExecSpace>(0, num_nets),
        KOKKOS_LAMBDA(const int n) {
          float cr = net_wire_cap_r(n);
          float cf = net_wire_cap_f(n);
          const int begin = net_sink_off(n);
          const int end = net_sink_off(n + 1);
          for (int k = begin; k < end; ++k) {
            const int sv = net_sink_vertex(k);
            cr += vertex_pin_cap_r(sv);
            cf += vertex_pin_cap_f(sv);
          }
          net_load_cap_r(n) = cr;
          net_load_cap_f(n) = cf;
        });
  }

  void runForwardPass() const
  {
    Kokkos::deep_copy(d_at_r, d_seed_at_r);
    Kokkos::deep_copy(d_at_f, d_seed_at_f);
    Kokkos::deep_copy(d_slew_r, d_seed_slew_r);
    Kokkos::deep_copy(d_slew_f, d_seed_slew_f);

    const auto level_vertices = d_level_vertices;
    const auto wires = d_in_wires;
    const auto arcs = d_in_arcs;
    const auto tpl = d_tpl;
    const auto net_load_cap_r = d_net_load_cap_r;
    const auto net_load_cap_f = d_net_load_cap_f;
    const auto arc_delay = d_arc_delay;
    const auto at_r = d_at_r;
    const auto at_f = d_at_f;
    const auto slew_r = d_slew_r;
    const auto slew_f = d_slew_f;

    for (int lvl = 0; lvl < num_levels; ++lvl) {
      const int begin = h_level_vertex_off[lvl];
      const int end = h_level_vertex_off[lvl + 1];
      if (begin >= end) {
        continue;
      }
      Kokkos::parallel_for(
          "nldm_fwd_level",
          Kokkos::RangePolicy<ExecSpace>(begin, end),
          KOKKOS_LAMBDA(const int idx) {
            const int v = level_vertices(idx);
            const int w_begin = wires.v_off(v);
            const int w_end = wires.v_off(v + 1);
            const int a_begin = arcs.v_off(v);
            const int a_end = arcs.v_off(v + 1);
            if (w_begin == w_end && a_begin == a_end) {
              return;
            }
            float best_at_r = at_r(v);
            float best_at_f = at_f(v);
            float best_sl_r = slew_r(v);
            float best_sl_f = slew_f(v);
            accumulateIncomingWires(w_begin,
                                    w_end,
                                    wires,
                                    at_r,
                                    at_f,
                                    slew_r,
                                    slew_f,
                                    best_at_r,
                                    best_at_f,
                                    best_sl_r,
                                    best_sl_f);
            accumulateIncomingCellArcs(a_begin,
                                       a_end,
                                       arcs,
                                       tpl,
                                       net_load_cap_r,
                                       net_load_cap_f,
                                       at_r,
                                       at_f,
                                       slew_r,
                                       slew_f,
                                       arc_delay,
                                       best_at_r,
                                       best_at_f,
                                       best_sl_r,
                                       best_sl_f);
            at_r(v) = best_at_r;
            at_f(v) = best_at_f;
            slew_r(v) = best_sl_r;
            slew_f(v) = best_sl_f;
          });
    }
  }

  void runBackwardPass() const
  {
    Kokkos::deep_copy(d_rat_r, d_seed_rat_r);
    Kokkos::deep_copy(d_rat_f, d_seed_rat_f);

    const auto level_vertices = d_level_vertices;
    const auto v_out_wire_off = d_v_out_wire_off;
    const auto out_wire_to_vertex = d_out_wire_to_vertex;
    const auto out_wire_delay_r = d_out_wire_delay_r;
    const auto out_wire_delay_f = d_out_wire_delay_f;

    const auto v_out_arc_off = d_v_out_arc_off;
    const auto out_arc_to_vertex = d_out_arc_to_vertex;
    const auto out_arc_fwd_idx = d_out_arc_fwd_idx;
    const auto out_arc_from_rf = d_out_arc_from_rf;
    const auto out_arc_to_rf = d_out_arc_to_rf;
    const auto arc_delay = d_arc_delay;
    const auto rat_r = d_rat_r;
    const auto rat_f = d_rat_f;

    for (int lvl = num_levels - 1; lvl >= 0; --lvl) {
      const int begin = h_level_vertex_off[lvl];
      const int end = h_level_vertex_off[lvl + 1];
      if (begin >= end) {
        continue;
      }
      Kokkos::parallel_for(
          "nldm_bwd_level",
          Kokkos::RangePolicy<ExecSpace>(begin, end),
          KOKKOS_LAMBDA(const int idx) {
            const int u = level_vertices(idx);
            const int w_begin = v_out_wire_off(u);
            const int w_end = v_out_wire_off(u + 1);
            const int a_begin = v_out_arc_off(u);
            const int a_end = v_out_arc_off(u + 1);
            if (w_begin == w_end && a_begin == a_end) {
              return;
            }

            float best_rr = rat_r(u);
            float best_rf = rat_f(u);

            for (int w = w_begin; w < w_end; ++w) {
              const int v = out_wire_to_vertex(w);
              const float v_rr = rat_r(v);
              if (v_rr < kTimerValidThreshold) {
                const float cand = v_rr - out_wire_delay_r(w);
                if (cand < best_rr) {
                  best_rr = cand;
                }
              }
              const float v_rf = rat_f(v);
              if (v_rf < kTimerValidThreshold) {
                const float cand = v_rf - out_wire_delay_f(w);
                if (cand < best_rf) {
                  best_rf = cand;
                }
              }
            }

            for (int a = a_begin; a < a_end; ++a) {
              const int v = out_arc_to_vertex(a);
              const uint8_t trf = out_arc_to_rf(a);
              const float dst_rat = (trf == 0) ? rat_r(v) : rat_f(v);
              if (dst_rat >= kTimerValidThreshold) {
                continue;
              }
              const float cand = dst_rat - arc_delay(out_arc_fwd_idx(a));
              if (out_arc_from_rf(a) == 0) {
                if (cand < best_rr) {
                  best_rr = cand;
                }
              } else {
                if (cand < best_rf) {
                  best_rf = cand;
                }
              }
            }

            rat_r(u) = best_rr;
            rat_f(u) = best_rf;
          });
    }
  }

  LevelizedTimerSummary computeEndpointSummary() const
  {
    LevelizedTimerSummary res;
    if (num_endpoints == 0) {
      ExecSpace().fence();
      return res;
    }

    const auto ep_vertices = d_endpoint_vertices;
    const auto at_r = d_at_r;
    const auto at_f = d_at_f;
    const auto rat_r = d_rat_r;
    const auto rat_f = d_rat_f;
    const auto ep_slack = d_ep_slack;

    Kokkos::parallel_for(
        "nldm_ep_slacks",
        Kokkos::RangePolicy<ExecSpace>(0, num_endpoints),
        KOKKOS_LAMBDA(const int e) {
          const int v = ep_vertices(e);
          float s = kTimerInf;
          if (at_r(v) > -kTimerValidThreshold
              && rat_r(v) < kTimerValidThreshold) {
            const float sr = rat_r(v) - at_r(v);
            if (sr < s) {
              s = sr;
            }
          }
          if (at_f(v) > -kTimerValidThreshold
              && rat_f(v) < kTimerValidThreshold) {
            const float sf = rat_f(v) - at_f(v);
            if (sf < s) {
              s = sf;
            }
          }
          ep_slack(e) = s;
        });
    ExecSpace().fence();

    // Reduce endpoint slacks on host in double precision for deterministic
    // cross-backend WNS/TNS (num_endpoints << num_vertices).
    std::vector<float> h_slacks;
    copyToHost(d_ep_slack, h_slacks);

    float wns = kTimerInf;
    double tns = 0.0;
    int valid = 0;
    int violating = 0;
    for (const float s : h_slacks) {
      if (s < kTimerValidThreshold) {
        ++valid;
        if (s < wns) {
          wns = s;
        }
        if (s < 0.0f) {
          tns += static_cast<double>(s);
          ++violating;
        }
      }
    }
    res.wns = (valid > 0) ? wns : 0.0f;
    res.tns = static_cast<float>(tns);
    res.endpoint_count = valid;
    res.violating_endpoints = violating;
    return res;
  }

  bool evaluateTemplateSingle(const int template_id,
                              const float in_slew,
                              const float load_cap,
                              float& out_delay,
                              float& out_slew) const
  {
    if (template_id < 0 || template_id >= num_templates) {
      return false;
    }
    FloatView d_out("nldm_eval_single_out", 2);
    const auto tpl = d_tpl;

    Kokkos::parallel_for(
        "nldm_eval_single",
        Kokkos::RangePolicy<ExecSpace>(0, 1),
        KOKKOS_LAMBDA(const int) {
          float dly = 0.0f;
          float slw = 0.0f;
          evalTemplateBilinear(tpl, template_id, in_slew, load_cap, dly, slw);
          d_out(0) = dly;
          d_out(1) = slw;
        });
    ExecSpace().fence();

    std::vector<float> h_out;
    copyToHost(d_out, h_out);
    out_delay = h_out[0];
    out_slew = h_out[1];
    return true;
  }
};

}  // namespace sta::levelized_timer
