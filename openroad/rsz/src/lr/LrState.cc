// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "LrState.hh"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Sta.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

using utl::RSZ;

GlobalSizingConfig GlobalSizingConfig::loadFromBlock(odb::dbBlock* block,
                                                     utl::Logger* logger)
{
  GlobalSizingConfig cfg;
  if (block == nullptr) {
    return cfg;
  }
  if (auto* p = odb::dbIntProperty::find(block, "gs_max_iterations")) {
    cfg.max_iterations = p->getValue();
  }
  if (auto* p = odb::dbDoubleProperty::find(block, "gs_timing_bias")) {
    cfg.timing_bias = static_cast<float>(p->getValue());
  }
  if (auto* p = odb::dbStringProperty::find(block, "gs_power_objective")) {
    const std::string v = p->getValue();
    if (v == "leakage") {
      cfg.power_objective = PowerObjective::kLeakage;
    } else if (v == "total") {
      cfg.power_objective = PowerObjective::kTotal;
    } else if (logger != nullptr) {
      logger->warn(
          RSZ, 438, "Ignoring invalid gs_power_objective value '{}'.", v);
    }
  }
  if (auto* p = odb::dbBoolProperty::find(block, "gs_size_registers")) {
    cfg.size_registers = p->getValue();
  }
  if (auto* p = odb::dbBoolProperty::find(block, "gs_include_clock_network")) {
    cfg.include_clock_network = p->getValue();
  }
  return cfg;
}

void GlobalSizingConfig::validate(utl::Logger* logger) const
{
  if (max_iterations <= 0) {
    logger->error(RSZ,
                  426,
                  "GLOBAL_SIZING: max_iterations must be positive (got {}).",
                  max_iterations);
  }
  if (!std::isfinite(timing_bias) || timing_bias <= 0.0f) {
    logger->error(RSZ,
                  427,
                  "GLOBAL_SIZING: timing_bias must be positive (got {}).",
                  timing_bias);
  }
}

float portInputCap(const sta::LibertyCell* cell,
                   const char* port_name,
                   const sta::MinMax* max_mm)
{
  const sta::LibertyPort* port = cell->findLibertyPort(port_name);
  return port != nullptr ? port->capacitance(max_mm) : 0.0f;
}

namespace {

const sta::RiseFallBoth* toRiseFallBoth(const sta::Transition* tr)
{
  const sta::RiseFall* rf = tr->asRiseFall();
  return rf != nullptr ? rf->asRiseFallBoth() : sta::RiseFallBoth::riseFall();
}

std::vector<EdgeEnds> liveEdgeEnds(const LrState& state, const size_t size_hint)
{
  sta::Graph* graph = state.graph;
  std::vector<EdgeEnds> ends;
  ends.reserve(size_hint);
  sta::VertexIterator vit(graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    const sta::VertexId from = graph->id(v);
    sta::VertexOutEdgeIterator eit(v, graph);
    while (eit.hasNext()) {
      sta::Edge* e = eit.next();
      if (!LrState::isDataArc(e)) {
        continue;
      }
      const size_t id = graph->id(e);
      if (id >= ends.size()) {
        ends.resize(id + 1);
      }
      ends[id] = {.from = from, .to = graph->id(e->to(graph))};
    }
  }
  return ends;
}

uint64_t pinPairKey(const EdgeEnds& ends)
{
  return (static_cast<uint64_t>(ends.from) << 32U)
         | static_cast<uint64_t>(static_cast<uint32_t>(ends.to));
}

template <typename Fn>
void forEachSceneQuery(const LrState& state, Fn&& fn)
{
  if (!state.scene_queries.empty()) {
    for (const LrState::SceneQuery& q : state.scene_queries) {
      fn(q.scenes, q.dcalc_ap);
    }
    return;
  }
  for (sta::Scene* scene : state.sta->scenes()) {
    fn(state.sta->makeSceneSeq(scene), scene->dcalcAnalysisPtIndex(state.max));
  }
}

}  // namespace

