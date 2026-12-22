// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveScorer.hh"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"
#include "sta/Transition.hh"

namespace sta {
class Instance;
class LibertyCell;
class Pin;
class Pvt;
class Scene;
class TimingArc;
}  // namespace sta

namespace rsz {

// Per-scene electrical data of one Pareto hold buffer cell tier, precomputed
// once in HoldBufferGenerator::startPhase() and shared across all targets.
struct HoldBufferCellSceneModel
{
  std::array<const sta::TimingArc*, sta::RiseFall::index_count> min_arcs{};
  std::array<const sta::TimingArc*, sta::RiseFall::index_count> max_arcs{};
  float buf_in_cap_min{0.0f};
  float buf_in_cap_max{0.0f};
  float buf_out_max_cap_limit{0.0f};
  float buf_out_slew_limit{0.0f};
};

// One Pareto-selected hold buffer cell tier with its area relative to the
// primary hold buffer cell and per-scene models.
struct HoldBufferCellModel
{
  sta::LibertyCell* buffer_cell{nullptr};
  float area_ratio{1.0f};
  std::vector<HoldBufferCellSceneModel> scenes;
};

// Per-scene electrical snapshot of the target driver pin, prepared once per
// target on the main thread and shared across all candidate buffer tiers.
struct HoldBufferDriverScene
{
  const sta::Scene* scene{nullptr};
  const sta::Pvt* min_pvt{nullptr};
  const sta::Pvt* max_pvt{nullptr};
  std::array<float, sta::RiseFall::index_count> drvr_min_slew{};
  std::array<float, sta::RiseFall::index_count> drvr_max_slew{};
  float drvr_cap_headroom{std::numeric_limits<float>::infinity()};
  float drvr_drive_res_min{0.0f};
  float drvr_drive_res_max{0.0f};
  float wire_cap_per_m{0.0f};
};

// Per-scene electrical data of one hold-violating fanout load pin, aligned 1:1
// with HoldBufferInput::driver_scenes.
struct HoldBufferLoadScene
{
  float pin_cap_min{0.0f};
  float pin_cap_max{0.0f};
  // Max-transition limit on this load pin in this scene (0 = none).
  float load_slew_limit{0.0f};
};

// One hold-violating fanout load pin on the target driver net.
struct HoldBufferLoadInfo
{
  sta::Pin* pin{nullptr};
  odb::Point loc;
  float hold_deficit{0.0f};
  float setup_headroom{std::numeric_limits<float>::infinity()};
  // Per-scene pin caps and max_transition limits aligned 1:1 with
  // driver_scenes.
  std::vector<HoldBufferLoadScene> scenes;
  std::vector<HoldCoveredEndpoint> covered_endpoints;

  float maxPinCap() const
  {
    float cap = 0.0f;
    for (const HoldBufferLoadScene& scene : scenes) {
      cap = std::max(cap, scene.pin_cap_max);
    }
    return cap;
  }
};

// One wire fanout load pin on the target driver net with its min-corner hold
// slack and max-corner setup headroom, used to model unbuffered sibling
// regression from driver capacitance changes and to report guardedSidePins().
struct HoldBufferFanoutPin
{
  const sta::Pin* pin{nullptr};
  odb::Point loc{};
  float hold_slack{std::numeric_limits<float>::infinity()};
  float setup_headroom{std::numeric_limits<float>::infinity()};
};

// Main-thread prepared snapshot for HoldBufferCandidate planning and apply.
struct HoldBufferInput
{
  sta::Net* drvr_net{nullptr};
  odb::Point drvr_loc;
  const sta::Pin* target_load_pin{nullptr};
  bool allow_setup_violations{false};
  int max_buffers{4};
  double dbu_to_meters{1.0e-9};
  float hold_margin{0.0f};
  float side_slack_floor{-std::numeric_limits<float>::infinity()};
  std::shared_ptr<const std::vector<HoldBufferCellModel>> buffer_tiers;
  std::vector<HoldBufferDriverScene> driver_scenes;
  std::vector<HoldBufferLoadInfo> loads;
  std::vector<HoldBufferFanoutPin> fanout_pins;
};

// Electrical evaluation of one planned hold buffer chain on its selected load
// subset, computed once during candidate planning (worker-safe).
struct HoldBufferChainEval
{
  bool legal{false};
  float added_min_delay{0.0f};
  // Buffer-chain + downstream-slew max delay (non-decreasing in prefix cap).
  float added_max_delay{0.0f};
  // Same-scene sum including driver max slowdown when buf_in_cap_max exceeds
  // the replaced load cap + upstream wire cap shed.
  float total_max_delay{0.0f};
  float max_drvr_speedup_min{0.0f};
  float max_drvr_slowdown_max{0.0f};
  std::vector<float> scene_max_slews;
  float wire_detour_ratio{0.0f};
  bool drvr_cap_failed{false};
  bool buf_drv_failed{false};
  bool missing_arc{false};
};

// Immutable planned physical subset and electrical characteristics of one
// HoldBufferCandidate proposal.
struct HoldBufferPlan
{
  std::vector<const HoldBufferLoadInfo*> selected_loads;
  std::vector<sta::Pin*> selected_load_pins;
  HoldBufferChainEval eval;
  std::string_view reject_reason;
};

// Domain-neutral, MT-safe hold delay buffer insertion proposal.  Plans a chain
// of `buffer_count` instances of a Pareto-selected hold buffer tier shared
// across the maximal setup-, DRV-, and locality-legal subset of hold-violating
// fanout loads on the driver net.  Objective scoring lives in policy/hold/.
class HoldBufferCandidate : public MoveCandidate
{
 public:
  HoldBufferCandidate(Resizer& resizer,
                      const Target& target,
                      std::shared_ptr<const HoldBufferInput> input,
                      size_t tier_index,
                      int buffer_count);

  Estimate accept(const MoveScorer& scorer) const override
  {
    return scorer.score(*this);
  }
  MoveResult apply() override;
  MoveImpact impact() const override;
  std::vector<std::pair<const sta::Pin*, float>> guardedSidePinSlacks()
      const override;
  MoveType type() const override { return MoveType::kHoldBuffer; }

  const HoldBufferInput& input() const { return *input_; }
  const HoldBufferCellModel* tierModel() const;
  const HoldBufferPlan& plan() const { return plan_; }
  int bufferCount() const { return buffer_count_; }
  sta::LibertyCell* bufferCell() const;
  float estimatedMinDelay() const { return plan_.eval.added_min_delay; }
  float estimatedMaxDelay() const { return plan_.eval.total_max_delay; }
  const std::vector<const HoldBufferLoadInfo*>& selectedLoads() const
  {
    return plan_.selected_loads;
  }
  const std::vector<sta::Instance*>& createdBuffers() const
  {
    return created_buffers_;
  }
  const std::vector<HoldBufferFanoutPin>& fanoutPins() const
  {
    return input_->fanout_pins;
  }

 private:
  std::shared_ptr<const HoldBufferInput> input_;
  size_t tier_index_{0};
  int buffer_count_{1};
  HoldBufferPlan plan_;
  std::vector<sta::Instance*> created_buffers_;
};

}  // namespace rsz
