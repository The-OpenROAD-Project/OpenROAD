// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PlanTimingEvaluator.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include "BooleanFunc.hh"
#include "DecomposeContext.hh"
#include "DecomposeTypes.hh"
#include "ElectricalLimits.hh"
#include "PaddedDensityGrid.hh"
#include "PrimitiveCatalog.hh"
#include "db_sta/dbNetwork.hh"
#include "dpl/Opendp.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"

namespace rsz {

namespace {

constexpr int kMaxInputs = kDecompMaxInputs;
constexpr float kArrivalSentinel = kDecompArrivalSentinel;
constexpr float kFanoutEpsilon = kDecompFanoutEpsilon;
constexpr float kCapReliefDiscount = kDecompCapReliefDiscount;
constexpr float kSlewPerRcFactor = kDecompSlewPerRcFactor;
constexpr float kOutSlewSensitivity = kDecompOutSlewSensitivity;

float nodePreCtsAreaLimit(const float min_area,
                          const float orig_area,
                          const bool is_root)
{
  return is_root ? std::max(2.05f * min_area, 0.85f * orig_area)
                 : (1.75f * min_area);
}

// Rise/fall arrivals moved by shift; an untimed edge stays untimed.
std::array<float, 2> shiftedArrival(const std::array<float, 2>& arrival,
                                    const float shift)
{
  return {
      arrival[0] > -0.5f * kArrivalSentinel ? arrival[0] + shift
                                            : -kArrivalSentinel,
      arrival[1] > -0.5f * kArrivalSentinel ? arrival[1] + shift
                                            : -kArrivalSentinel,
  };
}

// Rise/fall slews moved by shift, floored at 1 ps.
std::array<float, 2> shiftedSlew(const std::array<float, 2>& slew,
                                 const float shift)
{
  return {
      std::max(1.0e-12f, slew[0] + shift),
      std::max(1.0e-12f, slew[1] + shift),
  };
}

// Adds an internal hop's wire slew to the timed (positive) rise/fall slews.
void addHopWireSlew(const float wire_slew, std::array<float, 2>& slew)
{
  for (float& edge_slew : slew) {
    if (edge_slew > 0.0f) {
      edge_slew += wire_slew;
    }
  }
}

float internalHopWireSlew(const float local_wire_res, const float load_cap)
{
  return kSlewPerRcFactor * (local_wire_res * load_cap);
}

// Tightens the slew limit of the gate driving the output net by the clock and
// output net limits of ctx.
void clampRootOutSlew(const GateEvalCtx& ctx,
                      float& max_out_slew,
                      bool& has_out_slew)
{
  clampOutSlewWithClock(ctx.clock_slew_limit, max_out_slew, has_out_slew);
  if (ctx.has_out_slew_limit && ctx.max_out_slew_limit > 0.0f) {
    clampOutSlew(ctx.max_out_slew_limit, max_out_slew, has_out_slew);
  }
}

// Downstream delay per unit of cone-root output slew change: a degraded
// (slower) slew uses the regime's degradation sensitivity, an improved one
// the default.
float outSlewSensitivity(const float d_slw, const float degrade_sensitivity)
{
  return d_slw > 0.0f ? degrade_sensitivity : kOutSlewSensitivity;
}

// Worst output slack over the constrained edges, charging the output slew
// change from the original gate; kArrivalSentinel without a timed edge.
float outputConeSlack(const GateEvalCtx& ctx,
                      const std::array<float, 2>& out_arr,
                      const std::array<float, 2>& out_slew,
                      const float degrade_sensitivity)
{
  float cone_slack = kArrivalSentinel;
  for (int rf = 0; rf < 2; ++rf) {
    if (ctx.out_req_valid[rf] && out_arr[rf] > -0.5f * kArrivalSentinel) {
      const float d_slw = out_slew[rf] - ctx.orig_out_slew[rf];
      const float slew_delay
          = outSlewSensitivity(d_slw, degrade_sensitivity) * d_slw;
      cone_slack
          = std::min(cone_slack, ctx.out_req[rf] - (out_arr[rf] + slew_delay));
    }
  }
  return cone_slack;
}

// Checks a plan node against its cell limits and, at the root, the output net's
// slew limit. SceneLimitsT is GateEvalCtx or a secondary SceneElecCtx.
template <typename SceneLimitsT>
bool passesNodeElectricalLimits(const PrimSceneView& sv,
                                const SceneLimitsT& limits,
                                const bool node_has_fp,
                                const bool is_root,
                                const float load_cap,
                                const std::array<float, 2>& out_slew)
{
  bool has_node_slew = sv.has_slew_limit;
  float eff_max_slew = sv.max_out_slew;
  clampOutSlewWithClock(limits.clock_slew_limit, eff_max_slew, has_node_slew);
  if (node_has_fp && !is_root) {
    eff_max_slew = std::max(
        {eff_max_slew, limits.orig_out_slew[0], limits.orig_out_slew[1]});
  }
  return !violatesLimits(sv.has_cap_limit,
                         sv.max_out_cap,
                         has_node_slew,
                         eff_max_slew,
                         load_cap,
                         out_slew)
         && (!is_root
             || !violatesLimits(false,
                                0.0f,
                                limits.has_out_slew_limit,
                                limits.max_out_slew_limit,
                                load_cap,
                                out_slew));
}

}  // namespace

PlanTimingEvaluator::PlanTimingEvaluator(
    Resizer& resizer,
    const PrimitiveCatalog& catalog,
    const PaddedDensityGrid& padded_density_grid,
    const TimingModelConfig& timing_model)
    : resizer_(resizer),
      catalog_(catalog),
      padded_density_grid_(padded_density_grid),
      timing_model_(timing_model)
{
}

void PlanTimingEvaluator::computeSingleCellPinDelays(GateEvalCtx& ctx,
                                                     sta::LibertyCell* cell)
{
  sta::LibertyCell* sc = sceneCellOrSelf(cell, ctx.scene, ctx.max_mm);
  ctx.best_single_max_pin_delay = 0.0f;
  const int k = static_cast<int>(ctx.inputs.size());
  std::array<float, kMaxInputs> pin_d_cap{};
  for (int i = 0; i < k; ++i) {
    sta::LibertyPort* cand_in = sc->findLibertyPort(ctx.inputs[i].port->name());
    const float new_cap = cand_in != nullptr ? maxPortCap(cand_in, ctx.max_mm)
                                             : ctx.inputs[i].orig_cap;
    pin_d_cap[i] = new_cap - ctx.inputs[i].orig_cap;
  }
  const std::array<float, 2> zero_arr{0.0f, 0.0f};
  for (int i = 0; i < k; ++i) {
    PinTimingCtx& inp = ctx.inputs[i];
    float net_d_cap = 0.0f;
    for (int j = 0; j < k; ++j) {
      if (ctx.inputs[j].net_id == inp.net_id) {
        net_d_cap += pin_d_cap[j];
      }
    }
    const float d_arr = std::max(0.0f, inp.up_drive_res * net_d_cap);
    const std::array<float, 2> adj_slew
        = shiftedSlew(inp.slew, kSlewPerRcFactor * d_arr);
    std::array<float, 2> d_out{-kArrivalSentinel, -kArrivalSentinel};
    std::array<float, 2> d_slw{0.0f, 0.0f};
    bool has_d = false;
    propagatePinArcs(sc,
                     inp.port,
                     ctx.orig_out_port,
                     ctx.pvt,
                     zero_arr,
                     adj_slew,
                     ctx.out_load_cap,
                     d_out,
                     d_slw,
                     has_d);
    inp.best_single_pin_delay
        = has_d ? (d_arr + std::max(d_out[0], d_out[1])) : inp.orig_pin_delay;
    if (!inp.is_false_path) {
      ctx.best_single_max_pin_delay
          = std::max(ctx.best_single_max_pin_delay, inp.best_single_pin_delay);
    }
  }
}

bool PlanTimingEvaluator::propagateSingleCellCandidateArcs(
    const GateEvalCtx& ctx,
    sta::LibertyCell* cell,
    sta::LibertyCell* scene_cell,
    sta::LibertyPort* out_port,
    std::array<float, 2>& out_arr,
    std::array<float, 2>& out_slew,
    float& crit_side_loss) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::array<sta::LibertyPort*, kMaxInputs> cand_in_ports{};
  std::array<std::array<float, 2>, kMaxInputs> pin_d_cap_rf{};
  std::array<float, kMaxInputs> pin_d_fo{};
  for (int i = 0; i < k; ++i) {
    cand_in_ports[i] = scene_cell->findLibertyPort(ctx.inputs[i].port->name());
    if (cand_in_ports[i] == nullptr) {
      return false;
    }
    const std::array<float, 2> cand_rf
        = portCapRf(cand_in_ports[i], ctx.max_mm);
    pin_d_cap_rf[i] = {
        cand_rf[0] - ctx.inputs[i].orig_cap_rf[0],
        cand_rf[1] - ctx.inputs[i].orig_cap_rf[1],
    };
    sta::LibertyPort* link_in
        = cell->findLibertyPort(ctx.inputs[i].port->name());
    const float cand_fo = link_in != nullptr ? resizer_.portFanoutLoad(link_in)
                                             : ctx.inputs[i].orig_fanout_load;
    pin_d_fo[i] = cand_fo - ctx.inputs[i].orig_fanout_load;
  }

