// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/hold/HoldSlowdownStrategy.hh"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "model/DelayModel.hh"
#include "move/CellSwap.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/SearchPred.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

constexpr float kMinSlewDenom = 1.0e-15f;

const SelectedArc* targetMinArc(const Target& target)
{
  if (!target.estimator_context.has_value()) {
    return nullptr;
  }
  return &target.estimator_context->target().arc;
}

const std::string& targetOutputPortName(const SelectedArc& min_arc)
{
  return min_arc.outputPort()->name();
}

std::vector<float> sceneOutputMaxCaps(Resizer& resizer,
                                      sta::LibertyCell* cell,
                                      const std::string& drvr_port_name)
{
  const sta::SceneSeq& scenes = resizer.sta()->scenes();
  std::vector<float> limits(scenes.size(), 0.0f);
  const sta::LibertyPort* port = cell->findLibertyPort(drvr_port_name);
  if (port == nullptr) {
    return limits;
  }
  for (size_t s = 0; s < scenes.size(); ++s) {
    const float limit = resizer.outputMaxCap(port, scenes[s]);
    limits[s] = limit > 0.0f ? limit : 0.0f;
  }
  return limits;
}

std::vector<float> sceneOutputMaxSlews(Resizer& resizer,
                                       sta::LibertyCell* cell,
                                       const std::string& drvr_port_name)
{
  const sta::SceneSeq& scenes = resizer.sta()->scenes();
  std::vector<float> limits(scenes.size(), 0.0f);
  const sta::LibertyPort* port = cell->findLibertyPort(drvr_port_name);
  if (port == nullptr) {
    return limits;
  }
  for (size_t s = 0; s < scenes.size(); ++s) {
    limits[s] = resizer.outputMaxSlew(port, scenes[s]);
  }
  return limits;
}

struct MaxCheckTargetContext
{
  sta::Instance* inst{nullptr};
  sta::Pin* driver_pin{nullptr};
  sta::Vertex* drvr_vertex{nullptr};
  sta::LibertyCell* link_cell{nullptr};
  std::vector<sta::Edge*> incoming_edges;
  double setup_slack_margin{0.0};
};

struct SceneArcContext
{
  sta::Scene* scene{nullptr};
  const sta::Pvt* pvt{nullptr};
  sta::LibertyCell* max_cell{nullptr};
  float load_cap{0.0f};
  sta::Slack drvr_setup_slack{0.0f};
  float setup_margin{0.0f};
};

void collectMaxArcsForTransition(Resizer& resizer,
                                 const SceneArcContext& sctx,
                                 const std::vector<sta::Edge*>& incoming_edges,
                                 const sta::RiseFall* out_rf,
                                 std::vector<HoldMaxArcCheck>& arcs,
                                 float& max_model_slew)
{
  const sta::MinMax* max_mm = sta::MinMax::max();
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  const sta::Network* network = resizer.network();
  sta::GraphDelayCalc* dcalc = resizer.staState()->graphDelayCalc();
  const sta::Mode* mode = sctx.scene->mode();
  const sta::SearchPred* pred = sta->search()->evalPred();
  const size_t lib_ap = sctx.scene->libertyIndex(max_mm);

  for (sta::Edge* edge : incoming_edges) {
    sta::Vertex* from_vertex = edge->from(graph);
    if (from_vertex == nullptr) {
      continue;
    }
    const sta::Net* from_net = network->net(from_vertex->pin());
    if (from_net == nullptr || network->isPower(from_net)
        || network->isGround(from_net)) {
      continue;
    }
    if (!pred->searchFrom(from_vertex, mode) || !pred->searchThru(edge, mode)) {
      continue;
    }
    for (const sta::TimingArc* link_arc : edge->timingArcSet()->arcs()) {
      if (!sta::searchThru(edge, link_arc, mode)) {
        continue;
      }
      const sta::TimingArc* ref_arc = link_arc->sceneArc(lib_ap);
      if (ref_arc == nullptr) {
        continue;
      }
      const sta::RiseFall* in_rf = ref_arc->fromEdge()->asRiseFall();
      if (in_rf == nullptr || ref_arc->toEdge()->asRiseFall() != out_rf) {
        continue;
      }
      const SelectedArc max_arc{
          .scene = sctx.scene,
          .min_max = max_mm,
          .pvt = sctx.pvt,
          .ref_arc = ref_arc,
      };
      const float in_slew = dcalc->edgeFromSlew(
          from_vertex, in_rf, ref_arc->role(), sctx.scene, max_mm);
      const std::optional<DelayModel::ArcTiming> model_timing
          = DelayModel::findArcDelayAndSlew(max_arc,
                                            in_slew,
                                            sctx.load_cap,
                                            sctx.max_cell,
                                            ArcMatchMode::kExact);
      if (!model_timing.has_value()) {
        continue;
      }
      max_model_slew = std::max(max_model_slew, model_timing->output_slew);
      const sta::Slack in_setup_slack = vertexCachedSlack(
          from_vertex, sctx.scene, max_mm, in_rf, resizer.staState());
      float setup_headroom = std::numeric_limits<float>::infinity();
      if (!sta::delayInf(sctx.drvr_setup_slack, sta)
          && !sta::delayInf(in_setup_slack, sta)) {
        const float arc_slack
            = std::max(sta::delayAsFloat(sctx.drvr_setup_slack),
                       sta::delayAsFloat(in_setup_slack));
        setup_headroom = arc_slack - sctx.setup_margin;
      }
      arcs.push_back({
          .arc = max_arc,
          .input_slew = in_slew,
          .current_model_delay = model_timing->delay,
          .setup_headroom = setup_headroom,
      });
    }
  }
}

