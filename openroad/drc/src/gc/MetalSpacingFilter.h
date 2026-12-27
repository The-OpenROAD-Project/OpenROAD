// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace drt {
// The packed rectangles and the spacing rule of a layer for the metal spacing
// filter, which settles the rectangle pairs that cannot violate the rule
// before the full check.
struct MetalSpacingFilter
{
  enum Flag : uint32_t
  {
    kFixed = 1,
    kBlockage = 2,
    kPowerGround = 4,
  };
  struct Rect
  {
    int32_t xl, yl, xh, yh, width, ndr_spacing;
    uint32_t net, flags;
  };
  static_assert(sizeof(Rect) == 32);
  // A layer's PRL spacing table and same-net spacing. DrcGeometryIndex reads
  // the same table (DrcGeometryIndex::MetalRule).
  struct Table
  {
    int32_t same_net = -1;
    bool pg_only = false;
    std::vector<int32_t> widths, lengths, spacing;
    bool valid() const
    {
      return !widths.empty() && !lengths.empty()
             && spacing.size() == widths.size() * lengths.size()
             && std::ranges::is_sorted(widths)
             && std::ranges::is_sorted(lengths)
             && *std::ranges::min_element(spacing) >= 0;
    }
  };
  struct Rule : Table
  {
    bool initialized = false, supported = false;
  };
};
}  // namespace drt
