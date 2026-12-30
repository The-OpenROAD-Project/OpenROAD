// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "DelayEstimator.hh"
#include "OptimizerTypes.hh"
#include "ShannonCellIndex.hh"
#include "ShannonConePlanner.hh"
#include "absl/container/flat_hash_map.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

// Depth 1 has only the root gate itself, leaving no upstream logic for the
// terminal MUX2 to bypass.
constexpr int kMinConeDepth = 2;
constexpr int kMaxConeDepth = 5;
constexpr int kMaxBackwardFaninInsts = 64;

struct ConeExtractContext
{
  Resizer& resizer;
  const sta::Scene* scene{nullptr};
  const sta::MinMax* min_max{nullptr};
  const sta::ClockEdge* clk_edge{nullptr};
  int scene_liberty_index{0};
  sta::SceneSeq scenes;
  const ShannonExtractOptions& options;
  ShannonNetTimingCache* net_cache{nullptr};
};

struct ConeInstInfo
{
  sta::Instance* inst{nullptr};
  sta::LibertyCell* cell{nullptr};
  const ShannonCellInfo* cell_info{nullptr};
  sta::Pin* out_pin{nullptr};
  sta::Net* out_net{nullptr};  // Normalized flat dbNet.
  std::array<sta::Pin*, kMaxShannonConeGateInputs> in_pins{};
  std::array<sta::Net*, kMaxShannonConeGateInputs> in_nets{};
  // Indices into BackwardFaninCone (-1 if driven outside the cone).
  std::array<int8_t, kMaxShannonConeGateInputs> in_drvr_nodes{
      {-1, -1, -1, -1, -1},
  };
};

using BackwardFaninCone = std::vector<ConeInstInfo>;

struct ExtractedSubCone
{
  std::array<const ConeInstInfo*, kMaxShannonConeGates> topo{};
  int size{0};
  // Maps BackwardFaninCone node index -> topo index (-1 if not in sub-cone).
  std::array<int8_t, kMaxBackwardFaninInsts> node_to_topo{};

  int findInstIdx(const sta::Instance* inst) const
  {
    for (int i = 0; i < size; ++i) {
      if (topo[i]->inst == inst) {
        return i;
      }
    }
    return -1;
  }
};

struct CandidateLateNets
{
  std::array<sta::Net*, kMaxConeDepth - kMinConeDepth + 1> nets{};
  int size{0};
  int max_depth{0};
};

// === STA / Network helpers ==================================================

// Visits every pin connected to flat `net`, stopping early when `fn(pin)`
// returns false. Uses direct odb::dbNet iteration (zero heap allocations)
// outside 3DIC designs, avoiding Network::connectedPinIterator's PinSet RB-tree
// allocation.
template <typename Fn>
void forEachFlatNetPin(sta::dbNetwork* network, sta::Net* net, Fn&& fn)
{
  odb::dbNet* db_net = network->staToDb(net);
  if (db_net != nullptr && !network->has3DicChip()) {
    for (odb::dbITerm* iterm : db_net->getITerms()) {
      if (!fn(network->dbToSta(iterm))) {
        return;
      }
    }
    for (odb::dbBTerm* bterm : db_net->getBTerms()) {
      if (!fn(network->dbToSta(bterm))) {
        return;
      }
    }
    return;
  }
  std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
      network->connectedPinIterator(net));
  while (pin_iter->hasNext()) {
    if (!fn(pin_iter->next())) {
      return;
    }
  }
}

// Counts all driver pins on `net` directly rather than using
// network->drivers(), because dbNetwork::drivers() only returns
// dbNet::getFirstDriverTerm() and misses multi-driver nets. Rejects
// multi-driver, tristate, and bidirect drivers.
const sta::Pin* findEligibleDriverPin(sta::dbNetwork* network,
                                      sta::Net* net,
                                      const ShannonNetTimingCache* net_cache
                                      = nullptr)
{
  if (net_cache != nullptr) {
    if (const auto it = net_cache->loads_by_net.find(net);
        it != net_cache->loads_by_net.end()) {
      return it->second->drvr_pin;
    }
  }
  const sta::Pin* single_drvr = nullptr;
  bool multiple = false;
  forEachFlatNetPin(network, net, [&](const sta::Pin* pin) {
    if (!network->isHierarchical(pin) && network->isDriver(pin)) {
      if (single_drvr != nullptr) {
        multiple = true;
        return false;
      }
      single_drvr = pin;
    }
    return true;
  });
  if (multiple || single_drvr == nullptr) {
    return nullptr;
  }
  const sta::PortDirection* drvr_dir = network->direction(single_drvr);
  if (drvr_dir->isAnyTristate() || drvr_dir->isBidirect()) {
    return nullptr;
  }
  return single_drvr;
}

bool isEditableSignalNet(sta::dbNetwork* network, sta::Net* net)
{
  odb::dbNet* db_net = network->staToDb(net);
  return db_net != nullptr && !db_net->isSpecial()
         && !db_net->isConnectedByAbutment()
         && !db_net->getSigType().isSupply();
}

bool isClockOrConstantInAnyMode(sta::dbSta* sta, const sta::Pin* pin)
{
  return std::ranges::any_of(sta->modes(), [&](const sta::Mode* mode) {
    return sta->isClock(pin, mode) || sta->isConstant(pin, mode);
  });
}