struct SceneDrvBaseline
{
  float cap_excess{0.0f};
  float slew_limit{0.0f};
};

SceneDrvBaseline measureSceneDrvBaseline(sta::dbSta* sta,
                                         const sta::Pin* driver_pin,
                                         sta::Scene* scene,
                                         const float load_cap,
                                         const bool check_clks)
{
  const sta::MinMax* max_mm = sta::MinMax::max();
  const sta::SceneSeq single_scene{scene};

  float cur_cap = 0.0f;
  float cur_cap_limit = 0.0f;
  float cur_cap_slack = 0.0f;
  const sta::RiseFall* cap_rf = nullptr;
  const sta::Scene* cap_scene = nullptr;
  sta->checkCapacitance(driver_pin,
                        single_scene,
                        max_mm,
                        cur_cap,
                        cur_cap_limit,
                        cur_cap_slack,
                        cap_rf,
                        cap_scene);
  const float eff_cap_limit
      = (cap_scene != nullptr && cur_cap_limit > 0.0f) ? cur_cap_limit : 0.0f;

  sta::Slew drvr_slew = 0.0f;
  float drvr_slew_limit = 0.0f;
  float drvr_slew_slack = 0.0f;
  const sta::RiseFall* slew_rf = nullptr;
  const sta::Scene* slew_scene = nullptr;
  sta->checkSlew(driver_pin,
                 single_scene,
                 max_mm,
                 check_clks,
                 drvr_slew,
                 drvr_slew_limit,
                 drvr_slew_slack,
                 slew_rf,
                 slew_scene);
  return {
      .cap_excess
      = eff_cap_limit > 0.0f ? std::max(0.0f, load_cap - eff_cap_limit) : 0.0f,
      .slew_limit = (slew_scene != nullptr && drvr_slew_limit > 0.0f)
                        ? drvr_slew_limit
                        : 0.0f,
  };
}

void fillLoadSlewCheck(sta::dbSta* sta,
                       sta::Graph* graph,
                       sta::Vertex* drvr_vertex,
                       sta::Scene* scene,
                       const sta::RiseFall* output_rf,
                       const bool check_clks,
                       HoldMaxCornerCheck& check)
{
  const sta::MinMax* max_mm = sta::MinMax::max();
  const int max_dcalc_ap = scene->dcalcAnalysisPtIndex(max_mm);
  const sta::SceneSeq single_scene{scene};
  const float drvr_denom = std::max(check.current_sta_slew, kMinSlewDenom);

  sta::VertexOutEdgeIterator edge_iter(drvr_vertex, graph);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    if (!edge->isWire()) {
      continue;
    }
    sta::Vertex* load_vertex = edge->to(graph);
    if (load_vertex == nullptr) {
      continue;
    }
    sta::Slew slew = 0.0f;
    float limit = 0.0f;
    float slack = 0.0f;
    const sta::RiseFall* rf = nullptr;
    const sta::Scene* slew_scene = nullptr;
    sta->checkSlew(load_vertex->pin(),
                   single_scene,
                   max_mm,
                   check_clks,
                   slew,
                   limit,
                   slack,
                   rf,
                   slew_scene);
    if (slew_scene == nullptr || limit <= 0.0f) {
      continue;
    }
    const float load_slew
        = sta::delayAsFloat(graph->slew(load_vertex, output_rf, max_dcalc_ap));
    if (load_slew <= 0.0f) {
      continue;
    }
    const float allowed_load_slew = std::max(limit, load_slew);
    const float allowed_drvr_slew
        = allowed_load_slew * (drvr_denom / load_slew);
    check.load_slew_drvr_cap
        = std::min(check.load_slew_drvr_cap, allowed_drvr_slew);
  }
}

