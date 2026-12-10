// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PrimalDualGraphBuilder.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "PrimalDualGraph.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/FuncExpr.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/SearchPred.hh"
#include "sta/Sta.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

double cellAreaMeters(const Resizer& resizer,
                      sta::dbNetwork* db_network,
                      sta::LibertyCell* cell)
{
  odb::dbMaster* master = db_network->staToDb(db_network->cell(cell));
  if (master == nullptr || !master->isCoreAutoPlaceable()) {
    return 0.0;
  }
  return resizer.dbuToMeters(master->getWidth())
         * resizer.dbuToMeters(master->getHeight());
}

namespace {

bool isSlewAxisVar(const sta::TableAxisVariable var)
{
  return var == sta::TableAxisVariable::input_net_transition
         || var == sta::TableAxisVariable::input_transition_time
         || var == sta::TableAxisVariable::related_pin_transition;
}

bool isCapAxisVar(const sta::TableAxisVariable var)
{
  return var == sta::TableAxisVariable::total_output_net_capacitance
         || var
                == sta::TableAxisVariable::
                    equal_or_opposite_output_net_capacitance;
}

float computeAreaToLeakageScale(Resizer& resizer,
                                sta::dbNetwork* db_network,
                                sta::Network* network)
{
  std::vector<float> leakages;
  std::vector<float> areas;
  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    sta::LibertyCell* cell = network->libertyCell(inst);
    if (cell == nullptr) {
      continue;
    }
    const std::optional<float> lk = resizer.cellLeakage(cell);
    const double area = cellAreaMeters(resizer, db_network, cell);
    if (lk.has_value() && area > 0.0) {
      leakages.push_back(*lk);
      areas.push_back(static_cast<float>(area));
    }
  }
  if (leakages.empty()) {
    return 0.0f;
  }
  const size_t mid = leakages.size() / 2;
  std::nth_element(leakages.begin(), leakages.begin() + mid, leakages.end());
  std::nth_element(areas.begin(), areas.begin() + mid, areas.end());
  return (areas[mid] > 0.0f) ? (leakages[mid] / areas[mid]) : 0.0f;
}

float leakageOrArea(Resizer& resizer,
                    sta::dbNetwork* db_network,
                    sta::LibertyCell* cell,
                    const float area_scale)
{
  const std::optional<float> lk = resizer.cellLeakage(cell);
  if (lk.has_value()) {
    return *lk;
  }
  const float a = static_cast<float>(cellAreaMeters(resizer, db_network, cell));
  return (area_scale > 0.0f) ? (area_scale * a) : a;
}

float extractTableScale(const sta::TableModel* model,
                        const sta::LibertyCell* cell,
                        const sta::Pvt* pvt)
{
  if (model == nullptr || cell == nullptr) {
    return 1.0f;
  }
  const sta::TablePtr& table = model->table();
  if (!table) {
    return 1.0f;
  }
  const int order = table->order();
  if (order == 0) {
    const float raw = table->value(0, 0, 0);
    if (std::abs(raw) > 1.0e-30f) {
      return model->findValue(cell, pvt, 0.0f, 0.0f, 0.0f) / raw;
    }
    return 1.0f;
  }
  if (order == 1) {
    const sta::TableAxis* ax1 = table->axis1();
    if (ax1 == nullptr) {
      return 1.0f;
    }
    for (size_t i = ax1->size(); i-- > 0;) {
      const float raw = table->value(i);
      if (std::abs(raw) > 1.0e-30f) {
        return model->findValue(cell, pvt, ax1->axisValue(i), 0.0f, 0.0f) / raw;
      }
    }
    return 1.0f;
  }
  if (order == 2) {
    const sta::TableAxis* ax1 = table->axis1();
    const sta::TableAxis* ax2 = table->axis2();
    if (ax1 == nullptr || ax2 == nullptr) {
      return 1.0f;
    }
    for (size_t i = ax1->size(); i-- > 0;) {
      for (size_t j = ax2->size(); j-- > 0;) {
        const float raw = table->value(i, j);
        if (std::abs(raw) > 1.0e-30f) {
          return model->findValue(
                     cell, pvt, ax1->axisValue(i), ax2->axisValue(j), 0.0f)
                 / raw;
        }
      }
    }
  }
  return 1.0f;
}

struct NormalizedTable
{
  std::vector<float> slew_axis;
  std::vector<float> cap_axis;
  std::vector<float> values;
};

bool extractNormalizedTable(const sta::TableModel* model,
                            const sta::LibertyCell* cell,
                            const sta::Pvt* pvt,
                            NormalizedTable& out)
{
  if (model == nullptr || !model->table()) {
    return false;
  }
  const sta::Table& table = *model->table();
  const int order = table.order();
  const float scale = extractTableScale(model, cell, pvt);

  if (order == 0) {
    out.slew_axis = {0.0f};
    out.cap_axis = {0.0f};
    out.values = {table.value(0, 0, 0) * scale};
    return true;
  }
  if (order == 1) {
    const sta::TableAxis* ax1 = table.axis1();
    if (ax1 == nullptr || ax1->size() == 0) {
      return false;
    }
    const size_t n1 = ax1->size();
    if (isSlewAxisVar(ax1->variable())) {
      out.slew_axis = ax1->values();
      out.cap_axis = {0.0f};
      out.values.resize(n1);
      for (size_t i = 0; i < n1; ++i) {
        out.values[i] = table.value(i) * scale;
      }
      return true;
    }
    if (isCapAxisVar(ax1->variable())) {
      out.slew_axis = {0.0f};
      out.cap_axis = ax1->values();
      out.values.resize(n1);
      for (size_t j = 0; j < n1; ++j) {
        out.values[j] = table.value(j) * scale;
      }
      return true;
    }
    return false;
  }
  if (order == 2) {
    const sta::TableAxis* ax1 = table.axis1();
    const sta::TableAxis* ax2 = table.axis2();
    if (ax1 == nullptr || ax2 == nullptr || ax1->size() == 0
        || ax2->size() == 0) {
      return false;
    }
    const bool slew_first
        = isSlewAxisVar(ax1->variable()) && isCapAxisVar(ax2->variable());
    const bool cap_first
        = isCapAxisVar(ax1->variable()) && isSlewAxisVar(ax2->variable());
    if (!slew_first && !cap_first) {
      return false;
    }
    const size_t n1 = ax1->size();
    const size_t n2 = ax2->size();
    if (slew_first) {
      out.slew_axis = ax1->values();
      out.cap_axis = ax2->values();
      out.values.resize(n1 * n2);
      for (size_t i = 0; i < n1; ++i) {
        for (size_t j = 0; j < n2; ++j) {
          out.values[i * n2 + j] = table.value(i, j) * scale;
        }
      }
    } else {
      out.slew_axis = ax2->values();
      out.cap_axis = ax1->values();
      out.values.resize(n2 * n1);
      for (size_t i = 0; i < n2; ++i) {
        for (size_t j = 0; j < n1; ++j) {
          out.values[i * n1 + j] = table.value(j, i) * scale;
        }
      }
    }
    return true;
  }
  return false;
}

