// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <vector>

namespace odb {

// Merges the lines of one grid pattern into grid, which is kept sorted and
// unique.
void addGridLines(int origin, int count, int step, std::vector<int>& grid);

// Rebuilds grid from all patterns, sorted and unique.
void buildGridLines(const std::vector<int>& origins,
                    const std::vector<int>& counts,
                    const std::vector<int>& steps,
                    std::vector<int>& grid);

}  // namespace odb
