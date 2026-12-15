// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// One layer's boxes by track, for a layer whose wires run along one axis.

#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "odb/geom.h"
#include "odb/isotropy.h"

namespace pex {

// A layer's boxes in slots of one pitch across the axis its wires run
// along. A box is in every slot it touches, and a slot's boxes are sorted
// along the axis, so the boxes near a wire come from the slots near it
// without a search of the layer. Read-only once built.
class Tracks
{
 public:
  // A box: its extent along the tracks and across them, and its id.
  struct Item
  {
    int lo;  // along the tracks
    int hi;
    int across_lo;  // across the tracks
    int across_hi;
    int id;
  };

  // The slots that `boxes` (each with its id) would take in all at `pitch`
  // across `axis`: the cost of holding them by track.
  static int64_t slotItems(const std::vector<std::pair<odb::Rect, int>>& boxes,
                           odb::Orientation2D axis,
                           int pitch);

  // `axis` is the one the tracks run along; `pitch` is positive,
  // and the boxes span fewer slots across the tracks than an int holds.
  Tracks(const std::vector<std::pair<odb::Rect, int>>& boxes,
         odb::Orientation2D axis,
         int pitch);

  odb::Orientation2D axis() const { return axis_; }
  // The index of the slot holding `coordinate` across the tracks, or of the
  // first or last slot for one outside them all.
  int slot(const int64_t coordinate) const
  {
    const int64_t slot_index
        = coordinate < origin_ ? 0 : (coordinate - origin_) / pitch_;
    return static_cast<int>(std::min<int64_t>(slot_index, slots_ - 1));
  }
  odb::Rect rect(const Item& item) const
  {
    return axis_ == odb::horizontal
               ? odb::Rect(item.lo, item.across_lo, item.hi, item.across_hi)
               : odb::Rect(item.across_lo, item.lo, item.across_hi, item.hi);
  }

  // Calls f(item) for the boxes of the slot at `slot_index` that touch
  // [lo, hi] along the tracks, ascending by their low end.
  template <class F>
  void scan(int slot_index, int lo, int hi, F&& f) const;

  // Calls f(item) once for each box that touches [lo, hi] along the tracks
  // and [across_lo, across_hi] across them.
  template <class F>
  void visit(int lo, int hi, int across_lo, int across_hi, F&& f) const;

 private:
  odb::Orientation2D axis_;
  int pitch_;
  int64_t origin_ = 0;  // the first slot's low edge
  int slots_ = 1;
  // The slot at index s holds items_[start_[s], start_[s + 1]), ascending
  // by lo; reach_[i] is the greatest hi of its slot's items up to item i.
  std::vector<int> start_;
  std::vector<Item> items_;
  std::vector<int> reach_;
};

template <class F>
void Tracks::scan(const int slot_index, const int lo, const int hi, F&& f) const
{
  const int begin = start_[slot_index];
  const int end = start_[slot_index + 1];
  if (begin == end) {
    return;
  }
  const int last = static_cast<int>(
      std::upper_bound(
          items_.begin() + begin,
          items_.begin() + end,
          hi,
          [](const int bound, const Item& item) { return bound < item.lo; })
      - items_.begin());
  const int first = static_cast<int>(
      std::lower_bound(reach_.begin() + begin, reach_.begin() + last, lo)
      - reach_.begin());
  for (int i = first; i < last; i++) {
    if (items_[i].hi >= lo) {
      f(items_[i]);
    }
  }
}

template <class F>
void Tracks::visit(const int lo,
                   const int hi,
                   const int across_lo,
                   const int across_hi,
                   F&& f) const
{
  const int from = slot(across_lo);
  const int to = slot(across_hi);
  for (int slot_index = from; slot_index <= to; slot_index++) {
    scan(slot_index, lo, hi, [&](const Item& item) {
      // A box in several slots is given in the first of them visited.
      if (item.across_hi >= across_lo && item.across_lo <= across_hi
          && slot_index == std::max(from, slot(item.across_lo))) {
        f(item);
      }
    });
  }
}

}  // namespace pex