std::vector<float> mergeAxis(const std::vector<float>& a,
                             const std::vector<float>& b)
{
  if (a.size() <= 1) {
    return b;
  }
  if (b.size() <= 1 || a == b) {
    return a;
  }
  std::vector<float> combined;
  combined.reserve(a.size() + b.size());
  combined.insert(combined.end(), a.begin(), a.end());
  combined.insert(combined.end(), b.begin(), b.end());
  std::ranges::sort(combined);
  std::vector<float> merged;
  merged.reserve(combined.size());
  for (const float v : combined) {
    if (merged.empty() || std::abs(v - merged.back()) > 1.0e-30f) {
      merged.push_back(v);
    }
  }
  return merged;
}

std::vector<float> resampleTable(const NormalizedTable& src,
                                 const std::vector<float>& dst_slew,
                                 const std::vector<float>& dst_cap)
{
  auto interp = [&](const float s, const float c) -> float {
    const size_t ns = src.slew_axis.size();
    const size_t nc = src.cap_axis.size();
    size_t i = 0;
    float u = 0.0f;
    if (ns > 1) {
      while (i + 2 < ns && s >= src.slew_axis[i + 1]) {
        ++i;
      }
      const float ds = src.slew_axis[i + 1] - src.slew_axis[i];
      u = (std::abs(ds) > 1.0e-30f) ? (s - src.slew_axis[i]) / ds : 0.0f;
    }
    size_t j = 0;
    float v = 0.0f;
    if (nc > 1) {
      while (j + 2 < nc && c >= src.cap_axis[j + 1]) {
        ++j;
      }
      const float dc = src.cap_axis[j + 1] - src.cap_axis[j];
      v = (std::abs(dc) > 1.0e-30f) ? (c - src.cap_axis[j]) / dc : 0.0f;
    }
    const size_t i1 = (ns > 1) ? (i + 1) : 0;
    const size_t j1 = (nc > 1) ? (j + 1) : 0;
    const float t00 = src.values[i * nc + j];
    const float t10 = src.values[i1 * nc + j];
    const float t01 = src.values[i * nc + j1];
    const float t11 = src.values[i1 * nc + j1];
    return (1.0f - u) * (1.0f - v) * t00 + u * (1.0f - v) * t10
           + (1.0f - u) * v * t01 + u * v * t11;
  };
  std::vector<float> out(dst_slew.size() * dst_cap.size());
  for (size_t i = 0; i < dst_slew.size(); ++i) {
    for (size_t j = 0; j < dst_cap.size(); ++j) {
      out[i * dst_cap.size() + j] = interp(dst_slew[i], dst_cap[j]);
    }
  }
  return out;
}

class TemplateCacheBuilder
{
 public:
  TemplateCacheBuilder(const sta::Scene* scene, const sta::MinMax* min_max)
      : scene_(scene), min_max_(min_max)
  {
    data_.slew_axis_off.push_back(0);
    data_.cap_axis_off.push_back(0);
    data_.table_off.push_back(0);
  }

  int32_t getOrInsert(const sta::TimingArc* arc, const sta::Pvt* pvt)
  {
    if (arc == nullptr) {
      return -1;
    }
    const auto it = map_.find(arc);
    if (it != map_.end()) {
      return it->second;
    }
    sta::LibertyPort* from_port = arc->from();
    sta::LibertyCell* base_cell
        = (from_port != nullptr) ? from_port->libertyCell() : nullptr;
    sta::LibertyCell* scene_cell = (base_cell != nullptr)
                                       ? base_cell->sceneCell(scene_, min_max_)
                                       : nullptr;
    const sta::LibertyCell* cell
        = (scene_cell != nullptr) ? scene_cell : base_cell;
    const sta::GateTableModel* gate_model
        = (cell != nullptr) ? arc->gateTableModel(scene_, min_max_) : nullptr;
    if (gate_model == nullptr) {
      map_.try_emplace(arc, -1);
      return -1;
    }
    NormalizedTable delay_tbl;
    NormalizedTable slew_tbl;
    const bool has_delay = extractNormalizedTable(
        gate_model->delayModel(), cell, pvt, delay_tbl);
    const bool has_slew
        = extractNormalizedTable(gate_model->slewModel(), cell, pvt, slew_tbl);
    if (!has_delay && !has_slew) {
      map_.try_emplace(arc, -1);
      return -1;
    }
    if (!has_delay) {
      delay_tbl.slew_axis = slew_tbl.slew_axis;
      delay_tbl.cap_axis = slew_tbl.cap_axis;
      delay_tbl.values.assign(slew_tbl.values.size(), 0.0f);
    } else if (!has_slew) {
      slew_tbl.slew_axis = delay_tbl.slew_axis;
      slew_tbl.cap_axis = delay_tbl.cap_axis;
      slew_tbl.values.assign(delay_tbl.values.size(), 0.0f);
    }
    const std::vector<float> slew_axis
        = mergeAxis(delay_tbl.slew_axis, slew_tbl.slew_axis);
    const std::vector<float> cap_axis
        = mergeAxis(delay_tbl.cap_axis, slew_tbl.cap_axis);
    const std::vector<float> delay_vals
        = (delay_tbl.slew_axis == slew_axis && delay_tbl.cap_axis == cap_axis)
              ? delay_tbl.values
              : resampleTable(delay_tbl, slew_axis, cap_axis);
    const std::vector<float> slew_vals
        = (slew_tbl.slew_axis == slew_axis && slew_tbl.cap_axis == cap_axis)
              ? slew_tbl.values
              : resampleTable(slew_tbl, slew_axis, cap_axis);

    const int32_t id = data_.num_templates++;
    data_.n_slew.push_back(static_cast<int32_t>(slew_axis.size()));
    data_.n_cap.push_back(static_cast<int32_t>(cap_axis.size()));
    data_.slew_axes.insert(
        data_.slew_axes.end(), slew_axis.begin(), slew_axis.end());
    data_.cap_axes.insert(
        data_.cap_axes.end(), cap_axis.begin(), cap_axis.end());
    data_.delay_tables.insert(
        data_.delay_tables.end(), delay_vals.begin(), delay_vals.end());
    data_.slew_tables.insert(
        data_.slew_tables.end(), slew_vals.begin(), slew_vals.end());
    data_.slew_axis_off.push_back(static_cast<int32_t>(data_.slew_axes.size()));
    data_.cap_axis_off.push_back(static_cast<int32_t>(data_.cap_axes.size()));
    data_.table_off.push_back(static_cast<int32_t>(data_.delay_tables.size()));
    map_.try_emplace(arc, id);
    return id;
  }

