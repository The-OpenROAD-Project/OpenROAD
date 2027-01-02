// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "DecomposeTypes.hh"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace odb {
class dbInst;
class dbModNet;
}  // namespace odb

namespace sta {
class Instance;
class Net;
}  // namespace sta

namespace rsz {

class DecomposeGuard;
class PaddedDensityGrid;
class PrimitiveCatalog;
class Resizer;

// Main-thread OpenDB/STA materializer for decomposition plans: validates live
// electrical/density headroom, nudges leaf coordinates, replaces victims, and
// invalidates boundary net parasitics.
class PlanMaterializer
{
 public:
  PlanMaterializer(Resizer& resizer,
                   const PrimitiveCatalog& catalog,
                   DecomposeGuard& guard,
                   PaddedDensityGrid& padded_density_grid,
                   const TimingModelConfig& timing_model);

  bool applyPlan(const DecompPlan& plan,
                 std::vector<sta::Instance*>& created_insts,
                 bool check_live_max_cap = false);

 private:
  // Where and how applyPlan() creates the plan's cells and nets.
  struct PlanInstantiateSpec
  {
    sta::Instance* parent{nullptr};
    bool victim_placed{true};
    std::string base_name;
    odb::dbSigType sig_type{odb::dbSigType::SIGNAL};
    const std::vector<sta::Net*>* in_sta_nets{nullptr};
    const std::vector<odb::dbModNet*>* in_hier_nets{nullptr};
    sta::Net* out_sta_net{nullptr};
    odb::dbModNet* out_hier_net{nullptr};
    const std::vector<odb::Point>* node_locs{nullptr};
  };

  bool canMaterializePlan(const DecompPlan& plan) const;
  void assignNodeLocations(const DecompPlan& plan,
                           const odb::Point& orig_loc,
                           const std::vector<odb::Point>& in_locs,
                           std::vector<odb::Point>& node_locs) const;
  void instantiatePlanNodes(const DecompPlan& plan,
                            const PlanInstantiateSpec& spec,
                            std::vector<sta::Instance*>& created_insts);
  void disconnectInstancePins(sta::Instance* inst) const;
  bool collectPlanInputNets(sta::Instance* orig_inst,
                            sta::Instance* sink_inst,
                            const DecompPlan& plan,
                            std::vector<sta::Net*>& in_sta_nets,
                            std::vector<odb::dbModNet*>& in_hier_nets,
                            std::vector<odb::Point>& in_locs) const;
  bool preservesPlanMaxCap(sta::Instance* orig_inst,
                           sta::Instance* sink_inst,
                           const DecompPlan& plan,
                           const std::vector<sta::Net*>& in_sta_nets) const;
  bool preservesPlanMaxFanout(sta::Instance* orig_inst,
                              sta::Instance* sink_inst,
                              const DecompPlan& plan,
                              const std::vector<sta::Net*>& in_sta_nets,
                              sta::Net* out_sta_net) const;
  double computePlanPaddedDeltaDbu2(odb::dbInst* db_anchor,
                                    odb::dbInst* db_secondary,
                                    const DecompPlan& plan) const;

  Resizer& resizer_;
  const PrimitiveCatalog& catalog_;
  DecomposeGuard& guard_;
  PaddedDensityGrid& padded_density_grid_;
  const TimingModelConfig& timing_model_;
};

}  // namespace rsz
