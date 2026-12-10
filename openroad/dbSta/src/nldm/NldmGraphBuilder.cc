// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "NldmTemplateTable.hh"
#include "db_sta/dbSta.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/Path.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/SearchPred.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace sta {

namespace {

bool isSlewAxisVar(const TableAxisVariable var)
{
  return var == TableAxisVariable::input_net_transition
         || var == TableAxisVariable::input_transition_time
         || var == TableAxisVariable::related_pin_transition;
}

bool isCapAxisVar(const TableAxisVariable var)
{
  return var == TableAxisVariable::total_output_net_capacitance
         || var == TableAxisVariable::equal_or_opposite_output_net_capacitance;
}

// Compute the exact PVT scale factor applied by a TableModel by probing the
// first non-zero grid entry (scanning from the high corner downward).
float extractTableScale(const TableModel* model,
                        const LibertyCell* cell,
                        const Pvt* pvt)
{
  if (model == nullptr || cell == nullptr) {
    return 1.0f;
  }
  const TablePtr& table = model->table();
  if (!table) {
    return 1.0f;
  }
  const int order = table->order();
  if (order == 0) {
    const float raw = table->value(0, 0, 0);
    if (std::abs(raw) <= 1.0e-30f) {
      return 1.0f;
    }
    return model->findValue(cell, pvt, 0.0f, 0.0f, 0.0f) / raw;
  }
  if (order == 1) {
    const TableAxis* ax1 = table->axis1();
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
    const TableAxis* ax1 = table->axis1();
    const TableAxis* ax2 = table->axis2();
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
  std::vector<float> values;  // row-major [slew_idx * n_cap + cap_idx]
};

// Extract a 0D, 1D, or 2D TableModel into normalized (slew, cap) axes.
bool extractNormalizedTable(const TableModel* model,
                            const LibertyCell* cell,
                            const Pvt* pvt,
                            NormalizedTable& out)
{
  if (model == nullptr || !model->table()) {
    return false;
  }
  const Table& table = *model->table();
  const int order = table.order();
  const float scale = extractTableScale(model, cell, pvt);

  if (order == 0) {
    out.slew_axis = {0.0f};
    out.cap_axis = {0.0f};
    out.values = {table.value(0, 0, 0) * scale};
    return true;
  }

  if (order == 1) {
    const TableAxis* ax1 = table.axis1();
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
    const TableAxis* ax1 = table.axis1();
    const TableAxis* ax2 = table.axis2();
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

// Merge two monotonically ordered axes without losing dimensionality when one
// table is 0D/1D and the other is 2D.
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
  std::sort(combined.begin(), combined.end());
  std::vector<float> merged;
  merged.reserve(combined.size());
  for (const float v : combined) {
    if (merged.empty() || std::abs(v - merged.back()) > 1.0e-30f) {
      merged.push_back(v);
    }
  }
  return merged;
}

// Bilinearly resample src onto a target (slew_axis, cap_axis) grid when delay
// and slew tables on the same arc have different axes.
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

// Deduplicates Liberty NLDM lookup tables keyed by TimingArc*.
// Each TimingArc belongs to a specific (LibertyCell, TimingArcSet, from_rf,
// to_rf), so keying by TimingArc* shares tables across all instances of a cell
// while preserving distinct conditional ("when") timing arc sets.
class TemplateCacheBuilder
{
 public:
  TemplateCacheBuilder(const Scene* scene, const MinMax* min_max)
      : scene_(scene), min_max_(min_max)
  {
    data_.slew_axis_off.push_back(0);
    data_.cap_axis_off.push_back(0);
    data_.table_off.push_back(0);
  }

  int32_t getOrInsert(const TimingArc* arc, const Pvt* pvt)
  {
    if (arc == nullptr) {
      return -1;
    }
    const auto it = map_.find(arc);
    if (it != map_.end()) {
      return it->second;
    }

    LibertyPort* from_port = arc->from();
    LibertyCell* base_cell = from_port ? from_port->libertyCell() : nullptr;
    LibertyCell* scene_cell
        = base_cell ? base_cell->sceneCell(scene_, min_max_) : nullptr;
    const LibertyCell* cell = scene_cell ? scene_cell : base_cell;
    const GateTableModel* gate_model
        = cell ? arc->gateTableModel(scene_, min_max_) : nullptr;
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

    std::vector<float> merged_slew;
    std::vector<float> merged_cap;
    if (!has_delay) {
      merged_slew = slew_tbl.slew_axis;
      merged_cap = slew_tbl.cap_axis;
      delay_tbl.values.assign(slew_tbl.values.size(), 0.0f);
    } else if (!has_slew) {
      merged_slew = delay_tbl.slew_axis;
      merged_cap = delay_tbl.cap_axis;
      slew_tbl.values.assign(delay_tbl.values.size(), 0.0f);
    } else {
      merged_slew = mergeAxis(delay_tbl.slew_axis, slew_tbl.slew_axis);
      merged_cap = mergeAxis(delay_tbl.cap_axis, slew_tbl.cap_axis);
      if (delay_tbl.slew_axis != merged_slew
          || delay_tbl.cap_axis != merged_cap) {
        delay_tbl.values = resampleTable(delay_tbl, merged_slew, merged_cap);
      }
      if (slew_tbl.slew_axis != merged_slew
          || slew_tbl.cap_axis != merged_cap) {
        slew_tbl.values = resampleTable(slew_tbl, merged_slew, merged_cap);
      }
    }

    const int32_t id = data_.num_templates++;
    data_.n_slew.push_back(static_cast<int32_t>(merged_slew.size()));
    data_.n_cap.push_back(static_cast<int32_t>(merged_cap.size()));
    data_.slew_axes.insert(
        data_.slew_axes.end(), merged_slew.begin(), merged_slew.end());
    data_.cap_axes.insert(
        data_.cap_axes.end(), merged_cap.begin(), merged_cap.end());
    data_.delay_tables.insert(data_.delay_tables.end(),
                              delay_tbl.values.begin(),
                              delay_tbl.values.end());
    data_.slew_tables.insert(data_.slew_tables.end(),
                             slew_tbl.values.begin(),
                             slew_tbl.values.end());
    data_.slew_axis_off.push_back(static_cast<int32_t>(data_.slew_axes.size()));
    data_.cap_axis_off.push_back(static_cast<int32_t>(data_.cap_axes.size()));
    data_.table_off.push_back(static_cast<int32_t>(data_.delay_tables.size()));

    map_.try_emplace(arc, id);
    return id;
  }

  NldmTemplateHostData take() { return std::move(data_); }

 private:
  const Scene* scene_;
  const MinMax* min_max_;
  NldmTemplateHostData data_;
  std::unordered_map<const TimingArc*, int32_t> map_;
};

bool isSupportedCellRole(const TimingRole* role)
{
  return role == TimingRole::combinational() || role == TimingRole::regClkToQ()
         || role == TimingRole::tristateEnable()
         || role == TimingRole::latchEnToQ();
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
  int32_t tpl_id;
  uint8_t from_rf;
  uint8_t to_rf;
  float fixed_delay;
  float fixed_slew;
};

void assignVerticesAndLevels(
    dbSta* sta,
    Graph* graph,
    LevelizedGraphHostData& out,
    std::vector<Vertex*>& vertex_to_sta,
    std::unordered_map<const Vertex*, int32_t>& vertex_to_idx)
{
  const Network* network = sta->network();
  int max_level = 0;

  VertexIterator vit(graph);
  while (vit.hasNext()) {
    Vertex* v = vit.next();
    const int32_t idx = static_cast<int32_t>(vertex_to_sta.size());
    vertex_to_idx.try_emplace(v, idx);
    vertex_to_sta.push_back(v);
    const Pin* pin = v->pin();
    if (pin != nullptr) {
      // Prefer driver vertex when a bidirect pin has two vertices.
      if (v->isDriver(network)
          || out.pin_to_vertex.find(pin) == out.pin_to_vertex.end()) {
        out.pin_to_vertex[pin] = idx;
      }
    }
    max_level = std::max(max_level, static_cast<int>(v->level()));
  }

  out.num_vertices = static_cast<int>(vertex_to_sta.size());
  if (out.num_vertices == 0) {
    out.num_levels = 0;
    out.level_vertex_off = {0};
    return;
  }

  // OpenSTA Levelize spaces levels by level_space_ (10); compact non-empty
  // buckets so levelized sweeps avoid empty launches while preserving strict
  // topological ordering.
  std::vector<std::vector<int32_t>> level_buckets(max_level + 1);
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    level_buckets[static_cast<int>(vertex_to_sta[idx]->level())].push_back(idx);
  }
  out.level_vertex_off.push_back(0);
  out.level_vertices.reserve(out.num_vertices);
  for (const auto& bucket : level_buckets) {
    if (bucket.empty()) {
      continue;
    }
    out.level_vertices.insert(
        out.level_vertices.end(), bucket.begin(), bucket.end());
    out.level_vertex_off.push_back(
        static_cast<int32_t>(out.level_vertices.size()));
  }
  out.num_levels = static_cast<int>(out.level_vertex_off.size()) - 1;
}

void extractVertexPinCaps(const Network* network,
                          const Scene* scene,
                          const MinMax* min_max,
                          const std::vector<Vertex*>& vertex_to_sta,
                          LevelizedGraphHostData& out)
{
  const Sdc* sdc = scene->sdc();
  out.vertex_pin_cap_r.assign(out.num_vertices, 0.0f);
  out.vertex_pin_cap_f.assign(out.num_vertices, 0.0f);

  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    const Vertex* v = vertex_to_sta[idx];
    const Pin* pin = v->pin();
    if (pin == nullptr || !v->isLoad(network)) {
      continue;
    }
    if (network->isTopLevelPort(pin)) {
      const Port* port = network->port(pin);
      if (port != nullptr && sdc != nullptr) {
        out.vertex_pin_cap_r[idx]
            = sdc->portExtCap(port, RiseFall::rise(), min_max);
        out.vertex_pin_cap_f[idx]
            = sdc->portExtCap(port, RiseFall::fall(), min_max);
      }
    } else {
      const LibertyPort* lport = network->libertyPort(pin);
      if (lport != nullptr && lport->direction()->isAnyInput()) {
        const LibertyPort* sport = lport->scenePort(scene, min_max);
        const LibertyPort* cap_port = sport ? sport : lport;
        out.vertex_pin_cap_r[idx]
            = cap_port->capacitance(RiseFall::rise(), min_max);
        out.vertex_pin_cap_f[idx]
            = cap_port->capacitance(RiseFall::fall(), min_max);
      }
    }
  }
}

void buildNetsAndPinCaps(
    dbSta* sta,
    const Scene* scene,
    const MinMax* min_max,
    const std::vector<Vertex*>& vertex_to_sta,
    const std::unordered_map<const Vertex*, int32_t>& vertex_to_idx,
    LevelizedGraphHostData& out,
    std::unordered_map<const Pin*, int32_t>& drvr_pin_to_net)
{
  const Network* network = sta->network();
  const GraphDelayCalc* dcalc = sta->graphDelayCalc();
  extractVertexPinCaps(network, scene, min_max, vertex_to_sta, out);

  // Group load vertices by driver vertex via OpenSTA wire edges.
  std::vector<std::vector<int32_t>> net_sinks;
  Graph* graph = sta->graph();
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    Vertex* v = vertex_to_sta[idx];
    const Pin* drvr_pin = v->pin();
    if (drvr_pin == nullptr || !v->isDriver(network)) {
      continue;
    }

    std::vector<int32_t> sinks;
    VertexOutEdgeIterator eiter(v, graph);
    while (eiter.hasNext()) {
      const Edge* edge = eiter.next();
      if (!edge->isWire()) {
        continue;
      }
      const auto to_it = vertex_to_idx.find(edge->to(graph));
      if (to_it != vertex_to_idx.end()) {
        sinks.push_back(to_it->second);
      }
    }

    const int32_t net_id = static_cast<int32_t>(net_sinks.size());
    drvr_pin_to_net[drvr_pin] = net_id;

    float sta_pin_cap_r = 0.0f;
    float sta_wire_cap_r = 0.0f;
    float sta_pin_cap_f = 0.0f;
    float sta_wire_cap_f = 0.0f;
    dcalc->loadCap(drvr_pin,
                   RiseFall::rise(),
                   scene,
                   min_max,
                   sta_pin_cap_r,
                   sta_wire_cap_r);
    dcalc->loadCap(drvr_pin,
                   RiseFall::fall(),
                   scene,
                   min_max,
                   sta_pin_cap_f,
                   sta_wire_cap_f);

    // Fold any residual pin-cap difference (e.g., set_load -pin_load or
    // unmodeled load pins) into wire_cap so total net load matches OpenSTA.
    float sum_sink_r = 0.0f;
    float sum_sink_f = 0.0f;
    for (const int32_t sv : sinks) {
      sum_sink_r += out.vertex_pin_cap_r[sv];
      sum_sink_f += out.vertex_pin_cap_f[sv];
    }
    const float total_r = sta_pin_cap_r + sta_wire_cap_r;
    const float total_f = sta_pin_cap_f + sta_wire_cap_f;
    out.net_wire_cap_r.push_back(std::max(0.0f, total_r - sum_sink_r));
    out.net_wire_cap_f.push_back(std::max(0.0f, total_f - sum_sink_f));
    net_sinks.push_back(std::move(sinks));
  }

