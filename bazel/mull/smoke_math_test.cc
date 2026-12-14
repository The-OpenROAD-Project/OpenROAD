// SPDX-License-Identifier: BSD-3-Clause
#include "bazel/mull/smoke_math.h"

#include "gtest/gtest.h"

namespace mull_smoke {
namespace {

TEST(SmokeMathTest, AddsWithinBounds)
{
  EXPECT_EQ(clamp_add(3, 4, 10), 7);
}

TEST(SmokeMathTest, HandlesZeroBoundary)
{
  EXPECT_EQ(clamp_add(-1, 0, 10), -1);
  EXPECT_EQ(clamp_add(0, 0, 10), 0);
  EXPECT_EQ(clamp_add(1, 0, 10), 1);
}

TEST(SmokeMathTest, HandlesMaxBoundary)
{
  EXPECT_EQ(clamp_add(6, 5, 10), 11);
  EXPECT_EQ(clamp_add(6, 4, 10), 10);
  EXPECT_EQ(clamp_add(5, 4, 10), 9);
}

}  // namespace
}  // namespace mull_smoke
