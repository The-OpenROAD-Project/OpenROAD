// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PlanMaterializer.hh"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DecomposeContext.hh"
#include "DecomposeGuard.hh"
#include "DecomposeTypes.hh"
#include "ElectricalLimits.hh"
#include "PaddedDensityGrid.hh"
#include "PrimitiveCatalog.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "utl/Logger.h"

namespace rsz {

namespace {

using utl::RSZ;

constexpr float kArrivalSentinel = kDecompArrivalSentinel;
constexpr float kFanoutEpsilon = kDecompFanoutEpsilon;

}  // namespace

PlanMaterializer::PlanMaterializer(Resizer& resizer,
                                   const PrimitiveCatalog& catalog,
                                   DecomposeGuard& guard,
                                   PaddedDensityGrid& padded_density_grid,
                                   const TimingModelConfig& timing_model)
    : resizer_(resizer),
      catalog_(catalog),
      guard_(guard),
      padded_density_grid_(padded_density_grid),
      timing_model_(timing_model)
{
}

double PlanMaterializer::computePlanPaddedDeltaDbu2(
    odb::dbInst* db_anchor,
    odb::dbInst* db_secondary,
    const DecompPlan& plan) const
{
  dpl::Opendp* opendp = resizer_.opendp();
  if (opendp == nullptr || !opendp->havePadding()) {
    return 0.0;
  }
  padded_density_grid_.ensureRowsReady(resizer_.block());
  sta::dbNetwork* db_network = resizer_.dbNetwork();

  const auto existing_padded_dbu2 = [&](odb::dbInst* inst) -> double {
    if (inst == nullptr || !inst->isPlaced()) {
      return 0.0;
    }
    return padded_density_grid_.paddedAreaDbu2(opendp, inst);
  };

  // canMaterializePlan() checked every node cell.
  double after_dbu2 = 0.0;
  for (const DecompNode& node : plan.nodes) {
    after_dbu2 += padded_density_grid_.paddedAreaDbu2(
        opendp, db_network->staToDb(node.cell));
  }
  const double before_dbu2
      = existing_padded_dbu2(db_anchor) + existing_padded_dbu2(db_secondary);
  return after_dbu2 - before_dbu2;
}

namespace {

odb::Point findNetDriverLoc(sta::dbNetwork* db_network,
                            const sta::Net* net,
                            const sta::Instance* self_a,
                            const sta::Instance* self_b,
                            const odb::Point& default_loc)
{
  if (net == nullptr) {
    return default_loc;
  }
  int64_t sx = 0;
  int64_t sy = 0;
  int cnt = 0;
  std::unique_ptr<sta::NetConnectedPinIterator> npit(
      db_network->connectedPinIterator(net));
  while (npit->hasNext()) {
    const sta::Pin* np = npit->next();
    const sta::Instance* inst = db_network->instance(np);
    if (!db_network->isDriver(np) || inst == self_a || inst == self_b) {
      continue;
    }
    const odb::Point pt = db_network->location(np);
    sx += pt.x();
    sy += pt.y();
    ++cnt;
  }
  return cnt > 0 ? odb::Point{static_cast<int>(sx / cnt),
                              static_cast<int>(sy / cnt)}
                 : default_loc;
}

void invalidateBoundaryNets(Resizer& resizer,
                            const std::vector<sta::Net*>& in_sta_nets,
                            sta::Net* out_sta_net)
{
  for (sta::Net* net : in_sta_nets) {
    resizer.invalidateParasitics(net);
  }
  resizer.invalidateParasitics(out_sta_net);
}

}  // namespace

// Reject a plan whose node cell lost its timing arcs or OpenDB master after
// planning.
bool PlanMaterializer::canMaterializePlan(const DecompPlan& plan) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  for (const DecompNode& node : plan.nodes) {
    if (node.cell == nullptr || guard_.hasLibraryDisabledTiming(node.cell)
        || db_network->staToDb(node.cell) == nullptr) {
      return false;
    }
  }
  return true;
}

