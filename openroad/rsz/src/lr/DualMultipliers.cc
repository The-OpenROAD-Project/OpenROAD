// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DualMultipliers.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "LrState.hh"
#include "db_sta/dbSta.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

constexpr float kSeedExponent = 2.0f;
constexpr float kSharmaBaseFloor = 1e-3f;
constexpr float kLambdaMax = 1e20f;

using MinLeakCache
    = std::unordered_map<sta::LibertyCell*, std::optional<float>>;

std::optional<float> minLeakEquivalent(Resizer& resizer,
                                       sta::LibertyCell* cell,
                                       MinLeakCache& cache)
{
  const auto it = cache.find(cell);
  if (it != cache.end()) {
    return it->second;
  }
  std::optional<float> best = resizer.cellLeakage(cell);
  for (sta::LibertyCell* candidate : resizer.getSwappableCells(cell)) {
    const std::optional<float> leak = resizer.cellLeakage(candidate);
    if (leak.has_value()) {
      best = best.has_value() ? std::min(*best, *leak) : *leak;
    }
  }
  cache.emplace(cell, best);
  return best;
}

// Water-fill rescaling of in-arc multipliers to sum to `target` with each arc
// >= `floor` (when feasible; otherwise all arcs clamp to `floor`). Caller
// guarantees `in_sum > 0`.
void rescaleInArcsWithFloor(const std::vector<int>& in_edges,
                            const int begin,
                            const int end,
                            const double in_sum,
                            const double target,
                            const float floor,
                            std::vector<float>& lambda)
{
  if (!std::isfinite(in_sum) || !std::isfinite(target)) {
    for (int i = begin; i < end; ++i) {
      const float v = lambda[in_edges[i]];
      lambda[in_edges[i]]
          = std::isfinite(v) ? std::clamp(v, floor, kLambdaMax) : kLambdaMax;
    }
    return;
  }
  const double scale = target / in_sum;
  bool any_below = false;
  for (int i = begin; i < end; ++i) {
    if (lambda[in_edges[i]] * scale < floor) {
      any_below = true;
      break;
    }
  }
  if (!any_below) {
    for (int i = begin; i < end; ++i) {
      lambda[in_edges[i]] = std::clamp(
          static_cast<float>(lambda[in_edges[i]] * scale), floor, kLambdaMax);
    }
    return;
  }

  const int count = end - begin;
  std::vector<char> clamped(count, 0);
  int n_clamped = 0;
  for (;;) {
    double unclamped_weight = 0.0;
    for (int j = 0; j < count; ++j) {
      if (!clamped[j]) {
        unclamped_weight += lambda[in_edges[begin + j]];
      }
    }
    const double residual = target - static_cast<double>(floor) * n_clamped;
    if (unclamped_weight <= 0.0 || residual <= 0.0) {
      for (int j = 0; j < count; ++j) {
        lambda[in_edges[begin + j]] = floor;
      }
      return;
    }
    const double s = residual / unclamped_weight;
    bool new_clamp = false;
    for (int j = 0; j < count; ++j) {
      if (!clamped[j] && lambda[in_edges[begin + j]] * s < floor) {
        clamped[j] = 1;
        ++n_clamped;
        new_clamp = true;
      }
    }
    if (!new_clamp) {
      for (int j = 0; j < count; ++j) {
        lambda[in_edges[begin + j]]
            = clamped[j]
                  ? floor
                  : std::clamp(
                        static_cast<float>(lambda[in_edges[begin + j]] * s),
                        floor,
                        kLambdaMax);
      }
      return;
    }
  }
}

void buildTopology(LrState& state,
                   std::vector<sta::Vertex*>& vertices,
                   ProjectionTopology& topo)
{
  sta::Graph* graph = state.graph;
  const size_t lambda_size = state.lambda.size();

  vertices.clear();
  sta::VertexIterator vit(graph);
  while (vit.hasNext()) {
    vertices.push_back(vit.next());
  }
  std::ranges::sort(vertices, [](const sta::Vertex* a, const sta::Vertex* b) {
    return a->level() > b->level();
  });

  const auto multiplierIndex = [graph, lambda_size](sta::Edge* e) -> int {
    if (!LrState::isDataArc(e)) {
      return -1;
    }
    const sta::EdgeId id = graph->id(e);
    return static_cast<size_t>(id) >= lambda_size ? -1 : static_cast<int>(id);
  };

  const sta::VertexSet& endpoints = state.sta->endpoints();
  topo.vertices.clear();
  topo.in_edges.clear();
  topo.out_edges.clear();
  topo.vertices.reserve(vertices.size());
  for (sta::Vertex* v : vertices) {
    ProjectionTopology::Vertex tv;

    tv.in_begin = static_cast<int>(topo.in_edges.size());
    sta::VertexInEdgeIterator ieit(v, graph);
    while (ieit.hasNext()) {
      const int id = multiplierIndex(ieit.next());
      if (id >= 0) {
        topo.in_edges.push_back(id);
      }
    }
    tv.in_end = static_cast<int>(topo.in_edges.size());

    if (endpoints.contains(v)) {
      tv.is_endpoint = true;
    } else {
      tv.out_begin = static_cast<int>(topo.out_edges.size());
      sta::VertexOutEdgeIterator oeit(v, graph);
      while (oeit.hasNext()) {
        const int id = multiplierIndex(oeit.next());
        if (id >= 0) {
          topo.out_edges.push_back(id);
        }
      }
      tv.out_end = static_cast<int>(topo.out_edges.size());
    }

    topo.vertices.push_back(tv);
  }
}

}  // namespace

