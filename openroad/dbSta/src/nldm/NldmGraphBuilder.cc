// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "NldmTemplateTable.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/Parasitics.hh"
#include "sta/Path.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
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

// Compute the exact PVT scale factor applied by a TableModel by comparing
// scaled vs raw lookup at a non-zero grid point.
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
  const float a1 = (table->axis1() && table->axis1()->size() > 0)
                       ? table->axis1()->axisValue(table->axis1()->size() - 1)
                       : 0.0f;
  const float a2 = (table->axis2() && table->axis2()->size() > 0)
                       ? table->axis2()->axisValue(table->axis2()->size() - 1)
                       : 0.0f;
  const float raw = table->findValue(a1, a2, 0.0f);
  if (std::abs(raw) <= 1.0e-30f) {
    return 1.0f;
  }
  const float scaled = model->findValue(cell, pvt, a1, a2, 0.0f);
  return scaled / raw;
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
      out.slew_axis.assign(ax1->values().begin(), ax1->values().end());
      out.cap_axis = {0.0f};
      out.values.resize(n1);
      for (size_t i = 0; i < n1; ++i) {
        out.values[i] = table.value(i) * scale;
      }
      return true;
    }
    if (isCapAxisVar(ax1->variable())) {
      out.slew_axis = {0.0f};
      out.cap_axis.assign(ax1->values().begin(), ax1->values().end());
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
      out.slew_axis.assign(ax1->values().begin(), ax1->values().end());
      out.cap_axis.assign(ax2->values().begin(), ax2->values().end());
      out.values.resize(n1 * n2);
      for (size_t i = 0; i < n1; ++i) {
        for (size_t j = 0; j < n2; ++j) {
          out.values[i * n2 + j] = table.value(i, j) * scale;
        }
      }
    } else {
      out.slew_axis.assign(ax2->values().begin(), ax2->values().end());
      out.cap_axis.assign(ax1->values().begin(), ax1->values().end());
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

struct TemplateKey
{
  const LibertyCell* cell;
  const LibertyPort* from_port;
  const LibertyPort* to_port;
  uint8_t from_rf;
  uint8_t to_rf;

  bool operator==(const TemplateKey& other) const = default;
};

struct TemplateKeyHash
{
  size_t operator()(const TemplateKey& k) const
  {
    size_t h = std::hash<const void*>{}(k.cell);
    h ^= std::hash<const void*>{}(k.from_port) + 0x9e3779b9 + (h << 6)
         + (h >> 2);
    h ^= std::hash<const void*>{}(k.to_port) + 0x9e3779b9 + (h << 6) + (h >> 2);
    h ^= (static_cast<size_t>(k.from_rf) << 1) | static_cast<size_t>(k.to_rf);
    return h;
  }
};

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
    const LibertyPort* from_port = arc->from();
    const LibertyPort* to_port = arc->to();
    const LibertyCell* cell = from_port ? from_port->libertyCell() : nullptr;
    const RiseFall* from_rf = arc->fromEdge()->asRiseFall();
    const RiseFall* to_rf = arc->toEdge()->asRiseFall();
    if (cell == nullptr || from_port == nullptr || to_port == nullptr
        || from_rf == nullptr || to_rf == nullptr) {
      return -1;
    }

    const TemplateKey key{cell,
                          from_port,
                          to_port,
                          static_cast<uint8_t>(from_rf->index()),
                          static_cast<uint8_t>(to_rf->index())};
    const auto it = map_.find(key);
    if (it != map_.end()) {
      return it->second;
    }

    const GateTableModel* gate_model = arc->gateTableModel(scene_, min_max_);
    if (gate_model == nullptr) {
      map_.emplace(key, -1);
      return -1;
    }

    NormalizedTable delay_tbl;
    NormalizedTable slew_tbl;
    const bool has_delay = extractNormalizedTable(
        gate_model->delayModel(), cell, pvt, delay_tbl);
    const bool has_slew
        = extractNormalizedTable(gate_model->slewModel(), cell, pvt, slew_tbl);
    if (!has_delay && !has_slew) {
      map_.emplace(key, -1);
      return -1;
    }

    if (!has_delay) {
      delay_tbl.slew_axis = slew_tbl.slew_axis;
      delay_tbl.cap_axis = slew_tbl.cap_axis;
      delay_tbl.values.assign(slew_tbl.values.size(), 0.0f);
    }
    if (!has_slew) {
      slew_tbl.slew_axis = delay_tbl.slew_axis;
      slew_tbl.cap_axis = delay_tbl.cap_axis;
      slew_tbl.values.assign(delay_tbl.values.size(), 0.0f);
    } else if (slew_tbl.slew_axis != delay_tbl.slew_axis
               || slew_tbl.cap_axis != delay_tbl.cap_axis) {
      slew_tbl.values
          = resampleTable(slew_tbl, delay_tbl.slew_axis, delay_tbl.cap_axis);
    }

    const int32_t id = data_.num_templates++;
    data_.n_slew.push_back(static_cast<int32_t>(delay_tbl.slew_axis.size()));
    data_.n_cap.push_back(static_cast<int32_t>(delay_tbl.cap_axis.size()));
    data_.slew_axes.insert(data_.slew_axes.end(),
                           delay_tbl.slew_axis.begin(),
                           delay_tbl.slew_axis.end());
    data_.cap_axes.insert(data_.cap_axes.end(),
                          delay_tbl.cap_axis.begin(),
                          delay_tbl.cap_axis.end());
    data_.delay_tables.insert(data_.delay_tables.end(),
                              delay_tbl.values.begin(),
                              delay_tbl.values.end());
    data_.slew_tables.insert(data_.slew_tables.end(),
                             slew_tbl.values.begin(),
                             slew_tbl.values.end());
    data_.slew_axis_off.push_back(static_cast<int32_t>(data_.slew_axes.size()));
    data_.cap_axis_off.push_back(static_cast<int32_t>(data_.cap_axes.size()));
    data_.table_off.push_back(static_cast<int32_t>(data_.delay_tables.size()));

    map_.emplace(key, id);
    return id;
  }

  NldmTemplateHostData take() { return std::move(data_); }

 private:
  const Scene* scene_;
  const MinMax* min_max_;
  NldmTemplateHostData data_;
  std::unordered_map<TemplateKey, int32_t, TemplateKeyHash> map_;
};

