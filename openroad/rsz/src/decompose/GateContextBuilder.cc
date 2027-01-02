// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "GateContextBuilder.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "BooleanFunc.hh"
#include "DecomposeContext.hh"
#include "DecomposeGuard.hh"
#include "DecomposeTypes.hh"
#include "ElectricalLimits.hh"
#include "PaddedDensityGrid.hh"
#include "PlanTimingEvaluator.hh"
#include "PrimitiveCatalog.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

constexpr float kArrivalSentinel = kDecompArrivalSentinel;
// Default upstream CMOS driver resistance (350 Ohm, typical X1 standard cell)
// when a driving port lacks an explicit Liberty driveResistance.
constexpr float kDefaultUpstreamDriveResOhms = 350.0f;
// Distributed RC Elmore shielding factor (~0.65 between lumped 1.0 and Pi 0.5)
// for point-to-point upstream wire resistance.
constexpr float kUpstreamWireResFactor = 0.65f;

uint64_t packNetSceneCacheKey(const uint32_t net_id, const size_t scene_idx)
{
  return (uint64_t{net_id} << 32U) | static_cast<uint32_t>(scene_idx);
}

// Worst rise/fall slack of vertex in scenes.
float worstSlack(sta::dbSta* sta,
                 sta::Vertex* vertex,
                 const sta::SceneSeq& scenes,
                 const sta::MinMax* max_mm)
{
  return sta::delayAsFloat(
      sta->slack(vertex, sta::RiseFallBoth::riseFall(), scenes, max_mm));
}

// Rise/fall slews of vertex in scenes.
std::array<float, 2> slewRf(sta::dbSta* sta,
                            sta::Vertex* vertex,
                            const sta::SceneSeq& scenes,
                            const sta::MinMax* max_mm)
{
  std::array<float, 2> slew{0.0f, 0.0f};
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    slew[rf->index()] = sta::delayAsFloat(
        sta->slew(vertex, rf->asRiseFallBoth(), scenes, max_mm));
  }
  return slew;
}

// Rise/fall arrivals of vertex in scenes; -kArrivalSentinel on an untimed edge.
std::array<float, 2> arrivalRf(sta::dbSta* sta,
                               sta::Vertex* vertex,
                               const sta::SceneSeq& scenes,
                               const sta::MinMax* max_mm)
{
  std::array<float, 2> arrival{-kArrivalSentinel, -kArrivalSentinel};
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const float arr = sta::delayAsFloat(
        sta->arrival(vertex, rf->asRiseFallBoth(), scenes, max_mm));
    if (std::abs(arr) < 0.5f * kArrivalSentinel) {
      arrival[rf->index()] = arr;
    }
  }
  return arrival;
}

sta::Scene* selectWorstSetupScene(sta::dbSta* sta,
                                  sta::Vertex* out_v,
                                  const sta::MinMax* max_mm)
{
  sta::Scene* best_scene = nullptr;
  float worst_slack = kArrivalSentinel;
  for (sta::Scene* scene : sta->scenes()) {
    const float slk = worstSlack(sta, out_v, sta::SceneSeq{scene}, max_mm);
    if (std::abs(slk) < kArrivalSentinel && slk < worst_slack) {
      worst_slack = slk;
      best_scene = scene;
    }
  }
  return best_scene != nullptr ? best_scene : sta->cmdScene();
}

void applySkewSafeCompression(GateEvalCtx& ctx)
{
  const int k = static_cast<int>(ctx.inputs.size());
  if (k < 2) {
    return;
  }
  std::vector<int> order(k);
  std::iota(order.begin(), order.end(), 0);
  std::ranges::sort(order, [&](const int a, const int b) {
    if (ctx.inputs[a].pin_out_arrival != ctx.inputs[b].pin_out_arrival) {
      return ctx.inputs[a].pin_out_arrival < ctx.inputs[b].pin_out_arrival;
    }
    return a < b;
  });

  // Under ideal pre-CTS clocks, compress input arrival spread to 1.5 ps (sub-
  // stage tie-breaker across 7nm-130nm libraries) while preserving pin arrival
  // ordering so CTS useful skew cannot turn an unbuffered early pin into a
  // deeper-stage critical bottleneck. Early pins compressed by > 8 ps have slew
  // and drive resistance clamped to critical-pin nominal bounds (4-22 ps,
  // <= 1.8 kOhm) because post-CTS buffering equalizes long-net slew.
  float peak_arr = -kArrivalSentinel;
  for (const PinTimingCtx& inp : ctx.inputs) {
    peak_arr = std::max({peak_arr, inp.arrival[0], inp.arrival[1]});
  }
  const int crit_idx = order.back();
  const float ref_slew = std::clamp(
      std::max(ctx.inputs[crit_idx].slew[0], ctx.inputs[crit_idx].slew[1]),
      4.0e-12f,
      22.0e-12f);
  constexpr float kSkewSafeSpread = 1.5e-12f;

  for (int rank = 0; rank < k; ++rank) {
    PinTimingCtx& inp = ctx.inputs[order[rank]];
    const float frac = static_cast<float>(k - 1 - rank)
                       / static_cast<float>(std::max(1, k - 1));
    const float target_arr = peak_arr - kSkewSafeSpread * frac;
    const float raw_max = std::max(inp.arrival[0], inp.arrival[1]);
    if (target_arr - raw_max > 8.0e-12f) {
      inp.slew[0] = std::min(inp.slew[0], ref_slew);
      inp.slew[1] = std::min(inp.slew[1], ref_slew);
      inp.up_drive_res = std::min(inp.up_drive_res, 1800.0f);
    }
    for (int rf = 0; rf < 2; ++rf) {
      if (inp.arrival[rf] > -0.5f * kArrivalSentinel) {
        inp.arrival[rf] = std::max(inp.arrival[rf], target_arr);
      }
    }
    inp.max_arrival = std::max(inp.arrival[0], inp.arrival[1]);
    inp.pin_out_arrival = inp.max_arrival;
  }
  if (ctx.sink_inst == nullptr) {
    PlanTimingEvaluator::computeSingleCellPinDelays(ctx, ctx.orig_cell);
    for (PinTimingCtx& inp : ctx.inputs) {
      inp.orig_pin_delay = inp.best_single_pin_delay;
    }
  }
}

void applyPostCtsSkewReserve(GateEvalCtx& ctx)
{
  float peak_arr = -kArrivalSentinel;
  for (const PinTimingCtx& inp : ctx.inputs) {
    if (!inp.is_false_path) {
      peak_arr = std::max({peak_arr, inp.arrival[0], inp.arrival[1]});
    }
  }
  // Reserve 2.0 ps of arrival margin on non-critical inputs for downstream
  // useful-skew / incremental clock-skew shifts while preserving a 0.5 ps
  // ordering floor relative to the critical input.
  constexpr float kPostCtsSkewReserve = 2.0e-12f;
  for (PinTimingCtx& inp : ctx.inputs) {
    if (inp.is_false_path) {
      continue;
    }
    const float cur_max = std::max(inp.arrival[0], inp.arrival[1]);
    if (peak_arr - cur_max <= 0.5e-12f) {
      continue;
    }
    const float target_max
        = std::min(peak_arr - 0.5e-12f, cur_max + kPostCtsSkewReserve);
    const float shift = target_max - cur_max;
    for (int rf = 0; rf < 2; ++rf) {
      if (inp.arrival[rf] > -0.5f * kArrivalSentinel) {
        inp.arrival[rf] += shift;
      }
    }
    inp.max_arrival += shift;
    inp.pin_out_arrival += shift;
  }
}

}  // namespace

