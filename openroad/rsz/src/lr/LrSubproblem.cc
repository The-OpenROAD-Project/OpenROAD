// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "LrSubproblem.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "LrState.hh"
#include "ObjectivePower.hh"
#include "SequentialTimingEstimator.hh"
#include "boost/container/small_vector.hpp"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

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

}  // namespace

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
    const double a = master != nullptr ? resizer_->area(master) : 0.0;
    if (a <= 0.0) {
      continue;
    }
    leakages.push_back(*leak);
    areas.push_back(static_cast<float>(a));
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
  const float a
      = static_cast<float>(master != nullptr ? resizer_->area(master) : 0.0);
  return area_to_leakage_scale_ > 0.0f ? area_to_leakage_scale_ * a : a;
}

bool LrSubproblem::captureOutputPin(sta::Instance* inst,
                                    sta::Pin* pin,
                                    const SnapshotInputs& in,
                                    const sta::Scene* scene,
                                    GateSnapshot& snap) const
{
  if (!in.include_clock_network && sta_->isClock(pin, sta_->cmdMode())) {
    return false;
  }
  sta::Vertex* v = graph_->pinDrvrVertex(pin);
  const sta::LibertyPort* out_port = network_->libertyPort(pin);
  if (v == nullptr || out_port == nullptr) {
    return true;
  }
  OutputCtx o;
  o.port = out_port;
  o.load_cap = graph_delay_calc_->loadCap(pin, scene, max_);
  o.lambda_sum = LrState::internalDataLambdaSum(
      graph_, network_, inst, v, in.lambda, in.lambda_size);
  o.slack = vertexSlack(graph_, in, v);
  o.d_cur = sta::delayAsFloat(
      resizer_->gateDelay(out_port, o.load_cap, scene, max_));
  sta::Vertex* load_v = graph_->pinLoadVertex(pin);
  const float slew
      = load_v != nullptr
            ? sta::delayAsFloat(sta_->slew(
                  load_v, sta::RiseFallBoth::riseFall(), sta_->scenes(), max_))
            : 0.0f;
  const float drive_res = out_port->driveResistance();
  o.slew_factor = (drive_res > 0.0f && o.load_cap > 0.0f)
                      ? slew / (drive_res * o.load_cap)
                      : 0.0f;
  snap.outputs.push_back(o);
  return true;
}