void appendSceneMaxChecks(Resizer& resizer,
                          const MaxCheckTargetContext& ctx,
                          const size_t scene_idx,
                          sta::Scene* scene,
                          std::vector<HoldMaxCornerCheck>& checks)
{
  const sta::MinMax* max_mm = sta::MinMax::max();
  sta::LibertyCell* max_cell = ctx.link_cell->sceneCell(scene, max_mm);
  if (max_cell == nullptr) {
    return;
  }
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  sta::GraphDelayCalc* dcalc = resizer.staState()->graphDelayCalc();
  const sta::Pvt* pvt
      = DelayModel::findPvt(scene, ctx.inst, sta::MinMax::max());
  const bool check_clks = resizer.haveClkSlewLimits();
  const float load_cap = dcalc->loadCap(ctx.driver_pin, scene, max_mm);
  const SceneDrvBaseline drv = measureSceneDrvBaseline(
      sta, ctx.driver_pin, scene, load_cap, check_clks);
  const int max_dcalc_ap = scene->dcalcAnalysisPtIndex(max_mm);
  const float setup_margin = static_cast<float>(ctx.setup_slack_margin);

  bool added_scene_check = false;
  for (const sta::RiseFall* out_rf : sta::RiseFall::range()) {
    const sta::Slack drvr_setup_slack = vertexCachedSlack(
        ctx.drvr_vertex, scene, max_mm, out_rf, resizer.staState());
    const SceneArcContext sctx{
        .scene = scene,
        .pvt = pvt,
        .max_cell = max_cell,
        .load_cap = load_cap,
        .drvr_setup_slack = drvr_setup_slack,
        .setup_margin = setup_margin,
    };
    std::vector<HoldMaxArcCheck> arcs;
    float max_model_slew = 0.0f;
    collectMaxArcsForTransition(
        resizer, sctx, ctx.incoming_edges, out_rf, arcs, max_model_slew);
    if (arcs.empty()) {
      continue;
    }

    const float sta_slew
        = sta::delayAsFloat(graph->slew(ctx.drvr_vertex, out_rf, max_dcalc_ap));
    HoldMaxCornerCheck check{
        .scene_index = scene_idx,
        .load_cap = load_cap,
        .current_sta_slew = sta_slew,
        .slew_bias = sta_slew - max_model_slew,
        .driver_slew_limit = drv.slew_limit,
        .current_cap_excess = drv.cap_excess,
        .arcs = std::move(arcs),
    };
    fillLoadSlewCheck(
        sta, graph, ctx.drvr_vertex, scene, out_rf, check_clks, check);
    checks.push_back(std::move(check));
    added_scene_check = true;
  }
  if (!added_scene_check) {
    // OpenSTA CheckCapacitances still checks max_capacitance even when all
    // incoming cell arcs are disabled in this scene.
    HoldMaxCornerCheck cap_only;
    cap_only.scene_index = scene_idx;
    cap_only.load_cap = load_cap;
    cap_only.current_cap_excess = drv.cap_excess;
    checks.push_back(std::move(cap_only));
  }
}

