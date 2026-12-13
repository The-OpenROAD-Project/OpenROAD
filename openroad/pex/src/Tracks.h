// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// One layer's boxes by track, for a layer whose wires run along one axis.

#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "odb/geom.h"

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
    int lo;
    int hi;
    int c0;
    int c1;
    int id;
  };

  // The slots that `boxes` (each with its id) would take in all at `pitch`
  // across `axis`: the cost of holding them by track.
  static int64_t slotItems(const std::vector<std::pair<odb::Rect, int>>& boxes,
                           int axis,
                           int pitch);

  // `axis` is the one the tracks run along (0: x); `pitch` is positive,
  // and the boxes span fewer slots across the tracks than an int holds.
  Tracks(const std::vector<std::pair<odb::Rect, int>>& boxes,
         int axis,
         int pitch);

  int axis() const { return axis_; }
  // The slot holding coordinate `c` across the tracks, or the first or
  // last slot for one outside them all.
  int slot(const int64_t c) const
  {
    const int64_t k = c < origin_ ? 0 : (c - origin_) / pitch_;
    return static_cast<int>(std::min<int64_t>(k, slots_ - 1));
  }
  odb::Rect rect(const Item& item) const
  {
    return axis_ == 0 ? odb::Rect(item.lo, item.c0, item.hi, item.c1)
                      : odb::Rect(item.c0, item.lo, item.c1, item.hi);
  }

  // Calls f(item) for the boxes of slot `k` that touch [lo, hi] along the
  // tracks, ascending by their low end.
  template <class F>
  void scan(int k, int lo, int hi, F&& f) const;

  // Calls f(item) once for each box that touches [lo, hi] along the tracks
  // and [c0, c1] across them.
  template <class F>
  void visit(int lo, int hi, int c0, int c1, F&& f) const;

 private:
  int axis_;
  int pitch_;
  int64_t origin_ = 0;  // the first slot's low edge
  int slots_ = 1;
  // Slot k holds items_[start_[k], start_[k + 1]), ascending by lo;
  // reach_[i] is the greatest hi of its slot's items up to item i.
  std::vector<int> start_;
  std::vector<Item> items_;
  std::vector<int> reach_;
};

template <class F>
void Tracks::scan(const int k, const int lo, const int hi, F&& f) const
{
  const int begin = start_[k];
  const int end = start_[k + 1];
  if (begin == end) {
    return;
  }
  const int last = static_cast<int>(
      std::upper_bound(items_.begin() + begin,
                       items_.begin() + end,
                       hi,
                       [](const int x, const Item& i) { return x < i.lo; })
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
                   const int c0,
                   const int c1,
                   F&& f) const
{
  const int from = slot(c0);
  const int to = slot(c1);
  for (int k = from; k <= to; k++) {
    scan(k, lo, hi, [&](const Item& item) {
      // A box in several slots is given in the first of them visited.
      if (item.c1 >= c0 && item.c0 <= c1
          && k == std::max(from, slot(item.c0))) {
        f(item);
      }
    });
  }
}

}  // namespace pex
