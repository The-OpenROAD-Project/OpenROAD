// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Kokkos-free host data structures shared between PrimalDualGraphBuilder
// (plain C++ over Resizer/dbSta) and PrimalDualSolver (Kokkos CPU/GPU).

#pragma once

#include <cstdint>
#include <vector>

namespace rsz {

inline constexpr float kPdTimerInf = 1.0e30f;
inline constexpr float kPdValidThreshold = 1.0e20f;

enum class PrimalDualBackend
{
  // Use GPU when compiled with --config=gpu and ENABLE_GPU is not disabled;
  // otherwise run on Kokkos host backend (OpenMP / Serial).
  kAuto,
  // Always execute on Kokkos host backend (OpenMP / Serial).
  kCpu,
  // Execute on Kokkos CUDA backend when compiled with --config=gpu (even if
  // ENABLE_GPU is disabled); falls back to CPU when built without --config=gpu.
  kGpu,
};

struct PrimalDualConfig
{
  int num_steps = 40;
  int dual_update_interval = 5;
  int checkpoint_interval = 10;
  int kkt_polish_iters = 2;
  int erc_repair_iters = 5;

  // Adam primal learning rate and temperature / simplex-sharpening schedule.
  float lr = 0.30f;
  float tau_start = 1.0f;
  float tau_end = 0.05f;
  float beta_prox_max = 14.0f;

  // Objective weights (dimensionless, normalized by initial design scales).
  float w_tns = 80.0f;
  float w_wns = 6.0f;
  float w_leak = 40.0f;
  float w_dyn_cap = 40.0f;

  // Augmented-Lagrangian ERC guardbands and dual ascent parameters.
  float cap_guard = 0.88f;
  float slew_guard = 0.86f;
  float dual_lr = 1.5f;
  float dual_max = 80.0f;
  float rho_cap = 8.0f;
  float rho_slew = 8.0f;

  // Setup slack target margin (seconds; positive requires extra margin).
  float setup_slack_margin = 0.0f;
};

// Deduplicated 0D/1D/2D NLDM lookup tables in OpenSTA native SI units
// (seconds, Farads), normalized so axis1 is input slew and axis2 is load cap.
struct PrimalDualTemplateData
{
  int num_templates = 0;

  std::vector<int32_t> n_slew;
  std::vector<int32_t> n_cap;
  std::vector<int32_t> slew_axis_off;
  std::vector<int32_t> cap_axis_off;
  std::vector<int32_t> table_off;

  std::vector<float> slew_axes;
  std::vector<float> cap_axes;
  std::vector<float> delay_tables;
  std::vector<float> slew_tables;
};

// Complete CSR graph and per-candidate parameter pack for the Kokkos solver.
// Every adjacency table is pre-transposed on host so both forward and reverse
// levelized sweeps run with zero atomics and deterministic results.
struct PrimalDualGraphData
{
  int num_vertices = 0;
  int num_nets = 0;
  int num_levels = 0;
  int num_sizable = 0;
  int num_drv_checks = 0;

  // Reference clock period (seconds) for dimensionless WNS scaling.
  float clock_period_sec = 1.0e-9f;

  // Sizable instances and their CSR candidate lists (size num_sizable + 1).
  std::vector<int32_t> inst_cand_off;
  std::vector<int32_t> inst_init_k;
  // Per-candidate leakage-equivalent cost and area (size total_cands).
  std::vector<float> cand_leakage;
  std::vector<float> cand_area;
  // Fixed baseline leakage (non-sizable cells) for stable normalization.
  float fixed_leakage = 0.0f;

  // Per-vertex seeds (seconds) and max-slew limits (seconds, 0 = none).
  std::vector<float> seed_at_r;
  std::vector<float> seed_at_f;
  std::vector<float> seed_slew_r;
  std::vector<float> seed_slew_f;
  std::vector<float> seed_rat_r;
  std::vector<float> seed_rat_f;
  std::vector<float> vertex_max_slew;
  std::vector<int32_t> endpoint_vertices;

