// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/hold/HoldPathGroupScope.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/PathGroupFilter.hh"
#include "model/DelayModel.hh"
#include "move/HoldBufferCandidate.hh"
#include "move/HoldBufferGenerator.hh"
#include "move/MoveCandidate.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Search.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

// Matches DelayModel::computeFaninSideLoss() off-arc slew scaling:
// 1 + kSideSlewDelayFactor (0.3) * kSideSlewPerDelay (1.4) = 1.42.
constexpr float kFaninSideSlewScale = 1.42f;

struct BufferTierCapBounds
{
  std::vector<float> min_in_cap_min;
  std::vector<float> max_out_cap_limit;
};

BufferTierCapBounds buildBufferTierCapBounds(
    const size_t scene_count,
    const std::vector<HoldBufferCellModel>* tiers)
{
  BufferTierCapBounds bounds;
  bounds.min_in_cap_min.assign(scene_count, 0.0f);
  bounds.max_out_cap_limit.assign(scene_count, 0.0f);
  if (tiers == nullptr || tiers->empty()) {
    return bounds;
  }
  for (size_t s = 0; s < scene_count; ++s) {
    float min_in = std::numeric_limits<float>::infinity();
    float max_limit = 0.0f;
    bool all_limited = true;
    for (const HoldBufferCellModel& tier : *tiers) {
      if (s >= tier.scenes.size()) {
        all_limited = false;
        continue;
      }
      min_in = std::min(min_in, tier.scenes[s].buf_in_cap_min);
      if (tier.scenes[s].buf_out_max_cap_limit > 0.0f) {
        max_limit = std::max(max_limit, tier.scenes[s].buf_out_max_cap_limit);
      } else {
        all_limited = false;
      }
    }
    if (std::isfinite(min_in)) {
      bounds.min_in_cap_min[s] = min_in;
    }
    bounds.max_out_cap_limit[s] = all_limited ? max_limit : 0.0f;
  }
  return bounds;
}

// Tight physical upper bound on cap-shedding speedup when buffering a subset
// of violating loads on `drvr_pin`: uses only violating load pin caps capped
// by the hold buffer's max-cap limit (never wire cap, non-violating loads, or
// incoming CK->Q / SRAM delays).
float bufferDriverSpeedupBound(Resizer& resizer,
                               const sta::Pin* drvr_pin,
                               const std::vector<HoldLoadEndpoints>& viol_loads,
                               const BufferTierCapBounds& tier_bounds)
{
  const sta::Network* network = resizer.network();
  const sta::MinMax* min_mm = sta::MinMax::min();
  const sta::MinMax* max_mm = sta::MinMax::max();
  const sta::SceneSeq& scenes = resizer.sta()->scenes();
  float bound = 0.0f;
  for (size_t s = 0; s < scenes.size(); ++s) {
    const sta::Scene* scene = scenes[s];
    const float r_drvr = HoldBufferGenerator::driverDriveResistance(
        network, drvr_pin, scene, min_mm);
    if (r_drvr <= 0.0f) {
      continue;
    }
    float sum_cap_min = 0.0f;
    bool all_min_le_max = true;
    for (const HoldLoadEndpoints& entry : viol_loads) {
      if (entry.load_pin == nullptr || resizer.dontTouch(entry.load_pin)) {
        continue;
      }
      const float cap_min = HoldBufferGenerator::loadCapForScene(
          network, entry.load_pin, scene, min_mm);
      const float cap_max = HoldBufferGenerator::loadCapForScene(
          network, entry.load_pin, scene, max_mm);
      sum_cap_min += cap_min;
      if (cap_min > cap_max) {
        all_min_le_max = false;
      }
    }
    if (all_min_le_max && s < tier_bounds.max_out_cap_limit.size()
        && tier_bounds.max_out_cap_limit[s] > 0.0f) {
      sum_cap_min = std::min(sum_cap_min, tier_bounds.max_out_cap_limit[s]);
    }
    const float min_in = s < tier_bounds.min_in_cap_min.size()
                             ? tier_bounds.min_in_cap_min[s]
                             : 0.0f;
    const float cap_shed = std::max(0.0f, sum_cap_min - min_in);
    bound = std::max(bound, r_drvr * cap_shed);
  }
  return bound;
}

