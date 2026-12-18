// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/HoldBufferGenerator.hh"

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

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/PathGroupFilter.hh"
#include "est/EstimateParasitics.h"
#include "model/DelayModel.hh"
#include "move/HoldBufferCandidate.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/InputDrive.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

// Minimum relative min-delay separation between distinct Pareto buffer tiers.
constexpr float kMinTierDelayRatio = 1.20f;
// Area reduction ratio that qualifies a smaller-delay buffer tier even when
// delay separation is modest.
constexpr float kSmallerTierAreaRatio = 0.90f;

float pinCapForScene(const sta::LibertyPort* port,
                     const sta::Scene* scene,
                     const sta::MinMax* min_max,
                     const sta::Pvt* pvt)
{
  if (port == nullptr) {
    return 0.0f;
  }
  const sta::LibertyPort* sp = port->scenePort(scene, min_max);
  if (sp == nullptr) {
    return DelayModel::scaledPinCapacitance(port, nullptr, min_max, pvt);
  }
  const bool is_min = (min_max == sta::MinMax::min());
  float cap = is_min ? std::numeric_limits<float>::infinity() : 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const float c = DelayModel::scaledPinCapacitance(sp, rf, min_max, pvt);
    cap = is_min ? std::min(cap, c) : std::max(cap, c);
  }
  return cap;
}

const sta::TimingArc* findBufferArc(sta::LibertyCell* scene_cell,
                                    const sta::RiseFall* rf)
{
  if (scene_cell == nullptr) {
    return nullptr;
  }
  sta::LibertyPort* in_port = nullptr;
  sta::LibertyPort* out_port = nullptr;
  scene_cell->bufferPorts(in_port, out_port);
  if (in_port == nullptr || out_port == nullptr) {
    return nullptr;
  }
  for (const sta::TimingArcSet* arc_set :
       scene_cell->timingArcSets(in_port, out_port)) {
    if (arc_set->role()->isTimingCheck()) {
      continue;
    }
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      if (arc->fromEdge()->asRiseFall() == rf
          && arc->toEdge()->asRiseFall() == rf) {
        return arc;
      }
    }
  }
  return nullptr;
}

struct BufferTierMetrics
{
  sta::LibertyCell* cell{nullptr};
  float min_delay{0.0f};
  float max_delay{0.0f};
  float area{0.0f};
  float efficiency{0.0f};
};

std::optional<BufferTierMetrics> measureBufferTierMetrics(
    Resizer& resizer,
    sta::LibertyCell* cell)
{
  if (cell == nullptr || cell->area() <= 0.0f) {
    return std::nullopt;
  }
  sta::LibertyPort* buf_in = nullptr;
  sta::LibertyPort* buf_out = nullptr;
  cell->bufferPorts(buf_in, buf_out);
  if (buf_in == nullptr || buf_out == nullptr) {
    return std::nullopt;
  }

  const sta::MinMax* min_mm = sta::MinMax::min();
  const sta::MinMax* max_mm = sta::MinMax::max();
  float min_delay = std::numeric_limits<float>::infinity();
  float max_delay = 0.0f;
  for (sta::Scene* scene : resizer.sta()->scenes()) {
    sta::LibertyCell* min_cell = cell->sceneCell(scene, min_mm);
    sta::LibertyCell* max_cell = cell->sceneCell(scene, max_mm);
    if (min_cell == nullptr || max_cell == nullptr) {
      return std::nullopt;
    }
    const sta::Pvt* min_pvt = DelayModel::findPvt(scene, nullptr, min_mm);
    const sta::Pvt* max_pvt = DelayModel::findPvt(scene, nullptr, max_mm);
    const float cap_min = pinCapForScene(buf_in, scene, min_mm, min_pvt);
    const float cap_max = pinCapForScene(buf_in, scene, max_mm, max_pvt);
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      const sta::TimingArc* min_arc = findBufferArc(min_cell, rf);
      const sta::TimingArc* max_arc = findBufferArc(max_cell, rf);
      if (min_arc == nullptr || max_arc == nullptr) {
        return std::nullopt;
      }
      const std::optional<DelayModel::ArcTiming> t_min
          = DelayModel::findArcDelayAndSlew(
              {
                  .scene = scene,
                  .min_max = min_mm,
                  .pvt = min_pvt,
                  .ref_arc = min_arc,
              },
              0.0f,
              cap_min,
              cell);
      const std::optional<DelayModel::ArcTiming> t_max
          = DelayModel::findArcDelayAndSlew(
              {
                  .scene = scene,
                  .min_max = max_mm,
                  .pvt = max_pvt,
                  .ref_arc = max_arc,
              },
              0.0f,
              cap_max,
              cell);
      if (!t_min.has_value() || !t_max.has_value()) {
        return std::nullopt;
      }
      min_delay = std::min(min_delay, t_min->delay);
      max_delay = std::max(max_delay, t_max->delay);
    }
  }
  if (!std::isfinite(min_delay) || min_delay <= 0.0f || max_delay <= 0.0f) {
    return std::nullopt;
  }
  const float area = cell->area();
  const float delay_ratio = std::max(1.0f, max_delay / min_delay);
  return BufferTierMetrics{
      .cell = cell,
      .min_delay = min_delay,
      .max_delay = max_delay,
      .area = area,
      .efficiency = min_delay / (area * delay_ratio),
  };
}