void PlanMaterializer::assignNodeLocations(
    const DecompPlan& plan,
    const odb::Point& orig_loc,
    const std::vector<odb::Point>& in_locs,
    std::vector<odb::Point>& node_locs) const
{
  const int k = static_cast<int>(in_locs.size());
  const int n = static_cast<int>(plan.nodes.size());
  node_locs.resize(n, orig_loc);
  const int max_shift_dbu = resizer_.metersToDbu(catalog_.maxLeafShiftM());

  for (int i = 0; i + 1 < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    int64_t sx = 0;
    int64_t sy = 0;
    for (int p = 0; p < node.arity; ++p) {
      const int src = node.fanins[p];
      const odb::Point pt = src < k ? in_locs[src] : node_locs[src - k];
      sx += pt.x();
      sy += pt.y();
    }
    const odb::Point fanin_pt{static_cast<int>(sx / node.arity),
                              static_cast<int>(sy / node.arity)};
    const int tx = (3 * orig_loc.x() + fanin_pt.x()) / 4;
    const int ty = (3 * orig_loc.y() + fanin_pt.y()) / 4;
    const int dx = std::clamp(tx - orig_loc.x(), -max_shift_dbu, max_shift_dbu);
    const int dy = std::clamp(ty - orig_loc.y(), -max_shift_dbu, max_shift_dbu);
    node_locs[i] = odb::Point{orig_loc.x() + dx, orig_loc.y() + dy};
  }
  if (n > 0) {
    node_locs[n - 1] = orig_loc;
  }
}

void PlanMaterializer::instantiatePlanNodes(
    const DecompPlan& plan,
    const PlanInstantiateSpec& spec,
    std::vector<sta::Instance*>& created_insts)
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  const int k = static_cast<int>(spec.in_sta_nets->size());
  const int n = static_cast<int>(plan.nodes.size());

  std::vector<sta::Net*> internal_nets(n - 1, nullptr);
  for (int i = 0; i < n - 1; ++i) {
    const std::string net_name = spec.base_name + "_dnet" + std::to_string(i);
    sta::Net* mnet = db_network->makeNet(
        net_name, spec.parent, odb::dbNameUniquifyType::IF_NEEDED);
    if (odb::dbNet* mdb = db_network->staToDb(mnet)) {
      mdb->setSigType(spec.sig_type);
    }
    internal_nets[i] = mnet;
  }

  created_insts.reserve(n);
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    const std::string inst_name = spec.base_name + "_dg" + std::to_string(i);
    sta::Instance* ginst
        = resizer_.makeInstance(node.cell,
                                inst_name.c_str(),
                                spec.parent,
                                (*spec.node_locs)[i],
                                odb::dbNameUniquifyType::IF_NEEDED);
    if (odb::dbInst* g_db = db_network->staToDb(ginst)) {
      guard_.markDecomposedInst(g_db->getId());
      // Supplies, region and group are left to the existing flow, as for
      // other inserted cells; only an unplaced victim stays unplaced.
      if (!spec.victim_placed) {
        g_db->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);
      }
    }
    created_insts.push_back(ginst);

    for (int p = 0; p < node.arity; ++p) {
      const int src = node.fanins[p];
      sta::LibertyPort* in_port = node.in_ports[p];
      sta::Net* src_net
          = src < k ? (*spec.in_sta_nets)[src] : internal_nets[src - k];
      sta->connectPin(ginst, in_port, src_net);
      if (src < k && (*spec.in_hier_nets)[src] != nullptr) {
        if (sta::Pin* gpin = db_network->findPin(ginst, in_port)) {
          if (odb::dbITerm* iterm = db_network->flatPin(gpin)) {
            iterm->connect((*spec.in_hier_nets)[src]);
          }
        }
      }
    }

    sta::Net* dst_net = (i == n - 1) ? spec.out_sta_net : internal_nets[i];
    sta->connectPin(ginst, node.out_port, dst_net);
    if (i == n - 1 && spec.out_hier_net != nullptr) {
      if (sta::Pin* gpin = db_network->findPin(ginst, node.out_port)) {
        if (odb::dbITerm* iterm = db_network->flatPin(gpin)) {
          iterm->connect(spec.out_hier_net);
        }
      }
    }
  }

  for (sta::Net* net : internal_nets) {
    resizer_.invalidateParasitics(net);
  }
}

void PlanMaterializer::disconnectInstancePins(sta::Instance* inst) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  std::vector<sta::Pin*> pins;
  std::unique_ptr<sta::InstancePinIterator> pit(db_network->pinIterator(inst));
  while (pit->hasNext()) {
    pins.push_back(pit->next());
  }
  for (sta::Pin* vp : pins) {
    sta->disconnectPin(vp);
  }
}

