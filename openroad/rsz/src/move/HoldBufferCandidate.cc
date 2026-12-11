// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/HoldBufferCandidate.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "engine/OptimizerTypes.hh"
#include "model/DelayModel.hh"
#include "move/MoveCandidate.hh"
#include "odb/db.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace rsz {

namespace {

// Minimum physical locality reference span (10 um) so closely placed neighbor
// loads near the driver are never treated as distant outliers.
constexpr double kMinLocalitySpanMeters = 10.0e-6;
// Maximum inter-load separation relative to max(d_anchor, d_load, floor) before
// pruning an outlier from a shared hold buffer cluster.
constexpr double kMaxLocalitySepRatio = 1.5;
// Maximum shared-centroid path detour ratio before pruning an outlier load.
constexpr double kMaxLocalityDetourRatio = 0.5;
// Bound cluster-fallback attempts per candidate so spread high-fanout nets stay
// O(F log F) worst case rather than O(F^2).
constexpr int kMaxClusterAttempts = 8;

// Floor on time denominators (~1 ps) for slew-limit ratio ordering.
constexpr float kMinSlewTimeScale = 1.0e-12f;
// Converts positive max-corner buffer output slew growth into downstream
// stage delay cost, matching DelayModel side-slew sensitivity.
constexpr float kDownstreamSlewDelayFactor = 0.3f;

int64_t manhattanDbu(const odb::Point& a, const odb::Point& b)
{
  return std::llabs(static_cast<int64_t>(a.x()) - static_cast<int64_t>(b.x()))
         + std::llabs(static_cast<int64_t>(a.y())
                      - static_cast<int64_t>(b.y()));
}

bool isLoadPhysicallyLocal(const odb::Point& drvr_loc,
                           const odb::Point& anchor_loc,
                           const odb::Point& load_loc,
                           const double dbu_to_meters)
{
  const double floor_dbu
      = dbu_to_meters > 0.0 ? (kMinLocalitySpanMeters / dbu_to_meters) : 0.0;
  const double d_anchor
      = static_cast<double>(manhattanDbu(drvr_loc, anchor_loc));
  const double d_load = static_cast<double>(manhattanDbu(drvr_loc, load_loc));
  const double ref_span = std::max(d_anchor, floor_dbu);
  const double sep_span = std::max({d_anchor, d_load, floor_dbu});
  const double sep = static_cast<double>(manhattanDbu(anchor_loc, load_loc));
  if (sep > kMaxLocalitySepRatio * sep_span) {
    return false;
  }

  const int64_t mid_load_x
      = (static_cast<int64_t>(anchor_loc.x()) + load_loc.x()) / 2;
  const int64_t mid_load_y
      = (static_cast<int64_t>(anchor_loc.y()) + load_loc.y()) / 2;
  const odb::Point buf_pair(
      static_cast<int>((static_cast<int64_t>(drvr_loc.x()) + mid_load_x) / 2),
      static_cast<int>((static_cast<int64_t>(drvr_loc.y()) + mid_load_y) / 2));
  const double d_drvr_buf
      = static_cast<double>(manhattanDbu(drvr_loc, buf_pair));
  const double detour_anchor = std::max(
      0.0,
      d_drvr_buf + static_cast<double>(manhattanDbu(buf_pair, anchor_loc))
          - d_anchor);
  const double detour_load = std::max(
      0.0,
      d_drvr_buf + static_cast<double>(manhattanDbu(buf_pair, load_loc))
          - d_load);
  if (detour_anchor > kMaxLocalityDetourRatio * ref_span) {
    return false;
  }
  const double pair_span = std::max(d_anchor + d_load, floor_dbu);
  return (detour_anchor + detour_load) <= kMaxLocalityDetourRatio * pair_span;
}

struct SubsetWireMetrics
{
  odb::Point buf_loc;
  float post_buf_len_m{0.0f};
  float detour_len_m{0.0f};
  float wire_detour_ratio{0.0f};
};

int64_t bboxHpwlDbu(const std::span<const odb::Point> pts)
{
  if (pts.size() <= 1) {
    return 0;
  }
  int min_x = pts[0].x();
  int max_x = pts[0].x();
  int min_y = pts[0].y();
  int max_y = pts[0].y();
  for (size_t i = 1; i < pts.size(); ++i) {
    min_x = std::min(min_x, pts[i].x());
    max_x = std::max(max_x, pts[i].x());
    min_y = std::min(min_y, pts[i].y());
    max_y = std::max(max_y, pts[i].y());
  }
  return (static_cast<int64_t>(max_x) - static_cast<int64_t>(min_x))
         + (static_cast<int64_t>(max_y) - static_cast<int64_t>(min_y));
}

int64_t rectilinearMstDbu(const std::span<const odb::Point> pts)
{
  const size_t n = pts.size();
  if (n <= 1) {
    return 0;
  }
  std::vector<bool> in_tree(n, false);
  std::vector<int64_t> min_dist(n, std::numeric_limits<int64_t>::max());
  min_dist[0] = 0;
  int64_t total = 0;
  for (size_t step = 0; step < n; ++step) {
    size_t u = n;
    int64_t best = std::numeric_limits<int64_t>::max();
    for (size_t i = 0; i < n; ++i) {
      if (!in_tree[i] && min_dist[i] < best) {
        best = min_dist[i];
        u = i;
      }
    }
    if (u == n) {
      break;
    }
    in_tree[u] = true;
    total += best;
    for (size_t v = 0; v < n; ++v) {
      if (!in_tree[v]) {
        min_dist[v] = std::min(min_dist[v], manhattanDbu(pts[u], pts[v]));
      }
    }
  }
  return total;
}

// Conservative estimate of upstream driver wire length shed when replacing
// buffered loads `active` with a buffer input pin at `buf_loc`.
float estimateDriverWireShedMeters(
    const HoldBufferInput& input,
    const std::span<const HoldBufferLoadInfo* const> active,
    const odb::Point& buf_loc)
{
  constexpr size_t kMaxMstPins = 64;
  std::vector<odb::Point> pre_pts;
  std::vector<odb::Point> post_pts;
  pre_pts.reserve(std::max(input.fanout_pins.size(), active.size()) + 1);
  post_pts.reserve(pre_pts.capacity() + 1);
  pre_pts.push_back(input.drvr_loc);
  post_pts.push_back(input.drvr_loc);
  post_pts.push_back(buf_loc);

  if (!input.fanout_pins.empty()) {
    for (const HoldBufferFanoutPin& fanout : input.fanout_pins) {
      const HoldBufferLoadInfo* matched = nullptr;
      for (const HoldBufferLoadInfo* load : active) {
        if (load->pin == fanout.pin) {
          matched = load;
          break;
        }
      }
      if (matched != nullptr) {
        pre_pts.push_back(matched->loc);
      } else {
        pre_pts.push_back(fanout.loc);
        post_pts.push_back(fanout.loc);
      }
    }
  } else {
    for (const HoldBufferLoadInfo* load : active) {
      pre_pts.push_back(load->loc);
    }
  }

  const int64_t orig_len = pre_pts.size() <= kMaxMstPins
                               ? rectilinearMstDbu(pre_pts)
                               : bboxHpwlDbu(pre_pts);
  const int64_t post_len = post_pts.size() <= kMaxMstPins
                               ? rectilinearMstDbu(post_pts)
                               : bboxHpwlDbu(post_pts);
  const int64_t shed_dbu = std::max<int64_t>(0, orig_len - post_len);
  return static_cast<float>(static_cast<double>(shed_dbu)
                            * input.dbu_to_meters);
}

SubsetWireMetrics computeSubsetWireMetrics(
    const odb::Point& drvr_loc,
    const odb::Point& anchor_loc,
    const std::span<const HoldBufferLoadInfo* const> active,
    const double dbu_to_meters)
{
  SubsetWireMetrics metrics;
  if (active.empty()) {
    return metrics;
  }

  int64_t sum_x = 0;
  int64_t sum_y = 0;
  int orig_min_x = drvr_loc.x();
  int orig_max_x = drvr_loc.x();
  int orig_min_y = drvr_loc.y();
  int orig_max_y = drvr_loc.y();
  for (const HoldBufferLoadInfo* load : active) {
    sum_x += load->loc.x();
    sum_y += load->loc.y();
    orig_min_x = std::min(orig_min_x, load->loc.x());
    orig_max_x = std::max(orig_max_x, load->loc.x());
    orig_min_y = std::min(orig_min_y, load->loc.y());
    orig_max_y = std::max(orig_max_y, load->loc.y());
  }
  const int64_t count = static_cast<int64_t>(active.size());
  const odb::Point buf_loc(
      static_cast<int>((static_cast<int64_t>(drvr_loc.x()) + sum_x / count)
                       / 2),
      static_cast<int>((static_cast<int64_t>(drvr_loc.y()) + sum_y / count)
                       / 2));
  metrics.buf_loc = buf_loc;

  int post_min_x = buf_loc.x();
  int post_max_x = buf_loc.x();
  int post_min_y = buf_loc.y();
  int post_max_y = buf_loc.y();
  for (const HoldBufferLoadInfo* load : active) {
    post_min_x = std::min(post_min_x, load->loc.x());
    post_max_x = std::max(post_max_x, load->loc.x());
    post_min_y = std::min(post_min_y, load->loc.y());
    post_max_y = std::max(post_max_y, load->loc.y());
  }

  const int64_t orig_hpwl_dbu
      = (static_cast<int64_t>(orig_max_x) - static_cast<int64_t>(orig_min_x))
        + (static_cast<int64_t>(orig_max_y) - static_cast<int64_t>(orig_min_y));
  const int64_t post_hpwl_dbu
      = (static_cast<int64_t>(post_max_x) - static_cast<int64_t>(post_min_x))
        + (static_cast<int64_t>(post_max_y) - static_cast<int64_t>(post_min_y));
  const int64_t pre_len_dbu = manhattanDbu(drvr_loc, buf_loc);
  const int64_t detour_dbu
      = std::max<int64_t>(0, pre_len_dbu + post_hpwl_dbu - orig_hpwl_dbu);

  metrics.post_buf_len_m
      = static_cast<float>(static_cast<double>(post_hpwl_dbu) * dbu_to_meters);
  metrics.detour_len_m
      = static_cast<float>(static_cast<double>(detour_dbu) * dbu_to_meters);
  if (active.size() > 1) {
    const double anchor_buf_m
        = 0.5 * static_cast<double>(manhattanDbu(drvr_loc, anchor_loc))
          * dbu_to_meters;
    const double orig_m = static_cast<double>(orig_hpwl_dbu) * dbu_to_meters;
    const double extra_m
        = static_cast<double>(metrics.detour_len_m)
          + std::max(
              0.0, static_cast<double>(metrics.post_buf_len_m) - anchor_buf_m);
    const double ref_m = std::max(orig_m, kMinLocalitySpanMeters);
    metrics.wire_detour_ratio = static_cast<float>(extra_m / ref_m);
  }
  return metrics;
}

struct StageChainParams
{
  const SelectedArc& arc;
  const sta::LibertyCell* buffer_cell{nullptr};
  int buffer_count{1};
  float init_slew{0.0f};
  float inter_buf_cap{0.0f};
  float final_load_cap{0.0f};
};

struct StageChainResult
{
  float total_delay{0.0f};
  float final_slew{0.0f};
};

std::optional<StageChainResult> simulateStageChain(
    const StageChainParams& params)
{
  float total_delay = 0.0f;
  float in_slew = params.init_slew;
  for (int i = 0; i < params.buffer_count; ++i) {
    const float load_cap = (i + 1 == params.buffer_count)
                               ? params.final_load_cap
                               : params.inter_buf_cap;
    const std::optional<DelayModel::ArcTiming> stage_timing
        = DelayModel::findArcDelayAndSlew(
            params.arc, in_slew, load_cap, params.buffer_cell);
    if (!stage_timing.has_value()) {
      return std::nullopt;
    }
    total_delay += stage_timing->delay;
    in_slew = stage_timing->output_slew;
  }
  return StageChainResult{.total_delay = total_delay, .final_slew = in_slew};
}

using ChainEval = HoldBufferChainEval;

struct SubsetCap
{
  float min_cap{0.0f};
  float max_cap{0.0f};
  float post_buf_len_m{0.0f};
  float detour_len_m{0.0f};
  float drvr_wire_shed_m{0.0f};
};

struct ChainConfig
{
  const HoldBufferInput& input;
  const HoldBufferCellModel& tier;
  int buffer_count{1};
  odb::Point anchor_loc;
  bool require_mapped{false};
};

bool evaluateSceneChain(const ChainConfig& cfg,
                        const SubsetCap& cap,
                        const size_t scene_idx,
                        ChainEval& eval)
{
  const HoldBufferDriverScene& drvr_scene = cfg.input.driver_scenes[scene_idx];
  const HoldBufferCellSceneModel& cell_scene = cfg.tier.scenes[scene_idx];
  float& scene_max_slew = eval.scene_max_slews[scene_idx];
  const float post_wire_cap = cap.post_buf_len_m * drvr_scene.wire_cap_per_m;
  const float detour_cap_est = cap.detour_len_m * drvr_scene.wire_cap_per_m;
  const float final_cap_min = cap.min_cap + post_wire_cap;
  const float final_cap_max = cap.max_cap + post_wire_cap + detour_cap_est;

  // `buf_loc` lies inside bbox({drvr_loc} U active), so replacing `active`
  // with the buffer input pin cannot expand the upstream driver net wire
  // length; subtract wire cap shed from the upstream net when the buffer input
  // pin cap exceeds the replaced load pin cap.
  const float drvr_wire_shed_cap
      = cap.drvr_wire_shed_m * drvr_scene.wire_cap_per_m;
  const float drvr_cap_delta
      = cell_scene.buf_in_cap_max - cap.max_cap - drvr_wire_shed_cap;
  if (drvr_cap_delta > 0.0f && drvr_cap_delta > drvr_scene.drvr_cap_headroom) {
    eval.drvr_cap_failed = true;
    return false;
  }
  if (cell_scene.buf_out_max_cap_limit > 0.0f
      && final_cap_max > cell_scene.buf_out_max_cap_limit) {
    eval.buf_drv_failed = true;
    return false;
  }

  const float drvr_slowdown_max
      = std::max(0.0f, drvr_cap_delta) * drvr_scene.drvr_drive_res_max;
  eval.max_drvr_slowdown_max
      = std::max(eval.max_drvr_slowdown_max, drvr_slowdown_max);
  const float cap_shed_min
      = std::max(0.0f, cap.min_cap - cell_scene.buf_in_cap_min);
  const float drvr_speedup_min = drvr_scene.drvr_drive_res_min * cap_shed_min;
  eval.max_drvr_speedup_min
      = std::max(eval.max_drvr_speedup_min, drvr_speedup_min);
  const sta::MinMax* min_mm = sta::MinMax::min();
  const sta::MinMax* max_mm = sta::MinMax::max();

  scene_max_slew = 0.0f;
  for (const int rf_idx : sta::RiseFall::rangeIndex()) {
    if (cell_scene.min_arcs[rf_idx] == nullptr
        || cell_scene.max_arcs[rf_idx] == nullptr) {
      eval.missing_arc = true;
      return false;
    }
    const SelectedArc min_arc{
        .scene = drvr_scene.scene,
        .min_max = min_mm,
        .pvt = drvr_scene.min_pvt,
        .ref_arc = cell_scene.min_arcs[rf_idx],
    };
    const std::optional<StageChainResult> min_res = simulateStageChain({
        .arc = min_arc,
        .buffer_cell = cfg.tier.buffer_cell,
        .buffer_count = cfg.buffer_count,
        .init_slew = drvr_scene.drvr_min_slew[rf_idx],
        .inter_buf_cap = cell_scene.buf_in_cap_min,
        .final_load_cap = final_cap_min,
    });
    if (!min_res.has_value()) {
      eval.missing_arc = true;
      return false;
    }
    eval.added_min_delay = std::min(eval.added_min_delay,
                                    min_res->total_delay - drvr_speedup_min);

    const SelectedArc max_arc{
        .scene = drvr_scene.scene,
        .min_max = max_mm,
        .pvt = drvr_scene.max_pvt,
        .ref_arc = cell_scene.max_arcs[rf_idx],
    };
    const std::optional<StageChainResult> max_res = simulateStageChain({
        .arc = max_arc,
        .buffer_cell = cfg.tier.buffer_cell,
        .buffer_count = cfg.buffer_count,
        .init_slew = drvr_scene.drvr_max_slew[rf_idx],
        .inter_buf_cap = cell_scene.buf_in_cap_max,
        .final_load_cap = final_cap_max,
    });
    if (!max_res.has_value()) {
      eval.missing_arc = true;
      return false;
    }
    if (cell_scene.buf_out_slew_limit > 0.0f
        && max_res->final_slew > cell_scene.buf_out_slew_limit) {
      eval.buf_drv_failed = true;
      return false;
    }
    const float slew_growth = std::max(
        0.0f, max_res->final_slew - drvr_scene.drvr_max_slew[rf_idx]);
    const float chain_max_delay
        = max_res->total_delay + kDownstreamSlewDelayFactor * slew_growth;
    eval.added_max_delay = std::max(eval.added_max_delay, chain_max_delay);
    eval.total_max_delay
        = std::max(eval.total_max_delay, chain_max_delay + drvr_slowdown_max);
    scene_max_slew = std::max(scene_max_slew, max_res->final_slew);
  }
  return true;
}

ChainEval evaluateSubset(
    const ChainConfig& cfg,
    const std::span<const HoldBufferLoadInfo* const> active)
{
  ChainEval eval;
  const size_t scene_count = cfg.input.driver_scenes.size();
  if (active.empty() || scene_count == 0
      || cfg.tier.scenes.size() != scene_count) {
    eval.missing_arc = true;
    return eval;
  }

  const SubsetWireMetrics wire = computeSubsetWireMetrics(
      cfg.input.drvr_loc, cfg.anchor_loc, active, cfg.input.dbu_to_meters);
  eval.wire_detour_ratio = wire.wire_detour_ratio;

  eval.added_min_delay = std::numeric_limits<float>::infinity();
  eval.scene_max_slews.assign(scene_count, 0.0f);
  std::optional<float> drvr_wire_shed_m;
  for (size_t s = 0; s < scene_count; ++s) {
    SubsetCap cap{
        .post_buf_len_m = wire.post_buf_len_m,
        .detour_len_m = wire.detour_len_m,
    };
    for (const HoldBufferLoadInfo* load : active) {
      if (s < load->scenes.size()) {
        cap.min_cap += load->scenes[s].pin_cap_min;
        cap.max_cap += load->scenes[s].pin_cap_max;
      }
    }
    if (cfg.tier.scenes[s].buf_in_cap_max > cap.max_cap
        && cfg.input.driver_scenes[s].wire_cap_per_m > 0.0f) {
      if (!drvr_wire_shed_m.has_value()) {
        drvr_wire_shed_m
            = estimateDriverWireShedMeters(cfg.input, active, wire.buf_loc);
      }
      cap.drvr_wire_shed_m = *drvr_wire_shed_m;
    }
    if (!evaluateSceneChain(cfg, cap, s, eval)) {
      return eval;
    }
  }
  eval.legal = std::isfinite(eval.added_min_delay)
               && eval.added_min_delay > 0.0f
               && std::isfinite(eval.total_max_delay);
  return eval;
}

odb::Point midpointBufferLocation(const sta::dbNetwork* db_network,
                                  const odb::Point& drvr_loc,
                                  const sta::PinSeq& load_pins)
{
  int64_t sum_x = 0;
  int64_t sum_y = 0;
  for (const sta::Pin* load_pin : load_pins) {
    const odb::Point pt = db_network->location(load_pin);
    sum_x += pt.x();
    sum_y += pt.y();
  }
  const int64_t count = static_cast<int64_t>(load_pins.size());
  return odb::Point(
      static_cast<int>((static_cast<int64_t>(drvr_loc.x()) + sum_x / count)
                       / 2),
      static_cast<int>((static_cast<int64_t>(drvr_loc.y()) + sum_y / count)
                       / 2));
}

struct SubsetSelectionResult
{
  std::vector<const HoldBufferLoadInfo*> selected;
  ChainEval eval;
  std::string_view reject_reason;
};

void sortLoadsByPriorityAndCap(std::vector<const HoldBufferLoadInfo*>& loads)
{
  // Keep mapped loads before unmapped piggyback siblings, then ascending by
  // maxPinCap() so cap trimming drops unmapped or heaviest loads first.
  std::ranges::stable_sort(
      loads, [](const HoldBufferLoadInfo* a, const HoldBufferLoadInfo* b) {
        const bool mapped_a = !a->covered_endpoints.empty();
        const bool mapped_b = !b->covered_endpoints.empty();
        if (mapped_a != mapped_b) {
          return mapped_a;
        }
        return a->maxPinCap() < b->maxPinCap();
      });
}

void preTrimToCapLimit(const HoldBufferCellModel& tier,
                       std::vector<const HoldBufferLoadInfo*>& active)
{
  const size_t scene_count = tier.scenes.size();
  if (scene_count == 0 || active.size() <= 1) {
    return;
  }
  const bool any_limit
      = std::ranges::any_of(tier.scenes, [](const HoldBufferCellSceneModel& s) {
          return s.buf_out_max_cap_limit > 0.0f;
        });
  if (!any_limit) {
    return;
  }
  std::vector<float> scene_cap_sum(scene_count, 0.0f);
  size_t keep = 0;
  for (const HoldBufferLoadInfo* load : active) {
    bool exceeds = false;
    if (keep > 0) {
      for (size_t s = 0; s < scene_count; ++s) {
        const float limit = tier.scenes[s].buf_out_max_cap_limit;
        const float load_cap
            = s < load->scenes.size() ? load->scenes[s].pin_cap_max : 0.0f;
        if (limit > 0.0f && scene_cap_sum[s] + load_cap > limit) {
          exceeds = true;
          break;
        }
      }
    }
    if (exceeds) {
      break;
    }
    for (size_t s = 0; s < scene_count; ++s) {
      if (s < load->scenes.size()) {
        scene_cap_sum[s] += load->scenes[s].pin_cap_max;
      }
    }
    ++keep;
  }
  active.resize(std::max<size_t>(keep, 1));
}

// Below this fanout, scan prefixes linearly downward so non-monotonic wire
// midpoint shifts or weak-driver added_min_delay <= 0 never miss a legal
// prefix; above it, binary-search in O(log F) evaluations.
constexpr size_t kLinearPrefixScanLimit = 16;

void trimToLegalPrefix(const ChainConfig& cfg,
                       std::vector<const HoldBufferLoadInfo*>& active,
                       ChainEval& eval)
{
  eval = evaluateSubset(cfg, active);
  if (eval.legal || eval.missing_arc || eval.drvr_cap_failed
      || active.size() <= 1) {
    return;
  }
  if (active.size() <= kLinearPrefixScanLimit) {
    for (size_t k = active.size() - 1; k >= 1; --k) {
      ChainEval sub_eval = evaluateSubset(cfg, std::span(active).first(k));
      if (sub_eval.missing_arc) {
        eval = std::move(sub_eval);
        return;
      }
      if (sub_eval.legal) {
        active.resize(k);
        eval = std::move(sub_eval);
        return;
      }
    }
    return;
  }
  // `active` is sorted ascending by pin_cap_max; binary-search the largest
  // legal prefix that avoids buffer DRV overflow and weak-driver non-improving
  // cap shedding (added_min_delay <= 0) in O(log F) evaluations.
  size_t lo = 1;
  size_t hi = active.size() - 1;
  size_t best_k = 0;
  ChainEval best_eval;
  while (lo <= hi) {
    const size_t mid = lo + (hi - lo) / 2;
    ChainEval mid_eval = evaluateSubset(cfg, std::span(active).first(mid));
    if (mid_eval.missing_arc) {
      eval = std::move(mid_eval);
      return;
    }
    if (mid_eval.drvr_cap_failed) {
      lo = mid + 1;
    } else if (mid_eval.buf_drv_failed || !mid_eval.legal) {
      hi = mid - 1;
    } else {
      best_k = mid;
      best_eval = std::move(mid_eval);
      lo = mid + 1;
    }
  }
  if (best_k > 0) {
    active.resize(best_k);
    eval = std::move(best_eval);
  }
}

bool loadPassesSlew(const std::vector<float>& scene_max_slews,
                    const HoldBufferLoadInfo& load)
{
  const size_t count = std::min(scene_max_slews.size(), load.scenes.size());
  for (size_t s = 0; s < count; ++s) {
    const float limit = load.scenes[s].load_slew_limit;
    if (limit > 0.0f && scene_max_slews[s] > limit) {
      return false;
    }
  }
  return true;
}

bool loadPassesSetupAndSlew(const HoldBufferInput& input,
                            const ChainEval& eval,
                            const HoldBufferLoadInfo& load)
{
  const bool setup_ok = input.allow_setup_violations
                        || load.setup_headroom > eval.added_max_delay;
  return setup_ok && loadPassesSlew(eval.scene_max_slews, load);
}

float minSlewLimitRatio(const HoldBufferLoadInfo* load,
                        const std::vector<float>& ref_slews)
{
  const size_t count = std::min(ref_slews.size(), load->scenes.size());
  float min_ratio = std::numeric_limits<float>::infinity();
  for (size_t s = 0; s < count; ++s) {
    const float limit = load->scenes[s].load_slew_limit;
    if (limit > 0.0f) {
      const float denom = std::max(ref_slews[s], kMinSlewTimeScale);
      min_ratio = std::min(min_ratio, limit / denom);
    }
  }
  return min_ratio;
}

void sortByDescendingSlewHeadroom(std::vector<const HoldBufferLoadInfo*>& loads,
                                  const std::vector<float>& ref_slews)
{
  std::ranges::stable_sort(
      loads, [&](const HoldBufferLoadInfo* a, const HoldBufferLoadInfo* b) {
        const float ratio_a = minSlewLimitRatio(a, ref_slews);
        const float ratio_b = minSlewLimitRatio(b, ref_slews);
        if (ratio_a != ratio_b) {
          return ratio_a > ratio_b;
        }
        return a->maxPinCap() < b->maxPinCap();
      });
}

void filterSoloSlewFeasible(const ChainConfig& cfg,
                            std::vector<const HoldBufferLoadInfo*>& active,
                            const bool allow_drvr_cap_fail)
{
  // Since final_cap_max(S) >= final_cap_max({L}) for every superset S of {L},
  // any load failing solo buf_drv or loadPassesSetupAndSlew (when not blocked
  // solely by drvr_cap_failed) can never pass in any larger subset.
  std::vector<const HoldBufferLoadInfo*> kept;
  kept.reserve(active.size());
  for (const HoldBufferLoadInfo* load : active) {
    const std::span<const HoldBufferLoadInfo* const> solo(&load, 1);
    const ChainEval eval = evaluateSubset(cfg, solo);
    if (eval.drvr_cap_failed) {
      if (allow_drvr_cap_fail) {
        kept.push_back(load);
      }
      continue;
    }
    if (eval.legal && loadPassesSetupAndSlew(cfg.input, eval, *load)) {
      kept.push_back(load);
    }
  }
  active = std::move(kept);
}

size_t findSlewLegalPrefix(const ChainConfig& cfg,
                           const std::vector<const HoldBufferLoadInfo*>& active)
{
  if (active.size() <= kLinearPrefixScanLimit) {
    for (size_t k = active.size() - 1; k >= 1; --k) {
      const auto prefix = std::span(active).first(k);
      const ChainEval sub_eval = evaluateSubset(cfg, prefix);
      if (sub_eval.missing_arc) {
        return 0;
      }
      if (sub_eval.legal
          && std::ranges::all_of(prefix, [&](const HoldBufferLoadInfo* load) {
               return loadPassesSetupAndSlew(cfg.input, sub_eval, *load);
             })) {
        return k;
      }
    }
    return 0;
  }
  // Caller guarantees every load in `active` already passed setup_ok at full
  // active cap and sorted `active` by descending min per-scene slew-limit ratio
  // (ascending pin_cap_max tie-break).  Binary-search in O(F log F) for large
  // fanout where pin cap dominates midpoint wire shifts.
  size_t lo = 1;
  size_t hi = active.size() - 1;
  size_t best_k = 0;
  while (lo <= hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const auto prefix = std::span(active).first(mid);
    const ChainEval mid_eval = evaluateSubset(cfg, prefix);
    if (mid_eval.missing_arc) {
      return 0;
    }
    if (mid_eval.drvr_cap_failed) {
      lo = mid + 1;
      continue;
    }
    if (mid_eval.buf_drv_failed) {
      hi = mid - 1;
      continue;
    }
    const bool all_ok
        = mid_eval.legal
          && std::ranges::all_of(prefix, [&](const HoldBufferLoadInfo* load) {
               return loadPassesSetupAndSlew(cfg.input, mid_eval, *load);
             });
    if (all_ok) {
      best_k = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return best_k;
}

void trimSlewFailingLoads(const ChainConfig& cfg,
                          const std::vector<float>& ref_slews,
                          std::vector<const HoldBufferLoadInfo*>& active,
                          bool& solo_filtered,
                          bool& drvr_cap_filtered)
{
  sortByDescendingSlewHeadroom(active, ref_slews);
  const size_t k = findSlewLegalPrefix(cfg, active);
  if (k > 0) {
    active.resize(k);
  } else if (!solo_filtered) {
    solo_filtered = true;
    filterSoloSlewFeasible(cfg, active, /*allow_drvr_cap_fail=*/true);
  } else if (!drvr_cap_filtered) {
    drvr_cap_filtered = true;
    filterSoloSlewFeasible(cfg, active, /*allow_drvr_cap_fail=*/false);
  } else {
    active.clear();
  }
  sortLoadsByPriorityAndCap(active);
}

bool hasMappedLoad(const std::vector<const HoldBufferLoadInfo*>& loads)
{
  return std::ranges::any_of(loads, [](const HoldBufferLoadInfo* load) {
    return !load->covered_endpoints.empty();
  });
}

bool hasUnmappedLoad(const std::vector<const HoldBufferLoadInfo*>& loads)
{
  return std::ranges::any_of(loads, [](const HoldBufferLoadInfo* load) {
    return load->covered_endpoints.empty();
  });
}

void stripUnmappedLoads(std::vector<const HoldBufferLoadInfo*>& loads)
{
  std::erase_if(loads, [](const HoldBufferLoadInfo* load) {
    return load->covered_endpoints.empty();
  });
}

const HoldBufferLoadInfo* pickClusterAnchor(
    const HoldBufferInput& input,
    const std::vector<const HoldBufferLoadInfo*>& remaining)
{
  const HoldBufferLoadInfo* best = nullptr;
  for (const HoldBufferLoadInfo* load : remaining) {
    const bool load_mapped = !load->covered_endpoints.empty();
    if (load->pin == input.target_load_pin && load_mapped) {
      return load;
    }
    const bool best_mapped
        = best != nullptr && !best->covered_endpoints.empty();
    if (best == nullptr
        || (load_mapped != best_mapped
                ? load_mapped
                : (load->pin == input.target_load_pin
                   || (best->pin != input.target_load_pin
                       && load->hold_deficit > best->hold_deficit)))) {
      best = load;
    }
  }
  return best;
}

struct ZeroLoadChainBounds
{
  float max_delay{0.0f};
  std::vector<float> scene_max_slews;
};

// Lower bounds on max-corner added delay and per-scene output slew of
// `buffer_count` buffers of `tier` at zero final output load cap (NLDM delay
// and slew are non-decreasing with load cap).  Returns std::nullopt if any arc
// is missing.
std::optional<ZeroLoadChainBounds> zeroLoadChainBounds(const ChainConfig& cfg)
{
  const size_t scene_count = cfg.input.driver_scenes.size();
  if (scene_count == 0 || cfg.tier.scenes.size() != scene_count) {
    return std::nullopt;
  }
  const sta::MinMax* max_mm = sta::MinMax::max();
  ZeroLoadChainBounds bounds;
  bounds.scene_max_slews.assign(scene_count, 0.0f);
  for (size_t s = 0; s < scene_count; ++s) {
    const HoldBufferDriverScene& drvr_scene = cfg.input.driver_scenes[s];
    const HoldBufferCellSceneModel& cell_scene = cfg.tier.scenes[s];
    for (const int rf_idx : sta::RiseFall::rangeIndex()) {
      if (cell_scene.min_arcs[rf_idx] == nullptr
          || cell_scene.max_arcs[rf_idx] == nullptr) {
        return std::nullopt;
      }
      const SelectedArc max_arc{
          .scene = drvr_scene.scene,
          .min_max = max_mm,
          .pvt = drvr_scene.max_pvt,
          .ref_arc = cell_scene.max_arcs[rf_idx],
      };
      const std::optional<StageChainResult> max_res = simulateStageChain({
          .arc = max_arc,
          .buffer_cell = cfg.tier.buffer_cell,
          .buffer_count = cfg.buffer_count,
          .init_slew = drvr_scene.drvr_max_slew[rf_idx],
          .inter_buf_cap = cell_scene.buf_in_cap_max,
          .final_load_cap = 0.0f,
      });
      if (!max_res.has_value()) {
        return std::nullopt;
      }
      const float slew_growth = std::max(
          0.0f, max_res->final_slew - drvr_scene.drvr_max_slew[rf_idx]);
      bounds.max_delay = std::max(
          bounds.max_delay,
          max_res->total_delay + kDownstreamSlewDelayFactor * slew_growth);
      bounds.scene_max_slews[s]
          = std::max(bounds.scene_max_slews[s], max_res->final_slew);
    }
  }
  return bounds;
}

odb::Point partitionLocalCluster(
    const HoldBufferInput& input,
    const std::vector<const HoldBufferLoadInfo*>& remaining,
    std::vector<const HoldBufferLoadInfo*>& cluster,
    std::vector<const HoldBufferLoadInfo*>& excluded)
{
  cluster.clear();
  excluded.clear();
  const HoldBufferLoadInfo* anchor = pickClusterAnchor(input, remaining);
  cluster.reserve(remaining.size());
  for (const HoldBufferLoadInfo* load : remaining) {
    if (load == anchor
        || isLoadPhysicallyLocal(
            input.drvr_loc, anchor->loc, load->loc, input.dbu_to_meters)) {
      cluster.push_back(load);
    } else {
      excluded.push_back(load);
    }
  }
  return anchor->loc;
}

SubsetSelectionResult selectLegalClusterSubset(
    const ChainConfig& cfg,
    std::vector<const HoldBufferLoadInfo*> active)
{
  SubsetSelectionResult result;
  // Keep deterministic graph-id tie-breaking while ordering mapped loads first
  // and ascending by cap so DRV trimming drops unmapped/heaviest loads first.
  sortLoadsByPriorityAndCap(active);
  preTrimToCapLimit(cfg.tier, active);

  std::string_view reject_reason = "setup_headroom_exceeded";
  bool solo_filtered = false;
  bool drvr_cap_filtered = false;
  while (!active.empty()) {
    trimToLegalPrefix(cfg, active, result.eval);
    if (result.eval.buf_drv_failed) {
      result.reject_reason = "hold_buffer_drv_violation";
      return result;
    }
    if (result.eval.drvr_cap_failed) {
      result.reject_reason = "hold_buffer_drvr_cap_violation";
      return result;
    }
    if (!result.eval.legal) {
      result.reject_reason = failReasonName(
          result.eval.missing_arc ? FailReason::kMissingBufferTimingArc
                                  : FailReason::kEstimateNonImproving);
      return result;
    }

    std::vector<const HoldBufferLoadInfo*> next_active;
    std::vector<const HoldBufferLoadInfo*> setup_ok_loads;
    next_active.reserve(active.size());
    setup_ok_loads.reserve(active.size());
    for (const HoldBufferLoadInfo* load : active) {
      const bool setup_ok
          = cfg.input.allow_setup_violations
            || load->setup_headroom > result.eval.total_max_delay;
      if (!setup_ok) {
        continue;
      }
      setup_ok_loads.push_back(load);
      if (loadPassesSlew(result.eval.scene_max_slews, *load)) {
        next_active.push_back(load);
      }
    }
    if (next_active.size() == active.size()) {
      break;
    }
    if (cfg.require_mapped && !hasMappedLoad(next_active)
        && hasUnmappedLoad(active)) {
      // Do not let unmapped piggyback siblings evict all mapped loads via
      // extra load/wire capacitance or looser setup/slew limits; retry the
      // mapped loads alone.
      stripUnmappedLoads(active);
      solo_filtered = false;
      drvr_cap_filtered = false;
      continue;
    }
    if (setup_ok_loads.empty()) {
      reject_reason = "setup_headroom_exceeded";
    } else if (next_active.empty()) {
      if (setup_ok_loads.size() < active.size()) {
        // Drop setup-failing loads first so findSlewLegalPrefix() only binary-
        // searches over setup-legal loads.
        active = std::move(setup_ok_loads);
        continue;
      }
      reject_reason = "hold_buffer_load_slew_violation";
      if (active.size() > 1) {
        trimSlewFailingLoads(cfg,
                             result.eval.scene_max_slews,
                             active,
                             solo_filtered,
                             drvr_cap_filtered);
        continue;
      }
    }
    active = std::move(next_active);
  }

  if (active.empty()) {
    result.reject_reason = reject_reason;
    return result;
  }
  result.selected = std::move(active);
  return result;
}

SubsetSelectionResult selectLegalLoadSubset(const ChainConfig& cfg)
{
  const HoldBufferInput& input = cfg.input;
  SubsetSelectionResult last_result;
  const std::optional<ZeroLoadChainBounds> zero_bounds
      = zeroLoadChainBounds(cfg);
  if (!zero_bounds.has_value()) {
    last_result.eval.missing_arc = true;
    last_result.reject_reason
        = failReasonName(FailReason::kMissingBufferTimingArc);
    return last_result;
  }

  std::vector<const HoldBufferLoadInfo*> remaining;
  remaining.reserve(input.loads.size());
  bool any_setup_ok = false;
  bool any_mapped_setup_ok = false;
  for (const HoldBufferLoadInfo& load : input.loads) {
    const bool is_mapped = !load.covered_endpoints.empty();
    if (!input.allow_setup_violations
        && load.setup_headroom <= zero_bounds->max_delay) {
      continue;
    }
    any_setup_ok = true;
    if (is_mapped) {
      any_mapped_setup_ok = true;
    }
    if (!loadPassesSlew(zero_bounds->scene_max_slews, load)) {
      continue;
    }
    remaining.push_back(&load);
  }
  if (remaining.empty() || (cfg.require_mapped && !hasMappedLoad(remaining))) {
    const bool setup_ok
        = cfg.require_mapped ? any_mapped_setup_ok : any_setup_ok;
    last_result.reject_reason = setup_ok ? "hold_buffer_load_slew_violation"
                                         : "setup_headroom_exceeded";
    return last_result;
  }

  std::vector<const HoldBufferLoadInfo*> cluster;
  std::vector<const HoldBufferLoadInfo*> excluded;
  ChainConfig cluster_cfg = cfg;
  for (int attempt = 0; attempt < kMaxClusterAttempts && !remaining.empty();
       ++attempt) {
    if (cfg.require_mapped && !hasMappedLoad(remaining)) {
      break;
    }
    // pickClusterAnchor() strictly prefers mapped loads, guaranteeing
    // hasMappedLoad(cluster) on entry to selectLegalClusterSubset().
    cluster_cfg.anchor_loc
        = partitionLocalCluster(input, remaining, cluster, excluded);
    last_result = selectLegalClusterSubset(cluster_cfg, cluster);
    if (last_result.reject_reason.empty() || last_result.eval.missing_arc) {
      return last_result;
    }
    remaining.swap(excluded);
  }
  return last_result;
}

std::vector<sta::Instance*> insertHoldBufferChain(
    Resizer& resizer,
    const HoldBufferInput& input,
    sta::LibertyCell* buffer_cell,
    const std::vector<sta::Pin*>& load_pins,
    const int buffer_count)
{
  std::vector<sta::Instance*> created;
  sta::Network* network = resizer.network();
  sta::dbNetwork* db_network = resizer.dbNetwork();
  odb::dbNet* drvr_dbnet = db_network->staToDb(input.drvr_net);
  sta::PinSeq live_loads;
  sta::PinSet load_set(network);
  for (sta::Pin* load_pin : load_pins) {
    if (load_pin != nullptr && !resizer.dontTouch(load_pin)
        && db_network->findFlatDbNet(load_pin) == drvr_dbnet
        && load_set.insert(load_pin).second) {
      live_loads.push_back(load_pin);
    }
  }
  if (load_set.empty()) {
    return created;
  }

  const odb::Point loc
      = midpointBufferLocation(db_network, input.drvr_loc, live_loads);
  sta::Instance* first_buf = resizer.insertBufferBeforeLoads(
      input.drvr_net, &load_set, buffer_cell, &loc, "hold");
  if (first_buf == nullptr) {
    return created;
  }
  created.push_back(first_buf);
  resizer.invalidateParasitics(input.drvr_net);

  sta::Instance* prev_buf = first_buf;
  for (int i = 1; i < buffer_count; ++i) {
    sta::Pin* prev_in = nullptr;
    sta::Pin* prev_out = nullptr;
    resizer.getBufferPins(prev_buf, prev_in, prev_out);
    sta::Net* prev_net
        = prev_out != nullptr ? db_network->findFlatNet(prev_out) : nullptr;
    if (prev_net == nullptr) {
      break;
    }
    sta::Instance* next_buf
        = resizer.insertBufferAfterDriver(prev_net, buffer_cell, &loc, "hold");
    if (next_buf == nullptr) {
      break;
    }
    resizer.invalidateParasitics(prev_net);
    created.push_back(next_buf);
    prev_buf = next_buf;
  }
  for (sta::Instance* buf : created) {
    sta::Pin* buf_in = nullptr;
    sta::Pin* buf_out = nullptr;
    resizer.getBufferPins(buf, buf_in, buf_out);
    if (buf_out != nullptr) {
      if (sta::Net* out_net = db_network->findFlatNet(buf_out)) {
        resizer.invalidateParasitics(out_net);
      }
    }
  }
  return created;
}

HoldBufferPlan planHoldBufferChain(const HoldBufferInput* input,
                                   const HoldBufferCellModel* tier,
                                   const int buffer_count,
                                   const bool require_mapped)
{
  HoldBufferPlan plan;
  if (input == nullptr || tier == nullptr || tier->buffer_cell == nullptr
      || input->loads.empty() || buffer_count <= 0) {
    plan.reject_reason = failReasonName(FailReason::kInvalidBufferInsertion);
    return plan;
  }

  SubsetSelectionResult selection = selectLegalLoadSubset({
      .input = *input,
      .tier = *tier,
      .buffer_count = buffer_count,
      .anchor_loc = {},
      .require_mapped = require_mapped,
  });
  plan.eval = std::move(selection.eval);
  plan.reject_reason = selection.reject_reason;
  if (!plan.reject_reason.empty()) {
    return plan;
  }

  plan.selected_loads = std::move(selection.selected);
  plan.selected_load_pins.reserve(plan.selected_loads.size());
  for (const HoldBufferLoadInfo* load : plan.selected_loads) {
    plan.selected_load_pins.push_back(load->pin);
  }
  return plan;
}

}  // namespace

HoldBufferCandidate::HoldBufferCandidate(
    Resizer& resizer,
    const Target& target,
    std::shared_ptr<const HoldBufferInput> input,
    const size_t tier_index,
    const int buffer_count)
    : MoveCandidate(resizer, target),
      input_(std::move(input)),
      tier_index_(tier_index),
      buffer_count_(buffer_count),
      plan_(planHoldBufferChain(input_.get(),
                                tierModel(),
                                buffer_count_,
                                !target.hold_load_endpoints.empty()))
{
}

const HoldBufferCellModel* HoldBufferCandidate::tierModel() const
{
  if (input_ == nullptr || input_->buffer_tiers == nullptr
      || tier_index_ >= input_->buffer_tiers->size()) {
    return nullptr;
  }
  return &(*input_->buffer_tiers)[tier_index_];
}

sta::LibertyCell* HoldBufferCandidate::bufferCell() const
{
  const HoldBufferCellModel* tier = tierModel();
  return tier != nullptr ? tier->buffer_cell : nullptr;
}

MoveResult HoldBufferCandidate::apply()
{
  created_buffers_.clear();
  sta::LibertyCell* cell = bufferCell();
  if (input_ == nullptr || input_->drvr_net == nullptr || cell == nullptr
      || plan_.selected_load_pins.empty()) {
    return rejectedMove();
  }

  created_buffers_ = insertHoldBufferChain(
      resizer_, *input_, cell, plan_.selected_load_pins, buffer_count_);
  if (created_buffers_.empty()) {
    return rejectedMove();
  }

  debugPrint(
      resizer_.logger(),
      utl::RSZ,
      "opt_moves",
      1,
      "ACCEPT hold_buffer {}: inserted {} {} buffer(s) before {} load(s)",
      resizer_.network()->pathName(target().driver_pin),
      created_buffers_.size(),
      cell->name(),
      plan_.selected_load_pins.size());
  return {
      .accepted = true,
      .type = MoveType::kHoldBuffer,
      .move_count = static_cast<int>(created_buffers_.size()),
      .touched_instances = created_buffers_,
  };
}

MoveImpact HoldBufferCandidate::impact() const
{
  MoveImpact impact = MoveCandidate::impact();
  impact.complete = true;

  sta::Network* network = resizer_.network();
  sta::Instance* driver = network->instance(target().driver_pin);
  std::unordered_set<const sta::Instance*> seen_reconnect;
  std::unordered_set<const sta::Instance*> seen_timing_effect;
  if (driver != nullptr && !network->isTopInstance(driver)) {
    appendUnique(impact.write_instances, driver);
    if (seen_timing_effect.insert(driver).second) {
      impact.timing_effect_instances.push_back(driver);
    }
    appendUnique(impact.timing_dependency_instances, driver);
  }
  appendPinNets(target().driver_pin, impact.write_nets);
  appendPinNets(target().driver_pin, impact.timing_effect_nets);
  appendPinNets(target().driver_pin, impact.timing_dependency_nets);
  impact.reconnect_pins.reserve(plan_.selected_load_pins.size());
  for (const sta::Pin* pin : plan_.selected_load_pins) {
    impact.reconnect_pins.push_back(pin);
    sta::Instance* load_inst = network->instance(pin);
    if (load_inst != nullptr && !network->isTopInstance(load_inst)) {
      if (seen_reconnect.insert(load_inst).second) {
        impact.reconnect_instances.push_back(load_inst);
      }
      if (seen_timing_effect.insert(load_inst).second) {
        impact.timing_effect_instances.push_back(load_inst);
      }
    }
  }
  return impact;
}

std::vector<std::pair<const sta::Pin*, float>>
HoldBufferCandidate::guardedSidePinSlacks() const
{
  // Unbuffered sibling loads on the driver net speed up when the driver sheds
  // capacitance onto the hold buffer, so guard them against hold regression.
  std::vector<std::pair<const sta::Pin*, float>> side_pins;
  if (input_ == nullptr) {
    return side_pins;
  }
  const std::unordered_set<const sta::Pin*> selected(
      plan_.selected_load_pins.begin(), plan_.selected_load_pins.end());
  side_pins.reserve(input_->fanout_pins.size());
  for (const HoldBufferFanoutPin& fanout : input_->fanout_pins) {
    if (fanout.pin != nullptr && !selected.contains(fanout.pin)) {
      side_pins.emplace_back(fanout.pin, fanout.hold_slack);
    }
  }
  return side_pins;
}

}  // namespace rsz