bool dominatesTier(const BufferTierMetrics& a, const BufferTierMetrics& b)
{
  if (a.area > b.area || a.min_delay < b.min_delay
      || a.max_delay > b.max_delay) {
    return false;
  }
  if (a.area < b.area || a.min_delay > b.min_delay
      || a.max_delay < b.max_delay) {
    return true;
  }
  return a.cell->name() < b.cell->name();
}

std::vector<BufferTierMetrics> pruneDominatedTiers(
    const std::vector<BufferTierMetrics>& all)
{
  std::vector<BufferTierMetrics> frontier;
  frontier.reserve(all.size());
  for (size_t i = 0; i < all.size(); ++i) {
    bool dominated = false;
    for (size_t j = 0; j < all.size(); ++j) {
      if (i != j && dominatesTier(all[j], all[i])) {
        dominated = true;
        break;
      }
    }
    if (!dominated) {
      frontier.push_back(all[i]);
    }
  }
  return frontier;
}

bool betterBucketRepresentative(const BufferTierMetrics& cand,
                                const BufferTierMetrics& best)
{
  if (cand.efficiency != best.efficiency) {
    return cand.efficiency > best.efficiency;
  }
  if (cand.area != best.area) {
    return cand.area < best.area;
  }
  return cand.cell->name() < best.cell->name();
}

bool isDistinctFromChosen(const BufferTierMetrics& cand,
                          const std::vector<BufferTierMetrics>& chosen)
{
  bool delay_distinct = true;
  float min_chosen_area = std::numeric_limits<float>::infinity();
  float min_chosen_delay = std::numeric_limits<float>::infinity();
  for (const BufferTierMetrics& existing : chosen) {
    const float hi = std::max(existing.min_delay, cand.min_delay);
    const float lo = std::min(existing.min_delay, cand.min_delay);
    if (hi < kMinTierDelayRatio * lo) {
      delay_distinct = false;
    }
    min_chosen_area = std::min(min_chosen_area, existing.area);
    min_chosen_delay = std::min(min_chosen_delay, existing.min_delay);
  }
  const bool compact_small_tier
      = cand.area < kSmallerTierAreaRatio * min_chosen_area
        && cand.min_delay < min_chosen_delay;
  return delay_distinct || compact_small_tier;
}

std::vector<BufferTierMetrics> collectBucketRepresentatives(
    const std::vector<BufferTierMetrics>& candidates,
    const size_t bucket_count)
{
  std::vector<BufferTierMetrics> reps;
  if (candidates.empty() || bucket_count == 0) {
    return reps;
  }
  const float d_lo = candidates.front().min_delay;
  const float d_hi = candidates.back().min_delay;
  const float log_span = d_hi > d_lo ? std::log(d_hi / d_lo) : 0.0f;
  std::vector<std::optional<BufferTierMetrics>> buckets(bucket_count);
  for (const BufferTierMetrics& item : candidates) {
    size_t bucket = 0;
    if (log_span > 0.0f) {
      const float norm = std::log(item.min_delay / d_lo) / log_span;
      bucket = std::min(
          bucket_count - 1,
          static_cast<size_t>(norm * static_cast<float>(bucket_count)));
    }
    std::optional<BufferTierMetrics>& slot = buckets[bucket];
    if (!slot.has_value() || betterBucketRepresentative(item, *slot)) {
      slot = item;
    }
  }
  for (const std::optional<BufferTierMetrics>& rep : buckets) {
    if (rep.has_value()) {
      reps.push_back(*rep);
    }
  }
  // Prefer higher-efficiency tier representatives when spacing-pruning nearby
  // buckets so a low-efficiency edge cell never shadows a compact cell.
  std::ranges::sort(reps, betterBucketRepresentative);
  return reps;
}

