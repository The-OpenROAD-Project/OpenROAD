// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <memory>
#include <set>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/par/src/Evaluator.h"
#include "openroad/par/src/Hypergraph.h"
#include "openroad/par/src/KWayFMRefine.h"
#include "openroad/par/src/Refiner.h"
#include "openroad/par/src/Utilities.h"
#include "utl/Logger.h"

namespace par {
namespace {

class CutDelayRefiner : public KWayFMRefine
{
 public:
  using KWayFMRefine::KWayFMRefine;
  using Refiner::CalculatePathCost;
  using Refiner::CalculateVertexGain;
  using Refiner::FindNeighbors;
};

class CutDelayTest : public ::testing::Test
{
 protected:
  void SetUp() override { hgraph_ = MakeGraph({0, 1, 2, 3}); }

  HGraphPtr MakeGraph(const std::vector<int>& path)
  {
    return std::make_shared<Hypergraph>(
        1,
        1,
        0,
        Matrix<int>{{0, 1}, {1, 2}, {2, 3}, {0, 2}, {1, 3}},
        Matrix<float>{{1}, {1}, {1}, {1}},
        Matrix<float>{{0}, {0}, {0}, {2}, {2}},
        std::vector<int>{0, -1, -1, 1},
        std::vector<int>{},
        Matrix<float>{},
        std::vector<VertexType>{},
        std::vector<float>(5, 0.2f),
        std::vector<std::set<int>>{{0}, {1}, {2}, {3}, {4}},
        std::vector<TimingPath>{{path, {0, 1, 2}, 0.2f}},
        &logger_);
  }

  EvaluatorPtr MakeEvaluator(float delay,
                             float exponent = 2,
                             bool extra_delay_specified = true,
                             float path_timing_factor = 1,
                             float path_snaking_factor = 0)
  {
    auto evaluator = std::make_shared<GoldenEvaluator>(2,
                                                       std::vector<float>{1},
                                                       std::vector<float>{1},
                                                       std::vector<float>{},
                                                       0,
                                                       path_timing_factor,
                                                       path_snaking_factor,
                                                       exponent,
                                                       delay,
                                                       hgraph_,
                                                       &logger_,
                                                       extra_delay_specified);
    evaluator->InitializeTiming(hgraph_);
    return evaluator;
  }

