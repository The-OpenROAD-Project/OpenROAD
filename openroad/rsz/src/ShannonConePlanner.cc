// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors
//
// Pure-CPU, worker-safe Shannon cofactoring, synthesis, and Liberty delay
// estimation. Intentionally includes no dbSta, dbNetwork, Graph, or OpenDB
// netlist headers so worker-thread safety is enforced at compile time.

#include "ShannonConePlanner.hh"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "OptimizerTypes.hh"
#include "ShannonCellIndex.hh"
#include "odb/geom.h"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/TimingRole.hh"

namespace rsz {

namespace {

// Upper bound on cofactor gates: 2 * kMaxShannonConeGates.
constexpr int kMaxPlannedGates = 2 * kMaxShannonConeGates;
// Fits kMaxPlannedGates + 3 (2 inverters + MUX2I) inside a 32-bit mask.
constexpr int kMaxEvalGates = 32;
// Upper bound on boundary inputs across an extracted cone.
constexpr int kMaxConeBoundaryInputs
    = kMaxShannonConeGates * kMaxShannonConeGateInputs;
constexpr float kScoreTieEpsSeconds = 2.0e-12f;

// Standard small truth tables (bit r = output for input assignment r).
constexpr uint16_t kTtInv = 0b01u;      // !a
constexpr uint16_t kTtBuf = 0b10u;      //  a
constexpr uint16_t kTtAnd2 = 0b1000u;   //  a & b
constexpr uint16_t kTtOr2 = 0b1110u;    //  a | b
constexpr uint16_t kTtAnd2b = 0b0100u;  // !a & b
constexpr uint16_t kTtOr2b = 0b1101u;   // !a | b
constexpr uint16_t kTtAo22 = 0xF888u;   // (a & b) | (c & d)

constexpr ShannonSignalRef kLateSig{.kind = ShannonSignalRef::Kind::kLateNet};

// Stack-allocated small signal list (<= 5 cone gate inputs) to avoid heap
// allocations on worker threads.
struct SignalList
{
  std::array<ShannonSignalRef, kMaxShannonConeGateInputs> data{};
  int size{0};

  auto begin() { return data.begin(); }
  auto end() { return data.begin() + size; }