  PrimalDualTemplateData release() { return std::move(data_); }

 private:
  const sta::Scene* scene_;
  const sta::MinMax* min_max_;
  std::unordered_map<const sta::TimingArc*, int32_t> map_;
  PrimalDualTemplateData data_;
};

bool isSupportedCellRole(const sta::TimingRole* role)
{
  return role != nullptr
         && (role == sta::TimingRole::combinational()
             || role == sta::TimingRole::tristateEnable()
             || role == sta::TimingRole::tristateDisable()
             || role == sta::TimingRole::regClkToQ()
             || role == sta::TimingRole::regSetClr());
}

const sta::TimingArc* findCandidateTimingArc(const sta::LibertyCell* cand_cell,
                                             const sta::TimingArcSet* orig_set,
                                             const sta::TimingArc* orig_arc,
                                             const sta::RiseFall* from_rf,
                                             const sta::RiseFall* to_rf)
{
  if (cand_cell == nullptr || orig_set == nullptr || orig_arc == nullptr) {
    return nullptr;
  }
  const sta::LibertyPort* orig_from = orig_arc->from();
  const sta::LibertyPort* orig_to = orig_arc->to();
  if (orig_from == nullptr || orig_to == nullptr) {
    return nullptr;
  }
  if (orig_from->libertyCell() == cand_cell) {
    return orig_arc;
  }
  sta::LibertyPort* c_from = cand_cell->findLibertyPort(orig_from->name());
  sta::LibertyPort* c_to = cand_cell->findLibertyPort(orig_to->name());
  if (c_from == nullptr || c_to == nullptr) {
    return nullptr;
  }
  const sta::TimingRole* want_role = orig_set->role();
  const std::string want_cond
      = (orig_set->cond() != nullptr) ? orig_set->cond()->to_string() : "";

  const sta::TimingArc* fallback = nullptr;
  for (const sta::TimingArcSet* aset : cand_cell->timingArcSets(c_from, c_to)) {
    if (aset->role() != want_role) {
      continue;
    }
    const std::string cond
        = (aset->cond() != nullptr) ? aset->cond()->to_string() : "";
    for (const sta::TimingArc* a : aset->arcs()) {
      if (a->fromEdge()->asRiseFall() != from_rf
          || a->toEdge()->asRiseFall() != to_rf) {
        continue;
      }
      if (cond == want_cond) {
        return a;
      }
      if (fallback == nullptr) {
        fallback = a;
      }
    }
  }
  return fallback;
}

float readClockArrival(const sta::dbSta* sta,
                       const sta::Search* search,
                       const sta::Scene* scene,
                       const sta::MinMax* min_max,
                       sta::Vertex* v,
                       const sta::RiseFall* rf)
{
  float best = -kPdTimerInf;
  sta::VertexPathIterator path_iter(v, scene, min_max, rf, sta);
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    if (!path->isClock(sta)) {
      continue;
    }
    const float val = sta::delayAsFloat(search->clkPathArrival(path));
    if (std::abs(val) < kPdValidThreshold && val > best) {
      best = val;
    }
  }
  return best;
}

float readClockSlew(sta::GraphDelayCalc* dcalc,
                    const sta::Scene* scene,
                    const sta::MinMax* min_max,
                    sta::Vertex* v,
                    const sta::RiseFall* rf)
{
  const float val = sta::delayAsFloat(
      dcalc->edgeFromSlew(v, rf, sta::TimingRole::regClkToQ(), scene, min_max));
  return (std::abs(val) < kPdValidThreshold) ? std::max(0.0f, val) : 0.0f;
}

float computeWireRssSlew(const float drv_slew, const float ld_slew)
{
  if (std::abs(ld_slew) >= kPdValidThreshold
      || std::abs(drv_slew) >= kPdValidThreshold || ld_slew <= drv_slew) {
    return 0.0f;
  }
  const double diff = static_cast<double>(ld_slew) - drv_slew;
  const double sum = static_cast<double>(ld_slew) + drv_slew;
  return static_cast<float>(std::sqrt(std::max(0.0, diff * sum)));
}

float effectiveCandidateMaxCap(const sta::LibertyPort* base_port,
                               const sta::Pin* pin,
                               const sta::Scene* scene,
                               const sta::MinMax* min_max,
                               const sta::Cell* top_cell)
{
  float limit = kPdTimerInf;
  bool found = false;
  if (base_port != nullptr) {
    const sta::LibertyPort* sp = base_port->scenePort(scene, min_max);
    const sta::LibertyPort* eff = (sp != nullptr) ? sp : base_port;
    float port_cap = 0.0f;
    bool port_exists = false;
    eff->capacitanceLimit(min_max, port_cap, port_exists);
    if (port_exists && port_cap > 0.0f) {
      limit = std::min(limit, port_cap);
      found = true;
    } else if (const sta::LibertyCell* lcell = eff->libertyCell()) {
      float def_cap = 0.0f;
      bool def_exists = false;
      lcell->libertyLibrary()->defaultMaxCapacitance(def_cap, def_exists);
      if (def_exists && def_cap > 0.0f) {
        limit = std::min(limit, def_cap);
        found = true;
      }
    }
  }
  if (scene->sdc() != nullptr) {
    float sdc_cap = 0.0f;
    bool sdc_exists = false;
    if (pin != nullptr) {
      scene->sdc()->capacitanceLimit(
          const_cast<sta::Pin*>(pin), min_max, sdc_cap, sdc_exists);
      if (sdc_exists && sdc_cap > 0.0f) {
        limit = std::min(limit, sdc_cap);
        found = true;
      }
    }
    if (top_cell != nullptr) {
      sdc_exists = false;
      scene->sdc()->capacitanceLimit(
          const_cast<sta::Cell*>(top_cell), min_max, sdc_cap, sdc_exists);
      if (sdc_exists && sdc_cap > 0.0f) {
        limit = std::min(limit, sdc_cap);
        found = true;
      }
    }
  }
  return found ? limit : 0.0f;
}