float mangirasArcLambda(const float num_time,
                        const float den_time,
                        const float leak,
                        const float min_leak,
                        const float exponent)
{
  const float tr = den_time > 0.0f ? std::max(0.0f, num_time / den_time) : 1.0f;
  const float pr = min_leak > 0.0f ? std::max(0.0f, leak / min_leak) : 1.0f;
  return std::pow(tr * pr, exponent);
}

void seedStateAdaptive(LrState& state)
{
  Resizer& resizer = *state.resizer;
  sta::Network* network = state.network;
  sta::Graph* graph = state.graph;
  constexpr float floor = LrState::kLambdaFloor;
  const auto finiteSeed = [floor](const float lam) {
    return std::isfinite(lam) ? std::max(lam, floor) : floor;
  };

  MinLeakCache min_leak_cache;
  double total_leak = 0.0;
  double total_min_leak = 0.0;
  {
    std::unique_ptr<sta::LeafInstanceIterator> iit(
        network->leafInstanceIterator());
    while (iit->hasNext()) {
      sta::Instance* inst = iit->next();
      sta::LibertyCell* cell = network->libertyCell(inst);
      if (cell == nullptr) {
        continue;
      }
      const std::optional<float> leak = resizer.cellLeakage(cell);
      if (!leak.has_value()) {
        continue;
      }
      const std::optional<float> min_leak
          = minLeakEquivalent(resizer, cell, min_leak_cache);
      total_leak += *leak;
      total_min_leak += min_leak.value_or(*leak);
    }
  }

  const sta::VertexSet& endpoints = state.sta->endpoints();
  sta::VertexIterator vit(graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    sta::VertexOutEdgeIterator eit(v, graph);
    while (eit.hasNext()) {
      sta::Edge* e = eit.next();
      if (!LrState::isDataArc(e)) {
        continue;
      }
      const sta::EdgeId id = graph->id(e);
      sta::Vertex* from_v = e->from(graph);
      sta::Vertex* to_v = e->to(graph);

      if (endpoints.contains(to_v)) {
        float worst_a = sta::INF;
        float worst_r = sta::INF;
        float worst_slack = sta::INF;
        const sta::VertexId to_id = graph->id(to_v);
        const bool use_cache = state.hasTimingCache();
        for (size_t scene_idx = 0; scene_idx < state.scene_queries.size();
             ++scene_idx) {
          const float a_k = use_cache
                                ? state.cachedArrival(to_id, scene_idx, nullptr)
                                : sta::delayAsFloat(state.sta->arrival(
                                      to_v,
                                      sta::RiseFallBoth::riseFall(),
                                      state.scene_queries[scene_idx].scenes,
                                      state.max));
          const float r_k
              = use_cache ? state.cachedRequired(to_id, scene_idx, nullptr)
                          : sta::delayAsFloat(state.sta->required(
                                to_v,
                                sta::RiseFallBoth::riseFall(),
                                state.scene_queries[scene_idx].scenes,
                                state.max));
          if (sta::fuzzyInf(a_k) || sta::fuzzyInf(r_k)) {
            continue;
          }
          const float r_eff = r_k - state.setup_slack_margin;
          const float s = r_eff - a_k;
          if (s < worst_slack) {
            worst_slack = s;
            worst_a = a_k;
            worst_r = r_eff;
          }
        }
        if (sta::fuzzyInf(worst_slack)) {
          state.lambda[id] = floor;
          continue;
        }
        state.lambda[id]
            = finiteSeed(mangirasArcLambda(worst_a,
                                           worst_r,
                                           static_cast<float>(total_leak),
                                           static_cast<float>(total_min_leak),
                                           kSeedExponent));
      } else {
        const LrState::ConsistentArcRead r
            = state.consistentArcRead(e, from_v, to_v);
        if (sta::fuzzyInf(r.a_from) || sta::fuzzyInf(r.a_to)) {
          state.lambda[id] = floor;
          continue;
        }
        float leak = 1.0f;
        float min_leak = 1.0f;
        const sta::Instance* g = network->instance(from_v->pin());
        sta::LibertyCell* cell
            = g != nullptr ? network->libertyCell(g) : nullptr;
        if (cell != nullptr) {
          const std::optional<float> leak_opt = resizer.cellLeakage(cell);
          const std::optional<float> min_opt
              = minLeakEquivalent(resizer, cell, min_leak_cache);
          if (leak_opt.has_value() && min_opt.has_value()) {
            leak = *leak_opt;
            min_leak = *min_opt;
          }
        }
        state.lambda[id] = finiteSeed(mangirasArcLambda(
            r.a_from + r.d, r.a_to, leak, min_leak, kSeedExponent));
      }
    }
  }
}