std::vector<HoldMaxCornerCheck> collectMaxChecks(
    Resizer& resizer,
    const OptimizerRunConfig& run_config,
    const Target& target)
{
  std::vector<HoldMaxCornerCheck> checks;
  sta::Instance* inst = target.inst(resizer);
  const SelectedArc* min_arc = targetMinArc(target);
  if (min_arc == nullptr) {
    return checks;
  }
  sta::Network* network = resizer.network();
  sta::Graph* graph = resizer.graph();
  sta::Vertex* drvr_vertex = target.vertex(resizer);
  sta::LibertyCell* link_cell = network->libertyCell(inst);
  if (drvr_vertex == nullptr || link_cell == nullptr) {
    return checks;
  }
  std::vector<sta::Edge*> incoming_edges;
  sta::VertexInEdgeIterator edge_iter(drvr_vertex, graph);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    if (edge->isWire() || edge->role()->isTimingCheck()
        || edge->timingArcSet() == nullptr) {
      continue;
    }
    incoming_edges.push_back(edge);
  }
  if (incoming_edges.empty()) {
    return checks;
  }
  std::ranges::sort(incoming_edges,
                    [graph](const sta::Edge* a, const sta::Edge* b) {
                      return graph->id(a) < graph->id(b);
                    });

  MaxCheckTargetContext ctx{
      .inst = inst,
      .driver_pin = target.driver_pin,
      .drvr_vertex = drvr_vertex,
      .link_cell = link_cell,
      .incoming_edges = std::move(incoming_edges),
      .setup_slack_margin = run_config.setup_slack_margin,
  };

  const sta::SceneSeq& scenes = resizer.sta()->scenes();
  resizer.sta()->findRequireds();
  checks.reserve(scenes.size() * sta::RiseFall::index_count);
  for (size_t s = 0; s < scenes.size(); ++s) {
    appendSceneMaxChecks(resizer, ctx, s, scenes[s], checks);
  }
  return checks;
}

bool hasSetupHeadroom(Resizer& resizer,
                      const OptimizerRunConfig& run_config,
                      sta::Vertex* drvr_vertex)
{
  if (run_config.allow_setup_violations) {
    return true;
  }
  sta::dbSta* sta = resizer.sta();
  sta->findRequireds();
  const sta::Slack setup_slack = vertexCachedSlack(
      drvr_vertex, nullptr, sta::MinMax::max(), nullptr, resizer.staState());
  return sta::delayInf(setup_slack, sta)
         || sta::delayAsFloat(setup_slack)
                > static_cast<float>(run_config.setup_slack_margin);
}

double cellPhysicalArea(const odb::dbMaster* master,
                        const sta::LibertyCell* cell)
{
  if (master != nullptr && master->getArea() > 0) {
    return static_cast<double>(master->getArea());
  }
  return static_cast<double>(cell->area());
}

void appendHigherVtCells(Resizer& resizer,
                         sta::LibertyCell* current_cell,
                         const std::string& drvr_port_name,
                         std::unordered_set<const sta::LibertyCell*>& seen,
                         std::vector<sta::LibertyCell*>& out_cells)
{
  if (!resizer.canVtSwap(current_cell)) {
    return;
  }
  const sta::LibertyCellSeq vt_cells = resizer.getVTEquivCells(current_cell);
  const std::optional<float> cur_leak = resizer.cellLeakage(current_cell);
  const sta::Scene* ref_scene = resizer.sta()->cmdScene();
  const size_t ref_lib_ap = ref_scene->libertyIndex(sta::MinMax::min());
  const auto scene_port = [&](const sta::LibertyCell* cell) {
    const sta::LibertyPort* port = cell->findLibertyPort(drvr_port_name);
    return port != nullptr ? port->scenePort(ref_lib_ap) : nullptr;
  };
  const sta::LibertyPort* cur_port = scene_port(current_cell);
  const float cur_r_rise = cur_port != nullptr
                               ? cur_port->driveResistance(
                                     sta::RiseFall::rise(), sta::MinMax::min())
                               : 0.0f;
  const float cur_r_fall = cur_port != nullptr
                               ? cur_port->driveResistance(
                                     sta::RiseFall::fall(), sta::MinMax::min())
                               : 0.0f;
  for (sta::LibertyCell* equiv : vt_cells) {
    if (equiv == nullptr || !seen.insert(equiv).second) {
      continue;
    }
    // Check leakage (when available) AND non-faster drive resistance
    // independently so higher-VT swaps never pick a faster drive cell.
    const std::optional<float> equiv_leak = resizer.cellLeakage(equiv);
    if (cur_leak.has_value() && equiv_leak.has_value()
        && *equiv_leak > *cur_leak) {
      continue;
    }
    if (cur_port != nullptr) {
      const sta::LibertyPort* eq_port = scene_port(equiv);
      if (eq_port == nullptr) {
        continue;
      }
      const float eq_r_rise
          = eq_port->driveResistance(sta::RiseFall::rise(), sta::MinMax::min());
      const float eq_r_fall
          = eq_port->driveResistance(sta::RiseFall::fall(), sta::MinMax::min());
      if (eq_r_rise < cur_r_rise || eq_r_fall < cur_r_fall) {
        continue;
      }
    }
    out_cells.push_back(equiv);
  }
}