void collectSizableInstances(
    Resizer& resizer,
    sta::dbSta* sta,
    sta::dbNetwork* db_network,
    const sta::Mode* mode,
    PrimalDualBuildResult& result,
    std::unordered_map<const sta::Instance*, int32_t>& inst_to_sidx)
{
  sta::Network* network = sta->network();
  const float area_scale
      = computeAreaToLeakageScale(resizer, db_network, network);
  result.graph.inst_cand_off.push_back(0);
  double fixed_leak = 0.0;

  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    sta::LibertyCell* cur_cell = network->libertyCell(inst);
    if (cur_cell == nullptr) {
      continue;
    }
    bool sizable
        = resizer.isEditableLogicStdCell(inst) && !resizer.isFixed(inst);
    if (sizable) {
      std::unique_ptr<sta::InstancePinIterator> pit(network->pinIterator(inst));
      while (pit->hasNext()) {
        const sta::Pin* pin = pit->next();
        if (network->direction(pin)->isOutput() && sta->isClock(pin, mode)) {
          sizable = false;
          break;
        }
      }
    }
    sta::LibertyCellSeq cands;
    if (sizable) {
      cands = resizer.getSwappableCells(cur_cell);
      if (cands.size() <= 1) {
        sizable = false;
      }
    }
    if (!sizable) {
      fixed_leak += leakageOrArea(resizer, db_network, cur_cell, area_scale);
      continue;
    }
    int32_t init_k = -1;
    for (size_t k = 0; k < cands.size(); ++k) {
      if (cands[k] == cur_cell) {
        init_k = static_cast<int32_t>(k);
        break;
      }
    }
    if (init_k < 0) {
      init_k = static_cast<int32_t>(cands.size());
      cands.push_back(cur_cell);
    }

    const int32_t sidx = static_cast<int32_t>(result.sizable_insts.size());
    inst_to_sidx.emplace(inst, sidx);
    result.sizable_insts.push_back(inst);
    result.graph.inst_init_k.push_back(init_k);
    for (sta::LibertyCell* c : cands) {
      result.graph.cand_leakage.push_back(
          leakageOrArea(resizer, db_network, c, area_scale));
      result.graph.cand_area.push_back(
          static_cast<float>(cellAreaMeters(resizer, db_network, c)));
    }
    result.sizable_cands.push_back(std::move(cands));
    result.graph.inst_cand_off.push_back(
        static_cast<int32_t>(result.graph.cand_leakage.size()));
  }
  result.graph.num_sizable = static_cast<int>(result.sizable_insts.size());
  result.graph.fixed_leakage = static_cast<float>(fixed_leak);
}

void extractVertexPinAndLimitData(
    sta::dbSta* sta,
    const sta::Scene* scene,
    const sta::MinMax* min_max,
    const std::vector<sta::Vertex*>& vertex_to_sta,
    const std::unordered_map<const sta::Instance*, int32_t>& inst_to_sidx,
    const std::vector<sta::LibertyCellSeq>& sizable_cands,
    PrimalDualGraphData& out)
{
  sta::Network* network = sta->network();
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    sta::Vertex* v = vertex_to_sta[idx];
    const sta::Pin* pin = v->pin();
    if (pin == nullptr) {
      continue;
    }
    if (const sta::LibertyPort* base_port = network->libertyPort(pin)) {
      float max_slew = 0.0f;
      bool exists = false;
      sta->findSlewLimit(base_port, scene, min_max, max_slew, exists);
      if (exists && max_slew > 0.0f) {
        out.vertex_max_slew[idx] = max_slew;
      }
      const sta::LibertyPort* lp = base_port->scenePort(scene, min_max);
      const sta::LibertyPort* p = (lp != nullptr) ? lp : base_port;
      out.vertex_pin_cap_r[idx]
          = p->capacitance(sta::RiseFall::rise(), min_max);
      out.vertex_pin_cap_f[idx]
          = p->capacitance(sta::RiseFall::fall(), min_max);

      const sta::Instance* inst = network->instance(pin);
      const auto sit = inst_to_sidx.find(inst);
      if (sit != inst_to_sidx.end()) {
        const int32_t sidx = sit->second;
        out.vertex_sizable_inst[idx] = sidx;
        if (!v->isDriver(network)) {
          out.vertex_sink_cap_off[idx]
              = static_cast<int32_t>(out.sink_cand_cap_r.size());
          const std::string& pname = base_port->name();
          for (const sta::LibertyCell* c : sizable_cands[sidx]) {
            const sta::LibertyPort* cp = c->findLibertyPort(pname);
            const sta::LibertyPort* scp
                = (cp != nullptr) ? cp->scenePort(scene, min_max) : nullptr;
            const sta::LibertyPort* eff = (scp != nullptr) ? scp : cp;
            out.sink_cand_cap_r.push_back(
                (eff != nullptr)
                    ? eff->capacitance(sta::RiseFall::rise(), min_max)
                    : 0.0f);
            out.sink_cand_cap_f.push_back(
                (eff != nullptr)
                    ? eff->capacitance(sta::RiseFall::fall(), min_max)
                    : 0.0f);
          }
        }
      }
    } else if (network->isTopLevelPort(pin) && !v->isDriver(network)
               && scene->sdc() != nullptr) {
      const sta::Port* port = network->port(pin);
      out.vertex_pin_cap_r[idx]
          = scene->sdc()->portExtCap(port, sta::RiseFall::rise(), min_max);
      out.vertex_pin_cap_f[idx]
          = scene->sdc()->portExtCap(port, sta::RiseFall::fall(), min_max);
    }
  }
}

void buildLevelBucketsFromSta(
    sta::Graph* graph,
    std::vector<sta::Vertex*>& vertex_to_sta,
    std::unordered_map<const sta::Vertex*, int32_t>& vertex_to_idx,
    std::vector<int32_t>& vertex_level,
    PrimalDualGraphData& out)
{
  std::vector<std::pair<int, sta::Vertex*>> ordered;
  sta::VertexIterator viter(graph);
  while (viter.hasNext()) {
    sta::Vertex* v = viter.next();
    ordered.emplace_back(v->level(), v);
  }
  std::ranges::stable_sort(
      ordered, [](const auto& a, const auto& b) { return a.first < b.first; });

  out.num_vertices = static_cast<int>(ordered.size());
  vertex_to_sta.reserve(out.num_vertices);
  vertex_to_idx.reserve(out.num_vertices);
  vertex_level.resize(out.num_vertices, 0);
  out.level_vertices.reserve(out.num_vertices);
  out.level_vertex_off.push_back(0);

  int prev_raw_lvl = -1;
  int compact_lvl = -1;
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    const auto [raw_lvl, v] = ordered[idx];
    if (raw_lvl != prev_raw_lvl) {
      if (compact_lvl >= 0) {
        out.level_vertex_off.push_back(idx);
      }
      ++compact_lvl;
      prev_raw_lvl = raw_lvl;
    }
    vertex_to_sta.push_back(v);
    vertex_to_idx.emplace(v, idx);
    vertex_level[idx] = compact_lvl;
    out.level_vertices.push_back(idx);
  }
  if (out.num_vertices > 0) {
    out.level_vertex_off.push_back(out.num_vertices);
    out.num_levels = compact_lvl + 1;
  } else {
    out.num_levels = 0;
  }
}

