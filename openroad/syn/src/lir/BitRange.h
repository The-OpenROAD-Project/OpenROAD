// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Declared RTL bit range ([left:right]) for a port or named vector signal.

#pragma once

#include <cassert>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace syn::lir {

// Declared inclusive bit range [left:right] of a port or named vector signal
// (e.g. [8:1] has left=8, right=1 descending; [0:7] has left=0, right=7
// ascending). Bit 0 of an L-IR value always corresponds to `right()`.
class BitRange
{
 public:
  constexpr BitRange() = default;
  // Constructs the inclusive range [left:right].
  constexpr BitRange(int32_t left, int32_t right);

  // Constructs a descending range [lsb + width - 1 : lsb] (width > 0).
  static constexpr BitRange descending(int32_t lsb, int width);
  // Constructs an ascending range [lsb - width + 1 : lsb] (width > 0).
  static constexpr BitRange ascending(int32_t lsb, int width);

  // MSB index (left endpoint of [left:right]).
  constexpr int32_t left() const { return left_; }
  // LSB index (right endpoint of [left:right]).
  constexpr int32_t right() const { return right_; }
  // True when indices increase from MSB to LSB (left < right, e.g. [0:7]).
  constexpr bool isAscending() const { return left_ < right_; }
  // Number of bits covered by [left:right] (always >= 1).
  constexpr int64_t width() const;
  // Declared RTL index of L-IR bit `bit` (0 = LSB/right, width()-1 = MSB/left).
  constexpr int32_t bitIndex(int64_t bit) const;

  constexpr bool operator==(const BitRange&) const = default;

 private:
  int32_t left_ = 0;
  int32_t right_ = 0;
};

static_assert(sizeof(BitRange) == 8, "BitRange must stay 8 bytes");
static_assert(std::is_trivially_copyable_v<BitRange>);

// Inline definitions.

constexpr BitRange::BitRange(int32_t left, int32_t right)
    : left_(left), right_(right)
{
}

constexpr BitRange BitRange::descending(int32_t lsb, int width)
{
  assert(width > 0);
  const int64_t left = int64_t{lsb} + width - 1;
  assert(left <= std::numeric_limits<int32_t>::max());
  return BitRange(static_cast<int32_t>(left), lsb);
}

constexpr BitRange BitRange::ascending(int32_t lsb, int width)
{
  assert(width > 0);
  const int64_t left = int64_t{lsb} - width + 1;
  assert(left >= std::numeric_limits<int32_t>::min());
  return BitRange(static_cast<int32_t>(left), lsb);
}

constexpr int64_t BitRange::width() const
{
  const int64_t span = left_ >= right_ ? int64_t{left_} - int64_t{right_}
                                       : int64_t{right_} - int64_t{left_};
  return span + 1;
}

constexpr int32_t BitRange::bitIndex(int64_t bit) const
{
  assert(bit >= 0 && bit < width());
  return static_cast<int32_t>(isAscending() ? int64_t{right_} - bit
                                            : int64_t{right_} + bit);
}

}  // namespace syn::lir
