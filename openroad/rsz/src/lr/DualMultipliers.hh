// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "LrState.hh"

namespace sta {
class Vertex;
}  // namespace sta

namespace utl {
class ThreadPool;
}  // namespace utl

namespace rsz {

// Mangiras et al., Eqs. 5-6: (max(0, num_time/den_time) * max(0,
// leak/min_leak))^exponent (with ratio defaulting to 1 when denominator <= 0).
float mangirasArcLambda(float num_time,
                        float den_time,
                        float leak,
                        float min_leak,
                        float exponent);

// State-adaptive multiplier seeder (Mangiras et al., Eqs. 5-6).
void seedStateAdaptive(LrState& state);

// Sharma et al. (TCAD 2020, Alg. 3) multiplicative scale factor:
//   max(1e-3, 1 - arc_slack / T)^k. Returns 1 when T <= 0.
float sharmaArcSlackFactor(float arc_slack, float T, bool power_phase);

// Updates state.lambda in place from each data arc's slack and previous phase.
// When state.hasTimingCache() is true and thread_pool has workers, splits
// vertices across threads once cached_vertices.size() >= kMinParallelVertices.
void updateLambdaSharmaArcSlack(LrState& state,
                                bool power_phase,
                                utl::ThreadPool* thread_pool = nullptr);

// STA-free timing graph view for KKT flow-balance projection (descending level
// order; each vertex owns contiguous in/out index ranges into state.lambda).
struct ProjectionTopology
{
  struct Vertex
  {
    int in_begin = 0;
    int in_end = 0;
    int out_begin = 0;
    int out_end = 0;
    bool is_endpoint = false;
  };
  std::vector<Vertex> vertices;
  std::vector<int> in_edges;
  std::vector<int> out_edges;
};

// Proportional reverse-topological flow projection (no STA): enforces
// sum(lambda_in(v)) = sum(lambda_out(v)) on internal vertices while preserving
// each endpoint's incoming multiplier sum.
void projectFlowBalance(const ProjectionTopology& topo,
                        float floor,
                        std::vector<float>& lambda);

// Stateful wrapper reusing topology scratch buffers across LR iterations.
class FlowProjection
{
 public:
  void project(LrState& state);

 private:
  std::vector<sta::Vertex*> vertices_;
  ProjectionTopology topo_;
};

}  // namespace rsz
