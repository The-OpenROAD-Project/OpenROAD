// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "LrSubproblem.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "LrState.hh"
#include "ObjectivePower.hh"
#include "SequentialTimingEstimator.hh"
#include "boost/container/small_vector.hpp"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Sta.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "sta/Variables.hh"

namespace rsz {

namespace {

std::optional<float> finiteSlew(const float slew)
{
  return std::isnan(slew) ? std::nullopt : std::optional<float>(slew);
}

float finiteKey(const float key)
{
  return std::isfinite(key) ? key : 0.0f;
}

float negativeSlackAfter(const float slack, const float delay_delta)
{
  return std::min(0.0f, slack - delay_delta);
}

float vertexSlack(const sta::Graph* graph,
                  const LrSubproblem::SnapshotInputs& in,
                  sta::Vertex* v)
{
  const sta::VertexId vid = graph->id(v);
  return std::cmp_less(vid, in.vertex_slack_size) ? in.vertex_slack[vid] : 0.0f;
}

float snapshotPower(const LrSubproblem::GateSnapshot& snap,
                    sta::LibertyCell* cell,
                    const float leakage)
{
  return snap.objective_power == nullptr
             ? leakage
             : snap.objective_power->power(cell, leakage, snap.power_inputs);
}

// Returns true for OpenSTA delay calculators that inherit LumpedCapDelayCalc
// and therefore evaluate GateTableModel::gateDelay directly when called with
// parasitic == nullptr (as Resizer::gateDelay does). Excludes UnitDelayCalc
// and PrimaDelayCalc.
bool isTableDelayCalcSupported(const std::string_view name)
{
  return name == "lumped_cap" || name == "dmp_ceff_elmore"
         || name == "dmp_ceff_two_pole" || name == "arnoldi"
         || name == "ccs_ceff";
}

// Returns std::nullopt if `delay_model` cannot be represented as a 1D slice in
// load_cap, nullptr if constant in load_cap, or the load_cap TableAxis when
// size >= 2.
std::optional<const sta::TableAxis*> delayCapAxisIfLinear(
    const sta::TableModel* delay_model)
{
  const auto isFixed = [](const sta::TableAxisVariable var) {
    return var == sta::TableAxisVariable::input_transition_time
           || var == sta::TableAxisVariable::input_net_transition
           || var
                  == sta::TableAxisVariable::
                      related_out_total_output_net_capacitance;
  };

  const int order = delay_model->order();
  if (order < 0 || order > 2) {
    return std::nullopt;
  }
  const std::array<const sta::TableAxis*, 2> axes
      = {delay_model->axis1(), delay_model->axis2()};
  const sta::TableAxis* cap_axis = nullptr;
  for (int i = 0; i < order; ++i) {
    const sta::TableAxis* axis = axes[i];
    if (axis == nullptr) {
      return std::nullopt;
    }
    if (axis->variable()
        == sta::TableAxisVariable::total_output_net_capacitance) {
      if (cap_axis != nullptr) {
        return std::nullopt;
      }
      cap_axis = axis;
    } else if (!isFixed(axis->variable())) {
      return std::nullopt;
    }
  }
  if (cap_axis == nullptr || cap_axis->size() <= 1) {
    return nullptr;
  }
  const auto& values = cap_axis->values();
  if (!std::isfinite(values.front()) || !std::isfinite(values.back())
      || std::ranges::adjacent_find(values, [](const float a, const float b) {
           return !(b > a);
         }) != values.end()) {
    return std::nullopt;
  }
  return cap_axis;
}

bool isSupplyIterm(odb::dbITerm* iterm)
{
  if (iterm->getSigType().isSupply()) {
    return true;
  }
  odb::dbNet* net = iterm->getNet();
  return net != nullptr && net->isSpecial() && net->getSigType().isSupply();
}

template <typename Fn>
bool visitInstancePins(sta::Instance* inst, sta::dbNetwork* db_network, Fn&& fn)
{
  if (odb::dbInst* db_inst = db_network->staToDb(inst)) {
    for (odb::dbITerm* iterm : db_inst->getITerms()) {
      if (!isSupplyIterm(iterm) && !fn(db_network->dbToSta(iterm))) {
        return false;
      }
    }
  }
  return true;
}

sta::Pin* findUpstreamDriverPin(sta::Graph* graph,
                                sta::Vertex* in_v,
                                const sta::Pin* pin)
{
  sta::VertexInEdgeIterator wire_it(in_v, graph);
  while (wire_it.hasNext()) {
    sta::Edge* wire = wire_it.next();
    if (wire->isDisabledLoop()) {
      continue;
    }
    sta::Pin* candidate_drv = wire->from(graph)->pin();
    if (candidate_drv != nullptr && candidate_drv != pin) {
      return candidate_drv;
    }
  }
  return nullptr;
}

const sta::Pvt* resolveScenePvt(const sta::Scene* scene,
                                const sta::MinMax* min_max)
{
  if (scene == nullptr) {
    return nullptr;
  }
  const sta::Sdc* sdc = scene->sdc();
  const sta::Pvt* pvt
      = sdc->pvt(static_cast<const sta::Instance*>(nullptr), min_max);
  return pvt != nullptr ? pvt : sdc->operatingConditions(min_max);
}

void transposeArcDelays(LrSubproblem::PortDelayModel::ArcGroup& group)
{
  if (group.num_arcs <= 1) {
    return;
  }
  const size_t knot_count = group.cap_axis.size();
  std::vector<float> transposed(knot_count * group.num_arcs);
  for (size_t j = 0; j < knot_count; ++j) {
    for (int arc_idx = 0; arc_idx < group.num_arcs; ++arc_idx) {
      transposed[j * group.num_arcs + arc_idx]
          = group.delays[arc_idx * knot_count + j];
    }
  }
  group.delays = std::move(transposed);
}

bool cellHasScanOrClk(const sta::LibertyCell* cell,
                      const sta::dbNetwork* db_network)
{
  if (cell->isSequential()) {
    return true;
  }
  const sta::LibertyCell* test_cell
      = cell->testCell() != nullptr ? cell->testCell() : cell;
  return db_network->getLibertyScanEnable(test_cell) != nullptr
         || db_network->getLibertyScanIn(test_cell) != nullptr;
}

}  // namespace

struct LrSubproblem::NeighborPack
{
  struct OutPortMeta
  {
    const sta::LibertyPort* port = nullptr;
    bool cap_exists = false;
    float max_cap = 0.0f;
    bool slew_exists = false;
    float max_slew = 0.0f;
    float drive_res = 0.0f;
    const PortDelayModel* delay_model = nullptr;
  };