GateContextBuilder::GateContextBuilder(Resizer& resizer,
                                       const DecomposeGuard& guard,
                                       const PrimitiveCatalog& catalog,
                                       PaddedDensityGrid& padded_density_grid,
                                       const TimingModelConfig& timing_model)
    : resizer_(resizer),
      guard_(guard),
      catalog_(catalog),
      padded_density_grid_(padded_density_grid),
      timing_model_(timing_model)
{
}

void GateContextBuilder::setBatchUpstreamCacheEnabled(const bool enabled) const
{
  batch_upstream_cache_enabled_ = enabled;
  upstream_net_cache_.clear();
}

std::shared_ptr<const DecompMtInput> GateContextBuilder::prepareInstance(
    sta::Instance* inst,
    const bool skew_safe,
    const bool allow_supergate,
    const bool propagated_clk,
    const bool supergate_skew_safe) const
{
  // Both the single-gate and the supergate context replace inst.
  if (!catalog_.isBuilt() || !guard_.isDecomposableInstance(inst)) {
    return nullptr;
  }
  std::shared_ptr<DecompMtInput> input = std::make_shared<DecompMtInput>();
  input->has_single
      = buildGateEvalCtx(inst, skew_safe, propagated_clk, input->single_ctx);
  if (allow_supergate) {
    input->has_super = buildSupergateEvalCtx(inst,
                                             skew_safe || supergate_skew_safe,
                                             propagated_clk,
                                             input->super_ctx);
  }
  if (!input->has_single && !input->has_super) {
    return nullptr;
  }
  return input;
}

void GateContextBuilder::populateLocalPaddedHeadroom(odb::dbInst* db_anchor,
                                                     odb::dbInst* db_secondary,
                                                     GateEvalCtx& ctx) const
{
  ctx.orig_pad_area_m2 = 0.0f;
  ctx.local_padded_headroom_m2 = 1.0e30f;
  dpl::Opendp* opendp = resizer_.opendp();
  if (opendp == nullptr || !opendp->havePadding()) {
    return;
  }
  odb::Point center;
  if (!PaddedDensityGrid::placedInstCenter(db_anchor, center)
      && !PaddedDensityGrid::placedInstCenter(db_secondary, center)) {
    return;
  }
  odb::dbBlock* block = resizer_.block();
  padded_density_grid_.ensureReady(block, opendp);
  if (!padded_density_grid_.valid()) {
    return;
  }
  const double dbu_to_m = resizer_.dbuToMeters(1);
  const double dbu2_to_m2 = dbu_to_m * dbu_to_m;
  ctx.orig_pad_area_m2 = static_cast<float>(
      (padded_density_grid_.paddingOnlyAreaDbu2(opendp, db_anchor)
       + padded_density_grid_.paddingOnlyAreaDbu2(opendp, db_secondary))
      * dbu2_to_m2);

  const double headroom_dbu2
      = padded_density_grid_.queryHeadroomDbu2(block, opendp, center);
  ctx.local_padded_headroom_m2
      = headroom_dbu2 >= 1.0e29
            ? 1.0e30f
            : static_cast<float>(headroom_dbu2 * dbu2_to_m2);
}

void GateContextBuilder::clampOutSlewWithConnectedLoads(
    const sta::Pin* out_pin,
    const sta::Scene* scene,
    const sta::MinMax* max_mm,
    float& max_out_slew,
    bool& has_out_slew) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  if (out_pin == nullptr || scene == nullptr) {
    return;
  }
  odb::dbNet* out_flat = db_network->flatNet(out_pin);
  if (out_flat == nullptr) {
    return;
  }
  auto clamp = [&](const float lim, const bool exists) {
    if (exists && lim > 0.0f) {
      clampOutSlew(lim, max_out_slew, has_out_slew);
    }
  };
  for (odb::dbBTerm* bterm : out_flat->getBTerms()) {
    sta::Pin* bpin = db_network->dbToSta(bterm);
    if (bpin == nullptr || !db_network->isLoad(bpin)) {
      continue;
    }
    if (sta::Port* port = db_network->port(bpin)) {
      float lim = 0.0f;
      bool exists = false;
      scene->sdc()->slewLimit(port, max_mm, lim, exists);
      clamp(lim, exists);
    }
  }
  for (odb::dbITerm* iterm : out_flat->getITerms()) {
    sta::Pin* lpin = db_network->dbToSta(iterm);
    if (lpin == nullptr || lpin == out_pin || !db_network->isLoad(lpin)) {
      continue;
    }
    if (sta::LibertyPort* lp = db_network->libertyPort(lpin)) {
      float lim = 0.0f;
      bool exists = false;
      findPortSlewLimit(sta, lp, scene, max_mm, lim, exists);
      clamp(lim, exists);
    }
  }
}

bool GateContextBuilder::populateSingleInputPinCtx(const int idx,
                                                   const sta::LibertyPort* port,
                                                   sta::LibertyCell* orig_sc,
                                                   GateEvalCtx& ctx) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  const sta::SceneSeq scenes{ctx.scene};
  const sta::Pin* pin = db_network->findPin(ctx.inst, port);
  if (pin == nullptr || resizer_.dontTouch(pin)
      || guard_.isClockPinAnyMode(pin)) {
    return false;
  }
  const sta::Net* net = db_network->net(pin);
  odb::dbNet* db_net = db_network->flatNet(pin);
  sta::Vertex* in_v = graph->pinLoadVertex(pin);
  if (net == nullptr || net == db_network->net(ctx.out_pin)
      || !guard_.isSignalNetEditable(net, db_net) || in_v == nullptr) {
    return false;
  }

  PinTimingCtx& pctx = ctx.inputs[idx];
  pctx.port = port;
  pctx.pin = pin;
  pctx.binding = DecompInputBinding{.from_sink = false, .port = port};
  pctx.net_id = db_net->getId();
  pctx.orig_cap_rf
      = sceneCellPortCapRf(ctx.orig_cell, port, ctx.scene, ctx.max_mm);
  pctx.orig_cap = std::max(pctx.orig_cap_rf[0], pctx.orig_cap_rf[1]);
  pctx.orig_fanout_load
      = resizer_.portFanoutLoad(const_cast<sta::LibertyPort*>(port));
  pctx.arrival = arrivalRf(sta, in_v, scenes, ctx.max_mm);
  pctx.slew = slewRf(sta, in_v, scenes, ctx.max_mm);
  pctx.elec_slew = pctx.slew;
  const float req_max = maxTimedOutReq(ctx.out_req, ctx.out_req_valid);
  const float in_slk = worstSlack(sta, in_v, scenes, ctx.max_mm);
  if (std::abs(in_slk) >= kArrivalSentinel) {
    if (!ctx.has_propagated_clk || ctx.skew_safe) {
      return false;
    }
    pctx.is_false_path = true;
    ctx.has_false_path_in = true;
  } else {
    if (pctx.arrival[0] <= -0.5f * kArrivalSentinel
        && pctx.arrival[1] <= -0.5f * kArrivalSentinel) {
      return false;
    }
    pctx.max_arrival = req_max - in_slk;
  }

  populateUpstreamPinContext(
      net, pctx.net_id, pin, nullptr, ctx.scene, ctx.wire_res_per_m, pctx);
  populateInputPinArcBaseline(orig_sc, req_max, pctx, ctx);
  return true;
}