  bool any_arc = false;
  for (int i = 0; i < k; ++i) {
    const PinTimingCtx& inp = ctx.inputs[i];
    std::array<float, 2> net_d_rf{0.0f, 0.0f};
    float net_d_fo = 0.0f;
    bool first_on_net = true;
    for (int j = 0; j < k; ++j) {
      if (ctx.inputs[j].net_id == inp.net_id) {
        net_d_rf[0] += pin_d_cap_rf[j][0];
        net_d_rf[1] += pin_d_cap_rf[j][1];
        net_d_fo += pin_d_fo[j];
        first_on_net = first_on_net && (j >= i);
      }
    }
    const float net_d_cap = std::max(net_d_rf[0], net_d_rf[1]);
    if (cell != ctx.orig_cell && first_on_net
        && (exceedsCapHeadroomRf(net_d_rf, inp.max_cap_increase_rf)
            || (net_d_fo > kFanoutEpsilon
                && net_d_fo > inp.max_fanout_increase + kFanoutEpsilon))) {
      return false;
    }
    const float scale = net_d_cap >= 0.0f ? 1.0f : kCapReliefDiscount;
    const float d_arr = scale * inp.up_drive_res * net_d_cap;
    const float d_slew = kSlewPerRcFactor * d_arr;
    if (cell != ctx.orig_cell && first_on_net) {
      accumulateSideLoadPenalty(inp.has_side_load,
                                inp.side_slack_margin,
                                ctx.orig_worst_slack,
                                d_arr,
                                crit_side_loss);
    }
    propagateResolvedPinArcs(scene_cell,
                             cand_in_ports[i],
                             out_port,
                             ctx.pvt,
                             shiftedArrival(inp.arrival, d_arr),
                             shiftedSlew(inp.slew, d_slew),
                             ctx.out_load_cap,
                             out_arr,
                             out_slew,
                             any_arc);
  }
  return any_arc;
}