void appendSmallerDriveCells(Resizer& resizer,
                             sta::LibertyCell* current_cell,
                             odb::dbMaster* current_master,
                             const std::string& drvr_port_name,
                             std::unordered_set<const sta::LibertyCell*>& seen,
                             std::vector<sta::LibertyCell*>& out_cells)
{
  const sta::dbNetwork* db_network = resizer.dbNetwork();
  const int current_vt = resizer.cellVTType(current_master).vt_index;
  const double current_area = cellPhysicalArea(current_master, current_cell);
  const sta::Scene* ref_scene = resizer.sta()->cmdScene();
  const size_t ref_lib_ap = ref_scene->libertyIndex(sta::MinMax::min());
  const auto scene_port = [&](const sta::LibertyCell* cell) {
    const sta::LibertyPort* port = cell->findLibertyPort(drvr_port_name);
    return port != nullptr ? port->scenePort(ref_lib_ap) : nullptr;
  };
  const sta::LibertyPort* cur_port = scene_port(current_cell);
  if (cur_port == nullptr) {
    return;
  }
  const float cur_r_rise
      = cur_port->driveResistance(sta::RiseFall::rise(), sta::MinMax::min());
  const float cur_r_fall
      = cur_port->driveResistance(sta::RiseFall::fall(), sta::MinMax::min());
  for (sta::LibertyCell* swappable : resizer.getSwappableCells(current_cell)) {
    if (swappable == nullptr || !seen.insert(swappable).second) {
      continue;
    }
    odb::dbMaster* swap_master = db_network->staToDb(swappable);
    if (swap_master == nullptr
        || resizer.cellVTType(swap_master).vt_index != current_vt) {
      continue;
    }
    const double swap_area = cellPhysicalArea(swap_master, swappable);
    if (current_area > 0.0 && swap_area > current_area) {
      continue;
    }
    const sta::LibertyPort* swap_port = scene_port(swappable);
    if (swap_port == nullptr) {
      continue;
    }
    const float swap_r_rise
        = swap_port->driveResistance(sta::RiseFall::rise(), sta::MinMax::min());
    const float swap_r_fall
        = swap_port->driveResistance(sta::RiseFall::fall(), sta::MinMax::min());
    if (swap_r_rise < cur_r_rise || swap_r_fall < cur_r_fall
        || (swap_r_rise <= cur_r_rise && swap_r_fall <= cur_r_fall)) {
      continue;
    }
    out_cells.push_back(swappable);
  }
}

bool isHoldSlowdownTargetEligible(const CellSwapGenerator& generator,
                                  const Target& target,
                                  sta::LibertyCell*& current_cell,
                                  const std::string*& drvr_port_name)
{
  Resizer& resizer = generator.resizer();
  if (!target.estimator_context.has_value()
      || target.minMax(resizer) != sta::MinMax::min()) {
    return false;
  }
  if (!sta::fuzzyLess(target.slack, generator.runConfig().hold_slack_margin)) {
    return false;
  }
  if (resizer.isClockTreeDriver(target.driver_pin)) {
    return false;
  }

  sta::Instance* inst = target.inst(resizer);
  if (!resizer.isEditableLogicStdCell(inst) || resizer.isFixed(inst)) {
    return false;
  }
  current_cell = resizer.network()->libertyCell(inst);
  if (current_cell == nullptr
      || !resizer.isSingleOutputCombinational(current_cell)) {
    return false;
  }

  sta::Vertex* drvr_vertex = target.vertex(resizer);
  if (drvr_vertex == nullptr
      || !hasSetupHeadroom(resizer, generator.runConfig(), drvr_vertex)) {
    return false;
  }

  const SelectedArc* min_arc = targetMinArc(target);
  if (min_arc == nullptr) {
    return false;
  }
  drvr_port_name = &targetOutputPortName(*min_arc);
  return true;
}