bool LrState::isDataArc(const sta::Edge* edge)
{
  const sta::TimingRole* role = edge->role();
  if (role != nullptr && role->isTimingCheck()) {
    return false;
  }
  if (edge->isDisabledLoop()) {
    return false;
  }
  return role != sta::TimingRole::latchDtoQ()
         && role != sta::TimingRole::latchEnToQ();
}

float LrState::internalDataLambdaSum(const sta::Graph* graph,
                                     const sta::Network* network,
                                     const sta::Instance* inst,
                                     sta::Vertex* pin_v,
                                     const float* lambda,
                                     const int lambda_size)
{
  float sum = 0.0f;
  sta::VertexInEdgeIterator ieit(pin_v, graph);
  while (ieit.hasNext()) {
    sta::Edge* e = ieit.next();
    if (!isDataArc(e)) {
      continue;
    }
    const sta::Pin* from_pin = e->from(graph)->pin();
    if (network->instance(from_pin) != inst) {
      continue;
    }
    const sta::EdgeId id = graph->id(e);
    if (std::cmp_less(id, lambda_size)) {
      sum += lambda[id];
    }
  }
  return sum;
}

namespace {

constexpr size_t kChunksPerThread = 4;

template <typename ReadFromArrival, typename ReadToArrival>
void accumulateConsistentArcRead(const LrState& state,
                                 const sta::Edge* edge,
                                 const sta::TimingArcSet* arc_set,
                                 const sta::DcalcAPIndex dcalc_ap,
                                 const ReadFromArrival& read_from,
                                 const ReadToArrival& read_to,
                                 LrState::ConsistentArcRead& out,
                                 bool& any,
                                 float& best_prop)
{
  const float a_to = read_to();
  if (sta::fuzzyInf(a_to)) {
    return;
  }
  if (arc_set == nullptr) {
    const float a_from = read_from(nullptr);
    if (sta::fuzzyInf(a_from)) {
      return;
    }
    if (!any || a_from > best_prop) {
      out = {.a_from = a_from, .d = 0.0f, .a_to = a_to};
      best_prop = a_from;
      any = true;
    }
    return;
  }
  for (const sta::TimingArc* arc : arc_set->arcs()) {
    const float a_from = read_from(arc->fromEdge());
    if (sta::fuzzyInf(a_from)) {
      continue;
    }
    const float d
        = sta::delayAsFloat(state.graph->arcDelay(edge, arc, dcalc_ap));
    const float prop = a_from + d;
    if (!any || prop > best_prop) {
      out = {.a_from = a_from, .d = d, .a_to = a_to};
      best_prop = prop;
      any = true;
    }
  }
}

template <typename ReadFromArrival, typename ReadToRequired>
float accumulateArcSlack(const LrState& state,
                         const sta::Edge* edge,
                         const sta::TimingArcSet* arc_set,
                         const sta::DcalcAPIndex dcalc_ap,
                         const ReadFromArrival& read_from,
                         const ReadToRequired& read_to,
                         float worst)
{
  for (const sta::TimingArc* arc : arc_set->arcs()) {
    const float a_from = read_from(arc->fromEdge());
    const float q_to = read_to(arc->toEdge());
    if (sta::fuzzyInf(a_from) || sta::fuzzyInf(q_to)) {
      continue;
    }
    const float d
        = sta::delayAsFloat(state.graph->arcDelay(edge, arc, dcalc_ap));
    worst = std::min(worst, q_to - state.setup_slack_margin - a_from - d);
  }
  return worst;
}

}  // namespace

