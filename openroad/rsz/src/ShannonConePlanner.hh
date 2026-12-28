// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

#include "OptimizerTypes.hh"
#include "ShannonCellIndex.hh"
#include "absl/container/flat_hash_map.h"
#include "odb/geom.h"

namespace sta {
class Instance;
class LibertyCell;
class LibertyPort;
class Net;
class Pin;
class Pvt;
}  // namespace sta

namespace rsz {

class Resizer;

// Maximum original combinational gates in one extracted Shannon sub-cone.
inline constexpr int kMaxShannonConeGates = 10;
// Minimum raw timing gain (seconds) required to consider a Shannon expansion.
inline constexpr float kShannonMinGainSeconds = 1.0e-12f;

// Reference to a signal inside an extracted cone or planned Shannon expansion.
// Lifecycle invariants:
// - kConst0 / kConst1 appear only transiently inside cofactor synthesis and
//   never appear in ShannonConeSnapshot or ShannonPlan.
// - kGate indexes snapshot.gates (when inside ShannonConeSnapshot) or
//   plan.gates (when inside ShannonPlan), always with index < current gate.
struct ShannonSignalRef
{
  enum class Kind : uint8_t
  {
    kConst0,
    kConst1,
    kLateNet,
    kBoundaryInput,
    kGate,
  };

  Kind kind{Kind::kConst0};
  int index{-1};

  bool isConst() const
  {
    return kind == Kind::kConst0 || kind == Kind::kConst1;
  }
  bool operator==(const ShannonSignalRef& other) const = default;
};

// One gate in an extracted cone or planned Shannon expansion.
struct ShannonGate
{
  sta::LibertyCell* cell{nullptr};
  sta::LibertyPort* out_port{nullptr};
  std::array<sta::LibertyPort*, kMaxShannonConeGateInputs> input_ports{};
  std::array<ShannonSignalRef, kMaxShannonConeGateInputs> inputs{};
  int num_inputs{0};
  odb::Point loc;

  bool operator==(const ShannonGate& other) const = default;
};

// Scene-/clock-independent per-net load data cached once per net per batch.
// `side_loads` holds every finite-slack leaf load on the net sorted ascending
// by slack (with `weight == 0` for non-critical loads when off_path_weight is
// 0), shared across snapshots with zero per-snapshot copies.
struct ShannonCachedNetLoads
{
  const sta::Pin* drvr_pin{nullptr};
  float cap_headroom{std::numeric_limits<float>::infinity()};
  // Worst-scene drive resistance across all STA scenes (for side-slack guard).
  float max_drive_res{0.0f};
  odb::Point loc;
  std::vector<SideLoad> side_loads;
};

// One boundary or late-arriving input net entering the extracted Shannon cone.
// All `net` pointers in snapshot structs are normalized flat dbNets.
struct ShannonBoundaryInput
{
  sta::Net* net{nullptr};
  float arrival{0.0f};
  float slew{0.0f};
  // Active-scene drive resistance (used for arrival delay delta).
  float drive_res{0.0f};
  float orig_cone_cap{0.0f};
  float min_side_slack{std::numeric_limits<float>::infinity()};
  float min_weighted_slack{std::numeric_limits<float>::infinity()};
  std::shared_ptr<const ShannonCachedNetLoads> loads;

  const sta::Pin* drvrPin() const
  {
    return loads != nullptr ? loads->drvr_pin : nullptr;
  }
};

// One original combinational gate in the extracted cone, in topological order
// from leaves to root (gates.back() is always the root gate driving root_net
// and always has will_delete == true).
struct ShannonConeGate
{
  ShannonGate gate;
  sta::Instance* inst{nullptr};
  sta::Net* out_net{nullptr};
  // Link-corner drive resistance matching ShannonCellIndex::findCell().
  float drive_resistance{0.0f};
  // Active-scene load cap; populated only for root and surviving (!will_delete)
  // gates.
  float orig_load_cap{0.0f};
  bool will_delete{true};
  bool dont_use{false};
  uint32_t truth_table{0};
};

// Per-batch cache of scene-independent net load/cap/slack data shared across
// cones extracted in the same batch (avoids rescanning high-fanout nets).
// Callers own invalidation across netlist edits or weighting option changes.
struct ShannonNetTimingCache
{
  absl::flat_hash_map<const sta::Net*,
                      std::shared_ptr<const ShannonCachedNetLoads>>
      loads_by_net;
  std::optional<float> design_max_cap;
  bool requireds_ensured{false};