  struct CandMeta
  {
    // Indexed by cur_cell's output port index in NeighborPack::cur_outs.
    boost::container::small_vector<OutPortMeta, 2> outs;
    // Indexed by cur_cell's input port index in NeighborPack::cur_in_ports.
    boost::container::small_vector<float, 8> in_caps;
  };

  bool cur_has_scan_or_clk = false;
  boost::container::small_vector<OutPortMeta, 2> cur_outs;
  boost::container::small_vector<const sta::LibertyPort*, 8> cur_in_ports;
  std::vector<Candidate> candidates;
  std::vector<CandMeta> cand_metas;
};

namespace {

LrSubproblem::NeighborPack::OutPortMeta readPortMeta(
    sta::dbSta* sta,
    const sta::LibertyPort* port,
    const sta::Scene* scene,
    const sta::MinMax* max,
    LrSubproblem* delay_owner = nullptr)
{
  LrSubproblem::NeighborPack::OutPortMeta meta;
  meta.port = port;
  if (port == nullptr) {
    return meta;
  }
  port->capacitanceLimit(max, meta.max_cap, meta.cap_exists);
  sta->findSlewLimit(port, scene, max, meta.max_slew, meta.slew_exists);
  meta.drive_res = port->driveResistance();
  if (delay_owner != nullptr) {
    meta.delay_model = delay_owner->getPortDelayModel(port, scene);
  }
  return meta;
}

LrSubproblem::NeighborPack::CandMeta buildCandMeta(
    LrSubproblem& owner,
    sta::dbSta* sta,
    const LrSubproblem::NeighborPack& pack,
    const sta::LibertyCell* cand_cell,
    const sta::Scene* scene,
    const sta::MinMax* max)
{
  LrSubproblem::NeighborPack::CandMeta meta;
  meta.outs.reserve(pack.cur_outs.size());
  for (const auto& cur_out : pack.cur_outs) {
    const sta::LibertyPort* cand_port
        = cand_cell->findLibertyPort(cur_out.port->name());
    meta.outs.push_back(readPortMeta(sta, cand_port, scene, max, &owner));
  }
  meta.in_caps.reserve(pack.cur_in_ports.size());
  for (const sta::LibertyPort* cur_in : pack.cur_in_ports) {
    const sta::LibertyPort* cand_in
        = cand_cell->findLibertyPort(cur_in->name());
    meta.in_caps.push_back(
        cand_in != nullptr ? std::max(0.0f, cand_in->capacitance(max)) : 0.0f);
  }
  return meta;
}

}  // namespace

struct LrSubproblem::FastCandView
{
  const NeighborPack& pack;
  const NeighborPack::CandMeta& cand_meta;

  bool inputsOk(const GateSnapshot& snap) const
  {
    for (size_t i = 0; i < snap.inputs.size(); ++i) {
      const int idx = snap.input_port_indices[i];
      const float new_cap = idx >= 0 ? cand_meta.in_caps[idx] : 0.0f;
      const float cap_delta = new_cap - snap.inputs[i].current_cap;
      if (cap_delta > 0.0f && cap_delta > snap.inputs[i].max_cap_increase) {
        return false;
      }
    }
    return true;
  }

  bool lookupOutput(const OutputCtx& output,
                    NeighborPack::OutPortMeta& cur_meta,
                    NeighborPack::OutPortMeta& cand_meta_out) const
  {
    if (output.out_port_idx < 0
        || cand_meta.outs[output.out_port_idx].port == nullptr) {
      return false;
    }
    cur_meta = pack.cur_outs[output.out_port_idx];
    cand_meta_out = cand_meta.outs[output.out_port_idx];
    return true;
  }

  std::pair<const sta::LibertyPort*, const PortDelayModel*> candOutput(
      const OutputCtx& output) const
  {
    if (output.out_port_idx < 0) {
      return {nullptr, nullptr};
    }
    const auto& meta = cand_meta.outs[output.out_port_idx];
    return {meta.port, meta.delay_model};
  }

  float candInputCap(const UpstreamCtx& upstream) const
  {
    return upstream.in_port_idx >= 0 ? cand_meta.in_caps[upstream.in_port_idx]
                                     : 0.0f;
  }

  const PortDelayModel* upstreamDelayModel(const UpstreamCtx& upstream) const
  {
    return upstream.drv_delay_model;
  }

  bool canReuseUpstreamDelay(const UpstreamCtx& upstream,
                             const float c_in_cand) const
  {
    return c_in_cand == upstream.c_in_cur && upstream.load_U_cur >= 0.0f;
  }
};

struct LrSubproblem::LiveCandView
{
  const LrSubproblem& owner;
  const sta::Scene* scene;
  sta::LibertyCell* replacement;

  bool inputsOk(const GateSnapshot& snap) const
  {
    return owner.resizer_->replacementFitsInputCapBudgets(snap.inputs,
                                                          replacement);
  }

  bool lookupOutput(const OutputCtx& output,
                    NeighborPack::OutPortMeta& cur_meta,
                    NeighborPack::OutPortMeta& cand_meta_out) const
  {
    const sta::LibertyPort* cand_port
        = replacement->findLibertyPort(output.port->name());
    if (cand_port == nullptr) {
      return false;
    }
    cur_meta = readPortMeta(owner.sta_, output.port, scene, owner.max_);
    cand_meta_out = readPortMeta(owner.sta_, cand_port, scene, owner.max_);
    return true;
  }