  out.num_nets = static_cast<int>(net_sinks.size());
  out.net_sink_off.reserve(out.num_nets + 1);
  out.net_sink_off.push_back(0);
  for (int n = 0; n < out.num_nets; ++n) {
    out.net_sink_vertex.insert(
        out.net_sink_vertex.end(), net_sinks[n].begin(), net_sinks[n].end());
    out.net_sink_off.push_back(
        static_cast<int32_t>(out.net_sink_vertex.size()));
  }
}

float readClockArrival(const dbSta* sta,
                       const Search* search,
                       const Scene* scene,
                       const MinMax* min_max,
                       Vertex* v,
                       const RiseFall* rf)
{
  float best = -kTimerInf;
  VertexPathIterator path_iter(v, scene, min_max, rf, sta);
  while (path_iter.hasNext()) {
    const Path* path = path_iter.next();
    if (!path->isClock(sta)) {
      continue;
    }
    const float val = delayAsFloat(search->clkPathArrival(path));
    if (std::abs(val) < kTimerValidThreshold && val > best) {
      best = val;
    }
  }
  return best;
}

float readClockSlew(GraphDelayCalc* dcalc,
                    const Scene* scene,
                    const MinMax* min_max,
                    Vertex* v,
                    const RiseFall* rf)
{
  const float val = delayAsFloat(
      dcalc->edgeFromSlew(v, rf, TimingRole::regClkToQ(), scene, min_max));
  return (std::abs(val) < kTimerValidThreshold) ? std::max(0.0f, val) : 0.0f;
}