  void clear()
  {
    loads_by_net.clear();
    design_max_cap.reset();
    requireds_ensured = false;
  }
};

// Immutable main-thread snapshot of a candidate Shannon expansion sub-cone.
// Worker threads read this without touching STA or OpenDB.
struct ShannonConeSnapshot
{
  sta::Pin* root_pin{nullptr};

  float root_arrival{0.0f};
  // Tightest SDC design-level set_max_capacitance limit (inf if unset).
  float design_max_cap{std::numeric_limits<float>::infinity()};
  SideSlackRules side_slack_rules;
  float wire_res_per_dbu{0.0f};
  float wire_cap_per_dbu{0.0f};

  const sta::Pvt* pvt{nullptr};
  int scene_liberty_index{0};

  // Late-arriving critical signal X to isolate onto the MUX2 select pin.
  ShannonBoundaryInput late_input{};

  // Cone gates topologically ordered (size >= 2; gates.back() is root_inst).
  std::vector<ShannonConeGate> gates;
  std::vector<ShannonBoundaryInput> boundary_inputs;
  // External input pins of deleted cone gates (<= 50 raw pointers) excluded
  // from side-slack guards and side-loss charging.
  std::vector<const sta::Pin*> deleted_input_pins;

  sta::Instance* rootInst() const { return gates.back().inst; }
  sta::Net* rootNet() const { return gates.back().out_net; }
  odb::Point rootLoc() const { return gates.back().gate.loc; }
  float rootLoadCap() const { return gates.back().orig_load_cap; }
};

// Complete pure-CPU plan produced by planShannonExpansion() and consumed by
// estimate() / applyShannonPlan(). `gates` is non-empty and topologically
// ordered, with `gates.back()` driving `snapshot.rootNet()`.
struct ShannonPlan
{
  std::vector<ShannonGate> gates;
  Estimate estimate;
};

// Best snapshot/plan pair selected across candidate cones for a target.
struct SelectedShannonPlan
{
  std::shared_ptr<const ShannonConeSnapshot> snapshot;
  ShannonPlan plan;
};

// Options for main-thread cone extraction.
struct ShannonExtractOptions
{
  const std::unordered_set<const sta::Pin*>* critical_load_pins{nullptr};
  float off_path_weight{0.0f};
  float side_floor_margin{1.0f};
  float fanin_side_loss_weight{1.0f};
  float slack_margin{0.0f};
  ShannonNetTimingCache* net_cache{nullptr};
  // Ignore Target::driver_path and query live STA worst-slack path instead.
  bool ignore_cached_paths{false};
};

// === Stage 1: Cone extraction (implemented in ShannonConeExtractor.cc) ======

// Returns true when `inst` is a movable, non-dont-touch, indexed combinational
// cell eligible as a Shannon cone root (buffers excluded; inverters allowed).
bool isShannonRootEligible(Resizer& resizer, sta::Instance* inst);

// Extracts up to a small bounded set of candidate Shannon cone snapshots for
// `target` on the main thread. Returns empty when no eligible cone exists.
std::vector<std::shared_ptr<const ShannonConeSnapshot>> extractShannonCones(
    Resizer& resizer,
    const Target& target,
    const ShannonExtractOptions& options = {});

// === Stage 2: Cofactor planning (implemented in ShannonConePlanner.cc) ======

// Pure-CPU worker-safe Shannon cofactoring, constant folding, MUX2/gate
// selection, and Liberty table-model delay/side-loss estimation. Returns
// unscaled scores; PARALLEL_EVAL applies OptimizationPolicyConfig::scoreScale.
std::optional<ShannonPlan> planShannonExpansion(
    const ShannonConeSnapshot& snapshot,
    const ShannonCellIndex& cell_index);

// Evaluates all candidate snapshots for a target and returns the highest-ranked
// plan meeting `min_raw_gain`. Worker-safe.
std::optional<SelectedShannonPlan> selectBestShannonPlan(
    const std::vector<std::shared_ptr<const ShannonConeSnapshot>>& snapshots,
    const ShannonCellIndex& cell_index,
    float min_raw_gain = 0.0f);

// === Stage 3: Netlist rewrite (implemented in ShannonConeApplier.cc) ========

// Transactional OpenDB/STA netlist rewrite executed on the main thread under
// MoveCommitter's ECO journal.
MoveResult applyShannonPlan(Resizer& resizer,
                            const ShannonConeSnapshot& snapshot,
                            const ShannonPlan& plan);

}  // namespace rsz
