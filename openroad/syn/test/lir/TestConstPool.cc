// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gtest/gtest.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Ids.h"

namespace syn::test {
namespace {

using ::syn::lir::ConstId;
using ::syn::lir::constLastWordMask;
using ::syn::lir::constNumWords;
using ::syn::lir::ConstPool;
using ::syn::lir::ConstView;
using ::syn::lir::LogicValue;
using ::syn::lir::logicValueChar;
using ::syn::lir::packConstWords;
using ::syn::lir::TableMode;

TEST(ConstPoolTest, DefaultsToReadOnlyAndRejectsNewEntries)
{
  ConstPool pool;
  EXPECT_TRUE(pool.isReadOnly());
  pool.setMode(TableMode::kExclusiveWrite);
  const ConstId five = pool.internUint(8, 5);
  pool.setMode(TableMode::kReadOnly);
  EXPECT_EQ(pool.internUint(8, 5), five);
  EXPECT_EQ(*pool.internBitString("00000101"), five);
  EXPECT_FALSE(pool.internUint(8, 6).isValid());
  EXPECT_FALSE(pool.internFill(70, LogicValue::kOne).isValid());
  const absl::StatusOr<ConstId> fresh = pool.internBitString("0110");
  EXPECT_EQ(fresh.status().code(), absl::StatusCode::kFailedPrecondition);
  EXPECT_EQ(pool.size(), 1u);
}

TEST(ConstPoolTest, DeduplicationThreeStateBitsAndMaskingAboveWidth)
{
  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);
  const ConstId five = pool.internUint(8, 5);
  EXPECT_EQ(pool.internUint(8, 5), five);
  EXPECT_NE(pool.internUint(9, 5), five);
  EXPECT_NE(pool.internUint(8, 6), five);
  EXPECT_EQ(*pool.internBitString("00000101"), five);
  EXPECT_EQ(pool.size(), 3u);

  const ConstId id_10x1 = *pool.internBitString("10x1");
  const ConstView value = pool.get(id_10x1);
  EXPECT_EQ(value.width(), 4);
  EXPECT_EQ(value.bit(0), LogicValue::kOne);
  EXPECT_EQ(value.bit(1), LogicValue::kX);
  EXPECT_EQ(value.bit(2), LogicValue::kZero);
  EXPECT_EQ(value.bit(3), LogicValue::kOne);
  EXPECT_EQ(value.bits()[0], 0b1001u);
  EXPECT_EQ(value.xMask()[0], 0b0010u);
  EXPECT_FALSE(value.isTwoState());
  EXPECT_FALSE(value.toUint64().has_value());
  EXPECT_EQ(value.toString(), "4'b10x1");
  EXPECT_EQ(*pool.internBitString("10X1"), id_10x1);

  // x_mask = 1 with bits = 1 normalizes to x (bits = 0, x_mask = 1).
  EXPECT_EQ(pool.intern(4,
                        std::array<uint64_t, 1>{0b1011u},
                        std::array<uint64_t, 1>{0b0010u}),
            id_10x1);
  for (const std::string_view bad : {"10z", "10Z", "10?", "10a"}) {
    EXPECT_FALSE(pool.internBitString(bad).ok()) << bad;
  }

  // Bits above width are masked away.
  EXPECT_EQ(
      pool.intern(
          4, std::array<uint64_t, 1>{0xF5}, std::array<uint64_t, 1>{0xF0}),
      pool.internUint(4, 5));
  EXPECT_EQ(pool.internUint(4, 0xFF), *pool.internBitString("1111"));
}

TEST(ConstPoolTest, WideFilledAndArenaGrowthStability)
{
  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);
  const ConstView wide = pool.get(pool.internUint(100, 5));
  EXPECT_EQ(wide.numWords(), 2);
  EXPECT_EQ(wide.toUint64(), 5);
  EXPECT_TRUE(wide.isTwoState());

  const ConstId ones = pool.internFill(130, LogicValue::kOne);
  EXPECT_TRUE(pool.get(ones).isFill(LogicValue::kOne));
  EXPECT_FALSE(pool.get(ones).isFill(LogicValue::kZero));
  EXPECT_FALSE(pool.get(ones).toUint64().has_value());
  EXPECT_EQ(pool.internFill(130, LogicValue::kZero), pool.internUint(130, 0));
  EXPECT_EQ(pool.get(pool.internFill(130, LogicValue::kX)).bit(129),
            LogicValue::kX);