void GateContextBuilder::populateInputPinArcBaseline(sta::LibertyCell* orig_sc,
                                                     const float req_max,
                                                     PinTimingCtx& pctx,
                                                     GateEvalCtx& ctx) const
{
  std::array<float, 2> p_arr{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> p_slew{0.0f, 0.0f};
  bool has_p_arc = false;
  propagatePinArcs(orig_sc,
                   pctx.port,
                   ctx.orig_out_port,
                   ctx.pvt,
                   pctx.arrival,
                   pctx.slew,
                   ctx.out_load_cap,
                   p_arr,
                   p_slew,
                   has_p_arc);
  float p_slk = kArrivalSentinel;
  for (int rf = 0; rf < 2; ++rf) {
    if (ctx.out_req_valid[rf] && p_arr[rf] > -0.5f * kArrivalSentinel) {
      p_slk = std::min(p_slk, ctx.out_req[rf] - p_arr[rf]);
    }
  }
  pctx.pin_out_arrival = (has_p_arc && p_slk < 0.5f * kArrivalSentinel)
                             ? (req_max - p_slk)
                             : pctx.max_arrival;

  std::array<float, 2> d_arr{-kArrivalSentinel, -kArrivalSentinel};
  std::array<float, 2> d_slew{0.0f, 0.0f};
  bool has_d_arc = false;
  propagatePinArcs(orig_sc,
                   pctx.port,
                   ctx.orig_out_port,
                   ctx.pvt,
                   std::array<float, 2>{0.0f, 0.0f},
                   pctx.slew,
                   ctx.out_load_cap,
                   d_arr,
                   d_slew,
                   has_d_arc);
  pctx.orig_pin_delay = has_d_arc ? std::max(d_arr[0], d_arr[1]) : 0.0f;
}

bool GateContextBuilder::populateInputTimings(
    const std::vector<const sta::LibertyPort*>& in_ports,
    GateEvalCtx& ctx) const
{
  const int k = static_cast<int>(in_ports.size());
  ctx.inputs.resize(k);
  sta::LibertyCell* orig_sc
      = sceneCellOrSelf(ctx.orig_cell, ctx.scene, ctx.max_mm);
  for (int i = 0; i < k; ++i) {
    if (!populateSingleInputPinCtx(i, in_ports[i], orig_sc, ctx)) {
      return false;
    }
  }
  return !ctx.has_false_path_in || normalizeFalsePathInputs(ctx);
}

bool GateContextBuilder::normalizeFalsePathInputs(GateEvalCtx& ctx) const
{
  sta::dbSta* sta = resizer_.sta();
  sta::Vertex* out_v = resizer_.graph()->pinDrvrVertex(ctx.out_pin);
  if (out_v == nullptr) {
    return false;
  }
  const sta::SceneSeq scenes{ctx.scene};
  const std::array<float, 2> out_slew = slewRf(sta, out_v, scenes, ctx.max_mm);
  const float cur_out_slew = std::max({0.0f, out_slew[0], out_slew[1]});
  // Only restructure false-path-connected single gates when untagged false-path
  // slew is actively bleeding onto the gate output (empirical 35 ps trigger;
  // ~1.5-2x nominal FO4 slew on 7nm/45nm nodes; QoR insensitive across
  // 25-50 ps).
  if (cur_out_slew < 35.0e-12f) {
    return false;
  }
  float min_constrained_arr = kArrivalSentinel;
  int constrained_cnt = 0;
  for (const PinTimingCtx& inp : ctx.inputs) {
    if (!inp.is_false_path) {
      for (int rf = 0; rf < 2; ++rf) {
        if (inp.arrival[rf] > -0.5f * kArrivalSentinel) {
          min_constrained_arr = std::min(min_constrained_arr, inp.arrival[rf]);
        }
      }
      ++constrained_cnt;
    }
  }
  if (constrained_cnt == 0 || min_constrained_arr >= 0.5f * kArrivalSentinel) {
    return false;
  }
  // Shift untagged false-path pins 5 ns earlier than constrained pins so
  // synthesis places them in outer stages while preserving their real slew.
  const float fp_arr = min_constrained_arr - 5.0e-9f;
  for (PinTimingCtx& inp : ctx.inputs) {
    if (inp.is_false_path) {
      inp.arrival = {fp_arr, fp_arr};
      inp.max_arrival = fp_arr;
      inp.pin_out_arrival = fp_arr;
    }
  }
  return true;
}

bool GateContextBuilder::initGateEvalOutputCtx(odb::dbInst* db_anchor,
                                               odb::dbInst* db_secondary,
                                               const sta::Pin* out_pin,
                                               sta::Vertex* out_v,
                                               sta::Scene* scene,
                                               const sta::MinMax* max_mm,
                                               const bool skew_safe,
                                               const bool propagated_clk,
                                               GateEvalCtx& ctx) const
{
  sta::dbSta* sta = resizer_.sta();
  const sta::SceneSeq scenes{scene};
  ctx.out_pin = out_pin;
  ctx.scene = scene;
  ctx.scene_idx = scene->index();
  ctx.max_mm = max_mm;
  ctx.skew_safe = skew_safe;
  ctx.has_propagated_clk = propagated_clk;
  ctx.is_routed = resizer_.estimateParasitics() != nullptr
                  && resizer_.estimateParasitics()->getParasiticsSrc()
                         == est::ParasiticsSrc::kGlobalRouting;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const float req = sta::delayAsFloat(
        sta->required(out_v, rf->asRiseFallBoth(), scenes, max_mm));
    const int rf_idx = rf->index();
    ctx.out_req_valid[rf_idx] = std::abs(req) < kArrivalSentinel;
    ctx.out_req[rf_idx] = ctx.out_req_valid[rf_idx] ? req : kArrivalSentinel;
  }
  if (!ctx.out_req_valid[0] && !ctx.out_req_valid[1]) {
    return false;
  }
  const bool is_super = (ctx.sink_inst != nullptr);
  sta::Instance* root_inst = is_super ? ctx.sink_inst : ctx.inst;
  ctx.pvt = resolvePvt(scene, root_inst, max_mm);
  ctx.orig_cell_entry = catalog_.buildCellLimitEntry(
      ctx.orig_cell, ctx.orig_out_port, scene, max_mm);
  if (is_super) {
    ctx.sink_cell_entry = catalog_.buildCellLimitEntry(
        ctx.sink_cell, ctx.sink_out_port, scene, max_mm);
  }
  const SwappableCellEntry& root_entry
      = is_super ? ctx.sink_cell_entry : ctx.orig_cell_entry;
  ctx.clock_slew_limit = resizer_.clockSlewLimit(out_pin, scene);
  ctx.max_out_slew_limit = root_entry.max_out_slew;
  ctx.has_out_slew_limit = root_entry.has_slew_limit;
  clampOutSlewWithClock(
      ctx.clock_slew_limit, ctx.max_out_slew_limit, ctx.has_out_slew_limit);
  clampOutSlewWithConnectedLoads(
      out_pin, scene, max_mm, ctx.max_out_slew_limit, ctx.has_out_slew_limit);
  ctx.out_load_cap = sta->graphDelayCalc()->loadCap(out_pin, scene, max_mm);
  ctx.out_ext_fanout_load
      = catalog_.computeNetExternalFanoutLoad(out_pin, ctx.inst, ctx.sink_inst);
  ctx.orig_area_m2
      = catalog_.cellAreaMeters2(ctx.orig_cell)
        + (is_super ? catalog_.cellAreaMeters2(ctx.sink_cell) : 0.0f);
  if (const std::optional<double> headroom = resizer_.maxAreaHeadroom(0.0)) {
    ctx.area_headroom_m2 = static_cast<float>(std::max(0.0, *headroom));
  } else {
    ctx.area_headroom_m2 = 1.0e30f;
  }
  populateLocalPaddedHeadroom(db_anchor, db_secondary, ctx);
  populateWireSignalRc(ctx);
  return true;
}