void LrSubproblem::captureInputPin(sta::Instance* inst,
                                   sta::Pin* pin,
                                   const SnapshotInputs& in,
                                   const sta::Scene* scene,
                                   std::vector<const sta::Pin*>& seen_drivers,
                                   GateSnapshot& snap) const
{
  const sta::LibertyPort* in_port = network_->libertyPort(pin);
  if (in_port == nullptr) {
    return;
  }
  const float c_in_cur = in_port->capacitance(max_);

  // (a) Input-side max-cap DRC context (matching Resizer::inputCapBudgets).
  if (!resizer_->skipsFaninMaxCap(pin, sta_->cmdMode())) {
    if (sta::PinSet* drivers = network_->drivers(pin)) {
      Resizer::InputCapBudget budget{.port = in_port, .current_cap = c_in_cur};
      for (const sta::Pin* driver_pin : *drivers) {
        budget.max_cap_increase = std::min(
            budget.max_cap_increase, resizer_->maxCapIncrease(driver_pin));
      }
      snap.inputs.push_back(budget);
    }
  }

  // (b) Upstream-Cin context for load cost and Flach's local-slack veto.
  sta::Vertex* in_v = graph_->pinLoadVertex(pin);
  if (in_v == nullptr) {
    return;
  }
  sta::Pin* drv_pin = nullptr;
  sta::VertexInEdgeIterator wire_it(in_v, graph_);
  while (wire_it.hasNext()) {
    sta::Edge* w = wire_it.next();
    if (w->isDisabledLoop()) {
      continue;
    }
    sta::Pin* candidate_drv = w->from(graph_)->pin();
    if (candidate_drv != nullptr && candidate_drv != pin) {
      drv_pin = candidate_drv;
      break;
    }
  }
  if (drv_pin == nullptr) {
    return;
  }
  sta::Instance* upstream_inst = network_->instance(drv_pin);
  if (upstream_inst == nullptr || upstream_inst == inst
      || network_->libertyCell(upstream_inst) == nullptr) {
    return;
  }
  sta::LibertyPort* drv_port = network_->libertyPort(drv_pin);
  sta::Vertex* drv_v = graph_->pinDrvrVertex(drv_pin);
  if (drv_port == nullptr || drv_v == nullptr) {
    return;
  }

  UpstreamCtx u;
  u.orig_in_port = in_port;
  u.drv_port = drv_port;
  u.load_U_cur = graph_delay_calc_->loadCap(drv_pin, scene, max_);
  u.c_in_cur = c_in_cur;
  u.lambda_U_drv = LrState::internalDataLambdaSum(
      graph_, network_, upstream_inst, drv_v, in.lambda, in.lambda_size);
  u.slack = vertexSlack(graph_, in, drv_v);
  u.d_drv_cur = sta::delayAsFloat(
      resizer_->gateDelay(drv_port, u.load_U_cur, scene, max_));
  u.veto_counts
      = std::ranges::find(seen_drivers, drv_pin) == seen_drivers.end();
  if (u.veto_counts) {
    seen_drivers.push_back(drv_pin);
  }
  snap.upstream.push_back(u);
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

  const float cur_leakage = leakageOrArea(cur_cell);
  const bool is_fixed = resizer_->isFixed(inst);
  const std::vector<Candidate>& cands
      = cachedNeighbors(cur_cell, cur_leakage, is_fixed);
  if (cands.empty()) {
    return false;
  }

  const sta::Scene* scene = sta_->cmdScene();
  snap.inst = inst;
  snap.cur_cell = cur_cell;
  snap.cur_leakage = cur_leakage;
  snap.scene = scene;
  snap.gamma = in.gamma;
  snap.outputs.clear();
  snap.upstream.clear();
  snap.inputs.clear();
  snap.candidates = &cands;
  snap.power_snap = {};
  snap.power_phase_filter = in.power_phase_filter;

  std::vector<const sta::Pin*> seen_drivers;
  std::unique_ptr<sta::InstancePinIterator> pit(network_->pinIterator(inst));
  while (pit->hasNext()) {
    sta::Pin* pin = pit->next();
    const sta::PortDirection* dir = network_->direction(pin);
    if (dir->isOutput()) {
      if (!captureOutputPin(inst, pin, in, scene, snap)) {
        return false;
      }
    } else if (dir->isInput()) {
      captureInputPin(inst, pin, in, scene, seen_drivers, snap);
    }
  }
  if (snap.outputs.empty()) {
    return false;
  }

  float orig = 0.0f;
  for (const OutputCtx& o : snap.outputs) {
    orig += negativeSlackAfter(o.slack, 0.0f);
  }
  for (const UpstreamCtx& u : snap.upstream) {
    if (u.veto_counts) {
      orig += negativeSlackAfter(u.slack, 0.0f);
    }
  }
  snap.local_slack_orig = orig;

  if (in.objective_power != nullptr && in.objective_power->totalPower()) {
    boost::container::small_vector<sta::LibertyCell*, 16> cand_cells;
    cand_cells.reserve(cands.size());
    for (const Candidate& cand : cands) {
      cand_cells.push_back(cand.cell);
    }
    boost::container::small_vector<ObjectivePower::PortLoad, 4> known_loads;
    known_loads.reserve(snap.outputs.size());
    for (const OutputCtx& output : snap.outputs) {
      known_loads.push_back({.port = output.port, .load_cap = output.load_cap});
    }
    snap.power_snap = in.objective_power->prepareSnapshot(
        *resizer_, inst, cur_cell, cand_cells, known_loads, max_);
  }
  return true;
}