std::vector<sta::LibertyCell*> selectParetoBufferCells(
    Resizer& resizer,
    sta::LibertyCell* primary,
    const sta::LibertyCellSeq& all_buffers,
    const size_t max_tiers)
{
  std::vector<sta::LibertyCell*> selected{primary};
  if (max_tiers <= 1) {
    return selected;
  }

  const sta::dbNetwork* db_network = resizer.dbNetwork();
  odb::dbMaster* primary_master = db_network->staToDb(primary);
  odb::dbSite* primary_site
      = primary_master != nullptr ? primary_master->getSite() : nullptr;
  const VTCategory primary_vt = primary_master != nullptr
                                    ? resizer.cellVTType(primary_master)
                                    : VTCategory{};
  const bool check_vt
      = primary_vt.isClassified() && resizer.vtCategoryCount() > 1;

  std::unordered_set<const sta::LibertyCell*> seen;
  std::vector<BufferTierMetrics> measured;
  measured.reserve(all_buffers.size() + 1);
  const auto try_measure = [&](sta::LibertyCell* cell,
                               const bool check_constraints) {
    if (cell == nullptr || !seen.insert(cell).second) {
      return;
    }
    if (check_constraints) {
      odb::dbMaster* master = db_network->staToDb(cell);
      if (master != nullptr) {
        if (primary_site != nullptr && master->getSite() != primary_site) {
          return;
        }
        if (check_vt && resizer.cellVTType(master) != primary_vt) {
          return;
        }
      }
    }
    if (const std::optional<BufferTierMetrics> metrics
        = measureBufferTierMetrics(resizer, cell);
        metrics.has_value()) {
      measured.push_back(*metrics);
    }
  };
  try_measure(primary, /*check_constraints=*/false);
  for (sta::LibertyCell* cell : all_buffers) {
    try_measure(cell, /*check_constraints=*/true);
  }
  if (measured.size() <= 1) {
    return selected;
  }

  std::vector<BufferTierMetrics> chosen;
  if (measured.front().cell == primary) {
    chosen.push_back(measured.front());
  }

  std::vector<BufferTierMetrics> frontier;
  for (const BufferTierMetrics& item : pruneDominatedTiers(measured)) {
    if (item.cell != primary && isDistinctFromChosen(item, chosen)) {
      frontier.push_back(item);
    }
  }
  if (frontier.empty()) {
    return selected;
  }
  std::ranges::sort(frontier,
                    [](const BufferTierMetrics& a, const BufferTierMetrics& b) {
                      if (a.min_delay != b.min_delay) {
                        return a.min_delay < b.min_delay;
                      }
                      return a.cell->name() < b.cell->name();
                    });

  std::vector<BufferTierMetrics> extras;
  for (const BufferTierMetrics& rep :
       collectBucketRepresentatives(frontier, max_tiers - 1)) {
    if (selected.size() + extras.size() >= max_tiers) {
      break;
    }
    if (!isDistinctFromChosen(rep, chosen)) {
      continue;
    }
    chosen.push_back(rep);
    extras.push_back(rep);
  }
  std::ranges::sort(extras,
                    [](const BufferTierMetrics& a, const BufferTierMetrics& b) {
                      if (a.min_delay != b.min_delay) {
                        return a.min_delay < b.min_delay;
                      }
                      return a.cell->name() < b.cell->name();
                    });
  for (const BufferTierMetrics& extra : extras) {
    selected.push_back(extra.cell);
  }
  return selected;
}

HoldBufferCellModel buildCellModel(Resizer& resizer,
                                   sta::LibertyCell* buffer_cell,
                                   const float primary_area)
{
  HoldBufferCellModel model;
  model.buffer_cell = buffer_cell;
  const float cell_area = buffer_cell->area();
  model.area_ratio = (primary_area > 0.0f && cell_area > 0.0f)
                         ? (cell_area / primary_area)
                         : 1.0f;

  sta::LibertyPort* buf_in = nullptr;
  sta::LibertyPort* buf_out = nullptr;
  buffer_cell->bufferPorts(buf_in, buf_out);
  if (buf_in == nullptr || buf_out == nullptr) {
    return model;
  }

  const sta::MinMax* min_mm = sta::MinMax::min();
  const sta::MinMax* max_mm = sta::MinMax::max();
  const sta::SceneSeq& scenes = resizer.sta()->scenes();
  model.scenes.reserve(scenes.size());
  for (sta::Scene* scene : scenes) {
    HoldBufferCellSceneModel cell_scene;
    sta::LibertyCell* min_cell = buffer_cell->sceneCell(scene, min_mm);
    sta::LibertyCell* max_cell = buffer_cell->sceneCell(scene, max_mm);
    if (min_cell != nullptr && max_cell != nullptr) {
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        const int idx = rf->index();
        cell_scene.min_arcs[idx] = findBufferArc(min_cell, rf);
        cell_scene.max_arcs[idx] = findBufferArc(max_cell, rf);
      }
    }
    cell_scene.buf_in_cap_min = pinCapForScene(
        buf_in, scene, min_mm, DelayModel::findPvt(scene, nullptr, min_mm));
    cell_scene.buf_in_cap_max = pinCapForScene(
        buf_in, scene, max_mm, DelayModel::findPvt(scene, nullptr, max_mm));
    const float out_max_cap
        = max_cell != nullptr ? resizer.outputMaxCap(buf_out, scene) : 0.0f;
    cell_scene.buf_out_max_cap_limit = out_max_cap > 0.0f ? out_max_cap : 0.0f;
    cell_scene.buf_out_slew_limit = resizer.outputMaxSlew(buf_out, scene);
    model.scenes.push_back(cell_scene);
  }
  return model;
}