bool GateContextBuilder::buildGateEvalCtx(sta::Instance* inst,
                                          const bool skew_safe,
                                          const bool propagated_clk,
                                          GateEvalCtx& ctx) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  odb::dbInst* db_inst = db_network->staToDb(inst);
  sta::LibertyCell* cell = db_network->libertyCell(inst);
  std::vector<const sta::LibertyPort*> in_ports;
  const sta::LibertyPort* out_port = nullptr;
  const sta::FuncExpr* func = nullptr;
  if (db_inst == nullptr
      || !catalog_.extractCellFunction(cell, in_ports, out_port, func)) {
    return false;
  }
  const int k = static_cast<int>(in_ports.size());
  if (k < 2 || k > kDecompMaxInputs
      || (k == 2 && !catalog_.isEligibleCell(cell))) {
    return false;
  }
  const sta::Pin* out_pin = db_network->findPin(inst, out_port);
  sta::Vertex* out_v
      = out_pin != nullptr ? graph->pinDrvrVertex(out_pin) : nullptr;
  if (out_pin == nullptr || out_v == nullptr) {
    return false;
  }

  odb::dbMaster* master = db_inst->getMaster();
  ctx.target_site = master->getSite();
  ctx.target_vt_index = resizer_.cellVTType(master).vt_index;
  ctx.bucket_idx
      = catalog_.resolveVictimBucketIdx(ctx.target_site, ctx.target_vt_index);
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  sta::Scene* scene = selectWorstSetupScene(sta, out_v, max_mm);
  if (ctx.bucket_idx < 0 || scene == nullptr) {
    return false;
  }
  ctx.inst = inst;
  ctx.orig_inst_name = db_inst->getName();
  ctx.orig_cell = cell;
  ctx.orig_out_port = out_port;
  if (!initGateEvalOutputCtx(db_inst,
                             nullptr,
                             out_pin,
                             out_v,
                             scene,
                             max_mm,
                             skew_safe,
                             propagated_clk,
                             ctx)) {
    return false;
  }
  // Reject by cell function before the input pins' STA queries.  The output
  // context comes first because it readies the padded density grid, and that
  // decides whether later edits update the grid in place or rebuild it.
  ctx.orig_tt = computeFuncTruthTable(func, in_ports);
  const bool is_deep_complex = (k == 2)
                                   ? catalog_.isDeepComplexCell(cell)
                                   : isDeepComplexTruthTable(ctx.orig_tt, k);
  if ((k == 3 && isFastThreeInputTwoStack(ctx.orig_tt))
      || (ctx.skew_safe && !ctx.has_propagated_clk && !is_deep_complex)
      || !populateInputTimings(in_ports, ctx)) {
    return false;
  }
  if (ctx.skew_safe) {
    ctx.has_propagated_clk ? applyPostCtsSkewReserve(ctx)
                           : applySkewSafeCompression(ctx);
  }
  catalog_.collectPortSwappables(ctx,
                                 cell,
                                 out_port,
                                 ctx.orig_area_m2,
                                 ctx.out_load_cap,
                                 in_ports,
                                 ctx.swappable_cells);
  if (k <= 4
      && (ctx.swappable_cells.size() <= 2U
          || timing_model_.allow_all_one_node)) {
    ctx.legal_one_node_cells = catalog_.collectLegalOneNodeCells(
        cell, ctx.bucket_idx, func, in_ports);
  }
  populateSecondaryScenes(ctx);
  return true;
}