  std::pair<const sta::LibertyPort*, const PortDelayModel*> candOutput(
      const OutputCtx& output) const
  {
    return {replacement->findLibertyPort(output.port->name()), nullptr};
  }

  float candInputCap(const UpstreamCtx& upstream) const
  {
    return portInputCap(
        replacement, upstream.orig_in_port->name().c_str(), owner.max_);
  }

  const PortDelayModel* upstreamDelayModel(const UpstreamCtx&) const
  {
    return nullptr;
  }

  bool canReuseUpstreamDelay(const UpstreamCtx&, float) const { return false; }
};

float LrSubproblem::PortDelayModel::eval(const float load_cap) const
{
  float best = const_max;
  for (const ArcGroup& group : groups) {
    const auto it = std::upper_bound(
        group.cap_axis.begin() + 1, group.cap_axis.end() - 1, load_cap);
    const size_t idx = static_cast<size_t>((it - group.cap_axis.begin()) - 1);
    const double cap_lo = group.cap_axis[idx];
    const double cap_hi = group.cap_axis[idx + 1];
    const double frac
        = (static_cast<double>(load_cap) - cap_lo) / (cap_hi - cap_lo);
    const double one_m_frac = 1.0 - frac;
    const float* delays_lo = group.delays.data() + idx * group.num_arcs;
    const float* delays_hi = delays_lo + group.num_arcs;
    for (int arc_idx = 0; arc_idx < group.num_arcs; ++arc_idx) {
      const float delay = static_cast<float>(one_m_frac * delays_lo[arc_idx]
                                             + frac * delays_hi[arc_idx]);
      best = std::max(best, delay);
    }
  }
  return best;
}

std::vector<GridCoord> buildSizeVthGrid(const std::vector<GridMember>& group)
{
  std::vector<GridCoord> coords(group.size());
  if (group.empty()) {
    return coords;
  }

  struct Flavor
  {
    int vth_key = 0;
    double key_sum = 0.0;
    std::vector<size_t> members;
  };
  std::vector<Flavor> flavors;
  for (size_t i = 0; i < group.size(); ++i) {
    const GridMember& member = group[i];
    auto it = std::ranges::find_if(flavors, [&member](const Flavor& flavor) {
      return flavor.vth_key == member.vth_key;
    });
    if (it == flavors.end()) {
      flavors.push_back(Flavor{
          .vth_key = member.vth_key,
          .key_sum = 0.0,
          .members = {},
      });
      it = flavors.end() - 1;
    }
    it->key_sum += finiteKey(member.rank_key);
    it->members.push_back(i);
  }
  std::ranges::sort(flavors, [](const Flavor& a, const Flavor& b) {
    const double mean_a = a.key_sum / static_cast<double>(a.members.size());
    const double mean_b = b.key_sum / static_cast<double>(b.members.size());
    if (mean_a != mean_b) {
      return mean_a < mean_b;
    }
    return a.vth_key < b.vth_key;
  });

  for (int flavor = 0; std::cmp_less(flavor, flavors.size()); ++flavor) {
    auto& members = flavors[flavor].members;
    std::ranges::sort(members, [&group](const size_t a, const size_t b) {
      const float key_a = finiteKey(group[a].rank_key);
      const float key_b = finiteKey(group[b].rank_key);
      if (key_a != key_b) {
        return key_a < key_b;
      }
      return group[a].name < group[b].name;
    });
    for (int rank = 0; std::cmp_less(rank, members.size()); ++rank) {
      coords[members[rank]] = {.flavor = flavor, .width_rank = rank};
    }
  }
  return coords;
}

std::vector<int> buildColumnHeights(const std::vector<GridCoord>& coords)
{
  int flavor_count = 0;
  for (const GridCoord& coord : coords) {
    flavor_count = std::max(flavor_count, coord.flavor + 1);
  }
  std::vector<int> heights(flavor_count, 0);
  for (const GridCoord& coord : coords) {
    heights[coord.flavor]
        = std::max(heights[coord.flavor], coord.width_rank + 1);
  }
  return heights;
}

bool withinSizeStep(const std::vector<int>& column_heights,
                    const GridCoord cur,
                    const GridCoord cand)
{
  if (cand.flavor < 0 || !std::cmp_less(cand.flavor, column_heights.size())) {
    return false;
  }
  const int height = column_heights[cand.flavor];
  if (height <= 0) {
    return false;
  }
  const int ref_rank = std::clamp(cur.width_rank, 0, height - 1);
  return std::abs(cand.width_rank - ref_rank) <= 1;
}

LrSubproblem::LrSubproblem(Resizer* resizer) : resizer_(resizer)
{
  dbStaState::init(resizer_->sta());
  db_network_ = resizer_->dbNetwork();
  computeLeakageScale();
}

LrSubproblem::~LrSubproblem() = default;

void LrSubproblem::computeLeakageScale()
{
  std::vector<float> leakages;
  std::vector<float> areas;
  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network_->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    sta::LibertyCell* cell = network_->libertyCell(inst);
    if (cell == nullptr) {
      continue;
    }
    const std::optional<float> leak = resizer_->cellLeakage(cell);
    if (!leak.has_value()) {
      continue;
    }
    odb::dbMaster* master = db_network_->staToDb(cell);
    const double area = master != nullptr ? resizer_->area(master) : 0.0;
    if (area <= 0.0) {
      continue;
    }
    leakages.push_back(*leak);
    areas.push_back(static_cast<float>(area));
  }

  if (leakages.empty()) {
    area_to_leakage_scale_ = 0.0f;
    return;
  }