const ShannonCellInfo* eligibleConeCellInfo(Resizer& resizer,
                                            const ShannonCellIndex& cell_index,
                                            sta::Instance* inst)
{
  if (!resizer.isEditableLogicStdCell(inst) || resizer.isFixed(inst)) {
    return nullptr;
  }
  sta::LibertyCell* cell = resizer.dbNetwork()->libertyCell(inst);
  if (cell->isBuffer()) {
    return nullptr;
  }
  return cell_index.findCellInfo(cell);
}

std::optional<ConeInstInfo> checkEligibleConeInst(
    Resizer& resizer,
    const ShannonCellIndex& cell_index,
    sta::Instance* inst,
    sta::Instance* required_parent,
    const sta::Pin* known_single_drvr_pin = nullptr)
{
  const ShannonCellInfo* info = eligibleConeCellInfo(resizer, cell_index, inst);
  if (info == nullptr) {
    return std::nullopt;
  }
  sta::dbNetwork* network = resizer.dbNetwork();
  sta::LibertyCell* cell = network->libertyCell(inst);

  sta::Pin* out_pin = network->findPin(inst, info->out_port);
  sta::Net* out_net
      = out_pin != nullptr ? network->findFlatNet(out_pin) : nullptr;
  if (out_net == nullptr || !isEditableSignalNet(network, out_net)
      || network->getOwningInstanceParent(out_pin) != required_parent
      || resizer.dontTouch(out_net)) {
    return std::nullopt;
  }

  std::array<sta::Pin*, kMaxShannonConeGateInputs> in_pins{};
  std::array<sta::Net*, kMaxShannonConeGateInputs> in_nets{};
  for (int i = 0; i < info->num_inputs; ++i) {
    in_pins[i] = network->findPin(inst, info->input_ports[i]);
    in_nets[i]
        = in_pins[i] != nullptr ? network->findFlatNet(in_pins[i]) : nullptr;
    if (in_nets[i] == nullptr || !isEditableSignalNet(network, in_nets[i])) {
      return std::nullopt;
    }
  }

  // Check clock, constant, and SDC constraints across all modes and corner SDC
  // overlays in one pass.
  sta::dbSta* sta = resizer.sta();
  sta::Net* out_mod_net = network->dbToSta(network->hierNet(out_pin));
  const auto is_constrained_in_sdc = [&](const sta::Sdc* sdc) {
    if (sdc->isConstrained(inst) || sdc->isConstrained(out_net)
        || (out_mod_net != nullptr && sdc->isConstrained(out_mod_net))
        || sdc->isConstrained(out_pin)) {
      return true;
    }
    for (int i = 0; i < info->num_inputs; ++i) {
      if (sdc->isConstrained(in_pins[i])) {
        return true;
      }
    }
    return false;
  };
  const bool blocked = std::ranges::any_of(sta->modes(), [&](sta::Mode* mode) {
    if (sta->isClock(out_pin, mode) || sta->isConstant(out_pin, mode)
        || is_constrained_in_sdc(mode->sdc())) {
      return true;
    }
    for (int i = 0; i < info->num_inputs; ++i) {
      if (sta->isClock(in_pins[i], mode) || sta->isConstant(in_pins[i], mode)) {
        return true;
      }
    }
    for (const auto& [corner, corner_sdc] : mode->cornerSdcs()) {
      if (corner_sdc != nullptr && is_constrained_in_sdc(corner_sdc)) {
        return true;
      }
    }
    return false;
  });
  if (blocked) {
    return std::nullopt;
  }
  const bool single_driver_ok
      = known_single_drvr_pin != nullptr
            ? (known_single_drvr_pin == out_pin)
            : (findEligibleDriverPin(network, out_net) == out_pin);
  if (!single_driver_ok) {
    return std::nullopt;
  }

  return ConeInstInfo{
      .inst = inst,
      .cell = cell,
      .cell_info = info,
      .out_pin = out_pin,
      .out_net = out_net,
      .in_pins = in_pins,
      .in_nets = in_nets,
  };
}

// === Net timing cache & queries =============================================

float queryVertexArrival(sta::dbSta* sta,
                         sta::Vertex* vertex,
                         const sta::ClockEdge* clk_edge,
                         const sta::SceneSeq& scenes,
                         const sta::MinMax* min_max)
{
  // Try exact `clk_edge` first (including nullptr for unclocked set_max_delay
  // paths) before falling back for cross-domain boundary inputs.
  float worst = -std::numeric_limits<float>::infinity();
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const sta::Arrival arrival
        = sta->arrival(vertex, rf, clk_edge, scenes, min_max);
    if (!sta::delayInf(arrival, sta)) {
      worst = std::max(worst, sta::delayAsFloat(arrival));
    }
  }
  if (std::isfinite(worst)) {
    return worst;
  }
  const sta::Arrival arrival
      = sta->arrival(vertex, sta::RiseFallBoth::riseFall(), scenes, min_max);
  return sta::delayInf(arrival, sta) ? std::numeric_limits<float>::quiet_NaN()
                                     : sta::delayAsFloat(arrival);
}