  void push_back(const ShannonSignalRef& signal) { data[size++] = signal; }
  void erase_at(const int idx)
  {
    std::shift_left(begin() + idx, end(), 1);
    --size;
  }
};

// RAII rollback guard for speculative root/inverter probes appended to `gates`.
struct ScopedGateCount
{
  std::vector<ShannonGate>& gates;
  size_t saved_size;
  explicit ScopedGateCount(std::vector<ShannonGate>& target_gates)
      : gates(target_gates), saved_size(target_gates.size())
  {
  }
  ~ScopedGateCount() { gates.resize(saved_size); }
};

struct PlannedLoads
{
  std::array<float, kMaxEvalGates> gate_load_cap{};
  float late_cap_delta{0.0f};
  std::array<float, kMaxConeBoundaryInputs> boundary_cap_delta{};
};

// === Liberty helpers (worker-safe) ==========================================

const sta::LibertyCell* sceneLibertyCell(const sta::LibertyCell* cell,
                                         const int scene_liberty_index)
{
  if (cell == nullptr) {
    return nullptr;
  }
  // OpenSTA lacks a const overload on LibertyCell::sceneCell(), but its
  // implementation only reads an immutable vector, so const_cast is
  // worker-safe. Single-corner cells already return `this`; nullptr indicates
  // the cell is absent from `scene_liberty_index` and must be rejected.
  return const_cast<sta::LibertyCell*>(cell)->sceneCell(scene_liberty_index);
}

const sta::LibertyPort* sceneLibertyPort(const sta::LibertyPort* port,
                                         const int scene_liberty_index)
{
  return port != nullptr ? port->scenePort(scene_liberty_index) : nullptr;
}

bool worstArcDelayAndSlew(const sta::LibertyCell* scene_cell,
                          const sta::LibertyPort* from_port,
                          const sta::LibertyPort* to_port,
                          const sta::Pvt* pvt,
                          const float input_slew,
                          const float load_cap,
                          float& worst_delay,
                          float& worst_out_slew)
{
  bool found = false;
  worst_delay = 0.0f;
  worst_out_slew = 0.0f;
  for (const sta::TimingArcSet* arc_set :
       scene_cell->timingArcSets(from_port, to_port)) {
    if (arc_set->role()->isTimingCheck()) {
      continue;
    }
    const sta::TimingModel* prev_model = nullptr;
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      const sta::TimingModel* raw_model = arc->model();
      if (raw_model == prev_model) {
        continue;
      }
      prev_model = raw_model;
      const auto* model = dynamic_cast<const sta::GateTimingModel*>(raw_model);
      if (model == nullptr) {
        continue;
      }
      float arc_delay = 0.0f;
      float arc_slew = 0.0f;
      model->gateDelay(pvt, input_slew, load_cap, arc_delay, arc_slew);
      if (!std::isfinite(arc_delay) || !std::isfinite(arc_slew)) {
        return false;
      }
      worst_delay = found ? std::max(worst_delay, arc_delay) : arc_delay;
      worst_out_slew = found ? std::max(worst_out_slew, arc_slew) : arc_slew;
      found = true;
    }
  }
  return found;
}

// === Boolean cofactoring helpers ============================================

uint32_t restrictTruthTable(
    const ShannonConeGate& cone_gate,
    const std::array<ShannonSignalRef, kMaxShannonConeGates>& gate_outputs,
    const ShannonSignalRef& late_const,
    SignalList& unique_signals)
{
  const int orig_num_inputs = cone_gate.gate.num_inputs;
  const uint32_t orig_tt = cone_gate.truth_table;
  unique_signals.size = 0;
  uint32_t const_ones_mask = 0;
  std::array<uint32_t, kMaxShannonConeGateInputs> var_orig_mask{};
  for (int i = 0; i < orig_num_inputs; ++i) {
    const ShannonSignalRef& raw_ref = cone_gate.gate.inputs[i];
    ShannonSignalRef signal = raw_ref;
    if (raw_ref.kind == ShannonSignalRef::Kind::kGate) {
      signal = gate_outputs[raw_ref.index];
    } else if (raw_ref.kind == ShannonSignalRef::Kind::kLateNet) {
      signal = late_const;
    }
    if (signal.isConst()) {
      if (signal.kind == ShannonSignalRef::Kind::kConst1) {
        const_ones_mask |= (1u << static_cast<unsigned>(i));
      }
      continue;
    }
    const auto it = std::ranges::find(unique_signals, signal);
    const int var_idx = static_cast<int>(it - unique_signals.begin());
    if (it == unique_signals.end()) {
      unique_signals.push_back(signal);
    }
    var_orig_mask[var_idx] |= (1u << static_cast<unsigned>(i));
  }

  if (unique_signals.size == orig_num_inputs) {
    return orig_tt;
  }

  const uint32_t new_rows = 1u << static_cast<unsigned>(unique_signals.size);
  uint32_t new_tt = 0;
  for (uint32_t new_row = 0; new_row < new_rows; ++new_row) {
    uint32_t orig_row = const_ones_mask;
    for (int var_idx = 0; var_idx < unique_signals.size; ++var_idx) {
      if (((new_row >> static_cast<unsigned>(var_idx)) & 1u) != 0u) {
        orig_row |= var_orig_mask[var_idx];
      }
    }
    if (((orig_tt >> orig_row) & 1u) != 0u) {
      new_tt |= (1u << new_row);
    }
  }
  return new_tt;
}

// Removes variables that do not affect the output. For variable `var`, rows
// with var=0 and var=1 sit `stride = 2^var` bits apart; if both halves match
// on `low_mask` (all var=0 rows), the variable is redundant and the var=0
// chunks are packed contiguously.
void pruneUnusedVars(uint32_t& truth_table, SignalList& unique_signals)
{
  const uint32_t mask = ShannonCellIndex::fullMask(unique_signals.size);
  if (truth_table == 0u || truth_table == mask) {
    truth_table &= 1u;
    unique_signals.size = 0;
    return;
  }
  for (int var = unique_signals.size - 1; var >= 0; --var) {
    const int num_vars = unique_signals.size;
    const uint32_t stride = 1u << static_cast<unsigned>(var);
    const uint32_t low_mask = (~ShannonCellIndex::variableMask(var, num_vars))
                              & ShannonCellIndex::fullMask(num_vars);
    if (((truth_table ^ (truth_table >> stride)) & low_mask) != 0u) {
      continue;
    }
    const uint32_t chunk_mask = (1u << stride) - 1u;
    const uint32_t half_rows = 1u << static_cast<unsigned>(num_vars - 1);
    uint32_t compacted = 0;
    for (uint32_t dst = 0; dst < half_rows; dst += stride) {
      compacted |= ((truth_table >> (2u * dst)) & chunk_mask) << dst;
    }
    truth_table = compacted;
    unique_signals.erase_at(var);
  }
}

ShannonSignalRef appendPlannedGate(std::vector<ShannonGate>& planned_gates,
                                   const ShannonGate& gate)
{
  const auto same_gate = [&](const ShannonGate& existing) {
    return existing.cell == gate.cell && existing.num_inputs == gate.num_inputs
           && existing.input_ports == gate.input_ports
           && existing.inputs == gate.inputs;
  };
  if (const auto it = std::ranges::find_if(planned_gates, same_gate);
      it != planned_gates.end()) {
    return {
        .kind = ShannonSignalRef::Kind::kGate,
        .index = static_cast<int>(it - planned_gates.begin()),
    };
  }
  const int idx = static_cast<int>(planned_gates.size());
  planned_gates.push_back(gate);
  return {.kind = ShannonSignalRef::Kind::kGate, .index = idx};
}

// Canonicalizes (input_ports[i], inputs[i]) by port pointer so identical
// asymmetric gates synthesized with different input orders deduplicate in
// appendPlannedGate().
void canonicalizeGatePinOrder(ShannonGate& gate)
{
  for (int i = 1; i < gate.num_inputs; ++i) {
    sta::LibertyPort* port = gate.input_ports[i];
    const ShannonSignalRef input = gate.inputs[i];
    int j = i - 1;
    while (j >= 0 && gate.input_ports[j] > port) {
      gate.input_ports[j + 1] = gate.input_ports[j];
      gate.inputs[j + 1] = gate.inputs[j];
      --j;
    }
    gate.input_ports[j + 1] = port;
    gate.inputs[j + 1] = input;
  }
}

ShannonGate makeGate(const ShannonCellMatch& match,
                     const std::span<const ShannonSignalRef> inputs,
                     const odb::Point& loc)
{
  ShannonGate gate{
      .cell = match.cell,
      .out_port = match.out_port,
      .num_inputs = match.num_inputs,
      .loc = loc,
  };
  std::ranges::copy_n(
      match.input_ports.begin(), match.num_inputs, gate.input_ports.begin());
  std::ranges::copy(inputs, gate.inputs.begin());
  canonicalizeGatePinOrder(gate);
  return gate;
}

ShannonGate makeMuxGate(const ShannonMuxCell& mux,
                        const ShannonSignalRef& data0,
                        const ShannonSignalRef& data1,
                        const ShannonSignalRef& sel,
                        const odb::Point& loc)
{
  return {
      .cell = mux.cell,
      .out_port = mux.out_port,
      .input_ports = {mux.data0_port, mux.data1_port, mux.sel_port},
      .inputs = {data0, data1, sel},
      .num_inputs = 3,
      .loc = loc,
  };
}

// Synthesizes cofactor F(late_net = late_val) by appending shared gates to
// `planned_gates` (called twice on the same vector so F0 and F1 share common
// sub-gates via appendPlannedGate).
std::optional<ShannonSignalRef> buildCofactor(
    const ShannonConeSnapshot& snapshot,
    const ShannonCellIndex& cell_index,
    const bool late_val,
    const bool prefer_smallest_area,
    std::vector<ShannonGate>& planned_gates)
{
  const int num_cone_gates = static_cast<int>(snapshot.gates.size());
  const ShannonSignalRef late_const = {
      .kind = late_val ? ShannonSignalRef::Kind::kConst1
                       : ShannonSignalRef::Kind::kConst0,
  };

  std::array<ShannonSignalRef, kMaxShannonConeGates> gate_outputs{};
  for (int gate_idx = 0; gate_idx < num_cone_gates; ++gate_idx) {
    const ShannonConeGate& cone_gate = snapshot.gates[gate_idx];
    SignalList unique_signals;
    uint32_t truth_table = restrictTruthTable(
        cone_gate, gate_outputs, late_const, unique_signals);
    pruneUnusedVars(truth_table, unique_signals);

    const int arity = unique_signals.size;
    if (arity == 0) {
      gate_outputs[gate_idx] = {
          .kind = truth_table != 0u ? ShannonSignalRef::Kind::kConst1
                                    : ShannonSignalRef::Kind::kConst0,
      };
      continue;
    }
    if (arity == 1 && truth_table == kTtBuf) {
      gate_outputs[gate_idx] = unique_signals.data[0];
      continue;
    }

    ShannonGate gate;
    if (arity > kMaxIndexedTruthTableInputs) {
      // Unmodified 5-input gate (no inputs folded, deduplicated, or pruned):
      // reuse the original cell in port order if it is not dont_use.
      if (cone_gate.dont_use) {
        return std::nullopt;
      }
      gate = cone_gate.gate;
      gate.inputs = unique_signals.data;
      canonicalizeGatePinOrder(gate);
    } else {
      const auto found = cell_index.findCell(arity,
                                             static_cast<uint16_t>(truth_table),
                                             cone_gate.drive_resistance,
                                             prefer_smallest_area);
      if (!found.has_value()) {
        return std::nullopt;
      }
      gate = makeGate(*found,
                      std::span(unique_signals.data).first(arity),
                      cone_gate.gate.loc);
    }

    gate_outputs[gate_idx] = appendPlannedGate(planned_gates, gate);
  }

  return gate_outputs[num_cone_gates - 1];
}

// Compacts `gates` to only gates reachable backward from `root_gate_idx` into
// `out_gates`. Because `gates` is topologically ordered (input.index < i), the
// compacted root is always `out_gates.back()`.
void pruneDeadPlannedGates(const std::vector<ShannonGate>& gates,
                           const int root_gate_idx,
                           std::vector<ShannonGate>& out_gates)
{
  assert(root_gate_idx >= 0 && root_gate_idx < static_cast<int>(gates.size()));
  out_gates.clear();

  uint32_t reachable = uint32_t{1} << static_cast<unsigned>(root_gate_idx);
  for (int i = root_gate_idx; i >= 0; --i) {
    if (((reachable >> static_cast<unsigned>(i)) & 1u) == 0u) {
      continue;
    }
    for (int pin_idx = 0; pin_idx < gates[i].num_inputs; ++pin_idx) {
      const ShannonSignalRef& input_ref = gates[i].inputs[pin_idx];
      if (input_ref.kind == ShannonSignalRef::Kind::kGate) {
        reachable |= (uint32_t{1} << static_cast<unsigned>(input_ref.index));
      }
    }
  }

  std::array<int, kMaxEvalGates> old_to_new{};
  for (int i = 0; i <= root_gate_idx; ++i) {
    if (((reachable >> static_cast<unsigned>(i)) & 1u) == 0u) {
      continue;
    }
    old_to_new[i] = static_cast<int>(out_gates.size());
    ShannonGate compacted_gate = gates[i];
    for (int pin_idx = 0; pin_idx < compacted_gate.num_inputs; ++pin_idx) {
      if (compacted_gate.inputs[pin_idx].kind
          == ShannonSignalRef::Kind::kGate) {
        compacted_gate.inputs[pin_idx].index
            = old_to_new[compacted_gate.inputs[pin_idx].index];
      }
    }
    out_gates.push_back(compacted_gate);
  }
}

// === Delay & side-loss evaluation helpers ===================================

float elmoreWireDelay(const ShannonConeSnapshot& snapshot,
                      const odb::Point& from,
                      const odb::Point& to,
                      const float load_cap)
{
  const auto hpwl = odb::Point::manhattanDistance(from, to);
  return 0.5f * snapshot.wire_res_per_dbu * static_cast<float>(hpwl) * load_cap;
}

// Accumulates internal gate pin caps and net bounding boxes (and late/boundary
// input cap deltas when `track_external_caps` is true). Returns false if any
// input port is missing from `scene_liberty_index`.
bool accumulateConePinCaps(const ShannonConeSnapshot& snapshot,
                           const std::span<const ShannonGate> gates,
                           const bool track_external_caps,
                           PlannedLoads& loads,
                           std::array<odb::Rect, kMaxEvalGates>& bboxes)
{
  const int num_gates = static_cast<int>(gates.size());
  const int num_boundaries = static_cast<int>(snapshot.boundary_inputs.size());
  std::fill_n(loads.gate_load_cap.begin(), num_gates, 0.0f);
  for (int i = 0; i < num_gates; ++i) {
    bboxes[i] = odb::Rect(gates[i].loc, gates[i].loc);
  }
  if (track_external_caps) {
    loads.late_cap_delta = -snapshot.late_input.orig_cone_cap;
    for (int idx = 0; idx < num_boundaries; ++idx) {
      loads.boundary_cap_delta[idx]
          = -snapshot.boundary_inputs[idx].orig_cone_cap;
    }
  }

  for (int i = 0; i < num_gates; ++i) {
    const ShannonGate& gate = gates[i];
    for (int pin_idx = 0; pin_idx < gate.num_inputs; ++pin_idx) {
      const sta::LibertyPort* scene_in_port = sceneLibertyPort(
          gate.input_ports[pin_idx], snapshot.scene_liberty_index);
      if (scene_in_port == nullptr) {
        return false;
      }
      const float pin_cap = scene_in_port->capacitance();
      const ShannonSignalRef& input_ref = gate.inputs[pin_idx];
      switch (input_ref.kind) {
        case ShannonSignalRef::Kind::kGate:
          loads.gate_load_cap[input_ref.index] += pin_cap;
          bboxes[input_ref.index].merge(gate.loc);
          break;
        case ShannonSignalRef::Kind::kLateNet:
          if (track_external_caps) {
            loads.late_cap_delta += pin_cap;
          }
          break;
        case ShannonSignalRef::Kind::kBoundaryInput:
          if (track_external_caps) {
            loads.boundary_cap_delta[input_ref.index] += pin_cap;
          }
          break;
        case ShannonSignalRef::Kind::kConst0:
        case ShannonSignalRef::Kind::kConst1:
          break;
      }
    }
  }
  return true;
}

float hpwlWireCap(const ShannonConeSnapshot& snapshot, const odb::Rect& bbox)
{
  const int64_t hpwl
      = static_cast<int64_t>(bbox.dx()) + static_cast<int64_t>(bbox.dy());
  return snapshot.wire_cap_per_dbu * static_cast<float>(hpwl);
}

bool portWithinMaxCap(const ShannonConeSnapshot& snapshot,
                      const sta::LibertyPort* scene_out_port,
                      const float load_cap)
{
  if (scene_out_port == nullptr || !(load_cap <= snapshot.design_max_cap)) {
    return false;
  }
  float cap_limit = 0.0f;
  bool exists = false;
  scene_out_port->capacitanceLimit(sta::MinMax::max(), cap_limit, exists);
  if (!exists) {
    scene_out_port->libertyLibrary()->defaultMaxCapacitance(cap_limit, exists);
  }
  return !exists || load_cap <= cap_limit;
}

bool computeOriginalConeLoads(const ShannonConeSnapshot& snapshot,
                              const std::span<const ShannonGate> orig_gates,
                              PlannedLoads& loads)
{
  const int num_gates = static_cast<int>(orig_gates.size());
  std::array<odb::Rect, kMaxEvalGates> bboxes;
  if (!accumulateConePinCaps(
          snapshot, orig_gates, /*track_external_caps=*/false, loads, bboxes)) {
    return false;
  }
  for (int i = 0; i < num_gates; ++i) {
    if (i == num_gates - 1 || !snapshot.gates[i].will_delete) {
      loads.gate_load_cap[i] = snapshot.gates[i].orig_load_cap;
    } else {
      loads.gate_load_cap[i] += hpwlWireCap(snapshot, bboxes[i]);
    }
  }
  return true;
}

bool computePlannedConeLoads(const ShannonConeSnapshot& snapshot,
                             const std::span<const ShannonGate> gates,
                             PlannedLoads& loads)
{
  const int num_gates = static_cast<int>(gates.size());
  std::array<odb::Rect, kMaxEvalGates> bboxes;
  if (!accumulateConePinCaps(
          snapshot, gates, /*track_external_caps=*/true, loads, bboxes)) {
    return false;
  }

  for (int i = 0; i < num_gates; ++i) {
    if (i == num_gates - 1) {
      loads.gate_load_cap[i] = snapshot.rootLoadCap();
    } else {
      loads.gate_load_cap[i] += hpwlWireCap(snapshot, bboxes[i]);
    }
    const sta::LibertyPort* scene_out_port
        = sceneLibertyPort(gates[i].out_port, snapshot.scene_liberty_index);
    if (!portWithinMaxCap(snapshot, scene_out_port, loads.gate_load_cap[i])) {
      return false;
    }
  }

  if (!(loads.late_cap_delta <= snapshot.late_input.loads->cap_headroom)) {
    return false;
  }
  const int num_boundaries = static_cast<int>(snapshot.boundary_inputs.size());
  for (int idx = 0; idx < num_boundaries; ++idx) {
    if (!(loads.boundary_cap_delta[idx]
          <= snapshot.boundary_inputs[idx].loads->cap_headroom)) {
      return false;
    }
  }
  return true;
}

std::optional<float> propagatePlannedTiming(
    const ShannonConeSnapshot& snapshot,
    const std::span<const ShannonGate> gates,
    const PlannedLoads& loads)
{
  const int num_gates = static_cast<int>(gates.size());
  std::array<float, kMaxEvalGates> gate_arrival{};
  std::array<float, kMaxEvalGates> gate_slew{};

  for (int gate_idx = 0; gate_idx < num_gates; ++gate_idx) {
    const ShannonGate& gate = gates[gate_idx];
    const sta::LibertyCell* scene_cell
        = sceneLibertyCell(gate.cell, snapshot.scene_liberty_index);
    const sta::LibertyPort* scene_out_port
        = sceneLibertyPort(gate.out_port, snapshot.scene_liberty_index);
    if (scene_cell == nullptr || scene_out_port == nullptr) {
      return std::nullopt;
    }

    float max_arr = -std::numeric_limits<float>::infinity();
    float max_slew = 0.0f;
    for (int pin_idx = 0; pin_idx < gate.num_inputs; ++pin_idx) {
      const sta::LibertyPort* scene_in_port = sceneLibertyPort(
          gate.input_ports[pin_idx], snapshot.scene_liberty_index);
      const ShannonSignalRef& input_ref = gate.inputs[pin_idx];
      float in_arr = 0.0f;
      float in_slew = 0.0f;
      if (input_ref.kind == ShannonSignalRef::Kind::kGate) {
        in_arr = gate_arrival[input_ref.index]
                 + elmoreWireDelay(snapshot,
                                   gates[input_ref.index].loc,
                                   gate.loc,
                                   loads.gate_load_cap[input_ref.index]);
        in_slew = gate_slew[input_ref.index];
      } else {
        const bool is_late
            = (input_ref.kind == ShannonSignalRef::Kind::kLateNet);
        const ShannonBoundaryInput& boundary_input
            = is_late ? snapshot.late_input
                      : snapshot.boundary_inputs[input_ref.index];
        const float cap_delta = is_late
                                    ? loads.late_cap_delta
                                    : loads.boundary_cap_delta[input_ref.index];
        in_arr = boundary_input.arrival
                 + boundary_input.drive_res * std::max(cap_delta, 0.0f)
                 + elmoreWireDelay(snapshot,
                                   boundary_input.loads->loc,
                                   gate.loc,
                                   scene_in_port->capacitance());
        in_slew = boundary_input.slew;
      }
      if (!std::isfinite(in_arr) || !std::isfinite(in_slew)) {
        return std::nullopt;
      }
      float arc_delay = 0.0f;
      float arc_slew = 0.0f;
      if (!worstArcDelayAndSlew(scene_cell,
                                scene_in_port,
                                scene_out_port,
                                snapshot.pvt,
                                in_slew,
                                loads.gate_load_cap[gate_idx],
                                arc_delay,
                                arc_slew)) {
        return std::nullopt;
      }
      max_arr = std::max(max_arr, in_arr + arc_delay);
      max_slew = std::max(max_slew, arc_slew);
    }

    gate_arrival[gate_idx] = max_arr;
    gate_slew[gate_idx] = max_slew;
  }
  return gate_arrival[num_gates - 1];
}

// Re-evaluates the original cone with the same Liberty/Elmore model used for
// candidate plans so systematic modeling bias vs. live STA cancels out.
float evaluateOriginalConeModel(const ShannonConeSnapshot& snapshot)
{
  const int num_gates = static_cast<int>(snapshot.gates.size());
  std::array<ShannonGate, kMaxShannonConeGates> orig_gates;
  for (int i = 0; i < num_gates; ++i) {
    orig_gates[i] = snapshot.gates[i].gate;
  }
  const auto span = std::span(orig_gates).first(num_gates);
  PlannedLoads loads;
  if (!computeOriginalConeLoads(snapshot, span, loads)) {
    return snapshot.root_arrival;
  }
  return propagatePlannedTiming(snapshot, span, loads)
      .value_or(snapshot.root_arrival);
}

void chargeBoundarySideLoss(const ShannonConeSnapshot& snapshot,
                            const ShannonBoundaryInput& boundary_input,
                            const float cap_delta,
                            float& side_loss,
                            float& min_side_slack_after)
{
  const float delay_delta
      = boundary_input.loads->max_drive_res * std::max(cap_delta, 0.0f);
  if (delay_delta <= 0.0f) {
    return;
  }
  min_side_slack_after = std::min(min_side_slack_after,
                                  boundary_input.min_side_slack - delay_delta);
  const float margin = snapshot.side_slack_rules.slack_margin;
  if (boundary_input.min_weighted_slack - delay_delta >= margin) {
    return;
  }
  // `side_loads` is sorted ascending by slack, so once slack_after reaches
  // `margin`, no subsequent load can contribute side loss.
  for (const SideLoad& load : boundary_input.loads->side_loads) {
    const float slack_after = load.slack - delay_delta;
    if (slack_after >= margin) {
      break;
    }
    if (load.weight <= 0.0f
        || std::ranges::find(snapshot.deleted_input_pins, load.pin)
               != snapshot.deleted_input_pins.end()) {
      continue;
    }
    side_loss += (std::min(load.slack, margin) - slack_after) * load.weight;
  }
}

bool evaluatePlan(const ShannonConeSnapshot& snapshot,
                  const float orig_model_arrival,
                  PlannedLoads& scratch_loads,
                  ShannonPlan& plan)
{
  if (!computePlannedConeLoads(snapshot, plan.gates, scratch_loads)) {
    return false;
  }
  const auto arrival
      = propagatePlannedTiming(snapshot, plan.gates, scratch_loads);
  if (!arrival.has_value()) {
    return false;
  }

  const float raw_gain = orig_model_arrival - *arrival;
  if (!(raw_gain > kShannonMinGainSeconds)) {
    return false;
  }

  float side_loss = 0.0f;
  float min_side_slack_after = std::numeric_limits<float>::infinity();
  chargeBoundarySideLoss(snapshot,
                         snapshot.late_input,
                         scratch_loads.late_cap_delta,
                         side_loss,
                         min_side_slack_after);
  const int num_boundaries = static_cast<int>(snapshot.boundary_inputs.size());
  for (int idx = 0; idx < num_boundaries; ++idx) {
    chargeBoundarySideLoss(snapshot,
                           snapshot.boundary_inputs[idx],
                           scratch_loads.boundary_cap_delta[idx],
                           side_loss,
                           min_side_slack_after);
  }
  if (min_side_slack_after
      < snapshot.side_slack_rules.sideSlackFloor(raw_gain)) {
    return false;
  }

  const float weighted_side_loss
      = side_loss * snapshot.side_slack_rules.fanin_side_loss_weight;
  const float net_gain = raw_gain - weighted_side_loss;
  const bool legal = net_gain > 0.0f;
  plan.estimate = {
      .legal = legal,
      .score = net_gain,
      .raw_gain = raw_gain,
      .reason = legal ? failReasonName(FailReason::kEstimateLegal)
                      : "side_loss_non_improving",
      .tail_admissible = true,
      .side_loss = weighted_side_loss,
  };
  return true;
}

// === Plan synthesis helpers =================================================

float totalPlanArea(const std::vector<ShannonGate>& gates)
{
  float area = 0.0f;
  for (const ShannonGate& gate : gates) {
    area += gate.cell->area();
  }
  return area;
}

// Order-independent picker for the best legality tier: retains candidates
// within kScoreTieEpsSeconds of max_score and selects the smallest-area plan
// (breaking ties by higher score) in takeBest().
template <typename Item>
class TieredPlanPicker
{
 public:
  template <typename MakeItem>
  void consider(const Estimate& est, const float area, MakeItem&& make_item)
  {
    if (!std::isfinite(est.score) || !std::isfinite(area)) {
      return;
    }
    if (candidates_.empty() || (est.legal && !tier_legal_)) {
      candidates_.clear();
      tier_legal_ = est.legal;
      max_score_ = est.score;
    } else if (!est.legal && tier_legal_) {
      return;
    } else {
      max_score_ = std::max(max_score_, est.score);
    }

    if (est.score < max_score_ - kScoreTieEpsSeconds) {
      return;
    }
    candidates_.push_back(
        {.score = est.score, .area = area, .item = make_item()});
  }

