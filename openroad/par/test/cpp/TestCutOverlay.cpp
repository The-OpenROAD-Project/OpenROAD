// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/par/src/Coarsener.h"
#include "openroad/par/src/Evaluator.h"
#include "openroad/par/src/GreedyRefine.h"
#include "openroad/par/src/Hypergraph.h"
#include "openroad/par/src/ILPRefine.h"
#include "openroad/par/src/KWayFMRefine.h"
#include "openroad/par/src/KWayPMRefine.h"
#include "openroad/par/src/Multilevel.h"
#include "openroad/par/src/Partitioner.h"
#include "openroad/par/src/Utilities.h"
#include "utl/Logger.h"

namespace par {
namespace {

// Cut-overlay clustering must hand each cluster its own block when fixed
// vertices change the order of the clusters.
TEST(CutOverlayTest, KeepsFixedVertices)
{
  constexpr int kNumParts = 2;
  utl::Logger logger;
  // A chain of four vertices. The first is fixed to block 1 and the last to
  // block 0, so grouping by fixed block reverses the order of the clusters.
  auto hgraph
      = std::make_shared<Hypergraph>(1,
                                     1,
                                     0,
                                     Matrix<int>{{0, 1}, {1, 2}, {2, 3}},
                                     Matrix<float>{{1}, {1}, {1}, {1}},
                                     Matrix<float>{{1}, {1}, {1}},
                                     std::vector<int>{1, -1, -1, 0},
                                     std::vector<int>{},
                                     Matrix<float>{},
                                     &logger);
  auto evaluator = std::make_shared<GoldenEvaluator>(kNumParts,
                                                     std::vector<float>{1},
                                                     std::vector<float>{1},
                                                     std::vector<float>{},
                                                     0,
                                                     0,
                                                     0,
                                                     0,
                                                     0,
                                                     hgraph,
                                                     &logger);
  auto coarsener = std::make_shared<Coarsener>(kNumParts,
                                               200,
                                               1,
                                               1,
                                               1.6,
                                               1,
                                               0.0001,
                                               std::vector<float>{4},
                                               0,
                                               CoarsenOrder::kRandom,
                                               evaluator,
                                               &logger);
  const MultilevelPartitioner partitioner(
      kNumParts,
      true,
      1,
      1,
      0,  // num_vertices_threshold_ilp: never replace the solution with ILP
      0,  // max_num_vcycle: only run cut-overlay clustering
      1,
      0,
      1,
      coarsener,
      std::make_shared<Partitioner>(kNumParts, 0, evaluator, &logger),
      std::make_shared<KWayFMRefine>(
          kNumParts, 1, 0, 0, 4, 25, evaluator, &logger),
      std::make_shared<KWayPMRefine>(
          kNumParts, 1, 0, 0, 4, 25, evaluator, &logger),
      std::make_shared<GreedyRefine>(kNumParts, 1, 0, 0, 4, evaluator, &logger),
      std::make_shared<IlpRefine>(kNumParts, 1, 0, 0, 4, evaluator, &logger),
      evaluator,
      &logger);

  Partitions solution{1, 1, 0, 0};
  partitioner.VcycleRefinement(
      hgraph, Matrix<float>{{2}, {2}}, Matrix<float>{{2}, {2}}, solution);

  EXPECT_EQ(solution, (Partitions{1, 1, 0, 0}));
}

}  // namespace
}  // namespace par
