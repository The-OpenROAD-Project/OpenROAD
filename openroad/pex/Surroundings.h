// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The questions extraction asks about the boxes around one: which overlap
// a rectangle, which lie beside a box, and which lie nearest past its end.

#pragma once

#include <vector>

#include "odb/geom.h"
#include "odb/isotropy.h"

namespace pex {

// The boxes of a layer beside a box: wholly on one side of `rect` across
// `axis`, `min_gap` to `reach` from it, overlapping it along the axis over
// a length, and touching `within`. Of these, the ones that no nearer one,
// or one as near with a lower id, covers along all of their own overlap
// with `rect`: over any span of `rect` one such box covers, the nearest
// that does is among them.
struct BesideQuery
{
  odb::Rect rect;
  odb::Orientation2D axis;
  bool high;    // on the side of greater coordinates
  int min_gap;  // at least 0
  int reach;
  odb::Rect within;
};

// The boxes of a layer past an end of a box: wholly past the end of `rect`
// along `axis`, within `reach` of it (touching counts), overlapping its
// extent across the axis by at least `overlap`. Of these, the nearest, and
// every one as near.
struct PastQuery
{
  odb::Rect rect;
  odb::Orientation2D axis;
  bool high;  // past the end of greater coordinates
  int reach;
  double overlap;  // at least 0
};

// The boxes around a box, by id. Each answer is appended to `out`; a box
// may be given more than once.
class Surroundings
{
 public:
  virtual ~Surroundings() = default;

  // The boxes of `layer` that overlap `rect`, edges touching included.
  virtual void overlapping(int layer,
                           const odb::Rect& rect,
                           std::vector<int>& out) = 0;
  virtual void beside(int layer,
                      const BesideQuery& query,
                      std::vector<int>& out) = 0;
  virtual void past(int layer, const PastQuery& query, std::vector<int>& out)
      = 0;
};

}  // namespace pex
