// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <array>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/HoldBufferCandidate.hh"
#include "sta/Delay.hh"
#include "sta/Transition.hh"

namespace sta {
class Pin;
}  // namespace sta

namespace rsz {

class MoveCandidate;
class PathGroupFilter;
class Resizer;

// Post-batch path-group hold slack map and culprit pin sets used during
// HoldPolicy salvage under `-path_group`.
struct PostBatchGroupCulprits
{
  std::unordered_map<const sta::Pin*, sta::Slack> slacks;
  std::unordered_set<const sta::Pin*> broken_pins;
  std::unordered_map<const sta::Pin*, sta::Slack> pin_min_slacks;
};

// Manages lazy, chunk-scoped `-path_group` side-pin and opposite-transition
// hold slack caches for HoldPolicy so estimation and salvage stay
// scoped to the active path group without whole-design endpoint queries.
class HoldPathGroupScope
{
 public:
  using RfSlackArray = std::array<float, sta::RiseFall::index_count>;
  using DriverRfMap = std::unordered_map<const sta::Pin*, RfSlackArray>;

  void clear();

  // Record a pin lying on a violating in-group endpoint path.
  void recordEndpointPathPin(const sta::Pin* pin, float slack_f);
  // Record a driver's min hold slack for one transition on an in-group path.
  void recordDriverRfSlack(const sta::Pin* pin,
                           const sta::RiseFall* rf,
                           float slack_f);

  // Lazily populate near-margin in-group side-pin and opposite-transition
  // slacks for the drivers in `targets`.
  void prepareForChunk(
      Resizer& resizer,
      const PathGroupFilter& path_group,
      const std::vector<Target>& targets,
      const std::unordered_map<const sta::Pin*,
                               std::vector<HoldCoveredEndpoint>>&
          driver_covered_endpoints,
      const std::unordered_map<const sta::Pin*, std::vector<HoldLoadEndpoints>>&
          driver_load_endpoints,
      const std::vector<HoldBufferCellModel>* buffer_tiers,
      float hold_margin);

  // Scope a slowdown target's EstimatorContext fanin side loads and
  // opposite-transition slack to the active path group.
  void applyEstimatorScope(EstimatorContext& ctx,
                           const sta::Pin* driver_pin) const;

  const std::unordered_map<const sta::Pin*, float>& sidePinSlacks() const
  {
    return side_pin_slacks_;
  }

  static PostBatchGroupCulprits collectPostBatchCulprits(
      Resizer& resizer,
      const PathGroupFilter& path_group,
      const std::vector<MoveCandidate*>& candidates,
      sta::Slack pre_batch_wns,
      float hold_margin,
      bool tns_regressed);

 private:
  std::unordered_map<const sta::Pin*, float> side_pin_slacks_;
  DriverRfMap driver_rf_slacks_;
  std::unordered_map<const sta::Pin*, float> queried_side_bounds_;
  std::unordered_set<const sta::Pin*> queried_rf_drivers_;
};

}  // namespace rsz