// Tight slew-inclusive upper bound on DelayModel::computeFaninSideLoss()
// when downsizing a single combinational cell connected to `fanin_drvr` via
// `target_in_pin`.
float slowdownFaninSpeedupBound(Resizer& resizer,
                                const sta::Pin* fanin_drvr,
                                const sta::Pin* target_in_pin)
{
  const sta::Network* network = resizer.network();
  const sta::LibertyPort* drvr_port = network->libertyPort(fanin_drvr);
  const sta::LibertyPort* in_port = network->libertyPort(target_in_pin);
  if (drvr_port == nullptr || in_port == nullptr) {
    return 0.0f;
  }
  const sta::MinMax* min_mm = sta::MinMax::min();
  sta::Instance* target_inst = network->instance(target_in_pin);
  if (target_inst != nullptr && network->isTopInstance(target_inst)) {
    target_inst = nullptr;
  }
  float max_r = resizer.driveResistance(fanin_drvr);
  float max_in_cap = in_port->capacitance();
  for (const sta::Scene* scene : resizer.sta()->scenes()) {
    if (const sta::LibertyPort* sp = drvr_port->scenePort(scene, min_mm)) {
      max_r = std::max(max_r, sp->driveResistance());
    }
    if (const sta::LibertyPort* ip = in_port->scenePort(scene, min_mm)) {
      const sta::Pvt* pvt = DelayModel::findPvt(scene, target_inst, min_mm);
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        max_in_cap = std::max(
            max_in_cap, DelayModel::scaledPinCapacitance(ip, rf, min_mm, pvt));
      }
    }
  }
  if (max_r <= 0.0f || max_in_cap <= 0.0f) {
    return 0.0f;
  }
  return kFaninSideSlewScale * max_r * max_in_cap;
}

// Physical upper bound on opposite-transition speedup for a slowdown-eligible
// combinational std-cell driver (bounded by its own min-corner cell arc delay).
float slowdownOppRfSpeedupBound(Resizer& resizer, sta::Vertex* drvr_vertex)
{
  sta::Graph* graph = resizer.graph();
  const sta::MinMax* min_mm = sta::MinMax::min();
  float bound = 0.0f;
  for (const sta::Scene* scene : resizer.sta()->scenes()) {
    const int min_ap = scene->dcalcAnalysisPtIndex(min_mm);
    sta::VertexInEdgeIterator in_iter(drvr_vertex, graph);
    while (in_iter.hasNext()) {
      sta::Edge* edge = in_iter.next();
      if (edge->isWire() || edge->timingArcSet() == nullptr) {
        continue;
      }
      for (const sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
        bound = std::max(bound,
                         sta::delayAsFloat(graph->arcDelay(edge, arc, min_ap)));
      }
    }
  }
  return bound;
}

struct GroupNearMarginQuery
{
  float max_side_speedup{0.0f};
  float rf_slack_max{-std::numeric_limits<float>::infinity()};
  std::unordered_set<const sta::Pin*> candidate_side_pins;
  std::unordered_set<const sta::Pin*> candidate_rf_pins;
};

