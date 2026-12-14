// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "Tracks.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

#include "odb/geom.h"

namespace pex {

namespace {

int acrossLo(const odb::Rect& r, const int axis)
{
  return axis == 0 ? r.yMin() : r.xMin();
}

int acrossHi(const odb::Rect& r, const int axis)
{
  return axis == 0 ? r.yMax() : r.xMax();
}

}  // namespace

int64_t Tracks::slotItems(const std::vector<std::pair<odb::Rect, int>>& boxes,
                          const int axis,
                          const int pitch)
{
  int64_t origin = std::numeric_limits<int64_t>::max();
  for (const auto& [rect, id] : boxes) {
    origin = std::min<int64_t>(origin, acrossLo(rect, axis));
  }
  int64_t items = 0;
  for (const auto& [rect, id] : boxes) {
    items += ((acrossHi(rect, axis) - origin) / pitch)
             - ((acrossLo(rect, axis) - origin) / pitch) + 1;
  }
  return items;
}

Tracks::Tracks(const std::vector<std::pair<odb::Rect, int>>& boxes,
               const int axis,
               const int pitch)
    : axis_(axis), pitch_(pitch)
{
  if (boxes.empty()) {
    start_.assign(2, 0);
    return;
  }
  int64_t last = std::numeric_limits<int64_t>::min();
  origin_ = std::numeric_limits<int64_t>::max();
  for (const auto& [rect, id] : boxes) {
    origin_ = std::min<int64_t>(origin_, acrossLo(rect, axis));
    last = std::max<int64_t>(last, acrossHi(rect, axis));
  }
  slots_ = static_cast<int>(((last - origin_) / pitch_) + 1);
  // (slot, item), sorted by slot, then along the tracks, then by id.
  std::vector<std::pair<int, Item>> placed;
  for (const auto& [rect, id] : boxes) {
    const Item item{
        .lo = axis == 0 ? rect.xMin() : rect.yMin(),
        .hi = axis == 0 ? rect.xMax() : rect.yMax(),
        .across_lo = acrossLo(rect, axis),
        .across_hi = acrossHi(rect, axis),
        .id = id,
    };
    for (int k = slot(item.across_lo); k <= slot(item.across_hi); k++) {
      placed.emplace_back(k, item);
    }
  }
  std::ranges::sort(placed, [](const auto& a, const auto& b) {
    return std::tuple{a.first, a.second.lo, a.second.id}
           < std::tuple{b.first, b.second.lo, b.second.id};
  });
  start_.assign(slots_ + 1, 0);
  items_.reserve(placed.size());
  reach_.reserve(placed.size());
  int slot_of_last = -1;
  for (const auto& [k, item] : placed) {
    start_[k + 1]++;
    reach_.push_back(k == slot_of_last ? std::max(reach_.back(), item.hi)
                                       : item.hi);
    slot_of_last = k;
    items_.push_back(item);
  }
  for (int k = 0; k < slots_; k++) {
    start_[k + 1] += start_[k];
  }
}

}  // namespace pex