  const auto mid = leakages.size() / 2;
  std::nth_element(leakages.begin(), leakages.begin() + mid, leakages.end());
  std::nth_element(areas.begin(), areas.begin() + mid, areas.end());
  area_to_leakage_scale_
      = areas[mid] > 0.0f ? leakages[mid] / areas[mid] : 0.0f;
}

float LrSubproblem::leakageOrArea(sta::LibertyCell* cell) const
{
  if (const std::optional<float> leak = resizer_->cellLeakage(cell)) {
    return *leak;
  }
  odb::dbMaster* master
      = cell != nullptr ? db_network_->staToDb(cell) : nullptr;
  const float area
      = static_cast<float>(master != nullptr ? resizer_->area(master) : 0.0);
  return area_to_leakage_scale_ > 0.0f ? area_to_leakage_scale_ * area : area;
}

LrSubproblem::DelayCacheKey LrSubproblem::currentDelayCacheKey(
    const sta::Scene* scene) const
{
  return {
      .scene = scene,
      .dcalc_name = std::string(sta_->arcDelayCalc()->name()),
      .pocv_enabled = sta_->variables()->pocvEnabled(),
      .pvt = resolveScenePvt(scene, max_),
      .slew_rise = finiteSlew(resizer_->targetSlew(sta::RiseFall::rise())),
      .slew_fall = finiteSlew(resizer_->targetSlew(sta::RiseFall::fall())),
  };
}

void LrSubproblem::ensureDelayCacheValid(const sta::Scene* scene)
{
  DelayCacheKey cur = currentDelayCacheKey(scene);
  if (cache_key_ != cur) {
    port_delay_cache_.clear();
    neighbor_cache_.clear();
    vt_neighbor_cache_.clear();
    sweep_cache_ = {};
    cache_key_ = std::move(cur);
  }
}

void LrSubproblem::beginSweep()
{
  const sta::Scene* scene = sta_->cmdScene();
  ensureDelayCacheValid(scene);
  // Ensure graph slews are up to date for the direct graph_->slew() fast path.
  sta_->findDelays();

  // Incremental global/detailed routing may reroute unrelated nets during
  // updateParasitics(), so invalidate cross-sweep load/max-cap entries when
  // incremental routing updates are live (intra-sweep fanout caching still
  // applies).
  est::EstimateParasitics* ep = resizer_->estimateParasitics();
  if (ep != nullptr
      && (ep->getParasiticsSrc() == est::ParasiticsSrc::kDetailedRouting
          || (ep->getParasiticsSrc() == est::ParasiticsSrc::kGlobalRouting
              && !ep->isDeferringGrtUpdates()))) {
    for (DriverEntry& entry : sweep_cache_.drivers) {
      entry.load_valid = false;
      entry.max_cap_valid = false;
    }
  }

  const size_t vcount = static_cast<size_t>(graph_->vertexCount());
  if (sweep_cache_.drivers.size() < vcount) {
    sweep_cache_.drivers.resize(vcount);
  }
  if (++sweep_cache_.sweep_epoch == 0) {
    for (DriverEntry& entry : sweep_cache_.drivers) {
      entry.lambda_epoch = 0;
    }
    sweep_cache_.sweep_epoch = 1;
  }
  sweep_cache_.slews_ready = true;
}

void LrSubproblem::invalidateMovedInstances(
    const std::vector<sta::Instance*>& moved)
{
  if (moved.empty() || sweep_cache_.drivers.empty()) {
    return;
  }
  const auto markVertexDirty = [&](sta::Vertex* vertex) {
    if (vertex == nullptr) {
      return;
    }
    const size_t id = static_cast<size_t>(graph_->id(vertex));
    if (id < sweep_cache_.drivers.size()) {
      sweep_cache_.drivers[id].load_valid = false;
      sweep_cache_.drivers[id].max_cap_valid = false;
    }
  };

  for (sta::Instance* inst : moved) {
    visitInstancePins(inst, db_network_, [&](sta::Pin* pin) {
      const sta::PortDirection* dir = network_->direction(pin);
      const bool is_out = dir->isAnyOutput();
      const bool is_in = dir->isAnyInput();
      if (is_out) {
        markVertexDirty(graph_->pinDrvrVertex(pin));
      }
      if (is_out || is_in) {
        if (sta::PinSet* drvrs = network_->drivers(pin)) {
          for (const sta::Pin* drvr_pin : *drvrs) {
            markVertexDirty(graph_->pinDrvrVertex(drvr_pin));
          }
        }
      }
      if (is_in) {
        if (sta::Vertex* in_v = graph_->pinLoadVertex(pin)) {
          sta::VertexInEdgeIterator ieit(in_v, graph_);
          while (ieit.hasNext()) {
            markVertexDirty(ieit.next()->from(graph_));
          }
        }
      }
      return true;
    });
  }
}

