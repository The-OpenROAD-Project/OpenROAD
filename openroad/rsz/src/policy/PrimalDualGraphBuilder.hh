// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Host-side extraction of PrimalDualGraphData from live Resizer / dbSta state.

#pragma once

#include <vector>

#include "PrimalDualGraph.hh"
#include "sta/LibertyClass.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class Scene;
class dbNetwork;
}  // namespace sta

namespace rsz {

class Resizer;

struct PrimalDualBuildResult
{
  PrimalDualGraphData graph;
  // Dense mapping from sizable instance index [0, num_sizable) back to live
  // OpenSTA Instance* and its swappable LibertyCell* candidate vector.
  std::vector<sta::Instance*> sizable_insts;
  std::vector<sta::LibertyCellSeq> sizable_cands;
};

// Compute auto-placeable standard-cell area in square meters.
double cellAreaMeters(const Resizer& resizer,
                      sta::dbNetwork* db_network,
                      sta::LibertyCell* cell);

// Extract deduplicated NLDM templates, swappable candidate tables, levelized
// CSR timing graph, and ERC limits directly from live Resizer / dbSta state
// for a non-null scene. Clock-network instances stay fixed so clock
// arrivals/slews remain valid frozen seeds.
PrimalDualBuildResult buildPrimalDualGraph(Resizer& resizer,
                                           const sta::Scene* scene);

}  // namespace rsz