void extractVerticesAndSeeds(
    sta::dbSta* sta,
    const sta::Scene* scene,
    const sta::MinMax* min_max,
    const std::unordered_map<const sta::Instance*, int32_t>& inst_to_sidx,
    const std::vector<sta::LibertyCellSeq>& sizable_cands,
    PrimalDualGraphData& out,
    std::vector<sta::Vertex*>& vertex_to_sta,
    std::unordered_map<const sta::Vertex*, int32_t>& vertex_to_idx,
    std::vector<int32_t>& vertex_level,
    std::vector<uint8_t>& is_seeded_vertex)
{
  buildLevelBucketsFromSta(
      sta->graph(), vertex_to_sta, vertex_to_idx, vertex_level, out);

  sta::Network* network = sta->network();
  sta::Search* search = sta->search();
  sta::GraphDelayCalc* dcalc = sta->graphDelayCalc();
  const sta::Mode* mode = scene->mode();
  const sta::SceneSeq scenes = {const_cast<sta::Scene*>(scene)};

  out.seed_at_r.assign(out.num_vertices, -kPdTimerInf);
  out.seed_at_f.assign(out.num_vertices, -kPdTimerInf);
  out.seed_slew_r.assign(out.num_vertices, 0.0f);
  out.seed_slew_f.assign(out.num_vertices, 0.0f);
  out.seed_rat_r.assign(out.num_vertices, kPdTimerInf);
  out.seed_rat_f.assign(out.num_vertices, kPdTimerInf);
  out.vertex_max_slew.assign(out.num_vertices, 0.0f);
  out.vertex_pin_cap_r.assign(out.num_vertices, 0.0f);
  out.vertex_pin_cap_f.assign(out.num_vertices, 0.0f);
  out.vertex_sizable_inst.assign(out.num_vertices, -1);
  out.vertex_sink_cap_off.assign(out.num_vertices, -1);
  is_seeded_vertex.assign(out.num_vertices, 0);

  extractVertexPinAndLimitData(
      sta, scene, min_max, vertex_to_sta, inst_to_sidx, sizable_cands, out);

  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    sta::Vertex* v = vertex_to_sta[idx];
    const sta::Pin* pin = v->pin();
    const bool is_clk
        = (pin != nullptr && sta->isClock(pin, mode)) || v->isRegClk();
    const bool is_root = !v->hasFanin() || v->isRoot()
                         || (pin != nullptr && network->isTopLevelPort(pin)
                             && v->isDriver(network));
    if (!is_clk && !is_root) {
      continue;
    }
    auto read_arr = [&](const sta::RiseFallBoth* rf) {
      const float val = sta::delayAsFloat(sta->arrival(v, rf, scenes, min_max));
      return (std::abs(val) < kPdValidThreshold) ? val : -kPdTimerInf;
    };
    auto read_slw = [&](const sta::RiseFallBoth* rf) {
      const float val = sta::delayAsFloat(sta->slew(v, rf, scenes, min_max));
      return (std::abs(val) < kPdValidThreshold) ? std::max(0.0f, val) : 0.0f;
    };
    const float ar
        = is_clk ? readClockArrival(
                       sta, search, scene, min_max, v, sta::RiseFall::rise())
                 : read_arr(sta::RiseFallBoth::rise());
    const float af
        = is_clk ? readClockArrival(
                       sta, search, scene, min_max, v, sta::RiseFall::fall())
                 : read_arr(sta::RiseFallBoth::fall());
    if (ar > -kPdValidThreshold || af > -kPdValidThreshold) {
      out.seed_at_r[idx] = ar;
      out.seed_at_f[idx] = af;
      out.seed_slew_r[idx]
          = is_clk
                ? readClockSlew(dcalc, scene, min_max, v, sta::RiseFall::rise())
                : read_slw(sta::RiseFallBoth::rise());
      out.seed_slew_f[idx]
          = is_clk
                ? readClockSlew(dcalc, scene, min_max, v, sta::RiseFall::fall())
                : read_slw(sta::RiseFallBoth::fall());
      is_seeded_vertex[idx] = 1;
    }
  }

  for (sta::Vertex* ep : sta->endpoints()) {
    const auto it = vertex_to_idx.find(ep);
    if (it == vertex_to_idx.end()) {
      continue;
    }
    const int32_t idx = it->second;
    const float raw_r = sta::delayAsFloat(
        sta->required(ep, sta::RiseFallBoth::rise(), scenes, min_max));
    const float raw_f = sta::delayAsFloat(
        sta->required(ep, sta::RiseFallBoth::fall(), scenes, min_max));
    const float rr
        = (std::abs(raw_r) < kPdValidThreshold) ? raw_r : kPdTimerInf;
    const float rf
        = (std::abs(raw_f) < kPdValidThreshold) ? raw_f : kPdTimerInf;
    if (rr < kPdValidThreshold || rf < kPdValidThreshold) {
      out.seed_rat_r[idx] = std::min(out.seed_rat_r[idx], rr);
      out.seed_rat_f[idx] = std::min(out.seed_rat_f[idx], rf);
      out.endpoint_vertices.push_back(idx);
    }
  }
  std::ranges::sort(out.endpoint_vertices);
}