LrSubproblem::PortDelayModel LrSubproblem::buildPortDelayModel(
    const sta::LibertyPort* port,
    const sta::Scene* scene) const
{
  PortDelayModel out;
  out.const_max = -sta::INF;
  if (scene == nullptr || cache_key_.pocv_enabled
      || !isTableDelayCalcSupported(cache_key_.dcalc_name)
      || !cache_key_.slew_rise.has_value()
      || !cache_key_.slew_fall.has_value()) {
    return out;
  }

  const sta::LibertyCell* cell = port->libertyCell();
  for (const sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (arc_set->to() != port || arc_set->role()->isTimingCheck()) {
      continue;
    }
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
      if (in_rf == nullptr) {
        return out;
      }
      const float in_slew = (in_rf == sta::RiseFall::rise())
                                ? *cache_key_.slew_rise
                                : *cache_key_.slew_fall;
      const sta::GateTimingModel* gate_model = arc->gateModel(scene, max_);
      if (gate_model == nullptr) {
        out.const_max = std::max(out.const_max, 0.0f);
        continue;
      }
      const auto* table_model
          = dynamic_cast<const sta::GateTableModel*>(gate_model);
      if (table_model == nullptr) {
        return out;
      }
      const sta::TableModel* delay_model = table_model->delayModel();
      if (delay_model == nullptr) {
        out.const_max = std::max(out.const_max, 0.0f);
        continue;
      }
      const std::optional<const sta::TableAxis*> cap_axis_opt
          = delayCapAxisIfLinear(delay_model);
      if (!cap_axis_opt.has_value()) {
        return out;
      }
      const sta::TableAxis* cap_axis = *cap_axis_opt;
      if (cap_axis == nullptr) {
        float delay = 0.0f;
        float slew = 0.0f;
        table_model->gateDelay(cache_key_.pvt, in_slew, 0.0f, delay, slew);
        out.const_max = std::max(out.const_max, delay);
        continue;
      }

      auto group_it = std::ranges::find_if(
          out.groups, [cap_axis](const PortDelayModel::ArcGroup& group) {
            return group.cap_axis == cap_axis->values();
          });
      if (group_it == out.groups.end()) {
        out.groups.push_back({
            .cap_axis = cap_axis->values(),
            .num_arcs = 0,
            .delays = {},
        });
        group_it = out.groups.end() - 1;
      }
      const size_t knot_count = cap_axis->size();
      const size_t offset = group_it->delays.size();
      group_it->delays.resize(offset + knot_count);
      for (size_t j = 0; j < knot_count; ++j) {
        float slew = 0.0f;
        table_model->gateDelay(cache_key_.pvt,
                               in_slew,
                               cap_axis->axisValue(j),
                               group_it->delays[offset + j],
                               slew);
      }
      ++group_it->num_arcs;
    }
  }

  for (PortDelayModel::ArcGroup& group : out.groups) {
    transposeArcDelays(group);
  }
  out.valid = true;
  return out;
}

const LrSubproblem::PortDelayModel* LrSubproblem::getPortDelayModel(
    const sta::LibertyPort* port,
    const sta::Scene* scene)
{
  if (port == nullptr) {
    return nullptr;
  }
  ensureDelayCacheValid(scene);
  auto [it, inserted] = port_delay_cache_.try_emplace(port);
  if (inserted) {
    it->second = buildPortDelayModel(port, scene);
  }
  return &it->second;
}

float LrSubproblem::evalDelayModel(const PortDelayModel* model,
                                   const sta::LibertyPort* port,
                                   const float load_cap,
                                   const sta::Scene* scene,
                                   sta::ArcDelayCalc* arc_delay_calc) const
{
  if (model != nullptr && model->valid && std::isfinite(load_cap)
      && !resizer_->hasAnnotatedInputSlews()) {
    return model->eval(load_cap);
  }
  return sta::delayAsFloat(
      arc_delay_calc != nullptr
          ? resizer_->gateDelay(port, load_cap, scene, max_, arc_delay_calc)
          : resizer_->gateDelay(port, load_cap, scene, max_));
}

float LrSubproblem::fastGateDelay(const sta::LibertyPort* drvr_port,
                                  const float load_cap,
                                  const sta::Scene* scene)
{
  const PortDelayModel* model = getPortDelayModel(drvr_port, scene);
  return evalDelayModel(model, drvr_port, load_cap, scene, nullptr);
}

LrSubproblem::DriverEntry& LrSubproblem::sweepCacheEntry(sta::Vertex* drvr_v)
{
  const size_t vid = static_cast<size_t>(graph_->id(drvr_v));
  if (vid >= sweep_cache_.drivers.size()) {
    sweep_cache_.drivers.resize(vid + 1);
  }
  return sweep_cache_.drivers[vid];
}

LrSubproblem::DriverEntry LrSubproblem::driverInfo(
    sta::Instance* drvr_inst,
    const sta::Pin* drvr_pin,
    sta::Vertex* drvr_v,
    const sta::LibertyPort* drvr_port,
    const PortDelayModel* known_model,
    const SnapshotInputs& in,
    const sta::Scene* scene)
{
  const bool use_cache
      = in.use_sweep_cache && !resizer_->hasAnnotatedInputSlews();
  DriverEntry local_entry;
  DriverEntry& entry = use_cache ? sweepCacheEntry(drvr_v) : local_entry;
  if (!entry.load_valid || entry.cached_port != drvr_port) {
    entry.load_cap = graph_delay_calc_->loadCap(drvr_pin, scene, max_);
    entry.cached_port = drvr_port;
    entry.cached_delay_model = known_model != nullptr
                                   ? known_model
                                   : getPortDelayModel(drvr_port, scene);
    entry.d_drv_cur = evalDelayModel(
        entry.cached_delay_model, drvr_port, entry.load_cap, scene, nullptr);
    entry.load_valid = true;
  }
  if (entry.lambda_epoch != sweep_cache_.sweep_epoch) {
    entry.lambda_sum = LrState::internalDataLambdaSum(
        graph_, network_, drvr_inst, drvr_v, in.lambda, in.lambda_size);
    entry.lambda_epoch = sweep_cache_.sweep_epoch;
  }
  return entry;
}

float LrSubproblem::cachedMaxCapIncrease(const sta::Pin* driver_pin,
                                         const bool use_sweep_cache)
{
  if (use_sweep_cache) {
    if (sta::Vertex* drvr_v = graph_->pinDrvrVertex(driver_pin)) {
      DriverEntry& entry = sweepCacheEntry(drvr_v);
      if (!entry.max_cap_valid) {
        entry.max_cap_increase = resizer_->maxCapIncrease(driver_pin);
        entry.max_cap_valid = true;
      }
      return entry.max_cap_increase;
    }
  }
  return resizer_->maxCapIncrease(driver_pin);
}

