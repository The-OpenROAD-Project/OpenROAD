// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DiamondSearch.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "dpl/Opendp.h"
#include "infrastructure/Coordinates.h"

namespace dpl {

DiamondVisited::DiamondVisited(const GridPt center) : center_(center)
{
  insert(center);
}

std::vector<DiamondVisited::Interval>& DiamondVisited::rows(const GridY y,
                                                            size_t& index)
{
  const int offset = y.v - center_.y.v;
  if (offset >= 0) {
    index = offset;
    return up_;
  }
  index = -offset - 1;
  return down_;
}

const DiamondVisited::Interval* DiamondVisited::findRow(const GridY y) const
{
  const int offset = y.v - center_.y.v;
  const std::vector<Interval>& rows = offset >= 0 ? up_ : down_;
  const size_t index = offset >= 0 ? offset : -offset - 1;
  return index < rows.size() ? &rows[index] : nullptr;
}

bool DiamondVisited::contains(const GridPt& p) const
{
  const Interval* row = findRow(p.y);
  return row != nullptr && p.x >= row->lo && p.x <= row->hi;
}

void DiamondVisited::insert(const GridPt& p)
{
  size_t index;
  std::vector<Interval>& rows = this->rows(p.y, index);
  if (index == rows.size()) {
    // The next row out.
    rows.push_back({.lo = p.x, .hi = p.x});
    return;
  }
  assert(index < rows.size());
  Interval& row = rows[index];
  // A neighbor of the interval, on one side or the other.
  assert(p.x == row.lo - 1 || p.x == row.hi + 1);
  if (p.x == row.lo - 1) {
    row.lo = p.x;
  } else {
    row.hi = p.x;
  }
}

void DiamondQueue::push(const int distance, const int sequence, const GridPt& p)
{
  const int step = distance - last_distance_;
  assert(step >= 0);
  auto fifo = std::ranges::find(fifos_, step, &Fifo::step);
  if (fifo == fifos_.end()) {
    fifos_.push_back({.step = step, .entries = {}, .head = 0});
    fifo = fifos_.end() - 1;
  }
  fifo->entries.push_back({.distance = distance, .sequence = sequence, .p = p});
  size_++;
}

GridPt DiamondQueue::pop()
{
  Fifo* least = nullptr;
  for (Fifo& fifo : fifos_) {
    if (fifo.head == fifo.entries.size()) {
      continue;
    }
    const Entry& head = fifo.entries[fifo.head];
    if (least == nullptr) {
      least = &fifo;
      continue;
    }
    const Entry& least_head = least->entries[least->head];
    if (std::tie(head.distance, head.sequence)
        < std::tie(least_head.distance, least_head.sequence)) {
      least = &fifo;
    }
  }
  if (least == nullptr) {
    throw std::logic_error("DiamondQueue::pop on an empty queue");
  }
  const Entry& entry = least->entries[least->head++];
  last_distance_ = entry.distance;
  size_--;
  return entry.p;
}

}  // namespace dpl
