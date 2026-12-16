// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for BitRange.

#include <cstdint>
#include <limits>
#include <type_traits>

#include "gtest/gtest.h"
#include "syn/lir/BitRange.h"

namespace syn::test {
namespace {

using ::syn::lir::BitRange;

void expectRange(BitRange range,
                 int32_t left,
                 int32_t right,
                 int64_t width,
                 bool ascending,
                 int32_t bit0,
                 int32_t bit_last)
{
  EXPECT_EQ(range.left(), left);
  EXPECT_EQ(range.right(), right);
  EXPECT_EQ(range.width(), width);
  EXPECT_EQ(range.isAscending(), ascending);
  EXPECT_EQ(range.bitIndex(0), bit0);
  EXPECT_EQ(range.bitIndex(width - 1), bit_last);
}

TEST(BitRangeTest, DefaultDescendingAscendingNegativeAndSingleBitRanges)
{
  static_assert(sizeof(BitRange) == 8);
  static_assert(std::is_trivially_copyable_v<BitRange>);

  expectRange(BitRange(), 0, 0, 1, false, 0, 0);

  const BitRange desc(8, 1);
  EXPECT_EQ(desc, BitRange::descending(1, 8));
  expectRange(desc, 8, 1, 8, false, 1, 8);

  const BitRange asc(0, 7);
  EXPECT_EQ(asc, BitRange::ascending(7, 8));
  expectRange(asc, 0, 7, 8, true, 7, 0);
  EXPECT_NE(desc, asc);
  EXPECT_NE(BitRange(7, 0), BitRange(0, 7));

  const BitRange neg_desc(-1, -4);
  EXPECT_EQ(neg_desc, BitRange::descending(-4, 4));
  expectRange(neg_desc, -1, -4, 4, false, -4, -1);

  const BitRange neg_asc(-4, -1);
  EXPECT_EQ(neg_asc, BitRange::ascending(-1, 4));
  expectRange(neg_asc, -4, -1, 4, true, -1, -4);

  const BitRange single(3, 3);
  EXPECT_EQ(single, BitRange::descending(3, 1));
  EXPECT_EQ(single, BitRange::ascending(3, 1));
  expectRange(single, 3, 3, 1, false, 3, 3);
}

TEST(BitRangeTest, ExtremeInt32BoundsAndIntermediateBitIndices)
{
  constexpr int32_t kMin = std::numeric_limits<int32_t>::min();
  constexpr int32_t kMax = std::numeric_limits<int32_t>::max();
  constexpr int64_t kFullSpan = static_cast<int64_t>(uint64_t{1} << 32u);

  const BitRange full_desc(kMax, kMin);
  EXPECT_FALSE(full_desc.isAscending());
  EXPECT_EQ(full_desc.width(), kFullSpan);
  EXPECT_EQ(full_desc.bitIndex(0), kMin);
  EXPECT_EQ(full_desc.bitIndex(1), kMin + 1);
  EXPECT_EQ(full_desc.bitIndex(2), kMin + 2);
  EXPECT_EQ(full_desc.bitIndex(kFullSpan - 1), kMax);

  const BitRange full_asc(kMin, kMax);
  EXPECT_TRUE(full_asc.isAscending());
  EXPECT_EQ(full_asc.width(), kFullSpan);
  EXPECT_EQ(full_asc.bitIndex(0), kMax);
  EXPECT_EQ(full_asc.bitIndex(1), kMax - 1);
  EXPECT_EQ(full_asc.bitIndex(2), kMax - 2);
  EXPECT_EQ(full_asc.bitIndex(kFullSpan - 1), kMin);

  const BitRange top_edge = BitRange::descending(kMax - 3, 4);
  expectRange(top_edge, kMax, kMax - 3, 4, false, kMax - 3, kMax);
  EXPECT_EQ(top_edge.bitIndex(2), kMax - 1);

  const BitRange bottom_edge = BitRange::ascending(kMin + 3, 4);
  expectRange(bottom_edge, kMin, kMin + 3, 4, true, kMin + 3, kMin);
  EXPECT_EQ(bottom_edge.bitIndex(2), kMin + 1);
}

}  // namespace
}  // namespace syn::test
