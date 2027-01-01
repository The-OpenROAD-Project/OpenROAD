// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Tracks.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

#include "odb/geom.h"
#include "odb/isotropy.h"

namespace pex {

int64_t Tracks::slotItems(const std::vector<std::pair<odb::Rect, int>>& boxes,
                          const odb::Orientation2D axis,
                          const int pitch)
{
  const odb::Orientation2D across = axis.turn_90();
  int64_t origin = std::numeric_limits<int64_t>::max();
  for (const auto& [rect, id] : boxes) {
    origin = std::min<int64_t>(origin, rect.low(across));
  }
  int64_t items = 0;
  for (const auto& [rect, id] : boxes) {
    items += ((rect.high(across) - origin) / pitch)
             - ((rect.low(across) - origin) / pitch) + 1;
  }
  return items;
}

Tracks::Tracks(const std::vector<std::pair<odb::Rect, int>>& boxes,
               const odb::Orientation2D axis,
               const int pitch)
    : axis_(axis), pitch_(pitch)
{
  const odb::Orientation2D across = axis.turn_90();
  if (boxes.empty()) {
    start_.assign(2, 0);
    return;
  }
  int64_t last = std::numeric_limits<int64_t>::min();
  origin_ = std::numeric_limits<int64_t>::max();
  for (const auto& [rect, id] : boxes) {
    origin_ = std::min<int64_t>(origin_, rect.low(across));
    last = std::max<int64_t>(last, rect.high(across));
  }
  slots_ = static_cast<int>(((last - origin_) / pitch_) + 1);
  // (slot, item), sorted by slot, then along the tracks, then by id.
  std::vector<std::pair<int, Item>> placed;
  for (const auto& [rect, id] : boxes) {
    const Item item{
        .lo = rect.low(axis),
        .hi = rect.high(axis),
        .across_lo = rect.low(across),
        .across_hi = rect.high(across),
        .id = id,
    };
    for (int slot_index = slot(item.across_lo);
         slot_index <= slot(item.across_hi);
         slot_index++) {
      placed.emplace_back(slot_index, item);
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
  for (const auto& [slot_index, item] : placed) {
    start_[slot_index + 1]++;
    reach_.push_back(slot_index == slot_of_last
                         ? std::max(reach_.back(), item.hi)
                         : item.hi);
    slot_of_last = slot_index;
    items_.push_back(item);
  }
  for (int slot_index = 0; slot_index < slots_; slot_index++) {
    start_[slot_index + 1] += start_[slot_index];
  }
}

}  // namespace pex