const std::vector<LrSubproblem::Candidate>& LrSubproblem::cachedNeighbors(
    sta::LibertyCell* cur_cell,
    const float cur_leakage,
    const bool fixed)
{
  auto& cache = fixed ? vt_neighbor_cache_ : neighbor_cache_;
  if (const auto cached = cache.find(cur_cell); cached != cache.end()) {
    return cached->second;
  }

  const sta::LibertyCellSeq equivs
      = fixed ? resizer_->getVTEquivCells(cur_cell)
              : resizer_->getSwappableCells(cur_cell);
  auto vthKey = [this](sta::LibertyCell* c) {
    odb::dbMaster* master = db_network_->staToDb(c);
    return master != nullptr ? resizer_->cellVTType(master).vt_index : 0;
  };

  std::vector<Candidate> all_cands;
  all_cands.reserve(equivs.size());
  std::vector<GridMember> members;
  members.reserve(equivs.size() + 1);
  members.push_back({
      .vth_key = vthKey(cur_cell),
      .rank_key = cur_leakage,
      .name = cur_cell->name(),
  });
  for (sta::LibertyCell* cand : equivs) {
    if (cand == cur_cell) {
      continue;
    }
    const float leak = leakageOrArea(cand);
    all_cands.push_back({.cell = cand, .leakage = leak});
    members.push_back({
        .vth_key = vthKey(cand),
        .rank_key = leak,
        .name = cand->name(),
    });
  }

  const std::vector<GridCoord> coords = buildSizeVthGrid(members);
  const std::vector<int> heights = buildColumnHeights(coords);
  std::vector<Candidate> neighbors;
  neighbors.reserve(all_cands.size());
  for (size_t i = 0; i < all_cands.size(); ++i) {
    if (withinSizeStep(heights, coords[0], coords[i + 1])) {
      neighbors.push_back(all_cands[i]);
    }
  }
  return cache.emplace(cur_cell, std::move(neighbors)).first->second;
}

float LrSubproblem::evaluateCell(const GateSnapshot& snap,
                                 sta::LibertyCell* cell,
                                 const float cell_power,
                                 const float timing_weight,
                                 sta::ArcDelayCalc* arc_delay_calc,
                                 const bool check_veto) const
{
  const sta::Scene* scene = snap.scene;
  float cand_local = 0.0f;
  float cost = cell_power;

  for (const OutputCtx& o : snap.outputs) {
    if (!check_veto && o.lambda_sum == 0.0f) {
      continue;
    }
    sta::LibertyPort* cand_port = cell->findLibertyPort(o.port->name());
    if (cand_port == nullptr) {
      return std::numeric_limits<float>::infinity();
    }
    const float d = sta::delayAsFloat(resizer_->gateDelay(
        cand_port, o.load_cap, scene, max_, arc_delay_calc));
    if (check_veto) {
      cand_local += negativeSlackAfter(o.slack, d - o.d_cur);
    }
    if (o.lambda_sum != 0.0f) {
      cost += timing_weight * o.lambda_sum * d;
    }
  }

  for (const UpstreamCtx& u : snap.upstream) {
    const bool need_veto = check_veto && u.veto_counts;
    if (!need_veto && u.lambda_U_drv == 0.0f) {
      continue;
    }
    const float c_in_cand
        = portInputCap(cell, u.orig_in_port->name().c_str(), max_);
    if (c_in_cand == 0.0f) {
      return std::numeric_limits<float>::infinity();
    }
    const float load_pert
        = std::max(u.load_U_cur - u.c_in_cur + c_in_cand, 0.0f);
    const float d_U = sta::delayAsFloat(resizer_->gateDelay(
        u.drv_port, load_pert, scene, max_, arc_delay_calc));
    if (need_veto) {
      cand_local += negativeSlackAfter(u.slack, d_U - u.d_drv_cur);
    }
    if (u.lambda_U_drv != 0.0f) {
      cost += timing_weight * u.lambda_U_drv * d_U;
    }
  }

  if (check_veto && cand_local < snap.gamma * snap.local_slack_orig) {
    return std::numeric_limits<float>::infinity();
  }
  return cost;
}

