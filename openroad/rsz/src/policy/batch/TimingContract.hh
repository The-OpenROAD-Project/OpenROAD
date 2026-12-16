// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <utility>
#include <vector>

#include "sta/Delay.hh"

namespace sta {
class dbSta;
class MinMax;
class Pin;
class Vertex;
}  // namespace sta

namespace rsz {

// Setup and hold WS/TNS snapshot and cross-domain contract checks shared by
// optimization policies (Power, Hold, DRV, MegaOpt) that guard timing while
// optimizing another objective.
struct TimingContract
{
  // Float arrivals near 1 ns round at ~0.1 fs, and a re-estimated net moves
  // an untouched path by a few of those.
  static constexpr float kSlackNoise = 1e-15f;
  static constexpr float kDefaultTnsTolerance = 0.01f;

  sta::Slack setup_ws{0.0f};
  sta::Slack setup_tns{0.0f};
  sta::Slack hold_ws{0.0f};
  sta::Slack hold_tns{0.0f};

  // Capture the current global setup and hold WS/TNS from STA.
  static TimingContract measure(sta::dbSta* sta);

  // True when `ws` stays at or above `margin`, or no worse than `baseline`
  // when `baseline` is already below `margin`.
  static bool wsKept(sta::Slack ws, sta::Slack baseline, float margin);

  // True when `tns` stays within `tolerance` relative to `baseline`.
  static bool tnsKept(sta::Slack tns, sta::Slack baseline, float tolerance);

  bool setupKept(const TimingContract& now,
                 float setup_margin,
                 float tns_tolerance = kDefaultTnsTolerance) const;
  bool holdKept(const TimingContract& now,
                float hold_margin,
                float tns_tolerance = kDefaultTnsTolerance) const;
  bool satisfied(const TimingContract& now,
                 float setup_margin,
                 float hold_margin,
                 float tns_tolerance = kDefaultTnsTolerance) const;

  // Return endpoints below this baseline's WS bound for `min_max`, followed
  // by those that lost the most negative slack until TNS excess is covered.
  std::vector<sta::Vertex*> brokenEndpoints(
      sta::dbSta* sta,
      const TimingContract& now,
      const sta::MinMax* min_max,
      float margin,
      const std::vector<std::pair<const sta::Pin*, sta::Slack>>&
          pre_batch_endpoints,
      float tns_tolerance = kDefaultTnsTolerance) const;

  // Return endpoints whose slack for `min_max` fell below a uniform `floor`.
  static std::vector<sta::Vertex*> endpointsBelowFloor(
      sta::dbSta* sta,
      const sta::MinMax* min_max,
      float floor,
      const std::vector<std::pair<const sta::Pin*, sta::Slack>>&
          pre_batch_endpoints);
};

}  // namespace rsz