float PlanTimingEvaluator::evaluateSingleCellSlack(
    const GateEvalCtx& ctx,
    const SwappableCellEntry& cand,
    std::array<float, 2>* out_slew_ret) const
{
  sta::LibertyCell* cell = cand.cell;
  const float area_delta = cand.area_m2 - ctx.orig_area_m2;
  if (cell == nullptr
      || (cell != ctx.orig_cell && area_delta > 0.0f
          && area_delta > ctx.area_headroom_m2)) {
    return -kArrivalSentinel;
  }
  sta::LibertyCell* scene_cell = sceneCellOrSelf(cell, ctx.scene, ctx.max_mm);
  sta::LibertyPort* out_port
      = scene_cell->findLibertyPort(ctx.orig_out_port->name());
  if (out_port == nullptr) {
    return -kArrivalSentinel;
  }
  std::array<float, 2> out_arr{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> out_slew{0.0f, 0.0f};
  float crit_side_loss = 0.0f;
  if (!propagateSingleCellCandidateArcs(
          ctx, cell, scene_cell, out_port, out_arr, out_slew, crit_side_loss)) {
    return -kArrivalSentinel;
  }
  if (out_slew_ret != nullptr) {
    *out_slew_ret = out_slew;
  }
  bool has_slew_lim = cand.has_slew_limit;
  float eff_slew_lim = cand.max_out_slew;
  clampRootOutSlew(ctx, eff_slew_lim, has_slew_lim);
  if (cell != ctx.orig_cell
      && (violatesLimits(cand.has_cap_limit,
                         cand.max_out_cap,
                         has_slew_lim,
                         eff_slew_lim,
                         ctx.out_load_cap,
                         out_slew)
          || exceedsRootFanoutLimit(ctx.out_ext_fanout_load,
                                    cand.mode_max_out_fanout,
                                    ctx.orig_cell_entry.mode_max_out_fanout))) {
    return -kArrivalSentinel;
  }
  // The original cell keeps its own output slew, so it is charged nothing.
  const float cone_slack
      = outputConeSlack(ctx,
                        out_arr,
                        cell == ctx.orig_cell ? ctx.orig_out_slew : out_slew,
                        kOutSlewSensitivity);
  return cone_slack < 0.5f * kArrivalSentinel ? (cone_slack - crit_side_loss)
                                              : -kArrivalSentinel;
}

bool PlanTimingEvaluator::checkSupergateChainLimits(
    const GateEvalCtx& sctx,
    const SwappableCellEntry& g1_entry,
    const SwappableCellEntry& g2_entry,
    const float mid_load,
    const std::array<float, 2>& mid_slew,
    const std::array<float, 2>& out_slew) const
{
  bool g1_has_slw = g1_entry.has_slew_limit;
  float g1_max_slw = g1_entry.max_out_slew;
  clampOutSlewWithClock(sctx.clock_slew_limit, g1_max_slw, g1_has_slw);
  bool g2_has_slw = g2_entry.has_slew_limit;
  float g2_max_slw = g2_entry.max_out_slew;
  clampRootOutSlew(sctx, g2_max_slw, g2_has_slw);
  sta::LibertyPort* link_mid2
      = g2_entry.cell->findLibertyPort(sctx.sink_mid_in_port->name());
  const float mid_fo
      = link_mid2 != nullptr ? resizer_.portFanoutLoad(link_mid2) : 0.0f;
  if (g1_entry.max_out_fanout < 0.5f * kArrivalSentinel
      && mid_fo > g1_entry.max_out_fanout + kFanoutEpsilon) {
    return false;
  }
  if (exceedsRootFanoutLimit(sctx.out_ext_fanout_load,
                             g2_entry.mode_max_out_fanout,
                             sctx.sink_cell_entry.mode_max_out_fanout)) {
    return false;
  }
  return !(violatesLimits(g1_entry.has_cap_limit,
                          g1_entry.max_out_cap,
                          g1_has_slw,
                          g1_max_slw,
                          mid_load,
                          mid_slew)
           || violatesLimits(g2_entry.has_cap_limit,
                             g2_entry.max_out_cap,
                             g2_has_slw,
                             g2_max_slw,
                             sctx.out_load_cap,
                             out_slew));
}

bool PlanTimingEvaluator::propagateSupergateChain(
    const GateEvalCtx& sctx,
    const SwappableCellEntry& g1_entry,
    const SwappableCellEntry& g2_entry,
    const std::vector<std::array<float, 2>>& sig_arr,
    const std::vector<std::array<float, 2>>& sig_slw,
    std::array<float, 2>& out_arr,
    std::array<float, 2>& out_slew,
    const bool check_limits) const
{
  sta::LibertyCell* sc1
      = sceneCellOrSelf(g1_entry.cell, sctx.scene, sctx.max_mm);
  sta::LibertyCell* sc2
      = sceneCellOrSelf(g2_entry.cell, sctx.scene, sctx.max_mm);
  sta::LibertyPort* out1 = sc1->findLibertyPort(sctx.orig_out_port->name());
  sta::LibertyPort* mid2 = sc2->findLibertyPort(sctx.sink_mid_in_port->name());
  sta::LibertyPort* out2 = sc2->findLibertyPort(sctx.sink_out_port->name());
  if (out1 == nullptr || mid2 == nullptr || out2 == nullptr) {
    return false;
  }
  const float mid_load = sctx.mid_wire_cap + maxPortCap(mid2, sctx.max_mm);
  std::array<float, 2> mid_arr{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> mid_slew{0.0f, 0.0f};
  bool arc1 = false;
  for (size_t i = 0; i < sctx.g1_in_ports.size(); ++i) {
    const int v = sctx.g1_var_map[i];
    propagatePinArcs(sc1,
                     sctx.g1_in_ports[i],
                     out1,
                     sctx.pvt,
                     sig_arr[v],
                     sig_slw[v],
                     mid_load,
                     mid_arr,
                     mid_slew,
                     arc1);
  }
  if (!arc1) {
    return false;
  }
  const float mid_res = std::max(sctx.local_wire_res,
                                 sctx.super_stretch_m * sctx.wire_res_per_m);
  mid_arr = shiftedArrival(mid_arr, mid_res * mid_load);
  out_arr = {-kArrivalSentinel, -kArrivalSentinel};
  out_slew = {0.0f, 0.0f};
  bool arc2 = false;
  for (size_t i = 0; i < sctx.g2_in_ports.size(); ++i) {
    const int v = sctx.g2_var_map[i];
    const std::array<float, 2>& fa = v < 0 ? mid_arr : sig_arr[v];
    const std::array<float, 2>& fs = v < 0 ? mid_slew : sig_slw[v];
    propagatePinArcs(sc2,
                     sctx.g2_in_ports[i],
                     out2,
                     sctx.pvt,
                     fa,
                     fs,
                     sctx.out_load_cap,
                     out_arr,
                     out_slew,
                     arc2);
  }
  if (!arc2) {
    return false;
  }
  return !check_limits
         || checkSupergateChainLimits(
             sctx, g1_entry, g2_entry, mid_load, mid_slew, out_slew);
}

float PlanTimingEvaluator::evaluateSupergatePairSlack(
    const GateEvalCtx& sctx,
    const SwappableCellEntry& g1_entry,
    const SwappableCellEntry& g2_entry,
    std::array<float, 2>* out_slew_ret) const
{
  sta::LibertyCell* g1_cell = g1_entry.cell;
  sta::LibertyCell* g2_cell = g2_entry.cell;
  const bool is_orig = (g1_cell == sctx.orig_cell && g2_cell == sctx.sink_cell);
  const float area_delta
      = (g1_entry.area_m2 + g2_entry.area_m2) - sctx.orig_area_m2;
  if (g1_cell == nullptr || g2_cell == nullptr
      || (!is_orig && area_delta > 0.0f
          && area_delta > sctx.area_headroom_m2)) {
    return -kArrivalSentinel;
  }
  sta::LibertyCell* sc1 = sceneCellOrSelf(g1_cell, sctx.scene, sctx.max_mm);
  sta::LibertyCell* sc2 = sceneCellOrSelf(g2_cell, sctx.scene, sctx.max_mm);

  const int k = static_cast<int>(sctx.inputs.size());
  std::vector<std::array<float, 2>> ext_cap_rf(k, {0.0f, 0.0f});
  for (size_t i = 0; i < sctx.g1_in_ports.size(); ++i) {
    if (sta::LibertyPort* cp
        = sc1->findLibertyPort(sctx.g1_in_ports[i]->name())) {
      const std::array<float, 2> crf = portCapRf(cp, sctx.max_mm);
      ext_cap_rf[sctx.g1_var_map[i]][0] += crf[0];
      ext_cap_rf[sctx.g1_var_map[i]][1] += crf[1];
    }
  }
  for (size_t i = 0; i < sctx.g2_in_ports.size(); ++i) {
    if (sctx.g2_var_map[i] >= 0) {
      if (sta::LibertyPort* cp
          = sc2->findLibertyPort(sctx.g2_in_ports[i]->name())) {
        const std::array<float, 2> crf = portCapRf(cp, sctx.max_mm);
        ext_cap_rf[sctx.g2_var_map[i]][0] += crf[0];
        ext_cap_rf[sctx.g2_var_map[i]][1] += crf[1];
      }
    }
  }
  std::vector<std::array<float, 2>> sig_arr(k);
  std::vector<std::array<float, 2>> sig_slew(k);
  float crit_loss = 0.0f;
  const bool cap_ok = adjustPlanInputTimings(sctx,
                                             ext_cap_rf,
                                             sig_arr,
                                             sig_slew,
                                             crit_loss,
                                             /*include_super_stretch=*/false);
  if (!is_orig && !cap_ok) {
    return -kArrivalSentinel;
  }
  if (is_orig) {
    crit_loss = 0.0f;
  }

  std::array<float, 2> out_arr{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> out_slew{0.0f, 0.0f};
  if (!propagateSupergateChain(sctx,
                               g1_entry,
                               g2_entry,
                               sig_arr,
                               sig_slew,
                               out_arr,
                               out_slew,
                               !is_orig)) {
    return -kArrivalSentinel;
  }
  if (out_slew_ret != nullptr) {
    *out_slew_ret = out_slew;
  }
  const float cone_slk
      = outputConeSlack(sctx,
                        out_arr,
                        is_orig ? sctx.orig_out_slew : out_slew,
                        kOutSlewSensitivity);
  return cone_slk < 0.5f * kArrivalSentinel ? (cone_slk - crit_loss)
                                            : -kArrivalSentinel;
}

void PlanTimingEvaluator::computeSupergatePinDelays(GateEvalCtx& sctx,
                                                    sta::LibertyCell* g1_cell,
                                                    sta::LibertyCell* g2_cell)
{
  sta::LibertyCell* sc1 = sceneCellOrSelf(g1_cell, sctx.scene, sctx.max_mm);
  sta::LibertyCell* sc2 = sceneCellOrSelf(g2_cell, sctx.scene, sctx.max_mm);
  sta::LibertyPort* mid2 = sc2->findLibertyPort(sctx.sink_mid_in_port->name());
  const float mid_load
      = sctx.mid_wire_cap
        + (mid2 != nullptr ? maxPortCap(mid2, sctx.max_mm) : 0.0f);
  const int k = static_cast<int>(sctx.inputs.size());
  std::vector<float> ext_cap(k, 0.0f);
  for (size_t i = 0; i < sctx.g1_in_ports.size(); ++i) {
    if (sta::LibertyPort* cp
        = sc1->findLibertyPort(sctx.g1_in_ports[i]->name())) {
      ext_cap[sctx.g1_var_map[i]] += maxPortCap(cp, sctx.max_mm);
    }
  }
  for (size_t i = 0; i < sctx.g2_in_ports.size(); ++i) {
    if (sctx.g2_var_map[i] >= 0) {
      if (sta::LibertyPort* cp
          = sc2->findLibertyPort(sctx.g2_in_ports[i]->name())) {
        ext_cap[sctx.g2_var_map[i]] += maxPortCap(cp, sctx.max_mm);
      }
    }
  }
  sctx.best_single_max_pin_delay = 0.0f;
  for (int src_i = 0; src_i < k; ++src_i) {
    PinTimingCtx& inp = sctx.inputs[src_i];
    const float d_arr
        = std::max(0.0f, inp.up_drive_res * (ext_cap[src_i] - inp.orig_cap));
    const std::array<float, 2> zero_arr{0.0f, 0.0f};
    const std::array<float, 2> adj_slew
        = shiftedSlew(inp.slew, kSlewPerRcFactor * d_arr);
    std::array<float, 2> mid_arr{-kArrivalSentinel, -kArrivalSentinel};
    std::array<float, 2> mid_slw{0.0f, 0.0f};
    bool has_m = false;
    for (size_t p = 0; p < sctx.g1_in_ports.size(); ++p) {
      if (sctx.g1_var_map[p] == src_i) {
        propagatePinArcs(sc1,
                         sctx.g1_in_ports[p],
                         sctx.orig_out_port,
                         sctx.pvt,
                         zero_arr,
                         adj_slew,
                         mid_load,
                         mid_arr,
                         mid_slw,
                         has_m);
      }
    }
    if (has_m) {
      const float mid_res = std::max(
          sctx.local_wire_res, sctx.super_stretch_m * sctx.wire_res_per_m);
      mid_arr = shiftedArrival(mid_arr, mid_res * mid_load);
    }
    std::array<float, 2> out_arr{-kArrivalSentinel, -kArrivalSentinel};
    std::array<float, 2> out_slw{0.0f, 0.0f};
    bool has_o = false;
    for (size_t p = 0; p < sctx.g2_in_ports.size(); ++p) {
      if (sctx.g2_var_map[p] < 0 && has_m) {
        propagatePinArcs(sc2,
                         sctx.g2_in_ports[p],
                         sctx.sink_out_port,
                         sctx.pvt,
                         mid_arr,
                         mid_slw,
                         sctx.out_load_cap,
                         out_arr,
                         out_slw,
                         has_o);
      } else if (sctx.g2_var_map[p] == src_i) {
        propagatePinArcs(sc2,
                         sctx.g2_in_ports[p],
                         sctx.sink_out_port,
                         sctx.pvt,
                         zero_arr,
                         adj_slew,
                         sctx.out_load_cap,
                         out_arr,
                         out_slw,
                         has_o);
      }
    }
    inp.best_single_pin_delay
        = has_o ? (d_arr + std::max(out_arr[0], out_arr[1])) : 0.0f;
    sctx.best_single_max_pin_delay
        = std::max(sctx.best_single_max_pin_delay, inp.best_single_pin_delay);
  }
}

bool PlanTimingEvaluator::accumulatePlanLoads(
    const GateEvalCtx& ctx,
    const DecompPlan& plan,
    const size_t scene_idx,
    const float local_wire_cap,
    const float out_load_cap,
    std::vector<std::array<float, 2>>& ext_in_cap_rf,
    std::vector<float>& node_load_cap,
    float* total_area_m2,
    std::vector<float>* ext_in_fanout,
    std::vector<float>* node_load_fanout) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int n = static_cast<int>(plan.nodes.size());
  ext_in_cap_rf.assign(k, {0.0f, 0.0f});
  std::array<int, kMaxInputs> ext_fanout{};
  node_load_cap.assign(n, 0.0f);
  if (total_area_m2 != nullptr) {
    *total_area_m2 = 0.0f;
  }
  if (ext_in_fanout != nullptr) {
    ext_in_fanout->assign(k, 0.0f);
  }
  if (node_load_fanout != nullptr) {
    node_load_fanout->assign(n, 0.0f);
  }
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    const PrimCellEntry& entry
        = catalog_.catalogCells(ctx, node.op)[node.cell_choice];
    const PrimSceneView* sv = resolveEntrySceneView(entry, scene_idx);
    if (sv == nullptr || sv->cell == nullptr || sv->out_port == nullptr) {
      return false;
    }
    if (total_area_m2 != nullptr) {
      *total_area_m2 += entry.area_m2;
    }
    for (int p = 0; p < node.arity; ++p) {
      if (sv->in_ports[p] == nullptr) {
        return false;
      }
      const int src = node.fanins[p];
      if (src < k) {
        const float wcap = ext_fanout[src] > 0 ? local_wire_cap : 0.0f;
        ext_in_cap_rf[src][0] += sv->in_caps_rf[p][0] + wcap;
        ext_in_cap_rf[src][1] += sv->in_caps_rf[p][1] + wcap;
        if (ext_in_fanout != nullptr) {
          (*ext_in_fanout)[src] += entry.in_fanout_loads[p];
        }
        ++ext_fanout[src];
      } else {
        node_load_cap[src - k] += sv->in_caps[p] + local_wire_cap;
        if (node_load_fanout != nullptr) {
          (*node_load_fanout)[src - k] += entry.in_fanout_loads[p];
        }
      }
    }
  }
  if (n > 0) {
    node_load_cap[n - 1] = out_load_cap;
  }
  if (node_load_fanout != nullptr && n > 0) {
    (*node_load_fanout)[n - 1] = ctx.out_ext_fanout_load;
  }
  return true;
}

bool PlanTimingEvaluator::passesPlanFanoutLimits(
    const GateEvalCtx& ctx,
    const DecompPlan& plan,
    const std::vector<float>& ext_in_fanout,
    const std::vector<float>& node_load_fanout) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  for (int i = 0; i < k; ++i) {
    const PinTimingCtx& inp = ctx.inputs[i];
    bool first_on_net = true;
    float net_d_fo = 0.0f;
    for (int j = 0; j < k; ++j) {
      if (ctx.inputs[j].net_id == inp.net_id) {
        net_d_fo += ext_in_fanout[j] - ctx.inputs[j].orig_fanout_load;
        first_on_net = first_on_net && (j >= i);
      }
    }
    if (first_on_net && net_d_fo > kFanoutEpsilon
        && net_d_fo > inp.max_fanout_increase + kFanoutEpsilon) {
      return false;
    }
  }
  const int n = static_cast<int>(plan.nodes.size());
  const std::vector<float>& orig_root_mode_fo
      = ctx.sink_inst != nullptr ? ctx.sink_cell_entry.mode_max_out_fanout
                                 : ctx.orig_cell_entry.mode_max_out_fanout;
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    const PrimCellEntry& entry
        = catalog_.catalogCells(ctx, node.op)[node.cell_choice];
    if (i + 1 < n) {
      if (entry.max_out_fanout < 0.5f * kArrivalSentinel
          && node_load_fanout[i] > entry.max_out_fanout + kFanoutEpsilon) {
        return false;
      }
    } else if (exceedsRootFanoutLimit(node_load_fanout[i],
                                      entry.mode_max_out_fanout,
                                      orig_root_mode_fo)) {
      return false;
    }
  }
  return true;
}