void seedBoundaryTiming(
    dbSta* sta,
    const Scene* scene,
    const MinMax* min_max,
    const std::vector<Vertex*>& vertex_to_sta,
    const std::unordered_map<const Vertex*, int32_t>& vertex_to_idx,
    LevelizedGraphHostData& out,
    std::vector<uint8_t>& is_seeded_vertex)
{
  const Network* network = sta->network();
  const Mode* mode = scene->mode();
  const Search* search = sta->search();
  GraphDelayCalc* dcalc = sta->graphDelayCalc();
  const SceneSeq scenes = {const_cast<Scene*>(scene)};

  out.seed_at_r.assign(out.num_vertices, -kTimerInf);
  out.seed_at_f.assign(out.num_vertices, -kTimerInf);
  out.seed_slew_r.assign(out.num_vertices, 0.0f);
  out.seed_slew_f.assign(out.num_vertices, 0.0f);
  out.seed_rat_r.assign(out.num_vertices, kTimerInf);
  out.seed_rat_f.assign(out.num_vertices, kTimerInf);
  is_seeded_vertex.assign(out.num_vertices, 0);

  auto readArrival = [&](Vertex* v, const RiseFallBoth* rfb) -> float {
    const float val = delayAsFloat(sta->arrival(v, rfb, scenes, min_max));
    return (std::abs(val) < kTimerValidThreshold) ? val : -kTimerInf;
  };
  auto readSlew = [&](Vertex* v, const RiseFallBoth* rfb) -> float {
    const float val = delayAsFloat(sta->slew(v, rfb, scenes, min_max));
    return (std::abs(val) < kTimerValidThreshold) ? std::max(0.0f, val) : 0.0f;
  };
  auto readRequired = [&](Vertex* v, const RiseFallBoth* rfb) -> float {
    const float val = delayAsFloat(sta->required(v, rfb, scenes, min_max));
    return (std::abs(val) < kTimerValidThreshold) ? val : kTimerInf;
  };

  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    Vertex* v = vertex_to_sta[idx];
    const Pin* pin = v->pin();
    const bool is_clk
        = (pin != nullptr && sta->isClock(pin, mode)) || v->isRegClk();
    const bool is_root = !v->hasFanin() || v->isRoot()
                         || (pin != nullptr && network->isTopLevelPort(pin)
                             && v->isDriver(network));
    if (!is_clk && !is_root) {
      continue;
    }
    const float ar = is_clk
                         ? readClockArrival(
                               sta, search, scene, min_max, v, RiseFall::rise())
                         : readArrival(v, RiseFallBoth::rise());
    const float af = is_clk
                         ? readClockArrival(
                               sta, search, scene, min_max, v, RiseFall::fall())
                         : readArrival(v, RiseFallBoth::fall());
    if (ar > -kTimerValidThreshold || af > -kTimerValidThreshold) {
      out.seed_at_r[idx] = ar;
      out.seed_at_f[idx] = af;
      out.seed_slew_r[idx]
          = is_clk ? readClockSlew(dcalc, scene, min_max, v, RiseFall::rise())
                   : readSlew(v, RiseFallBoth::rise());
      out.seed_slew_f[idx]
          = is_clk ? readClockSlew(dcalc, scene, min_max, v, RiseFall::fall())
                   : readSlew(v, RiseFallBoth::fall());
      is_seeded_vertex[idx] = 1;
    }
  }

  const VertexSet& endpoints = sta->endpoints();
  out.endpoint_vertices.reserve(endpoints.size());
  for (Vertex* ep : endpoints) {
    const auto it = vertex_to_idx.find(ep);
    if (it == vertex_to_idx.end()) {
      continue;
    }
    const int32_t idx = it->second;
    const float rr = readRequired(ep, RiseFallBoth::rise());
    const float rf = readRequired(ep, RiseFallBoth::fall());
    if (rr < kTimerValidThreshold || rf < kTimerValidThreshold) {
      out.seed_rat_r[idx] = std::min(out.seed_rat_r[idx], rr);
      out.seed_rat_f[idx] = std::min(out.seed_rat_f[idx], rf);
      out.endpoint_vertices.push_back(idx);
    }
  }
  std::sort(out.endpoint_vertices.begin(), out.endpoint_vertices.end());
}