void collectChunkSideDriverBounds(
    Resizer& resizer,
    const std::vector<Target>& targets,
    const std::unordered_map<const sta::Pin*, std::vector<HoldCoveredEndpoint>>&
        driver_covered_endpoints,
    const std::unordered_map<const sta::Pin*, std::vector<HoldLoadEndpoints>>&
        driver_load_endpoints,
    const BufferTierCapBounds& tier_bounds,
    std::unordered_map<const sta::Pin*, float>& queried_side_bounds,
    std::unordered_set<const sta::Pin*>& queried_rf_drivers,
    std::vector<std::pair<const sta::Pin*, float>>& driver_bounds,
    std::vector<const sta::Pin*>& chunk_slowdown_drivers)
{
  sta::Network* network = resizer.network();
  sta::Graph* graph = resizer.graph();
  std::unordered_map<const sta::Pin*, float> bound_by_driver;
  bound_by_driver.reserve(targets.size() * 2);
  const auto update_bound = [&](const sta::Pin* pin, const float b) {
    if (pin == nullptr || b <= 0.0f) {
      return;
    }
    const auto prev = queried_side_bounds.find(pin);
    if (prev != queried_side_bounds.end() && b <= prev->second) {
      return;
    }
    auto [it, inserted] = bound_by_driver.emplace(pin, b);
    if (!inserted && b > it->second) {
      it->second = b;
    }
  };

  for (const Target& target : targets) {
    const sta::Pin* drvr_pin = target.driver_pin;
    if (drvr_pin == nullptr) {
      continue;
    }
    if (const auto load_it = driver_load_endpoints.find(drvr_pin);
        load_it != driver_load_endpoints.end()) {
      update_bound(drvr_pin,
                   bufferDriverSpeedupBound(
                       resizer, drvr_pin, load_it->second, tier_bounds));
    }
    if (!driver_covered_endpoints.contains(drvr_pin)) {
      continue;
    }
    if (queried_rf_drivers.insert(drvr_pin).second) {
      chunk_slowdown_drivers.push_back(drvr_pin);
    }
    sta::Instance* inst = network->instance(drvr_pin);
    if (inst == nullptr || network->isTopInstance(inst)) {
      continue;
    }
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network->pinIterator(inst));
    while (pin_iter->hasNext()) {
      const sta::Pin* in_pin = pin_iter->next();
      if (!network->direction(in_pin)->isAnyInput()) {
        continue;
      }
      sta::Net* net = network->net(in_pin);
      if (net == nullptr) {
        continue;
      }
      for (const sta::Pin* fanin_drvr : *network->drivers(net)) {
        update_bound(fanin_drvr,
                     slowdownFaninSpeedupBound(resizer, fanin_drvr, in_pin));
      }
    }
  }

  driver_bounds.assign(bound_by_driver.begin(), bound_by_driver.end());
  std::ranges::sort(driver_bounds, [graph](const auto& a, const auto& b) {
    sta::Vertex* va = graph->pinDrvrVertex(a.first);
    sta::Vertex* vb = graph->pinDrvrVertex(b.first);
    const sta::VertexId ia = va != nullptr ? graph->id(va) : 0;
    const sta::VertexId ib = vb != nullptr ? graph->id(vb) : 0;
    return ia < ib;
  });
  for (const auto& [pin, b] : driver_bounds) {
    queried_side_bounds[pin] = b;
  }
}