bool PlanTimingEvaluator::adjustPlanInputTimings(
    const GateEvalCtx& ctx,
    const std::vector<std::array<float, 2>>& ext_in_cap_rf,
    std::vector<std::array<float, 2>>& sig_arr,
    std::vector<std::array<float, 2>>& sig_slew,
    float& crit_side_loss,
    const bool include_super_stretch,
    std::vector<std::array<float, 2>>* elec_sig_slew,
    const bool is_cd_sizing) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const float cd_cap_pen = timing_model_.cd_only_cap_penalty;
  float sideload_cap_penalty = 0.0f;
  if (include_super_stretch) {
    sideload_cap_penalty
        = is_cd_sizing ? cd_cap_pen
                       : (timing_model_.final_cap_retention * cd_cap_pen);
  }
  crit_side_loss = 0.0f;
  float sideload_rc_loss = 0.0f;
  std::array<float, kMaxInputs> new_caps{};
  std::array<std::array<float, 2>, kMaxInputs> pin_d_caps_rf{};
  for (int i = 0; i < k; ++i) {
    const PinTimingCtx& inp = ctx.inputs[i];
    const float extra_cap = include_super_stretch ? inp.stretch_wire_cap : 0.0f;
    const float new_r = ext_in_cap_rf[i][0] + extra_cap;
    const float new_f = ext_in_cap_rf[i][1] + extra_cap;
    new_caps[i] = std::max(new_r, new_f);
    pin_d_caps_rf[i] = {new_r - inp.orig_cap_rf[0], new_f - inp.orig_cap_rf[1]};
  }
  for (int i = 0; i < k; ++i) {
    const PinTimingCtx& inp = ctx.inputs[i];
    std::array<float, 2> net_d_rf{0.0f, 0.0f};
    bool first_on_net = true;
    for (int j = 0; j < k; ++j) {
      if (ctx.inputs[j].net_id == inp.net_id) {
        net_d_rf[0] += pin_d_caps_rf[j][0];
        net_d_rf[1] += pin_d_caps_rf[j][1];
        first_on_net = first_on_net && (j >= i);
      }
    }
    const float net_d_cap = std::max(net_d_rf[0], net_d_rf[1]);
    if (first_on_net
        && exceedsCapHeadroomRf(net_d_rf, inp.max_cap_increase_rf)) {
      return false;
    }
    const float extra_res = include_super_stretch ? inp.stretch_wire_res : 0.0f;
    const float scale = net_d_cap >= 0.0f ? 1.0f : kCapReliefDiscount;
    const float d_arr_shared = scale * inp.up_drive_res * net_d_cap;
    const float d_arr = d_arr_shared + extra_res * new_caps[i];
    const float d_slew = kSlewPerRcFactor * d_arr;
    if (first_on_net) {
      accumulateSideLoadPenalty(inp.has_side_load,
                                inp.side_slack_margin,
                                ctx.orig_worst_slack,
                                d_arr_shared,
                                crit_side_loss);
      if (inp.has_side_load && net_d_cap > 0.0f) {
        sideload_rc_loss += inp.up_drive_res * net_d_cap;
      }
    }
    sig_arr[i] = shiftedArrival(inp.arrival, d_arr);
    sig_slew[i] = shiftedSlew(inp.slew, d_slew);
    if (elec_sig_slew != nullptr) {
      const float elec_d_arr
          = scale * inp.elec_up_drive_res * net_d_cap + extra_res * new_caps[i];
      (*elec_sig_slew)[i]
          = shiftedSlew(inp.elec_slew, kSlewPerRcFactor * elec_d_arr);
    }
  }
  if (sideload_cap_penalty > 0.0f && sideload_rc_loss > 0.0f) {
    crit_side_loss += sideload_cap_penalty * sideload_rc_loss;
  }
  return true;
}

float PlanTimingEvaluator::internalHopWireDelay(const GateEvalCtx& ctx,
                                                const float load_cap) const
{
  float hop_via_d = 0.0f;
  if (ctx.is_routed) {
    hop_via_d = timing_model_.post_grt_hop_via_sec * catalog_.fo4TimeScale();
  } else if (ctx.has_propagated_clk) {
    hop_via_d = timing_model_.post_cts_hop_via_sec * catalog_.fo4TimeScale();
  }
  return ctx.local_wire_res * load_cap + hop_via_d;
}

bool PlanTimingEvaluator::propagatePlanNodeStage(
    const int node_idx,
    const DecompPlan& plan,
    const GateEvalCtx& ctx,
    const std::vector<float>& node_load_cap,
    std::vector<bool>& sig_has_fp,
    std::vector<std::array<float, 2>>& sig_arr,
    std::vector<std::array<float, 2>>& sig_slew,
    std::vector<std::array<float, 2>>& elec_sig_slew,
    float& int_arr_acc,
    float& peak_stage_d) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int n = static_cast<int>(plan.nodes.size());
  const DecompNode& node = plan.nodes[node_idx];
  const PrimCellEntry& entry
      = catalog_.catalogCells(ctx, node.op)[node.cell_choice];
  const PrimSceneView* sv = resolveEntrySceneView(entry, ctx.scene_idx);
  if (sv == nullptr || sv->cell == nullptr || sv->out_port == nullptr) {
    return false;
  }

  std::array<float, 2> out_arr{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> out_slew{0.0f, 0.0f};
  std::array<float, 2> elec_out_slew{0.0f, 0.0f};
  float max_fin_arr = -kArrivalSentinel;
  bool any_arc = false;
  bool node_has_fp = false;
  for (int p = 0; p < node.arity; ++p) {
    const int fin = node.fanins[p];
    if (sv->in_ports[p] == nullptr
        || std::max(elec_sig_slew[fin][0], elec_sig_slew[fin][1])
               > sv->in_max_slew[p]) {
      return false;
    }
    node_has_fp = node_has_fp || sig_has_fp[fin];
    const std::array<float, 2>& fa = sig_arr[fin];
    const bool fin_timed
        = fa[0] > -0.5f * kArrivalSentinel || fa[1] > -0.5f * kArrivalSentinel;
    max_fin_arr = std::max({max_fin_arr, fa[0], fa[1]});
    bool pin_had_arc = false;
    propagateResolvedPinArcs(sv->cell,
                             sv->in_ports[p],
                             sv->out_port,
                             ctx.pvt,
                             fa,
                             sig_slew[fin],
                             node_load_cap[node_idx],
                             out_arr,
                             out_slew,
                             pin_had_arc);
    if (fin_timed && !pin_had_arc) {
      return false;
    }
    any_arc = any_arc || pin_had_arc;
    if (ctx.skew_safe) {
      std::array<float, 2> dummy_arr{-kArrivalSentinel, -kArrivalSentinel};
      bool elec_arc = false;
      propagateResolvedPinArcs(sv->cell,
                               sv->in_ports[p],
                               sv->out_port,
                               ctx.pvt,
                               std::array<float, 2>{0.0f, 0.0f},
                               elec_sig_slew[fin],
                               node_load_cap[node_idx],
                               dummy_arr,
                               elec_out_slew,
                               elec_arc);
    }
  }
  if (!ctx.skew_safe) {
    elec_out_slew = out_slew;
  }
  if (node_idx + 1 < n) {
    const float wire_slew
        = internalHopWireSlew(ctx.local_wire_res, node_load_cap[node_idx]);
    addHopWireSlew(wire_slew, out_slew);
    addHopWireSlew(wire_slew, elec_out_slew);
  }
  if (!any_arc
      || !passesNodeElectricalLimits(*sv,
                                     ctx,
                                     node_has_fp,
                                     node_idx + 1 == n,
                                     node_load_cap[node_idx],
                                     elec_out_slew)) {
    return false;
  }
  if (node_idx + 1 < n) {
    const float wire_d = internalHopWireDelay(ctx, node_load_cap[node_idx]);
    out_arr = shiftedArrival(out_arr, wire_d);
    int_arr_acc += std::max(out_arr[0], out_arr[1]);
  }
  if (max_fin_arr > -0.5f * kArrivalSentinel) {
    peak_stage_d = std::max(peak_stage_d,
                            std::max(out_arr[0], out_arr[1]) - max_fin_arr);
  }
  sig_has_fp[k + node_idx] = node_has_fp;
  sig_arr[k + node_idx] = out_arr;
  sig_slew[k + node_idx] = out_slew;
  elec_sig_slew[k + node_idx] = elec_out_slew;
  return true;
}

