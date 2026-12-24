// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Parts of this file are adapted from the Boost.Geometry R-tree packing
// algorithm (pack_create). Below is a copy of the Boost license notice:

/*
  Use, modification and distribution are subject to the Boost Software License,
  Version 1.0. (See accompanying file LICENSE_1_0.txt or copy at
  http://www.boost.org/LICENSE_1_0.txt).
*/

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "boost/geometry.hpp"
#include "boost/geometry/index/rtree.hpp"
#include "gc/StandaloneLimits.h"

namespace drt {
// Packs rectangles in the node order Boost's pack_create would build: a query
// returns the same ids in the same order as a Boost R-tree packed from the same
// items. The records are in that tree's depth-first order.
class PackedRectIndex
{
 public:
  size_t size() const { return size_; }
  size_t nodes() const { return records_.size(); }
  template <class Item>
  void build(const std::vector<Item>& items)
  {
    records_.clear();
    size_ = 0;
    if (items.empty()) {
      return;
    }
    requireWithinLimit(items.size() < kNone / 2,
                       StandaloneLimit::kIndexSize,
                       "packed index exceeds 2,147,483,646 items");
    using Point = boost::geometry::model::
        point<int64_t, 2, boost::geometry::cs::cartesian>;
    std::vector<std::pair<Point, const Item*>> entries;
    entries.reserve(items.size());
    records_.reserve(items.size() + items.size() / 8 + 32);
    Record bounds = record(items.front().first, kNone);
    for (const auto& item : items) {
      requireInvariant(item.second != kNone,
                       "packed index item with the reserved ID");
      auto row = record(item.first, item.second);
      bounds = unite(bounds, row);
      // Integer box centroid uses truncation toward zero, unlike hint midpoint.
      entries.emplace_back(
          Point((int64_t(row.xl) + row.xh) / 2, (int64_t(row.yl) + row.yh) / 2),
          &item);
    }
    size_t maximum = 1;
    for (size_t n = 16; n < items.size(); n *= 16) {
      maximum = n;
    }
    const size_t minimum = 4 * (maximum / 16);  // quadratic<16> default min=4
    directLevel(entries.begin(),
                entries.end(),
                Hint{bounds.xl, bounds.yl, bounds.xh, bounds.yh},
                maximum,
                minimum);
    requireInvariant(size_ == items.size(), "packed index missing items");
  }
  std::vector<uint32_t> query(int32_t xl,
                              int32_t yl,
                              int32_t xh,
                              int32_t yh) const
  {
    requireInvariant(xl <= xh && yl <= yh,
                     "packed index query with an inverted window");
    std::vector<uint32_t> ids;
    for (uint32_t at = 0; at < records_.size();) {
      const auto& r = records_[at];
      if (r.xl > xh || r.xh < xl || r.yl > yh || r.yh < yl) {
        at = r.next;
      } else {
        if (r.id != kNone) {
          ids.push_back(r.id);
        }
        ++at;
      }
    }
    return ids;
  }

 private:
  static constexpr uint32_t kNone = UINT32_MAX;
  struct Record
  {
    int32_t xl, yl, xh, yh;
    uint32_t next, id;
  };
  template <class Box>
  static Record record(const Box& b, uint32_t id)
  {
    const int64_t xl = boost::geometry::get<0, 0>(b),
                  yl = boost::geometry::get<0, 1>(b);
    const int64_t xh = boost::geometry::get<1, 0>(b),
                  yh = boost::geometry::get<1, 1>(b);
    requireInvariant(
        xl >= INT32_MIN && yl >= INT32_MIN && xh <= INT32_MAX && yh <= INT32_MAX
            && xl <= xh && yl <= yh,
        "packed index item box exceeds the 32-bit range or is inverted");
    return {
        .xl = int32_t(xl),
        .yl = int32_t(yl),
        .xh = int32_t(xh),
        .yh = int32_t(yh),
        .next = 0,
        .id = id,
    };
  }
  void append(const Record& value)
  {
    requireWithinLimit(records_.size() < kNone - 1,
                       StandaloneLimit::kIndexSize,
                       "packed index exceeds 4,294,967,294 records");
    records_.push_back(value);
  }
  static Record unite(Record a, const Record& b)
  {
    a.xl = std::min(a.xl, b.xl);
    a.yl = std::min(a.yl, b.yl);
    a.xh = std::max(a.xh, b.xh);
    a.yh = std::max(a.yh, b.yh);
    return a;
  }
  // Same node sizing and object-median partition as Boost's pack_create.
  // The records are written directly; no intermediate R-tree is built.
  // This holds only for the Boost version in MODULE.bazel; another version
  // may partition differently.
  // Algorithm adapted from Adam Wulkiewicz et al., Boost Software License 1.0.
  static size_t medianCount(size_t count, size_t maximum, size_t minimum)
  {
    size_t n = count / maximum, r = count % maximum, median = (n / 2) * maximum;
    if (r) {
      if (minimum <= r) {
        median = ((n + 1) / 2) * maximum;
      } else {
        n = (count - minimum) / maximum;
        r = (count - minimum) % maximum;
        median = !r   ? ((n + 1) / 2) * maximum
                 : !n ? r
                      : ((n + 2) / 2) * maximum;
      }
    }
    return median;
  }
  using Hint = std::array<int64_t, 4>;
  template <class Iterator>
  Record directLevel(Iterator first,
                     Iterator last,
                     const Hint& hint,
                     size_t maximum,
                     size_t minimum)
  {
    Record bounds = record(first->second->first, kNone);
    if (maximum <= 1) {
      for (auto at = first; at != last; ++at) {
        auto row = record(at->second->first, at->second->second);
        bounds = unite(bounds, row);
        row.next = uint32_t(records_.size() + 1);
        append(row);
        ++size_;
      }
    } else {
      bounds = packLeaves(first, last, hint, maximum, minimum);
    }
    return bounds;
  }
  template <class Iterator>
  Record packLeaves(Iterator first,
                    Iterator last,
                    const Hint& hint,
                    size_t maximum,
                    size_t minimum)
  {
    const size_t count = last - first;
    if (count <= maximum) {
      const size_t at = records_.size();
      append({.xl = 0, .yl = 0, .xh = 0, .yh = 0, .next = 0, .id = kNone});
      auto bounds = directLevel(first, last, hint, maximum / 16, minimum / 16);
      bounds.id = kNone;
      bounds.next = uint32_t(records_.size());
      records_[at] = bounds;
      return bounds;
    }
    const size_t median = medianCount(count, maximum, minimum);
    requireInvariant(median && median < count,
                     "packed index split with no progress");
    const unsigned axis = hint[3] - hint[1] > hint[2] - hint[0] ? 1 : 0;
    // Use Boost's own partition routine so equal keys split the same way.
    using boost::geometry::index::detail::rtree::pack_utils::
        point_entries_comparer;
    if (axis) {
      boost::geometry::index::detail::nth_element(
          first, first + median, last, point_entries_comparer<1>());
    } else {
      boost::geometry::index::detail::nth_element(
          first, first + median, last, point_entries_comparer<0>());
    }
    Hint left = hint, right = hint;
    const int64_t center = hint[axis] + (hint[axis + 2] - hint[axis]) / 2;
    left[axis + 2] = center;
    right[axis] = center;
    auto a = packLeaves(first, first + median, left, maximum, minimum);
    auto b = packLeaves(first + median, last, right, maximum, minimum);
    return unite(a, b);
  }

  std::vector<Record> records_;
  size_t size_ = 0;
};
}  // namespace drt
