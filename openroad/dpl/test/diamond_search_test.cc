// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// DiamondVisited and DiamondQueue against the set and binary heap they
// replace in LegalSiteFinder::diamondSearch: every point, in the same
// order, for centers anywhere in a box, rows of two heights.

#include <cstdlib>
#include <functional>
#include <queue>
#include <random>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "DiamondSearch.h"
#include "gtest/gtest.h"
#include "infrastructure/Coordinates.h"

namespace dpl {
namespace {

struct Box
{
  GridX x_min;
  GridX x_max;
  GridY y_min;
  GridY y_max;
};

// The search loop with no site ever legal: every point of the box, in
// pop order.
template <typename Visited, typename Queue>
std::vector<GridPt> popOrder(Visited& visited,
                             Queue& queue,
                             const GridPt center,
                             const Box& box,
                             const std::function<int(GridPt)>& dist)
{
  const std::vector<GridPt> neighbors = {
      {GridX(-1), GridY(0)},
      {GridX(1), GridY(0)},
      {GridX(0), GridY(-1)},
      {GridX(0), GridY(1)},
  };
  std::vector<GridPt> order;
  int sequence = 0;
  queue.push(0, sequence++, center);
  while (!queue.empty()) {
    const GridPt nearest = queue.pop();
    order.push_back(nearest);
    for (const GridPt& offset : neighbors) {
      const GridPt neighbor = {nearest.x + offset.x, nearest.y + offset.y};
      if (visited.contains(neighbor)) {
        continue;
      }
      if (neighbor.x < box.x_min || neighbor.x > box.x_max
          || neighbor.y < box.y_min || neighbor.y > box.y_max) {
        continue;
      }
      visited.insert(neighbor);
      queue.push(dist(neighbor), sequence++, neighbor);
    }
  }
  return order;
}

class SetVisited
{
 public:
  explicit SetVisited(const GridPt center) { points_.insert(center); }
  bool contains(const GridPt& p) const { return points_.contains(p); }
  void insert(const GridPt& p) { points_.insert(p); }

 private:
  std::unordered_set<GridPt> points_;
};

class HeapQueue
{
 public:
  void push(const int distance, const int sequence, const GridPt& p)
  {
    heap_.push({distance, sequence, p});
  }
  bool empty() const { return heap_.empty(); }
  GridPt pop()
  {
    const GridPt p = heap_.top().p;
    heap_.pop();
    return p;
  }

 private:
  struct Entry
  {
    int distance;
    int sequence;
    GridPt p;
    bool operator>(const Entry& other) const
    {
      return std::tie(distance, sequence)
             > std::tie(other.distance, other.sequence);
    }
  };
  std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> heap_;
};

TEST(DiamondSearch, SameOrderAsSetAndHeap)
{
  constexpr int kSiteWidth = 54;
  constexpr int kRowCount = 40;
  // Rows of two heights, as in a hybrid-row design.
  std::vector<int> row_y(kRowCount + 2);
  for (int row = 1; row < row_y.size(); row++) {
    row_y[row] = row_y[row - 1] + ((row % 3 == 0) ? 405 : 270);
  }
  std::mt19937 rng(42);
  for (int trial = 0; trial < 200; trial++) {
    std::uniform_int_distribution<int> x_dist(0, 60);
    std::uniform_int_distribution<int> y_dist(0, kRowCount);
    int x0 = x_dist(rng);
    int x1 = x_dist(rng);
    int y0 = y_dist(rng);
    int y1 = y_dist(rng);
    const Box box{GridX(std::min(x0, x1)),
                  GridX(std::max(x0, x1)),
                  GridY(std::min(y0, y1)),
                  GridY(std::max(y0, y1))};
    const GridPt center{GridX(std::uniform_int_distribution<int>(
                            box.x_min.v, box.x_max.v)(rng)),
                        GridY(std::uniform_int_distribution<int>(
                            box.y_min.v, box.y_max.v)(rng))};
    auto dist = [&](const GridPt p) {
      return std::abs(p.x.v - center.x.v) * kSiteWidth
             + std::abs(row_y[p.y.v] - row_y[center.y.v]);
    };

    SetVisited set_visited(center);
    HeapQueue heap;
    const std::vector<GridPt> expected
        = popOrder(set_visited, heap, center, box, dist);

    DiamondVisited visited(center);
    DiamondQueue queue;
    const std::vector<GridPt> order
        = popOrder(visited, queue, center, box, dist);

    ASSERT_EQ(order.size(), expected.size());
    EXPECT_EQ(
        order.size(),
        (box.x_max.v - box.x_min.v + 1) * (box.y_max.v - box.y_min.v + 1));
    for (size_t i = 0; i < order.size(); i++) {
      ASSERT_EQ(order[i], expected[i]) << "trial " << trial << " pop " << i;
    }
  }
}

}  // namespace
}  // namespace dpl