bool PlanTimingEvaluator::evaluatePlanTiming(const GateEvalCtx& ctx,
                                             const DecompPlan& plan,
                                             const bool is_cd_sizing,
                                             PlanTiming& timing) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int n = static_cast<int>(plan.nodes.size());
  std::vector<std::array<float, 2>> ext_in_cap_rf;
  std::vector<float> node_load_cap;
  std::vector<float> ext_in_fanout;
  std::vector<float> node_load_fanout;
  if (!accumulatePlanLoads(ctx,
                           plan,
                           ctx.scene_idx,
                           ctx.local_wire_cap,
                           ctx.out_load_cap,
                           ext_in_cap_rf,
                           node_load_cap,
                           &timing.area_m2,
                           &ext_in_fanout,
                           &node_load_fanout)
      || !passesPlanFanoutLimits(ctx, plan, ext_in_fanout, node_load_fanout)) {
    return false;
  }

  std::vector<std::array<float, 2>> sig_arr(k + n);
  std::vector<std::array<float, 2>> sig_slew(k + n);
  std::vector<std::array<float, 2>> elec_sig_slew(k + n);
  if (!adjustPlanInputTimings(ctx,
                              ext_in_cap_rf,
                              sig_arr,
                              sig_slew,
                              timing.side_loss,
                              /*include_super_stretch=*/true,
                              &elec_sig_slew,
                              is_cd_sizing)) {
    return false;
  }

  std::vector<bool> sig_has_fp(k + n, false);
  for (int i = 0; i < k; ++i) {
    sig_has_fp[i] = ctx.inputs[i].is_false_path;
  }
  timing.internal_arr_sum = 0.0f;
  timing.max_stage_delay = 0.0f;
  for (int i = 0; i < n; ++i) {
    if (!propagatePlanNodeStage(i,
                                plan,
                                ctx,
                                node_load_cap,
                                sig_has_fp,
                                sig_arr,
                                sig_slew,
                                elec_sig_slew,
                                timing.internal_arr_sum,
                                timing.max_stage_delay)) {
      return false;
    }
  }

  timing.own_cone_slack
      = outputConeSlack(ctx,
                        sig_arr[k + n - 1],
                        sig_slew[k + n - 1],
                        timing_model_.out_slew_deg_sensitivity);
  if (timing.own_cone_slack >= 0.5f * kArrivalSentinel) {
    return false;
  }
  timing.worst_slack = timing.own_cone_slack - timing.side_loss;
  return true;
}

bool PlanTimingEvaluator::passesNodeSceneCapLimits(
    const GateEvalCtx& ctx,
    const PrimCellEntry& entry,
    const float primary_load_cap,
    const std::vector<float>& sec_load_caps) const
{
  const PrimSceneView* sv = resolveEntrySceneView(entry, ctx.scene_idx);
  if (sv == nullptr
      || (sv->has_cap_limit && primary_load_cap > sv->max_out_cap)) {
    return false;
  }
  for (size_t s = 0; s < ctx.other_scenes.size(); ++s) {
    const PrimSceneView* ssv
        = resolveEntrySceneView(entry, ctx.other_scenes[s].scene_idx);
    if (ssv == nullptr
        || (ssv->has_cap_limit && sec_load_caps[s] > ssv->max_out_cap)) {
      return false;
    }
  }
  return true;
}

bool PlanTimingEvaluator::adjustSecondarySceneInputSlews(
    const GateEvalCtx& ctx,
    const SceneElecCtx& sec,
    const std::vector<std::array<float, 2>>& ext_in_cap_rf,
    std::vector<std::array<float, 2>>& sig_slew,
    std::vector<bool>& sig_has_fp) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  for (int i = 0; i < k; ++i) {
    const float new_cap = std::max(ext_in_cap_rf[i][0], ext_in_cap_rf[i][1])
                          + sec.inputs[i].stretch_wire_cap;
    std::array<float, 2> net_d_rf{0.0f, 0.0f};
    bool first_on_net = true;
    for (int j = 0; j < k; ++j) {
      if (ctx.inputs[j].net_id == ctx.inputs[i].net_id) {
        net_d_rf[0] += (ext_in_cap_rf[j][0] + sec.inputs[j].stretch_wire_cap)
                       - sec.inputs[j].orig_cap_rf[0];
        net_d_rf[1] += (ext_in_cap_rf[j][1] + sec.inputs[j].stretch_wire_cap)
                       - sec.inputs[j].orig_cap_rf[1];
        first_on_net = first_on_net && (j >= i);
      }
    }
    const float net_d_cap = std::max(net_d_rf[0], net_d_rf[1]);
    if (first_on_net
        && exceedsCapHeadroomRf(net_d_rf, sec.inputs[i].max_cap_increase_rf)) {
      return false;
    }
    const float scale = net_d_cap >= 0.0f ? 1.0f : kCapReliefDiscount;
    const float d_arr = scale * sec.inputs[i].up_drive_res * net_d_cap
                        + sec.inputs[i].stretch_wire_res * new_cap;
    sig_slew[i] = shiftedSlew(sec.inputs[i].slew, kSlewPerRcFactor * d_arr);
    sig_has_fp[i] = sec.inputs[i].is_false_path;
  }
  return true;
}

bool PlanTimingEvaluator::passesSecondarySceneLimits(
    const GateEvalCtx& ctx,
    const DecompPlan& plan) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int n = static_cast<int>(plan.nodes.size());
  const std::array<float, 2> zero_arr{0.0f, 0.0f};
  for (const SceneElecCtx& sec : ctx.other_scenes) {
    std::vector<std::array<float, 2>> ext_in_cap_rf;
    std::vector<float> node_load_cap;
    if (!accumulatePlanLoads(ctx,
                             plan,
                             sec.scene_idx,
                             sec.local_wire_cap,
                             sec.out_load_cap,
                             ext_in_cap_rf,
                             node_load_cap)) {
      return false;
    }

    std::vector<std::array<float, 2>> sig_slew(k + n);
    std::vector<bool> sig_has_fp(k + n, false);
    if (!adjustSecondarySceneInputSlews(
            ctx, sec, ext_in_cap_rf, sig_slew, sig_has_fp)) {
      return false;
    }

    for (int i = 0; i < n; ++i) {
      const DecompNode& node = plan.nodes[i];
      const PrimCellEntry& entry
          = catalog_.catalogCells(ctx, node.op)[node.cell_choice];
      const PrimSceneView* sv = resolveEntrySceneView(entry, sec.scene_idx);
      if (sv == nullptr || sv->cell == nullptr || sv->out_port == nullptr) {
        return false;
      }
      std::array<float, 2> out_arr{-kArrivalSentinel, -kArrivalSentinel};
      std::array<float, 2> out_slew{0.0f, 0.0f};
      bool node_has_fp = false;
      for (int p = 0; p < node.arity; ++p) {
        const int fin = node.fanins[p];
        if (sv->in_ports[p] == nullptr
            || std::max(sig_slew[fin][0], sig_slew[fin][1])
                   > sv->in_max_slew[p]) {
          return false;
        }
        node_has_fp = node_has_fp || sig_has_fp[fin];
        bool pin_had_arc = false;
        propagateResolvedPinArcs(sv->cell,
                                 sv->in_ports[p],
                                 sv->out_port,
                                 sec.pvt,
                                 zero_arr,
                                 sig_slew[fin],
                                 node_load_cap[i],
                                 out_arr,
                                 out_slew,
                                 pin_had_arc);
        if (!pin_had_arc) {
          return false;
        }
      }
      if (i + 1 < n) {
        const float wire_slew
            = internalHopWireSlew(sec.local_wire_res, node_load_cap[i]);
        addHopWireSlew(wire_slew, out_slew);
      }
      if (!passesNodeElectricalLimits(
              *sv, sec, node_has_fp, i + 1 == n, node_load_cap[i], out_slew)) {
        return false;
      }
      sig_has_fp[k + i] = node_has_fp;
      sig_slew[k + i] = out_slew;
    }
  }
  return true;
}