void extractNetsAndDriverChecks(
    sta::dbSta* sta,
    const sta::Scene* scene,
    const sta::MinMax* min_max,
    const std::vector<sta::Vertex*>& vertex_to_sta,
    const std::unordered_map<const sta::Vertex*, int32_t>& vertex_to_idx,
    const std::vector<sta::LibertyCellSeq>& sizable_cands,
    PrimalDualGraphData& out,
    std::unordered_map<const sta::Pin*, int32_t>& drvr_pin_to_net,
    std::vector<std::vector<std::pair<int32_t, int32_t>>>& inst_sinks,
    std::vector<std::vector<int32_t>>& inst_drvs)
{
  sta::Graph* graph = sta->graph();
  sta::Network* network = sta->network();
  sta::GraphDelayCalc* dcalc = sta->graphDelayCalc();
  const sta::Cell* top_cell = network->cell(network->topInstance());
  out.net_sink_off.push_back(0);

  for (int32_t v_idx = 0; v_idx < out.num_vertices; ++v_idx) {
    sta::Vertex* v = vertex_to_sta[v_idx];
    const sta::Pin* pin = v->pin();
    if (pin == nullptr || !v->isDriver(network)
        || drvr_pin_to_net.contains(pin)) {
      continue;
    }
    const int32_t net_idx = out.num_nets++;
    drvr_pin_to_net.emplace(pin, net_idx);

    std::vector<int32_t> sinks;
    double pin_cap_sum_r = 0.0;
    double pin_cap_sum_f = 0.0;
    sta::VertexOutEdgeIterator eiter(v, graph);
    while (eiter.hasNext()) {
      sta::Edge* edge = eiter.next();
      if (!edge->isWire()) {
        continue;
      }
      const auto to_it = vertex_to_idx.find(edge->to(graph));
      if (to_it == vertex_to_idx.end()) {
        continue;
      }
      const int32_t to_idx = to_it->second;
      sinks.push_back(to_idx);
      pin_cap_sum_r += out.vertex_pin_cap_r[to_idx];
      pin_cap_sum_f += out.vertex_pin_cap_f[to_idx];
      const int32_t sink_sidx = out.vertex_sizable_inst[to_idx];
      if (sink_sidx >= 0 && out.vertex_sink_cap_off[to_idx] >= 0) {
        inst_sinks[sink_sidx].emplace_back(to_idx, net_idx);
      }
    }
    const float tot_r
        = dcalc->loadCap(pin, sta::RiseFall::rise(), scene, min_max);
    const float tot_f
        = dcalc->loadCap(pin, sta::RiseFall::fall(), scene, min_max);
    out.net_wire_cap_r.push_back(
        std::max(0.0f, static_cast<float>(tot_r - pin_cap_sum_r)));
    out.net_wire_cap_f.push_back(
        std::max(0.0f, static_cast<float>(tot_f - pin_cap_sum_f)));
    out.net_sink_vertex.insert(
        out.net_sink_vertex.end(), sinks.begin(), sinks.end());
    out.net_sink_off.push_back(
        static_cast<int32_t>(out.net_sink_vertex.size()));

    const int32_t drv_sidx = out.vertex_sizable_inst[v_idx];
    const sta::LibertyPort* base_port = network->libertyPort(pin);
    if (drv_sidx >= 0 && base_port != nullptr) {
      const int32_t d_idx = out.num_drv_checks++;
      out.drv_sidx.push_back(drv_sidx);
      out.drv_net.push_back(net_idx);
      out.drv_maxcap_off.push_back(
          static_cast<int32_t>(out.drv_cand_maxcap.size()));
      const std::string& pname = base_port->name();
      for (const sta::LibertyCell* c : sizable_cands[drv_sidx]) {
        const sta::LibertyPort* cp = c->findLibertyPort(pname);
        out.drv_cand_maxcap.push_back(
            effectiveCandidateMaxCap(cp, pin, scene, min_max, top_cell));
      }
      inst_drvs[drv_sidx].push_back(d_idx);
    }
  }
}

struct TempWireEdge
{
  int32_t from_v;
  int32_t to_v;
  float delay_r;
  float delay_f;
  float slew_r;
  float slew_f;
};

struct TempCellArc
{
  int32_t from_v;
  int32_t to_v;
  int32_t out_net;
  int32_t sizable_inst;
  int32_t tpl_off;
  uint8_t from_rf;
  uint8_t to_rf;
  float fixed_delay;
  float fixed_slew;
};

void extractCellArcsForEdge(
    sta::dbSta* sta,
    sta::Graph* graph,
    const sta::Edge* edge,
    sta::Vertex* from_v,
    sta::Vertex* to_v,
    const int32_t from_idx,
    const int32_t to_idx,
    const sta::Scene* scene,
    const sta::Mode* mode,
    const sta::DcalcAPIndex ap_idx,
    const sta::Pvt* pvt,
    const sta::SceneSeq& scenes,
    const sta::MinMax* min_max,
    const std::unordered_map<const sta::Pin*, int32_t>& drvr_pin_to_net,
    const std::vector<sta::LibertyCellSeq>& sizable_cands,
    TemplateCacheBuilder& tpl_builder,
    PrimalDualGraphData& out,
    std::vector<TempCellArc>& to_arcs)
{
  if (!isSupportedCellRole(edge->role())) {
    return;
  }
  const sta::TimingArcSet* arc_set = edge->timingArcSet();
  if (arc_set == nullptr) {
    return;
  }
  int32_t out_net = -1;
  if (to_v->pin() != nullptr) {
    const auto net_it = drvr_pin_to_net.find(to_v->pin());
    if (net_it != drvr_pin_to_net.end()) {
      out_net = net_it->second;
    }
  }
  const int32_t to_sidx = out.vertex_sizable_inst[to_idx];

  for (const sta::TimingArc* arc : arc_set->arcs()) {
    if (!sta::searchThru(edge, arc, mode)) {
      continue;
    }
    const sta::RiseFall* from_rf = arc->fromEdge()->asRiseFall();
    const sta::RiseFall* to_rf = arc->toEdge()->asRiseFall();
    if (from_rf == nullptr || to_rf == nullptr) {
      continue;
    }
    bool annotated = graph->arcDelayAnnotated(edge, arc, ap_idx);
    if (!annotated && edge->delayAnnotated() && scene->sdc() != nullptr) {
      float sdc_d = 0.0f;
      bool exists = false;
      scene->sdc()->annotatedDelay(
          from_v->pin(), to_v->pin(), arc, min_max, sdc_d, exists);
      annotated = exists;
    }
    const float raw_d = sta::delayAsFloat(graph->arcDelay(edge, arc, ap_idx));
    const float fixed_d = (std::abs(raw_d) < kPdValidThreshold) ? raw_d : 0.0f;
    const float raw_s = sta::delayAsFloat(
        sta->slew(to_v, to_rf->asRiseFallBoth(), scenes, min_max));
    const float fixed_s
        = (std::abs(raw_s) < kPdValidThreshold) ? std::max(0.0f, raw_s) : 0.0f;

    int32_t arc_sidx = -1;
    int32_t tpl_off = -1;
    if (!annotated && to_sidx >= 0) {
      arc_sidx = to_sidx;
      tpl_off = static_cast<int32_t>(out.arc_cand_tpl_ids.size());
      for (const sta::LibertyCell* c : sizable_cands[to_sidx]) {
        const sta::TimingArc* carc
            = findCandidateTimingArc(c, arc_set, arc, from_rf, to_rf);
        out.arc_cand_tpl_ids.push_back(tpl_builder.getOrInsert(carc, pvt));
      }
    } else {
      tpl_off = annotated ? -1 : tpl_builder.getOrInsert(arc, pvt);
    }

    to_arcs.push_back(TempCellArc{
        .from_v = from_idx,
        .to_v = to_idx,
        .out_net = out_net,
        .sizable_inst = arc_sidx,
        .tpl_off = tpl_off,
        .from_rf = static_cast<uint8_t>(from_rf->index()),
        .to_rf = static_cast<uint8_t>(to_rf->index()),
        .fixed_delay = fixed_d,
        .fixed_slew = fixed_s,
    });
  }
}