// Computes worst slack across all scenes and rise/fall transitions on `vertex`
// matching sta->slack(vertex, min_max) without per-pin searchPreamble() or
// SceneSet RB-tree allocations (caller must ensure requireds once beforehand).
float queryVertexWorstSlack(sta::dbSta* sta,
                            sta::Vertex* vertex,
                            const sta::MinMax* min_max)
{
  sta::Slack worst = sta::MinMax::min()->initValue();
  sta::VertexPathIterator path_iter(vertex, nullptr, min_max, sta);
  while (path_iter.hasNext()) {
    const sta::Slack path_slack = path_iter.next()->slack(sta);
    if (sta::delayLess(path_slack, worst, sta)) {
      worst = path_slack;
    }
  }
  return sta::delayInf(worst, sta) ? std::numeric_limits<float>::quiet_NaN()
                                   : sta::delayAsFloat(worst);
}

float queryVertexSlew(sta::dbSta* sta,
                      sta::Graph* graph,
                      sta::Vertex* vertex,
                      const sta::Scene* scene,
                      const sta::MinMax* min_max)
{
  const int dcalc_ap = scene->dcalcAnalysisPtIndex(min_max);
  float worst = 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const sta::Slew slew = graph->slew(vertex, rf, dcalc_ap);
    if (!sta::delayInf(slew, sta)) {
      worst = std::max(worst, sta::delayAsFloat(slew));
    }
  }
  return worst;
}

std::shared_ptr<const ShannonCachedNetLoads> queryNetLoadsUncached(
    const ConeExtractContext& ctx,
    sta::Net* net,
    const sta::Pin* known_drvr_pin)
{
  sta::dbNetwork* network = ctx.resizer.dbNetwork();
  sta::dbSta* sta = ctx.resizer.sta();
  sta::Graph* graph = ctx.resizer.graph();

  auto entry = std::make_shared<ShannonCachedNetLoads>();
  entry->drvr_pin = known_drvr_pin != nullptr
                        ? known_drvr_pin
                        : findEligibleDriverPin(network, net);
  if (entry->drvr_pin == nullptr) {
    return entry;
  }

  entry->loc = network->location(entry->drvr_pin);
  for (const sta::Scene* scene : sta->scenes()) {
    entry->max_drive_res
        = std::max(entry->max_drive_res,
                   ctx.resizer.driveResistance(entry->drvr_pin, scene));
  }
  entry->cap_headroom = ctx.resizer.maxCapIncrease(entry->drvr_pin);

  if (!ctx.net_cache->requireds_ensured) {
    sta->findRequireds();
    ctx.net_cache->requireds_ensured = true;
  }
  const auto* crit_pins = ctx.options.critical_load_pins;
  const float off_path = ctx.options.off_path_weight;
  forEachFlatNetPin(network, net, [&](const sta::Pin* pin) {
    if (pin == entry->drvr_pin || !network->isLoad(pin)
        || network->isHierarchical(pin)) {
      return true;
    }
    sta::Vertex* load_vertex = graph->pinLoadVertex(pin);
    if (load_vertex == nullptr) {
      return true;
    }
    const float slack_f = queryVertexWorstSlack(sta, load_vertex, ctx.min_max);
    if (std::isfinite(slack_f)) {
      entry->side_loads.push_back({
          .pin = pin,
          .slack = slack_f,
          .weight = sideLoadWeight(pin, crit_pins, off_path),
      });
    }
    return true;
  });
  // Sort ascending by slack once per net per batch for O(deleted_pins)
  // min-slack lookup and early-exit side-loss charging.
  std::ranges::sort(
      entry->side_loads,
      [](const SideLoad& a, const SideLoad& b) { return a.slack < b.slack; });
  return entry;
}

const std::shared_ptr<const ShannonCachedNetLoads>& lookupCachedNetLoads(
    const ConeExtractContext& ctx,
    sta::Net* net,
    const sta::Pin* known_drvr_pin = nullptr)
{
  auto [it, inserted] = ctx.net_cache->loads_by_net.try_emplace(net);
  if (inserted) {
    it->second = queryNetLoadsUncached(ctx, net, known_drvr_pin);
  }
  return it->second;
}

ShannonBoundaryInput populateNetInput(
    const ConeExtractContext& ctx,
    sta::Net* net,
    const std::vector<const sta::Pin*>& deleted_input_pins,
    const sta::Pin* known_drvr_pin = nullptr,
    const std::optional<float> known_arrival = std::nullopt)
{
  const std::shared_ptr<const ShannonCachedNetLoads>& cached
      = lookupCachedNetLoads(ctx, net, known_drvr_pin);
  if (cached->drvr_pin == nullptr) {
    return {.net = net, .loads = {}};
  }
  sta::dbSta* sta = ctx.resizer.sta();
  sta::Graph* graph = ctx.resizer.graph();
  sta::Vertex* vertex = graph->pinDrvrVertex(cached->drvr_pin);
  float arrival = std::numeric_limits<float>::quiet_NaN();
  float slew = 0.0f;
  if (vertex != nullptr) {
    arrival = known_arrival.has_value()
                  ? *known_arrival
                  : queryVertexArrival(
                        sta, vertex, ctx.clk_edge, ctx.scenes, ctx.min_max);
    slew = queryVertexSlew(sta, graph, vertex, ctx.scene, ctx.min_max);
  }
  ShannonBoundaryInput input{
      .net = net,
      .arrival = arrival,
      .slew = slew,
      .drive_res = sta->scenes().size() == 1 ? cached->max_drive_res
                                             : ctx.resizer.driveResistance(
                                                   cached->drvr_pin, ctx.scene),
      .loads = cached,
  };
  for (const SideLoad& load : cached->side_loads) {
    if (std::ranges::find(deleted_input_pins, load.pin)
        != deleted_input_pins.end()) {
      continue;
    }
    if (!std::isfinite(input.min_side_slack)) {
      input.min_side_slack = load.slack;
    }
    if (load.weight > 0.0f) {
      input.min_weighted_slack = load.slack;
      break;
    }
  }
  return input;
}