void PlanTimingEvaluator::propagateSinglePinThroughPlan(
    const GateEvalCtx& ctx,
    const DecompPlan& plan,
    const std::vector<float>& node_load_cap,
    const int src_i,
    const std::array<float, 2>& start_arr,
    const std::array<float, 2>& start_slew,
    std::array<float, 2>& out_arr,
    std::array<float, 2>& out_slew) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int n = static_cast<int>(plan.nodes.size());
  std::vector<std::array<float, 2>> sig_arr(
      k + n, std::array<float, 2>{-kArrivalSentinel, -kArrivalSentinel});
  std::vector<std::array<float, 2>> sig_slew(k + n,
                                             std::array<float, 2>{0.0f, 0.0f});
  sig_arr[src_i] = start_arr;
  sig_slew[src_i] = start_slew;
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    const PrimCellEntry& entry
        = catalog_.catalogCells(ctx, node.op)[node.cell_choice];
    const PrimSceneView* sv = resolveEntrySceneView(entry, ctx.scene_idx);
    std::array<float, 2> cur_arr{-kArrivalSentinel, -kArrivalSentinel};
    std::array<float, 2> cur_slew{0.0f, 0.0f};
    bool any_arc = false;
    for (int p = 0; sv != nullptr && p < node.arity; ++p) {
      const int fin = node.fanins[p];
      if (sig_arr[fin][0] > -0.5f * kArrivalSentinel
          || sig_arr[fin][1] > -0.5f * kArrivalSentinel) {
        propagateResolvedPinArcs(sv->cell,
                                 sv->in_ports[p],
                                 sv->out_port,
                                 ctx.pvt,
                                 sig_arr[fin],
                                 sig_slew[fin],
                                 node_load_cap[i],
                                 cur_arr,
                                 cur_slew,
                                 any_arc);
      }
    }
    if (any_arc && i + 1 < n) {
      const float wire_d = internalHopWireDelay(ctx, node_load_cap[i]);
      const float wire_slew
          = internalHopWireSlew(ctx.local_wire_res, node_load_cap[i]);
      cur_arr = shiftedArrival(cur_arr, wire_d);
      addHopWireSlew(wire_slew, cur_slew);
    }
    sig_arr[k + i] = cur_arr;
    sig_slew[k + i] = cur_slew;
  }
  out_arr = sig_arr[k + n - 1];
  out_slew = sig_slew[k + n - 1];
}

float PlanTimingEvaluator::computeRealPinOutArrival(
    const GateEvalCtx& ctx,
    const DecompPlan& plan,
    const std::vector<float>& node_load_cap,
    const int src_i,
    const float new_cap,
    const float d_cap,
    const float pure_pin_delay) const
{
  const PinTimingCtx& inp = ctx.inputs[src_i];
  const float req_max = maxTimedOutReq(ctx.out_req, ctx.out_req_valid);
  const float pos_d_arr = std::max(0.0f, inp.up_drive_res * d_cap)
                          + inp.stretch_wire_res * new_cap;
  // Propagate exact rise/fall arrivals through unate/binate plan arcs so
  // asymmetric input rise/fall skew is never cross-added or double-counted.
  const float scale = d_cap >= 0.0f ? 1.0f : kCapReliefDiscount;
  const float real_d_arr
      = scale * inp.up_drive_res * d_cap + inp.stretch_wire_res * new_cap;
  std::array<float, 2> real_out{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> real_slew{0.0f, 0.0f};
  propagateSinglePinThroughPlan(
      ctx,
      plan,
      node_load_cap,
      src_i,
      shiftedArrival(inp.arrival, real_d_arr),
      shiftedSlew(inp.slew, kSlewPerRcFactor * real_d_arr),
      real_out,
      real_slew);
  const float pin_slk = outputConeSlack(
      ctx, real_out, real_slew, timing_model_.out_slew_deg_sensitivity);
  return (pin_slk < 0.5f * kArrivalSentinel)
             ? (req_max - pin_slk)
             : (std::max(inp.arrival[0], inp.arrival[1]) + pos_d_arr
                + pure_pin_delay);
}

bool PlanTimingEvaluator::checkPlanPinDelays(const GateEvalCtx& ctx,
                                             const DecompPlan& plan) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<std::array<float, 2>> ext_in_cap_rf;
  std::vector<float> node_load_cap;
  if (!accumulatePlanLoads(ctx,
                           plan,
                           ctx.scene_idx,
                           ctx.local_wire_cap,
                           ctx.out_load_cap,
                           ext_in_cap_rf,
                           node_load_cap)) {
    return false;
  }

  const float req_max = maxTimedOutReq(ctx.out_req, ctx.out_req_valid);
  std::vector<float> pure_pin_delays(k, 0.0f);
  std::vector<float> pin_out_arr(k, 0.0f);
  float max_out_arr = -kArrivalSentinel;
  const float best_single_out_arr
      = ctx.skew_safe ? -kArrivalSentinel
                      : (req_max - ctx.best_single_cell_slack);
  for (int src_i = 0; src_i < k; ++src_i) {
    const PinTimingCtx& inp = ctx.inputs[src_i];
    const float new_r = ext_in_cap_rf[src_i][0] + inp.stretch_wire_cap;
    const float new_f = ext_in_cap_rf[src_i][1] + inp.stretch_wire_cap;
    const float new_cap = std::max(new_r, new_f);
    const float d_cap
        = std::max(new_r - inp.orig_cap_rf[0], new_f - inp.orig_cap_rf[1]);
    const float pos_d_arr = std::max(0.0f, inp.up_drive_res * d_cap)
                            + inp.stretch_wire_res * new_cap;
    std::array<float, 2> zero_out{-kArrivalSentinel, -kArrivalSentinel};
    std::array<float, 2> zero_out_slew{0.0f, 0.0f};
    propagateSinglePinThroughPlan(
        ctx,
        plan,
        node_load_cap,
        src_i,
        std::array<float, 2>{0.0f, 0.0f},
        shiftedSlew(inp.slew, kSlewPerRcFactor * pos_d_arr),
        zero_out,
        zero_out_slew);
    pure_pin_delays[src_i] = std::max(zero_out[0], zero_out[1]);
    if (pure_pin_delays[src_i] <= -0.5f * kArrivalSentinel) {
      return false;
    }

    if (ctx.skew_safe) {
      const float raw_in_arr = std::max(inp.arrival[0], inp.arrival[1]);
      pin_out_arr[src_i] = raw_in_arr + pos_d_arr + pure_pin_delays[src_i];
    } else {
      pin_out_arr[src_i] = computeRealPinOutArrival(ctx,
                                                    plan,
                                                    node_load_cap,
                                                    src_i,
                                                    new_cap,
                                                    d_cap,
                                                    pure_pin_delays[src_i]);
    }
    if (!inp.is_false_path) {
      max_out_arr = std::max(max_out_arr, pin_out_arr[src_i]);
    }
  }

  for (int src_i = 0; src_i < k; ++src_i) {
    if (ctx.inputs[src_i].is_false_path) {
      continue;
    }
    const int cmos_stages = planPinCmosStages(plan, k, src_i);
    if (!isPinDelayWithinBudget(ctx,
                                cmos_stages,
                                pure_pin_delays[src_i],
                                ctx.inputs[src_i].best_single_pin_delay,
                                pin_out_arr[src_i],
                                max_out_arr,
                                best_single_out_arr)) {
      return false;
    }
  }
  return true;
}

bool PlanTimingEvaluator::isPinDelayWithinBudget(
    const GateEvalCtx& ctx,
    const int cmos_stages,
    const float pure_pin_delay,
    const float single_pin_delay,
    const float pin_out_arr,
    const float max_out_arr,
    const float best_single_out_arr) const
{
  // Technology-relative pin-delay unit tau (floored at 4 ps for ultra-fast
  // FinFET corners) scales all stage and skew-reserve guards across PDKs.
  const float tau = std::max(ctx.best_single_max_pin_delay, 4.0e-12f);
  if (!ctx.has_propagated_clk) {
    if (ctx.skew_safe) {
      return (cmos_stages <= 2 || pure_pin_delay <= 0.82f * tau)
             && pure_pin_delay <= tau + 0.8e-12f;
    }
    return pin_out_arr <= max_out_arr - 2.0e-12f
           || pure_pin_delay <= std::max(1.35f * tau, 12.0e-12f);
  }
  if (ctx.skew_safe) {
    if (pin_out_arr >= max_out_arr - 0.10f * tau) {
      return (cmos_stages <= 2 || pure_pin_delay <= 0.90f * tau)
             && pure_pin_delay <= 1.08f * tau;
    }
    if (pin_out_arr >= max_out_arr - 0.50f * tau) {
      return cmos_stages <= 3 && pure_pin_delay <= 1.15f * tau;
    }
    return pure_pin_delay <= std::max(1.50f * tau, 16.5e-12f);
  }

  // Under propagated clocks with exact polarity arrivals, allow early pins to
  // use up to 75% of their surplus arrival margin beyond a 0.25*tau CTS/CCD
  // skew reserve while keeping critical/near-critical pins near tau.
  const float cushion = max_out_arr - pin_out_arr;
  const float gain_vs_single = best_single_out_arr - pin_out_arr;
  if (cushion >= 0.15f * tau && gain_vs_single >= 0.30f * tau) {
    const float extra_budget
        = std::min(1.60f * tau, 0.75f * (gain_vs_single - 0.25f * tau));
    return cmos_stages <= 4
           && pure_pin_delay <= tau + std::max(0.15f * tau, extra_budget);
  }
  if (cushion < 0.12f * tau) {
    return cmos_stages <= 3
           && pure_pin_delay
                  <= std::min(1.12f * tau, single_pin_delay + 0.40f * tau);
  }
  return cmos_stages <= 3
         && pure_pin_delay
                <= std::min(1.20f * tau, single_pin_delay + 0.45f * tau);
}