bool PlanMaterializer::collectPlanInputNets(
    sta::Instance* orig_inst,
    sta::Instance* sink_inst,
    const DecompPlan& plan,
    std::vector<sta::Net*>& in_sta_nets,
    std::vector<odb::dbModNet*>& in_hier_nets,
    std::vector<odb::Point>& in_locs) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  const int k = static_cast<int>(plan.input_bindings.size());
  in_sta_nets.assign(k, nullptr);
  in_hier_nets.assign(k, nullptr);
  in_locs.resize(k);
  for (int i = 0; i < k; ++i) {
    const DecompInputBinding& binding = plan.input_bindings[i];
    sta::Instance* owner = binding.from_sink ? sink_inst : orig_inst;
    sta::Pin* pin = db_network->findPin(owner, binding.port);
    odb::dbNet* fn = pin != nullptr ? db_network->flatNet(pin) : nullptr;
    sta::Net* snet = fn != nullptr ? db_network->dbToSta(fn) : nullptr;
    if (pin == nullptr || !guard_.isSignalNetEditable(snet, fn)) {
      return false;
    }
    in_sta_nets[i] = snet;
    in_hier_nets[i] = db_network->hierNet(pin);
    in_locs[i] = findNetDriverLoc(
        db_network, snet, orig_inst, sink_inst, db_network->location(pin));
  }
  return true;
}

namespace {

void accumulateVictimInputFanout(Resizer& resizer,
                                 sta::dbNetwork* db_network,
                                 sta::Instance* inst,
                                 std::unordered_map<uint32_t, float>& fo_by_net)
{
  if (inst == nullptr) {
    return;
  }
  std::unique_ptr<sta::InstancePinIterator> pit(db_network->pinIterator(inst));
  while (pit->hasNext()) {
    const sta::Pin* pin = pit->next();
    if (!db_network->direction(pin)->isInput()) {
      continue;
    }
    odb::dbNet* fn = db_network->flatNet(pin);
    sta::LibertyPort* lp = db_network->libertyPort(pin);
    if (fn != nullptr && lp != nullptr) {
      fo_by_net[fn->getId()] += resizer.portFanoutLoad(lp);
    }
  }
}

void accumulateVictimInputCapRf(
    sta::dbNetwork* db_network,
    sta::Instance* inst,
    const sta::Scene* sc,
    const sta::MinMax* max_mm,
    std::unordered_map<uint32_t, std::array<float, 2>>& cap_by_net,
    std::unordered_map<uint32_t, const sta::Pin*>& sample_pin_by_net)
{
  if (inst == nullptr) {
    return;
  }
  sta::LibertyCell* v_cell = db_network->libertyCell(inst);
  std::unique_ptr<sta::InstancePinIterator> pit(db_network->pinIterator(inst));
  while (pit->hasNext()) {
    const sta::Pin* pin = pit->next();
    if (!db_network->direction(pin)->isInput()) {
      continue;
    }
    odb::dbNet* fn = db_network->flatNet(pin);
    const sta::LibertyPort* lp = db_network->libertyPort(pin);
    if (fn == nullptr || lp == nullptr) {
      continue;
    }
    const std::array<float, 2> cap_rf
        = sceneCellPortCapRf(v_cell, lp, sc, max_mm);
    std::array<float, 2>& acc = cap_by_net[fn->getId()];
    acc[0] += cap_rf[0];
    acc[1] += cap_rf[1];
    sample_pin_by_net.try_emplace(fn->getId(), pin);
  }
}

void accumulatePlanInputCapRf(
    sta::dbNetwork* db_network,
    const DecompPlan& plan,
    const std::vector<sta::Net*>& in_sta_nets,
    const sta::Scene* sc,
    const sta::MinMax* max_mm,
    std::unordered_map<uint32_t, std::array<float, 2>>& cap_by_net)
{
  const int k = static_cast<int>(in_sta_nets.size());
  for (const DecompNode& node : plan.nodes) {
    for (int p = 0; p < node.arity; ++p) {
      const int src = node.fanins[p];
      if (src < 0 || src >= k || node.in_ports[p] == nullptr) {
        continue;
      }
      odb::dbNet* fn = db_network->staToDb(in_sta_nets[src]);
      if (fn == nullptr) {
        continue;
      }
      const std::array<float, 2> cap_rf
          = sceneCellPortCapRf(node.cell, node.in_ports[p], sc, max_mm);
      std::array<float, 2>& acc = cap_by_net[fn->getId()];
      acc[0] += cap_rf[0];
      acc[1] += cap_rf[1];
    }
  }
}

}  // namespace