std::vector<HoldBufferDriverScene> buildDriverScenes(Resizer& resizer,
                                                     const sta::Pin* drvr_pin)
{
  std::vector<HoldBufferDriverScene> driver_scenes;
  sta::Vertex* drvr_vertex = resizer.graph()->pinDrvrVertex(drvr_pin);
  if (drvr_vertex == nullptr) {
    return driver_scenes;
  }

  sta::Network* network = resizer.network();
  sta::Instance* drvr_inst = network->instance(drvr_pin);
  if (drvr_inst != nullptr && network->isTopInstance(drvr_inst)) {
    drvr_inst = nullptr;
  }

  const sta::MinMax* min_mm = sta::MinMax::min();
  const sta::MinMax* max_mm = sta::MinMax::max();
  sta::Graph* graph = resizer.graph();
  const est::EstimateParasitics* ep = resizer.estimateParasitics();
  const sta::SceneSeq& scenes = resizer.sta()->scenes();
  driver_scenes.reserve(scenes.size());
  for (sta::Scene* scene : scenes) {
    HoldBufferDriverScene dscene;
    dscene.scene = scene;
    dscene.min_pvt = DelayModel::findPvt(scene, drvr_inst, min_mm);
    dscene.max_pvt = DelayModel::findPvt(scene, drvr_inst, max_mm);
    dscene.drvr_drive_res_min = HoldBufferGenerator::driverDriveResistance(
        network, drvr_pin, scene, min_mm);
    dscene.drvr_drive_res_max = HoldBufferGenerator::driverDriveResistance(
        network, drvr_pin, scene, max_mm);
    const int min_ap = scene->dcalcAnalysisPtIndex(min_mm);
    const int max_ap = scene->dcalcAnalysisPtIndex(max_mm);
    const sta::StaState* sta_state = resizer.staState();
    const auto sanitize_slew = [sta_state](const sta::Slew slew) {
      if (sta::delayInf(slew, sta_state)) {
        return 0.0f;
      }
      const float val = sta::delayAsFloat(slew);
      return (std::isfinite(val) && val > 0.0f) ? val : 0.0f;
    };
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      const int idx = rf->index();
      dscene.drvr_min_slew[idx]
          = sanitize_slew(graph->slew(drvr_vertex, rf, min_ap));
      dscene.drvr_max_slew[idx]
          = sanitize_slew(graph->slew(drvr_vertex, rf, max_ap));
    }

    const sta::SceneSeq single_scene{scene};
    float cap = 0.0f;
    float cap_limit = 0.0f;
    float cap_slack = 0.0f;
    const sta::RiseFall* cap_rf = nullptr;
    const sta::Scene* cap_scene = nullptr;
    resizer.sta()->checkCapacitance(drvr_pin,
                                    single_scene,
                                    max_mm,
                                    cap,
                                    cap_limit,
                                    cap_slack,
                                    cap_rf,
                                    cap_scene);
    if (cap_scene != nullptr && cap_limit > 0.0f) {
      dscene.drvr_cap_headroom = std::max(0.0f, cap_limit - cap);
    }
    dscene.wire_cap_per_m
        = ep != nullptr ? static_cast<float>(ep->wireSignalCapacitance(scene))
                        : 0.0f;
    driver_scenes.push_back(dscene);
  }
  return driver_scenes;
}

