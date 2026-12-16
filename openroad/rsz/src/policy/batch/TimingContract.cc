// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/batch/TimingContract.hh"

#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

TimingContract TimingContract::measure(sta::dbSta* sta)
{
  const sta::MinMax* max = sta::MinMax::max();
  const sta::MinMax* min = sta::MinMax::min();
  return {
      .setup_ws = sta->worstSlack(max),
      .setup_tns = sta->totalNegativeSlack(max),
      .hold_ws = sta->worstSlack(min),
      .hold_tns = sta->totalNegativeSlack(min),
  };
}

bool TimingContract::wsKept(const sta::Slack ws,
                            const sta::Slack baseline,
                            const float margin)
{
  return std::min(sta::delayAsFloat(ws) - margin, 0.0f)
         >= std::min(sta::delayAsFloat(baseline) - margin, 0.0f) - kSlackNoise;
}

bool TimingContract::tnsKept(const sta::Slack tns,
                             const sta::Slack baseline,
                             const float tolerance)
{
  return !sta::fuzzyLess(sta::delayAsFloat(tns),
                         sta::delayAsFloat(baseline) * (1.0f + tolerance));
}

bool TimingContract::setupKept(const TimingContract& now,
                               const float setup_margin,
                               const float tns_tolerance) const
{
  return wsKept(now.setup_ws, setup_ws, setup_margin)
         && tnsKept(now.setup_tns, setup_tns, tns_tolerance);
}

bool TimingContract::holdKept(const TimingContract& now,
                              const float hold_margin,
                              const float tns_tolerance) const
{
  return wsKept(now.hold_ws, hold_ws, hold_margin)
         && tnsKept(now.hold_tns, hold_tns, tns_tolerance);
}

bool TimingContract::satisfied(const TimingContract& now,
                               const float setup_margin,
                               const float hold_margin,
                               const float tns_tolerance) const
{
  return setupKept(now, setup_margin, tns_tolerance)
         && holdKept(now, hold_margin, tns_tolerance);
}

std::vector<sta::Vertex*> TimingContract::endpointsBelowFloor(
    sta::dbSta* sta,
    const sta::MinMax* min_max,
    const float floor,
    const std::vector<std::pair<const sta::Pin*, sta::Slack>>&
        pre_batch_endpoints)
{
  sta::Graph* graph = sta->graph();
  std::vector<sta::Vertex*> broken;
  for (const auto& [pin, before] : pre_batch_endpoints) {
    sta::Vertex* vertex = graph->pinLoadVertex(pin);
    if (vertex != nullptr
        && sta::delayAsFloat(sta->slack(vertex, min_max))
               < floor - kSlackNoise) {
      broken.push_back(vertex);
    }
  }
  return broken;
}

std::vector<sta::Vertex*> TimingContract::brokenEndpoints(
    sta::dbSta* sta,
    const TimingContract& now,
    const sta::MinMax* min_max,
    const float margin,
    const std::vector<std::pair<const sta::Pin*, sta::Slack>>&
        pre_batch_endpoints,
    const float tns_tolerance) const
{
  sta::Graph* graph = sta->graph();
  const bool hold = min_max == sta::MinMax::min();
  const float ws_bound
      = std::min(sta::delayAsFloat(hold ? hold_ws : setup_ws) - margin, 0.0f);
  float excess
      = sta::delayAsFloat(hold ? hold_tns : setup_tns) * (1.0f + tns_tolerance)
        - sta::delayAsFloat(hold ? now.hold_tns : now.setup_tns);
  std::vector<sta::Vertex*> broken;
  std::vector<std::pair<float, sta::Vertex*>> drops;
  for (const auto& [pin, before] : pre_batch_endpoints) {
    sta::Vertex* vertex = graph->pinLoadVertex(pin);
    if (vertex == nullptr) {
      continue;
    }
    const float after = sta::delayAsFloat(sta->slack(vertex, min_max));
    const float drop
        = std::min(sta::delayAsFloat(before), 0.0f) - std::min(after, 0.0f);
    if (std::min(after - margin, 0.0f) < ws_bound - kSlackNoise) {
      broken.push_back(vertex);
      excess -= std::max(drop, 0.0f);
    } else if (drop > 0.0f) {
      drops.emplace_back(drop, vertex);
    }
  }

  std::ranges::stable_sort(
      drops, std::greater{}, [](const auto& drop) { return drop.first; });
  for (const auto& [drop, vertex] : drops) {
    if (excess <= 0.0f) {
      break;
    }
    broken.push_back(vertex);
    excess -= drop;
  }
  return broken;
}

}  // namespace rsz