  std::string digits;
  for (int i = 0; i < 1000; ++i) {
    digits.push_back("01x"[i % 3]);
  }
  const ConstView pattern = pool.get(*pool.internBitString(digits));
  EXPECT_EQ(pattern.toString(), "1000'b" + digits);

  // Views stay valid as the pool grows across chunks and oversized entries.
  ConstPool grow;
  grow.setMode(TableMode::kExclusiveWrite);
  const ConstView small = grow.get(grow.internUint(16, 0xBEEF));
  const ConstView huge = grow.get(grow.internFill(40000, LogicValue::kX));
  for (int i = 0; i < 20000; ++i) {
    grow.internUint(64, static_cast<uint64_t>(i));
  }
  EXPECT_EQ(small.toUint64(), 0xBEEF);
  EXPECT_TRUE(huge.isFill(LogicValue::kX));
  EXPECT_EQ(grow.size(), 20002u);
  EXPECT_GT(grow.memoryBytes(), size_t{20000} * 16);

  // Large constant inserted first leaves subsequent small chunks intact.
  ConstPool huge_first;
  huge_first.setMode(TableMode::kExclusiveWrite);
  const ConstId first_huge = huge_first.internFill(40000, LogicValue::kOne);
  const ConstId small_a = huge_first.internUint(64, 0x123456789abcdef0ULL);
  const ConstId second_huge = huge_first.internFill(40000, LogicValue::kX);
  const ConstId small_b = huge_first.internUint(64, 0x0fedcba987654321ULL);
  EXPECT_TRUE(huge_first.get(first_huge).isFill(LogicValue::kOne));
  EXPECT_EQ(huge_first.get(small_a).toUint64(), 0x123456789abcdef0ULL);
  EXPECT_TRUE(huge_first.get(second_huge).isFill(LogicValue::kX));
  EXPECT_EQ(huge_first.get(small_b).toUint64(), 0x0fedcba987654321ULL);
}

TEST(ConstViewTest, SmallViewsAndPackConstWords)
{
  // 4'b10x1 with junk above width; copy must not alias temporary.
  const ConstView original
      = ConstView::fromInline(4, 0xF0u | 0b1001u, 0xF0u | 0b0010u);
  ConstView copy;
  {
    const ConstView temp = original;
    copy = temp;
  }
  EXPECT_EQ(copy.toString(), "4'b10x1");
  EXPECT_EQ(copy.bits()[0], 0b1001u);
  EXPECT_EQ(copy.xMask()[0], 0b0010u);
  EXPECT_FALSE(copy.isTwoState());

  const ConstView norm = ConstView::fromInline(4, 0b1011, 0b0010);
  EXPECT_EQ(norm.toString(), "4'b10x1");
  EXPECT_EQ(norm.bits()[0], 0b1001u);
  EXPECT_EQ(ConstView::fromInline(32, 0xFFFFFFFF, 0).toUint64(),
            uint64_t{0xFFFFFFFF});
  EXPECT_TRUE(ConstView::fromInline(0, 1, 1).isTwoState());
  EXPECT_EQ(ConstView::fromInline(0, 1, 1).toString(), "0'b");

  // packConstWords: empty, 4-bit inline, and 130-bit multi-word round-trip.
  EXPECT_TRUE(packConstWords({}).empty());
  const std::vector<uint64_t> small_words
      = packConstWords(std::array<LogicValue, 4>{
          LogicValue::kOne,
          LogicValue::kX,
          LogicValue::kZero,
          LogicValue::kOne,
      });
  ASSERT_EQ(small_words.size(), 2u);
  EXPECT_EQ(ConstView(4, small_words.data()).toString(), "4'b10x1");

  std::vector<LogicValue> wide_bits(130, LogicValue::kZero);
  wide_bits[0] = LogicValue::kOne;
  wide_bits[63] = LogicValue::kX;
  wide_bits[64] = LogicValue::kOne;
  wide_bits[129] = LogicValue::kX;
  const std::vector<uint64_t> wide_words = packConstWords(wide_bits);
  ASSERT_EQ(wide_words.size(), 6u);
  const ConstView wide_view(130, wide_words.data());
  for (int i = 0; i < 130; ++i) {
    EXPECT_EQ(wide_view.bit(i), wide_bits[i]);
  }
  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);
  const ConstId cid = pool.intern(130, wide_view.bits(), wide_view.xMask());
  EXPECT_EQ(pool.get(cid).toString(), wide_view.toString());
}