  std::optional<Item> takeBest()
  {
    const float floor = max_score_ - kScoreTieEpsSeconds;
    auto best_it = candidates_.end();
    for (auto it = candidates_.begin(); it != candidates_.end(); ++it) {
      if (it->score < floor) {
        continue;
      }
      if (best_it == candidates_.end() || it->area < best_it->area
          || (it->area == best_it->area && it->score > best_it->score)) {
        best_it = it;
      }
    }
    if (best_it == candidates_.end()) {
      return std::nullopt;
    }
    return std::move(best_it->item);
  }

 private:
  struct Entry
  {
    float score{0.0f};
    float area{0.0f};
    Item item;
  };

  bool tier_legal_{false};
  float max_score_{-std::numeric_limits<float>::infinity()};
  std::vector<Entry> candidates_;
};

// Tracks the best candidate plan across degenerate and MUX2 synthesis probes
// while reusing scratch buffers to avoid per-probe heap allocations.
struct PlanSelector
{
  const ShannonConeSnapshot& snapshot;
  float orig_model_arrival{0.0f};
  TieredPlanPicker<ShannonPlan> picker;
  PlannedLoads scratch_loads;
  ShannonPlan scratch_cand;

  void evaluateAndRecord()
  {
    if (!evaluatePlan(
            snapshot, orig_model_arrival, scratch_loads, scratch_cand)) {
      return;
    }
    picker.consider(scratch_cand.estimate,
                    totalPlanArea(scratch_cand.gates),
                    [&] { return scratch_cand; });
  }