bool isSupportedCellRole(const TimingRole* role)
{
  return role == TimingRole::combinational() || role == TimingRole::regClkToQ()
         || role == TimingRole::tristateEnable()
         || role == TimingRole::latchDtoQ() || role == TimingRole::latchEnToQ();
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
    std::unordered_map<const Vertex*, int32_t>& vertex_to_idx)
{
  const Network* network = sta->network();
  int max_level = 0;

  VertexIterator vit(graph);
  while (vit.hasNext()) {
    Vertex* v = vit.next();
    const int32_t idx = static_cast<int32_t>(out.vertex_to_sta.size());
    vertex_to_idx.emplace(v, idx);
    out.vertex_to_sta.push_back(v);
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

  out.num_vertices = static_cast<int>(out.vertex_to_sta.size());
  out.num_levels = (out.num_vertices > 0) ? (max_level + 1) : 0;

  std::vector<std::vector<int32_t>> level_buckets(out.num_levels);
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    const int lvl = static_cast<int>(out.vertex_to_sta[idx]->level());
    level_buckets[lvl].push_back(idx);
  }
  out.level_vertex_off.reserve(out.num_levels + 1);
  out.level_vertex_off.push_back(0);
  out.level_vertices.reserve(out.num_vertices);
  for (int lvl = 0; lvl < out.num_levels; ++lvl) {
    out.level_vertices.insert(out.level_vertices.end(),
                              level_buckets[lvl].begin(),
                              level_buckets[lvl].end());
    out.level_vertex_off.push_back(
        static_cast<int32_t>(out.level_vertices.size()));
  }
}