LrState::ConsistentArcRead LrState::consistentArcRead(sta::Edge* edge,
                                                      sta::Vertex* from_v,
                                                      sta::Vertex* to_v) const
{
  ConsistentArcRead out;
  sta::TimingArcSet* arc_set = edge->timingArcSet();
  bool any = false;
  float best_prop = 0.0f;
  if (timing_cache_valid) {
    const sta::VertexId from_id = graph->id(from_v);
    const sta::VertexId to_id = graph->id(to_v);
    for (size_t scene_idx = 0; scene_idx < scene_queries.size(); ++scene_idx) {
      accumulateConsistentArcRead(
          *this,
          edge,
          arc_set,
          scene_queries[scene_idx].dcalc_ap,
          [&](const sta::Transition* tr) {
            return cachedArrival(
                from_id, scene_idx, tr != nullptr ? tr->asRiseFall() : nullptr);
          },
          [&] { return cachedArrival(to_id, scene_idx, nullptr); },
          out,
          any,
          best_prop);
    }
    return out;
  }
  forEachSceneQuery(
      *this,
      [&](const sta::SceneSeq& scenes, const sta::DcalcAPIndex dcalc_ap) {
        accumulateConsistentArcRead(
            *this,
            edge,
            arc_set,
            dcalc_ap,
            [&](const sta::Transition* tr) {
              const sta::RiseFallBoth* rf = tr != nullptr
                                                ? toRiseFallBoth(tr)
                                                : sta::RiseFallBoth::riseFall();
              return sta::delayAsFloat(sta->arrival(from_v, rf, scenes, max));
            },
            [&] {
              return sta::delayAsFloat(sta->arrival(
                  to_v, sta::RiseFallBoth::riseFall(), scenes, max));
            },
            out,
            any,
            best_prop);
      });
  return out;
}

float LrState::arcSlack(sta::Edge* edge,
                        sta::Vertex* from_v,
                        sta::Vertex* to_v) const
{
  float worst = sta::INF;
  sta::TimingArcSet* arc_set = edge->timingArcSet();
  if (arc_set == nullptr) {
    return worst;
  }
  if (timing_cache_valid) {
    const sta::VertexId from_id = graph->id(from_v);
    const sta::VertexId to_id = graph->id(to_v);
    for (size_t scene_idx = 0; scene_idx < scene_queries.size(); ++scene_idx) {
      worst = accumulateArcSlack(
          *this,
          edge,
          arc_set,
          scene_queries[scene_idx].dcalc_ap,
          [&](const sta::Transition* tr) {
            return cachedArrival(from_id, scene_idx, tr->asRiseFall());
          },
          [&](const sta::Transition* tr) {
            return cachedRequired(to_id, scene_idx, tr->asRiseFall());
          },
          worst);
    }
    return worst;
  }
  forEachSceneQuery(
      *this,
      [&](const sta::SceneSeq& scenes, const sta::DcalcAPIndex dcalc_ap) {
        worst = accumulateArcSlack(
            *this,
            edge,
            arc_set,
            dcalc_ap,
            [&](const sta::Transition* tr) {
              return sta::delayAsFloat(
                  sta->arrival(from_v, toRiseFallBoth(tr), scenes, max));
            },
            [&](const sta::Transition* tr) {
              return sta::delayAsFloat(
                  sta->required(to_v, toRiseFallBoth(tr), scenes, max));
            },
            worst);
      });
  return worst;
}

float LrState::effectiveTns() const
{
  if (setup_slack_margin == 0.0f) {
    return sta::delayAsFloat(sta->totalNegativeSlack(max));
  }
  const sta::VertexSet& endpoints = sta->endpoints();
  double worst_tns = 0.0;
  forEachSceneQuery(
      *this,
      [&](const sta::SceneSeq& scenes, const sta::DcalcAPIndex /*dcalc_ap*/) {
        double scene_tns = 0.0;
        for (sta::Vertex* ep : endpoints) {
          const float slack = sta::delayAsFloat(
              sta->slack(ep, sta::RiseFallBoth::riseFall(), scenes, max));
          if (!sta::fuzzyInf(slack)) {
            const double shifted = static_cast<double>(slack)
                                   - static_cast<double>(setup_slack_margin);
            if (shifted < 0.0) {
              scene_tns += shifted;
            }
          }
        }
        worst_tns = std::min(worst_tns, scene_tns);
      });
  return static_cast<float>(worst_tns);
}