  void consider(const std::vector<ShannonGate>& raw_gates,
                const int raw_root_idx)
  {
    pruneDeadPlannedGates(raw_gates, raw_root_idx, scratch_cand.gates);
    evaluateAndRecord();
  }

  void considerWithRoot(std::vector<ShannonGate>& gates,
                        const ShannonGate& root_gate)
  {
    const ScopedGateCount rollback_guard(gates);
    const ShannonSignalRef root_sig = appendPlannedGate(gates, root_gate);
    consider(gates, root_sig.index);
  }
};

bool tryDegenerateExpansion(const ShannonConeSnapshot& snapshot,
                            const ShannonCellIndex& cell_index,
                            std::vector<ShannonGate>& gates,
                            const ShannonSignalRef& cofactor0,
                            const ShannonSignalRef& cofactor1,
                            PlanSelector& selector)
{
  const float root_drive_res = snapshot.gates.back().drive_resistance;
  const odb::Point root_loc = snapshot.rootLoc();
  const bool cofactor0_is_const = cofactor0.isConst();
  const bool cofactor1_is_const = cofactor1.isConst();

  // Case 1: F0 == F1 -> late signal X is redundant.
  if (cofactor0 == cofactor1) {
    if (cofactor0.kind == ShannonSignalRef::Kind::kGate) {
      selector.consider(gates, cofactor0.index);
    } else if (!cofactor0_is_const) {
      if (const auto buf = cell_index.findCell(1, kTtBuf, root_drive_res)) {
        selector.considerWithRoot(gates,
                                  makeGate(*buf, {{cofactor0}}, root_loc));
      }
    }
    return true;
  }

  // Case 2: Both cofactors are constants -> BUF(X) or INV(X).
  if (cofactor0_is_const && cofactor1_is_const) {
    const uint16_t truth_table
        = (cofactor0.kind == ShannonSignalRef::Kind::kConst0) ? kTtBuf : kTtInv;
    if (const auto cell = cell_index.findCell(1, truth_table, root_drive_res)) {
      selector.considerWithRoot(gates, makeGate(*cell, {{kLateSig}}, root_loc));
    }
    return true;
  }

  if (!cofactor0_is_const && !cofactor1_is_const) {
    return false;
  }

  // Case 3: One cofactor is constant -> 2-input gate on (X=bit0, S=bit1).
  const ShannonSignalRef non_const = cofactor0_is_const ? cofactor1 : cofactor0;
  uint16_t truth_table = kTtOr2;  // cofactor1 == 1: X | S
  if (cofactor0.kind == ShannonSignalRef::Kind::kConst0) {
    truth_table = kTtAnd2;  // X & S
  } else if (cofactor0.kind == ShannonSignalRef::Kind::kConst1) {
    truth_table = kTtOr2b;  // !X | S
  } else if (cofactor1.kind == ShannonSignalRef::Kind::kConst0) {
    truth_table = kTtAnd2b;  // !X & S
  }

  if (const auto cell = cell_index.findCell(2, truth_table, root_drive_res)) {
    selector.considerWithRoot(
        gates, makeGate(*cell, {{kLateSig, non_const}}, root_loc));
    return true;
  }

  // Fallback for !X | S or !X & S only when library lacks OR2B/AND2B.
  if (truth_table == kTtOr2b || truth_table == kTtAnd2b) {
    const uint16_t base_tt = (truth_table == kTtOr2b) ? kTtOr2 : kTtAnd2;
    const auto inv = cell_index.findCell(1, kTtInv, 0.0f);
    const auto comb = cell_index.findCell(2, base_tt, root_drive_res);
    if (inv.has_value() && comb.has_value()) {
      const ScopedGateCount rollback_guard(gates);
      const ShannonSignalRef inv_sig
          = appendPlannedGate(gates, makeGate(*inv, {{kLateSig}}, root_loc));
      selector.considerWithRoot(
          gates, makeGate(*comb, {{inv_sig, non_const}}, root_loc));
    }
  }
  return true;
}

// Prunes the cofactor sub-DAG once for a family of MUX cells sharing the same
// `(data0, data1, kLateSig)` inputs, then swaps the root MUX cell and runs the
// single shared plan evaluator on each variant.
void probeMuxFamily(const std::vector<ShannonMuxCell>& mux_cells,
                    std::vector<ShannonGate>& gates,
                    const ShannonSignalRef& data0,
                    const ShannonSignalRef& data1,
                    const odb::Point& mux_loc,
                    PlanSelector& selector)
{
  if (mux_cells.empty()) {
    return;
  }
  const ScopedGateCount rollback_guard(gates);
  const ShannonSignalRef root_sig = appendPlannedGate(
      gates, makeMuxGate(mux_cells.front(), data0, data1, kLateSig, mux_loc));
  ShannonPlan& cand = selector.scratch_cand;
  pruneDeadPlannedGates(gates, root_sig.index, cand.gates);

  const ShannonSignalRef pruned_data0 = cand.gates.back().inputs[0];
  const ShannonSignalRef pruned_data1 = cand.gates.back().inputs[1];
  for (const ShannonMuxCell& mux : mux_cells) {
    cand.gates.back()
        = makeMuxGate(mux, pruned_data0, pruned_data1, kLateSig, mux_loc);
    selector.evaluateAndRecord();
  }
}

void tryMuxExpansion(const ShannonConeSnapshot& snapshot,
                     const ShannonCellIndex& cell_index,
                     std::vector<ShannonGate>& gates,
                     const ShannonSignalRef& cofactor0,
                     const ShannonSignalRef& cofactor1,
                     PlanSelector& selector)
{
  // Place the MUX closer to the root sink (2/3 root, 1/3 late input) to keep
  // root output wire short while pulling the late select pin closer.
  const auto blend = [](const int a, const int b) {
    return static_cast<int>(
        (static_cast<int64_t>(a) * 2 + static_cast<int64_t>(b)) / 3);
  };
  const odb::Point root_loc = snapshot.rootLoc();
  const odb::Point late_loc = snapshot.late_input.loads->loc;
  const odb::Point mux_loc(blend(root_loc.x(), late_loc.x()),
                           blend(root_loc.y(), late_loc.y()));

  probeMuxFamily(
      cell_index.muxCells(), gates, cofactor0, cofactor1, mux_loc, selector);

  // Always probe MUX2I when available: inverting the early data inputs puts a
  // single-stage MUX2I on the late select path instead of a two-stage MUX2.
  // Probe both compact and median-drive inverters so same_cofactors skipping
  // Pass 2 never omits the stronger inverter variant.
  if (!cell_index.invMuxCells().empty()) {
    const sta::LibertyCell* prev_inv = nullptr;
    for (const bool small_inv : {true, false}) {
      const auto inv = cell_index.findCell(1, kTtInv, 0.0f, small_inv);
      if (!inv.has_value() || inv->cell == prev_inv) {
        continue;
      }
      prev_inv = inv->cell;
      const ScopedGateCount rollback_guard(gates);
      const ShannonSignalRef inv_cofactor0
          = appendPlannedGate(gates, makeGate(*inv, {{cofactor0}}, mux_loc));
      const ShannonSignalRef inv_cofactor1
          = appendPlannedGate(gates, makeGate(*inv, {{cofactor1}}, mux_loc));
      probeMuxFamily(cell_index.invMuxCells(),
                     gates,
                     inv_cofactor0,
                     inv_cofactor1,
                     mux_loc,
                     selector);
    }
  }

  // Fallback for libraries with no MUX2/MUX2I (e.g., ASAP7): INV(X) + AO22.
  if (cell_index.muxCells().empty() && cell_index.invMuxCells().empty()) {
    const float root_drive_res = snapshot.gates.back().drive_resistance;
    const auto inv = cell_index.findCell(1, kTtInv, 0.0f);
    const auto ao22 = cell_index.findCell(4, kTtAo22, root_drive_res);
    if (inv.has_value() && ao22.has_value()) {
      const ScopedGateCount rollback_guard(gates);
      const ShannonSignalRef inv_x
          = appendPlannedGate(gates, makeGate(*inv, {{kLateSig}}, mux_loc));
      selector.considerWithRoot(
          gates,
          makeGate(*ao22, {{kLateSig, cofactor1, inv_x, cofactor0}}, mux_loc));
    }
  }
}

bool isValidSnapshot(const ShannonConeSnapshot& snapshot)
{
  if (snapshot.gates.size() < 2 || snapshot.gates.size() > kMaxShannonConeGates
      || snapshot.boundary_inputs.size() > kMaxConeBoundaryInputs
      || snapshot.late_input.loads == nullptr) {
    return false;
  }
  return std::ranges::all_of(
      snapshot.boundary_inputs,
      [](const ShannonBoundaryInput& b) { return b.loads != nullptr; });
}

}  // namespace

