// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sta {
class Instance;
class LibertyCell;
class LibertyPort;
}  // namespace sta

namespace rsz {

// Public value types exchanged across the LogicDecomposer facade boundary.
// Internal planning/catalog context structures live in DecomposeContext.hh.

inline constexpr int kDecompMaxInputs = 8;
inline constexpr int kDecompMaxRawNodes = 96;
// OpenSTA INF sentinel threshold; arrivals/slacks beyond 1e20 s are
// unconstrained/false-path values rather than physical delays.
inline constexpr float kDecompArrivalSentinel = 1.0e20f;

// Opaque main-thread snapshot consumed by LogicDecomposer::planPrepared().
struct DecompMtInput;

// 256-bit truth table supporting exact Boolean manipulation up to 8 inputs.
struct TruthTable256
{
  // Bit r (word r / 64, bit r % 64) is the output for the input row r, in
  // which input i takes the value of bit i of r.
  std::array<uint64_t, 4> words{0, 0, 0, 0};

  bool operator==(const TruthTable256& other) const = default;
};

enum class PrimOp : uint8_t
{
  kInv = 0,
  kBuf,
  kNand2,
  kNor2,
  kAnd2,
  kOr2,
  kNand3,
  kNor3,
  kAnd3,
  kOr3,
  kNand3B,  // !((!x0) && x1 && x2): x0 is inverted input
  kNor3B,   // !((!x0) || x1 || x2): x0 is inverted input
  kNand2B,  // !((!x0) && x1): x0 is inverted input, x1 is direct input
  kNor2B,   // !((!x0) || x1): x0 is inverted input, x1 is direct input
  kAnd2B,   // (!x0) && x1: x0 is inverted input, x1 is direct input
  kOr2B,    // (!x0) || x1: x0 is inverted input, x1 is direct input
  kXor2,
  kXnor2,
  kAoi21,  // !((x0 && x1) || x2): x2 is unstacked input
  kOai21,  // !((x0 || x1) && x2): x2 is unstacked input
  kMux2,   // (!x2 && x0) || (x2 && x1): x2 is select
  kMuxi2,  // !((!x2 && x0) || (x2 && x1)): x2 is select
  kNand4,  // !(x0 && x1 && x2 && x3)
  kAnd4,   // x0 && x1 && x2 && x3
  kAoi22,  // !((x0 && x1) || (x2 && x3))
  kOai22,  // !((x0 || x1) && (x2 || x3))
  kCount,
};

// One primitive gate of a plan; nodes are in topological order and the last
// node drives the original output net.
struct DecompNode
{
  // Primitive function of the node.
  PrimOp op{PrimOp::kInv};
  // Number of used fanins.
  int arity{0};
  // Fanin indices: [0, num_inputs) refer to original gate inputs;
  // values >= num_inputs refer to node index (fanin - num_inputs).
  std::array<int, 4> fanins{-1, -1, -1, -1};
  // Index of the chosen cell in the catalog entries of op.
  int cell_choice{0};
  // Chosen library cell; set when the plan is sized.
  sta::LibertyCell* cell{nullptr};
  // Output port of cell.
  sta::LibertyPort* out_port{nullptr};
  // Input ports of cell, in fanin order.
  std::array<sta::LibertyPort*, 4> in_ports{nullptr, nullptr, nullptr, nullptr};
};

// Where a plan input comes from in the original netlist.
struct DecompInputBinding
{
  // The input is a pin of the supergate sink instead of the victim.
  bool from_sink{false};
  // Original input port on that instance.
  const sta::LibertyPort* port{nullptr};
};

// A decomposition of one victim (or of a victim and its supergate sink) into
// a primitive DAG.
struct DecompPlan
{
  // Victim instance when planned; applyPlan() finds it by name.
  sta::Instance* orig_inst{nullptr};
  // Supergate sink instance, or null for a single-gate plan.
  sta::Instance* sink_inst{nullptr};
  // Victim name; empty for an invalid plan.
  std::string orig_inst_name;
  // Supergate sink name; empty for a single-gate plan.
  std::string sink_inst_name;
  // Source of each plan input, in plan input order.
  std::vector<DecompInputBinding> input_bindings;
  // Victim output port.
  const sta::LibertyPort* orig_out_port{nullptr};
  // Supergate sink output port, or null.
  const sta::LibertyPort* sink_out_port{nullptr};
  // Primitive gates in topological order; the last drives the output.
  std::vector<DecompNode> nodes;
  // Scored gain (s): plan slack minus the best single-cell resize slack.
  float slack_gain{0.0f};
  // Raw gain (s): plan slack minus the original gate slack.
  float raw_gain{0.0f};
  // Own-path scored gain (s) before subtracting fanin side-load loss.
  float own_slack_gain{0.0f};
  // Own-path raw gain (s) before subtracting fanin side-load loss.
  float own_raw_gain{0.0f};
  // Modeled fanin side-load slack loss (s) subtracted from own cone slack.
  float side_loss{0.0f};
  // Placement area change (m^2) of the plan over the replaced cells.
  float area_delta{0.0f};
  // True when fanin side loss made raw_gain/slack_gain non-improving while
  // own_raw_gain/own_slack_gain met the floor; used for WNS-tail admission.
  bool side_loss_rejected{false};

  // Gains a plan is ranked by: own-path gains when admitted only on them.
  float rankedSlackGain() const
  {
    return side_loss_rejected ? own_slack_gain : slack_gain;
  }
  float rankedRawGain() const
  {
    return side_loss_rejected ? own_raw_gain : raw_gain;
  }
  bool valid() const { return !orig_inst_name.empty() && !nodes.empty(); }
  // The plan also replaces a sink, which then drives the output net.
  bool isSupergate() const { return !sink_inst_name.empty(); }
  // Name and output port of the replaced instance that drives the output net.
  const std::string& rootInstName() const
  {
    return isSupergate() ? sink_inst_name : orig_inst_name;
  }
  const sta::LibertyPort* rootOutPort() const
  {
    return isSupergate() ? sink_out_port : orig_out_port;
  }
};

// Regime-adaptive timing weights configured by policy regimes. Defaults match
// the single-instance decomposer so direct callers stay unchanged.
struct TimingModelConfig
{
  bool allow_all_one_node{false};
  float driver_fanout_margin{0.0f};
  float one_node_req_gain_scale{1.0f};
  float cd_only_cap_penalty{0.0f};
  float final_cap_retention{0.0f};
  float post_cts_hop_via_sec{0.45e-12f};
  float post_grt_hop_via_sec{0.60e-12f};
  float out_slew_deg_sensitivity{0.20f};
};

}  // namespace rsz