EdgeCarryStats carryMultipliers(std::vector<EdgeEnds> live_ends,
                                std::vector<EdgeEnds>& slot_ends,
                                std::vector<float>& lambda)
{
  const size_t size = std::max(lambda.size(), live_ends.size());
  lambda.resize(size, 0.0f);
  live_ends.resize(size);
  slot_ends.resize(size);

  struct PinPairCarry
  {
    float sum = 0.0f;
    bool has_history = false;
    int live_edges = 0;
  };
  std::unordered_map<uint64_t, PinPairCarry> carries;

  // Pass 1: find pin pairs whose edge-id slots changed.
  for (size_t slot = 0; slot < size; ++slot) {
    if (slot_ends[slot] == live_ends[slot]) {
      continue;
    }
    if (!slot_ends[slot].empty()) {
      carries.try_emplace(pinPairKey(slot_ends[slot]));
    }
    if (!live_ends[slot].empty()) {
      carries.try_emplace(pinPairKey(live_ends[slot]));
    }
  }

  EdgeCarryStats stats;
  if (!carries.empty()) {
    // Pass 2: sum each carried pair's old multipliers and count its live edges.
    for (size_t slot = 0; slot < size; ++slot) {
      if (!slot_ends[slot].empty()) {
        if (auto it = carries.find(pinPairKey(slot_ends[slot]));
            it != carries.end()) {
          it->second.sum += lambda[slot];
          it->second.has_history = true;
        }
      }
      if (!live_ends[slot].empty()) {
        if (auto it = carries.find(pinPairKey(live_ends[slot]));
            it != carries.end()) {
          ++it->second.live_edges;
        }
      }
    }

    // Pass 3: write even shares into carried live edges and 0 into dead slots.
    for (size_t slot = 0; slot < size; ++slot) {
      if (live_ends[slot].empty()) {
        lambda[slot] = 0.0f;
        continue;
      }
      const auto it = carries.find(pinPairKey(live_ends[slot]));
      if (it == carries.end()) {
        continue;
      }
      if (it->second.has_history) {
        lambda[slot]
            = it->second.sum / static_cast<float>(it->second.live_edges);
        ++stats.carried;
      } else {
        lambda[slot] = 0.0f;
        ++stats.started_at_zero;
      }
    }
  }
  slot_ends = std::move(live_ends);
  return stats;
}

void LrState::allocate()
{
  lambda_ends = liveEdgeEnds(*this, 0);
  const size_t n_edges = std::max<size_t>(lambda_ends.size(), 1);
  lambda_ends.resize(n_edges);
  lambda.assign(n_edges, 0.0f);
  edge_carry = {};
  timing_cache_valid = false;
  timing_cache_vertices = 0;

  scene_queries.clear();
  scene_to_query_idx.clear();
  has_generated_clocks = false;
  for (sta::Scene* scene : sta->scenes()) {
    const int query_idx = static_cast<int>(scene_queries.size());
    const size_t sta_scene_idx = scene->index();
    if (sta_scene_idx >= scene_to_query_idx.size()) {
      scene_to_query_idx.resize(sta_scene_idx + 1, -1);
    }
    scene_to_query_idx[sta_scene_idx] = query_idx;
    scene_queries.push_back({
        .scenes = sta->makeSceneSeq(scene),
        .dcalc_ap = scene->dcalcAnalysisPtIndex(max),
    });
    if (!has_generated_clocks) {
      for (const sta::Clock* clk : scene->sdc()->clocks()) {
        if (clk->isGenerated()) {
          has_generated_clocks = true;
          break;
        }
      }
    }
  }

  T = 0.0f;
  for (const sta::Clock* clk : sta->cmdMode()->sdc()->clocks()) {
    const float period = clk->period();
    if (period > 0.0f && (T == 0.0f || period < T)) {
      T = period;
    }
  }
}