bool PlanTimingEvaluator::initPlanNodeChoices(const GateEvalCtx& ctx,
                                              const bool pre_cts_safe,
                                              const float ref_in_cap,
                                              DecompPlan& plan) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int n = static_cast<int>(plan.nodes.size());
  const size_t num_sec = ctx.other_scenes.size();
  const bool one_node_single = (n == 1 && ctx.sink_inst == nullptr);
  std::vector<float> pri_loads(n, 0.0f);
  std::vector<std::vector<float>> sec_loads(n,
                                            std::vector<float>(num_sec, 0.0f));
  pri_loads[n - 1] = ctx.out_load_cap;
  for (size_t s = 0; s < num_sec; ++s) {
    sec_loads[n - 1][s] = ctx.other_scenes[s].out_load_cap;
  }

  for (int i = n - 1; i >= 0; --i) {
    const DecompNode& node = plan.nodes[i];
    const std::vector<PrimCellEntry>& entries
        = catalog_.catalogCells(ctx, node.op);
    const int min_idx = PrimitiveCatalog::minAreaEntryIndex(entries);
    if (min_idx < 0) {
      return false;
    }
    const float area_lim = nodePreCtsAreaLimit(
        entries[min_idx].area_m2, ctx.orig_area_m2, i + 1 == n);
    const float target_cap
        = (i + 1 == n) ? std::max(ref_in_cap, 0.25f * ctx.out_load_cap)
                       : std::max(1.10f * ref_in_cap, 0.15f * ctx.out_load_cap);
    int best_c = -1;
    int min_cap_legal_c = -1;
    int min_area_c = -1;
    float best_diff = kArrivalSentinel;
    for (int c = 0; std::cmp_less(c, entries.size()); ++c) {
      if (entries[c].cell == nullptr
          || (one_node_single && !ctx.isLegalOneNodeCell(entries[c].cell))) {
        continue;
      }
      if (min_area_c < 0 || entries[c].area_m2 < entries[min_area_c].area_m2) {
        min_area_c = c;
      }
      if (!passesNodeSceneCapLimits(
              ctx, entries[c], pri_loads[i], sec_loads[i])) {
        continue;
      }
      if (min_cap_legal_c < 0
          || entries[c].area_m2 < entries[min_cap_legal_c].area_m2) {
        min_cap_legal_c = c;
      }
      if (pre_cts_safe && c != min_idx && entries[c].area_m2 > area_lim) {
        continue;
      }
      const float diff = std::abs(entries[c].max_in_cap - target_cap);
      if (diff < best_diff) {
        best_diff = diff;
        best_c = c;
      }
    }
    if (best_c < 0) {
      best_c = min_cap_legal_c >= 0 ? min_cap_legal_c : min_area_c;
    }
    if (best_c < 0) {
      return false;
    }
    plan.nodes[i].cell_choice = best_c;
    const PrimSceneView* sv
        = resolveEntrySceneView(entries[best_c], ctx.scene_idx);
    for (int p = 0; sv != nullptr && p < node.arity; ++p) {
      if (node.fanins[p] >= k) {
        pri_loads[node.fanins[p] - k] += sv->in_caps[p] + ctx.local_wire_cap;
      }
    }
    for (size_t s = 0; s < num_sec; ++s) {
      const PrimSceneView* ssv = resolveEntrySceneView(
          entries[best_c], ctx.other_scenes[s].scene_idx);
      for (int p = 0; ssv != nullptr && p < node.arity; ++p) {
        if (node.fanins[p] >= k) {
          sec_loads[node.fanins[p] - k][s]
              += ssv->in_caps[p] + ctx.other_scenes[s].local_wire_cap;
        }
      }
    }
  }
  return true;
}

float PlanTimingEvaluator::requiredPlanSlackGain(const GateEvalCtx& ctx,
                                                 const int n) const
{
  // Minimum modeled slack gain over the best single-cell/pair sizing baseline
  // increases with replacement node count and routing maturity (0.65-2.20 ps
  // FinFET baseline, scaled by catalog_.fo4TimeScale() on slower bulk-CMOS
  // nodes) to absorb unmodeled placement and routing perturbation.
  float base_gain = 0.0f;
  if (ctx.is_routed) {
    if (n == 1 && ctx.sink_inst == nullptr) {
      base_gain = 0.90e-12f * timing_model_.one_node_req_gain_scale;
    } else if (n >= 4 && ctx.sink_inst == nullptr) {
      base_gain = 2.20e-12f;
    } else {
      base_gain = (n >= 3) ? 1.75e-12f : 1.35e-12f;
    }
  } else if (ctx.has_propagated_clk) {
    if (n == 1 && ctx.sink_inst == nullptr) {
      base_gain = 0.75e-12f * timing_model_.one_node_req_gain_scale;
    } else if (n >= 4 && ctx.sink_inst == nullptr) {
      base_gain = 2.20e-12f;
    } else {
      base_gain = ctx.sink_inst != nullptr ? 1.20e-12f : 1.05e-12f;
    }
  } else {
    if (n == 1 && ctx.sink_inst == nullptr) {
      base_gain = 0.75e-12f * timing_model_.one_node_req_gain_scale;
    } else if (ctx.sink_inst != nullptr) {
      base_gain = 1.05e-12f;
    } else {
      base_gain = ctx.skew_safe ? 0.80e-12f : 0.65e-12f;
    }
  }
  return base_gain * catalog_.fo4TimeScale();
}

bool PlanTimingEvaluator::sizeAndScorePlan(const GateEvalCtx& ctx,
                                           const float min_gain,
                                           DecompPlan& plan,
                                           const bool allow_tail_own_gain) const
{
  const int n = static_cast<int>(plan.nodes.size());
  if ((ctx.is_routed && n > 4)
      || (ctx.has_propagated_clk && !ctx.skew_safe && n > 4)) {
    return false;
  }
  const bool pre_cts_safe = ctx.skew_safe && !ctx.has_propagated_clk;
  const bool one_node_single = (n == 1 && ctx.sink_inst == nullptr);
  float ref_in_cap = pre_cts_safe ? 0.45e-15f : 1.0e-15f;
  for (const PinTimingCtx& inp : ctx.inputs) {
    ref_in_cap = std::max(ref_in_cap, inp.orig_cap);
  }
  if (!initPlanNodeChoices(ctx, pre_cts_safe, ref_in_cap, plan)) {
    return false;
  }

  const float norm_orig_area = std::max(1.0e-15f, ctx.orig_area_m2);
  const float area_w
      = (pre_cts_safe ? 2.2e-12f : 0.45e-12f) * catalog_.fo4TimeScale();
  const float slow_stage_ref = 6.0e-12f * catalog_.fo4TimeScale();
  // Coordinate descent over the node cells. Once n visits in a row keep every
  // choice, later visits would only repeat the same evaluations.
  int settled_visits = 0;
  const int max_visits = (pre_cts_safe ? 2 : 3) * n;
  for (int visit = 0; visit < max_visits && settled_visits < n; ++visit) {
    const int i = n - 1 - visit % n;
    const std::vector<PrimCellEntry>& entries
        = catalog_.catalogCells(ctx, plan.nodes[i].op);
    const int min_idx = PrimitiveCatalog::minAreaEntryIndex(entries);
    const float area_lim = nodePreCtsAreaLimit(
        entries[min_idx].area_m2, ctx.orig_area_m2, i + 1 == n);
    const float cap_lim
        = (i + 1 == n) ? std::max(2.2f * ref_in_cap, 0.35f * ctx.out_load_cap)
                       : (1.8f * ref_in_cap);
    const int init_choice = plan.nodes[i].cell_choice;
    int win_choice = init_choice;
    float win_obj = -kArrivalSentinel;
    for (int c = 0; std::cmp_less(c, entries.size()); ++c) {
      if (entries[c].cell == nullptr
          || (one_node_single && !ctx.isLegalOneNodeCell(entries[c].cell))
          || (pre_cts_safe && c != min_idx && c != init_choice
              && (entries[c].area_m2 > area_lim
                  || entries[c].max_in_cap > cap_lim))) {
        continue;
      }
      plan.nodes[i].cell_choice = c;
      PlanTiming timing;
      if (!evaluatePlanTiming(ctx, plan, /*is_cd_sizing=*/true, timing)) {
        continue;
      }
      // Penalize stages slower than an empirical 6 ps high-speed stage
      // reference and internal arrival/area growth so coordinate descent
      // favors balanced DAGs.
      const float slow_stage_pen
          = 0.25f * std::max(0.0f, timing.max_stage_delay - slow_stage_ref);
      const float obj = timing.worst_slack - 0.04f * timing.internal_arr_sum
                        - slow_stage_pen
                        - area_w * (timing.area_m2 / norm_orig_area);
      // Each secondary scene costs about another evaluation, so check them only
      // for a cell that would win.
      if (obj > win_obj && passesSecondarySceneLimits(ctx, plan)) {
        win_obj = obj;
        win_choice = c;
      }
    }
    plan.nodes[i].cell_choice = win_choice;
    // A changed node is itself settled: revisiting it now would keep the new
    // choice.
    settled_visits = win_choice == init_choice ? settled_visits + 1 : 1;
  }

  PlanTiming final_timing;
  if (!evaluatePlanTiming(ctx, plan, /*is_cd_sizing=*/false, final_timing)
      || !passesSecondarySceneLimits(ctx, plan)) {
    return false;
  }
  for (DecompNode& node : plan.nodes) {
    const PrimCellEntry& chosen
        = catalog_.catalogCells(ctx, node.op)[node.cell_choice];
    node.cell = chosen.cell;
    node.out_port = chosen.out_port;
    node.in_ports = chosen.in_ports;
  }
  plan.slack_gain = final_timing.worst_slack - ctx.best_single_cell_slack;
  plan.raw_gain = final_timing.worst_slack - ctx.orig_worst_slack;
  plan.own_slack_gain
      = final_timing.own_cone_slack - ctx.best_single_cell_slack;
  plan.own_raw_gain = final_timing.own_cone_slack - ctx.orig_worst_slack;
  plan.side_loss = final_timing.side_loss;
  plan.area_delta = final_timing.area_m2 - ctx.orig_area_m2;
  const float min_slack_gain = requiredPlanSlackGain(ctx, n);
  const bool meets_gain
      = (plan.raw_gain >= min_gain && plan.slack_gain >= min_slack_gain);
  const bool meets_tail_gain = allow_tail_own_gain
                               && plan.own_raw_gain >= min_gain
                               && plan.own_slack_gain >= min_slack_gain;
  if (!meets_gain && !meets_tail_gain) {
    return false;
  }
  if (plan.area_delta > 0.0f && plan.area_delta > ctx.area_headroom_m2) {
    return false;
  }
  if (n > 1 && ctx.local_padded_headroom_m2 < 1.0e29f) {
    float plan_pad_area_m2 = 0.0f;
    dpl::Opendp* opendp = resizer_.opendp();
    sta::dbNetwork* db_network = resizer_.dbNetwork();
    const double dbu_to_m = resizer_.dbuToMeters(1);
    const double dbu2_to_m2 = dbu_to_m * dbu_to_m;
    // The catalog keeps only cells with an OpenDB master.
    for (const DecompNode& node : plan.nodes) {
      odb::dbMaster* master = db_network->staToDb(node.cell);
      plan_pad_area_m2 += static_cast<float>(
          padded_density_grid_.paddingOnlyAreaDbu2(opendp, master)
          * dbu2_to_m2);
    }
    const float padded_area_delta
        = plan.area_delta + plan_pad_area_m2 - ctx.orig_pad_area_m2;
    if (padded_area_delta > 0.0f
        && padded_area_delta > ctx.local_padded_headroom_m2) {
      return false;
    }
  }
  // The per-pin propagation is the costliest check, so it runs last.
  if (!checkPlanPinDelays(ctx, plan)) {
    return false;
  }
  plan.side_loss_rejected = !meets_gain;
  return true;
}