bool LrSubproblem::candidateDrcOkSnapshot(const GateSnapshot& snap,
                                          sta::LibertyCell* replacement) const
{
  if (!resizer_->replacementFitsInputCapBudgets(snap.inputs, replacement)) {
    return false;
  }

  for (const OutputCtx& o : snap.outputs) {
    sta::LibertyPort* cand_port = replacement->findLibertyPort(o.port->name());
    if (cand_port == nullptr) {
      return false;
    }
    float max_cap = 0.0f;
    bool cap_exists = false;
    cand_port->capacitanceLimit(max_, max_cap, cap_exists);
    if (cap_exists && max_cap > 0.0f && o.load_cap > max_cap) {
      float cur_max_cap = 0.0f;
      bool cur_cap_exists = false;
      o.port->capacitanceLimit(max_, cur_max_cap, cur_cap_exists);
      const bool already_violating
          = cur_cap_exists && cur_max_cap > 0.0f && o.load_cap > cur_max_cap;
      if (!already_violating || max_cap < cur_max_cap) {
        return false;
      }
    }
    float max_slew = 0.0f;
    bool slew_exists = false;
    sta_->findSlewLimit(cand_port, snap.scene, max_, max_slew, slew_exists);
    if (slew_exists) {
      const float cand_drive = cand_port->driveResistance();
      if (o.slew_factor * cand_drive * o.load_cap > max_slew) {
        float cur_max_slew = 0.0f;
        bool cur_slew_exists = false;
        sta_->findSlewLimit(
            o.port, snap.scene, max_, cur_max_slew, cur_slew_exists);
        const float cur_drive = o.port->driveResistance();
        const bool already_violating
            = cur_slew_exists
              && o.slew_factor * cur_drive * o.load_cap > cur_max_slew;
        if (!already_violating || cand_drive > cur_drive
            || max_slew < cur_max_slew) {
          return false;
        }
      }
    }
  }

  return true;
}

LrSubproblem::GateDecision LrSubproblem::evaluateSnapshot(
    const GateSnapshot& snap,
    const float timing_weight,
    sta::ArcDelayCalc* arc_delay_calc) const
{
  GateDecision result;
  result.inst = snap.inst;

  const float cur_power
      = snap.power_snap.evaluateCurrent(snap.cur_cell, snap.cur_leakage);
  result.baseline_cost = evaluateCell(snap,
                                      snap.cur_cell,
                                      cur_power,
                                      timing_weight,
                                      arc_delay_calc,
                                      /*check_veto=*/false);
  result.best_cost = result.baseline_cost;
  float best_leak = snap.cur_leakage;

  if (snap.candidates != nullptr) {
    const auto& cands = *snap.candidates;
    for (size_t i = 0; i < cands.size(); ++i) {
      const Candidate& cand = cands[i];
      float cand_power = 0.0f;
      if (snap.power_phase_filter) {
        cand_power
            = snap.power_snap.evaluateCandidate(i, cand.cell, cand.leakage);
        if (cand_power > cur_power) {
          continue;
        }
        if (!candidateDrcOkSnapshot(snap, cand.cell)) {
          continue;
        }
      } else {
        if (!candidateDrcOkSnapshot(snap, cand.cell)) {
          continue;
        }
        cand_power
            = snap.power_snap.evaluateCandidate(i, cand.cell, cand.leakage);
      }
      const float cost = evaluateCell(snap,
                                      cand.cell,
                                      cand_power,
                                      timing_weight,
                                      arc_delay_calc,
                                      /*check_veto=*/true);
      if (cost < result.best_cost) {
        result.best_cost = cost;
        result.best_cell = cand.cell;
        best_leak = cand.leakage;
      }
    }
  }

  if (result.best_cell != nullptr) {
    result.best_is_downsize = best_leak < snap.cur_leakage;
  }
  return result;
}

}  // namespace rsz