void LrState::refreshLiveEdges()
{
  edge_carry += carryMultipliers(
      liveEdgeEnds(*this, lambda.size()), lambda_ends, lambda);
}

void parallelForRange(utl::ThreadPool* thread_pool,
                      const size_t total,
                      const size_t min_parallel,
                      const std::function<void(size_t, size_t)>& fn)
{
  if (total == 0) {
    return;
  }
  const size_t threads
      = thread_pool != nullptr ? thread_pool->threadCount() : 0;
  if (threads == 0 || total < min_parallel) {
    fn(0, total);
    return;
  }
  const size_t chunks = std::min(total, threads * kChunksPerThread);
  std::vector<std::pair<size_t, size_t>> ranges;
  ranges.reserve(chunks);
  for (size_t c = 0; c < chunks; ++c) {
    ranges.emplace_back((c * total) / chunks, ((c + 1) * total) / chunks);
  }
  thread_pool->parallelFor(ranges, [&](const std::pair<size_t, size_t>& range) {
    fn(range.first, range.second);
  });
}

void LrState::scanVertexTimingRange(const size_t begin, const size_t end)
{
  const size_t n_scenes = scene_queries.size();
  const sta::MinMax* req_min_max = max->opposite();
  const sta::MinMax* min_mm = sta::MinMax::min();
  const float arrival_init = max->initValue();
  const float required_init = req_min_max->initValue();
  const size_t scene_map_size = scene_to_query_idx.size();
  const int* scene_map = scene_to_query_idx.data();
  const bool fast_arrivals = !has_generated_clocks;

  std::vector<std::array<sta::Arrival, kRfSlots>> arrivals(n_scenes);
  std::vector<std::array<sta::Required, kRfSlots>> requireds(n_scenes);
  for (size_t idx = begin; idx < end; ++idx) {
    sta::Vertex* v = cached_vertices[idx];
    const size_t vertex_id = static_cast<size_t>(graph->id(v));
    for (size_t scene_idx = 0; scene_idx < n_scenes; ++scene_idx) {
      arrivals[scene_idx].fill(arrival_init);
      requireds[scene_idx].fill(required_init);
    }
    sta::Slack min_slack = min_mm->initValue();

    sta::VertexPathIterator path_iter(v, sta);
    while (path_iter.hasNext()) {
      const sta::Path* path = path_iter.next();
      if (path->minMax(sta) != max) {
        continue;
      }
      const size_t sta_scene_idx = path->scene(sta)->index();
      // Skip paths from scenes not in scene_queries.
      if (sta_scene_idx >= scene_map_size) {
        continue;
      }
      const int mapped_idx = scene_map[sta_scene_idx];
      if (mapped_idx < 0) {
        continue;
      }
      const size_t scene_idx = static_cast<size_t>(mapped_idx);
      const size_t rf_idx = static_cast<size_t>(path->rfIndex(sta));
      if (fast_arrivals) {
        const sta::Arrival& path_arrival = path->arrival();
        if (sta::delayGreater(
                path_arrival, arrivals[scene_idx][rf_idx], max, sta)) {
          arrivals[scene_idx][rf_idx] = path_arrival;
        }
        if (sta::delayGreater(
                path_arrival, arrivals[scene_idx][kRfBothSlot], max, sta)) {
          arrivals[scene_idx][kRfBothSlot] = path_arrival;
        }
      }
      const sta::Required& path_required = path->required();
      if (sta::delayGreater(
              path_required, requireds[scene_idx][rf_idx], req_min_max, sta)) {
        requireds[scene_idx][rf_idx] = path_required;
      }
      if (sta::delayGreater(path_required,
                            requireds[scene_idx][kRfBothSlot],
                            req_min_max,
                            sta)) {
        requireds[scene_idx][kRfBothSlot] = path_required;
      }
      const sta::Slack path_slack = path->slack(sta);
      if (sta::delayLess(path_slack, min_slack, sta)) {
        min_slack = path_slack;
      }
    }

    const size_t base = vertex_id * n_scenes * kRfSlots;
    for (size_t scene_idx = 0; scene_idx < n_scenes; ++scene_idx) {
      const size_t offset = base + scene_idx * kRfSlots;
      for (size_t slot = 0; slot < kRfSlots; ++slot) {
        if (fast_arrivals) {
          cached_arrivals[offset + slot]
              = sta::delayAsFloat(arrivals[scene_idx][slot]);
        }
        cached_requireds[offset + slot]
            = sta::delayAsFloat(requireds[scene_idx][slot]);
      }
    }
    const float slack = sta::delayAsFloat(min_slack);
    cached_vertex_slacks[vertex_id]
        = sta::fuzzyInf(slack) ? slack : slack - setup_slack_margin;
  }
}