// === Cone extraction helpers ================================================

CandidateLateNets collectCandidateLateNets(Resizer& resizer,
                                           const sta::Path* drvr_path,
                                           sta::Pin* root_pin,
                                           sta::Net* root_net)
{
  CandidateLateNets late_nets;
  sta::dbSta* sta = resizer.sta();
  sta::dbNetwork* network = resizer.dbNetwork();

  if (drvr_path->pin(sta) != root_pin) {
    return late_nets;
  }
  const sta::PathExpanded expanded(drvr_path, sta);
  const size_t start_idx = expanded.startIndex();
  if (expanded.size() <= start_idx + 1) {
    return late_nets;
  }

  int logic_depth = 0;
  for (size_t idx = expanded.size() - 1; idx-- > start_idx;) {
    sta::Vertex* vertex = expanded.path(idx)->vertex(sta);
    if (vertex == nullptr || !vertex->isDriver(network)) {
      continue;
    }
    if (++logic_depth > kMaxConeDepth) {
      break;
    }
    if (logic_depth < kMinConeDepth) {
      continue;
    }
    sta::Pin* cand_pin = vertex->pin();
    sta::Net* cand_net = network->findFlatNet(cand_pin);
    if (cand_net != nullptr && cand_net != root_net
        && isEditableSignalNet(network, cand_net)
        && !resizer.dontTouch(cand_net)
        && !isClockOrConstantInAnyMode(sta, cand_pin)) {
      const auto seen = std::span(late_nets.nets).first(late_nets.size);
      if (std::ranges::find(seen, cand_net) == seen.end()) {
        late_nets.nets[late_nets.size++] = cand_net;
        late_nets.max_depth = logic_depth;
      }
    }
  }
  return late_nets;
}

// Collects eligible combinational instances in the bounded backward fanin cone
// of `root_info` (depth < max_depth) into a compact <= 64-node graph so
// sub-cone extraction per `late_net` avoids rescanning ODB nets.
BackwardFaninCone collectBackwardFaninCone(
    Resizer& resizer,
    const ShannonCellIndex& cell_index,
    const ConeInstInfo& root_info,
    sta::Instance* parent_module,
    const int max_depth,
    const ShannonNetTimingCache* net_cache)
{
  BackwardFaninCone cone;
  cone.reserve(kMaxBackwardFaninInsts);
  // Maps seen flat nets to their cone node index, or -1 if already checked and
  // rejected; avoids rescanning shared high-fanout nets within the 64-node cone
  // (every eligible cone gate is single-output, so out_net is 1:1 with inst).
  absl::flat_hash_map<sta::Net*, int> out_net_to_node;
  out_net_to_node.reserve(static_cast<size_t>(kMaxBackwardFaninInsts) * 2);

  cone.push_back(root_info);
  out_net_to_node.emplace(root_info.out_net, 0);

  sta::dbNetwork* network = resizer.dbNetwork();
  int level_begin = 0;
  // Root is depth 0; expanding depths 0..max_depth-2 populates nodes up
  // through depth max_depth-1 (max_depth logic stages total).
  for (int depth = 0; depth < max_depth - 1
                      && static_cast<int>(cone.size()) < kMaxBackwardFaninInsts;
       ++depth) {
    const int level_end = static_cast<int>(cone.size());
    if (level_begin == level_end) {
      break;
    }
    for (int node_idx = level_begin;
         node_idx < level_end
         && static_cast<int>(cone.size()) < kMaxBackwardFaninInsts;
         ++node_idx) {
      const int num_inputs = cone[node_idx].cell_info->num_inputs;
      for (int i = 0; i < num_inputs; ++i) {
        sta::Net* in_net = cone[node_idx].in_nets[i];
        const auto [net_it, inserted] = out_net_to_node.try_emplace(in_net, -1);
        if (!inserted) {
          continue;
        }
        const sta::Pin* drvr_pin
            = findEligibleDriverPin(network, in_net, net_cache);
        sta::Instance* drvr_inst
            = drvr_pin != nullptr ? network->instance(drvr_pin) : nullptr;
        if (drvr_inst == nullptr) {
          continue;
        }
        auto info = checkEligibleConeInst(
            resizer, cell_index, drvr_inst, parent_module, drvr_pin);
        if (!info.has_value()) {
          continue;
        }
        net_it->second = static_cast<int>(cone.size());
        cone.push_back(*info);
        if (static_cast<int>(cone.size()) >= kMaxBackwardFaninInsts) {
          break;
        }
      }
    }
    level_begin = level_end;
  }

  // Link each node's inputs to driving nodes already in the backward cone
  // (also resolves edges from leaf nodes without scanning their input nets).
  for (ConeInstInfo& node : cone) {
    for (int i = 0; i < node.cell_info->num_inputs; ++i) {
      if (const auto net_it = out_net_to_node.find(node.in_nets[i]);
          net_it != out_net_to_node.end() && net_it->second >= 0) {
        node.in_drvr_nodes[i] = static_cast<int8_t>(net_it->second);
      }
    }
  }
  return cone;
}