int GateContextBuilder::addSupergateExtPort(sta::Instance* owner,
                                            const sta::LibertyPort* port,
                                            const bool from_sink,
                                            const sta::Net* mid_net,
                                            const sta::Net* out_net,
                                            GateEvalCtx& sctx) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  const sta::Pin* pin = db_network->findPin(owner, port);
  if (pin == nullptr || resizer_.dontTouch(pin)
      || guard_.isClockPinAnyMode(pin)) {
    return -1;
  }
  const sta::Net* net = db_network->net(pin);
  odb::dbNet* db_net = db_network->flatNet(pin);
  sta::Vertex* in_v = graph->pinLoadVertex(pin);
  if (net == nullptr || net == mid_net || net == out_net
      || !guard_.isSignalNetEditable(net, db_net) || in_v == nullptr) {
    return -1;
  }
  const std::array<float, 2> port_cap_rf
      = sceneCellPortCapRf(from_sink ? sctx.sink_cell : sctx.orig_cell,
                           port,
                           sctx.scene,
                           sctx.max_mm);
  const float port_fo_load
      = resizer_.portFanoutLoad(const_cast<sta::LibertyPort*>(port));
  const sta::SceneSeq scenes{sctx.scene};
  const std::array<float, 2> pin_arrival
      = arrivalRf(sta, in_v, scenes, sctx.max_mm);
  const std::array<float, 2> pin_slew = slewRf(sta, in_v, scenes, sctx.max_mm);
  const float req_max = maxTimedOutReq(sctx.out_req, sctx.out_req_valid);
  const float in_slk = worstSlack(sta, in_v, scenes, sctx.max_mm);
  if (std::abs(in_slk) >= kArrivalSentinel
      || (pin_arrival[0] <= -0.5f * kArrivalSentinel
          && pin_arrival[1] <= -0.5f * kArrivalSentinel)) {
    return -1;
  }
  const float pin_max_arrival = req_max - in_slk;

  const uint32_t db_net_id = db_net->getId();
  for (size_t idx = 0; idx < sctx.inputs.size(); ++idx) {
    if (sctx.inputs[idx].net_id == db_net_id) {
      PinTimingCtx& existing = sctx.inputs[idx];
      existing.orig_cap_rf[0] += port_cap_rf[0];
      existing.orig_cap_rf[1] += port_cap_rf[1];
      existing.orig_cap
          = std::max(existing.orig_cap_rf[0], existing.orig_cap_rf[1]);
      existing.orig_fanout_load += port_fo_load;
      for (int rf = 0; rf < 2; ++rf) {
        existing.arrival[rf] = std::max(existing.arrival[rf], pin_arrival[rf]);
        existing.slew[rf] = std::max(existing.slew[rf], pin_slew[rf]);
        existing.elec_slew[rf] = std::max(existing.elec_slew[rf], pin_slew[rf]);
      }
      existing.max_arrival = std::max(existing.max_arrival, pin_max_arrival);
      existing.pin_out_arrival
          = std::max(existing.pin_out_arrival, pin_max_arrival);
      if (from_sink) {
        // The net already reaches the sink's location, so it needs no
        // victim-to-sink stretch RC in primary or secondary scenes.
        existing.binding = DecompInputBinding{.from_sink = true, .port = port};
        existing.pin = pin;
        existing.port = port;
        existing.stretch_wire_cap = 0.0f;
        existing.stretch_wire_res = 0.0f;
      }
      return static_cast<int>(idx);
    }
  }
  if (static_cast<int>(sctx.inputs.size()) >= kDecompMaxInputs) {
    return -1;
  }
  PinTimingCtx pctx;
  pctx.port = port;
  pctx.pin = pin;
  pctx.binding = DecompInputBinding{.from_sink = from_sink, .port = port};
  pctx.net_id = db_net_id;
  pctx.orig_cap_rf = port_cap_rf;
  pctx.orig_cap = std::max(port_cap_rf[0], port_cap_rf[1]);
  pctx.orig_fanout_load = port_fo_load;
  pctx.arrival = pin_arrival;
  pctx.slew = pin_slew;
  pctx.elec_slew = pin_slew;
  pctx.max_arrival = pin_max_arrival;
  pctx.pin_out_arrival = pin_max_arrival;
  if (!from_sink && sctx.super_stretch_m > 0.0f) {
    pctx.stretch_wire_cap = sctx.super_stretch_m * sctx.wire_cap_per_m;
    pctx.stretch_wire_res = sctx.super_stretch_m * sctx.wire_res_per_m;
  }

  populateUpstreamPinContext(net,
                             pctx.net_id,
                             pin,
                             from_sink ? sctx.inst : sctx.sink_inst,
                             sctx.scene,
                             sctx.wire_res_per_m,
                             pctx);

  sctx.inputs.push_back(pctx);
  return static_cast<int>(sctx.inputs.size()) - 1;
}

bool GateContextBuilder::collectSupergateUnionInputs(sta::Instance* g1_inst,
                                                     sta::Instance* g2_inst,
                                                     const sta::Net* mid_net,
                                                     const sta::Net* out_net,
                                                     GateEvalCtx& sctx) const
{
  for (const sta::LibertyPort* p : sctx.g1_in_ports) {
    const int v
        = addSupergateExtPort(g1_inst, p, false, mid_net, out_net, sctx);
    if (v < 0) {
      return false;
    }
    sctx.g1_var_map.push_back(v);
  }
  for (const sta::LibertyPort* p : sctx.g2_in_ports) {
    if (p == sctx.sink_mid_in_port) {
      sctx.g2_var_map.push_back(-1);
      continue;
    }
    const int v = addSupergateExtPort(g2_inst, p, true, mid_net, out_net, sctx);
    if (v < 0) {
      return false;
    }
    sctx.g2_var_map.push_back(v);
  }
  const int k = static_cast<int>(sctx.inputs.size());
  if (k < 3 || k > kDecompMaxInputs) {
    return false;
  }
  const sta::FuncExpr* f1 = sctx.orig_out_port->function();
  const sta::FuncExpr* f2 = sctx.sink_out_port->function();
  const uint32_t rows = 1U << static_cast<uint32_t>(k);
  for (uint32_t r = 0U; r < rows; ++r) {
    const int r1 = projectRowMask(static_cast<int>(r), sctx.g1_var_map);
    const uint32_t b_mid = evalFuncExprRow(f1, sctx.g1_in_ports, r1) ? 1U : 0U;
    uint32_t r2 = 0U;
    for (size_t i = 0; i < sctx.g2_var_map.size(); ++i) {
      const uint32_t bit
          = sctx.g2_var_map[i] < 0
                ? b_mid
                : ((r >> static_cast<uint32_t>(sctx.g2_var_map[i])) & 1U);
      r2 |= (bit << i);
    }
    if (evalFuncExprRow(f2, sctx.g2_in_ports, static_cast<int>(r2))) {
      ttSetBit(sctx.orig_tt, static_cast<int>(r), true);
    }
  }
  return !ttIsZero(sctx.orig_tt) && !(sctx.orig_tt == ttOne(k));
}

bool GateContextBuilder::validateSupergatePair(sta::Instance* g1_inst,
                                               const sta::Pin*& g1_out_pin,
                                               const sta::Pin*& sink_mid_pin,
                                               GateEvalCtx& sctx) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  odb::dbInst* db_g1 = db_network->staToDb(g1_inst);
  sta::LibertyCell* g1_cell = db_network->libertyCell(g1_inst);
  const sta::FuncExpr* g1_func = nullptr;
  if (db_g1 == nullptr
      || !catalog_.extractCellFunction(
          g1_cell, sctx.g1_in_ports, sctx.orig_out_port, g1_func)
      || sctx.g1_in_ports.size() < 2U) {
    return false;
  }
  g1_out_pin = db_network->findPin(g1_inst, sctx.orig_out_port);
  const sta::Net* mid_net
      = g1_out_pin != nullptr ? db_network->net(g1_out_pin) : nullptr;
  odb::dbNet* mid_db
      = g1_out_pin != nullptr ? db_network->flatNet(g1_out_pin) : nullptr;
  if (!guard_.isRemovableMidNet(mid_net, mid_db)
      || db_network->hierNet(g1_out_pin) != nullptr) {
    return false;
  }

  sink_mid_pin = nullptr;
  int drvr_cnt = 0;
  int load_cnt = 0;
  std::unique_ptr<sta::NetConnectedPinIterator> mpit(
      db_network->connectedPinIterator(mid_net));
  while (mpit->hasNext()) {
    const sta::Pin* mp = mpit->next();
    if (db_network->isTopLevelPort(mp)) {
      return false;
    }
    if (db_network->isDriver(mp)) {
      ++drvr_cnt;
    } else if (db_network->isLoad(mp)) {
      sink_mid_pin = mp;
      ++load_cnt;
    }
  }
  if (drvr_cnt != 1 || load_cnt != 1 || sink_mid_pin == nullptr
      || db_network->hierNet(sink_mid_pin) != nullptr) {
    return false;
  }
  sta::Instance* g2_inst = db_network->instance(sink_mid_pin);
  odb::dbInst* db_g2
      = g2_inst != nullptr ? db_network->staToDb(g2_inst) : nullptr;
  sta::LibertyCell* g2_cell
      = g2_inst != nullptr ? db_network->libertyCell(g2_inst) : nullptr;
  const sta::FuncExpr* g2_func = nullptr;
  if (g2_inst == nullptr || g2_inst == g1_inst || db_g2 == nullptr
      || !guard_.isDecomposableInstance(g2_inst)
      || db_g1->getModule() != db_g2->getModule()
      || !DecomposeGuard::haveSameSupplyNets(db_g1, db_g2)
      || !catalog_.extractCellFunction(
          g2_cell, sctx.g2_in_ports, sctx.sink_out_port, g2_func)
      || sctx.g2_in_ports.size() > 5U) {
    return false;
  }
  sctx.inst = g1_inst;
  sctx.sink_inst = g2_inst;
  sctx.orig_inst_name = db_g1->getName();
  sctx.sink_inst_name = db_g2->getName();
  sctx.orig_cell = g1_cell;
  sctx.sink_cell = g2_cell;
  return true;
}