void packEdgeCsrs(const std::vector<std::vector<TempWireEdge>>& in_wires,
                  const std::vector<std::vector<TempWireEdge>>& out_wires,
                  const std::vector<std::vector<TempCellArc>>& in_arcs,
                  LevelizedGraphHostData& out)
{
  out.v_in_wire_off.reserve(out.num_vertices + 1);
  out.v_in_wire_off.push_back(0);
  out.v_out_wire_off.reserve(out.num_vertices + 1);
  out.v_out_wire_off.push_back(0);
  for (int32_t v = 0; v < out.num_vertices; ++v) {
    for (const TempWireEdge& we : in_wires[v]) {
      out.wire_from_vertex.push_back(we.from_v);
      out.wire_delay_r.push_back(we.delay_r);
      out.wire_delay_f.push_back(we.delay_f);
      out.wire_slew_r.push_back(we.slew_r);
      out.wire_slew_f.push_back(we.slew_f);
    }
    out.v_in_wire_off.push_back(
        static_cast<int32_t>(out.wire_from_vertex.size()));

    for (const TempWireEdge& we : out_wires[v]) {
      out.out_wire_to_vertex.push_back(we.to_v);
      out.out_wire_delay_r.push_back(we.delay_r);
      out.out_wire_delay_f.push_back(we.delay_f);
    }
    out.v_out_wire_off.push_back(
        static_cast<int32_t>(out.out_wire_to_vertex.size()));
  }

  struct OutArcRef
  {
    int32_t to_v;
    int32_t fwd_idx;
    uint8_t from_rf;
    uint8_t to_rf;
  };
  std::vector<std::vector<OutArcRef>> out_arcs(out.num_vertices);
  out.v_in_arc_off.reserve(out.num_vertices + 1);
  out.v_in_arc_off.push_back(0);
  for (int32_t v = 0; v < out.num_vertices; ++v) {
    for (const TempCellArc& a : in_arcs[v]) {
      const int32_t fwd_idx = static_cast<int32_t>(out.arc_from_vertex.size());
      out.arc_from_vertex.push_back(a.from_v);
      out.arc_out_net.push_back(a.out_net);
      out.arc_tpl_id.push_back(a.tpl_id);
      out.arc_from_rf.push_back(a.from_rf);
      out.arc_to_rf.push_back(a.to_rf);
      out.arc_fixed_delay.push_back(a.fixed_delay);
      out.arc_fixed_slew.push_back(a.fixed_slew);
      out_arcs[a.from_v].push_back(
          OutArcRef{a.to_v, fwd_idx, a.from_rf, a.to_rf});
    }
    out.v_in_arc_off.push_back(
        static_cast<int32_t>(out.arc_from_vertex.size()));
  }

  out.v_out_arc_off.reserve(out.num_vertices + 1);
  out.v_out_arc_off.push_back(0);
  for (int32_t v = 0; v < out.num_vertices; ++v) {
    for (const OutArcRef& r : out_arcs[v]) {
      out.out_arc_to_vertex.push_back(r.to_v);
      out.out_arc_fwd_idx.push_back(r.fwd_idx);
      out.out_arc_from_rf.push_back(r.from_rf);
      out.out_arc_to_rf.push_back(r.to_rf);
    }
    out.v_out_arc_off.push_back(
        static_cast<int32_t>(out.out_arc_to_vertex.size()));
  }
}