std::vector<HoldBufferLoadScene> buildLoadScenes(const sta::Network* network,
                                                 sta::dbSta* sta,
                                                 const sta::Pin* load_pin,
                                                 const sta::SceneSeq& scenes,
                                                 const bool check_clks)
{
  const sta::MinMax* min_mm = sta::MinMax::min();
  const sta::MinMax* max_mm = sta::MinMax::max();
  std::vector<HoldBufferLoadScene> load_scenes;
  load_scenes.reserve(scenes.size());
  for (sta::Scene* scene : scenes) {
    const sta::SceneSeq single_scene{scene};
    sta::Slew slew = 0.0f;
    float limit = 0.0f;
    float slack = 0.0f;
    const sta::RiseFall* rf = nullptr;
    const sta::Scene* check_scene = nullptr;
    sta->checkSlew(load_pin,
                   single_scene,
                   max_mm,
                   check_clks,
                   slew,
                   limit,
                   slack,
                   rf,
                   check_scene);
    load_scenes.push_back({
        .pin_cap_min = HoldBufferGenerator::loadCapForScene(
            network, load_pin, scene, min_mm),
        .pin_cap_max = HoldBufferGenerator::loadCapForScene(
            network, load_pin, scene, max_mm),
        .load_slew_limit
        = (check_scene != nullptr && limit > 0.0f) ? limit : 0.0f,
    });
  }
  return load_scenes;
}

std::vector<sta::Vertex*> sortedWireFanouts(sta::Vertex* drvr_vertex,
                                            sta::Graph* graph)
{
  std::vector<sta::Vertex*> fanout_vertices;
  sta::VertexOutEdgeIterator edge_iter(drvr_vertex, graph);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    if (!edge->isWire()) {
      continue;
    }
    if (sta::Vertex* to = edge->to(graph)) {
      fanout_vertices.push_back(to);
    }
  }
  std::ranges::sort(fanout_vertices, [graph](sta::Vertex* a, sta::Vertex* b) {
    return graph->id(a) < graph->id(b);
  });
  return fanout_vertices;
}

std::vector<HoldCoveredEndpoint> collectLoadCoveredEndpoints(
    Resizer& resizer,
    const Target& target,
    const sta::Pin* load_pin,
    const std::optional<float> endpoint_deficit,
    const float hold_margin,
    const std::vector<HoldCoveredEndpoint>* mapped_eps)
{
  std::vector<HoldCoveredEndpoint> covered;
  std::unordered_map<const sta::Pin*, size_t> ep_indices;
  const auto append_ep = [&](const sta::Pin* ep, const float deficit) {
    if (ep == nullptr) {
      return;
    }
    const auto [it, inserted] = ep_indices.emplace(ep, covered.size());
    if (inserted) {
      covered.push_back({.pin = ep, .hold_deficit = deficit});
    } else {
      covered[it->second].hold_deficit
          = std::max(covered[it->second].hold_deficit, deficit);
    }
  };
  if (mapped_eps != nullptr) {
    covered.reserve(mapped_eps->size());
    ep_indices.reserve(mapped_eps->size() + 2);
    for (const HoldCoveredEndpoint& ep : *mapped_eps) {
      append_ep(ep.pin, ep.hold_deficit);
    }
  }
  if (load_pin == target.load_pin) {
    append_ep(target.violatedEndpointPin(resizer),
              std::max(hold_margin - sta::delayAsFloat(target.slack), 0.0f));
  }
  if (endpoint_deficit.has_value()) {
    append_ep(load_pin, *endpoint_deficit);
  }
  return covered;
}

struct FanoutHoldSlacks
{
  float side_slack{std::numeric_limits<float>::infinity()};
  std::optional<sta::Slack> bufferable_hold;
};

struct FanoutHoldContext
{
  sta::dbSta* sta{nullptr};
  const PathGroupFilter& path_group;
  const Target& target;
  float hold_margin{0.0f};
  const std::unordered_map<const sta::Pin*, float>* group_side_pin_slacks
      = nullptr;
};

