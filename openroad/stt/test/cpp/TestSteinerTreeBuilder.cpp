// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdlib>
#include <random>
#include <stdexcept>
#include <vector>

#include "gtest/gtest.h"
#include "stt/SteinerTreeBuilder.h"
#include "stt/pd.h"
#include "utl/Logger.h"

namespace stt {
namespace {

using std::vector;

struct Net
{
  vector<int> x;
  vector<int> y;
};

// Eleven pins, driver 0.  Prim-Dijkstra at alpha 0.3 returns a tree that
// checkTree rejects.
Net rejectedByCheckTree()
{
  return {
      .x = {0, 9, 1, 12, 14, 15, 2, 4, 19, 0, 15},
      .y = {10, 2, 17, 14, 6, 12, 14, 14, 3, 9, 0},
  };
}

// Prim-Dijkstra at alpha 0.3 returns a valid tree that is longer than the
// Steiner tree for these pins.
Net primDijkstraLongerThanFlute()
{
  return {.x = {10, 50, 10, 90, 40}, .y = {30, 10, 10, 50, 90}};
}

int treeLength(const Tree& tree)
{
  int length = 0;
  for (const Branch& branch : tree.branch) {
    const Branch& neighbor = tree.branch[branch.n];
    length += std::abs(branch.x - neighbor.x) + std::abs(branch.y - neighbor.y);
  }
  return length;
}

void expectSameTree(const Tree& actual, const Tree& expected)
{
  ASSERT_EQ(actual.deg, expected.deg);
  ASSERT_EQ(actual.length, expected.length);
  ASSERT_EQ(actual.branchCount(), expected.branchCount());
  for (int i = 0; i < actual.branchCount(); ++i) {
    EXPECT_EQ(actual.branch[i].x, expected.branch[i].x);
    EXPECT_EQ(actual.branch[i].y, expected.branch[i].y);
    EXPECT_EQ(actual.branch[i].n, expected.branch[i].n);
  }
}

class SteinerTreeBuilderTest : public ::testing::Test
{
 protected:
  utl::Logger logger_;
  SteinerTreeBuilder builder_{&logger_};
};

TEST_F(SteinerTreeBuilderTest, ZeroAlphaIsFlute)
{
  const Net net = primDijkstraLongerThanFlute();
  const Tree tree = builder_.makeSteinerTree(net.x, net.y, 0, 0.0f);
  expectSameTree(tree, builder_.flute(net.x, net.y, 3));
}

TEST_F(SteinerTreeBuilderTest, PositiveAlphaIsPrimDijkstra)
{
  const Net net = primDijkstraLongerThanFlute();
  const Tree pd = pdr::primDijkstra(net.x, net.y, 0, 0.3f, &logger_);
  ASSERT_TRUE(builder_.checkTree(pd));

  const Tree tree = builder_.makeSteinerTree(net.x, net.y, 0, 0.3f);
  expectSameTree(tree, pd);
  EXPECT_GT(tree.length, builder_.flute(net.x, net.y, 3).length);
}

TEST_F(SteinerTreeBuilderTest, DefaultAlphaSelectsBuilder)
{
  const Net net = primDijkstraLongerThanFlute();
  builder_.setAlpha(0.0f);
  expectSameTree(builder_.makeSteinerTree(net.x, net.y, 0),
                 builder_.flute(net.x, net.y, 3));

  builder_.setAlpha(0.3f);
  expectSameTree(builder_.makeSteinerTree(net.x, net.y, 0),
                 pdr::primDijkstra(net.x, net.y, 0, 0.3f, &logger_));
}

TEST_F(SteinerTreeBuilderTest, RejectedPrimDijkstraFallsBackToFlute)
{
  const Net net = rejectedByCheckTree();
  const Tree pd = pdr::primDijkstra(net.x, net.y, 0, 0.3f, &logger_);
  ASSERT_FALSE(builder_.checkTree(pd));

  const Tree tree = builder_.makeSteinerTree(net.x, net.y, 0, 0.3f);
  expectSameTree(tree, builder_.flute(net.x, net.y, 3));
  EXPECT_TRUE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, TwoPinNet)
{
  const vector<int> x = {10, 40};
  const vector<int> y = {20, 60};
  for (const float alpha : {0.0f, 0.3f}) {
    const Tree tree = builder_.makeSteinerTree(x, y, 0, alpha);
    EXPECT_EQ(tree.deg, 2);
    EXPECT_EQ(tree.length, 70);
    EXPECT_EQ(treeLength(tree), 70);
  }
}

// Degree 9 is the largest handled by the lookup table.
TEST_F(SteinerTreeBuilderTest, NinePinGrid)
{
  vector<int> x;
  vector<int> y;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      x.push_back(i * 10);
      y.push_back(j * 10);
    }
  }
  for (const float alpha : {0.0f, 0.3f}) {
    const Tree tree = builder_.makeSteinerTree(x, y, 4, alpha);
    EXPECT_EQ(tree.deg, 9);
    EXPECT_EQ(tree.length, 80);
    EXPECT_EQ(treeLength(tree), 80);
    EXPECT_TRUE(builder_.checkTree(tree));
  }
}