void buildNetsAndPinCaps(
    dbSta* sta,
    const Scene* scene,
    const MinMax* min_max,
    const std::unordered_map<const Vertex*, int32_t>& vertex_to_idx,
    LevelizedGraphHostData& out,
    std::unordered_map<const Pin*, int32_t>& drvr_pin_to_net)
{
  const Network* network = sta->network();
  const GraphDelayCalc* dcalc = sta->graphDelayCalc();
  const Sdc* sdc = scene->sdc();

  out.vertex_pin_cap_r.assign(out.num_vertices, 0.0f);
  out.vertex_pin_cap_f.assign(out.num_vertices, 0.0f);

  // Per-load-pin capacitance (liberty input cap or top-level output port load).
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    const Pin* pin = out.vertex_to_sta[idx]->pin();
    if (pin == nullptr) {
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
        out.vertex_pin_cap_r[idx]
            = lport->capacitance(RiseFall::rise(), min_max);
        out.vertex_pin_cap_f[idx]
            = lport->capacitance(RiseFall::fall(), min_max);
      }
    }
  }

  // Group load vertices by driver vertex via OpenSTA wire edges.
  std::vector<std::vector<int32_t>> net_sinks;
  Graph* graph = sta->graph();
  for (int32_t idx = 0; idx < out.num_vertices; ++idx) {
    Vertex* v = const_cast<Vertex*>(out.vertex_to_sta[idx]);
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

void seedBoundaryTiming(
    dbSta* sta,
    const Scene* scene,
    const MinMax* min_max,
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
  // For clock pins, use Search::clkPathArrival so ideal clocks respect edge
  // time + latency instead of physical clock-tree buffer delay, while
  // propagated clocks include the full clock network delay.
  auto readClockArrival = [&](Vertex* v, const RiseFall* rf) -> float {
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
    Vertex* v = const_cast<Vertex*>(out.vertex_to_sta[idx]);
    const Pin* pin = v->pin();
    const bool is_clk
        = (pin != nullptr && sta->isClock(pin, mode)) || v->isRegClk();
    const bool is_root = !v->hasFanin() || v->isRoot()
                         || (pin != nullptr && network->isTopLevelPort(pin)
                             && v->isDriver(network));
    if (is_clk || is_root) {
      const float ar = is_clk ? readClockArrival(v, RiseFall::rise())
                              : readArrival(v, RiseFallBoth::rise());
      const float af = is_clk ? readClockArrival(v, RiseFall::fall())
                              : readArrival(v, RiseFallBoth::fall());
      const float sr = is_clk ? std::max(0.0f,
                                         delayAsFloat(dcalc->edgeFromSlew(
                                             v,
                                             RiseFall::rise(),
                                             TimingRole::regClkToQ(),
                                             scene,
                                             min_max)))
                              : readSlew(v, RiseFallBoth::rise());
      const float sf = is_clk ? std::max(0.0f,
                                         delayAsFloat(dcalc->edgeFromSlew(
                                             v,
                                             RiseFall::fall(),
                                             TimingRole::regClkToQ(),
                                             scene,
                                             min_max)))
                              : readSlew(v, RiseFallBoth::fall());
      if (ar > -kTimerValidThreshold || af > -kTimerValidThreshold || is_clk) {
        out.seed_at_r[idx] = ar;
        out.seed_at_f[idx] = af;
        out.seed_slew_r[idx] = sr;
        out.seed_slew_f[idx] = sf;
        is_seeded_vertex[idx] = 1;
      }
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
  out.endpoint_vertices.erase(
      std::unique(out.endpoint_vertices.begin(), out.endpoint_vertices.end()),
      out.endpoint_vertices.end());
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

void buildEdgesAndTemplates(
    dbSta* sta,
    const Scene* scene,
    const MinMax* min_max,
    const std::unordered_map<const Vertex*, int32_t>& vertex_to_idx,
    const std::unordered_map<const Pin*, int32_t>& drvr_pin_to_net,
    const std::vector<uint8_t>& is_seeded_vertex,
    LevelizedGraphHostData& out)
{
  Graph* graph = sta->graph();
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
    Vertex* to_v = const_cast<Vertex*>(out.vertex_to_sta[to_idx]);
    VertexInEdgeIterator eiter(to_v, graph);
    while (eiter.hasNext()) {
      Edge* edge = eiter.next();
      if (edge->isDisabledLoop()) {
        continue;
      }
      Vertex* from_v = edge->from(graph);
      const auto from_it = vertex_to_idx.find(from_v);
      if (from_it == vertex_to_idx.end()) {
        continue;
      }
      const int32_t from_idx = from_it->second;
      if (from_v->level() >= to_v->level()) {
        continue;
      }

      if (edge->isWire()) {
        const float wd_r = std::max(
            0.0f,
            delayAsFloat(graph->wireArcDelay(edge, RiseFall::rise(), ap_idx)));
        const float wd_f = std::max(
            0.0f,
            delayAsFloat(graph->wireArcDelay(edge, RiseFall::fall(), ap_idx)));
        const float drv_sr = delayAsFloat(
            sta->slew(from_v, RiseFallBoth::rise(), scenes, min_max));
        const float drv_sf = delayAsFloat(
            sta->slew(from_v, RiseFallBoth::fall(), scenes, min_max));
        const float ld_sr = delayAsFloat(
            sta->slew(to_v, RiseFallBoth::rise(), scenes, min_max));
        const float ld_sf = delayAsFloat(
            sta->slew(to_v, RiseFallBoth::fall(), scenes, min_max));
        const float ws_r
            = (std::abs(ld_sr) < kTimerValidThreshold
               && std::abs(drv_sr) < kTimerValidThreshold && ld_sr > drv_sr)
                  ? std::sqrt(std::max(0.0f, ld_sr * ld_sr - drv_sr * drv_sr))
                  : 0.0f;
        const float ws_f
            = (std::abs(ld_sf) < kTimerValidThreshold
               && std::abs(drv_sf) < kTimerValidThreshold && ld_sf > drv_sf)
                  ? std::sqrt(std::max(0.0f, ld_sf * ld_sf - drv_sf * drv_sf))
                  : 0.0f;

        const TempWireEdge we{from_idx, to_idx, wd_r, wd_f, ws_r, ws_f};
        in_wires[to_idx].push_back(we);
        out_wires[from_idx].push_back(we);
        continue;
      }

      const TimingRole* role = edge->role();
      if (!isSupportedCellRole(role)) {
        continue;
      }
      const TimingArcSet* arc_set = edge->timingArcSet();
      if (arc_set == nullptr) {
        continue;
      }
      int32_t out_net = -1;
      if (to_v->pin() != nullptr) {
        const auto net_it = drvr_pin_to_net.find(to_v->pin());
        if (net_it != drvr_pin_to_net.end()) {
          out_net = net_it->second;
        }
      }

      for (const TimingArc* arc : arc_set->arcs()) {
        const RiseFall* from_rf = arc->fromEdge()->asRiseFall();
        const RiseFall* to_rf = arc->toEdge()->asRiseFall();
        if (from_rf == nullptr || to_rf == nullptr) {
          continue;
        }
        const int32_t tpl_id = tpl_builder.getOrInsert(arc, pvt);
        float fixed_d = 0.0f;
        float fixed_s = 0.0f;
        if (tpl_id < 0) {
          fixed_d = delayAsFloat(graph->arcDelay(edge, arc, ap_idx));
          const float sv = delayAsFloat(
              sta->slew(to_v, to_rf->asRiseFallBoth(), scenes, min_max));
          fixed_s = (std::abs(sv) < kTimerValidThreshold) ? std::max(0.0f, sv)
                                                          : 0.0f;
        }
        in_arcs[to_idx].push_back(
            TempCellArc{from_idx,
                        to_idx,
                        out_net,
                        tpl_id,
                        static_cast<uint8_t>(from_rf->index()),
                        static_cast<uint8_t>(to_rf->index()),
                        fixed_d,
                        fixed_s});
      }
    }
  }

  packEdgeCsrs(in_wires, out_wires, in_arcs, out);
  out.templates = tpl_builder.take();
}

}  // namespace

LevelizedGraphHostData buildLevelizedNldmGraph(dbSta* const sta,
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
  if (scene == nullptr) {
    return out;
  }

  sta->ensureGraph();
  sta->ensureLevelized();
  sta->updateTiming(false);

  Graph* graph = sta->graph();
  if (graph == nullptr) {
    return out;
  }

  std::unordered_map<const Vertex*, int32_t> vertex_to_idx;
  assignVerticesAndLevels(sta, graph, out, vertex_to_idx);

  std::unordered_map<const Pin*, int32_t> drvr_pin_to_net;
  buildNetsAndPinCaps(sta, scene, min_max, vertex_to_idx, out, drvr_pin_to_net);

  std::vector<uint8_t> is_seeded_vertex;
  seedBoundaryTiming(sta, scene, min_max, vertex_to_idx, out, is_seeded_vertex);

  buildEdgesAndTemplates(sta,
                         scene,
                         min_max,
                         vertex_to_idx,
                         drvr_pin_to_net,
                         is_seeded_vertex,
                         out);
  return out;
}

}  // namespace sta