FanoutHoldSlacks resolveFanoutHoldSlacks(
    const FanoutHoldContext& ctx,
    sta::Vertex* fanout,
    const sta::Pin* load_pin,
    const bool is_endpoint,
    const std::vector<HoldCoveredEndpoint>* mapped_eps)
{
  const sta::MinMax* min_mm = sta::MinMax::min();
  const float inf = std::numeric_limits<float>::infinity();

  if (!ctx.path_group.enabled()) {
    const sta::Slack load_hold
        = vertexCachedSlack(fanout, nullptr, min_mm, nullptr, ctx.sta);
    const bool finite = !sta::delayInf(load_hold, ctx.sta);
    FanoutHoldSlacks result{
        .side_slack = finite ? sta::delayAsFloat(load_hold) : inf,
        .bufferable_hold = std::nullopt,
    };
    if (finite && sta::fuzzyLess(load_hold, ctx.hold_margin)) {
      result.bufferable_hold = load_hold;
    }
    return result;
  }

  // Under -path_group, keep both bufferable_hold and side_slack strictly in
  // the active path group so out-of-group siblings (violating or clean)
  // consistently map to +INF.
  std::optional<float> group_hold;
  if (load_pin == ctx.target.load_pin) {
    if (!sta::delayInf(ctx.target.slack, ctx.sta)) {
      group_hold = sta::delayAsFloat(ctx.target.slack);
    }
  } else if (mapped_eps != nullptr && !mapped_eps->empty()) {
    float max_ep_deficit = 0.0f;
    for (const HoldCoveredEndpoint& ep : *mapped_eps) {
      max_ep_deficit = std::max(max_ep_deficit, ep.hold_deficit);
    }
    group_hold = ctx.hold_margin - max_ep_deficit;
  } else if (ctx.group_side_pin_slacks != nullptr) {
    if (const auto it = ctx.group_side_pin_slacks->find(load_pin);
        it != ctx.group_side_pin_slacks->end()) {
      group_hold = it->second;
    }
  } else if (is_endpoint && ctx.target.hold_load_endpoints.empty()) {
    // Standalone generator invocation without policy-supplied batch maps.
    if (const std::optional<sta::Slack> ep_slack
        = ctx.path_group.groupSlack(fanout, min_mm);
        ep_slack.has_value() && !sta::delayInf(*ep_slack, ctx.sta)) {
      group_hold = sta::delayAsFloat(*ep_slack);
    }
  }

  if (!group_hold.has_value()) {
    return {.side_slack = inf, .bufferable_hold = std::nullopt};
  }
  FanoutHoldSlacks result{
      .side_slack = *group_hold,
      .bufferable_hold = std::nullopt,
  };
  if (sta::fuzzyLess(*group_hold, ctx.hold_margin)) {
    result.bufferable_hold = *group_hold;
  }
  return result;
}

void collectNetLoads(
    Resizer& resizer,
    const OptimizerRunConfig& run_config,
    const Target& target,
    const std::unordered_map<const sta::Pin*, float>* group_side_pin_slacks,
    HoldBufferInput& input)
{
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  sta::Network* network = resizer.network();
  const sta::dbNetwork* db_network = resizer.dbNetwork();
  sta::Vertex* drvr_vertex = target.vertex(resizer);
  if (drvr_vertex == nullptr) {
    return;
  }

  std::unordered_map<const sta::Pin*, const std::vector<HoldCoveredEndpoint>*>
      load_to_endpoints;
  load_to_endpoints.reserve(target.hold_load_endpoints.size());
  for (const HoldLoadEndpoints& entry : target.hold_load_endpoints) {
    if (entry.load_pin != nullptr) {
      load_to_endpoints.emplace(entry.load_pin, &entry.endpoints);
    }
  }

  const PathGroupFilter path_group(&resizer);
  const sta::MinMax* max_mm = sta::MinMax::max();
  const sta::SceneSeq& scenes = sta->scenes();
  const float hold_margin = static_cast<float>(run_config.hold_slack_margin);
  const float setup_margin = static_cast<float>(run_config.setup_slack_margin);
  const FanoutHoldContext hold_ctx{
      .sta = sta,
      .path_group = path_group,
      .target = target,
      .hold_margin = hold_margin,
      .group_side_pin_slacks = group_side_pin_slacks,
  };

  const bool check_clks = resizer.haveClkSlewLimits();
  for (sta::Vertex* fanout : sortedWireFanouts(drvr_vertex, graph)) {
    sta::Pin* load_pin = fanout->pin();
    if (load_pin == nullptr || load_pin == target.driver_pin) {
      continue;
    }
    if (!network->direction(load_pin)->isAnyInput()
        && !network->isTopLevelPort(load_pin)) {
      continue;
    }
    const bool is_endpoint
        = fanout->hasChecks() || network->isTopLevelPort(load_pin);
    const auto mapped_it = load_to_endpoints.find(load_pin);
    const std::vector<HoldCoveredEndpoint>* mapped_eps
        = mapped_it != load_to_endpoints.end() ? mapped_it->second : nullptr;

    const sta::Slack load_setup
        = vertexCachedSlack(fanout, nullptr, max_mm, nullptr, sta);
    const float setup_headroom
        = sta::delayInf(load_setup, sta)
              ? std::numeric_limits<float>::infinity()
              : sta::delayAsFloat(load_setup) - setup_margin;

    const odb::Point load_loc = db_network->location(load_pin);
    const FanoutHoldSlacks hold_slacks = resolveFanoutHoldSlacks(
        hold_ctx, fanout, load_pin, is_endpoint, mapped_eps);
    input.fanout_pins.push_back({
        .pin = load_pin,
        .loc = load_loc,
        .hold_slack = hold_slacks.side_slack,
        .setup_headroom = setup_headroom,
    });
    if (resizer.dontTouch(load_pin)
        || !hold_slacks.bufferable_hold.has_value()) {
      continue;
    }
    if (!run_config.allow_setup_violations && setup_headroom <= 0.0f) {
      continue;
    }

    const float load_deficit
        = hold_margin - sta::delayAsFloat(*hold_slacks.bufferable_hold);
    // When the policy supplied per-load violating endpoint coverage, mapped_eps
    // already records every violating endpoint reached through load_pin (so a
    // clean transparent latch D-pin with hasChecks() is not falsely injected).
    const std::optional<float> standalone_endpoint_deficit
        = (target.hold_load_endpoints.empty() && is_endpoint)
              ? std::optional<float>(load_deficit)
              : std::nullopt;
    input.loads.push_back({
        .pin = load_pin,
        .loc = load_loc,
        .hold_deficit = load_deficit,
        .setup_headroom = setup_headroom,
        .scenes = buildLoadScenes(network, sta, load_pin, scenes, check_clks),
        .covered_endpoints
        = collectLoadCoveredEndpoints(resizer,
                                      target,
                                      load_pin,
                                      standalone_endpoint_deficit,
                                      hold_margin,
                                      mapped_eps),
    });
  }
}

}  // namespace