float sharmaArcSlackFactor(const float arc_slack,
                           const float T,
                           const bool power_phase)
{
  if (T <= 0.0f) {
    return 1.0f;
  }
  const float base = std::max(kSharmaBaseFloor, 1.0f - arc_slack / T);
  const float exp = (arc_slack < 0.0f) == power_phase ? 1.0f : 4.0f;
  return std::pow(base, exp);
}

void updateLambdaSharmaArcSlack(LrState& state,
                                const bool power_phase,
                                utl::ThreadPool* thread_pool)
{
  const float T = state.T;
  sta::Graph* graph = state.graph;
  const size_t lambda_size = state.lambda.size();

  const auto updateVertex = [&](sta::Vertex* v) {
    sta::VertexOutEdgeIterator eit(v, graph);
    while (eit.hasNext()) {
      sta::Edge* e = eit.next();
      if (!LrState::isDataArc(e)) {
        continue;
      }
      const sta::EdgeId id = graph->id(e);
      if (static_cast<size_t>(id) >= lambda_size) {
        continue;
      }
      const float arc_slack = state.arcSlack(e, v, e->to(graph));
      if (sta::fuzzyInf(arc_slack)) {
        continue;
      }
      const double raw = static_cast<double>(state.lambda[id])
                         * sharmaArcSlackFactor(arc_slack, T, power_phase);
      state.lambda[id] = std::isfinite(raw)
                             ? std::clamp(static_cast<float>(raw),
                                          LrState::kLambdaFloor,
                                          kLambdaMax)
                             : kLambdaMax;
    }
  };

  if (state.hasTimingCache()) {
    parallelForRange(thread_pool,
                     state.cached_vertices.size(),
                     LrState::kMinParallelVertices,
                     [&](const size_t begin, const size_t end) {
                       for (size_t i = begin; i < end; ++i) {
                         updateVertex(state.cached_vertices[i]);
                       }
                     });
    return;
  }

  sta::VertexIterator vit(graph);
  while (vit.hasNext()) {
    updateVertex(vit.next());
  }
}

void projectFlowBalance(const ProjectionTopology& topo,
                        const float floor,
                        std::vector<float>& lambda)
{
  for (const ProjectionTopology::Vertex& v : topo.vertices) {
    const int in_count = v.in_end - v.in_begin;
    if (in_count == 0 || (!v.is_endpoint && v.out_begin == v.out_end)) {
      continue;
    }

    double in_sum = 0.0;
    for (int i = v.in_begin; i < v.in_end; ++i) {
      in_sum += lambda[topo.in_edges[i]];
    }

    double target = 0.0;
    if (v.is_endpoint) {
      target = in_sum;
    } else {
      for (int i = v.out_begin; i < v.out_end; ++i) {
        target += lambda[topo.out_edges[i]];
      }
    }

    if (in_sum > 0.0) {
      rescaleInArcsWithFloor(
          topo.in_edges, v.in_begin, v.in_end, in_sum, target, floor, lambda);
    } else if (target > 0.0) {
      const double share = target / in_count;
      const float clamped
          = std::isfinite(share)
                ? std::clamp(static_cast<float>(share), floor, kLambdaMax)
                : kLambdaMax;
      for (int i = v.in_begin; i < v.in_end; ++i) {
        lambda[topo.in_edges[i]] = clamped;
      }
    }
  }
}

void FlowProjection::project(LrState& state)
{
  buildTopology(state, vertices_, topo_);
  projectFlowBalance(topo_, LrState::kLambdaFloor, state.lambda);
}

}  // namespace rsz
