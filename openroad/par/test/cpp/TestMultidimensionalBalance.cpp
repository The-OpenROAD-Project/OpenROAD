// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/par/src/Coarsener.h"
#include "openroad/par/src/Evaluator.h"
#include "openroad/par/src/Hypergraph.h"
#include "openroad/par/src/Utilities.h"
#include "utl/Logger.h"

namespace par {
namespace {

TEST(BalanceTest, InclusiveBounds)
{
  const Matrix<float> limit{{100, 100, 100}};
  const Matrix<float> at_limit{{80, 100, 90}};
  const Matrix<float> over_limit{{80, 100, 110}};

  EXPECT_TRUE(at_limit <= limit);
  EXPECT_FALSE(over_limit.front() <= limit.front());
  EXPECT_FALSE(over_limit <= limit);
}

class MultidimensionalBalanceTest : public ::testing::Test
{
 protected:
  utl::Logger logger_;
  HGraphPtr graph_ = std::make_shared<Hypergraph>(
      2,
      1,
      0,
      Matrix<int>{{0, 1}, {2, 3}},
      Matrix<float>{{25, 60}, {25, 20}, {25, 15}, {25, 5}},
      Matrix<float>{{1}, {1}},
      std::vector<int>{},
      std::vector<int>{},
      Matrix<float>{},
      &logger_);
  EvaluatorPtr evaluator_
      = std::make_shared<GoldenEvaluator>(2,
                                          std::vector<float>{1},
                                          std::vector<float>{1, 1},
                                          std::vector<float>{},
                                          0,
                                          0,
                                          0,
                                          0,
                                          0,
                                          graph_,
                                          &logger_);
};

TEST_F(MultidimensionalBalanceTest, CheckEachDimension)
{
  // Both dimensions total 100. Each block must be in [25, 75].
  const std::vector<float> base{0.5f, 0.5f};
  EXPECT_FALSE(evaluator_->ConstraintAndCutEvaluator(
      graph_, {0, 0, 1, 1}, 25, base, {}));
  EXPECT_TRUE(evaluator_->ConstraintAndCutEvaluator(
      graph_, {0, 1, 0, 1}, 25, base, {}));
}

TEST_F(MultidimensionalBalanceTest, CheckSharesBeforeScaling)
{
  const std::vector<float> equal{0.5f, 0.5f};
  graph_->SetBalanceMode(equal, {1, 1});
  EXPECT_TRUE(graph_->HasUniformBalance(equal));
  EXPECT_FALSE(graph_->HasUniformBalance({0.25f, 0.75f}));

  // These shares also become 0.5 after scaling.
  graph_->SetBalanceMode({0.25f, 0.75f}, {0.5f, 1.5f});
  EXPECT_FALSE(graph_->HasUniformBalance(equal));
  graph_->SetBalanceMode(equal, {1, 2});
  EXPECT_FALSE(graph_->HasUniformBalance(equal));
}

TEST_F(MultidimensionalBalanceTest, BalanceSurvivesProjection)
{
  const Coarsener coarsener(2,
                            10,
                            2,
                            1,
                            2.0f,
                            1,
                            0.0f,
                            {10, 0x1p58f},
                            0,
                            CoarsenOrder::kDefault,
                            evaluator_,
                            &logger_);
  const auto check = [&](const Matrix<float>& weights,
                         float imbalance,
                         bool expected) {
    const std::vector<float> base{0.5f, 0.5f};
    const auto graph
        = std::make_shared<Hypergraph>(2,
                                       1,
                                       0,
                                       Matrix<int>{{0, 2}, {1, 3}, {0, 3}},
                                       weights,
                                       Matrix<float>{{1}, {1}, {1}},
                                       std::vector<int>{},
                                       std::vector<int>{},
                                       Matrix<float>{},
                                       &logger_);
    const auto grouped = coarsener.GroupVertices(graph, {{0, 2}});
    ASSERT_EQ(grouped->GetNumVertices(), 3);
    const Partitions clusters{0, 0, 1};
    Partitions projected(4, -1);
    for (int i = 0; i < grouped->GetNumVertices(); ++i) {
      for (int v : grouped->GetVertexCAttr(i)) {
        projected[v] = clusters[i];
      }
    }
    ASSERT_EQ(projected, (Partitions{0, 0, 0, 1}));
    EXPECT_EQ(graph->GetTotalVertexWeights(), grouped->GetTotalVertexWeights());
    EXPECT_EQ(graph->GetUpperVertexBalance(2, imbalance, base),
              grouped->GetUpperVertexBalance(2, imbalance, base));
    EXPECT_EQ(graph->GetLowerVertexBalance(2, imbalance, base),
              grouped->GetLowerVertexBalance(2, imbalance, base));
    EXPECT_EQ(evaluator_->GetBlockBalance(graph, projected),
              evaluator_->GetBlockBalance(grouped, clusters));
    EXPECT_EQ(evaluator_->ConstraintAndCutEvaluator(
                  graph, projected, imbalance, base, {}),
              expected);
    EXPECT_EQ(evaluator_->ConstraintAndCutEvaluator(
                  grouped, clusters, imbalance, base, {}),
              expected);
  };

  check({{0.1f, 1}, {0.2f, 1}, {4.9f, 1}, {4.8f, 3}}, 2, true);
  check({{0.1f, 1}, {4.9f, 1}, {0.2f, 1}, {4.8f, 3}}, 2, true);
  // At 2^24 a single unit can disappear in a float cluster or block sum.
  check({{1, 1}, {1, 0}, {1, 0x1p24f}, {3, 0x1p24f}}, 0, false);
  check({{1, 1}, {1, 0x1p24f}, {1, 1}, {3, 16777218}}, 0, true);
  // Keep the low-order terms even when they are inside a cluster.
  constexpr float large = 0x1p53f;
  check({{1, 1}, {1, large}, {1, 1}, {3, large}}, 0, false);
  check({{1, 1}, {1, 1}, {1, large}, {3, large}}, 0, false);
  check({{1, 1}, {1, 0}, {1, large}, {3, large}}, 0, false);
  check({{1, 1}, {1, 0}, {1, 13 * large}, {3, 12 * large}}, 2, false);
  check({{1, 0}, {1, 0}, {1, 13 * large}, {3, 12 * large}}, 2, true);
}

TEST_F(MultidimensionalBalanceTest, RetainSmallTermsAcrossLevels)
{
  const Coarsener coarsener(2,
                            10,
                            2,
                            1,
                            2.0f,
                            1,
                            0.0f,
                            {10, 0x1p125f},
                            0,
                            CoarsenOrder::kDefault,
                            evaluator_,
                            &logger_);
  const auto check = [&](float unit, bool expected) {
    // Adding the two units after 2^53 loses them even in a single correction.
    constexpr float high = 0x1p120f;
    constexpr float middle = 0x1p53f;
    const Matrix<float> weights{
        {1, high},
        {1, middle},
        {1, unit},
        {1, unit},
        {2, high},
        {2, middle},
    };
    const auto graph
        = std::make_shared<Hypergraph>(2,
                                       1,
                                       0,
                                       Matrix<int>{{0, 4}, {1, 5}, {2, 3}},
                                       weights,
                                       Matrix<float>{{1}, {1}, {1}},
                                       std::vector<int>{},
                                       std::vector<int>{},
                                       Matrix<float>{},
                                       &logger_);
    const auto grouped = coarsener.GroupVertices(graph, {{0, 2, 3}});
    ASSERT_EQ(grouped->GetNumVertices(), 4);
    const auto nested = coarsener.GroupVertices(grouped, {{0, 1}, {2, 3}});
    ASSERT_EQ(nested->GetNumVertices(), 2);
    const std::vector<float> base{0.5f, 0.5f};
    EXPECT_EQ(evaluator_->ConstraintAndCutEvaluator(
                  graph, {0, 0, 0, 0, 1, 1}, 0, base, {}),
              expected);
    EXPECT_EQ(evaluator_->ConstraintAndCutEvaluator(
                  grouped, {0, 0, 1, 1}, 0, base, {}),
              expected);
    EXPECT_EQ(
        evaluator_->ConstraintAndCutEvaluator(nested, {0, 1}, 0, base, {}),
        expected);
  };
  check(0, true);
  check(1, false);
}

TEST_F(MultidimensionalBalanceTest, FloatViewsSurviveHalfUlpResiduals)
{
  const Coarsener coarsener(2,
                            10,
                            2,
                            1,
                            2.0f,
                            1,
                            0.0f,
                            {0x1p58f},
                            0,
                            CoarsenOrder::kDefault,
                            evaluator_,
                            &logger_);
  const Matrix<float> order1{
      {0x1p29f},
      {1.0f},
      {0x1p-24f},
      {0x1p53f},
      {0x1p29f},
      {1.0f},
      {0x1p-24f},
      {0x1p53f},
  };
  const Matrix<float> order2{
      {0x1p53f},
      {0x1p29f},
      {0x1p-24f},
      {1.0f},
      {0x1p53f},
      {0x1p29f},
      {0x1p-24f},
      {1.0f},
  };
  const auto make_graph = [&](const Matrix<float>& weights) {
    return std::make_shared<Hypergraph>(
        1,
        1,
        0,
        Matrix<int>{{0, 3}, {1, 2}, {4, 7}, {5, 6}},
        weights,
        Matrix<float>{{1}, {1}, {1}, {1}},
        std::vector<int>{},
        std::vector<int>{},
        Matrix<float>{},
        &logger_);
  };
  const auto g1 = make_graph(order1);
  const auto g2 = make_graph(order2);
  const auto grouped1
      = coarsener.GroupVertices(g1, {{0, 3}, {1, 2}, {4, 7}, {5, 6}});
  ASSERT_EQ(grouped1->GetNumVertices(), 4);
  const std::vector<float> base{0.5f, 0.5f};
  const Partitions flat_sol{0, 0, 0, 0, 1, 1, 1, 1};
  const Partitions grouped_sol{0, 0, 1, 1};

  EXPECT_EQ(g1->GetTotalVertexWeights(), g2->GetTotalVertexWeights());
  EXPECT_EQ(g1->GetTotalVertexWeights(), grouped1->GetTotalVertexWeights());
  EXPECT_EQ(g1->GetUpperVertexBalance(2, 0, base),
            g2->GetUpperVertexBalance(2, 0, base));
  EXPECT_EQ(g1->GetUpperVertexBalance(2, 0, base),
            grouped1->GetUpperVertexBalance(2, 0, base));
  EXPECT_EQ(g1->GetLowerVertexBalance(2, 0, base),
            grouped1->GetLowerVertexBalance(2, 0, base));
  EXPECT_EQ(evaluator_->GetBlockBalance(g1, flat_sol),
            evaluator_->GetBlockBalance(g2, flat_sol));
  EXPECT_EQ(evaluator_->GetBlockBalance(g1, flat_sol),
            evaluator_->GetBlockBalance(grouped1, grouped_sol));
  EXPECT_TRUE(evaluator_->ConstraintAndCutEvaluator(g1, flat_sol, 0, base, {}));
  EXPECT_TRUE(evaluator_->ConstraintAndCutEvaluator(
      grouped1, grouped_sol, 0, base, {}));

  // Verify k = 3 lower-bound-only violation and passing margin.
  const auto g3 = std::make_shared<Hypergraph>(1,
                                               1,
                                               0,
                                               Matrix<int>{{0, 1}, {1, 2}},
                                               Matrix<float>{{3}, {3}, {2}},
                                               Matrix<float>{{1}, {1}},
                                               std::vector<int>{},
                                               std::vector<int>{},
                                               Matrix<float>{},
                                               &logger_);
  const GoldenEvaluator eval3(3, {1}, {1}, {}, 0, 0, 0, 0, 0, g3, &logger_);
  const std::vector<float> base3(3, 1.0 / 3);
  EXPECT_FALSE(eval3.ConstraintAndCutEvaluator(g3, {0, 1, 2}, 5, base3, {}));
  EXPECT_TRUE(eval3.ConstraintAndCutEvaluator(g3, {0, 1, 2}, 10, base3, {}));
}

TEST_F(MultidimensionalBalanceTest, RejectOverweightMerge)
{
  // Only vertices 2 and 3 can merge. Vertices 0 and 1 would weigh {50, 80}.
  const Coarsener coarsener(2,
                            10,
                            2,
                            1,
                            2.0f,
                            1,
                            0.0f,
                            {60, 75},
                            0,
                            CoarsenOrder::kDefault,
                            evaluator_,
                            &logger_);
  const auto hierarchy = coarsener.LazyFirstChoice(graph_);
  EXPECT_EQ(hierarchy.back()->GetNumVertices(), 3);
}

}  // namespace
}  // namespace par
