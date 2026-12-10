// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Internal Kokkos-free host staging representation for LevelizedNldmTimer.
// Extracted from dbSta/OpenSTA in plain C++ (NldmGraphBuilder.cc) and uploaded
// once per topology build into Kokkos::View buffers (LevelizedNldmTimer.cc).

#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace sta {

class MinMax;
class Pin;
class Scene;
class Vertex;
class dbSta;

inline constexpr float kTimerInf = 1.0e30f;
inline constexpr float kTimerValidThreshold = 1.0e20f;

// Deduplicated 0D/1D/2D NLDM lookup tables in OpenSTA native SI units
// (seconds, Farads). Every template is normalized so axis1 is input transition
// (slew) and axis2 is total output capacitance (cap), with PVT scale factors
// already folded into the stored table entries.
//
// Storing variable-length axes and tables via flat CSR offsets supports
// arbitrary Liberty LUT dimensions (1x1, 1xN, Nx1, 7x7, 8x8, ...) without
// truncation or wasted padding, and extends cleanly to multi-variant K>1
// equivalent-cell tables for primal-dual sizing.
struct NldmTemplateHostData
{
  int num_templates = 0;

  // Per-template axis dimensions (1 means constant along that axis).
  std::vector<int32_t> n_slew;  // [num_templates]
  std::vector<int32_t> n_cap;   // [num_templates]

  // Offsets into flat axis/value arrays (size num_templates + 1).
  std::vector<int32_t> slew_axis_off;
  std::vector<int32_t> cap_axis_off;
  std::vector<int32_t> table_off;

  // Flat packed LUT arrays.
  std::vector<float> slew_axes;
  std::vector<float> cap_axes;
  std::vector<float> delay_tables;
  std::vector<float> slew_tables;
};

// Levelized CSR representation of the timing graph for atomic-free forward
// arrival/slew propagation and reverse-level required-time propagation.
struct LevelizedGraphHostData
{
  int num_vertices = 0;
  int num_nets = 0;
  int num_levels = 0;

  // Map OpenSTA Pin* -> dense vertex index (driver vertex if driver, else
  // load vertex). Kept on host for query readback.
  std::unordered_map<const Pin*, int32_t> pin_to_vertex;
  std::vector<const Vertex*> vertex_to_sta;

  // Per-vertex initial arrival/slew seeds (PIs, clock pins, tie roots).
  // Value is valid when > -kTimerValidThreshold.
  std::vector<float> seed_at_r;
  std::vector<float> seed_at_f;
  std::vector<float> seed_slew_r;
  std::vector<float> seed_slew_f;

  // Per-vertex endpoint required-time seeds (POs and sequential capture pins).
  // Value is valid when < kTimerValidThreshold.
  std::vector<float> seed_rat_r;
  std::vector<float> seed_rat_f;

  // Dense list of timing endpoint vertex indices.
  std::vector<int32_t> endpoint_vertices;

  // Per-net load capacitance: wire_cap + sum(sink pin cap).
  // Separate rise/fall arrays preserve exact Liberty rise/fall pin cap parity.
  std::vector<float> net_wire_cap_r;
  std::vector<float> net_wire_cap_f;
  std::vector<int32_t> net_sink_off;  // [num_nets + 1]
  std::vector<int32_t> net_sink_vertex;
  std::vector<float> vertex_pin_cap_r;  // [num_vertices]
  std::vector<float> vertex_pin_cap_f;  // [num_vertices]

  // Vertices grouped by topological level [0 .. num_levels - 1].
  // level_vertex_off[lvl] .. level_vertex_off[lvl + 1] indexes level_vertices.
  std::vector<int32_t> level_vertex_off;
  std::vector<int32_t> level_vertices;

  // Incoming wire edges per vertex (CSR over all vertices).
  // Each wire edge connects drvr_vertex -> load_vertex on a single net with
  // pre-extracted Elmore delay and RSS slew degradation coefficient.
  std::vector<int32_t> v_in_wire_off;  // [num_vertices + 1]
  std::vector<int32_t> wire_from_vertex;
  std::vector<float> wire_delay_r;
  std::vector<float> wire_delay_f;
  // Slew wire multiplier (e.g., 0.0 when lumped-cap / exact OpenSTA wire slew
  // matches driver slew, or Elmore RSS coefficient when RC wire delay > 0).
  std::vector<float> wire_slew_r;
  std::vector<float> wire_slew_f;

  // Outgoing wire edges per vertex (CSR over all vertices) for atomic-free
  // backward RAT propagation.
  std::vector<int32_t> v_out_wire_off;  // [num_vertices + 1]
  std::vector<int32_t> out_wire_to_vertex;
  std::vector<float> out_wire_delay_r;
  std::vector<float> out_wire_delay_f;

  // Incoming cell / sequential-launch directed transition arcs per vertex.
  // Each entry represents one (from_rf -> to_rf) TimingArc with a shared
  // template index tpl_id (or tpl_id == -1 for constant/annotated arcs).
  std::vector<int32_t> v_in_arc_off;  // [num_vertices + 1]
  std::vector<int32_t> arc_from_vertex;
  std::vector<int32_t> arc_out_net;  // -1 if floating output pin
  std::vector<int32_t> arc_tpl_id;   // -1 if fixed_delay/fixed_slew fallback
  std::vector<uint8_t> arc_from_rf;  // 0 = rise, 1 = fall
  std::vector<uint8_t> arc_to_rf;    // 0 = rise, 1 = fall
  std::vector<float> arc_fixed_delay;
  std::vector<float> arc_fixed_slew;

  // Outgoing cell / sequential-launch directed transition arcs per vertex
  // for atomic-free backward RAT propagation. Each entry stores the index
  // into the forward arc arrays so backward RAT reads the computed arc delay.
  std::vector<int32_t> v_out_arc_off;  // [num_vertices + 1]
  std::vector<int32_t> out_arc_to_vertex;
  std::vector<int32_t> out_arc_fwd_idx;
  std::vector<uint8_t> out_arc_from_rf;
  std::vector<uint8_t> out_arc_to_rf;

  NldmTemplateHostData templates;
};

// Extract deduplicated NLDM templates and levelized CSR timing graph from
// live dbSta state.
LevelizedGraphHostData buildLevelizedNldmGraph(dbSta* sta,
                                               const Scene* scene,
                                               const MinMax* min_max);

}  // namespace sta
