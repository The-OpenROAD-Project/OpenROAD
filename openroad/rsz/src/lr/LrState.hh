// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cassert>
#include <cstddef>
#include <functional>
#include <vector>

#include "ObjectivePower.hh"
#include "sta/Fuzzy.hh"
#include "sta/GraphClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/ObjectId.hh"
#include "sta/Scene.hh"
#include "sta/Transition.hh"

namespace odb {
class dbBlock;
}  // namespace odb

namespace sta {
class dbSta;
class Edge;
class Graph;
class LibertyCell;
class LibertyPort;
class Network;
class Vertex;
}  // namespace sta

namespace utl {
class Logger;
class ThreadPool;
}  // namespace utl

namespace rsz {

class Resizer;

// User-facing configuration for the Lagrangian-relaxation (LR) global gate
// sizing phase (`repair_timing -setup -phases GLOBAL_SIZING`). Populated from
// ODB block properties via `set_global_sizing_config`.
struct GlobalSizingConfig
{
  enum class PowerObjective
  {
    kLeakage = 0,  // Static cell leakage (falls back to scaled area).
    kTotal = 1,    // Leakage + internal + input-pin switching power.
  };

  int max_iterations = 20;
  float timing_bias = 1.0f;
  PowerObjective power_objective = PowerObjective::kTotal;
  bool size_registers = false;
  bool include_clock_network = false;

  static GlobalSizingConfig loadFromBlock(odb::dbBlock* block,
                                          utl::Logger* logger);
  void validate(utl::Logger* logger) const;
};

// Worst rise/fall input capacitance of the named port on `cell`, in farads.
// Returns 0 when the port is missing.
float portInputCap(const sta::LibertyCell* cell,
                   const char* port_name,
                   const sta::MinMax* max_mm);

// Per-iteration design metrics passed to termination and best-solution
// tracking (power/leakage in watts, area in m^2).
struct IterMetrics
{
  float wns = 0.0f;
  float tns = 0.0f;
  float leakage = 0.0f;
  float power = 0.0f;
  float area = 0.0f;
};

// Graph vertex ids of a timing edge's endpoints (invariant across cell swaps
// even when OpenSTA recreates the edge with a new id).
struct EdgeEnds
{
  sta::VertexId from = sta::object_id_null;
  sta::VertexId to = sta::object_id_null;

  bool empty() const { return from == sta::object_id_null; }
  bool operator==(const EdgeEnds& other) const = default;
};

struct EdgeCarryStats
{
  int carried = 0;
  int started_at_zero = 0;

  bool any() const { return carried > 0 || started_at_zero > 0; }
  EdgeCarryStats& operator+=(const EdgeCarryStats& other)
  {
    carried += other.carried;
    started_at_zero += other.started_at_zero;
    return *this;
  }
};

// Shared state and STA handles for the global-sizing LR loop.
struct LrState
{
  // Lower clamp on edge multipliers so KKT projection stays strictly positive.
  static constexpr float kLambdaFloor = 1e-12f;

  static bool isDataArc(const sta::Edge* edge);

  // Sum of lambda over gate-internal data arcs terminating at `pin_v` on
  // `inst`.
  static float internalDataLambdaSum(const sta::Graph* graph,
                                     const sta::Network* network,
                                     const sta::Instance* inst,
                                     sta::Vertex* pin_v,
                                     const float* lambda,
                                     int lambda_size);

  sta::dbSta* sta = nullptr;
  sta::Network* network = nullptr;
  sta::Graph* graph = nullptr;
  Resizer* resizer = nullptr;
  utl::Logger* logger = nullptr;
  const GlobalSizingConfig* config = nullptr;
  const sta::MinMax* max = sta::MinMax::max();

  float T = 0.0f;  // Smallest positive SDC clock period in seconds (0 if none).
  float setup_slack_margin = 0.0f;

  // Per-edge multipliers indexed sparsely by sta::Edge::id.
  std::vector<float> lambda;
  std::vector<EdgeEnds> lambda_ends;
  EdgeCarryStats edge_carry;

  ObjectivePower objective_power;

  struct SceneQuery
  {
    sta::SceneSeq scenes;
    sta::DcalcAPIndex dcalc_ap = 0;
  };
  // Cached per-scene (SceneSeq, dcalc_ap) pairs populated in allocate() to
  // avoid per-edge vector allocations in consistentArcRead / arcSlack / seed.
  std::vector<SceneQuery> scene_queries;
  // Maps sta::Scene::index() -> index in scene_queries (or -1 if absent).
  std::vector<int> scene_to_query_idx;
  bool has_generated_clocks = false;