// Single O(V+E) post-order DFS from root (node 0) over `cone` that identifies
// all nodes depending on `late_net`, rejects cycles or oversized cones, and
// emits a topologically ordered sub-cone DAG with root at `topo[size - 1]`.
std::optional<ExtractedSubCone> extractSubConeDag(const BackwardFaninCone& cone,
                                                  sta::Net* late_net)
{
  // `node_to_topo` encodes DFS state: -3 = unvisited, -2 = visiting (cycle),
  // -1 = visited & independent of `late_net`, >= 0 = topo index in sub-cone.
  ExtractedSubCone dag;
  dag.node_to_topo.fill(-3);

  enum class DfsState : uint8_t
  {
    kClean,
    kReachesLate,
    kAbort,
  };

  const auto dfs = [&](auto&& self, const int node_idx) -> DfsState {
    const int8_t state = dag.node_to_topo[node_idx];
    if (state == -2) {
      return DfsState::kAbort;
    }
    if (state == -1) {
      return DfsState::kClean;
    }
    if (state >= 0) {
      return DfsState::kReachesLate;
    }

    dag.node_to_topo[node_idx] = -2;
    const ConeInstInfo& info = cone[node_idx];
    bool reaches_late = false;
    for (int i = 0; i < info.cell_info->num_inputs; ++i) {
      if (info.in_nets[i] == late_net) {
        reaches_late = true;
        continue;
      }
      const int8_t drvr_node = info.in_drvr_nodes[i];
      if (drvr_node < 0) {
        continue;
      }
      const DfsState child = self(self, drvr_node);
      if (child == DfsState::kAbort) {
        return DfsState::kAbort;
      }
      if (child == DfsState::kReachesLate) {
        reaches_late = true;
      }
    }
    if (!reaches_late) {
      dag.node_to_topo[node_idx] = -1;
      return DfsState::kClean;
    }
    if (dag.size >= kMaxShannonConeGates) {
      return DfsState::kAbort;
    }
    dag.node_to_topo[node_idx] = static_cast<int8_t>(dag.size);
    dag.topo[dag.size++] = &info;
    return DfsState::kReachesLate;
  };

  if (dfs(dfs, 0) != DfsState::kReachesLate || dag.size < 2) {
    return std::nullopt;
  }
  return dag;
}

bool hasExternalFanout(sta::dbNetwork* network,
                       const sta::Pin* out_pin,
                       sta::Net* out_net,
                       const ExtractedSubCone& dag)
{
  // Check flat pins first for O(1) early exit on external loads.
  bool external = false;
  forEachFlatNetPin(network, out_net, [&](const sta::Pin* pin) {
    if (pin == out_pin) {
      return true;
    }
    if (network->isTopLevelPort(pin) || network->isHierarchical(pin)) {
      external = true;
      return false;
    }
    sta::Instance* conn_inst = network->instance(pin);
    if (conn_inst == nullptr || dag.findInstIdx(conn_inst) < 0) {
      external = true;
      return false;
    }
    return true;
  });
  if (external || !network->hasHierarchy()) {
    return external;
  }

  // Flat net iteration does not visit module ports; on hierarchical designs
  // inspect all related dbModNets on `out_net` so deleting an internal cone
  // gate never leaves a module port undriven.
  if (odb::dbNet* db_net = network->staToDb(out_net)) {
    odb::PtrSet<odb::dbModNet> related_modnets;
    db_net->findRelatedModNets(related_modnets);
    for (odb::dbModNet* mod_net : related_modnets) {
      if (!mod_net->getModBTerms().empty()
          || !mod_net->getModITerms().empty()) {
        return true;
      }
    }
  }
  return false;
}

// Marks each cone gate deletable iff it has no external fanout and all of its
// cone consumers are deletable (propagated backward over `gates`).
void markDeletableGates(sta::dbNetwork* network,
                        const ExtractedSubCone& dag,
                        std::vector<ShannonConeGate>& gates)
{
  const int num_gates = static_cast<int>(gates.size());
  for (int i = num_gates - 2; i >= 0; --i) {
    if (gates[i].will_delete
        && hasExternalFanout(
            network, dag.topo[i]->out_pin, gates[i].out_net, dag)) {
      gates[i].will_delete = false;
    }
    if (!gates[i].will_delete) {
      for (int pin_idx = 0; pin_idx < gates[i].gate.num_inputs; ++pin_idx) {
        const ShannonSignalRef& input_ref = gates[i].gate.inputs[pin_idx];
        if (input_ref.kind == ShannonSignalRef::Kind::kGate) {
          gates[input_ref.index].will_delete = false;
        }
      }
    }
  }
}

