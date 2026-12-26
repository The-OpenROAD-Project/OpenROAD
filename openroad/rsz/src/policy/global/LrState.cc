// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "policy/global/LrState.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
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
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Sta.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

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

LrState::ConsistentArcRead LrState::consistentArcRead(sta::Edge* edge,
                                                      sta::Vertex* from_v,
                                                      sta::Vertex* to_v) const
{
  ConsistentArcRead out;
  sta::TimingArcSet* arc_set = edge->timingArcSet();
  bool any = false;
  float best_prop = 0.0f;
  forEachSceneQuery(
      *this,
      [&](const sta::SceneSeq& scenes, const sta::DcalcAPIndex dcalc_ap) {
        const float a_to = sta::delayAsFloat(
            sta->arrival(to_v, sta::RiseFallBoth::riseFall(), scenes, max));
        if (sta::fuzzyInf(a_to)) {
          return;
        }
        if (arc_set == nullptr) {
          const float a_from = sta::delayAsFloat(
              sta->arrival(from_v, sta::RiseFallBoth::riseFall(), scenes, max));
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
        for (sta::TimingArc* arc : arc_set->arcs()) {
          const float a_from = sta::delayAsFloat(sta->arrival(
              from_v, toRiseFallBoth(arc->fromEdge()), scenes, max));
          if (sta::fuzzyInf(a_from)) {
            continue;
          }
          const float d
              = sta::delayAsFloat(graph->arcDelay(edge, arc, dcalc_ap));
          const float prop = a_from + d;
          if (!any || prop > best_prop) {
            out = {.a_from = a_from, .d = d, .a_to = a_to};
            best_prop = prop;
            any = true;
          }
        }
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
  forEachSceneQuery(
      *this,
      [&](const sta::SceneSeq& scenes, const sta::DcalcAPIndex dcalc_ap) {
        for (sta::TimingArc* arc : arc_set->arcs()) {
          const float a_from = sta::delayAsFloat(sta->arrival(
              from_v, toRiseFallBoth(arc->fromEdge()), scenes, max));
          const float q_to = sta::delayAsFloat(
              sta->required(to_v, toRiseFallBoth(arc->toEdge()), scenes, max));
          if (sta::fuzzyInf(a_from) || sta::fuzzyInf(q_to)) {
            continue;
          }
          const float d
              = sta::delayAsFloat(graph->arcDelay(edge, arc, dcalc_ap));
          worst = std::min(worst, q_to - setup_slack_margin - a_from - d);
        }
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

  scene_queries.clear();
  for (sta::Scene* scene : sta->scenes()) {
    scene_queries.push_back({
        .scenes = sta->makeSceneSeq(scene),
        .dcalc_ap = scene->dcalcAnalysisPtIndex(max),
    });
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

}  // namespace rsz