  // Per-net capacitance model: wire cap + fixed sink caps + sizable sink caps.
  std::vector<float> net_wire_cap_r;
  std::vector<float> net_wire_cap_f;
  std::vector<int32_t> net_sink_off;
  std::vector<int32_t> net_sink_vertex;
  std::vector<float> vertex_pin_cap_r;
  std::vector<float> vertex_pin_cap_f;
  // For each vertex: -1 if fixed, else sizable instance index [0, num_sizable).
  std::vector<int32_t> vertex_sizable_inst;
  // For each sizable sink vertex: offset into sink_cand_cap_r/f (length K_i),
  // or -1 if the vertex is fixed or not a sizable input pin.
  std::vector<int32_t> vertex_sink_cap_off;
  std::vector<float> sink_cand_cap_r;
  std::vector<float> sink_cand_cap_f;

  // Driver max-cap checks (sizable drivers have drv_sidx >= 0 with K_i
  // candidate limits; non-sizable drivers driving sizable sinks have
  // drv_sidx == -1 with a single scalar limit in drv_cand_maxcap).
  std::vector<int32_t> drv_sidx;
  std::vector<int32_t> drv_net;
  std::vector<int32_t> drv_maxcap_off;
  std::vector<float> drv_cand_maxcap;

  // Topological levels [0 .. num_levels - 1].
  std::vector<int32_t> level_vertex_off;
  std::vector<int32_t> level_vertices;

  // Incoming & outgoing wire edges (CSR over vertices).
  std::vector<int32_t> v_in_wire_off;
  std::vector<int32_t> wire_from_vertex;
  std::vector<float> wire_delay_r;
  std::vector<float> wire_delay_f;
  std::vector<float> wire_slew_r;
  std::vector<float> wire_slew_f;

  std::vector<int32_t> v_out_wire_off;
  std::vector<int32_t> out_wire_to_vertex;
  std::vector<int32_t> out_wire_fwd_idx;

  // Incoming cell arcs (CSR over vertices).
  // For a fixed arc (arc_sizable_inst == -1), arc_tpl_off holds a single
  // template id (or -1 for fixed_delay/fixed_slew fallback).
  // For a sizable arc (arc_sizable_inst >= 0), arc_tpl_off indexes K_i
  // template ids in arc_cand_tpl_ids.
  std::vector<int32_t> v_in_arc_off;
  std::vector<int32_t> arc_from_vertex;
  std::vector<int32_t> arc_to_vertex;
  std::vector<int32_t> arc_out_net;
  std::vector<int32_t> arc_sizable_inst;
  std::vector<int32_t> arc_tpl_off;
  std::vector<uint8_t> arc_from_rf;
  std::vector<uint8_t> arc_to_rf;
  std::vector<float> arc_fixed_delay;
  std::vector<float> arc_fixed_slew;
  std::vector<int32_t> arc_cand_tpl_ids;

  // Outgoing cell arcs (CSR over vertices) for atomic-free reverse adjoint.
  std::vector<int32_t> v_out_arc_off;
  std::vector<int32_t> out_arc_to_vertex;
  std::vector<int32_t> out_arc_fwd_idx;

  // Per-net driven cell arcs (CSR over nets) for atomic-free dL/dC_net.
  std::vector<int32_t> net_drv_arc_off;
  std::vector<int32_t> net_drv_arc_idx;

  // Per-sizable-instance owned arcs, sink pins, and driver cap checks for
  // atomic-free dL/dw accumulation.
  std::vector<int32_t> inst_arc_off;
  std::vector<int32_t> inst_arc_idx;
  std::vector<int32_t> inst_sink_off;
  std::vector<int32_t> inst_sink_vertex;
  std::vector<int32_t> inst_sink_net;
  std::vector<int32_t> inst_drv_off;
  std::vector<int32_t> inst_drv_idx;

  PrimalDualTemplateData templates;
};

struct PrimalDualMetrics
{
  float wns = 0.0f;
  float tns = 0.0f;
  float total_leakage = 0.0f;
  float total_cap = 0.0f;
  float cap_violation = 0.0f;
  float slew_violation = 0.0f;
  float loss = 0.0f;
  int violating_endpoints = 0;
};

struct PrimalDualResult
{
  std::vector<int32_t> best_k;
  PrimalDualMetrics init_metrics;
  PrimalDualMetrics final_metrics;
  int steps_run = 0;
  int kkt_passes_accepted = 0;
  int cells_changed = 0;
};

}  // namespace rsz
