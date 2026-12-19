// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstddef>
#include <vector>

#include "FastRoute.h"
#include "gtest/gtest.h"

namespace grt {
namespace {

TEST(Maze2DScratchTest, DefaultConstructedHasZeroAllocation)
{
  const Maze2DScratch scratch;
  EXPECT_EQ(scratch.region_x1, 0);
  EXPECT_EQ(scratch.region_x2, 0);
  EXPECT_EQ(scratch.region_y1, 0);
  EXPECT_EQ(scratch.region_y2, 0);
  EXPECT_EQ(scratch.region_width, 0);
  EXPECT_EQ(scratch.region_height, 0);
  EXPECT_EQ(scratch.region_area, 0);

  EXPECT_TRUE(scratch.d1.empty());
  EXPECT_EQ(scratch.d1.capacity(), 0);
  EXPECT_TRUE(scratch.corr_edge.empty());
  EXPECT_EQ(scratch.corr_edge.capacity(), 0);
  EXPECT_TRUE(scratch.parent_x1.empty());
  EXPECT_EQ(scratch.parent_x1.capacity(), 0);
  EXPECT_TRUE(scratch.parent_y1.empty());
  EXPECT_EQ(scratch.parent_y1.capacity(), 0);
  EXPECT_TRUE(scratch.parent_x3.empty());
  EXPECT_EQ(scratch.parent_x3.capacity(), 0);
  EXPECT_TRUE(scratch.parent_y3.empty());
  EXPECT_EQ(scratch.parent_y3.capacity(), 0);
  EXPECT_TRUE(scratch.hv.empty());
  EXPECT_EQ(scratch.hv.capacity(), 0);
  EXPECT_TRUE(scratch.hyper_v.empty());
  EXPECT_EQ(scratch.hyper_v.capacity(), 0);
  EXPECT_TRUE(scratch.hyper_h.empty());
  EXPECT_EQ(scratch.hyper_h.capacity(), 0);
  EXPECT_TRUE(scratch.pop_heap2.empty());
  EXPECT_EQ(scratch.pop_heap2.capacity(), 0);
  EXPECT_TRUE(scratch.src_heap.empty());
  EXPECT_EQ(scratch.src_heap.capacity(), 0);
  EXPECT_TRUE(scratch.dest_heap.empty());
  EXPECT_EQ(scratch.dest_heap.capacity(), 0);
  EXPECT_TRUE(scratch.visited.empty());
  EXPECT_EQ(scratch.visited.capacity(), 0);
  EXPECT_TRUE(scratch.queue.empty());
  EXPECT_EQ(scratch.queue.capacity(), 0);
}

TEST(Maze2DScratchTest, NonzeroOriginRegionMapsEveryCellUniquely)
{
  Maze2DScratch scratch;
  constexpr int kXMin = 10;
  constexpr int kXMax = 14;
  constexpr int kYMin = 20;
  constexpr int kYMax = 23;
  constexpr int kExpectedWidth = kXMax - kXMin + 1;
  constexpr int kExpectedHeight = kYMax - kYMin + 1;
  constexpr size_t kExpectedArea
      = static_cast<size_t>(kExpectedWidth) * kExpectedHeight;

  scratch.resetRegion(kXMin, kXMax, kYMin, kYMax);

  EXPECT_EQ(scratch.region_x1, kXMin);
  EXPECT_EQ(scratch.region_x2, kXMax);
  EXPECT_EQ(scratch.region_y1, kYMin);
  EXPECT_EQ(scratch.region_y2, kYMax);
  EXPECT_EQ(scratch.region_width, kExpectedWidth);
  EXPECT_EQ(scratch.region_height, kExpectedHeight);
  EXPECT_EQ(scratch.region_area, kExpectedArea);

  std::vector<int> visit_count(kExpectedArea, 0);
  for (int y = kYMin; y <= kYMax; y++) {
    for (int x = kXMin; x <= kXMax; x++) {
      EXPECT_TRUE(scratch.inRegion(x, y));
      const size_t idx = scratch.localIndex(y, x);
      ASSERT_LT(idx, kExpectedArea);
      visit_count[idx]++;
    }
  }
  for (const int count : visit_count) {
    EXPECT_EQ(count, 1);
  }

  EXPECT_FALSE(scratch.inRegion(kXMin - 1, kYMin));
  EXPECT_FALSE(scratch.inRegion(kXMax + 1, kYMax));
  EXPECT_FALSE(scratch.inRegion(kXMin, kYMin - 1));
  EXPECT_FALSE(scratch.inRegion(kXMax, kYMax + 1));
}

TEST(Maze2DScratchTest, ReconfigureRegionClearsStaleSentinelsAndReusesCapacity)
{
  Maze2DScratch scratch;
  constexpr double kBigInt = 1e9;
  scratch.big_int = kBigInt;

  // 1. Initial 6x5 region.
  scratch.resetRegion(5, 10, 8, 12);
  ASSERT_EQ(scratch.region_area, 30);
  for (size_t i = 0; i < scratch.region_area; i++) {
    EXPECT_EQ(scratch.d1[i], kBigInt);
    EXPECT_EQ(scratch.hyper_h[i], 0);
    EXPECT_EQ(scratch.hyper_v[i], 0);
    EXPECT_EQ(scratch.pop_heap2[i], 0);

    // Dirty every initialized buffer entry across the first region.
    scratch.d1[i] = 42.5;
    scratch.hyper_h[i] = 1;
    scratch.hyper_v[i] = 1;
    scratch.pop_heap2[i] = 1;
  }
  scratch.src_heap.push_back(scratch.d1.data());
  scratch.dest_heap.push_back(0);

  // 2. Reconfigure to a smaller, shifted 3x4 region reusing capacity.
  scratch.resetRegion(100, 102, 200, 203);
  EXPECT_EQ(scratch.region_x1, 100);
  EXPECT_EQ(scratch.region_x2, 102);
  EXPECT_EQ(scratch.region_y1, 200);
  EXPECT_EQ(scratch.region_y2, 203);
  EXPECT_EQ(scratch.region_width, 3);
  EXPECT_EQ(scratch.region_height, 4);
  ASSERT_EQ(scratch.region_area, 12);
  EXPECT_TRUE(scratch.src_heap.empty());
  EXPECT_TRUE(scratch.dest_heap.empty());
  EXPECT_GE(scratch.d1.size(), 30);

  for (int y = 200; y <= 203; y++) {
    for (int x = 100; x <= 102; x++) {
      const size_t idx = scratch.localIndex(y, x);
      EXPECT_EQ(scratch.d1[idx], kBigInt);
      EXPECT_EQ(scratch.hyper_h[idx], 0);
      EXPECT_EQ(scratch.hyper_v[idx], 0);
      EXPECT_EQ(scratch.pop_heap2[idx], 0);
    }
  }

  // Dirty the smaller region, then grow to a larger 7x6 region.
  for (size_t i = 0; i < scratch.region_area; i++) {
    scratch.d1[i] = 7.0;
    scratch.hyper_h[i] = 1;
    scratch.hyper_v[i] = 1;
    scratch.pop_heap2[i] = 1;
  }
  scratch.resetRegion(2, 8, 3, 8);
  EXPECT_EQ(scratch.region_width, 7);
  EXPECT_EQ(scratch.region_height, 6);
  ASSERT_EQ(scratch.region_area, 42);
  for (size_t i = 0; i < scratch.region_area; i++) {
    EXPECT_EQ(scratch.d1[i], kBigInt);
    EXPECT_EQ(scratch.hyper_h[i], 0);
    EXPECT_EQ(scratch.hyper_v[i], 0);
    EXPECT_EQ(scratch.pop_heap2[i], 0);
  }
}

TEST(Maze2DScratchTest, LocalIndexUsesWideArithmeticWithoutOverflow)
{
  Maze2DScratch scratch;
  constexpr int kXMin = 1000;
  constexpr int kWidth = 50001;
  constexpr int kYMin = 2000;
  constexpr int kHeight = 50001;
  scratch.region_x1 = kXMin;
  scratch.region_x2 = kXMin + kWidth - 1;
  scratch.region_y1 = kYMin;
  scratch.region_y2 = kYMin + kHeight - 1;
  scratch.region_width = kWidth;
  scratch.region_height = kHeight;

  // 50000 * 50001 + 50000 = 2,500,100,000 > INT32_MAX (2,147,483,647).
  const size_t expected
      = static_cast<size_t>(kHeight - 1) * static_cast<size_t>(kWidth)
        + static_cast<size_t>(kWidth - 1);
  EXPECT_GT(expected, size_t{2147483647});
  EXPECT_EQ(scratch.localIndex(scratch.region_y2, scratch.region_x2), expected);
}

}  // namespace
}  // namespace grt