float computeWireRssSlew(const float drv_slew, const float ld_slew)
{
  if (std::abs(ld_slew) >= kTimerValidThreshold
      || std::abs(drv_slew) >= kTimerValidThreshold || ld_slew <= drv_slew) {
    return 0.0f;
  }
  const double diff = static_cast<double>(ld_slew) - drv_slew;
  const double sum = static_cast<double>(ld_slew) + drv_slew;
  return static_cast<float>(std::sqrt(std::max(0.0, diff * sum)));
}

TempWireEdge extractWireEdge(dbSta* sta,
                             Graph* graph,
                             const Edge* edge,
                             Vertex* from_v,
                             Vertex* to_v,
                             const int32_t from_idx,
                             const int32_t to_idx,
                             const DcalcAPIndex ap_idx,
                             const SceneSeq& scenes,
                             const MinMax* min_max)
{
  const float raw_r
      = delayAsFloat(graph->wireArcDelay(edge, RiseFall::rise(), ap_idx));
  const float raw_f
      = delayAsFloat(graph->wireArcDelay(edge, RiseFall::fall(), ap_idx));
  const float wd_r = (std::abs(raw_r) < kTimerValidThreshold) ? raw_r : 0.0f;
  const float wd_f = (std::abs(raw_f) < kTimerValidThreshold) ? raw_f : 0.0f;
  const float drv_sr
      = delayAsFloat(sta->slew(from_v, RiseFallBoth::rise(), scenes, min_max));
  const float drv_sf
      = delayAsFloat(sta->slew(from_v, RiseFallBoth::fall(), scenes, min_max));
  const float ld_sr
      = delayAsFloat(sta->slew(to_v, RiseFallBoth::rise(), scenes, min_max));
  const float ld_sf
      = delayAsFloat(sta->slew(to_v, RiseFallBoth::fall(), scenes, min_max));
  return TempWireEdge{from_idx,
                      to_idx,
                      wd_r,
                      wd_f,
                      computeWireRssSlew(drv_sr, ld_sr),
                      computeWireRssSlew(drv_sf, ld_sf)};
}