void packWireCsrs(const std::vector<std::vector<TempWireEdge>>& in_wires,
                  PrimalDualGraphData& out)
{
  std::vector<std::vector<std::pair<int32_t, int32_t>>> out_wires(
      out.num_vertices);
  out.v_in_wire_off.push_back(0);
  for (int32_t v = 0; v < out.num_vertices; ++v) {
    for (const TempWireEdge& we : in_wires[v]) {
      const int32_t widx = static_cast<int32_t>(out.wire_from_vertex.size());
      out.wire_from_vertex.push_back(we.from_v);
      out.wire_delay_r.push_back(we.delay_r);
      out.wire_delay_f.push_back(we.delay_f);
      out.wire_slew_r.push_back(we.slew_r);
      out.wire_slew_f.push_back(we.slew_f);
      out_wires[we.from_v].emplace_back(v, widx);
    }
    out.v_in_wire_off.push_back(
        static_cast<int32_t>(out.wire_from_vertex.size()));
  }
  out.v_out_wire_off.push_back(0);
  for (int32_t u = 0; u < out.num_vertices; ++u) {
    for (const auto& [to_v, widx] : out_wires[u]) {
      out.out_wire_to_vertex.push_back(to_v);
      out.out_wire_fwd_idx.push_back(widx);
    }
    out.v_out_wire_off.push_back(
        static_cast<int32_t>(out.out_wire_to_vertex.size()));
  }
}

void packArcAndInstanceCsrs(
    const std::vector<std::vector<TempCellArc>>& in_arcs,
    const std::vector<std::vector<std::pair<int32_t, int32_t>>>& inst_sinks,
    const std::vector<std::vector<int32_t>>& inst_drvs,
    PrimalDualGraphData& out)
{
  std::vector<std::vector<std::pair<int32_t, int32_t>>> out_arcs(
      out.num_vertices);
  std::vector<std::vector<int32_t>> net_arcs(out.num_nets);
  std::vector<std::vector<int32_t>> inst_arcs(out.num_sizable);

  out.v_in_arc_off.push_back(0);
  for (int32_t v = 0; v < out.num_vertices; ++v) {
    for (const TempCellArc& a : in_arcs[v]) {
      const int32_t aidx = static_cast<int32_t>(out.arc_from_vertex.size());
      out.arc_from_vertex.push_back(a.from_v);
      out.arc_to_vertex.push_back(a.to_v);
      out.arc_out_net.push_back(a.out_net);
      out.arc_sizable_inst.push_back(a.sizable_inst);
      out.arc_tpl_off.push_back(a.tpl_off);
      out.arc_from_rf.push_back(a.from_rf);
      out.arc_to_rf.push_back(a.to_rf);
      out.arc_fixed_delay.push_back(a.fixed_delay);
      out.arc_fixed_slew.push_back(a.fixed_slew);
      out_arcs[a.from_v].emplace_back(a.to_v, aidx);
      if (a.out_net >= 0) {
        net_arcs[a.out_net].push_back(aidx);
      }
      if (a.sizable_inst >= 0) {
        inst_arcs[a.sizable_inst].push_back(aidx);
      }
    }
    out.v_in_arc_off.push_back(
        static_cast<int32_t>(out.arc_from_vertex.size()));
  }

  out.v_out_arc_off.push_back(0);
  for (int32_t u = 0; u < out.num_vertices; ++u) {
    for (const auto& [to_v, aidx] : out_arcs[u]) {
      out.out_arc_to_vertex.push_back(to_v);
      out.out_arc_fwd_idx.push_back(aidx);
    }
    out.v_out_arc_off.push_back(
        static_cast<int32_t>(out.out_arc_to_vertex.size()));
  }

  out.net_drv_arc_off.push_back(0);
  for (int32_t n = 0; n < out.num_nets; ++n) {
    out.net_drv_arc_idx.insert(
        out.net_drv_arc_idx.end(), net_arcs[n].begin(), net_arcs[n].end());
    out.net_drv_arc_off.push_back(
        static_cast<int32_t>(out.net_drv_arc_idx.size()));
  }

  out.inst_arc_off.push_back(0);
  out.inst_sink_off.push_back(0);
  out.inst_drv_off.push_back(0);
  for (int32_t i = 0; i < out.num_sizable; ++i) {
    out.inst_arc_idx.insert(
        out.inst_arc_idx.end(), inst_arcs[i].begin(), inst_arcs[i].end());
    out.inst_arc_off.push_back(static_cast<int32_t>(out.inst_arc_idx.size()));
    for (const auto& [sv, sn] : inst_sinks[i]) {
      out.inst_sink_vertex.push_back(sv);
      out.inst_sink_net.push_back(sn);
    }
    out.inst_sink_off.push_back(
        static_cast<int32_t>(out.inst_sink_vertex.size()));
    out.inst_drv_idx.insert(
        out.inst_drv_idx.end(), inst_drvs[i].begin(), inst_drvs[i].end());
    out.inst_drv_off.push_back(static_cast<int32_t>(out.inst_drv_idx.size()));
  }
}