bool GateContextBuilder::buildSupergateEvalCtx(sta::Instance* g1_inst,
                                               const bool skew_safe,
                                               const bool propagated_clk,
                                               GateEvalCtx& sctx) const
{
  const sta::Pin* g1_out_pin = nullptr;
  const sta::Pin* sink_mid_pin = nullptr;
  if (!validateSupergatePair(g1_inst, g1_out_pin, sink_mid_pin, sctx)) {
    return false;
  }
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  odb::dbInst* db_g1 = db_network->staToDb(sctx.inst);
  odb::dbInst* db_g2 = db_network->staToDb(sctx.sink_inst);
  odb::dbMaster* m1 = db_g1->getMaster();
  odb::dbMaster* m2 = db_g2->getMaster();
  const int vt1 = resizer_.cellVTType(m1).vt_index;
  const int vt2 = resizer_.cellVTType(m2).vt_index;
  if ((resizer_.sizingKeepSite() && m1->getSite() != m2->getSite())
      || (resizer_.sizingKeepVt() && vt1 != vt2)) {
    return false;
  }
  sctx.target_site = m2->getSite();
  sctx.target_vt_index = vt2;
  sctx.bucket_idx
      = catalog_.resolveVictimBucketIdx(sctx.target_site, sctx.target_vt_index);
  if (sctx.bucket_idx < 0) {
    return false;
  }

  if (db_g1->isPlaced() && db_g2->isPlaced()) {
    int x1 = 0;
    int y1 = 0;
    int x2 = 0;
    int y2 = 0;
    db_g1->getLocation(x1, y1);
    db_g2->getLocation(x2, y2);
    const double pair_dist_m
        = resizer_.dbuToMeters(std::abs(x1 - x2) + std::abs(y1 - y2));
    if (pair_dist_m > catalog_.maxSupergateDistM()) {
      return false;
    }
    sctx.super_stretch_m = static_cast<float>(pair_dist_m);
  }
  sctx.sink_mid_in_port = db_network->libertyPort(sink_mid_pin);
  const sta::Pin* g2_out_pin
      = db_network->findPin(sctx.sink_inst, sctx.sink_out_port);
  const sta::Net* mid_net = db_network->net(g1_out_pin);
  const sta::Net* out_net
      = g2_out_pin != nullptr ? db_network->net(g2_out_pin) : nullptr;
  sta::Vertex* out_v
      = g2_out_pin != nullptr ? graph->pinDrvrVertex(g2_out_pin) : nullptr;
  if (sctx.sink_mid_in_port == nullptr || g2_out_pin == nullptr
      || out_net == nullptr || out_net == mid_net || out_v == nullptr) {
    return false;
  }

  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  sta::Scene* scene = selectWorstSetupScene(sta, out_v, max_mm);
  if (scene == nullptr
      || !initGateEvalOutputCtx(db_g2,
                                db_g1,
                                g2_out_pin,
                                out_v,
                                scene,
                                max_mm,
                                skew_safe,
                                propagated_clk,
                                sctx)) {
    return false;
  }
  return populateSupergateBaseline(sctx);
}

bool GateContextBuilder::populateSupergateBaseline(GateEvalCtx& sctx) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  const sta::Pin* g1_out_pin
      = db_network->findPin(sctx.inst, sctx.orig_out_port);
  const float mid_total_cap
      = sta->graphDelayCalc()->loadCap(g1_out_pin, sctx.scene, sctx.max_mm);
  const std::array<float, 2> mid_pin_cap_rf = sceneCellPortCapRf(
      sctx.sink_cell, sctx.sink_mid_in_port, sctx.scene, sctx.max_mm);
  const float mid_pin_cap = std::max(mid_pin_cap_rf[0], mid_pin_cap_rf[1]);
  sctx.mid_wire_cap = std::max(0.0f, mid_total_cap - mid_pin_cap);
  const float g1_area = catalog_.cellAreaMeters2(sctx.orig_cell);
  const float g2_area = catalog_.cellAreaMeters2(sctx.sink_cell);
  if (!collectSupergateUnionInputs(sctx.inst,
                                   sctx.sink_inst,
                                   db_network->net(g1_out_pin),
                                   db_network->net(sctx.out_pin),
                                   sctx)) {
    return false;
  }
  PlanTimingEvaluator::computeSupergatePinDelays(
      sctx, sctx.orig_cell, sctx.sink_cell);
  for (PinTimingCtx& inp : sctx.inputs) {
    inp.orig_pin_delay = inp.best_single_pin_delay;
  }
  if (sctx.skew_safe) {
    sctx.has_propagated_clk ? applyPostCtsSkewReserve(sctx)
                            : applySkewSafeCompression(sctx);
  }
  catalog_.collectPortSwappables(sctx,
                                 sctx.orig_cell,
                                 sctx.orig_out_port,
                                 g1_area,
                                 mid_total_cap,
                                 sctx.g1_in_ports,
                                 sctx.swappable_cells);
  catalog_.collectPortSwappables(sctx,
                                 sctx.sink_cell,
                                 sctx.sink_out_port,
                                 g2_area,
                                 sctx.out_load_cap,
                                 sctx.g2_in_ports,
                                 sctx.sink_swappable_cells);
  populateSecondaryScenes(sctx);
  return true;
}

