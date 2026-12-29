// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <random>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "neighbors.h"
#include "odb/geom.h"

namespace pdr {
namespace {

using odb::Point;
using std::vector;
using Neighbors = vector<int>;

vector<Neighbors> unpackNeighbors(const FlatNeighbors& flat, const int count)
{
  vector<Neighbors> out(count);
  for (int i = 0; i < count; ++i) {
    out[i].assign(flat.adj.begin() + flat.offsets[i],
                  flat.adj.begin() + flat.offsets[i + 1]);
  }
  return out;
}

vector<Neighbors> getNearestNeighbors(const vector<Point>& pts)
{
  FlatNeighbors flat;
  getNearestNeighborsFlat(pts, flat);
  return unpackNeighbors(flat, static_cast<int>(pts.size()));
}

// Reference definition: coincident points link to the lowest indexed
// point at their location and other pairs are neighbors when their
// closed bounding box holds no other location.
vector<Neighbors> bruteForceNeighbors(const vector<Point>& pts)
{
  const int count = pts.size();
  vector<int> rep(count);
  for (int i = 0; i < count; ++i) {
    rep[i] = std::ranges::find(pts, pts[i]) - pts.begin();
  }

  vector<Neighbors> neighbors(count);
  for (int i = 0; i < count; ++i) {
    if (rep[i] != i) {
      neighbors[i].push_back(rep[i]);
      neighbors[rep[i]].push_back(i);
    }
  }
  for (int i = 0; i < count; ++i) {
    for (int j = 0; j < count; ++j) {
      if (i == j || rep[i] != i || rep[j] != j) {
        continue;
      }
      const odb::Rect bbox(pts[i], pts[j]);
      bool empty = true;
      for (int k = 0; k < count && empty; ++k) {
        if (k != i && k != j && rep[k] == k && bbox.intersects(pts[k])) {
          empty = false;
        }
      }
      if (empty) {
        neighbors[i].push_back(j);
      }
    }
  }
  for (Neighbors& pt_neighbors : neighbors) {
    std::ranges::sort(pt_neighbors);
  }
  return neighbors;
}

size_t countEntries(const vector<Neighbors>& neighbors)
{
  size_t count = 0;
  for (const Neighbors& pt_neighbors : neighbors) {
    count += pt_neighbors.size();
  }
  return count;
}

TEST(Neighbors, MatchesBruteForceWithTies)
{
  std::mt19937 rng(1);  // NOLINT(bugprone-random-generator-seed)
  for (int trial = 0; trial < 20000; ++trial) {
    const int count = 1 + rng() % 14;
    const int x_range = 1 + rng() % 6;
    const int y_range = 1 + rng() % 6;
    vector<Point> pts;
    pts.reserve(count);
    for (int i = 0; i < count; ++i) {
      pts.emplace_back(rng() % x_range, rng() % y_range);
    }
    ASSERT_EQ(getNearestNeighbors(pts), bruteForceNeighbors(pts))
        << "trial " << trial;
  }
}

TEST(Neighbors, MatchesBruteForceGeneralPosition)
{
  std::mt19937 rng(2);  // NOLINT(bugprone-random-generator-seed)
  for (int trial = 0; trial < 500; ++trial) {
    const int count = 2 + rng() % 60;
    vector<int> xs(count);
    vector<int> ys(count);
    for (int i = 0; i < count; ++i) {
      xs[i] = i;
      ys[i] = i;
    }
    std::shuffle(xs.begin(), xs.end(), rng);
    std::shuffle(ys.begin(), ys.end(), rng);
    vector<Point> pts;
    pts.reserve(count);
    for (int i = 0; i < count; ++i) {
      pts.emplace_back(xs[i] * 7, ys[i] * 3);
    }
    ASSERT_EQ(getNearestNeighbors(pts), bruteForceNeighbors(pts))
        << "trial " << trial;
  }
}

TEST(Neighbors, CollinearOnlyLinksAdjacent)
{
  constexpr int kCount = 1000;
  vector<Point> vertical;
  vector<Point> horizontal;
  for (int i = 0; i < kCount; ++i) {
    vertical.emplace_back(5, (i * 37) % kCount);
    horizontal.emplace_back((i * 37) % kCount, 5);
  }
  EXPECT_EQ(countEntries(getNearestNeighbors(vertical)), 2 * (kCount - 1));
  EXPECT_EQ(countEntries(getNearestNeighbors(horizontal)), 2 * (kCount - 1));
}

TEST(Neighbors, GridOnlyLinksOrthogonal)
{
  constexpr int kSide = 50;
  vector<Point> pts;
  for (int x = 0; x < kSide; ++x) {
    for (int y = 0; y < kSide; ++y) {
      pts.emplace_back(x * 10, y * 20);
    }
  }
  EXPECT_EQ(countEntries(getNearestNeighbors(pts)),
            2 * 2 * kSide * (kSide - 1));
}

TEST(Neighbors, ColumnBesideStaircase)
{
  // A column of points with a staircase descending to its right.  Each
  // staircase point only sees the column point in its row.
  constexpr int kCount = 500;
  vector<Point> pts;
  pts.reserve(2 * static_cast<size_t>(kCount));
  for (int i = 0; i < kCount; ++i) {
    pts.emplace_back(0, i);
  }
  for (int i = 0; i < kCount; ++i) {
    pts.emplace_back(1 + i, kCount - 1 - i);
  }
  const vector<Neighbors> neighbors = getNearestNeighbors(pts);
  EXPECT_EQ(countEntries(neighbors), 2 * (kCount - 1) * 3 + 2);
  for (int i = 0; i < kCount; ++i) {
    for (const int neighbor : neighbors[kCount + i]) {
      EXPECT_TRUE(neighbor >= kCount || neighbor == kCount - 1 - i);
    }
  }
}

TEST(Neighbors, CoincidentPointsLinkToFirst)
{
  const vector<Point> pts{{3, 3}, {0, 0}, {3, 3}, {3, 3}, {6, 6}};
  const vector<Neighbors> expected{{1, 2, 3, 4}, {0}, {0}, {0}, {0}};
  EXPECT_EQ(getNearestNeighbors(pts), expected);
}

TEST(Neighbors, SinglePoint)
{
  EXPECT_EQ(getNearestNeighbors({{4, 2}}), vector<Neighbors>{{}});
}

TEST(Neighbors, MatchesBruteForceAcrossRowMaxTreeBoundary)
{
  // Exercise LinearRowMax (> 64 points), the 32/33 row boundary, RowMaxTree
  // with coordinate ties, and negative coordinates.
  std::mt19937 rng(3);  // NOLINT(bugprone-random-generator-seed)
  for (const auto [num_rows, count] :
       vector<std::pair<int, int>>{{20, 80}, {32, 57}, {33, 58}, {50, 75}}) {
    for (int trial = 0; trial < 20; ++trial) {
      vector<Point> pts;
      pts.reserve(count);
      // Guarantee every row in [0, num_rows) is present at least once.
      for (int row = 0; row < num_rows; ++row) {
        pts.emplace_back(static_cast<int>(rng() % 12) - 6, (row - 10) * 5);
      }
      for (int i = num_rows; i < count; ++i) {
        pts.emplace_back(static_cast<int>(rng() % 12) - 6,
                         (static_cast<int>(rng() % num_rows) - 10) * 5);
      }
      ASSERT_EQ(getNearestNeighbors(pts), bruteForceNeighbors(pts))
          << "num_rows=" << num_rows << " trial=" << trial;
    }
  }
}

TEST(Neighbors, FlatEmptyPreSortedAndBufferReuse)
{
  FlatNeighbors flat;

  // Large net (> 32 rows, > 64 points) with ties.
  std::mt19937 rng(4);  // NOLINT(bugprone-random-generator-seed)
  vector<Point> large_pts;
  large_pts.reserve(75);
  for (int i = 0; i < 75; ++i) {
    large_pts.emplace_back(static_cast<int>(rng() % 15),
                           static_cast<int>(rng() % 40));
  }
  getNearestNeighborsFlat(large_pts, flat);
  ASSERT_EQ(flat.offsets.size(), large_pts.size() + 1);
  EXPECT_EQ(unpackNeighbors(flat, static_cast<int>(large_pts.size())),
            bruteForceNeighbors(large_pts));

  // Shrink reuse into pre-sorted small net with coincident points.
  const vector<Point> sorted_pts{{0, 0}, {0, 5}, {2, 2}, {2, 2}, {4, 1}};
  getNearestNeighborsFlat(sorted_pts, flat);
  ASSERT_EQ(flat.offsets.size(), sorted_pts.size() + 1);
  EXPECT_EQ(unpackNeighbors(flat, static_cast<int>(sorted_pts.size())),
            bruteForceNeighbors(sorted_pts));

  // Empty reuse clears offsets/adj cleanly.
  const vector<Point> empty_pts;
  getNearestNeighborsFlat(empty_pts, flat);
  EXPECT_EQ(flat.offsets.size(), 1);
  EXPECT_EQ(flat.offsets[0], 0);
  EXPECT_TRUE(flat.adj.empty());

  // Grow back into a medium net.
  getNearestNeighborsFlat(large_pts, flat);
  EXPECT_EQ(unpackNeighbors(flat, static_cast<int>(large_pts.size())),
            bruteForceNeighbors(large_pts));
}

}  // namespace
}  // namespace pdr
