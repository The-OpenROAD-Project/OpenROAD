// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "dbGridLines.h"

#include <algorithm>
#include <cstddef>
#include <vector>

#include "utl/algorithms.h"

namespace odb {

// Appends a pattern's lines in ascending order.
static void appendLines(const int origin,
                        const int count,
                        const int step,
                        std::vector<int>& grid)
{
  const std::ptrdiff_t start = grid.size();
  int coord = origin;
  for (int i = 0; i < count; ++i) {
    grid.push_back(coord);
    coord += step;
  }
  if (step < 0) {
    std::reverse(grid.begin() + start, grid.end());
  }
}

void addGridLines(const int origin,
                  const int count,
                  const int step,
                  std::vector<int>& grid)
{
  const std::ptrdiff_t old_size = grid.size();
  appendLines(origin, count, step, grid);
  const auto mid = grid.begin() + old_size;
  // A zero step repeats a line, so the new range may hold duplicates.
  std::ranges::inplace_merge(grid, mid);
  const auto dups = std::ranges::unique(grid);
  grid.erase(dups.begin(), dups.end());
}

void buildGridLines(const std::vector<int>& origins,
                    const std::vector<int>& counts,
                    const std::vector<int>& steps,
                    std::vector<int>& grid)
{
  grid.clear();
  for (std::size_t i = 0; i < origins.size(); ++i) {
    appendLines(origins[i], counts[i], steps[i], grid);
  }
  utl::sort_and_unique(grid);
}

}  // namespace odb