void PlanTimingEvaluator::evaluateBaselineSingleCell(GateEvalCtx& ctx) const
{
  ctx.orig_worst_slack
      = evaluateSingleCellSlack(ctx, ctx.orig_cell_entry, &ctx.orig_out_slew);
  if (ctx.orig_worst_slack <= -kArrivalSentinel * 0.5f) {
    return;
  }
  sta::LibertyCell* best_cell = ctx.orig_cell;
  ctx.best_single_cell_slack = ctx.orig_worst_slack;
  for (const SwappableCellEntry& cand : ctx.swappable_cells) {
    const float slk = evaluateSingleCellSlack(ctx, cand);
    if (slk > ctx.best_single_cell_slack) {
      ctx.best_single_cell_slack = slk;
      best_cell = cand.cell;
    }
  }
  computeSingleCellPinDelays(ctx, best_cell);
}

void PlanTimingEvaluator::evaluateBaselineSupergate(GateEvalCtx& ctx) const
{
  ctx.orig_worst_slack = evaluateSupergatePairSlack(
      ctx, ctx.orig_cell_entry, ctx.sink_cell_entry, &ctx.orig_out_slew);
  if (ctx.orig_worst_slack <= -kArrivalSentinel * 0.5f) {
    return;
  }
  sta::LibertyCell* best_g1 = ctx.orig_cell;
  sta::LibertyCell* best_g2 = ctx.sink_cell;
  ctx.best_single_cell_slack = ctx.orig_worst_slack;
  // The best victim-only resize, also tried with each sink resize below.
  const SwappableCellEntry* ref_g1 = &ctx.orig_cell_entry;

  // The entries stay in ctx, whose cell lists do not change here.
  using ScoredCand = std::pair<float, const SwappableCellEntry*>;
  std::vector<ScoredCand> g1_ranked;
  g1_ranked.reserve(ctx.swappable_cells.size());
  for (const SwappableCellEntry& c1 : ctx.swappable_cells) {
    const float slk = evaluateSupergatePairSlack(ctx, c1, ctx.sink_cell_entry);
    g1_ranked.emplace_back(slk, &c1);
    if (slk > ctx.best_single_cell_slack) {
      ctx.best_single_cell_slack = slk;
      ref_g1 = &c1;
      best_g1 = c1.cell;
    }
  }
  std::vector<ScoredCand> g2_ranked;
  g2_ranked.reserve(ctx.sink_swappable_cells.size());
  for (const SwappableCellEntry& c2 : ctx.sink_swappable_cells) {
    float slk = evaluateSupergatePairSlack(ctx, ctx.orig_cell_entry, c2);
    if (slk > ctx.best_single_cell_slack) {
      ctx.best_single_cell_slack = slk;
      best_g1 = ctx.orig_cell;
      best_g2 = c2.cell;
    }
    if (ref_g1->cell != ctx.orig_cell) {
      const float ref_slk = evaluateSupergatePairSlack(ctx, *ref_g1, c2);
      if (ref_slk > ctx.best_single_cell_slack) {
        ctx.best_single_cell_slack = ref_slk;
        best_g1 = ref_g1->cell;
        best_g2 = c2.cell;
      }
      slk = std::max(slk, ref_slk);
    }
    g2_ranked.emplace_back(slk, &c2);
  }

  constexpr size_t kMaxTopPairSwappables = 6U;
  auto cmp_cand = [](const ScoredCand& a, const ScoredCand& b) {
    return a.first != b.first ? (a.first > b.first)
                              : (a.second->cell->id() < b.second->cell->id());
  };
  std::ranges::sort(g1_ranked, cmp_cand);
  std::ranges::sort(g2_ranked, cmp_cand);
  const size_t n1 = std::min(kMaxTopPairSwappables, g1_ranked.size());
  const size_t n2 = std::min(kMaxTopPairSwappables, g2_ranked.size());
  for (size_t i = 0; i < n1; ++i) {
    for (size_t j = 0; j < n2; ++j) {
      const float slk = evaluateSupergatePairSlack(
          ctx, *g1_ranked[i].second, *g2_ranked[j].second);
      if (slk > ctx.best_single_cell_slack) {
        ctx.best_single_cell_slack = slk;
        best_g1 = g1_ranked[i].second->cell;
        best_g2 = g2_ranked[j].second->cell;
      }
    }
  }
  computeSupergatePinDelays(ctx, best_g1, best_g2);
}

bool PlanTimingEvaluator::evaluateBaseline(GateEvalCtx& ctx) const
{
  if (ctx.sink_inst == nullptr) {
    evaluateBaselineSingleCell(ctx);
  } else {
    evaluateBaselineSupergate(ctx);
  }
  return ctx.orig_worst_slack > -kArrivalSentinel * 0.5f;
}

DecompPlan PlanTimingEvaluator::selectBestPlan(
    const GateEvalCtx& ctx,
    std::vector<DecompPlan>& candidates,
    const float min_gain,
    const bool allow_tail_own_gain) const
{
  DecompPlan best_plan;

  // Score = slack gain - area_pen_w * relative area growth - node_pen_w *
  // nodes over the minimum (2, or 3 for a supergate). Larger weights trade
  // slack for smaller plans. Pre-CTS skew-safe passes weight both the most;
  // the node weight then falls from routed to propagated-clock to other
  // passes.
  const bool pre_cts_skew = ctx.skew_safe && !ctx.has_propagated_clk;
  const float norm_orig_area = std::max(1.0e-15f, ctx.orig_area_m2);
  const float area_pen_w
      = (pre_cts_skew ? 1.15e-12f : 0.35e-12f) * catalog_.fo4TimeScale();
  float node_pen_w = 0.20e-12f;
  if (pre_cts_skew) {
    node_pen_w = 1.25e-12f;
  } else if (ctx.is_routed) {
    node_pen_w = 0.65e-12f;
  } else if (ctx.has_propagated_clk) {
    node_pen_w = 0.45e-12f;
  }
  node_pen_w *= catalog_.fo4TimeScale();
  const int base_nodes = ctx.sink_inst != nullptr ? 3 : 2;
  float best_score = -kArrivalSentinel;
  DecompPlan best_own_plan;
  float best_own_score = -kArrivalSentinel;
  for (DecompPlan& cand : candidates) {
    if (!sizeAndScorePlan(ctx, min_gain, cand, allow_tail_own_gain)) {
      continue;
    }
    const float rel_area_delta
        = std::max(0.0f, cand.area_delta) / norm_orig_area;
    const float extra_nodes = static_cast<float>(
        std::max(0, static_cast<int>(cand.nodes.size()) - base_nodes));
    const float pen = area_pen_w * rel_area_delta + node_pen_w * extra_nodes;
    if (cand.side_loss_rejected) {
      const float own_score = cand.own_slack_gain - pen;
      if (own_score > best_own_score) {
        best_own_score = own_score;
        best_own_plan = std::move(cand);
      }
      continue;
    }
    const float score = cand.slack_gain - pen;
    if (score > best_score) {
      best_score = score;
      best_plan = std::move(cand);
    }
  }
  if (!best_plan.valid() && best_own_plan.valid()) {
    best_plan = std::move(best_own_plan);
  }
  return best_plan;
}

}  // namespace rsz