void extractCellArcsForEdge(
    dbSta* sta,
    Graph* graph,
    const Edge* edge,
    Vertex* from_v,
    Vertex* to_v,
    const int32_t from_idx,
    const int32_t to_idx,
    const Scene* scene,
    const Mode* mode,
    const DcalcAPIndex ap_idx,
    const Pvt* pvt,
    const SceneSeq& scenes,
    const MinMax* min_max,
    const std::unordered_map<const Pin*, int32_t>& drvr_pin_to_net,
    TemplateCacheBuilder& tpl_builder,
    std::vector<TempCellArc>& to_arcs)
{
  if (!isSupportedCellRole(edge->role())) {
    return;
  }
  const TimingArcSet* arc_set = edge->timingArcSet();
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

  for (const TimingArc* arc : arc_set->arcs()) {
    if (!searchThru(edge, arc, mode)) {
      continue;
    }
    const RiseFall* from_rf = arc->fromEdge()->asRiseFall();
    const RiseFall* to_rf = arc->toEdge()->asRiseFall();
    if (from_rf == nullptr || to_rf == nullptr) {
      continue;
    }
    // Preserve both SDF (graph) and SDC (set_annotated_delay) overrides
    // instead of recomputing from Liberty LUTs.
    bool annotated = graph->arcDelayAnnotated(edge, arc, ap_idx);
    if (!annotated && edge->delayAnnotated() && scene->sdc() != nullptr) {
      float sdc_delay = 0.0f;
      bool exists = false;
      scene->sdc()->annotatedDelay(
          from_v->pin(), to_v->pin(), arc, min_max, sdc_delay, exists);
      annotated = exists;
    }
    const int32_t tpl_id = annotated ? -1 : tpl_builder.getOrInsert(arc, pvt);
    float fixed_d = 0.0f;
    float fixed_s = 0.0f;
    if (tpl_id < 0) {
      const float raw_d = delayAsFloat(graph->arcDelay(edge, arc, ap_idx));
      fixed_d = (std::abs(raw_d) < kTimerValidThreshold) ? raw_d : 0.0f;
      const float sv = delayAsFloat(
          sta->slew(to_v, to_rf->asRiseFallBoth(), scenes, min_max));
      fixed_s
          = (std::abs(sv) < kTimerValidThreshold) ? std::max(0.0f, sv) : 0.0f;
    }
    to_arcs.push_back(TempCellArc{from_idx,
                                  to_idx,
                                  out_net,
                                  tpl_id,
                                  static_cast<uint8_t>(from_rf->index()),
                                  static_cast<uint8_t>(to_rf->index()),
                                  fixed_d,
                                  fixed_s});
  }
}