HoldBufferGenerator::HoldBufferGenerator(const GeneratorContext& context)
    : MoveGenerator(context)
{
}

void HoldBufferGenerator::startPhase(const size_t)
{
  buffer_tiers_.reset();
  side_slack_floor_.reset();
  group_side_pin_slacks_ = nullptr;
  ensureHoldBufferTiers();
}

void HoldBufferGenerator::ensureHoldBufferTiers() const
{
  if (buffer_tiers_ != nullptr) {
    return;
  }
  auto tiers = std::make_shared<std::vector<HoldBufferCellModel>>();
  sta::LibertyCellSeq all_buffers;
  sta::LibertyCell* primary
      = resizer_.findHoldBuffers(all_buffers, /*error_if_none=*/false);
  if (primary != nullptr) {
    const std::vector<sta::LibertyCell*> cells = selectParetoBufferCells(
        resizer_, primary, all_buffers, kMaxHoldBufferTiers);
    tiers->reserve(cells.size());
    const float primary_area = primary->area();
    for (sta::LibertyCell* cell : cells) {
      tiers->push_back(buildCellModel(resizer_, cell, primary_area));
    }
  }
  buffer_tiers_ = std::move(tiers);
}

const std::vector<HoldBufferCellModel>* HoldBufferGenerator::bufferTiers() const
{
  ensureHoldBufferTiers();
  return buffer_tiers_.get();
}

float HoldBufferGenerator::loadCapForScene(const sta::Network* network,
                                           const sta::Pin* load_pin,
                                           const sta::Scene* scene,
                                           const sta::MinMax* min_max)
{
  if (const sta::LibertyPort* lib_port = network->libertyPort(load_pin)) {
    sta::Instance* load_inst = network->instance(load_pin);
    if (load_inst != nullptr && network->isTopInstance(load_inst)) {
      load_inst = nullptr;
    }
    return pinCapForScene(lib_port,
                          scene,
                          min_max,
                          DelayModel::findPvt(scene, load_inst, min_max));
  }
  if (!network->isTopLevelPort(load_pin)) {
    return 0.0f;
  }
  const sta::Port* port = network->port(load_pin);
  if (port == nullptr) {
    return 0.0f;
  }
  const bool is_min = (min_max == sta::MinMax::min());
  float cap = is_min ? std::numeric_limits<float>::infinity() : 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const float c = scene->sdc()->portExtCap(port, rf, min_max);
    cap = is_min ? std::min(cap, c) : std::max(cap, c);
  }
  return cap;
}

float HoldBufferGenerator::driverDriveResistance(const sta::Network* network,
                                                 const sta::Pin* drvr_pin,
                                                 const sta::Scene* scene,
                                                 const sta::MinMax* min_max)
{
  if (network == nullptr || drvr_pin == nullptr || scene == nullptr
      || min_max == nullptr) {
    return 0.0f;
  }
  if (const sta::LibertyPort* drvr_port = network->libertyPort(drvr_pin)) {
    const sta::LibertyPort* sp = drvr_port->scenePort(scene, min_max);
    return sp != nullptr ? sp->driveResistance() : drvr_port->driveResistance();
  }
  if (!network->isTopLevelPort(drvr_pin)) {
    return 0.0f;
  }
  sta::Port* port = network->port(drvr_pin);
  sta::InputDrive* drive
      = port != nullptr ? scene->sdc()->findInputDrive(port) : nullptr;
  if (drive == nullptr) {
    return 0.0f;
  }
  float max_res = 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const sta::LibertyCell* cell = nullptr;
    const sta::LibertyPort* from_port = nullptr;
    const sta::DriveCellSlews* from_slews = nullptr;
    const sta::LibertyPort* to_port = nullptr;
    drive->driveCell(rf, min_max, cell, from_port, from_slews, to_port);
    if (to_port != nullptr) {
      const sta::LibertyPort* sp = to_port->scenePort(scene, min_max);
      max_res = std::max(
          max_res,
          sp != nullptr ? sp->driveResistance() : to_port->driveResistance());
    } else {
      float res = 0.0f;
      bool exists = false;
      drive->driveResistance(rf, min_max, res, exists);
      if (exists) {
        max_res = std::max(max_res, res);
      }
    }
  }
  return max_res;
}