void buildEdgesAndTransposedCsrs(
    sta::dbSta* sta,
    const sta::Scene* scene,
    const sta::MinMax* min_max,
    const std::vector<sta::Vertex*>& vertex_to_sta,
    const std::unordered_map<const sta::Vertex*, int32_t>& vertex_to_idx,
    const std::vector<int32_t>& vertex_level,
    const std::unordered_map<const sta::Pin*, int32_t>& drvr_pin_to_net,
    const std::vector<uint8_t>& is_seeded_vertex,
    const std::vector<sta::LibertyCellSeq>& sizable_cands,
    const std::vector<std::vector<std::pair<int32_t, int32_t>>>& inst_sinks,
    const std::vector<std::vector<int32_t>>& inst_drvs,
    PrimalDualGraphData& out)
{
  sta::Graph* graph = sta->graph();
  const sta::Mode* mode = scene->mode();
  const sta::SearchPred1 pred(sta);
  const sta::DcalcAPIndex ap_idx = scene->dcalcAnalysisPtIndex(min_max);
  const sta::Pvt* pvt
      = scene->sdc() ? scene->sdc()->operatingConditions(min_max) : nullptr;
  const sta::SceneSeq scenes = {const_cast<sta::Scene*>(scene)};

  TemplateCacheBuilder tpl_builder(scene, min_max);
  std::vector<std::vector<TempWireEdge>> in_wires(out.num_vertices);
  std::vector<std::vector<TempCellArc>> in_arcs(out.num_vertices);

  for (int32_t to_idx = 0; to_idx < out.num_vertices; ++to_idx) {
    if (is_seeded_vertex[to_idx]) {
      continue;
    }
    sta::Vertex* to_v = vertex_to_sta[to_idx];
    if (!pred.searchTo(to_v, mode)) {
      continue;
    }
    sta::VertexInEdgeIterator eiter(to_v, graph);
    while (eiter.hasNext()) {
      sta::Edge* edge = eiter.next();
      if (!pred.searchThru(edge, mode)) {
        continue;
      }
      sta::Vertex* from_v = edge->from(graph);
      if (!pred.searchFrom(from_v, mode)) {
        continue;
      }
      const auto from_it = vertex_to_idx.find(from_v);
      if (from_it == vertex_to_idx.end()) {
        continue;
      }
      const int32_t from_idx = from_it->second;
      // Enforce strict DAG level ordering so level-parallel sweeps are
      // race-free even if a combinational loop exists in the raw graph.
      if (vertex_level[from_idx] >= vertex_level[to_idx]) {
        continue;
      }
      if (edge->isWire()) {
        const float raw_r = sta::delayAsFloat(
            graph->wireArcDelay(edge, sta::RiseFall::rise(), ap_idx));
        const float raw_f = sta::delayAsFloat(
            graph->wireArcDelay(edge, sta::RiseFall::fall(), ap_idx));
        const float wd_r = (std::abs(raw_r) < kPdValidThreshold) ? raw_r : 0.0f;
        const float wd_f = (std::abs(raw_f) < kPdValidThreshold) ? raw_f : 0.0f;
        const float drv_sr = sta::delayAsFloat(
            sta->slew(from_v, sta::RiseFallBoth::rise(), scenes, min_max));
        const float drv_sf = sta::delayAsFloat(
            sta->slew(from_v, sta::RiseFallBoth::fall(), scenes, min_max));
        const float ld_sr = sta::delayAsFloat(
            sta->slew(to_v, sta::RiseFallBoth::rise(), scenes, min_max));
        const float ld_sf = sta::delayAsFloat(
            sta->slew(to_v, sta::RiseFallBoth::fall(), scenes, min_max));
        in_wires[to_idx].push_back(TempWireEdge{
            .from_v = from_idx,
            .to_v = to_idx,
            .delay_r = wd_r,
            .delay_f = wd_f,
            .slew_r = computeWireRssSlew(drv_sr, ld_sr),
            .slew_f = computeWireRssSlew(drv_sf, ld_sf),
        });
        continue;
      }
      extractCellArcsForEdge(sta,
                             graph,
                             edge,
                             from_v,
                             to_v,
                             from_idx,
                             to_idx,
                             scene,
                             mode,
                             ap_idx,
                             pvt,
                             scenes,
                             min_max,
                             drvr_pin_to_net,
                             sizable_cands,
                             tpl_builder,
                             out,
                             in_arcs[to_idx]);
    }
  }

  packWireCsrs(in_wires, out);
  packArcAndInstanceCsrs(in_arcs, inst_sinks, inst_drvs, out);
  out.templates = tpl_builder.release();
}

float findMinClockPeriod(const sta::Scene* scene)
{
  float min_period = kPdTimerInf;
  if (scene->sdc() != nullptr) {
    for (const sta::Clock* clk : scene->sdc()->clocks()) {
      if (clk != nullptr && clk->period() > 0.0f) {
        min_period = std::min(min_period, clk->period());
      }
    }
  }
  return (min_period < kPdValidThreshold) ? min_period : 1.0e-9f;
}

}  // namespace

PrimalDualBuildResult buildPrimalDualGraph(Resizer& resizer,
                                           const sta::Scene* scene)
{
  PrimalDualBuildResult result;
  sta::dbSta* sta = resizer.sta();
  sta::dbNetwork* db_network = resizer.dbNetwork();
  if (sta == nullptr || db_network == nullptr) {
    return result;
  }
  sta->updateTiming(false);
  sta->findRequireds();

  const sta::Scene* eff_scene = (scene != nullptr) ? scene : sta->cmdScene();
  if (eff_scene == nullptr) {
    return result;
  }
  const sta::MinMax* min_max = sta::MinMax::max();
  result.graph.clock_period_sec = findMinClockPeriod(eff_scene);

  std::unordered_map<const sta::Instance*, int32_t> inst_to_sidx;
  collectSizableInstances(
      resizer, sta, db_network, eff_scene->mode(), result, inst_to_sidx);

  std::vector<sta::Vertex*> vertex_to_sta;
  std::unordered_map<const sta::Vertex*, int32_t> vertex_to_idx;
  std::vector<int32_t> vertex_level;
  std::vector<uint8_t> is_seeded_vertex;
  extractVerticesAndSeeds(sta,
                          eff_scene,
                          min_max,
                          inst_to_sidx,
                          result.sizable_cands,
                          result.graph,
                          vertex_to_sta,
                          vertex_to_idx,
                          vertex_level,
                          is_seeded_vertex);

  std::unordered_map<const sta::Pin*, int32_t> drvr_pin_to_net;
  std::vector<std::vector<std::pair<int32_t, int32_t>>> inst_sinks(
      result.graph.num_sizable);
  std::vector<std::vector<int32_t>> inst_drvs(result.graph.num_sizable);
  extractNetsAndDriverChecks(sta,
                             eff_scene,
                             min_max,
                             vertex_to_sta,
                             vertex_to_idx,
                             result.sizable_cands,
                             result.graph,
                             drvr_pin_to_net,
                             inst_sinks,
                             inst_drvs);

  buildEdgesAndTransposedCsrs(sta,
                              eff_scene,
                              min_max,
                              vertex_to_sta,
                              vertex_to_idx,
                              vertex_level,
                              drvr_pin_to_net,
                              is_seeded_vertex,
                              result.sizable_cands,
                              inst_sinks,
                              inst_drvs,
                              result.graph);

  return result;
}

}  // namespace rsz