  utl::Logger logger_;
  HGraphPtr hgraph_;
};

TEST_F(CutDelayTest, PenaltyUsesEveryBoundary)
{
  auto evaluator = MakeEvaluator(0.1f);
  EXPECT_FLOAT_EQ(evaluator->CalculatePathCost(0, hgraph_, {0, 0, 0, 0}), 0);
  EXPECT_NEAR(
      evaluator->CalculatePathCost(0, hgraph_, {0, 0, 1, 1}), 0.81, 1e-6);
  EXPECT_NEAR(evaluator->CalculatePathCost(0, hgraph_, {0, 1, 1, 0}), 2, 1e-6);
  EXPECT_NEAR(
      evaluator->CalculatePathCost(0, hgraph_, {0, 1, 0, 1}), 3.63, 1e-6);
  EXPECT_FLOAT_EQ(hgraph_->PathTimingSlack(0), 0.2f);
  EXPECT_NEAR(hgraph_->PathTimingCost(0), 0.64, 1e-6);

  evaluator = MakeEvaluator(0);
  EXPECT_NEAR(
      evaluator->CalculatePathCost(0, hgraph_, {0, 1, 0, 1}), 1.92, 1e-6);
}

TEST_F(CutDelayTest, CountsBlockVisitsAfterMove)
{
  hgraph_ = MakeGraph({1, 0, 1, 2, 1});
  constexpr float snaking_factor = 2;
  struct PathCase
  {
    int num_parts;
    float delay;
    bool specified = true;
  };
  const PathCase cases[] = {
      {.num_parts = 5, .delay = 0.1f},  // As many blocks as path vertices.
      {.num_parts = 6, .delay = 0.1f},
      {.num_parts = 2, .delay = 0.5f, .specified = false},
      {.num_parts = 2, .delay = 0.0f},
  };
  for (const auto& [num_parts, delay, specified] : cases) {
    SCOPED_TRACE(num_parts);
    SCOPED_TRACE(delay);
    auto evaluator = std::make_shared<GoldenEvaluator>(num_parts,
                                                       std::vector<float>{1},
                                                       std::vector<float>{1},
                                                       std::vector<float>{},
                                                       0,
                                                       1,
                                                       snaking_factor,
                                                       2,
                                                       delay,
                                                       hgraph_,
                                                       &logger_,
                                                       specified);
    evaluator->InitializeTiming(hgraph_);
    CutDelayRefiner refiner(
        num_parts, 2, 1, snaking_factor, 4, 25, evaluator, &logger_);
    const int last = num_parts - 1;
    const Partitions solution{0, last, 0, 1};
    const Partitions collapsed{0, 0, 0, 1};
    const Partitions merged{0, last, last, 1};
    const float cost = evaluator->CalculatePathCost(0, hgraph_, solution);
    EXPECT_FLOAT_EQ(refiner.CalculatePathCost(0, hgraph_, solution), cost);
    EXPECT_FLOAT_EQ(refiner.CalculatePathCost(0, hgraph_, collapsed, 1, last),
                    cost);
    EXPECT_FLOAT_EQ(refiner.CalculatePathCost(0, hgraph_, solution, 1, 0), 0);
    EXPECT_FLOAT_EQ(refiner.CalculatePathCost(0, hgraph_, solution, 2, last),
                    evaluator->CalculatePathCost(0, hgraph_, merged));
  }
}

TEST_F(CutDelayTest, DefaultExponentUsesCutDelay)
{
  auto evaluator = MakeEvaluator(0.1f, 1);
  EXPECT_NEAR(
      evaluator->CalculatePathCost(0, hgraph_, {0, 0, 1, 1}), 0.9, 1e-6);
  EXPECT_NEAR(
      evaluator->CalculatePathCost(0, hgraph_, {0, 1, 0, 1}), 3.3, 1e-6);
}

TEST_F(CutDelayTest, OmittedDelayOnlyAffectsStatistics)
{
  auto evaluator = MakeEvaluator(0.5f, 2, false);
  const Partitions solution{0, 1, 0, 1};
  EXPECT_FALSE(evaluator->HasExtraCutDelay());
  EXPECT_NEAR(evaluator->CalculatePathCost(0, hgraph_, solution), 1.92, 1e-6);
  EXPECT_NEAR(evaluator->GetPathTimingScore(0, hgraph_, 3), 0.64, 1e-6);
  EXPECT_EQ(
      evaluator->GetTimingCuts(hgraph_, solution).number_non2critical_path, 1);
}

TEST_F(CutDelayTest, MoveGainsMatchPartitionCost)
{
  auto evaluator = MakeEvaluator(0.5f);
  CutDelayRefiner refiner(2, 2, 1, 0, 4, 25, evaluator, &logger_);
  const Partitions solution{0, 1, 0, 1};
  const auto paths_cost = evaluator->GetPathsCost(hgraph_, solution);
  const auto net_degs = evaluator->GetNetDegrees(hgraph_, solution);
  const float before = evaluator->CutEvaluator(hgraph_, solution, false).cost;
  for (int v = 0; v < hgraph_->GetNumVertices(); v++) {
    Partitions moved = solution;
    moved[v] = 1 - solution[v];
    const auto gain = refiner.CalculateVertexGain(
        v, solution[v], moved[v], hgraph_, solution, paths_cost, net_degs);
    const float after = evaluator->CutEvaluator(hgraph_, moved, false).cost;
    EXPECT_NEAR(gain->GetGain(), before - after, 1e-5);
    EXPECT_FLOAT_EQ(
        refiner.CalculatePathCost(0, hgraph_, solution, v, moved[v]),
        evaluator->CalculatePathCost(0, hgraph_, moved));
  }
}

TEST_F(CutDelayTest, RefreshesDistantPathNeighbors)
{
  auto evaluator = MakeEvaluator(0.5f);
  CutDelayRefiner refiner(2, 2, 1, 0, 4, 25, evaluator, &logger_);
  const std::vector<bool> visited{true, false, false, false};
  const auto neighbors = refiner.FindNeighbors(hgraph_, 0, visited);
  EXPECT_NE(std::ranges::find(neighbors, 3), neighbors.end());
  const auto pair_neighbors = refiner.FindNeighbors(
      hgraph_, 0, visited, Partitions{0, 1, 0, 1}, {0, 1});
  EXPECT_NE(std::ranges::find(pair_neighbors, 3), pair_neighbors.end());
}

TEST_F(CutDelayTest, CountsCoarsenedPathOncePerMove)
{
  hgraph_ = MakeGraph({0, 1, 2, 1, 3});
  const Partitions solution{0, 1, 0, 1};
  const Partitions moved{0, 0, 0, 1};

  struct CostCase
  {
    const char* name;
    bool extra_delay_specified = true;
    float timing = 1;
    float snaking = 0;
  };
  const CostCase cases[] = {
      {.name = "omitted delay", .extra_delay_specified = false},
      {.name = "explicit delay"},
      {.name = "return penalty only", .timing = 0, .snaking = 1},
  };
  for (const auto& [name, specified, timing, snaking] : cases) {
    SCOPED_TRACE(name);
    auto evaluator = MakeEvaluator(0.5f, 2, specified, timing, snaking);
    CutDelayRefiner refiner(2, 2, timing, snaking, 4, 25, evaluator, &logger_);
    const auto gain = refiner.CalculateVertexGain(
        1,
        1,
        0,
        hgraph_,
        solution,
        evaluator->GetPathsCost(hgraph_, solution),
        evaluator->GetNetDegrees(hgraph_, solution));
    const float before = evaluator->CutEvaluator(hgraph_, solution, false).cost;
    const float after = evaluator->CutEvaluator(hgraph_, moved, false).cost;
    EXPECT_NEAR(gain->GetGain(), before - after, 1e-5);
  }
}

TEST_F(CutDelayTest, RefinementRespondsToCutDelay)
{
  const Partitions initial{0, 1, 0, 1};
  Partitions without_delay = initial;
  auto evaluator = MakeEvaluator(0);
  CutDelayRefiner refiner_without_delay(2, 2, 1, 0, 4, 25, evaluator, &logger_);
  refiner_without_delay.Refine(
      hgraph_, Matrix<float>{{3}, {3}}, Matrix<float>{{1}, {1}}, without_delay);
  EXPECT_EQ(without_delay, initial);

  Partitions with_delay = initial;
  evaluator = MakeEvaluator(0.5f);
  const float before = evaluator->CutEvaluator(hgraph_, initial, false).cost;
  CutDelayRefiner refiner_with_delay(2, 2, 1, 0, 4, 25, evaluator, &logger_);
  refiner_with_delay.Refine(
      hgraph_, Matrix<float>{{3}, {3}}, Matrix<float>{{1}, {1}}, with_delay);
  EXPECT_NE(with_delay, initial);
  EXPECT_EQ(with_delay.front(), 0);
  EXPECT_EQ(with_delay.back(), 1);
  EXPECT_LT(evaluator->CutEvaluator(hgraph_, with_delay, false).cost, before);
}

}  // namespace
}  // namespace par