TEST_F(SteinerTreeBuilderTest, CheckTreeRejectsCrossingBranches)
{
  // (0,5)-(10,5) crosses (5,0)-(5,10) and they share no corner.
  Tree tree;
  tree.deg = 4;
  tree.length = 20;
  tree.branch = {
      {.x = 0, .y = 5, .n = 1},
      {.x = 10, .y = 5, .n = 1},
      {.x = 5, .y = 0, .n = 3},
      {.x = 5, .y = 10, .n = 3},
  };
  EXPECT_FALSE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, CheckTreeAcceptsBranchesSharingCorner)
{
  Tree tree;
  tree.deg = 3;
  tree.length = 20;
  tree.branch = {
      {.x = 0, .y = 0, .n = 1},
      {.x = 10, .y = 0, .n = 1},
      {.x = 10, .y = 10, .n = 1},
  };
  EXPECT_TRUE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, CheckTreeSkipsHighFanout)
{
  Tree tree;
  tree.deg = 101;
  tree.length = 20;
  tree.branch = {
      {.x = 0, .y = 5, .n = 1},
      {.x = 10, .y = 5, .n = 1},
      {.x = 5, .y = 0, .n = 3},
      {.x = 5, .y = 10, .n = 3},
  };
  EXPECT_TRUE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, PrimDijkstraSingleAndTwoPinDrivers)
{
  const Tree one = pdr::primDijkstra({15}, {25}, 0, 0.3f, &logger_);
  ASSERT_EQ(one.deg, 1);
  ASSERT_EQ(one.length, 0);
  ASSERT_EQ(one.branchCount(), 1);
  EXPECT_EQ(one.branch[0].x, 15);
  EXPECT_EQ(one.branch[0].y, 25);
  EXPECT_EQ(one.branch[0].n, 0);

  const vector<int> x = {10, 40};
  const vector<int> y = {20, 60};
  for (const int driver : {0, 1}) {
    const Tree two = pdr::primDijkstra(x, y, driver, 0.3f, &logger_);
    ASSERT_EQ(two.deg, 2);
    EXPECT_EQ(two.length, 70);
    EXPECT_EQ(treeLength(two), 70);
    ASSERT_EQ(two.branchCount(), 2);
    EXPECT_EQ(two.branch[driver].n, driver);
    EXPECT_EQ(two.branch[1 - driver].n, driver);
  }

  const Tree coincident
      = pdr::primDijkstra({10, 10}, {20, 20}, 1, 0.3f, &logger_);
  EXPECT_EQ(coincident.deg, 2);
  EXPECT_EQ(coincident.length, 0);
  EXPECT_EQ(coincident.branch[1].n, 1);
  EXPECT_EQ(coincident.branch[0].n, 1);
}