std::optional<ShannonPlan> planShannonExpansion(
    const ShannonConeSnapshot& snapshot,
    const ShannonCellIndex& cell_index)
{
  if (!cell_index.isBuilt() || !isValidSnapshot(snapshot)) {
    return std::nullopt;
  }

  PlanSelector selector{
      .snapshot = snapshot,
      .orig_model_arrival = evaluateOriginalConeModel(snapshot),
      .picker = {},
      .scratch_loads = {},
      .scratch_cand = {},
  };

  struct CofactorPair
  {
    std::vector<ShannonGate> gates;
    ShannonSignalRef cofactor0;
    ShannonSignalRef cofactor1;
  };
  const auto build_pair
      = [&](const bool prefer_smallest_area) -> std::optional<CofactorPair> {
    CofactorPair pair;
    pair.gates.reserve(kMaxPlannedGates + 3);
    const auto c0 = buildCofactor(snapshot,
                                  cell_index,
                                  /*late_val=*/false,
                                  prefer_smallest_area,
                                  pair.gates);
    if (!c0.has_value()) {
      return std::nullopt;
    }
    const auto c1 = buildCofactor(snapshot,
                                  cell_index,
                                  /*late_val=*/true,
                                  prefer_smallest_area,
                                  pair.gates);
    if (!c1.has_value()) {
      return std::nullopt;
    }
    pair.cofactor0 = *c0;
    pair.cofactor1 = *c1;
    return pair;
  };

  const auto evaluate_pair = [&](CofactorPair& pair) {
    if (!tryDegenerateExpansion(snapshot,
                                cell_index,
                                pair.gates,
                                pair.cofactor0,
                                pair.cofactor1,
                                selector)) {
      tryMuxExpansion(snapshot,
                      cell_index,
                      pair.gates,
                      pair.cofactor0,
                      pair.cofactor1,
                      selector);
    }
  };

  // Compare compact (smallest-area) cofactors against drive-matched cofactors;
  // skip Pass 2 when both passes synthesize identical cofactors.
  auto pass1 = build_pair(/*prefer_smallest_area=*/true);
  if (pass1.has_value()) {
    evaluate_pair(*pass1);
  }

  auto pass2 = build_pair(/*prefer_smallest_area=*/false);
  if (pass2.has_value()) {
    const bool same_cofactors = pass1.has_value()
                                && pass2->cofactor0 == pass1->cofactor0
                                && pass2->cofactor1 == pass1->cofactor1
                                && pass2->gates == pass1->gates;
    if (!same_cofactors) {
      evaluate_pair(*pass2);
    }
  }

  return selector.picker.takeBest();
}

std::optional<SelectedShannonPlan> selectBestShannonPlan(
    const std::vector<std::shared_ptr<const ShannonConeSnapshot>>& snapshots,
    const ShannonCellIndex& cell_index,
    const float min_raw_gain)
{
  TieredPlanPicker<SelectedShannonPlan> picker;
  for (const auto& snapshot : snapshots) {
    if (snapshot == nullptr) {
      continue;
    }
    auto plan = planShannonExpansion(*snapshot, cell_index);
    if (!plan.has_value()
        || !(plan->estimate.raw_gain.value_or(0.0f) >= min_raw_gain)) {
      continue;
    }
    const Estimate est = plan->estimate;
    const float area = totalPlanArea(plan->gates);
    picker.consider(est, area, [&] {
      return SelectedShannonPlan{
          .snapshot = snapshot,
          .plan = std::move(*plan),
      };
    });
  }
  return picker.takeBest();
}

}  // namespace rsz