void buildEdgesAndTemplates(
    dbSta* sta,
    const Scene* scene,
    const MinMax* min_max,
    const std::vector<Vertex*>& vertex_to_sta,
    const std::unordered_map<const Vertex*, int32_t>& vertex_to_idx,
    const std::unordered_map<const Pin*, int32_t>& drvr_pin_to_net,
    const std::vector<uint8_t>& is_seeded_vertex,
    LevelizedGraphHostData& out)
{
  Graph* graph = sta->graph();
  const Mode* mode = scene->mode();
  const SearchPred1 pred(sta);
  const DcalcAPIndex ap_idx = scene->dcalcAnalysisPtIndex(min_max);
  const Pvt* pvt
      = scene->sdc() ? scene->sdc()->operatingConditions(min_max) : nullptr;
  const SceneSeq scenes = {const_cast<Scene*>(scene)};

  TemplateCacheBuilder tpl_builder(scene, min_max);
  std::vector<std::vector<TempWireEdge>> in_wires(out.num_vertices);
  std::vector<std::vector<TempWireEdge>> out_wires(out.num_vertices);
  std::vector<std::vector<TempCellArc>> in_arcs(out.num_vertices);

  for (int32_t to_idx = 0; to_idx < out.num_vertices; ++to_idx) {
    if (is_seeded_vertex[to_idx]) {
      continue;
    }
    Vertex* to_v = vertex_to_sta[to_idx];
    if (!pred.searchTo(to_v, mode)) {
      continue;
    }
    VertexInEdgeIterator eiter(to_v, graph);
    while (eiter.hasNext()) {
      Edge* edge = eiter.next();
      if (!pred.searchThru(edge, mode)) {
        continue;
      }
      Vertex* from_v = edge->from(graph);
      if (!pred.searchFrom(from_v, mode)) {
        continue;
      }
      const auto from_it = vertex_to_idx.find(from_v);
      if (from_it == vertex_to_idx.end() || from_v->level() >= to_v->level()) {
        continue;
      }
      const int32_t from_idx = from_it->second;

      if (edge->isWire()) {
        const TempWireEdge we = extractWireEdge(sta,
                                                graph,
                                                edge,
                                                from_v,
                                                to_v,
                                                from_idx,
                                                to_idx,
                                                ap_idx,
                                                scenes,
                                                min_max);
        in_wires[to_idx].push_back(we);
        out_wires[from_idx].push_back(we);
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
                             tpl_builder,
                             in_arcs[to_idx]);
    }
  }

  packEdgeCsrs(in_wires, out_wires, in_arcs, out);
  out.templates = tpl_builder.take();
}

}  // namespace

