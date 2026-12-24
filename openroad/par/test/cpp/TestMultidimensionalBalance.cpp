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