void collectCandidateOppRfDrivers(
    Resizer& resizer,
    const std::vector<const sta::Pin*>& chunk_slowdown_drivers,
    const HoldPathGroupScope::DriverRfMap& driver_rf_slacks,
    const float hold_margin,
    GroupNearMarginQuery& query)
{
  sta::dbSta* sta = resizer.sta();
  const sta::StaState* sta_state = resizer.staState();
  sta::Graph* graph = resizer.graph();
  const sta::MinMax* min_mm = sta::MinMax::min();
  std::vector<const sta::Pin*> slowdown_drivers = chunk_slowdown_drivers;
  std::ranges::sort(
      slowdown_drivers, [graph](const sta::Pin* a, const sta::Pin* b) {
        sta::Vertex* va = graph->pinDrvrVertex(a);
        sta::Vertex* vb = graph->pinDrvrVertex(b);
        const sta::VertexId ia = va != nullptr ? graph->id(va) : 0;
        const sta::VertexId ib = vb != nullptr ? graph->id(vb) : 0;
        return ia < ib;
      });

  for (const sta::Pin* drvr_pin : slowdown_drivers) {
    sta::Vertex* drvr_vertex = graph->pinDrvrVertex(drvr_pin);
    if (drvr_vertex == nullptr) {
      continue;
    }
    const auto rf_it = driver_rf_slacks.find(drvr_pin);
    const float opp_bound = slowdownOppRfSpeedupBound(resizer, drvr_vertex);
    if (opp_bound <= 0.0f) {
      continue;
    }
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      const float recorded = rf_it != driver_rf_slacks.end()
                                 ? rf_it->second[rf->index()]
                                 : std::numeric_limits<float>::infinity();
      const float needed_limit = std::min(recorded, hold_margin + opp_bound);
      const sta::Slack slack
          = vertexCachedSlack(drvr_vertex, nullptr, min_mm, rf, sta_state);
      if (!sta::delayInf(slack, sta) && sta::fuzzyLess(slack, needed_limit)) {
        query.candidate_rf_pins.insert(drvr_pin);
        query.rf_slack_max = std::max(query.rf_slack_max, needed_limit);
      }
    }
  }
}

GroupNearMarginQuery collectGroupNearMarginQuery(
    Resizer& resizer,
    const std::vector<std::pair<const sta::Pin*, float>>& driver_bounds,
    const std::unordered_map<const sta::Pin*, float>& side_pin_slacks,
    const float hold_margin)
{
  GroupNearMarginQuery query;
  sta::dbSta* sta = resizer.sta();
  const sta::StaState* sta_state = resizer.staState();
  sta::Graph* graph = resizer.graph();
  const sta::MinMax* min_mm = sta::MinMax::min();
  for (const auto& [drvr_pin, bound] : driver_bounds) {
    sta::Vertex* drvr_vertex = graph->pinDrvrVertex(drvr_pin);
    if (drvr_vertex == nullptr) {
      continue;
    }
    const float slack_limit = hold_margin + bound;
    sta::VertexOutEdgeIterator out_iter(drvr_vertex, graph);
    while (out_iter.hasNext()) {
      sta::Edge* edge = out_iter.next();
      if (!edge->isWire()) {
        continue;
      }
      sta::Vertex* fanout = edge->to(graph);
      if (fanout == nullptr || side_pin_slacks.contains(fanout->pin())) {
        continue;
      }
      const sta::Slack slack
          = vertexCachedSlack(fanout, nullptr, min_mm, nullptr, sta_state);
      if (!sta::delayInf(slack, sta) && sta::fuzzyLess(slack, slack_limit)) {
        query.candidate_side_pins.insert(fanout->pin());
        query.max_side_speedup = std::max(query.max_side_speedup, bound);
      }
    }
  }
  return query;
}