  // Flat per-vertex timing snapshot populated by refreshTimingCache().
  // Indexed by (vertex_id * num_scenes + scene_idx) * kRfSlots + rf_slot,
  // where rf_slot is riseIndex(), fallIndex(), or kRfBothSlot.
  static constexpr size_t kRfSlots = 3;
  static constexpr size_t kRfBothSlot = 2;
  static constexpr size_t kMinParallelVertices = 1024;
  bool timing_cache_valid = false;
  size_t timing_cache_vertices = 0;
  std::vector<sta::Vertex*> cached_vertices;
  std::vector<float> cached_arrivals;
  std::vector<float> cached_requireds;
  // Margin-adjusted worst slack across all scenes, indexed by sta::VertexId.
  std::vector<float> cached_vertex_slacks;

  void allocate();
  void refreshLiveEdges();
  // Snapshots per-vertex arrivals, requireds, and slacks into flat arrays.
  // Ensures requireds are up to date before reading paths; runs in parallel
  // when thread_pool has workers and the vertex count meets
  // kMinParallelVertices.
  void refreshTimingCache(utl::ThreadPool* thread_pool = nullptr);
  // Marks the flat timing snapshot stale (must be called before mutating).
  void invalidateTimingCache() { timing_cache_valid = false; }
  // True when cached_arrivals/requireds/vertex_slacks are valid for reads.
  bool hasTimingCache() const { return timing_cache_valid; }

  // Inline for the per-arc hot loop in arcSlack and consistentArcRead.
  size_t cacheIndex(sta::VertexId vertex_id,
                    size_t scene_idx,
                    const sta::RiseFall* rf) const
  {
    assert(timing_cache_valid);
    assert(static_cast<size_t>(vertex_id) < timing_cache_vertices);
    assert(scene_idx < scene_queries.size());
    const size_t slot = rf != nullptr ? rf->index() : kRfBothSlot;
    return (static_cast<size_t>(vertex_id) * scene_queries.size() + scene_idx)
               * kRfSlots
           + slot;
  }

  // Cached max arrival for (vertex_id, scene_idx, rf or riseFall if null).
  float cachedArrival(sta::VertexId vertex_id,
                      size_t scene_idx,
                      const sta::RiseFall* rf) const
  {
    return cached_arrivals[cacheIndex(vertex_id, scene_idx, rf)];
  }

  // Cached required time for (vertex_id, scene_idx, rf or riseFall if null).
  float cachedRequired(sta::VertexId vertex_id,
                       size_t scene_idx,
                       const sta::RiseFall* rf) const
  {
    return cached_requireds[cacheIndex(vertex_id, scene_idx, rf)];
  }

  // Self-consistent (a_from, d, a_to) read of a data edge realizing its worst
  // propagated arrival so a_from + d <= a_to holds by construction.
  // a_from/a_to remain sta::INF when no scene has a finite arrival on the edge.
  struct ConsistentArcRead
  {
    float a_from = sta::INF;
    float d = 0.0f;
    float a_to = sta::INF;
  };
  ConsistentArcRead consistentArcRead(sta::Edge* edge,
                                      sta::Vertex* from_v,
                                      sta::Vertex* to_v) const;

  // Worst of (q_to - setup_slack_margin) - a_from - d over the edge's
  // (arc, transition) pairs (Sharma et al., TCAD 2020, Sec. IV-C-2).
  // sta::INF when unconstrained.
  float arcSlack(sta::Edge* edge, sta::Vertex* from_v, sta::Vertex* to_v) const;

  // Total negative slack relative to setup_slack_margin (worst across scenes).
  // Matches sta->totalNegativeSlack(max) when setup_slack_margin == 0.
  float effectiveTns() const;

 private:
  void scanVertexTimingRange(size_t begin, size_t end);
  void populateGenClkArrivals();
};

// Runs fn(begin, end) over [0, total), splitting into parallel chunks on
// thread_pool when it has workers and total >= min_parallel.
void parallelForRange(utl::ThreadPool* thread_pool,
                      size_t total,
                      size_t min_parallel,
                      const std::function<void(size_t, size_t)>& fn);

EdgeCarryStats carryMultipliers(std::vector<EdgeEnds> live_ends,
                                std::vector<EdgeEnds>& slot_ends,
                                std::vector<float>& lambda);

}  // namespace rsz