void prepareSharedHoldSlowdownInput(const CellSwapGenerator& generator,
                                    HoldSlowdownCache& cache,
                                    Target& target)
{
  const SelectedArc* min_arc = targetMinArc(target);
  if (min_arc == nullptr) {
    return;
  }
  Resizer& resizer = generator.resizer();
  sta::LibertyCell* current_cell
      = resizer.network()->libertyCell(target.inst(resizer));
  if (current_cell != nullptr) {
    static_cast<void>(cache.prepareOptions(
        generator, current_cell, targetOutputPortName(*min_arc)));
  }

  if (target.hold_slowdown_input != nullptr) {
    return;
  }

  const OptimizerRunConfig& run_config = generator.runConfig();
  auto input = std::make_shared<HoldSlowdownInput>();
  const float target_deficit
      = std::max(0.0f,
                 static_cast<float>(run_config.hold_slack_margin)
                     - sta::delayAsFloat(target.slack));
  input->hold_deficit = target_deficit;
  if (!target.hold_covered_endpoints.empty()) {
    input->covered_endpoints = target.hold_covered_endpoints;
    for (const HoldCoveredEndpoint& ep : input->covered_endpoints) {
      input->hold_deficit = std::max(input->hold_deficit, ep.hold_deficit);
    }
  } else {
    input->covered_endpoints.push_back({
        .pin = target.violatedEndpointPin(resizer),
        .hold_deficit = target_deficit,
    });
  }
  input->allow_setup_violations = run_config.allow_setup_violations;
  input->max_checks = collectMaxChecks(resizer, run_config, target);
  target.hold_slowdown_input = std::move(input);
}

}  // namespace

void HoldSlowdownCache::clear()
{
  options_cache_.clear();
  limits_cache_.clear();
  cost_savings_cache_.clear();
}

const HoldSlowdownCache::OptionList& HoldSlowdownCache::ensureOptions(
    Resizer& resizer,
    const OptimizerRunConfig& run_config,
    const CellSwapGenerator* generator,
    sta::LibertyCell* current_cell,
    const std::string& drvr_port_name)
{
  const OptionKey key{current_cell, drvr_port_name};
  auto it = options_cache_.find(key);
  if (it == options_cache_.end()) {
    OptionList list;
    if (odb::dbMaster* current_master
        = resizer.dbNetwork()->staToDb(current_cell)) {
      std::unordered_set<const sta::LibertyCell*> seen{current_cell};
      if (!run_config.skip_vt_swap) {
        appendHigherVtCells(
            resizer, current_cell, drvr_port_name, seen, list.vt_cells);
      }
      appendSmallerDriveCells(resizer,
                              current_cell,
                              current_master,
                              drvr_port_name,
                              seen,
                              list.size_down_cells);
    }
    it = options_cache_.emplace(key, std::move(list)).first;
  }

  if (generator != nullptr) {
    const MoveGenerator::CellCosts current_costs
        = generator->cellCosts(current_cell);
    const auto cache_cell = [&](sta::LibertyCell* cand) {
      const OptionKey lim_key{cand, drvr_port_name};
      if (!limits_cache_.contains(lim_key)) {
        limits_cache_.emplace(lim_key,
                              HoldSlowdownCellLimits{
                                  .scene_max_cap_limits = sceneOutputMaxCaps(
                                      resizer, cand, drvr_port_name),
                                  .scene_max_slew_limits = sceneOutputMaxSlews(
                                      resizer, cand, drvr_port_name),
                              });
      }
      const PairKey pair_key{current_cell, cand};
      if (!cost_savings_cache_.contains(pair_key)) {
        const float cost_ratio
            = generator->cellCostRatio(current_costs, cand).value_or(1.0f);
        cost_savings_cache_.emplace(pair_key,
                                    std::clamp(1.0f - cost_ratio, 0.0f, 1.0f));
      }
    };
    for (sta::LibertyCell* cell : it->second.vt_cells) {
      cache_cell(cell);
    }
    for (sta::LibertyCell* cell : it->second.size_down_cells) {
      cache_cell(cell);
    }
  }
  return it->second;
}

const HoldSlowdownCache::OptionList& HoldSlowdownCache::prepareOptions(
    const CellSwapGenerator& generator,
    sta::LibertyCell* current_cell,
    const std::string& drvr_port_name)
{
  return ensureOptions(generator.resizer(),
                       generator.runConfig(),
                       &generator,
                       current_cell,
                       drvr_port_name);
}

