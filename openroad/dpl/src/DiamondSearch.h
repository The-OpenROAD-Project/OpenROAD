// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <vector>

#include "dpl/Opendp.h"
#include "infrastructure/Coordinates.h"

namespace dpl {

// The two containers of LegalSiteFinder::diamondSearch. The search pops
// grid points in order of their distance from the center, ties in the
// order they were pushed, and pushes every in-bounds neighbor of a popped
// point that was never pushed, whether or not the cell fits there. So
// when the center is in bounds, a point at a smaller distance than the
// one being popped was popped before it (a monotone staircase from the
// center reaches it through nearer points, all in bounds), and a pushed
// neighbor is always farther than the point that pushed it.

// The points pushed so far. With the center in bounds, the pushed points
// of each row form one interval containing the center's column (the
// popped points of a row are the nearer ones, an interval about the
// center, and the pushed ones add a point at either end and the popped
// intervals of the rows above and below), and the rows with any form one
// range containing the center's row. One interval a row then answers
// exactly what a set of the points does, in constant time. Only for a
// center in bounds; LegalSiteFinder::diamondSearch keeps a set and a
// binary heap for a center out of bounds (a group cell placed outside its
// group, a cell off the grid).
class DiamondVisited
{
 public:
  explicit DiamondVisited(GridPt center);

  bool contains(const GridPt& p) const;
  // p must not be contained.
  void insert(const GridPt& p);

 private:
  struct Interval
  {
    GridX lo;
    GridX hi;
  };

  // Rows center.y, center.y + 1, ... in up_; center.y - 1, center.y - 2,
  // ... in down_.
  std::vector<Interval>& rows(GridY y, size_t& index);
  const Interval* findRow(GridY y) const;

  const GridPt center_;
  std::vector<Interval> up_;
  std::vector<Interval> down_;
};

// The points pushed and not yet popped, popped by (distance, sequence).
// A point is pushed right after its neighbor was popped, at that
// neighbor's distance plus one step: a site width across, a row height up
// or down. Points pop in distance order, so the points pushed with one
// step size arrive in (distance, sequence) order already, and a FIFO per
// step size, the pop taking the least of their heads, gives the binary
// heap's order in constant time. A grid has a site width and one row
// height, or a few for mixed-height rows.
class DiamondQueue
{
 public:
  void push(int distance, int sequence, const GridPt& p);
  bool empty() const { return size_ == 0; }
  GridPt pop();

 private:
  struct Entry
  {
    int distance;
    int sequence;
    GridPt p;
  };
  struct Fifo
  {
    int step;
    std::vector<Entry> entries;
    size_t head = 0;
  };

  std::vector<Fifo> fifos_;
  int last_distance_ = 0;
  size_t size_ = 0;
};

}  // namespace dpl