void accumulateOrigConeCaps(ShannonConeSnapshot& snapshot)
{
  for (const ShannonConeGate& cone_gate : snapshot.gates) {
    if (!cone_gate.will_delete) {
      continue;
    }
    for (int pin_idx = 0; pin_idx < cone_gate.gate.num_inputs; ++pin_idx) {
      const ShannonSignalRef& input_ref = cone_gate.gate.inputs[pin_idx];
      if (input_ref.kind == ShannonSignalRef::Kind::kGate) {
        continue;
      }
      const sta::LibertyPort* port = cone_gate.gate.input_ports[pin_idx];
      const sta::LibertyPort* scene_port
          = port->scenePort(snapshot.scene_liberty_index);
      const float cap
          = scene_port != nullptr ? scene_port->capacitance() : 0.0f;
      if (input_ref.kind == ShannonSignalRef::Kind::kLateNet) {
        snapshot.late_input.orig_cone_cap += cap;
      } else if (input_ref.kind == ShannonSignalRef::Kind::kBoundaryInput) {
        snapshot.boundary_inputs[input_ref.index].orig_cone_cap += cap;
      }
    }
  }
}

float queryDesignMaxCap(const ConeExtractContext& ctx)
{
  if (ctx.net_cache->design_max_cap.has_value()) {
    return *ctx.net_cache->design_max_cap;
  }
  sta::dbSta* sta = ctx.resizer.sta();
  sta::dbNetwork* network = ctx.resizer.dbNetwork();
  float min_limit = std::numeric_limits<float>::infinity();
  if (sta::Cell* top_cell = network->cell(network->topInstance())) {
    for (const sta::Mode* mode : sta->modes()) {
      const sta::Sdc* sdc = mode->sdc();
      if (sdc == nullptr) {
        continue;
      }
      float limit = 0.0f;
      bool exists = false;
      sdc->capacitanceLimit(top_cell, ctx.min_max, limit, exists);
      if (exists && std::isfinite(limit)) {
        min_limit = std::min(min_limit, limit);
      }
    }
  }
  ctx.net_cache->design_max_cap = min_limit;
  return min_limit;
}

struct BaseSnapshot
{
  ShannonConeSnapshot snapshot;
  odb::Point root_loc;
  float root_load_cap{0.0f};
};

std::optional<BaseSnapshot> buildBaseSnapshot(const ConeExtractContext& ctx,
                                              const Target& target,
                                              sta::Pin* root_pin,
                                              sta::Instance* root_inst,
                                              sta::Vertex* root_vertex)
{
  sta::dbSta* sta = ctx.resizer.sta();
  sta::dbNetwork* network = ctx.resizer.dbNetwork();

  // Match queryVertexArrival()'s worst-of-rise/fall metric used for late_net
  // and boundary inputs so root_arrival and late_input.arrival are comparable.
  const float root_arrival = queryVertexArrival(
      sta, root_vertex, ctx.clk_edge, ctx.scenes, ctx.min_max);
  if (!std::isfinite(root_arrival)) {
    return std::nullopt;
  }

  const sta::Pvt* pvt = ctx.scene->sdc()->pvt(root_inst, ctx.min_max);
  if (pvt == nullptr) {
    pvt = ctx.scene->sdc()->operatingConditions(ctx.min_max);
  }
  double wire_res_per_m = 0.0;
  double wire_cap_per_m = 0.0;
  ctx.resizer.estimateParasitics()->wireSignalRC(
      ctx.scene, wire_res_per_m, wire_cap_per_m);
  const double dbu_to_m = ctx.resizer.dbuToMeters(1);

  float side_slack_floor = -std::numeric_limits<float>::infinity();
  if (target.estimator_context.has_value()) {
    side_slack_floor = target.estimator_context->side_slack_floor;
  } else {
    const sta::Slack worst_slack = sta->worstSlack(ctx.min_max);
    if (!sta::delayInf(worst_slack, sta)) {
      side_slack_floor = sta::delayAsFloat(worst_slack);
    }
  }

  return BaseSnapshot{
      .snapshot = {
          .root_pin = root_pin,
          .root_arrival = root_arrival,
          .design_max_cap = queryDesignMaxCap(ctx),
          .side_slack_rules = {
              .side_slack_floor = side_slack_floor,
              .side_floor_margin = ctx.options.side_floor_margin,
              .fanin_side_loss_weight = ctx.options.fanin_side_loss_weight,
              .slack_margin = ctx.options.slack_margin,
          },
          .wire_res_per_dbu = static_cast<float>(wire_res_per_m * dbu_to_m),
          .wire_cap_per_dbu = static_cast<float>(wire_cap_per_m * dbu_to_m),
          .pvt = pvt,
          .scene_liberty_index = ctx.scene_liberty_index,
          .gates = {},
          .boundary_inputs = {},
          .deleted_input_pins = {},
      },
      .root_loc = network->location(root_pin),
      .root_load_cap
      = ctx.resizer.graphDelayCalc()->loadCap(root_pin, ctx.scene, ctx.min_max),
  };
}