// Forward BFS along combinational/wire/latch-data edges from `seed_pins` to
// collect endpoints reachable on paths with min-slack < `slack_limit`.
sta::PinSet collectReachableGroupEndpoints(
    Resizer& resizer,
    const std::unordered_set<const sta::Pin*>& seed_pins,
    const float slack_limit)
{
  sta::dbSta* sta = resizer.sta();
  const sta::StaState* sta_state = resizer.staState();
  sta::Graph* graph = resizer.graph();
  const sta::Search* search = sta->search();
  const sta::MinMax* min_mm = sta::MinMax::min();
  sta::PinSet endpoints(resizer.network());
  if (seed_pins.empty()) {
    return endpoints;
  }

  std::unordered_set<sta::Vertex*> visited;
  std::vector<sta::Vertex*> queue;
  queue.reserve(seed_pins.size() * 4);
  const auto enqueue = [&](sta::Vertex* v) {
    if (v == nullptr || !visited.insert(v).second) {
      return;
    }
    const sta::Slack slack
        = vertexCachedSlack(v, nullptr, min_mm, nullptr, sta_state);
    if (sta::delayInf(slack, sta) || !sta::fuzzyLess(slack, slack_limit)) {
      return;
    }
    queue.push_back(v);
  };

  for (const sta::Pin* pin : seed_pins) {
    enqueue(graph->pinLoadVertex(pin));
    enqueue(graph->pinDrvrVertex(pin));
  }

  size_t head = 0;
  while (head < queue.size()) {
    sta::Vertex* v = queue[head++];
    if (search->isEndpoint(v)) {
      const sta::Pin* pin = v->pin();
      if (!sta->isClock(pin, sta->cmdMode()) || v->hasChecks()) {
        endpoints.insert(pin);
      }
    }
    sta::VertexOutEdgeIterator out_iter(v, graph);
    while (out_iter.hasNext()) {
      sta::Edge* edge = out_iter.next();
      const sta::TimingRole* role = edge->role();
      if (!edge->isWire() && role != sta::TimingRole::combinational()
          && role != sta::TimingRole::tristateEnable()
          && role != sta::TimingRole::tristateDisable()
          && role != sta::TimingRole::latchDtoQ()) {
        continue;
      }
      enqueue(edge->to(graph));
    }
  }
  return endpoints;
}

struct GroupPinSlackRecorder
{
  const std::unordered_set<const sta::Pin*>* side_pin_filter{nullptr};
  const std::unordered_set<const sta::Pin*>* rf_pin_filter{nullptr};
  HoldPathGroupScope& scope;
};

void recordPathPinSlacks(sta::dbSta* sta,
                         sta::Path* path,
                         const sta::Slack slack,
                         GroupPinSlackRecorder& recorder)
{
  if (path == nullptr || sta::delayInf(slack, sta)) {
    return;
  }
  const float slack_f = sta::delayAsFloat(slack);
  sta::PathExpanded expanded(path, sta);
  for (size_t idx = expanded.startIndex(); idx < expanded.size(); ++idx) {
    const sta::Path* pt = expanded.path(idx);
    const sta::Pin* pin = pt->pin(sta);
    if (pin == nullptr) {
      continue;
    }
    if (recorder.side_pin_filter != nullptr
        && recorder.side_pin_filter->contains(pin)) {
      recorder.scope.recordEndpointPathPin(pin, slack_f);
    }
    if (recorder.rf_pin_filter != nullptr
        && recorder.rf_pin_filter->contains(pin)) {
      recorder.scope.recordDriverRfSlack(pin, pt->transition(sta), slack_f);
    }
  }
}

void scanGroupEndpointPaths(Resizer& resizer,
                            const PathGroupFilter& path_group,
                            const float slack_max,
                            const std::optional<float> skip_below,
                            const sta::RiseFall* end_rf,
                            const sta::PinSet* to_pins,
                            GroupPinSlackRecorder& recorder)
{
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  for (const PathGroupFilter::GroupEndpointPath& entry :
       path_group.groupEndpointPaths(sta::MinMax::min(),
                                     slack_max,
                                     /*max_endpoints=*/0,
                                     end_rf,
                                     to_pins)) {
    if (sta::delayInf(entry.slack, sta)
        || (skip_below.has_value()
            && sta::fuzzyLess(entry.slack, *skip_below))) {
      continue;
    }
    sta::Vertex* ep = graph->pinLoadVertex(entry.pin);
    if (ep == nullptr
        || (sta->isClock(entry.pin, sta->cmdMode()) && !ep->hasChecks())) {
      continue;
    }
    recordPathPinSlacks(sta, entry.path, entry.slack, recorder);
  }
}

float lookupGroupPinRfSlack(const HoldPathGroupScope::DriverRfMap& rf_map,
                            const sta::Pin* pin,
                            const sta::RiseFall* rf)
{
  const float inf = std::numeric_limits<float>::infinity();
  if (pin == nullptr || rf == nullptr) {
    return inf;
  }
  const auto it = rf_map.find(pin);
  return it != rf_map.end() ? it->second[rf->index()] : inf;
}

}  // namespace