LevelizedGraphHostData buildLevelizedNldmGraph(dbSta* sta,
                                               const Scene* scene,
                                               const MinMax* min_max)
{
  LevelizedGraphHostData out;
  if (sta == nullptr) {
    return out;
  }
  if (scene == nullptr) {
    scene = sta->cmdScene();
  }
  if (min_max == nullptr) {
    min_max = MinMax::max();
  }
  if (min_max != MinMax::max()) {
    throw std::invalid_argument(
        "LevelizedNldmTimer currently supports only MinMax::max() (setup/late) "
        "timing");
  }
  if (scene == nullptr) {
    return out;
  }

  Graph* graph = sta->ensureGraph();
  if (graph == nullptr) {
    return out;
  }
  sta->ensureLevelized();
  sta->updateTiming(false);

  std::vector<Vertex*> vertex_to_sta;
  std::unordered_map<const Vertex*, int32_t> vertex_to_idx;
  assignVerticesAndLevels(sta, graph, out, vertex_to_sta, vertex_to_idx);

  std::unordered_map<const Pin*, int32_t> drvr_pin_to_net;
  buildNetsAndPinCaps(
      sta, scene, min_max, vertex_to_sta, vertex_to_idx, out, drvr_pin_to_net);

  std::vector<uint8_t> is_seeded_vertex;
  seedBoundaryTiming(
      sta, scene, min_max, vertex_to_sta, vertex_to_idx, out, is_seeded_vertex);

  buildEdgesAndTemplates(sta,
                         scene,
                         min_max,
                         vertex_to_sta,
                         vertex_to_idx,
                         drvr_pin_to_net,
                         is_seeded_vertex,
                         out);
  return out;
}

}  // namespace sta