bool LrSubproblem::captureOutputPin(sta::Instance* inst,
                                    sta::Pin* pin,
                                    const SnapshotInputs& in,
                                    const sta::Scene* scene,
                                    const NeighborPack& pack,
                                    GateSnapshot& snap)
{
  if (!in.include_clock_network && sta_->isClock(pin, sta_->cmdMode())) {
    return false;
  }
  sta::Vertex* v = graph_->pinDrvrVertex(pin);
  const sta::LibertyPort* out_port = network_->libertyPort(pin);
  if (v == nullptr || out_port == nullptr) {
    return true;
  }

  OutputCtx output;
  output.port = out_port;
  const auto out_it = std::ranges::find(
      pack.cur_outs, out_port, &NeighborPack::OutPortMeta::port);
  const NeighborPack::OutPortMeta* cur_meta
      = out_it != pack.cur_outs.end() ? &*out_it : nullptr;
  output.out_port_idx = cur_meta != nullptr
                            ? static_cast<int>(out_it - pack.cur_outs.begin())
                            : -1;
  const DriverEntry entry
      = driverInfo(inst,
                   pin,
                   v,
                   out_port,
                   cur_meta != nullptr ? cur_meta->delay_model : nullptr,
                   in,
                   scene);
  output.load_cap = entry.load_cap;
  output.lambda_sum = entry.lambda_sum;
  output.d_cur = entry.d_drv_cur;
  output.slack = vertexSlack(graph_, in, v);

  sta::Vertex* load_v = graph_->pinLoadVertex(pin);
  float slew = 0.0f;
  if (load_v != nullptr) {
    if (in.use_sweep_cache && sweep_cache_.slews_ready
        && !cache_key_.pocv_enabled) {
      slew = -sta::INF;
      for (const sta::Scene* s : sta_->scenes()) {
        const sta::DcalcAPIndex ap = s->dcalcAnalysisPtIndex(max_);
        for (const sta::RiseFall* rf : sta::RiseFall::range()) {
          slew
              = std::max(slew, sta::delayAsFloat(graph_->slew(load_v, rf, ap)));
        }
      }
    } else {
      slew = sta::delayAsFloat(sta_->slew(
          load_v, sta::RiseFallBoth::riseFall(), sta_->scenes(), max_));
    }
  }
  const float drive_res
      = cur_meta != nullptr ? cur_meta->drive_res : out_port->driveResistance();
  output.slew_factor = (drive_res > 0.0f && output.load_cap > 0.0f)
                           ? slew / (drive_res * output.load_cap)
                           : 0.0f;
  snap.outputs.push_back(output);
  return true;
}

void LrSubproblem::captureInputPin(sta::Instance* inst,
                                   sta::Pin* pin,
                                   const SnapshotInputs& in,
                                   const sta::Scene* scene,
                                   const NeighborPack& pack,
                                   GateSnapshot& snap)
{
  const sta::LibertyPort* in_port = network_->libertyPort(pin);
  if (in_port == nullptr) {
    return;
  }
  const auto in_it = std::ranges::find(pack.cur_in_ports, in_port);
  const int in_port_idx
      = in_it != pack.cur_in_ports.end()
            ? static_cast<int>(in_it - pack.cur_in_ports.begin())
            : -1;
  const float c_in_cur = in_port->capacitance(max_);

  // (a) Input-side max-cap DRC context (matching Resizer::inputCapBudgets).
  const bool skip_fanin = pack.cur_has_scan_or_clk
                          && resizer_->skipsFaninMaxCap(pin, sta_->cmdMode());
  if (!skip_fanin) {
    if (sta::PinSet* drivers = network_->drivers(pin)) {
      Resizer::InputCapBudget budget{.port = in_port, .current_cap = c_in_cur};
      for (const sta::Pin* driver_pin : *drivers) {
        budget.max_cap_increase
            = std::min(budget.max_cap_increase,
                       cachedMaxCapIncrease(driver_pin, in.use_sweep_cache));
      }
      snap.inputs.push_back(budget);
      snap.input_port_indices.push_back(in_port_idx);
    }
  }

  // (b) Upstream-Cin context for load cost and Flach's local-slack veto.
  sta::Vertex* in_v = graph_->pinLoadVertex(pin);
  if (in_v == nullptr) {
    return;
  }
  sta::Pin* drv_pin = findUpstreamDriverPin(graph_, in_v, pin);
  if (drv_pin == nullptr) {
    return;
  }
  sta::Instance* upstream_inst = network_->instance(drv_pin);
  sta::LibertyPort* drv_port = network_->libertyPort(drv_pin);
  sta::Vertex* drv_v = graph_->pinDrvrVertex(drv_pin);
  if (upstream_inst == nullptr || upstream_inst == inst || drv_port == nullptr
      || drv_v == nullptr) {
    return;
  }

  const DriverEntry entry
      = driverInfo(upstream_inst, drv_pin, drv_v, drv_port, nullptr, in, scene);
  const bool veto_counts = std::ranges::find(seen_drivers_scratch_, drv_pin)
                           == seen_drivers_scratch_.end();
  if (veto_counts) {
    seen_drivers_scratch_.push_back(drv_pin);
  }
  snap.upstream.push_back({
      .orig_in_port = in_port,
      .drv_port = drv_port,
      .load_U_cur = entry.load_cap,
      .c_in_cur = c_in_cur,
      .lambda_U_drv = entry.lambda_sum,
      .slack = vertexSlack(graph_, in, drv_v),
      .d_drv_cur = entry.d_drv_cur,
      .veto_counts = veto_counts,
      .in_port_idx = in_port_idx,
      .drv_delay_model = entry.cached_delay_model,
  });
}