bool PlanMaterializer::preservesPlanMaxCap(
    sta::Instance* orig_inst,
    sta::Instance* sink_inst,
    const DecompPlan& plan,
    const std::vector<sta::Net*>& in_sta_nets) const
{
  constexpr float kCapLimitEps = 1.0e-18f;
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  if (plan.nodes.empty() || sta->scenes().empty()) {
    return true;
  }
  sta->checkCapacitancesPreamble(sta->scenes());
  est::EstimateParasitics* ep = resizer_.estimateParasitics();
  const bool ensure_placement_wire
      = ep != nullptr
        && ep->getParasiticsSrc() == est::ParasiticsSrc::kPlacement;

  std::vector<std::pair<uint32_t, sta::Net*>> unique_in_nets;
  unique_in_nets.reserve(in_sta_nets.size());
  std::unordered_set<uint32_t> seen_in_net_ids;
  for (sta::Net* in_net : in_sta_nets) {
    odb::dbNet* fn = db_network->staToDb(in_net);
    if (fn != nullptr && seen_in_net_ids.insert(fn->getId()).second) {
      unique_in_nets.emplace_back(fn->getId(), in_net);
    }
  }

  const auto lookup_cap_rf = [](const auto& map, const uint32_t nid) {
    const auto it = map.find(nid);
    return it != map.end() ? it->second : std::array<float, 2>{0.0f, 0.0f};
  };

  for (sta::Scene* sc : sta->scenes()) {
    if (sc == nullptr) {
      continue;
    }
    std::unordered_map<uint32_t, std::array<float, 2>> orig_cap_by_net;
    std::unordered_map<uint32_t, const sta::Pin*> sample_pin_by_net;
    accumulateVictimInputCapRf(
        db_network, orig_inst, sc, max_mm, orig_cap_by_net, sample_pin_by_net);
    accumulateVictimInputCapRf(
        db_network, sink_inst, sc, max_mm, orig_cap_by_net, sample_pin_by_net);

    std::unordered_map<uint32_t, std::array<float, 2>> new_cap_by_net;
    accumulatePlanInputCapRf(
        db_network, plan, in_sta_nets, sc, max_mm, new_cap_by_net);

    for (const auto& [nid, in_net] : unique_in_nets) {
      const auto sample_it = sample_pin_by_net.find(nid);
      if (sample_it != sample_pin_by_net.end()
          && resizer_.skipsFaninMaxCap(sample_it->second, sc->mode())) {
        continue;
      }
      const std::array<float, 2> orig_rf = lookup_cap_rf(orig_cap_by_net, nid);
      const std::array<float, 2> new_rf = lookup_cap_rf(new_cap_by_net, nid);
      const std::array<float, 2> delta_rf{
          new_rf[0] - orig_rf[0],
          new_rf[1] - orig_rf[1],
      };
      if (delta_rf[0] <= kCapLimitEps && delta_rf[1] <= kCapLimitEps) {
        continue;
      }
      std::unique_ptr<sta::NetConnectedPinIterator> npit(
          db_network->connectedPinIterator(in_net));
      while (npit->hasNext()) {
        const sta::Pin* dp = npit->next();
        if (!db_network->isDriver(dp)) {
          continue;
        }
        if (ensure_placement_wire) {
          ep->ensureWireParasitic(dp);
        }
        float cap_limit = 0.0f;
        if (!findPinMaxCapacitance(sta, dp, sc, max_mm, cap_limit)) {
          continue;
        }
        const std::array<float, 2> cur_rf = pinLoadCapRf(sta, dp, sc, max_mm);
        for (int rf = 0; rf < 2; ++rf) {
          if (delta_rf[rf] > kCapLimitEps
              && cur_rf[rf] + delta_rf[rf] > cap_limit + kCapLimitEps) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

bool PlanMaterializer::preservesPlanMaxFanout(
    sta::Instance* orig_inst,
    sta::Instance* sink_inst,
    const DecompPlan& plan,
    const std::vector<sta::Net*>& in_sta_nets,
    sta::Net* out_sta_net) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  if (plan.nodes.empty() || out_sta_net == nullptr) {
    return true;
  }
  guard_.ensureStaCheckPreambles();

  std::unordered_map<uint32_t, float> orig_fo_by_net;
  accumulateVictimInputFanout(resizer_, db_network, orig_inst, orig_fo_by_net);
  accumulateVictimInputFanout(resizer_, db_network, sink_inst, orig_fo_by_net);

  const int k = static_cast<int>(in_sta_nets.size());
  const int n = static_cast<int>(plan.nodes.size());
  std::unordered_map<uint32_t, float> new_fo_by_net;
  std::vector<float> internal_fo(n, 0.0f);
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    for (int p = 0; p < node.arity; ++p) {
      const float fo = node.in_ports[p] != nullptr
                           ? resizer_.portFanoutLoad(node.in_ports[p])
                           : 0.0f;
      const int src = node.fanins[p];
      if (src < k) {
        if (odb::dbNet* fn = db_network->staToDb(in_sta_nets[src])) {
          new_fo_by_net[fn->getId()] += fo;
        }
      } else if (src - k >= 0 && src - k < n) {
        internal_fo[src - k] += fo;
      }
    }
  }

  std::unordered_set<uint32_t> checked_nets;
  for (sta::Net* in_net : in_sta_nets) {
    odb::dbNet* fn = db_network->staToDb(in_net);
    if (fn == nullptr || !checked_nets.insert(fn->getId()).second) {
      continue;
    }
    const float delta
        = new_fo_by_net[fn->getId()] - orig_fo_by_net[fn->getId()];
    if (delta <= kFanoutEpsilon) {
      continue;
    }
    std::unique_ptr<sta::NetConnectedPinIterator> npit(
        db_network->connectedPinIterator(in_net));
    while (npit->hasNext()) {
      const sta::Pin* dp = npit->next();
      if (!db_network->isDriver(dp)) {
        continue;
      }
      const float hr = driverFanoutHeadroom(
          sta, dp, max_mm, timing_model_.driver_fanout_margin);
      if (delta > hr + kFanoutEpsilon) {
        return false;
      }
    }
  }
  for (int i = 0; i + 1 < n; ++i) {
    const float max_fo = minModeFanout(catalog_.queryOutputModeMaxFanouts(
        plan.nodes[i].cell, plan.nodes[i].out_port));
    if (max_fo < 0.5f * kArrivalSentinel
        && internal_fo[i] > max_fo + kFanoutEpsilon) {
      return false;
    }
  }
  sta::Instance* orig_root = sink_inst != nullptr ? sink_inst : orig_inst;
  const sta::LibertyPort* orig_out_port = plan.rootOutPort();
  const sta::Pin* orig_out_pin = db_network->findPin(orig_root, orig_out_port);
  const float out_ext_fo = catalog_.computeNetExternalFanoutLoad(
      orig_out_pin, orig_inst, sink_inst);
  const std::vector<float> orig_mode_fo = catalog_.queryOutputModeMaxFanouts(
      db_network->libertyCell(orig_root), orig_out_port);
  const std::vector<float> root_mode_fo = catalog_.queryOutputModeMaxFanouts(
      plan.nodes.back().cell, plan.nodes.back().out_port);
  return !exceedsRootFanoutLimit(out_ext_fo, root_mode_fo, orig_mode_fo);
}

bool PlanMaterializer::applyPlan(const DecompPlan& plan,
                                 std::vector<sta::Instance*>& created_insts,
                                 const bool check_live_max_cap)
{
  created_insts.clear();
  if (!plan.valid()) {
    return false;
  }
  const bool is_super = plan.isSupergate();
  if (is_super && plan.sink_out_port == nullptr) {
    return false;
  }

  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  odb::dbBlock* block = db_network->block();
  odb::dbInst* db_orig = block->findInst(plan.orig_inst_name.c_str());
  sta::Instance* orig_inst
      = db_orig != nullptr ? db_network->dbToSta(db_orig) : nullptr;
  odb::dbInst* db_sink
      = is_super ? block->findInst(plan.sink_inst_name.c_str()) : nullptr;
  sta::Instance* sink_inst
      = db_sink != nullptr ? db_network->dbToSta(db_sink) : nullptr;
  if (!guard_.isDecomposableInstance(orig_inst)
      || (is_super
          && (!guard_.isDecomposableInstance(sink_inst)
              || !DecomposeGuard::haveSameSupplyNets(db_orig, db_sink)))
      || !canMaterializePlan(plan)
      || resizer_.maxAreaHeadroom(plan.area_delta).value_or(0.0) < 0.0) {
    return false;
  }

  sta::Net* mid_sta_net = nullptr;
  if (is_super) {
    sta::Pin* mid_pin = db_network->findPin(orig_inst, plan.orig_out_port);
    odb::dbNet* mid_flat
        = mid_pin != nullptr ? db_network->flatNet(mid_pin) : nullptr;
    mid_sta_net = mid_flat != nullptr ? db_network->dbToSta(mid_flat) : nullptr;
    if (!guard_.isRemovableMidNet(mid_sta_net, mid_flat)
        || db_network->hierNet(mid_pin) != nullptr
        || !mid_flat->getBTerms().empty()
        || mid_flat->getITerms().size() != 2U) {
      return false;
    }
  }

  sta::Instance* root_inst = is_super ? sink_inst : orig_inst;
  odb::dbInst* db_anchor = is_super ? db_sink : db_orig;
  odb::dbInst* db_secondary = is_super ? db_orig : nullptr;
  sta::Pin* root_out_pin = db_network->findPin(root_inst, plan.rootOutPort());
  odb::dbNet* out_flat
      = root_out_pin != nullptr ? db_network->flatNet(root_out_pin) : nullptr;
  sta::Net* out_sta_net
      = out_flat != nullptr ? db_network->dbToSta(out_flat) : nullptr;
  if (root_out_pin == nullptr
      || !guard_.isSignalNetEditable(out_sta_net, out_flat)) {
    return false;
  }

  std::vector<sta::Net*> in_sta_nets;
  std::vector<odb::dbModNet*> in_hier_nets;
  std::vector<odb::Point> in_locs;
  if (!collectPlanInputNets(
          orig_inst, sink_inst, plan, in_sta_nets, in_hier_nets, in_locs)
      || (check_live_max_cap
          && !preservesPlanMaxCap(orig_inst, sink_inst, plan, in_sta_nets))
      || !preservesPlanMaxFanout(
          orig_inst, sink_inst, plan, in_sta_nets, out_sta_net)) {
    return false;
  }

  odb::Point anchor_center;
  const bool anchor_has_center
      = PaddedDensityGrid::placedInstCenter(db_anchor, anchor_center);
  const bool track_density
      = anchor_has_center
        && (plan.nodes.size() > 1U || padded_density_grid_.instancesReady());
  const double padded_delta = track_density ? computePlanPaddedDeltaDbu2(
                                                  db_anchor, db_secondary, plan)
                                            : 0.0;
  if (anchor_has_center && plan.nodes.size() > 1U && padded_delta > 0.0
      && padded_delta > padded_density_grid_.queryHeadroomDbu2(
             block, resizer_.opendp(), anchor_center)) {
    return false;
  }

  std::vector<odb::Point> node_locs;
  assignNodeLocations(plan, db_anchor->getLocation(), in_locs, node_locs);
  const PlanInstantiateSpec spec{
      .parent = db_network->getOwningInstanceParent(root_out_pin),
      .victim_placed = db_anchor->isPlaced(),
      .base_name = db_network->name(root_inst),
      .sig_type = out_flat->getSigType(),
      .in_sta_nets = &in_sta_nets,
      .in_hier_nets = &in_hier_nets,
      .out_sta_net = out_sta_net,
      .out_hier_net = db_network->hierNet(root_out_pin),
      .node_locs = &node_locs,
  };
  float victim_area
      = catalog_.cellAreaMeters2(db_network->libertyCell(orig_inst));
  if (is_super) {
    victim_area += catalog_.cellAreaMeters2(db_network->libertyCell(sink_inst));
  }
  {
    const PaddedDensityGrid::ScopedSuppressInvalidation suppress_dirty(
        padded_density_grid_);
    disconnectInstancePins(orig_inst);
    if (is_super) {
      disconnectInstancePins(sink_inst);
    }
    resizer_.designAreaIncr(-victim_area);
    if (is_super) {
      resizer_.estimateParasitics()->removeNetFromParasiticsInvalid(
          mid_sta_net);
      sta->deleteNet(mid_sta_net);
    }
    sta->deleteInstance(orig_inst);
    if (is_super) {
      sta->deleteInstance(sink_inst);
    }
    instantiatePlanNodes(plan, spec, created_insts);
  }
  if (anchor_has_center) {
    padded_density_grid_.recordExpansionDbu2(anchor_center, padded_delta);
  }
  invalidateBoundaryNets(resizer_, in_sta_nets, out_sta_net);
  debugPrint(resizer_.logger(),
             RSZ,
             "decompose_move",
             1,
             "ACCEPT DecomposeMove: {} -> {} gates (gain={})",
             spec.base_name,
             created_insts.size(),
             sta::delayAsString(plan.slack_gain, 5, sta));
  return true;
}

}  // namespace rsz
