// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Kokkos-free NLDM lookup-table extraction, PVT scaling, axis merging, and
// bilinear resampling helpers shared between dbSta::LevelizedNldmTimer and
// rsz::PrimalDualGraphBuilder.

#pragma once

#include <vector>

#include "sta/LibertyClass.hh"
#include "sta/TableModel.hh"

namespace sta {

class LibertyCell;
class MinMax;
class Pvt;
class Scene;
class TimingArc;

namespace levelized_timer {

struct NormalizedTable
{
  std::vector<float> slew_axis;
  std::vector<float> cap_axis;
  std::vector<float> values;  // row-major [slew_idx * n_cap + cap_idx]
};

struct MergedArcTables
{
  std::vector<float> slew_axis;
  std::vector<float> cap_axis;
  std::vector<float> delay_values;
  std::vector<float> slew_values;
};

bool isSlewAxisVar(TableAxisVariable var);
bool isCapAxisVar(TableAxisVariable var);

// Compute the exact PVT scale factor applied by a TableModel by probing the
// first non-zero grid entry (scanning from the high corner downward).
float extractTableScale(const TableModel* model,
                        const LibertyCell* cell,
                        const Pvt* pvt);

// Extract a 0D, 1D, or 2D TableModel into normalized (slew, cap) axes with PVT
// scaling folded into the stored table entries.
bool extractNormalizedTable(const TableModel* model,
                            const LibertyCell* cell,
                            const Pvt* pvt,
                            NormalizedTable& out);

// Merge two monotonically ordered axes without losing dimensionality when one
// table is 0D/1D and the other is 2D.
std::vector<float> mergeAxis(const std::vector<float>& a,
                             const std::vector<float>& b);

// Bilinearly resample src onto a target (slew_axis, cap_axis) grid when delay
// and slew tables on the same arc have different axes.
std::vector<float> resampleTable(const NormalizedTable& src,
                                 const std::vector<float>& dst_slew,
                                 const std::vector<float>& dst_cap);

// Extract and union-grid-merge the delay and slew LUTs for a timing arc.
bool extractMergedArcTables(const TimingArc* arc,
                            const Scene* scene,
                            const MinMax* min_max,
                            const Pvt* pvt,
                            MergedArcTables& out);

}  // namespace levelized_timer
}  // namespace sta