bool populateConeGates(const ConeExtractContext& ctx,
                       const BaseSnapshot& base,
                       const ExtractedSubCone& dag,
                       sta::Net* late_net,
                       std::vector<ShannonConeGate>& gates,
                       std::vector<sta::Net*>& boundary_nets)
{
  sta::dbNetwork* network = ctx.resizer.dbNetwork();
  gates.reserve(dag.size);

  for (int gate_idx = 0; gate_idx < dag.size; ++gate_idx) {
    const ConeInstInfo& info = *dag.topo[gate_idx];
    const ShannonCellInfo& cell_info = *info.cell_info;
    const bool is_root = (gate_idx == dag.size - 1);

    // Use link-corner drive_resistance so ShannonConePlanner::findCell()
    // compares against ShannonCellIndex's link-corner drive resistances in the
    // same corner on multi-corner designs.
    ShannonConeGate cone_gate{
        .gate = {
            .cell = info.cell,
            .out_port = cell_info.out_port,
            .input_ports = cell_info.input_ports,
            .num_inputs = cell_info.num_inputs,
            .loc = is_root ? base.root_loc : network->location(info.out_pin),
        },
        .inst = info.inst,
        .out_net = info.out_net,
        .drive_resistance = cell_info.drive_resistance,
        .orig_load_cap = is_root ? base.root_load_cap : 0.0f,
        .dont_use = cell_info.dont_use,
        .truth_table = cell_info.truth_table,
    };

    for (int pin_idx = 0; pin_idx < cell_info.num_inputs; ++pin_idx) {
      sta::Net* in_net = info.in_nets[pin_idx];
      if (in_net == late_net) {
        cone_gate.gate.inputs[pin_idx]
            = {.kind = ShannonSignalRef::Kind::kLateNet};
        continue;
      }
      const int8_t drvr_node = info.in_drvr_nodes[pin_idx];
      if (drvr_node >= 0 && dag.node_to_topo[drvr_node] >= 0) {
        cone_gate.gate.inputs[pin_idx] = {
            .kind = ShannonSignalRef::Kind::kGate,
            .index = dag.node_to_topo[drvr_node],
        };
        continue;
      }
      const auto boundary_it = std::ranges::find(boundary_nets, in_net);
      const int boundary_idx
          = static_cast<int>(boundary_it - boundary_nets.begin());
      if (boundary_it == boundary_nets.end()) {
        if (ctx.resizer.dontTouch(in_net)) {
          return false;
        }
        boundary_nets.push_back(in_net);
      }
      cone_gate.gate.inputs[pin_idx] = {
          .kind = ShannonSignalRef::Kind::kBoundaryInput,
          .index = boundary_idx,
      };
    }
    gates.push_back(cone_gate);
  }
  return !boundary_nets.empty();
}

std::shared_ptr<ShannonConeSnapshot> buildConeSnapshot(
    const ConeExtractContext& ctx,
    const BaseSnapshot& base,
    const ExtractedSubCone& dag,
    sta::Net* late_net)
{
  // Reject ineligible or non-improving late_net before allocating the snapshot
  // or scanning side loads.
  sta::dbNetwork* network = ctx.resizer.dbNetwork();
  const sta::Pin* late_drvr_pin
      = findEligibleDriverPin(network, late_net, ctx.net_cache);
  if (late_drvr_pin == nullptr) {
    return nullptr;
  }
  sta::Vertex* late_vertex = ctx.resizer.graph()->pinDrvrVertex(late_drvr_pin);
  if (late_vertex == nullptr) {
    return nullptr;
  }
  const float late_arrival = queryVertexArrival(
      ctx.resizer.sta(), late_vertex, ctx.clk_edge, ctx.scenes, ctx.min_max);
  if (!(base.snapshot.root_arrival > late_arrival + kShannonMinGainSeconds)) {
    return nullptr;
  }

  std::vector<ShannonConeGate> gates;
  std::vector<sta::Net*> boundary_nets;
  if (!populateConeGates(ctx, base, dag, late_net, gates, boundary_nets)) {
    return nullptr;
  }

  auto snapshot = std::make_shared<ShannonConeSnapshot>(base.snapshot);
  snapshot->gates = std::move(gates);

  // Determine deletable gates before populating side loads and orig_load_cap so
  // surviving (non-deleted) cone gates remain guarded as live loads and only
  // surviving gates query STA loadCap(). Record only external (late/boundary)
  // deleted input pins since internal cone nets are never side-checked.
  markDeletableGates(network, dag, snapshot->gates);
  sta::GraphDelayCalc* delay_calc = ctx.resizer.graphDelayCalc();
  for (int i = 0; i < dag.size; ++i) {
    if (snapshot->gates[i].will_delete) {
      for (int pin_idx = 0; pin_idx < dag.topo[i]->cell_info->num_inputs;
           ++pin_idx) {
        const ShannonSignalRef::Kind kind
            = snapshot->gates[i].gate.inputs[pin_idx].kind;
        if (kind == ShannonSignalRef::Kind::kLateNet
            || kind == ShannonSignalRef::Kind::kBoundaryInput) {
          snapshot->deleted_input_pins.push_back(dag.topo[i]->in_pins[pin_idx]);
        }
      }
    } else {
      snapshot->gates[i].orig_load_cap
          = delay_calc->loadCap(dag.topo[i]->out_pin, ctx.scene, ctx.min_max);
    }
  }

  snapshot->late_input = populateNetInput(
      ctx, late_net, snapshot->deleted_input_pins, late_drvr_pin, late_arrival);

  snapshot->boundary_inputs.reserve(boundary_nets.size());
  for (sta::Net* boundary_net : boundary_nets) {
    ShannonBoundaryInput boundary_input
        = populateNetInput(ctx, boundary_net, snapshot->deleted_input_pins);
    if (boundary_input.drvrPin() == nullptr) {
      return nullptr;
    }
    // Unconstrained boundary inputs (e.g. primary inputs without
    // set_input_delay) report non-finite STA arrivals; treat them as early
    // (0.0s) so cofactor timing propagation stays finite.
    if (!std::isfinite(boundary_input.arrival)) {
      boundary_input.arrival = 0.0f;
    }
    snapshot->boundary_inputs.push_back(std::move(boundary_input));
  }

  accumulateOrigConeCaps(*snapshot);
  return snapshot;
}

}  // namespace

