// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "sta/Transition.hh"

namespace sta {
class Instance;
class Scene;
}  // namespace sta

namespace rsz {

class Resizer;
struct DecompPlan;

// Pre-edit electrical baselines that are captured around a decomposition plan
// and verified against live STA slews and capacitances after the edit.

// Pre-edit max_transition slacks of one pin in one scene.
struct SceneSlewBaseline
{
  // Slots 0..1 track the ordinary vertex (rise/fall); slots 2..3 track the
  // distinct bidirectional driver vertex (rise/fall) on inout pins.
  static constexpr size_t kSlotCount = 4;
  // Scene the baseline was measured in.
  sta::Scene* scene{nullptr};
  // Pre-edit max_transition slack (s) per slot.
  std::array<float, kSlotCount> pre_slack_vrf{0.0f, 0.0f, 0.0f, 0.0f};
  // The slot has a max_transition limit.
  std::array<bool, kSlotCount> has_limit_vrf{false, false, false, false};
};

// Pre-edit max_capacitance slacks of one driver in one scene.
struct SceneCapBaseline
{
  // Scene the baseline was measured in.
  sta::Scene* scene{nullptr};
  // Pre-edit max_capacitance slack (F), indexed by RiseFall::index().
  std::array<float, sta::RiseFall::index_count> pre_slack_rf{0.0f, 0.0f};
};

// A pin near the victim, stored by ids and names so it resolves after the edit.
struct WatchedPinRef
{
  // The pin is a top-level port (dbBTerm), not an instance pin.
  bool is_bterm{false};
  // OpenDB id of the net the pin must still be on.
  uint32_t net_id{0};
  // OpenDB id of the pin's instance; unused for a port.
  uint32_t obj_id{0};
  // Master terminal name of an instance pin, or the port name.
  std::string term_name;
};

// A pin near the victim whose slew the post-edit check compares.
struct BoundarySlewPin
{
  WatchedPinRef ref;
  // Pre-edit slew slacks, one per scene with a limit.
  std::vector<SceneSlewBaseline> scene_slacks;
};

// A fanin net driver whose capacitance the post-edit check compares.
struct BoundaryCapDriver
{
  WatchedPinRef ref;
  // Pre-edit capacitance slacks, one per scene with a limit.
  std::vector<SceneCapBaseline> scene_caps;
};

// Slew slack of the victim's own input pin on one fanin net, the bound for
// the replacement cells' input pins on that net.
struct VictimInNetSlewBaseline
{
  // OpenDB id of the fanin net.
  uint32_t net_id{0};
  // Pre-edit slew slacks of the victim input, one per scene.
  std::vector<SceneSlewBaseline> scene_slacks;
};

// Pre-edit electrical baselines around one plan; the measured check after
// the edit rejects any new or worse slew/capacitance violation.
struct BoundarySlewWatch
{
  // OpenDB id of the plan's output net; 0 when nothing is watched there.
  uint32_t out_net_id{0};
  // Output driver slew slacks, one per scene.
  std::vector<SceneSlewBaseline> out_drvr_slacks;
  // Output driver capacitance slacks, one per scene.
  std::vector<SceneCapBaseline> out_drvr_caps;
  // Output net loads and other pins on the fanin nets.
  std::vector<BoundarySlewPin> pins;
  // Drivers of the fanin nets.
  std::vector<BoundaryCapDriver> cap_drivers;
  // Victim input slew slacks, one entry per fanin net.
  std::vector<VictimInNetSlewBaseline> victim_in_net_slews;
  // OpenDB ids of the replacement instances, recorded after the edit.
  std::vector<uint32_t> created_inst_ids;

  bool active() const
  {
    return out_net_id != 0U || !pins.empty() || !cap_drivers.empty()
           || !created_inst_ids.empty();
  }

  // Capture pre-apply slew/capacitance baselines on boundary nets and drivers.
  static BoundarySlewWatch capture(Resizer& resizer, const DecompPlan& plan);
  // Record newly materialized replacement instances so violated() also checks
  // internal drivers and newly created input receivers.
  void recordCreatedInsts(const Resizer& resizer,
                          const std::vector<sta::Instance*>& created_insts);
  // Verify post-apply STA slews and capacitances on boundary and created pins.
  bool violated(const Resizer& resizer) const;
};

}  // namespace rsz