bool HoldBufferGenerator::hasBufferTiers() const
{
  ensureHoldBufferTiers();
  return buffer_tiers_ != nullptr && !buffer_tiers_->empty();
}

bool HoldBufferGenerator::isApplicable(const Target& target) const
{
  if (!MoveGenerator::isApplicable(target)
      || target.minMax(resizer_) != sta::MinMax::min()
      || target.driver_pin == nullptr) {
    return false;
  }
  if (!sta::fuzzyLess(target.slack, run_config_.hold_slack_margin)) {
    return false;
  }
  if (!resizer_.okToBufferNet(target.driver_pin)
      || resizer_.isClockTreeDriver(target.driver_pin)) {
    return false;
  }
  return hasBufferTiers();
}

void HoldBufferGenerator::prepareInputs(Target& target) const
{
  ensureHoldBufferTiers();
  if (buffer_tiers_ == nullptr || buffer_tiers_->empty()
      || target.driver_pin == nullptr) {
    return;
  }
  resizer_.sta()->findRequireds();

  sta::dbNetwork* db_network = resizer_.dbNetwork();
  odb::dbNet* drvr_dbnet = db_network->findFlatDbNet(target.driver_pin);
  if (drvr_dbnet == nullptr) {
    return;
  }

  auto input = std::make_shared<HoldBufferInput>();
  input->drvr_net = db_network->dbToSta(drvr_dbnet);
  input->drvr_loc = db_network->location(target.driver_pin);
  input->target_load_pin = target.load_pin;
  input->allow_setup_violations = run_config_.allow_setup_violations;
  input->max_buffers = kMaxHoldBuffersPerMove;
  input->dbu_to_meters = resizer_.dbuToMeters(1);
  input->hold_margin = static_cast<float>(run_config_.hold_slack_margin);
  if (side_slack_floor_.has_value()) {
    input->side_slack_floor = *side_slack_floor_;
  } else {
    const PathGroupFilter path_group(&resizer_);
    sta::Slack ws = sta::INF;
    if (path_group.enabled()) {
      if (const std::optional<PathGroupFilter::GroupWorst> worst
          = path_group.groupWorst(sta::MinMax::min());
          worst.has_value()) {
        ws = worst->slack;
      }
    } else {
      ws = resizer_.sta()->worstSlack(sta::MinMax::min());
    }
    input->side_slack_floor = sta::delayInf(ws, resizer_.sta())
                                  ? -std::numeric_limits<float>::infinity()
                                  : sta::delayAsFloat(ws);
  }
  input->buffer_tiers = buffer_tiers_;
  input->driver_scenes = buildDriverScenes(resizer_, target.driver_pin);
  collectNetLoads(
      resizer_, run_config_, target, group_side_pin_slacks_, *input);
  target.hold_buffer_input = std::move(input);
}

std::vector<std::unique_ptr<MoveCandidate>> HoldBufferGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  if (target.hold_buffer_input == nullptr
      || target.hold_buffer_input->loads.empty()
      || target.hold_buffer_input->buffer_tiers == nullptr
      || target.hold_buffer_input->buffer_tiers->empty()) {
    return candidates;
  }

  const size_t tier_count = target.hold_buffer_input->buffer_tiers->size();
  const int max_bufs = std::max(1, target.hold_buffer_input->max_buffers);
  candidates.reserve(tier_count + static_cast<size_t>(max_bufs - 1));
  // Single-cell candidates across all Pareto delay/area tiers.
  for (size_t tier = 0; tier < tier_count; ++tier) {
    candidates.push_back(std::make_unique<HoldBufferCandidate>(
        resizer_, target, target.hold_buffer_input, tier, /*buffer_count=*/1));
  }
  // Multi-stage chains on the primary hold buffer cell (tier 0).
  for (int count = 2; count <= max_bufs; ++count) {
    candidates.push_back(std::make_unique<HoldBufferCandidate>(
        resizer_, target, target.hold_buffer_input, /*tier_index=*/0, count));
  }
  return candidates;
}

}  // namespace rsz