bool isShannonRootEligible(Resizer& resizer, sta::Instance* inst)
{
  resizer.ensureShannonCellIndex();
  return eligibleConeCellInfo(resizer, resizer.shannonCellIndex(), inst)
         != nullptr;
}

std::vector<std::shared_ptr<const ShannonConeSnapshot>> extractShannonCones(
    Resizer& resizer,
    const Target& target,
    const ShannonExtractOptions& options)
{
  std::vector<std::shared_ptr<const ShannonConeSnapshot>> results;
  sta::Pin* root_pin = target.driver_pin;
  sta::Graph* graph = resizer.graph();
  if (root_pin == nullptr || graph == nullptr) {
    return results;
  }

  const sta::MinMax* min_max = target.minMax(resizer);
  if (min_max != sta::MinMax::max()) {
    return results;
  }

  sta::dbNetwork* network = resizer.dbNetwork();
  sta::dbSta* sta = resizer.sta();
  sta::Instance* root_inst = network->instance(root_pin);
  sta::Instance* parent_module = network->getOwningInstanceParent(root_pin);
  resizer.ensureShannonCellIndex();
  const auto root_info = checkEligibleConeInst(
      resizer, resizer.shannonCellIndex(), root_inst, parent_module);
  if (!root_info.has_value() || root_info->out_pin != root_pin) {
    return results;
  }

  sta::Vertex* root_vertex = graph->pinDrvrVertex(root_pin);
  if (root_vertex == nullptr) {
    return results;
  }

  const sta::Path* drvr_path
      = options.ignore_cached_paths ? nullptr : target.driverPath(resizer);
  if (drvr_path == nullptr) {
    sta->findRequired(root_vertex);
    drvr_path = sta->vertexWorstSlackPath(root_vertex, min_max);
  }
  if (drvr_path == nullptr) {
    return results;
  }
  // Always match `scene` to `drvr_path` so clk_edge, arrivals, parasitics, and
  // Liberty tables belong to the same MCMM scene/mode.
  const sta::Scene* scene = drvr_path->scene(sta);
  if (scene == nullptr) {
    return results;
  }

  const CandidateLateNets candidate_late_nets = collectCandidateLateNets(
      resizer, drvr_path, root_pin, root_info->out_net);
  if (candidate_late_nets.size == 0) {
    return results;
  }

  const BackwardFaninCone fanin_cone
      = collectBackwardFaninCone(resizer,
                                 resizer.shannonCellIndex(),
                                 *root_info,
                                 parent_module,
                                 candidate_late_nets.max_depth,
                                 options.net_cache);
  if (fanin_cone.size() < 2) {
    return results;
  }

  ShannonNetTimingCache local_cache;
  ShannonNetTimingCache* net_cache
      = options.net_cache != nullptr ? options.net_cache : &local_cache;

  const ConeExtractContext ctx{
      .resizer = resizer,
      .scene = scene,
      .min_max = min_max,
      .clk_edge = drvr_path->clkEdge(sta),
      .scene_liberty_index = static_cast<int>(scene->libertyIndex(min_max)),
      .scenes = {const_cast<sta::Scene*>(scene)},
      .options = options,
      .net_cache = net_cache,
  };
  std::optional<BaseSnapshot> base_snapshot;
  for (int i = 0; i < candidate_late_nets.size; ++i) {
    sta::Net* late_net = candidate_late_nets.nets[i];
    const auto dag = extractSubConeDag(fanin_cone, late_net);
    if (!dag.has_value()) {
      continue;
    }
    if (!base_snapshot.has_value()) {
      base_snapshot
          = buildBaseSnapshot(ctx, target, root_pin, root_inst, root_vertex);
      if (!base_snapshot.has_value()) {
        return results;
      }
    }
    auto snapshot = buildConeSnapshot(ctx, *base_snapshot, *dag, late_net);
    if (snapshot != nullptr) {
      results.push_back(std::move(snapshot));
    }
  }

  return results;
}

}  // namespace rsz
