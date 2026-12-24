// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "gc/PackedRectIndex.h"
#include "gtest/gtest.h"

namespace drt {
namespace {

namespace bg = boost::geometry;
using TestPoint = bg::model::point<int32_t, 2, bg::cs::cartesian>;
using TestBox = bg::model::box<TestPoint>;
using TestItem = std::pair<TestBox, uint32_t>;

TestBox makeBox(int32_t xl, int32_t yl, int32_t xh, int32_t yh)
{
  return {TestPoint(xl, yl), TestPoint(xh, yh)};
}

std::vector<uint32_t> packedQuery(const PackedRectIndex& index,
                                  const TestBox& window)
{
  return index.query(window.min_corner().get<0>(),
                     window.min_corner().get<1>(),
                     window.max_corner().get<0>(),
                     window.max_corner().get<1>());
}

// The ids of the items whose box touches the window (closed boxes, as in the
// index), by a scan of every item.
std::vector<uint32_t> bruteForceQuery(const std::vector<TestItem>& items,
                                      const TestBox& window)
{
  std::vector<uint32_t> ids;
  for (const auto& [box, id] : items) {
    if (bg::intersects(box, window)) {
      ids.push_back(id);
    }
  }
  return ids;
}

std::vector<uint32_t> sorted(std::vector<uint32_t> ids)
{
  std::ranges::sort(ids);
  return ids;
}

// Builds the index from the items and compares every window's result with
// the brute-force scan as a multiset: the same ids, each as often. The order
// of the ids is not checked. It follows the partitions std::nth_element
// leaves while the index is built, and those differ between standard
// libraries.
void expectSameAsBruteForce(const std::vector<TestItem>& items,
                            const std::vector<TestBox>& windows)
{
  PackedRectIndex index;
  index.build(items);
  EXPECT_EQ(index.size(), items.size());
  for (const auto& window : windows) {
    EXPECT_EQ(sorted(packedQuery(index, window)),
              sorted(bruteForceQuery(items, window)));
  }
}

TEST(PackedRectIndexTest, EmptySet)
{
  PackedRectIndex index;
  index.build(std::vector<TestItem>{});
  EXPECT_EQ(index.size(), size_t{0});
  EXPECT_EQ(index.nodes(), size_t{0});
  EXPECT_TRUE(packedQuery(index, makeBox(-10, -10, 10, 10)).empty());
}

TEST(PackedRectIndexTest, SingleRectangle)
{
  const std::vector<TestItem> items{{makeBox(0, 0, 10, 20), 7}};
  // Overlapping, containing, touching an edge or a corner, and disjoint.
  const std::vector<TestBox> windows{
      makeBox(5, 5, 6, 6),
      makeBox(-5, -5, 15, 25),
      makeBox(10, 0, 12, 20),
      makeBox(-3, -3, 0, 0),
      makeBox(11, 0, 12, 20),
      makeBox(0, 21, 10, 30),
  };
  expectSameAsBruteForce(items, windows);
  PackedRectIndex index;
  index.build(items);
  EXPECT_EQ(packedQuery(index, makeBox(10, 20, 10, 20)),
            std::vector<uint32_t>{7});
  EXPECT_TRUE(packedQuery(index, makeBox(11, 21, 12, 22)).empty());
}

TEST(PackedRectIndexTest, PointsAndLines)
{
  // Zero-area rectangles: points, horizontal and vertical lines, and a
  // repeated point.
  const std::vector<TestItem> items{
      {makeBox(0, 0, 0, 0), 0},
      {makeBox(5, 0, 5, 9), 1},
      {makeBox(-4, 3, 8, 3), 2},
      {makeBox(5, 3, 5, 3), 3},
      {makeBox(5, 3, 5, 3), 4},
      {makeBox(2, 2, 6, 6), 5},
  };
  const std::vector<TestBox> windows{
      makeBox(0, 0, 0, 0),
      makeBox(5, 3, 5, 3),
      makeBox(-10, 3, 10, 3),
      makeBox(5, -10, 5, 10),
      makeBox(1, 1, 1, 1),
      makeBox(-10, -10, 10, 10),
  };
  expectSameAsBruteForce(items, windows);
}

TEST(PackedRectIndexTest, RandomRectangles)
{
  std::mt19937 random(20261208);  // NOLINT(bugprone-random-generator-seed)
  std::uniform_int_distribution<int32_t> position(-100000, 100000);
  std::uniform_int_distribution<int32_t> extent(0, 3000);
  auto randomBox = [&] {
    const int32_t x = position(random), y = position(random);
    return makeBox(x, y, x + extent(random), y + extent(random));
  };
  // Sizes around the node capacities of the packed tree.
  for (const size_t count :
       std::vector<size_t>{1, 2, 15, 16, 17, 255, 256, 257, 4096, 5000}) {
    std::vector<TestItem> items;
    items.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      items.emplace_back(randomBox(), static_cast<uint32_t>(i));
    }
    std::vector<TestBox> windows;
    windows.reserve(200);
    for (int i = 0; i < 200; ++i) {
      windows.push_back(randomBox());
    }
    windows.push_back(makeBox(-200000, -200000, 200000, 200000));
    expectSameAsBruteForce(items, windows);
  }
}

}  // namespace
}  // namespace drt