bool HoldSlowdownCache::hasAnyOption(Resizer& resizer,
                                     const OptimizerRunConfig& run_config,
                                     sta::LibertyCell* current_cell,
                                     const std::string& drvr_port_name)
{
  if (current_cell == nullptr) {
    return false;
  }
  const OptionList& list = ensureOptions(
      resizer, run_config, nullptr, current_cell, drvr_port_name);
  return !list.vt_cells.empty() || !list.size_down_cells.empty();
}

const HoldSlowdownCache::OptionList* HoldSlowdownCache::findOptions(
    sta::LibertyCell* current_cell,
    const std::string& drvr_port_name) const
{
  const auto it = options_cache_.find({current_cell, drvr_port_name});
  return it != options_cache_.end() ? &it->second : nullptr;
}

const HoldSlowdownCellLimits* HoldSlowdownCache::findLimits(
    const sta::LibertyCell* candidate_cell,
    const std::string& drvr_port_name) const
{
  const auto it = limits_cache_.find({candidate_cell, drvr_port_name});
  return it != limits_cache_.end() ? &it->second : nullptr;
}

float HoldSlowdownCache::costSavings(
    const sta::LibertyCell* current_cell,
    const sta::LibertyCell* candidate_cell) const
{
  const auto it = cost_savings_cache_.find({current_cell, candidate_cell});
  return it != cost_savings_cache_.end() ? it->second : 0.0f;
}

bool HoldVtSwapStrategy::isApplicable(const CellSwapGenerator& generator,
                                      const Target& target) const
{
  if (generator.runConfig().skip_vt_swap) {
    return false;
  }
  sta::LibertyCell* current_cell = nullptr;
  const std::string* drvr_port_name = nullptr;
  if (!isHoldSlowdownTargetEligible(
          generator, target, current_cell, drvr_port_name)) {
    return false;
  }
  return !cache_.prepareOptions(generator, current_cell, *drvr_port_name)
              .vt_cells.empty();
}

void HoldVtSwapStrategy::prepareInputs(const CellSwapGenerator& generator,
                                       Target& target) const
{
  prepareSharedHoldSlowdownInput(generator, cache_, target);
}

CellSwapStrategy::CandidateOptions HoldVtSwapStrategy::enumerate(
    const CellSwapGenerator& generator,
    const Target& target) const
{
  CandidateOptions out;
  const SelectedArc* min_arc = targetMinArc(target);
  if (target.hold_slowdown_input == nullptr || min_arc == nullptr) {
    return out;
  }
  sta::LibertyCell* current_cell = generator.resizer().network()->libertyCell(
      target.inst(generator.resizer()));
  if (const HoldSlowdownCache::OptionList* opts
      = cache_.findOptions(current_cell, targetOutputPortName(*min_arc))) {
    out.cells = opts->vt_cells;
  }
  return out;
}

bool HoldSizeDownStrategy::isApplicable(const CellSwapGenerator& generator,
                                        const Target& target) const
{
  sta::LibertyCell* current_cell = nullptr;
  const std::string* drvr_port_name = nullptr;
  if (!isHoldSlowdownTargetEligible(
          generator, target, current_cell, drvr_port_name)) {
    return false;
  }
  return !cache_.prepareOptions(generator, current_cell, *drvr_port_name)
              .size_down_cells.empty();
}

void HoldSizeDownStrategy::prepareInputs(const CellSwapGenerator& generator,
                                         Target& target) const
{
  prepareSharedHoldSlowdownInput(generator, cache_, target);
}

CellSwapStrategy::CandidateOptions HoldSizeDownStrategy::enumerate(
    const CellSwapGenerator& generator,
    const Target& target) const
{
  CandidateOptions out;
  const SelectedArc* min_arc = targetMinArc(target);
  if (target.hold_slowdown_input == nullptr || min_arc == nullptr) {
    return out;
  }
  sta::LibertyCell* current_cell = generator.resizer().network()->libertyCell(
      target.inst(generator.resizer()));
  if (const HoldSlowdownCache::OptionList* opts
      = cache_.findOptions(current_cell, targetOutputPortName(*min_arc))) {
    out.cells = opts->size_down_cells;
  }
  return out;
}

}  // namespace rsz