void HoldPathGroupScope::clear()
{
  side_pin_slacks_.clear();
  driver_rf_slacks_.clear();
  queried_side_bounds_.clear();
  queried_rf_drivers_.clear();
}

void HoldPathGroupScope::recordEndpointPathPin(const sta::Pin* pin,
                                               const float slack_f)
{
  auto [it, inserted] = side_pin_slacks_.emplace(pin, slack_f);
  if (!inserted && slack_f < it->second) {
    it->second = slack_f;
  }
}

void HoldPathGroupScope::recordDriverRfSlack(const sta::Pin* pin,
                                             const sta::RiseFall* rf,
                                             const float slack_f)
{
  const float inf = std::numeric_limits<float>::infinity();
  auto [it, inserted] = driver_rf_slacks_.emplace(pin, RfSlackArray{inf, inf});
  if (rf != nullptr) {
    float& slot = it->second[rf->index()];
    slot = std::min(slot, slack_f);
  } else {
    it->second[0] = std::min(it->second[0], slack_f);
    it->second[1] = std::min(it->second[1], slack_f);
  }
}

void HoldPathGroupScope::prepareForChunk(
    Resizer& resizer,
    const PathGroupFilter& path_group,
    const std::vector<Target>& targets,
    const std::unordered_map<const sta::Pin*, std::vector<HoldCoveredEndpoint>>&
        driver_covered_endpoints,
    const std::unordered_map<const sta::Pin*, std::vector<HoldLoadEndpoints>>&
        driver_load_endpoints,
    const std::vector<HoldBufferCellModel>* buffer_tiers,
    const float hold_margin)
{
  if (!path_group.enabled() || targets.empty()) {
    return;
  }
  const BufferTierCapBounds tier_bounds
      = buildBufferTierCapBounds(resizer.sta()->scenes().size(), buffer_tiers);
  std::vector<std::pair<const sta::Pin*, float>> driver_bounds;
  std::vector<const sta::Pin*> chunk_slowdown_drivers;
  collectChunkSideDriverBounds(resizer,
                               targets,
                               driver_covered_endpoints,
                               driver_load_endpoints,
                               tier_bounds,
                               queried_side_bounds_,
                               queried_rf_drivers_,
                               driver_bounds,
                               chunk_slowdown_drivers);
  if (driver_bounds.empty() && chunk_slowdown_drivers.empty()) {
    return;
  }
  GroupNearMarginQuery query = collectGroupNearMarginQuery(
      resizer, driver_bounds, side_pin_slacks_, hold_margin);
  collectCandidateOppRfDrivers(
      resizer, chunk_slowdown_drivers, driver_rf_slacks_, hold_margin, query);
  if (!query.candidate_side_pins.empty() && query.max_side_speedup > 0.0f) {
    const float side_limit = hold_margin + query.max_side_speedup;
    const sta::PinSet to_pins = collectReachableGroupEndpoints(
        resizer, query.candidate_side_pins, side_limit);
    if (!to_pins.empty()) {
      GroupPinSlackRecorder side_recorder{
          .side_pin_filter = &query.candidate_side_pins,
          .rf_pin_filter = nullptr,
          .scope = *this,
      };
      scanGroupEndpointPaths(resizer,
                             path_group,
                             side_limit,
                             hold_margin,
                             /*end_rf=*/nullptr,
                             &to_pins,
                             side_recorder);
    }
  }
  if (!query.candidate_rf_pins.empty() && std::isfinite(query.rf_slack_max)) {
    const sta::PinSet to_pins = collectReachableGroupEndpoints(
        resizer, query.candidate_rf_pins, query.rf_slack_max);
    if (!to_pins.empty()) {
      // Endpoint queries with endpoint_path_count=1 only return an endpoint's
      // single worst transition; query each endpoint transition separately
      // without skipping slack < hold_margin so both violating and near-margin
      // opposite-transition paths of already-violating endpoints are recorded.
      GroupPinSlackRecorder rf_recorder{
          .side_pin_filter = nullptr,
          .rf_pin_filter = &query.candidate_rf_pins,
          .scope = *this,
      };
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        scanGroupEndpointPaths(resizer,
                               path_group,
                               query.rf_slack_max,
                               /*skip_below=*/std::nullopt,
                               rf,
                               &to_pins,
                               rf_recorder);
      }
    }
  }
}