void expectValidDegree3Tree(const Tree& tree,
                            const vector<int>& x,
                            const vector<int>& y,
                            const int driver_index)
{
  const int pin_count = static_cast<int>(x.size());
  const int node_count = tree.branchCount();
  EXPECT_EQ(tree.deg, pin_count);
  EXPECT_EQ(treeLength(tree), tree.length);
  ASSERT_GE(node_count, pin_count);
  EXPECT_EQ(tree.branch[driver_index].n, driver_index);
  for (int i = 0; i < pin_count; ++i) {
    EXPECT_EQ(tree.branch[i].x, x[i]);
    EXPECT_EQ(tree.branch[i].y, y[i]);
  }
  vector<int> degree(node_count, 0);
  for (int i = 0; i < node_count; ++i) {
    const int parent = tree.branch[i].n;
    ASSERT_GE(parent, 0);
    ASSERT_LT(parent, node_count);
    if (parent != i) {
      ++degree[i];
      ++degree[parent];
    }
    // Every node must reach driver_index in at most node_count steps (connected
    // and acyclic).
    int node = i;
    int steps = 0;
    while (node != driver_index && steps < node_count) {
      node = tree.branch[node].n;
      ++steps;
    }
    EXPECT_EQ(node, driver_index) << "node " << i << " does not reach driver";
  }
  for (const int deg : degree) {
    EXPECT_LE(deg, 3);
  }
}

TEST_F(SteinerTreeBuilderTest, PrimDijkstraRejectsInvalidDriverIndex)
{
  EXPECT_THROW(pdr::primDijkstra({10}, {20}, -1, 0.3f, &logger_),
               std::runtime_error);
  EXPECT_THROW(pdr::primDijkstra({10}, {20}, 1, 0.3f, &logger_),
               std::runtime_error);
  EXPECT_THROW(pdr::primDijkstra({10, 20}, {30, 40}, -1, 0.3f, &logger_),
               std::runtime_error);
  EXPECT_THROW(pdr::primDijkstra({10, 20}, {30, 40}, 2, 0.3f, &logger_),
               std::runtime_error);
  EXPECT_THROW(pdr::primDijkstra({10, 20, 30}, {40, 50, 60}, 3, 0.3f, &logger_),
               std::runtime_error);
}

TEST_F(SteinerTreeBuilderTest, PrimDijkstraEqualGainTieBreak)
{
  // Triggers equal (gain, steiner_point) heap ties during steinerize.
  const vector<int> x = {1, 2, 3, 4, 0, 1, 0, 0, 4, 3, 2, 3, 5, 13, 12};
  const vector<int> y = {5, 5, 5, 5, 3, 1, 5, 2, 1, 4, 0, 4, 4, 4, 7};
  const Tree tree = pdr::primDijkstra(x, y, 8, 0.3f, &logger_);
  const Tree expected{
      .deg = 15,
      .length = 29,
      .branch = {
          {.x = 1, .y = 5, .n = 6},
          {.x = 2, .y = 5, .n = 0},
          {.x = 3, .y = 5, .n = 1},
          {.x = 4, .y = 5, .n = 16},
          {.x = 0, .y = 3, .n = 7},
          {.x = 1, .y = 1, .n = 17},
          {.x = 0, .y = 5, .n = 4},
          {.x = 0, .y = 2, .n = 5},
          {.x = 4, .y = 1, .n = 8},
          {.x = 3, .y = 4, .n = 16},
          {.x = 2, .y = 0, .n = 17},
          {.x = 3, .y = 4, .n = 9},
          {.x = 5, .y = 4, .n = 18},
          {.x = 13, .y = 4, .n = 15},
          {.x = 12, .y = 7, .n = 15},
          {.x = 12, .y = 4, .n = 12},
          {.x = 4, .y = 4, .n = 18},
          {.x = 2, .y = 1, .n = 8},
          {.x = 4, .y = 4, .n = 8},
      },
  };
  expectSameTree(tree, expected);
}