bool LrSubproblem::snapshot(sta::Instance* inst,
                            const SnapshotInputs& in,
                            GateSnapshot& snap)
{
  if (resizer_->dontTouch(inst)) {
    return false;
  }
  sta::LibertyCell* cur_cell = network_->libertyCell(inst);
  // Latches (including statetable latches) are excluded even with
  // -size_registers because isDataArc() omits latch D->Q / EN->Q arcs.
  if (cur_cell == nullptr
      || (cur_cell->isSequential()
          && (!in.size_registers
              || !SequentialTimingEstimator::isFlipFlop(cur_cell)))) {
    return false;
  }

  const sta::Scene* scene = sta_->cmdScene();
  const float cur_leakage = leakageOrArea(cur_cell);
  const NeighborPack& pack = cachedNeighborPack(
      cur_cell, cur_leakage, resizer_->isFixed(inst), scene);
  if (pack.candidates.empty()) {
    return false;
  }

  snap.inst = inst;
  snap.cur_cell = cur_cell;
  snap.cur_leakage = cur_leakage;
  snap.scene = scene;
  snap.gamma = in.gamma;
  snap.outputs.clear();
  snap.upstream.clear();
  snap.inputs.clear();
  snap.input_port_indices.clear();
  snap.candidates = &pack.candidates;
  snap.neighbor_pack = &pack;
  snap.objective_power = in.objective_power;
  snap.power_inputs.pins.clear();
  snap.power_phase_filter = in.power_phase_filter;

  seen_drivers_scratch_.clear();
  const bool pins_ok = visitInstancePins(inst, db_network_, [&](sta::Pin* pin) {
    const sta::PortDirection* dir = network_->direction(pin);
    if (dir->isOutput()) {
      return captureOutputPin(inst, pin, in, scene, pack, snap);
    }
    if (dir->isInput()) {
      captureInputPin(inst, pin, in, scene, pack, snap);
    }
    return true;
  });
  if (!pins_ok || snap.outputs.empty()) {
    return false;
  }

  float orig = 0.0f;
  for (const OutputCtx& output : snap.outputs) {
    orig += negativeSlackAfter(output.slack, 0.0f);
  }
  for (const UpstreamCtx& upstream : snap.upstream) {
    if (upstream.veto_counts) {
      orig += negativeSlackAfter(upstream.slack, 0.0f);
    }
  }
  snap.local_slack_orig = orig;

  if (in.objective_power != nullptr) {
    snap.power_inputs
        = sizingPowerInputs(*in.objective_power, *resizer_, inst, max_);
  }
  return true;
}

const LrSubproblem::NeighborPack& LrSubproblem::cachedNeighborPack(
    sta::LibertyCell* cur_cell,
    const float cur_leakage,
    const bool fixed,
    const sta::Scene* scene)
{
  ensureDelayCacheValid(scene);
  auto& cache = fixed ? vt_neighbor_cache_ : neighbor_cache_;
  if (const auto cached = cache.find(cur_cell); cached != cache.end()) {
    return *cached->second;
  }

  auto pack = std::make_unique<NeighborPack>();
  bool has_scan_or_clk = cellHasScanOrClk(cur_cell, db_network_);

  // Use LibertyCellPortBitIterator so bus/bundle ports (e.g., MBFFs) match the
  // bit-level ports returned by network_->libertyPort(pin).
  sta::LibertyCellPortBitIterator piter(cur_cell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (port->isRegClk() || port->isClock()) {
      has_scan_or_clk = true;
    }
    const sta::PortDirection* dir = port->direction();
    if (dir->isOutput()) {
      pack->cur_outs.push_back(readPortMeta(sta_, port, scene, max_, this));
    } else if (dir->isInput()) {
      pack->cur_in_ports.push_back(port);
    }
  }
  pack->cur_has_scan_or_clk = has_scan_or_clk;

  const sta::LibertyCellSeq equivs
      = fixed ? resizer_->getVTEquivCells(cur_cell)
              : resizer_->getSwappableCells(cur_cell);
  const auto makeMember
      = [this](const sta::LibertyCell* cell, const float rank) -> GridMember {
    odb::dbMaster* master = db_network_->staToDb(cell);
    return {
        .vth_key
        = master != nullptr ? resizer_->cellVTType(master).vt_index : 0,
        .rank_key = rank,
        .name = cell->name(),
    };
  };

  std::vector<Candidate> all_cands;
  all_cands.reserve(equivs.size());
  std::vector<GridMember> members;
  members.reserve(equivs.size() + 1);
  members.push_back(makeMember(cur_cell, cur_leakage));
  for (sta::LibertyCell* cand : equivs) {
    if (cand == cur_cell) {
      continue;
    }
    const float leak = leakageOrArea(cand);
    all_cands.push_back({.cell = cand, .leakage = leak});
    members.push_back(makeMember(cand, leak));
  }

  const std::vector<GridCoord> coords = buildSizeVthGrid(members);
  const std::vector<int> heights = buildColumnHeights(coords);
  pack->candidates.reserve(all_cands.size());
  pack->cand_metas.reserve(all_cands.size());
  for (size_t i = 0; i < all_cands.size(); ++i) {
    if (!withinSizeStep(heights, coords[0], coords[i + 1])) {
      continue;
    }
    pack->candidates.push_back(all_cands[i]);
    pack->cand_metas.push_back(
        buildCandMeta(*this, sta_, *pack, all_cands[i].cell, scene, max_));
  }

  return *cache.emplace(cur_cell, std::move(pack)).first->second;
}

template <typename View>
bool LrSubproblem::candidateDrcOk(const GateSnapshot& snap,
                                  const View& view) const
{
  if (!view.inputsOk(snap)) {
    return false;
  }
  for (const OutputCtx& output : snap.outputs) {
    NeighborPack::OutPortMeta cur_out;
    NeighborPack::OutPortMeta cand_out;
    if (!view.lookupOutput(output, cur_out, cand_out)) {
      return false;
    }
    if (cand_out.cap_exists && cand_out.max_cap > 0.0f
        && output.load_cap > cand_out.max_cap) {
      const bool already_violating = cur_out.cap_exists
                                     && cur_out.max_cap > 0.0f
                                     && output.load_cap > cur_out.max_cap;
      if (!already_violating || cand_out.max_cap < cur_out.max_cap) {
        return false;
      }
    }
    if (cand_out.slew_exists
        && output.slew_factor * cand_out.drive_res * output.load_cap
               > cand_out.max_slew) {
      const bool already_violating
          = cur_out.slew_exists
            && output.slew_factor * cur_out.drive_res * output.load_cap
                   > cur_out.max_slew;
      if (!already_violating || cand_out.drive_res > cur_out.drive_res
          || cand_out.max_slew < cur_out.max_slew) {
        return false;
      }
    }
  }
  return true;
}