TEST(ConstViewTest, WordCountAndMaskAtExactSixtyFourBitBoundaries)
{
  struct BoundaryCase
  {
    int width = 0;
    int expected_words = 0;
    uint64_t expected_last_mask = 0;
  };
  constexpr auto kCases = std::to_array<BoundaryCase>({
      {.width = 0, .expected_words = 0, .expected_last_mask = ~uint64_t{0}},
      {.width = 1, .expected_words = 1, .expected_last_mask = uint64_t{1}},
      {.width = 32, .expected_words = 1, .expected_last_mask = 0xffffffffULL},
      {
          .width = 33,
          .expected_words = 1,
          .expected_last_mask = (uint64_t{1} << 33u) - 1,
      },
      {
          .width = 63,
          .expected_words = 1,
          .expected_last_mask = (uint64_t{1} << 63u) - 1,
      },
      {.width = 64, .expected_words = 1, .expected_last_mask = ~uint64_t{0}},
      {.width = 65, .expected_words = 2, .expected_last_mask = uint64_t{1}},
      {
          .width = 127,
          .expected_words = 2,
          .expected_last_mask = (uint64_t{1} << 63u) - 1,
      },
      {.width = 128, .expected_words = 2, .expected_last_mask = ~uint64_t{0}},
      {.width = 129, .expected_words = 3, .expected_last_mask = uint64_t{1}},
  });
  constexpr bool kConstexprOk = [&] {
    for (const BoundaryCase& c : kCases) {
      if (constNumWords(c.width) != c.expected_words
          || constLastWordMask(c.width) != c.expected_last_mask) {
        return false;
      }
    }
    return true;
  }();
  static_assert(kConstexprOk);

  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);
  for (const BoundaryCase& c : kCases) {
    EXPECT_EQ(constNumWords(c.width), c.expected_words) << c.width;
    EXPECT_EQ(constLastWordMask(c.width), c.expected_last_mask) << c.width;

    const ConstView ones = pool.get(pool.internFill(c.width, LogicValue::kOne));
    EXPECT_EQ(ones.width(), c.width);
    EXPECT_EQ(ones.numWords(), c.expected_words);
    EXPECT_TRUE(ones.isTwoState());
    EXPECT_TRUE(ones.isFill(LogicValue::kOne));
    if (c.width > 0) {
      EXPECT_FALSE(ones.isFill(LogicValue::kZero));
      EXPECT_FALSE(ones.isFill(LogicValue::kX));
      EXPECT_EQ(ones.bits().back(), c.expected_last_mask) << c.width;
      EXPECT_EQ(ones.bit(0), LogicValue::kOne);
      EXPECT_EQ(ones.bit(c.width - 1), LogicValue::kOne);
    }
    if (c.width <= 64) {
      EXPECT_EQ(ones.toUint64(), c.width == 0 ? 0 : c.expected_last_mask)
          << c.width;
    } else {
      EXPECT_FALSE(ones.toUint64().has_value()) << c.width;
    }

    const ConstView xs = pool.get(pool.internFill(c.width, LogicValue::kX));
    EXPECT_TRUE(xs.isFill(LogicValue::kX));
    if (c.width > 0) {
      EXPECT_FALSE(xs.isTwoState());
      EXPECT_EQ(xs.bits().back(), uint64_t{0}) << c.width;
      EXPECT_EQ(xs.xMask().back(), c.expected_last_mask) << c.width;
      EXPECT_EQ(xs.bit(c.width - 1), LogicValue::kX);
    }

    // internUint must preserve all 64 bits for width >= 64.
    const ConstView umax = pool.get(pool.internUint(c.width, ~uint64_t{0}));
    uint64_t expected_low = ~uint64_t{0};
    if (c.width == 0) {
      expected_low = 0;
    } else if (c.width < 64) {
      expected_low = c.expected_last_mask;
    }
    EXPECT_EQ(umax.toUint64(), expected_low) << c.width;
    if (c.width > 64) {
      EXPECT_EQ(umax.bits()[0], ~uint64_t{0}) << c.width;
      EXPECT_EQ(umax.bits()[1], uint64_t{0}) << c.width;
      EXPECT_EQ(umax.bit(63), LogicValue::kOne) << c.width;
      EXPECT_EQ(umax.bit(64), LogicValue::kZero) << c.width;
    }
  }
}