TEST_F(SteinerTreeBuilderTest, PrimDijkstraHighDegreeAndLargeNet)
{
  // Center pin surrounded by 6 neighbors forces multi-pass degree-4 splitting.
  const vector<int> star_x = {0, 10, -10, 0, 0, 5, -5};
  const vector<int> star_y = {0, 0, 0, 10, -10, 5, -5};
  const Tree star = pdr::primDijkstra(star_x, star_y, 0, 0.3f, &logger_);
  expectValidDegree3Tree(star, star_x, star_y, 0);

  // > 64 pins exercises small_vector heap spill across FlatGraph/IndexedHeap.
  std::mt19937 rng(5);  // NOLINT(bugprone-random-generator-seed)
  constexpr int kPinCount = 75;
  vector<int> x(kPinCount);
  vector<int> y(kPinCount);
  for (int i = 0; i < kPinCount; ++i) {
    x[i] = static_cast<int>(rng() % 50) * 10;
    y[i] = static_cast<int>(rng() % 45) * 10;
  }
  const Tree large = pdr::primDijkstra(x, y, 0, 0.3f, &logger_);
  expectValidDegree3Tree(large, x, y, 0);
}

TEST_F(SteinerTreeBuilderTest, CheckTreeEdgeCases)
{
  // Zero-length branch strictly inside a non-zero branch bbox is ignored.
  Tree with_zero_len;
  with_zero_len.deg = 3;
  with_zero_len.length = 20;
  with_zero_len.branch = {
      {.x = 0, .y = 0, .n = 1},
      {.x = 10, .y = 10, .n = 1},
      {.x = 5, .y = 5, .n = 2},
  };
  EXPECT_TRUE(builder_.checkTree(with_zero_len));

  // Collinear overlapping segments sharing only one axis (T-junction) fail.
  Tree t_junction;
  t_junction.deg = 4;
  t_junction.length = 20;
  t_junction.branch = {
      {.x = 0, .y = 5, .n = 1},
      {.x = 10, .y = 5, .n = 1},
      {.x = 5, .y = 5, .n = 3},
      {.x = 5, .y = 10, .n = 3},
  };
  EXPECT_FALSE(builder_.checkTree(t_junction));

  // 2D rects with interior overlap (no shared corner) fail.
  Tree interior_overlap;
  interior_overlap.deg = 4;
  interior_overlap.length = 40;
  interior_overlap.branch = {
      {.x = 0, .y = 0, .n = 1},
      {.x = 10, .y = 10, .n = 1},
      {.x = 5, .y = 5, .n = 3},
      {.x = 15, .y = 15, .n = 3},
  };
  EXPECT_FALSE(builder_.checkTree(interior_overlap));

  // > 64 non-zero branches exercises small_vector<RectEntry, 64> heap spill.
  Tree many_disjoint;
  many_disjoint.deg = 70;
  many_disjoint.length = 700;
  for (int i = 0; i < 70; ++i) {
    const int xlo = (69 - i) * 20;  // unsorted order
    many_disjoint.branch.push_back({.x = xlo, .y = 0, .n = i * 2 + 1});
    many_disjoint.branch.push_back({.x = xlo + 10, .y = 10, .n = i * 2 + 1});
  }
  EXPECT_TRUE(builder_.checkTree(many_disjoint));

  // Add a crossing branch inside the first box.
  many_disjoint.branch.push_back({.x = 5, .y = -5, .n = 141});
  many_disjoint.branch.push_back({.x = 5, .y = 15, .n = 141});
  EXPECT_FALSE(builder_.checkTree(many_disjoint));
}

}  // namespace
}  // namespace stt
