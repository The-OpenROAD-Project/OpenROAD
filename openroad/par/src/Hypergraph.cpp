// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "Hypergraph.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <set>
#include <utility>
#include <vector>

#include "Utilities.h"
#include "utl/Logger.h"

namespace par {

Hypergraph::Hypergraph(
    const int vertex_dimensions,
    const int hyperedge_dimensions,
    const int placement_dimensions,
    const std::vector<std::vector<int>>& hyperedges,
    const std::vector<std::vector<float>>& vertex_weights,
    const std::vector<std::vector<float>>& hyperedge_weights,
    // fixed vertices
    const std::vector<int>& fixed_attr,  // the block id of fixed vertices.
    // community attribute
    const std::vector<int>& community_attr,
    // placement information
    const std::vector<std::vector<float>>& placement_attr,
    utl::Logger* logger)
    : num_vertices_(static_cast<int>(vertex_weights.size())),
      num_hyperedges_(static_cast<int>(hyperedge_weights.size())),
      vertex_dimensions_(vertex_dimensions),
      hyperedge_dimensions_(hyperedge_dimensions),
      vertex_weights_(vertex_weights),
      hyperedge_weights_(hyperedge_weights)
{
  // add hyperedge
  // hyperedges: each hyperedge is a set of vertices
  eptr_.push_back(0);
  for (const auto& hyperedge : hyperedges) {
    eind_.insert(eind_.end(), hyperedge.begin(), hyperedge.end());
    eptr_.push_back(static_cast<int>(eind_.size()));
  }

  // add vertex
  // create vertices from hyperedges
  std::vector<std::vector<int>> vertices(num_vertices_);
  for (int e = 0; e < num_hyperedges_; e++) {
    for (auto v : hyperedges[e]) {
      vertices[v].push_back(e);  // e is the hyperedge id
    }
  }

  vptr_.push_back(0);
  for (const auto& vertex : vertices) {
    vind_.insert(vind_.end(), vertex.begin(), vertex.end());
    vptr_.push_back(static_cast<int>(vind_.size()));
  }

  // fixed vertices
  fixed_vertex_flag_ = (fixed_attr.size() == num_vertices_);
  if (fixed_vertex_flag_) {
    fixed_attr_ = fixed_attr;
  }

  // community information
  community_flag_ = (community_attr.size() == num_vertices_);
  if (community_flag_) {
    community_attr_ = community_attr;
  }

  // placement information
  placement_flag_
      = (placement_dimensions > 0 && placement_attr.size() == num_vertices_);
  if (placement_flag_) {
    placement_dimensions_ = placement_dimensions;
    placement_attr_ = placement_attr;
  } else {
    placement_dimensions_ = 0;
  }

  logger_ = logger;
}

Hypergraph::Hypergraph(
    const int vertex_dimensions,
    const int hyperedge_dimensions,
    const int placement_dimensions,
    const std::vector<std::vector<int>>& hyperedges,
    const std::vector<std::vector<float>>& vertex_weights,
    const std::vector<std::vector<float>>& hyperedge_weights,
    // fixed vertices
    const std::vector<int>& fixed_attr,  // the block id of fixed vertices.
    // community attribute
    const std::vector<int>& community_attr,
    // placement information
    const std::vector<std::vector<float>>& placement_attr,
    // the type of each vertex
    const std::vector<VertexType>&
        vertex_types,  // except the original timing graph,
                       // users do not need to specify this
    // slack information
    const std::vector<float>& hyperedges_slack,
    const std::vector<std::set<int>>& hyperedges_arc_set,
    const std::vector<TimingPath>& timing_paths,
    utl::Logger* logger)
    : Hypergraph(vertex_dimensions,
                 hyperedge_dimensions,
                 placement_dimensions,
                 hyperedges,
                 vertex_weights,
                 hyperedge_weights,
                 fixed_attr,
                 community_attr,
                 placement_attr,
                 logger)
{
  // add vertex types
  vertex_types_ = vertex_types;

  // slack information
  if (hyperedges_slack.size() == num_hyperedges_
      && hyperedges_arc_set.size() == num_hyperedges_) {
    timing_flag_ = true;
    num_timing_paths_ = static_cast<int>(timing_paths.size());
    hyperedge_timing_attr_ = hyperedges_slack;
    hyperedge_arc_set_ = hyperedges_arc_set;
    // create the vertex Matrix which stores the paths incident to vertex
    std::vector<std::vector<int>> incident_paths(num_vertices_);
    vptr_p_.push_back(0);
    eptr_p_.push_back(0);
    for (int path_id = 0; path_id < num_timing_paths_; path_id++) {
      // view each path as a sequence of vertices
      const auto& timing_path = timing_paths[path_id].path;
      vind_p_.insert(vind_p_.end(), timing_path.begin(), timing_path.end());
      vptr_p_.push_back(static_cast<int>(vind_p_.size()));
      for (const int v : timing_path) {
        incident_paths[v].push_back(path_id);
      }
      // view each path as a sequence of hyperedge
      const auto& timing_arc = timing_paths[path_id].arcs;
      eind_p_.insert(eind_p_.end(), timing_arc.begin(), timing_arc.end());
      eptr_p_.push_back(static_cast<int>(eind_p_.size()));
      // add the timing attribute
      path_timing_attr_.push_back(timing_paths[path_id].slack);
    }
    pptr_v_.push_back(0);
    for (auto& paths : incident_paths) {
      pind_v_.insert(pind_v_.end(), paths.begin(), paths.end());
      pptr_v_.push_back(static_cast<int>(pind_v_.size()));
    }
  }
}

std::vector<float> Hypergraph::GetTotalVertexWeights() const
{
  std::vector<float> total_weight(vertex_dimensions_, 0.0);
  if (uniform_balance_) {
    const auto totals = GetWeightSums(1, {});
    for (int d = 0; d < vertex_dimensions_; ++d) {
      total_weight[d] = totals[d].ToDouble();
    }
    return total_weight;
  }
  for (auto& weight : vertex_weights_) {
    total_weight = total_weight + weight;
  }
  return total_weight;
}

std::vector<std::vector<float>> Hypergraph::GetUpperVertexBalance(
    int num_parts,
    float ub_factor,
    std::vector<float> base_balance) const
{
  if (HasUniformBalance(base_balance)) {
    return UniformLimits(num_parts,
                         100.0 + static_cast<double>(ub_factor) * num_parts);
  }
  const auto vertex_balance = GetTotalVertexWeights();
  for (auto& value : base_balance) {
    value += ub_factor * 0.01;
  }
  std::vector<std::vector<float>> upper_block_balance(num_parts,
                                                      vertex_balance);
  for (int i = 0; i < num_parts; i++) {
    upper_block_balance[i]
        = MultiplyFactor(upper_block_balance[i], base_balance[i]);
  }
  return upper_block_balance;
}

std::vector<std::vector<float>> Hypergraph::GetLowerVertexBalance(
    int num_parts,
    float ub_factor,
    std::vector<float> base_balance) const
{
  if (HasUniformBalance(base_balance)) {
    return UniformLimits(
        num_parts,
        std::max(0.0, 100.0 - static_cast<double>(ub_factor) * num_parts));
  }
  const auto vertex_balance = GetTotalVertexWeights();
  for (auto& value : base_balance) {
    value -= ub_factor * 0.01;
    value = std::max<double>(value, 0.0);
  }
  std::vector<std::vector<float>> lower_block_balance(num_parts,
                                                      vertex_balance);
  for (int i = 0; i < num_parts; i++) {
    lower_block_balance[i]
        = MultiplyFactor(lower_block_balance[i], base_balance[i]);
  }
  return lower_block_balance;
}

static bool isUniform(const std::vector<float>& base)
{
  if (base.empty()) {
    return false;
  }
  const float share = 1.0 / base.size();
  return std::ranges::all_of(base, [share](float x) { return x == share; });
}

void Hypergraph::SetBalanceMode(const std::vector<float>& base,
                                const std::vector<float>& scale)
{
  // A non-unit scale can produce equal shares after division.
  uniform_balance_ = isUniform(base) && std::ranges::all_of(scale, [](float x) {
                       return x == 1.0f;
                     });
}

bool Hypergraph::HasUniformBalance(const std::vector<float>& base) const
{
  return uniform_balance_ && isUniform(base);
}

// Grow a nonoverlapping expansion from smallest to largest. FastTwoSum
// recovers the exact rounding error when the larger operand is added first.
void Hypergraph::WeightSum::Add(double value)
{
  auto combine = [&value](double term) {
    if (std::abs(value) < std::abs(term)) {
      std::swap(value, term);
    }
    const double sum = value + term;
    const double error = term - (sum - value);
    value = sum;
    return error;
  };

  std::size_t kept = 0;
  for (double term : residuals) {
    const double error = combine(term);
    if (error != 0) {
      residuals[kept++] = error;
    }
  }
  residuals.resize(kept);
  const double error = combine(high);
  if (error != 0) {
    residuals.push_back(error);
  }
  high = value;
  if (high == 0 && !residuals.empty()) {
    high = residuals.back();
    residuals.pop_back();
  }
}

void Hypergraph::WeightSum::AddScaled(const WeightSum& other, double factor)
{
  auto add_product = [&](double term) {
    const double product = term * factor;
    Add(product);
    const double error = std::fma(term, factor, -product);
    if (error != 0) {
      Add(error);
    }
  };
  for (double term : other.residuals) {
    add_product(term);
  }
  add_product(other.high);
}

// Round the nonoverlapping expansion to the nearest double so float views
// do not depend on summation order or cluster grouping.
double Hypergraph::WeightSum::ToDouble() const
{
  double hi = high;
  double lo = 0;
  std::size_t i = residuals.size();
  while (i > 0) {
    const double term = residuals[--i];
    const double sum = hi + term;
    lo = term - (sum - hi);
    hi = sum;
    if (lo != 0) {
      break;
    }
  }
  if (i > 0
      && ((lo < 0 && residuals[i - 1] < 0)
          || (lo > 0 && residuals[i - 1] > 0))) {
    const double step = 2.0 * lo;
    const double next = hi + step;
    if (next - hi == step) {
      hi = next;
    }
  }
  return hi;
}

std::vector<Hypergraph::WeightSum> Hypergraph::GetWeightSums(
    int count,
    const std::vector<int>& ids) const
{
  std::vector<WeightSum> sums(static_cast<std::size_t>(count)
                              * vertex_dimensions_);
  std::size_t index = 0;
  for (int v = 0; v < num_vertices_; ++v) {
    const std::size_t block = ids.empty() ? 0 : ids[v];
    for (int d = 0; d < vertex_dimensions_; ++d) {
      auto& sum = sums[block * vertex_dimensions_ + d];
      if (cluster_weights_.empty()) {
        sum.Add(vertex_weights_[v][d]);
      } else {
        const auto& cluster = cluster_weights_[index++];
        for (double term : cluster.residuals) {
          sum.Add(term);
        }
        sum.Add(cluster.high);
      }
    }
  }
  return sums;
}

void Hypergraph::SetClusters(const Hypergraph& parent,
                             const std::vector<int>& ids)
{
  vertex_c_attr_.resize(num_vertices_);
  for (int v = 0; v < parent.GetNumVertices(); ++v) {
    vertex_c_attr_[ids[v]].push_back(v);
  }
  uniform_balance_ = parent.uniform_balance_;
  if (uniform_balance_) {
    cluster_weights_ = parent.GetWeightSums(num_vertices_, ids);
    std::size_t index = 0;
    for (auto& vertex : vertex_weights_) {
      for (int d = 0; d < vertex_dimensions_; ++d) {
        vertex[d] = cluster_weights_[index++].ToDouble();
      }
    }
  }
}

Matrix<float> Hypergraph::GetBlockBalance(
    int num_parts,
    const std::vector<int>& solution) const
{
  Matrix<float> blocks(num_parts, std::vector<float>(vertex_dimensions_));
  if (!uniform_balance_) {
    for (int v = 0; v < num_vertices_; ++v) {
      blocks[solution[v]] = blocks[solution[v]] + vertex_weights_[v];
    }
    return blocks;
  }
  const auto sums = GetWeightSums(num_parts, solution);
  std::size_t index = 0;
  for (auto& block : blocks) {
    for (float& weight : block) {
      weight = sums[index++].ToDouble();
    }
  }
  return blocks;
}

Matrix<float> Hypergraph::UniformLimits(int num_parts, double factor) const
{
  const auto totals = GetWeightSums(1, {});
  std::vector<float> limits(vertex_dimensions_);
  for (int d = 0; d < vertex_dimensions_; ++d) {
    limits[d] = totals[d].ToDouble() * factor / (100.0 * num_parts);
  }
  return Matrix<float>(num_parts, limits);
}

bool Hypergraph::IsUniformlyBalanced(int num_parts,
                                     const std::vector<int>& solution,
                                     float ub_factor) const
{
  const auto totals = GetWeightSums(1, {});
  const auto blocks = GetWeightSums(num_parts, solution);
  const double margin = static_cast<double>(ub_factor) * num_parts;
  std::size_t index = 0;
  for (int i = 0; i < num_parts; ++i) {
    for (const auto& total : totals) {
      // Compare 100 * (k * block - total) to +/- k * ub_factor * total
      // without rounding a quotient or folding a small margin into 100.
      WeightSum delta;
      delta.AddScaled(blocks[index++], 100.0 * num_parts);
      delta.AddScaled(total, -100);
      const bool below = delta.high < 0;
      delta.AddScaled(total, below ? std::min(margin, 100.0) : -margin);
      if (below ? delta.high < 0 : delta.high > 0) {
        return false;
      }
    }
  }
  return true;
}

void Hypergraph::ResetHyperedgeTimingAttr()
{
  std::ranges::fill(hyperedge_timing_attr_, std::numeric_limits<float>::max());
}

void Hypergraph::ResetPathTimingCost()
{
  path_timing_cost_.clear();
  path_timing_cost_.resize(GetNumTimingPaths());
}

void Hypergraph::ResetPathTimingSlack()
{
  path_timing_attr_.clear();
  path_timing_attr_.resize(GetNumTimingPaths());
}

}  // namespace par