TEST(ConstPoolTest, MultiWordNormalizationIsFillToUint64AndChecksum)
{
  EXPECT_EQ(logicValueChar(LogicValue::kZero), '0');
  EXPECT_EQ(logicValueChar(LogicValue::kOne), '1');
  EXPECT_EQ(logicValueChar(LogicValue::kX), 'x');
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(logicValueChar(static_cast<LogicValue>(99)), '?');

  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);

  // Width-0 constants deduplicate across every entry point.
  const ConstId zero_a = pool.intern(0, {}, {});
  const absl::StatusOr<ConstId> zero_d = pool.internBitString("");
  ASSERT_TRUE(zero_d.ok()) << zero_d.status();
  EXPECT_EQ(zero_a, pool.internUint(0, 0x1234));
  EXPECT_EQ(zero_a, pool.internFill(0, LogicValue::kOne));
  EXPECT_EQ(zero_a, *zero_d);
  EXPECT_EQ(pool.get(zero_a).toUint64(), uint64_t{0});

  // Multi-word normalization: bits above width and (1, 1) pairs normalize to x.
  const ConstView norm
      = pool.get(pool.intern(65,
                             std::array<uint64_t, 2>{0x5ULL, 0xffULL},
                             std::array<uint64_t, 2>{0x1ULL, 0xfeULL}));
  EXPECT_EQ(norm.bits()[0], 0x4ULL);
  EXPECT_EQ(norm.xMask()[0], 0x1ULL);
  EXPECT_EQ(norm.bits()[1], 0x1ULL);
  EXPECT_EQ(norm.xMask()[1], 0x0ULL);

  const ConstView norm_w1
      = pool.get(pool.intern(65,
                             std::array<uint64_t, 2>{0x0ULL, 0x1ULL},
                             std::array<uint64_t, 2>{0x0ULL, 0x1ULL}));
  EXPECT_EQ(norm_w1.bits()[1], 0x0ULL);
  EXPECT_EQ(norm_w1.xMask()[1], 0x1ULL);
  EXPECT_EQ(norm_w1.bit(64), LogicValue::kX);
  EXPECT_FALSE(norm_w1.isFill(LogicValue::kZero));

  // isFill checks every word and both planes.
  const std::array<uint64_t, 2> no_x = {0, 0};
  EXPECT_FALSE(
      pool.get(pool.intern(
                   65, std::array<uint64_t, 2>{~uint64_t{0} ^ 1u, 1ULL}, no_x))
          .isFill(LogicValue::kOne));
  EXPECT_FALSE(
      pool.get(pool.intern(
                   65, std::array<uint64_t, 2>{~uint64_t{0}, 0ULL}, no_x))
          .isFill(LogicValue::kOne));

  // toUint64 checks upper words beyond word 1 and rejects X in word 2.
  const std::array<uint64_t, 3> w3_fit = {42ULL, 0ULL, 0ULL};
  const std::array<uint64_t, 3> w3_high = {42ULL, 0ULL, 1ULL};
  const std::array<uint64_t, 3> w3_zero = {0ULL, 0ULL, 0ULL};
  const std::array<uint64_t, 3> w3_x_high = {0ULL, 0ULL, 1ULL};
  EXPECT_EQ(pool.get(pool.intern(129, w3_fit, w3_zero)).toUint64(),
            uint64_t{42});
  EXPECT_FALSE(
      pool.get(pool.intern(129, w3_high, w3_zero)).toUint64().has_value());
  EXPECT_FALSE(
      pool.get(pool.intern(129, w3_fit, w3_x_high)).toUint64().has_value());

  // Checksum handles invalid id, matches inline views, and distinguishes width,
  // bits, and x_mask.
  EXPECT_EQ(pool.checksum(ConstId::invalid()), uint64_t{0});
  const ConstId c8 = pool.internUint(8, 5);
  const absl::StatusOr<ConstId> c8_x = pool.internBitString("000001x1");
  ASSERT_TRUE(c8_x.ok()) << c8_x.status();
  EXPECT_EQ(pool.checksum(c8), ConstView::fromInline(8, 5, 0).checksum());
  EXPECT_NE(pool.checksum(c8), uint64_t{0});
  EXPECT_NE(pool.checksum(c8), pool.checksum(pool.internUint(9, 5)));
  EXPECT_NE(pool.checksum(c8), pool.checksum(pool.internUint(8, 6)));
  EXPECT_NE(pool.checksum(c8), pool.checksum(*c8_x));
}

}  // namespace
}  // namespace syn::test