void HoldPathGroupScope::applyEstimatorScope(EstimatorContext& ctx,
                                             const sta::Pin* driver_pin) const
{
  const float inf = std::numeric_limits<float>::infinity();
  for (FaninSideNet& side_net : ctx.fanin_side_nets) {
    for (SideLoad& load : side_net.loads) {
      if (load.on_target) {
        continue;
      }
      // Keep unmapped/out-of-group fanin loads in side_net.loads with +INF
      // slack so DelayEstimator skips them during estimation while
      // guardedSidePins() retains them for post-batch reconvergent culprit
      // attribution against group_culprits.broken_pins.
      const auto it = side_pin_slacks_.find(load.pin);
      load.slack = it != side_pin_slacks_.end() ? it->second : inf;
      load.rf_slack = {inf, inf};
    }
  }
  const DelayStageState& target_stage = ctx.target();
  const sta::RiseFall* out_rf = target_stage.arc.outputRiseFall();
  const sta::RiseFall* opp_rf
      = out_rf != nullptr ? out_rf->opposite() : nullptr;
  ctx.opposite_rf_slack
      = lookupGroupPinRfSlack(driver_rf_slacks_, driver_pin, opp_rf);
}

PostBatchGroupCulprits HoldPathGroupScope::collectPostBatchCulprits(
    Resizer& resizer,
    const PathGroupFilter& path_group,
    const std::vector<MoveCandidate*>& candidates,
    const sta::Slack pre_batch_wns,
    const float hold_margin,
    const bool tns_regressed)
{
  PostBatchGroupCulprits result;
  if (!path_group.enabled()) {
    return result;
  }
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  sta::Slack slack_max = pre_batch_wns;
  if (tns_regressed) {
    slack_max = std::max(slack_max, sta::Slack(hold_margin));
  }
  for (const MoveCandidate* candidate : candidates) {
    slack_max = std::max(slack_max, candidate->target().slack);
  }
  for (const PathGroupFilter::GroupEndpointPath& entry :
       path_group.groupEndpointPaths(sta::MinMax::min(), slack_max)) {
    result.slacks.emplace(entry.pin, entry.slack);
    sta::Vertex* ep = graph->pinLoadVertex(entry.pin);
    if (ep == nullptr
        || (sta->isClock(entry.pin, sta->cmdMode()) && !ep->hasChecks())) {
      continue;
    }
    const bool breaks_wns = sta::fuzzyLess(entry.slack, pre_batch_wns);
    const bool below_margin
        = tns_regressed && sta::fuzzyLess(entry.slack, hold_margin);
    if (entry.path != nullptr && (breaks_wns || below_margin)) {
      sta::PathExpanded expanded(entry.path, sta);
      for (size_t idx = expanded.startIndex(); idx < expanded.size(); ++idx) {
        if (const sta::Pin* pin = expanded.path(idx)->pin(sta)) {
          if (breaks_wns) {
            result.broken_pins.insert(pin);
          }
          if (below_margin) {
            auto [it, inserted]
                = result.pin_min_slacks.emplace(pin, entry.slack);
            if (!inserted && sta::fuzzyLess(entry.slack, it->second)) {
              it->second = entry.slack;
            }
          }
        }
      }
    }
  }
  return result;
}

}  // namespace rsz
