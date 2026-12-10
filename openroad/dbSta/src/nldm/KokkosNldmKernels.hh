// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unified Kokkos CPU (OpenMP/Serial) + GPU (CUDA) levelized NLDM timing
// kernels. Every kernel is parameterized on ExecSpace and uses per-vertex CSR
// ownership so both forward arrival/slew propagation and reverse-level
// required-time propagation execute with zero atomics and deterministic
// results across backends.

#pragma once

#include <Kokkos_Core.hpp>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include "NldmTemplateTable.hh"
#include "db_sta/LevelizedNldmTimer.hh"

namespace sta::nldm {

inline bool isGpuRuntimeEnabled()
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
    if (value.empty() || value == "0" || value == "off" || value == "false"
        || value == "no") {
      return false;
    }
    return true;
  }();
  return enabled;
}

inline void ensureKokkosInitialized()
{
  static std::once_flag once;
  std::call_once(once, [] {
    if (Kokkos::is_initialized()) {
      return;
    }
    Kokkos::initialize();
    std::atexit([] {
      if (Kokkos::is_initialized() && !Kokkos::is_finalized()) {
        Kokkos::finalize();
      }
    });
  });
}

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

// Exact 0D/1D/2D bilinear NLDM lookup with linear extrapolation at both axis
// ends, matching OpenSTA Table::findValueOrder2 semantics.
template <typename FloatView>
KOKKOS_INLINE_FUNCTION void evalTemplateBilinear(const FloatView& slew_axes,
                                                 const FloatView& cap_axes,
                                                 const FloatView& delay_tables,
                                                 const FloatView& slew_tables,
                                                 const int32_t n_slew,
                                                 const int32_t n_cap,
                                                 const int32_t s_off,
                                                 const int32_t c_off,
                                                 const int32_t t_off,
                                                 const float in_slew,
                                                 const float load_cap,
                                                 float& out_delay,
                                                 float& out_slew)
{
  int32_t i = 0;
  float u = 0.0f;
  if (n_slew > 1) {
    for (int32_t k = 1; k < n_slew - 1; ++k) {
      i += (in_slew >= slew_axes(s_off + k)) ? 1 : 0;
    }
    const float s0 = slew_axes(s_off + i);
    const float s1 = slew_axes(s_off + i + 1);
    const float ds = s1 - s0;
    u = (Kokkos::fabs(ds) > 1.0e-30f) ? ((in_slew - s0) / ds) : 0.0f;
  }

  int32_t j = 0;
  float v = 0.0f;
  if (n_cap > 1) {
    for (int32_t k = 1; k < n_cap - 1; ++k) {
      j += (load_cap >= cap_axes(c_off + k)) ? 1 : 0;
    }
    const float c0 = cap_axes(c_off + j);
    const float c1 = cap_axes(c_off + j + 1);
    const float dc = c1 - c0;
    v = (Kokkos::fabs(dc) > 1.0e-30f) ? ((load_cap - c0) / dc) : 0.0f;
  }

  const int32_t i1 = (n_slew > 1) ? (i + 1) : 0;
  const int32_t j1 = (n_cap > 1) ? (j + 1) : 0;
  const int32_t idx00 = t_off + i * n_cap + j;
  const int32_t idx10 = t_off + i1 * n_cap + j;
  const int32_t idx01 = t_off + i * n_cap + j1;
  const int32_t idx11 = t_off + i1 * n_cap + j1;

  const float d00 = delay_tables(idx00);
  const float d10 = delay_tables(idx10);
  const float d01 = delay_tables(idx01);
  const float d11 = delay_tables(idx11);
  const float df0 = d00 + u * (d10 - d00);
  const float df1 = d01 + u * (d11 - d01);
  out_delay = df0 + v * (df1 - df0);

  const float r00 = slew_tables(idx00);
  const float r10 = slew_tables(idx10);
  const float r01 = slew_tables(idx01);
  const float r11 = slew_tables(idx11);
  const float rf0 = r00 + u * (r10 - r00);
  const float rf1 = r01 + u * (r11 - r01);
  const float raw_slew = rf0 + v * (rf1 - rf0);
  out_slew = (raw_slew > 0.0f) ? raw_slew : 0.0f;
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

  // Device/space-resident template tables.
  IntView d_tpl_n_slew;
  IntView d_tpl_n_cap;
  IntView d_tpl_slew_off;
  IntView d_tpl_cap_off;
  IntView d_tpl_tab_off;
  FloatView d_tpl_slew_axes;
  FloatView d_tpl_cap_axes;
  FloatView d_tpl_delay_tables;
  FloatView d_tpl_slew_tables;

  // Graph topology, seeds, and net load CSRs.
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

  IntView d_v_in_wire_off;
  IntView d_wire_from_vertex;
  FloatView d_wire_delay_r;
  FloatView d_wire_delay_f;
  FloatView d_wire_slew_r;
  FloatView d_wire_slew_f;

  IntView d_v_out_wire_off;
  IntView d_out_wire_to_vertex;
  FloatView d_out_wire_delay_r;
  FloatView d_out_wire_delay_f;

  IntView d_v_in_arc_off;
  IntView d_arc_from_vertex;
  IntView d_arc_out_net;
  IntView d_arc_tpl_id;
  UInt8View d_arc_from_rf;
  UInt8View d_arc_to_rf;
  FloatView d_arc_fixed_delay;
  FloatView d_arc_fixed_slew;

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
    d_tpl_n_slew = toDeviceView<MemSpace>("nldm_tpl_ns", t.n_slew);
    d_tpl_n_cap = toDeviceView<MemSpace>("nldm_tpl_nc", t.n_cap);
    d_tpl_slew_off = toDeviceView<MemSpace>("nldm_tpl_soff", t.slew_axis_off);
    d_tpl_cap_off = toDeviceView<MemSpace>("nldm_tpl_coff", t.cap_axis_off);
    d_tpl_tab_off = toDeviceView<MemSpace>("nldm_tpl_toff", t.table_off);
    d_tpl_slew_axes = toDeviceView<MemSpace>("nldm_tpl_saxes", t.slew_axes);
    d_tpl_cap_axes = toDeviceView<MemSpace>("nldm_tpl_caxes", t.cap_axes);
    d_tpl_delay_tables
        = toDeviceView<MemSpace>("nldm_tpl_dtbl", t.delay_tables);
    d_tpl_slew_tables = toDeviceView<MemSpace>("nldm_tpl_stbl", t.slew_tables);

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

    d_v_in_wire_off
        = toDeviceView<MemSpace>("nldm_in_woff", host.v_in_wire_off);
    d_wire_from_vertex
        = toDeviceView<MemSpace>("nldm_w_from", host.wire_from_vertex);
    d_wire_delay_r = toDeviceView<MemSpace>("nldm_w_dr", host.wire_delay_r);
    d_wire_delay_f = toDeviceView<MemSpace>("nldm_w_df", host.wire_delay_f);
    d_wire_slew_r = toDeviceView<MemSpace>("nldm_w_sr", host.wire_slew_r);
    d_wire_slew_f = toDeviceView<MemSpace>("nldm_w_sf", host.wire_slew_f);

    d_v_out_wire_off
        = toDeviceView<MemSpace>("nldm_out_woff", host.v_out_wire_off);
    d_out_wire_to_vertex
        = toDeviceView<MemSpace>("nldm_ow_to", host.out_wire_to_vertex);
    d_out_wire_delay_r
        = toDeviceView<MemSpace>("nldm_ow_dr", host.out_wire_delay_r);
    d_out_wire_delay_f
        = toDeviceView<MemSpace>("nldm_ow_df", host.out_wire_delay_f);

    d_v_in_arc_off = toDeviceView<MemSpace>("nldm_in_aoff", host.v_in_arc_off);
    d_arc_from_vertex
        = toDeviceView<MemSpace>("nldm_a_from", host.arc_from_vertex);
    d_arc_out_net = toDeviceView<MemSpace>("nldm_a_net", host.arc_out_net);
    d_arc_tpl_id = toDeviceView<MemSpace>("nldm_a_tpl", host.arc_tpl_id);
    d_arc_from_rf = toDeviceView<MemSpace>("nldm_a_frf", host.arc_from_rf);
    d_arc_to_rf = toDeviceView<MemSpace>("nldm_a_trf", host.arc_to_rf);
    d_arc_fixed_delay
        = toDeviceView<MemSpace>("nldm_a_fd", host.arc_fixed_delay);
    d_arc_fixed_slew = toDeviceView<MemSpace>("nldm_a_fs", host.arc_fixed_slew);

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
    const auto v_in_wire_off = d_v_in_wire_off;
    const auto wire_from_vertex = d_wire_from_vertex;
    const auto wire_delay_r = d_wire_delay_r;
    const auto wire_delay_f = d_wire_delay_f;
    const auto wire_slew_r = d_wire_slew_r;
    const auto wire_slew_f = d_wire_slew_f;

    const auto v_in_arc_off = d_v_in_arc_off;
    const auto arc_from_vertex = d_arc_from_vertex;
    const auto arc_out_net = d_arc_out_net;
    const auto arc_tpl_id = d_arc_tpl_id;
    const auto arc_from_rf = d_arc_from_rf;
    const auto arc_to_rf = d_arc_to_rf;
    const auto arc_fixed_delay = d_arc_fixed_delay;
    const auto arc_fixed_slew = d_arc_fixed_slew;

    const auto tpl_n_slew = d_tpl_n_slew;
    const auto tpl_n_cap = d_tpl_n_cap;
    const auto tpl_slew_off = d_tpl_slew_off;
    const auto tpl_cap_off = d_tpl_cap_off;
    const auto tpl_tab_off = d_tpl_tab_off;
    const auto tpl_slew_axes = d_tpl_slew_axes;
    const auto tpl_cap_axes = d_tpl_cap_axes;
    const auto tpl_delay_tables = d_tpl_delay_tables;
    const auto tpl_slew_tables = d_tpl_slew_tables;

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
            const int w_begin = v_in_wire_off(v);
            const int w_end = v_in_wire_off(v + 1);
            const int a_begin = v_in_arc_off(v);
            const int a_end = v_in_arc_off(v + 1);
            if (w_begin == w_end && a_begin == a_end) {
              return;
            }

            float best_at_r = at_r(v);
            float best_at_f = at_f(v);
            float best_sl_r = slew_r(v);
            float best_sl_f = slew_f(v);

            for (int w = w_begin; w < w_end; ++w) {
              const int u = wire_from_vertex(w);
              const float u_ar = at_r(u);
              const float u_af = at_f(u);
              if (u_ar > -kTimerValidThreshold) {
                const float cand = u_ar + wire_delay_r(w);
                if (cand > best_at_r) {
                  best_at_r = cand;
                }
                const float u_sr = slew_r(u);
                const float ws = wire_slew_r(w);
                const float cand_s
                    = (ws > 0.0f) ? Kokkos::sqrt(u_sr * u_sr + ws * ws) : u_sr;
                if (cand_s > best_sl_r) {
                  best_sl_r = cand_s;
                }
              }
              if (u_af > -kTimerValidThreshold) {
                const float cand = u_af + wire_delay_f(w);
                if (cand > best_at_f) {
                  best_at_f = cand;
                }
                const float u_sf = slew_f(u);
                const float ws = wire_slew_f(w);
                const float cand_s
                    = (ws > 0.0f) ? Kokkos::sqrt(u_sf * u_sf + ws * ws) : u_sf;
                if (cand_s > best_sl_f) {
                  best_sl_f = cand_s;
                }
              }
            }

            for (int a = a_begin; a < a_end; ++a) {
              const int u = arc_from_vertex(a);
              const uint8_t frf = arc_from_rf(a);
              const uint8_t trf = arc_to_rf(a);
              const float src_at = (frf == 0) ? at_r(u) : at_f(u);
              if (src_at <= -kTimerValidThreshold) {
                arc_delay(a) = 0.0f;
                continue;
              }
              const float src_sl = (frf == 0) ? slew_r(u) : slew_f(u);
              const int net_id = arc_out_net(a);
              const float cap = (net_id >= 0)
                                    ? ((trf == 0) ? net_load_cap_r(net_id)
                                                  : net_load_cap_f(net_id))
                                    : 0.0f;
              const int tpl = arc_tpl_id(a);
              float dly = 0.0f;
              float slw = 0.0f;
              if (tpl >= 0) {
                evalTemplateBilinear(tpl_slew_axes,
                                     tpl_cap_axes,
                                     tpl_delay_tables,
                                     tpl_slew_tables,
                                     tpl_n_slew(tpl),
                                     tpl_n_cap(tpl),
                                     tpl_slew_off(tpl),
                                     tpl_cap_off(tpl),
                                     tpl_tab_off(tpl),
                                     src_sl,
                                     cap,
                                     dly,
                                     slw);
              } else {
                dly = arc_fixed_delay(a);
                slw = arc_fixed_slew(a);
              }
              arc_delay(a) = dly;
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
              const float v_rf = rat_f(v);
              if (v_rr < kTimerValidThreshold) {
                const float cand = v_rr - out_wire_delay_r(w);
                if (cand < best_rr) {
                  best_rr = cand;
                }
              }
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
    Kokkos::fence();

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
    const auto tpl_n_slew = d_tpl_n_slew;
    const auto tpl_n_cap = d_tpl_n_cap;
    const auto tpl_slew_off = d_tpl_slew_off;
    const auto tpl_cap_off = d_tpl_cap_off;
    const auto tpl_tab_off = d_tpl_tab_off;
    const auto tpl_slew_axes = d_tpl_slew_axes;
    const auto tpl_cap_axes = d_tpl_cap_axes;
    const auto tpl_delay_tables = d_tpl_delay_tables;
    const auto tpl_slew_tables = d_tpl_slew_tables;

    Kokkos::parallel_for(
        "nldm_eval_single",
        Kokkos::RangePolicy<ExecSpace>(0, 1),
        KOKKOS_LAMBDA(const int) {
          float dly = 0.0f;
          float slw = 0.0f;
          evalTemplateBilinear(tpl_slew_axes,
                               tpl_cap_axes,
                               tpl_delay_tables,
                               tpl_slew_tables,
                               tpl_n_slew(template_id),
                               tpl_n_cap(template_id),
                               tpl_slew_off(template_id),
                               tpl_cap_off(template_id),
                               tpl_tab_off(template_id),
                               in_slew,
                               load_cap,
                               dly,
                               slw);
          d_out(0) = dly;
          d_out(1) = slw;
        });
    Kokkos::fence();

    std::vector<float> h_out;
    copyToHost(d_out, h_out);
    out_delay = h_out[0];
    out_slew = h_out[1];
    return true;
  }
};

}  // namespace sta::nldm