template <typename View>
float LrSubproblem::evaluateCandidate(const GateSnapshot& snap,
                                      const View& view,
                                      const float cell_power,
                                      const float timing_weight,
                                      sta::ArcDelayCalc* arc_delay_calc) const
{
  const sta::Scene* scene = snap.scene;
  float cand_local = 0.0f;
  float cost = cell_power;

  for (const OutputCtx& output : snap.outputs) {
    const auto [cand_port, delay_model] = view.candOutput(output);
    if (cand_port == nullptr) {
      return std::numeric_limits<float>::infinity();
    }
    const float delay = evalDelayModel(
        delay_model, cand_port, output.load_cap, scene, arc_delay_calc);
    cand_local += negativeSlackAfter(output.slack, delay - output.d_cur);
    if (output.lambda_sum != 0.0f) {
      cost += timing_weight * output.lambda_sum * delay;
    }
  }

  for (const UpstreamCtx& upstream : snap.upstream) {
    const bool need_veto = upstream.veto_counts;
    if (!need_veto && upstream.lambda_U_drv == 0.0f) {
      continue;
    }
    const float c_in_cand = view.candInputCap(upstream);
    if (c_in_cand == 0.0f) {
      return std::numeric_limits<float>::infinity();
    }
    const float load_pert
        = std::max(upstream.load_U_cur - upstream.c_in_cur + c_in_cand, 0.0f);
    const float delay_u
        = view.canReuseUpstreamDelay(upstream, c_in_cand)
              ? upstream.d_drv_cur
              : evalDelayModel(view.upstreamDelayModel(upstream),
                               upstream.drv_port,
                               load_pert,
                               scene,
                               arc_delay_calc);
    if (need_veto) {
      cand_local
          += negativeSlackAfter(upstream.slack, delay_u - upstream.d_drv_cur);
    }
    if (upstream.lambda_U_drv != 0.0f) {
      cost += timing_weight * upstream.lambda_U_drv * delay_u;
    }
  }

  if (cand_local < snap.gamma * snap.local_slack_orig) {
    return std::numeric_limits<float>::infinity();
  }
  return cost;
}

float LrSubproblem::computeBaselineCost(const GateSnapshot& snap,
                                        const float cur_power,
                                        const float timing_weight,
                                        sta::ArcDelayCalc* arc_delay_calc,
                                        const bool fast_pack) const
{
  float base_cost = cur_power;
  for (const OutputCtx& output : snap.outputs) {
    if (output.lambda_sum == 0.0f) {
      continue;
    }
    const float delay = fast_pack ? output.d_cur
                                  : evalDelayModel(nullptr,
                                                   output.port,
                                                   output.load_cap,
                                                   snap.scene,
                                                   arc_delay_calc);
    base_cost += timing_weight * output.lambda_sum * delay;
  }
  for (const UpstreamCtx& upstream : snap.upstream) {
    if (upstream.lambda_U_drv == 0.0f) {
      continue;
    }
    if (upstream.c_in_cur == 0.0f) {
      return std::numeric_limits<float>::infinity();
    }
    const float delay_u
        = (fast_pack && upstream.load_U_cur >= 0.0f)
              ? upstream.d_drv_cur
              : evalDelayModel(fast_pack ? upstream.drv_delay_model : nullptr,
                               upstream.drv_port,
                               std::max(upstream.load_U_cur, 0.0f),
                               snap.scene,
                               arc_delay_calc);
    base_cost += timing_weight * upstream.lambda_U_drv * delay_u;
  }
  return base_cost;
}

LrSubproblem::GateDecision LrSubproblem::evaluateSnapshot(
    const GateSnapshot& snap,
    const float timing_weight,
    sta::ArcDelayCalc* arc_delay_calc) const
{
  GateDecision result;
  result.inst = snap.inst;

  const float cur_power = snapshotPower(snap, snap.cur_cell, snap.cur_leakage);
  const bool fast_pack = snap.neighbor_pack != nullptr
                         && snap.candidates == &snap.neighbor_pack->candidates;

  result.baseline_cost = computeBaselineCost(
      snap, cur_power, timing_weight, arc_delay_calc, fast_pack);
  result.best_cost = result.baseline_cost;
  float best_leak = snap.cur_leakage;

  const auto tryCandidate = [&](const Candidate& cand, const auto& view) {
    if (!candidateDrcOk(snap, view)) {
      return;
    }
    const float cand_power = snapshotPower(snap, cand.cell, cand.leakage);
    if (snap.power_phase_filter && cand_power > cur_power) {
      return;
    }
    const float cost = evaluateCandidate(
        snap, view, cand_power, timing_weight, arc_delay_calc);
    if (cost < result.best_cost) {
      result.best_cost = cost;
      result.best_cell = cand.cell;
      best_leak = cand.leakage;
    }
  };

  if (snap.candidates != nullptr) {
    if (fast_pack) {
      const NeighborPack& pack = *snap.neighbor_pack;
      for (size_t i = 0; i < pack.candidates.size(); ++i) {
        tryCandidate(
            pack.candidates[i],
            FastCandView{.pack = pack, .cand_meta = pack.cand_metas[i]});
      }
    } else {
      for (const Candidate& cand : *snap.candidates) {
        tryCandidate(cand,
                     LiveCandView{
                         .owner = *this,
                         .scene = snap.scene,
                         .replacement = cand.cell,
                     });
      }
    }
  }

  if (result.best_cell != nullptr) {
    result.best_is_downsize = best_leak < snap.cur_leakage;
  }
  return result;
}

}  // namespace rsz