std::array<float, 2> GateContextBuilder::computeSecondarySceneOrigCapRf(
    const GateEvalCtx& ctx,
    const sta::Scene* sc,
    const int input_idx) const
{
  if (ctx.sink_inst != nullptr) {
    std::array<float, 2> cap_sum{0.0f, 0.0f};
    const auto add_gate_caps
        = [&](sta::LibertyCell* cell,
              const std::vector<const sta::LibertyPort*>& in_ports,
              const std::vector<int>& var_map) {
            for (size_t p = 0; p < var_map.size(); ++p) {
              if (var_map[p] == input_idx) {
                const std::array<float, 2> cap_rf
                    = sceneCellPortCapRf(cell, in_ports[p], sc, ctx.max_mm);
                cap_sum[0] += cap_rf[0];
                cap_sum[1] += cap_rf[1];
              }
            }
          };
    add_gate_caps(ctx.orig_cell, ctx.g1_in_ports, ctx.g1_var_map);
    add_gate_caps(ctx.sink_cell, ctx.g2_in_ports, ctx.g2_var_map);
    return cap_sum;
  }
  const PinTimingCtx& inp = ctx.inputs[input_idx];
  sta::LibertyCell* owner_c
      = inp.binding.from_sink ? ctx.sink_cell : ctx.orig_cell;
  sta::LibertyCell* owner_sc
      = owner_c != nullptr ? owner_c->sceneCell(sc, ctx.max_mm) : nullptr;
  const sta::LibertyPort* sp = (owner_sc != nullptr && inp.port != nullptr)
                                   ? owner_sc->findLibertyPort(inp.port->name())
                                   : inp.port;
  return portCapRf(sp, ctx.max_mm);
}

namespace {

template <typename CachedSceneT>
void recordTopSiblingSlack(const sta::Pin* np,
                           const sta::dbNetwork* db_network,
                           sta::dbSta* sta,
                           sta::Graph* graph,
                           const sta::SceneSeq& sc_seq,
                           const sta::MinMax* max_mm,
                           CachedSceneT& dst)
{
  sta::Vertex* lv = graph->pinLoadVertex(np);
  if (lv == nullptr) {
    return;
  }
  const float lslk = worstSlack(sta, lv, sc_seq, max_mm);
  if (std::abs(lslk) >= kArrivalSentinel) {
    return;
  }
  const sta::Instance* np_inst = db_network->instance(np);
  int slot = -1;
  for (int k = 0; k < dst.num_siblings; ++k) {
    if (dst.top_siblings[k].inst == np_inst) {
      slot = k;
      break;
    }
  }
  if (slot >= 0) {
    dst.top_siblings[slot].slack = std::min(dst.top_siblings[slot].slack, lslk);
  } else if (dst.num_siblings < 3) {
    slot = dst.num_siblings++;
    dst.top_siblings[slot] = {.inst = np_inst, .slack = lslk};
  } else if (lslk < dst.top_siblings[2].slack) {
    slot = 2;
    dst.top_siblings[2] = {.inst = np_inst, .slack = lslk};
  }
  while (slot > 0
         && dst.top_siblings[slot].slack < dst.top_siblings[slot - 1].slack) {
    std::swap(dst.top_siblings[slot], dst.top_siblings[slot - 1]);
    --slot;
  }
}

}  // namespace

const GateContextBuilder::CachedUpstreamNetScene&
GateContextBuilder::queryCachedUpstreamNetScene(
    const sta::Net* net,
    const uint32_t net_id,
    sta::Scene* sc,
    const bool compute_siblings,
    CachedUpstreamNetScene& scratch) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  const size_t sc_idx = sc != nullptr ? sc->index() : 0U;
  CachedUpstreamNetScene* dst = &scratch;
  bool driver_scanned = false;
  if (batch_upstream_cache_enabled_ && net_id != 0U && sc != nullptr) {
    auto [it, inserted]
        = upstream_net_cache_.try_emplace(packNetSceneCacheKey(net_id, sc_idx));
    dst = &it->second;
    driver_scanned = !inserted;
    if (driver_scanned && (!compute_siblings || dst->siblings_ready)) {
      return *dst;
    }
  } else {
    scratch = CachedUpstreamNetScene{};
  }

  constexpr float kInf = std::numeric_limits<float>::infinity();
  if (!driver_scanned) {
    dst->base_drive_res = kDefaultUpstreamDriveResOhms;
    dst->max_cap_increase_rf = {kInf, kInf};
    dst->max_fanout_increase = kInf;
  }
  if (net == nullptr) {
    dst->siblings_ready = dst->siblings_ready || compute_siblings;
    return *dst;
  }
  if (!driver_scanned) {
    guard_.ensureStaCheckPreambles();
  }

  const sta::SceneSeq sc_seq{sc};
  std::unique_ptr<sta::NetConnectedPinIterator> npit(
      db_network->connectedPinIterator(net));
  while (npit->hasNext()) {
    const sta::Pin* np = npit->next();
    if (compute_siblings && !dst->siblings_ready && db_network->isLoad(np)
        && graph != nullptr) {
      recordTopSiblingSlack(np, db_network, sta, graph, sc_seq, max_mm, *dst);
    }
    if (driver_scanned || !db_network->isDriver(np)) {
      continue;
    }
    const std::array<float, 2> hr = driverCapHeadroomRf(sta, np, sc, max_mm);
    dst->max_cap_increase_rf[0] = std::min(dst->max_cap_increase_rf[0], hr[0]);
    dst->max_cap_increase_rf[1] = std::min(dst->max_cap_increase_rf[1], hr[1]);
    dst->max_fanout_increase
        = std::min(dst->max_fanout_increase,
                   driverFanoutHeadroom(
                       sta, np, max_mm, timing_model_.driver_fanout_margin));
    sta::Instance* up_inst = db_network->instance(np);
    sta::LibertyCell* up_cell
        = up_inst != nullptr ? db_network->libertyCell(up_inst) : nullptr;
    sta::LibertyCell* up_sc
        = up_cell != nullptr ? up_cell->sceneCell(sc, max_mm) : nullptr;
    const sta::LibertyPort* dp = db_network->libertyPort(np);
    const sta::LibertyPort* sdp = (up_sc != nullptr && dp != nullptr)
                                      ? up_sc->findLibertyPort(dp->name())
                                      : dp;
    dst->base_drive_res = (sdp != nullptr && sdp->driveResistance() > 0.0f)
                              ? sdp->driveResistance()
                              : kDefaultUpstreamDriveResOhms;
    dst->drvr_loc = db_network->location(np);
    dst->has_driver = true;
  }
  if (compute_siblings) {
    dst->siblings_ready = true;
  }
  return *dst;
}

float GateContextBuilder::upstreamDriveRes(const CachedUpstreamNetScene& cached,
                                           const sta::Pin* load_pin,
                                           const float wire_res_per_m) const
{
  if (!cached.has_driver) {
    return kDefaultUpstreamDriveResOhms;
  }
  const int dist_dbu = odb::Point::manhattanDistance(
      cached.drvr_loc, resizer_.dbNetwork()->location(load_pin));
  const float wire_res
      = static_cast<float>(resizer_.dbuToMeters(dist_dbu)) * wire_res_per_m;
  return cached.base_drive_res + kUpstreamWireResFactor * wire_res;
}