void LrState::populateGenClkArrivals()
{
  const size_t n_scenes = scene_queries.size();
  const size_t rise_slot = sta::RiseFall::riseIndex();
  const size_t fall_slot = sta::RiseFall::fallIndex();
  for (sta::Vertex* v : cached_vertices) {
    const size_t vertex_id = static_cast<size_t>(graph->id(v));
    const size_t base = vertex_id * n_scenes * kRfSlots;
    for (size_t scene_idx = 0; scene_idx < n_scenes; ++scene_idx) {
      const size_t offset = base + scene_idx * kRfSlots;
      const sta::SceneSeq& scenes = scene_queries[scene_idx].scenes;
      const sta::Arrival rise_arrival
          = sta->arrival(v, sta::RiseFallBoth::rise(), scenes, max);
      const sta::Arrival fall_arrival
          = sta->arrival(v, sta::RiseFallBoth::fall(), scenes, max);
      const sta::Arrival& both_arrival
          = sta::delayGreater(fall_arrival, rise_arrival, max, sta)
                ? fall_arrival
                : rise_arrival;
      cached_arrivals[offset + rise_slot] = sta::delayAsFloat(rise_arrival);
      cached_arrivals[offset + fall_slot] = sta::delayAsFloat(fall_arrival);
      cached_arrivals[offset + kRfBothSlot] = sta::delayAsFloat(both_arrival);
    }
  }
}

void LrState::refreshTimingCache(utl::ThreadPool* thread_pool)
{
  timing_cache_valid = false;
  assert(graph != nullptr);
  assert(sta != nullptr);
  if (scene_queries.empty()) {
    return;
  }
  sta->findRequireds();

  cached_vertices.clear();
  cached_vertices.reserve(static_cast<size_t>(graph->vertexCount()));
  size_t max_vertex_id = 0;
  sta::VertexIterator vit(graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    cached_vertices.push_back(v);
    max_vertex_id
        = std::max<size_t>(max_vertex_id, static_cast<size_t>(graph->id(v)));
  }

  const size_t n_verts = cached_vertices.empty() ? 0 : max_vertex_id + 1;
  const size_t n_scenes = scene_queries.size();
  timing_cache_vertices = n_verts;
  cached_arrivals.assign(n_verts * n_scenes * kRfSlots, max->initValue());
  cached_requireds.assign(n_verts * n_scenes * kRfSlots,
                          max->opposite()->initValue());
  cached_vertex_slacks.assign(n_verts, 0.0f);

  parallelForRange(thread_pool,
                   cached_vertices.size(),
                   kMinParallelVertices,
                   [this](const size_t begin, const size_t end) {
                     scanVertexTimingRange(begin, end);
                   });

  // When generated clocks exist, populate arrivals via Sta::arrival() so
  // generated-clock source paths are filtered identically to Sta::arrival().
  if (has_generated_clocks) {
    populateGenClkArrivals();
  }

  timing_cache_valid = true;
}

}  // namespace rsz
