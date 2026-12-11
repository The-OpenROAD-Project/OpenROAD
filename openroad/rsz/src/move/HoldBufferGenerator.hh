// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/HoldBufferCandidate.hh"
#include "move/MoveGenerator.hh"
#include "rsz/Resizer.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"

namespace rsz {

// Domain-neutral MT-safe generator for hold delay buffer insertion on nets
// feeding one or more hold-violating load pins.  Precomputes a compact Pareto
// set of representative hold buffer delay/area tiers in startPhase() and emits
// single-cell candidates across those tiers plus multi-stage chains on the
// primary hold buffer.
class HoldBufferGenerator : public MoveGenerator
{
 public:
  static constexpr int kMaxHoldBuffersPerMove = 4;
  static constexpr size_t kMaxHoldBufferTiers = 4;

  explicit HoldBufferGenerator(const GeneratorContext& context);

  MoveType type() const override { return MoveType::kHoldBuffer; }
  PrepareCacheMask prepareRequirements() const override
  {
    return kNoPrepareCache;
  }
  void startPhase(size_t worker_count) override;
  void setSideSlackFloor(float floor) { side_slack_floor_ = floor; }
  // Policy-supplied map of in-group pin hold slacks under -path_group (null
  // when no path group is active or in standalone invocations).
  void setGroupSidePinSlacks(
      const std::unordered_map<const sta::Pin*, float>* group_side_pin_slacks)
  {
    group_side_pin_slacks_ = group_side_pin_slacks;
  }
  const std::vector<HoldBufferCellModel>* bufferTiers() const;
  static float loadCapForScene(const sta::Network* network,
                               const sta::Pin* load_pin,
                               const sta::Scene* scene,
                               const sta::MinMax* min_max);
  static float driverDriveResistance(const sta::Network* network,
                                     const sta::Pin* drvr_pin,
                                     const sta::Scene* scene,
                                     const sta::MinMax* min_max);
  bool hasBufferTiers() const;
  bool isApplicable(const Target& target) const override;
  void prepareInputs(Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

 private:
  void ensureHoldBufferTiers() const;

  mutable std::shared_ptr<const std::vector<HoldBufferCellModel>> buffer_tiers_;
  std::optional<float> side_slack_floor_;
  const std::unordered_map<const sta::Pin*, float>* group_side_pin_slacks_
      = nullptr;
};

}  // namespace rsz