void GateContextBuilder::populateUpstreamPinContext(
    const sta::Net* net,
    const uint32_t net_id,
    const sta::Pin* self_pin,
    const sta::Instance* partner_inst,
    sta::Scene* sc,
    const float wire_res_per_m,
    PinTimingCtx& pctx) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::dbSta* sta = resizer_.sta();
  CachedUpstreamNetScene scratch;
  const CachedUpstreamNetScene& cached = queryCachedUpstreamNetScene(
      net, net_id, sc, /*compute_siblings=*/true, scratch);
  const sta::Mode* mode = sc != nullptr ? sc->mode() : sta->cmdMode();
  constexpr float kInf = std::numeric_limits<float>::infinity();
  pctx.max_cap_increase_rf = resizer_.skipsFaninMaxCap(self_pin, mode)
                                 ? std::array<float, 2>{kInf, kInf}
                                 : cached.max_cap_increase_rf;
  pctx.max_fanout_increase = cached.max_fanout_increase;
  pctx.up_drive_res = upstreamDriveRes(cached, self_pin, wire_res_per_m);
  pctx.elec_up_drive_res = pctx.up_drive_res;
  pctx.side_slack_margin = 1.0e-9f;
  pctx.has_side_load = false;
  const sta::Instance* self_inst = db_network->instance(self_pin);
  for (int k = 0; k < cached.num_siblings; ++k) {
    const SiblingInstSlack& sib = cached.top_siblings[k];
    if (sib.inst != self_inst
        && (partner_inst == nullptr || sib.inst != partner_inst)) {
      pctx.side_slack_margin = sib.slack;
      pctx.has_side_load = true;
      break;
    }
  }
}

void GateContextBuilder::populateSecondarySceneInput(
    const GateEvalCtx& ctx,
    sta::Scene* sc,
    const double wr,
    const double wc,
    const int input_idx,
    ScenePinElecCtx& sinp) const
{
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  const PinTimingCtx& inp = ctx.inputs[input_idx];
  sta::Vertex* in_v
      = inp.pin != nullptr ? graph->pinLoadVertex(inp.pin) : nullptr;
  const sta::SceneSeq sc_seq{sc};
  sinp.slew
      = in_v != nullptr ? slewRf(sta, in_v, sc_seq, ctx.max_mm) : inp.elec_slew;
  if (ctx.has_propagated_clk && !ctx.skew_safe && in_v != nullptr) {
    sinp.is_false_path = std::abs(worstSlack(sta, in_v, sc_seq, ctx.max_mm))
                         >= kArrivalSentinel;
  }
  sinp.orig_cap_rf = computeSecondarySceneOrigCapRf(ctx, sc, input_idx);
  sinp.up_drive_res = kDefaultUpstreamDriveResOhms;
  if (inp.pin != nullptr) {
    sta::dbNetwork* db_network = resizer_.dbNetwork();
    CachedUpstreamNetScene scratch;
    const CachedUpstreamNetScene& cached
        = queryCachedUpstreamNetScene(db_network->net(inp.pin),
                                      inp.net_id,
                                      sc,
                                      /*compute_siblings=*/false,
                                      scratch);
    if (!resizer_.skipsFaninMaxCap(inp.pin, sc->mode())) {
      sinp.max_cap_increase_rf = cached.max_cap_increase_rf;
    }
    sinp.up_drive_res
        = upstreamDriveRes(cached, inp.pin, static_cast<float>(wr));
  }
  if (!inp.binding.from_sink && ctx.super_stretch_m > 0.0f) {
    sinp.stretch_wire_cap = ctx.super_stretch_m * static_cast<float>(wc);
    sinp.stretch_wire_res = ctx.super_stretch_m * static_cast<float>(wr);
  }
}

void GateContextBuilder::populateSecondaryScenes(GateEvalCtx& ctx) const
{
  ctx.other_scenes.clear();
  sta::dbSta* sta = resizer_.sta();
  sta::Graph* graph = resizer_.graph();
  if (graph == nullptr || sta->scenes().size() <= 1U) {
    return;
  }
  sta::Vertex* out_v
      = ctx.out_pin != nullptr ? graph->pinDrvrVertex(ctx.out_pin) : nullptr;
  sta::Instance* root_inst
      = ctx.sink_inst != nullptr ? ctx.sink_inst : ctx.inst;
  sta::LibertyCell* root_cell
      = ctx.sink_cell != nullptr ? ctx.sink_cell : ctx.orig_cell;
  const sta::LibertyPort* root_out
      = ctx.sink_out_port != nullptr ? ctx.sink_out_port : ctx.orig_out_port;
  const int k = static_cast<int>(ctx.inputs.size());

  for (sta::Scene* sc : sta->scenes()) {
    if (sc == ctx.scene) {
      continue;
    }
    SceneElecCtx sec;
    sec.scene_idx = sc->index();
    sec.pvt = resolvePvt(sc, root_inst, ctx.max_mm);
    sec.out_load_cap
        = sta->graphDelayCalc()->loadCap(ctx.out_pin, sc, ctx.max_mm);
    double wr = 0.0;
    double wc = 0.0;
    if (resizer_.estimateParasitics() != nullptr) {
      resizer_.estimateParasitics()->wireSignalRC(sc, wr, wc);
    }
    sec.local_wire_cap = static_cast<float>(catalog_.localWireLenM() * wc);
    sec.local_wire_res = static_cast<float>(catalog_.localWireLenM() * wr);
    const SwappableCellEntry lim
        = catalog_.buildCellLimitEntry(root_cell, root_out, sc, ctx.max_mm);
    sec.clock_slew_limit = resizer_.clockSlewLimit(ctx.out_pin, sc);
    sec.max_out_slew_limit = lim.max_out_slew;
    sec.has_out_slew_limit = lim.has_slew_limit;
    clampOutSlewWithClock(
        sec.clock_slew_limit, sec.max_out_slew_limit, sec.has_out_slew_limit);
    clampOutSlewWithConnectedLoads(ctx.out_pin,
                                   sc,
                                   ctx.max_mm,
                                   sec.max_out_slew_limit,
                                   sec.has_out_slew_limit);
    if (out_v != nullptr) {
      sec.orig_out_slew = slewRf(sta, out_v, sta::SceneSeq{sc}, ctx.max_mm);
    }
    sec.inputs.resize(k);
    for (int i = 0; i < k; ++i) {
      populateSecondarySceneInput(ctx, sc, wr, wc, i, sec.inputs[i]);
    }
    ctx.other_scenes.push_back(std::move(sec));
  }
}

void GateContextBuilder::populateWireSignalRc(GateEvalCtx& ctx) const
{
  double wire_r = 0.0;
  double wire_c = 0.0;
  if (resizer_.estimateParasitics() != nullptr) {
    resizer_.estimateParasitics()->wireSignalRC(ctx.scene, wire_r, wire_c);
  }
  ctx.local_wire_cap = static_cast<float>(catalog_.localWireLenM() * wire_c);
  ctx.local_wire_res = static_cast<float>(catalog_.localWireLenM() * wire_r);
  ctx.wire_cap_per_m = static_cast<float>(wire_c);
  ctx.wire_res_per_m = static_cast<float>(wire_r);
}

}  // namespace rsz
