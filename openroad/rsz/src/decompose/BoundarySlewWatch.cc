// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "BoundarySlewWatch.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DecomposeTypes.hh"
#include "ElectricalLimits.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/InputDrive.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

constexpr float kCapSlackEps = 1.0e-19f;

// The slew limit of `pin` on edge `rf` in `scene`, as OpenSTA's CheckSlews
// finds it: the design and Liberty port limits, then the clock limits of
// `clks` and the SDC limits of a top-level port.
bool findPinSceneEdgeSlewLimit(sta::dbSta* sta,
                               const sta::Pin* pin,
                               const sta::Scene* scene,
                               const sta::RiseFall* rf,
                               const sta::MinMax* max_mm,
                               const sta::ConstClockSet& clks,
                               float& limit_out)
{
  const sta::Network* network = sta->network();
  const sta::Mode* mode = scene->mode();
  const sta::Sdc* sdc = mode->sdc();
  const sta::ClkNetwork* clk_net = mode->clkNetwork();
  float limit = 0.0f;
  bool exists = false;
  const auto tighten = [&](const float cand, const bool cand_exists) {
    if (cand_exists && (!exists || max_mm->compare(limit, cand))) {
      limit = cand;
      exists = true;
    }
  };
  float lim1 = 0.0f;
  bool ex1 = false;

  // Design and Liberty port limits.  A port whose cell this scene's library
  // lacks keeps its own Liberty limit.
  findPortSlewLimit(sta, network->libertyPort(pin), scene, max_mm, lim1, ex1);
  tighten(lim1, ex1);
  if (!clks.empty()) {
    const sta::PathClkOrData clk_data = clk_net->isIdealClock(pin)
                                            ? sta::PathClkOrData::clk
                                            : sta::PathClkOrData::data;
    for (const sta::Clock* clk : clks) {
      sdc->slewLimit(clk, rf, clk_data, max_mm, lim1, ex1);
      tighten(lim1, ex1);
    }
  }
  if (network->isTopLevelPort(pin)) {
    sta::Port* port = network->port(pin);
    sdc->slewLimit(port, max_mm, lim1, ex1);
    tighten(lim1, ex1);
    if (const sta::InputDrive* drive = sdc->findInputDrive(port)) {
      for (const sta::RiseFall* drf : sta::RiseFall::range()) {
        const sta::LibertyCell* dcell = nullptr;
        const sta::LibertyPort* from_port = nullptr;
        const sta::DriveCellSlews* from_slews = nullptr;
        const sta::LibertyPort* to_port = nullptr;
        drive->driveCell(drf, max_mm, dcell, from_port, from_slews, to_port);
        if (to_port != nullptr) {
          const sta::LibertyPort* sp = to_port->scenePort(scene, max_mm);
          if (sp == nullptr) {
            sp = to_port;
          }
          sp->slewLimit(max_mm, lim1, ex1);
          if (!ex1 && sp->direction()->isAnyOutput()
              && max_mm == sta::MinMax::max()) {
            sp->libertyLibrary()->defaultMaxSlew(lim1, ex1);
          }
          tighten(lim1, ex1);
        }
      }
    }
  }
  if (!exists) {
    return false;
  }
  limit_out = limit;
  return true;
}

// The slew slacks of pin in scene now; a slot without a limit keeps slack 0.
SceneSlewBaseline queryPinSceneSlew(sta::dbSta* sta,
                                    const sta::Pin* pin,
                                    sta::Scene* scene,
                                    const sta::MinMax* max_mm)
{
  SceneSlewBaseline result{.scene = scene};
  const sta::Mode* mode = scene->mode();
  const sta::Sdc* sdc = mode->sdc();
  const sta::ClkNetwork* clk_net = mode->clkNetwork();
  sta::Graph* graph = sta->graph();
  if (graph == nullptr || sdc->isDisabledConstraint(pin)
      || clk_net->isIdealClock(pin)) {
    return result;
  }
  const sta::DcalcAPIndex ap_idx = scene->dcalcAnalysisPtIndex(max_mm);
  const auto eval_vertex = [&](sta::Vertex* vertex, const size_t slot_base) {
    if (vertex == nullptr) {
      return;
    }
    // The clocks matter only for clock slew limits, so skip the path walk
    // without any.
    sta::ConstClockSet clks;
    if (sdc->haveClkSlewLimits()) {
      sta::VertexPathIterator path_iter(vertex, sta);
      while (path_iter.hasNext()) {
        sta::Path* path = path_iter.next();
        if (path->scene(sta) == scene) {
          if (const sta::Clock* clk = path->clock(sta)) {
            clks.insert(clk);
          }
        }
      }
    }
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      float limit = 0.0f;
      if (!findPinSceneEdgeSlewLimit(
              sta, pin, scene, rf, max_mm, clks, limit)) {
        continue;
      }
      const float slew = sta::delayAsFloat(graph->slew(vertex, rf, ap_idx));
      const float slk
          = (max_mm == sta::MinMax::max()) ? (limit - slew) : (slew - limit);
      const size_t slot = slot_base + rf->index();
      result.has_limit_vrf[slot] = true;
      result.pre_slack_vrf[slot] = slk;
    }
  };
  sta::Vertex* ord_vertex = nullptr;
  sta::Vertex* bidir_drvr_vertex = nullptr;
  graph->pinVertices(pin, ord_vertex, bidir_drvr_vertex);
  eval_vertex(ord_vertex, 0U);
  eval_vertex(bidir_drvr_vertex, 2U);
  return result;
}

std::vector<SceneSlewBaseline> queryPinSceneSlews(
    sta::dbSta* sta,
    const sta::Pin* pin,
    const sta::MinMax* max_mm,
    const bool include_unconstrained)
{
  std::vector<SceneSlewBaseline> baselines;
  if (pin == nullptr) {
    return baselines;
  }
  for (sta::Scene* sc : sta->scenes()) {
    const SceneSlewBaseline base = queryPinSceneSlew(sta, pin, sc, max_mm);
    if (include_unconstrained
        || std::ranges::any_of(base.has_limit_vrf, std::identity{})) {
      baselines.push_back(base);
    }
  }
  return baselines;
}

// Whether pin has a slew violation in base's scene that is new or worse than
// base; a default base counts every violation.
bool pinViolatesSceneSlew(sta::dbSta* sta,
                          const sta::Pin* pin,
                          const sta::MinMax* max_mm,
                          const SceneSlewBaseline& base)
{
  if (pin == nullptr || base.scene == nullptr) {
    return false;
  }
  const SceneSlewBaseline post
      = queryPinSceneSlew(sta, pin, base.scene, max_mm);
  for (size_t i = 0; i < SceneSlewBaseline::kSlotCount; ++i) {
    if (!post.has_limit_vrf[i]) {
      continue;
    }
    const float floor_slk
        = base.has_limit_vrf[i] ? std::min(0.0f, base.pre_slack_vrf[i]) : 0.0f;
    if (sta::fuzzyLess(post.pre_slack_vrf[i], floor_slk)) {
      return true;
    }
  }
  return false;
}

bool pinViolatesSceneSlews(sta::dbSta* sta,
                           const sta::Pin* pin,
                           const sta::MinMax* max_mm,
                           const std::vector<SceneSlewBaseline>& baselines)
{
  return std::ranges::any_of(baselines, [&](const SceneSlewBaseline& base) {
    return pinViolatesSceneSlew(sta, pin, max_mm, base);
  });
}

bool pinViolatesZeroSlewAnyScene(sta::dbSta* sta,
                                 const sta::Pin* pin,
                                 const sta::MinMax* max_mm)
{
  return std::ranges::any_of(sta->scenes(), [&](sta::Scene* sc) {
    return pinViolatesSceneSlew(sta, pin, max_mm, {.scene = sc});
  });
}

std::vector<SceneCapBaseline> queryPinSceneCaps(
    sta::dbSta* sta,
    const sta::Pin* pin,
    const sta::MinMax* max_mm,
    const bool include_unconstrained,
    Resizer* resizer = nullptr,
    const sta::Pin* victim_in_pin = nullptr)
{
  std::vector<SceneCapBaseline> baselines;
  if (pin == nullptr) {
    return baselines;
  }
  for (sta::Scene* sc : sta->scenes()) {
    if (resizer != nullptr && victim_in_pin != nullptr
        && resizer->skipsFaninMaxCap(victim_in_pin, sc->mode())) {
      continue;
    }
    float limit = 0.0f;
    if (findPinMaxCapacitance(sta, pin, sc, max_mm, limit)) {
      const std::array<float, 2> load_rf = pinLoadCapRf(sta, pin, sc, max_mm);
      baselines.push_back({
          .scene = sc,
          .pre_slack_rf = {limit - load_rf[0], limit - load_rf[1]},
      });
    } else if (include_unconstrained) {
      baselines.push_back({.scene = sc, .pre_slack_rf = {0.0f, 0.0f}});
    }
  }
  return baselines;
}

// Whether pin has a capacitance violation in base's scene that is new or worse
// than base; a default base counts every violation.
bool pinViolatesSceneCap(sta::dbSta* sta,
                         const sta::Pin* pin,
                         const sta::MinMax* max_mm,
                         const SceneCapBaseline& base)
{
  float limit = 0.0f;
  if (pin == nullptr || base.scene == nullptr
      || !findPinMaxCapacitance(sta, pin, base.scene, max_mm, limit)) {
    return false;
  }
  const std::array<float, 2> load_rf
      = pinLoadCapRf(sta, pin, base.scene, max_mm);
  for (int i = 0; i < 2; ++i) {
    const float post_slk = limit - load_rf[i];
    const float floor_slk = std::min(0.0f, base.pre_slack_rf[i]);
    if (post_slk < floor_slk - kCapSlackEps) {
      return true;
    }
  }
  return false;
}

bool pinViolatesSceneCaps(sta::dbSta* sta,
                          const sta::Pin* pin,
                          const sta::MinMax* max_mm,
                          const std::vector<SceneCapBaseline>& baselines)
{
  return std::ranges::any_of(baselines, [&](const SceneCapBaseline& base) {
    return pinViolatesSceneCap(sta, pin, max_mm, base);
  });
}

bool pinViolatesZeroCapAnyScene(sta::dbSta* sta,
                                const sta::Pin* pin,
                                const sta::MinMax* max_mm)
{
  return std::ranges::any_of(sta->scenes(), [&](sta::Scene* sc) {
    return pinViolatesSceneCap(sta, pin, max_mm, {.scene = sc});
  });
}

void appendWatchedNetPins(odb::dbNet* net,
                          const bool loads_only,
                          const odb::dbInst* db_orig,
                          const odb::dbInst* db_sink,
                          const sta::Pin* victim_in_pin,
                          Resizer& resizer,
                          sta::dbNetwork* db_network,
                          sta::dbSta* sta,
                          const sta::MinMax* max_mm,
                          std::vector<BoundarySlewPin>& dst_slews,
                          std::vector<BoundaryCapDriver>* dst_caps)
{
  if (net == nullptr) {
    return;
  }
  const uint32_t net_id = net->getId();
  // Watch one pin of the net, named by its dbBTerm or dbMTerm.
  const auto watch_pin = [&](const sta::Pin* pin, const WatchedPinRef& ref) {
    if (pin == nullptr || (loads_only && !db_network->isLoad(pin))) {
      return;
    }
    std::vector<SceneSlewBaseline> slacks
        = queryPinSceneSlews(sta, pin, max_mm, /*include_unconstrained=*/false);
    if (!slacks.empty()) {
      dst_slews.push_back({.ref = ref, .scene_slacks = std::move(slacks)});
    }
    if (dst_caps != nullptr && db_network->isDriver(pin)) {
      std::vector<SceneCapBaseline> caps
          = queryPinSceneCaps(sta,
                              pin,
                              max_mm,
                              /*include_unconstrained=*/false,
                              &resizer,
                              victim_in_pin);
      if (!caps.empty()) {
        dst_caps->push_back({.ref = ref, .scene_caps = std::move(caps)});
      }
    }
  };
  for (odb::dbBTerm* bterm : net->getBTerms()) {
    watch_pin(db_network->dbToSta(bterm),
              {
                  .is_bterm = true,
                  .net_id = net_id,
                  .obj_id = bterm->getId(),
                  .term_name = bterm->getName(),
              });
  }
  for (odb::dbITerm* iterm : net->getITerms()) {
    odb::dbInst* owner = iterm->getInst();
    if (owner != db_orig && owner != db_sink) {
      watch_pin(db_network->dbToSta(iterm),
                {
                    .is_bterm = false,
                    .net_id = net_id,
                    .obj_id = owner->getId(),
                    .term_name = iterm->getMTerm()->getName(),
                });
    }
  }
}

void recordVictimInNetSlew(const uint32_t net_id,
                           const sta::Pin* victim_pin,
                           sta::dbSta* sta,
                           const sta::MinMax* max_mm,
                           std::vector<VictimInNetSlewBaseline>& dst)
{
  std::vector<SceneSlewBaseline> pin_slacks = queryPinSceneSlews(
      sta, victim_pin, max_mm, /*include_unconstrained=*/true);
  for (VictimInNetSlewBaseline& existing : dst) {
    if (existing.net_id != net_id) {
      continue;
    }
    for (const SceneSlewBaseline& sb : pin_slacks) {
      for (SceneSlewBaseline& eb : existing.scene_slacks) {
        if (eb.scene == sb.scene) {
          for (size_t i = 0; i < SceneSlewBaseline::kSlotCount; ++i) {
            if (sb.has_limit_vrf[i]) {
              eb.pre_slack_vrf[i]
                  = eb.has_limit_vrf[i]
                        ? std::min(eb.pre_slack_vrf[i], sb.pre_slack_vrf[i])
                        : sb.pre_slack_vrf[i];
              eb.has_limit_vrf[i] = true;
            }
          }
        }
      }
    }
    return;
  }
  dst.push_back({.net_id = net_id, .scene_slacks = std::move(pin_slacks)});
}

const sta::Pin* resolveWatchedPin(odb::dbBlock* block,
                                  sta::dbNetwork* db_network,
                                  const WatchedPinRef& ref)
{
  odb::dbNet* net = odb::dbNet::getValidNet(block, ref.net_id);
  if (net == nullptr) {
    return nullptr;
  }
  if (ref.is_bterm) {
    odb::dbBTerm* bterm = block->findBTerm(ref.term_name.c_str());
    return (bterm != nullptr && bterm->getNet() == net)
               ? db_network->dbToSta(bterm)
               : nullptr;
  }
  odb::dbInst* inst = odb::dbInst::getValidInst(block, ref.obj_id);
  odb::dbITerm* iterm
      = inst != nullptr ? inst->findITerm(ref.term_name.c_str()) : nullptr;
  return (iterm != nullptr && iterm->getNet() == net)
             ? db_network->dbToSta(iterm)
             : nullptr;
}

bool createdInstsViolateElec(const BoundarySlewWatch& watch,
                             odb::dbBlock* block,
                             odb::dbNet* out_net,
                             sta::dbNetwork* db_network,
                             sta::dbSta* sta,
                             const sta::MinMax* max_mm)
{
  for (const uint32_t inst_id : watch.created_inst_ids) {
    odb::dbInst* inst = odb::dbInst::getValidInst(block, inst_id);
    if (inst == nullptr) {
      continue;
    }
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (iterm->getSigType().isSupply()) {
        continue;
      }
      odb::dbNet* net = iterm->getNet();
      const sta::Pin* pin = db_network->dbToSta(iterm);
      if (net == nullptr || pin == nullptr) {
        continue;
      }
      if (db_network->isDriver(pin)) {
        if (net != out_net
            && (pinViolatesZeroSlewAnyScene(sta, pin, max_mm)
                || pinViolatesZeroCapAnyScene(sta, pin, max_mm))) {
          return true;
        }
        continue;
      }
      if (!db_network->isLoad(pin)) {
        continue;
      }
      const uint32_t nid = net->getId();
      const VictimInNetSlewBaseline* base = nullptr;
      for (const VictimInNetSlewBaseline& entry : watch.victim_in_net_slews) {
        if (entry.net_id == nid) {
          base = &entry;
          break;
        }
      }
      if (base != nullptr) {
        if (pinViolatesSceneSlews(sta, pin, max_mm, base->scene_slacks)) {
          return true;
        }
      } else if (pinViolatesZeroSlewAnyScene(sta, pin, max_mm)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

BoundarySlewWatch BoundarySlewWatch::capture(Resizer& resizer,
                                             const DecompPlan& plan)
{
  BoundarySlewWatch watch;
  sta::dbNetwork* db_network = resizer.dbNetwork();
  sta::dbSta* sta = resizer.sta();
  const sta::MinMax* max_mm = resizer.maxAnalysisMode();
  odb::dbBlock* block = db_network->block();
  if (!plan.valid()) {
    return watch;
  }
  odb::dbInst* db_orig = block->findInst(plan.orig_inst_name.c_str());
  odb::dbInst* db_sink = plan.isSupergate()
                             ? block->findInst(plan.sink_inst_name.c_str())
                             : nullptr;
  odb::dbInst* db_root = plan.isSupergate() ? db_sink : db_orig;
  const sta::LibertyPort* out_port = plan.rootOutPort();
  if (db_root == nullptr || out_port == nullptr) {
    return watch;
  }
  sta::Instance* root_inst = db_network->dbToSta(db_root);
  const sta::Pin* out_pin = db_network->findPin(root_inst, out_port);
  odb::dbNet* out_flat
      = out_pin != nullptr ? db_network->flatNet(out_pin) : nullptr;
  if (out_flat == nullptr) {
    return watch;
  }
  odb::dbNet* mid_flat = nullptr;
  if (db_sink != nullptr && db_orig != nullptr
      && plan.orig_out_port != nullptr) {
    const sta::Pin* mid_pin
        = db_network->findPin(db_network->dbToSta(db_orig), plan.orig_out_port);
    if (mid_pin != nullptr) {
      mid_flat = db_network->flatNet(mid_pin);
    }
  }
  sta->checkSlewsPreamble();
  sta->checkCapacitancesPreamble(sta->scenes());
  watch.out_net_id = out_flat->getId();
  watch.out_drvr_slacks = queryPinSceneSlews(
      sta, out_pin, max_mm, /*include_unconstrained=*/true);
  watch.out_drvr_caps
      = queryPinSceneCaps(sta, out_pin, max_mm, /*include_unconstrained=*/true);
  appendWatchedNetPins(out_flat,
                       /*loads_only=*/true,
                       db_orig,
                       db_sink,
                       nullptr,
                       resizer,
                       db_network,
                       sta,
                       max_mm,
                       watch.pins,
                       nullptr);
  std::unordered_set<uint32_t> visited_nets{out_flat->getId()};
  if (mid_flat != nullptr) {
    visited_nets.insert(mid_flat->getId());
  }
  for (odb::dbInst* victim : {db_orig, db_sink}) {
    if (victim == nullptr) {
      continue;
    }
    for (odb::dbITerm* iterm : victim->getITerms()) {
      if (iterm->getSigType().isSupply()) {
        continue;
      }
      odb::dbNet* fn = iterm->getNet();
      if (fn == nullptr || fn == out_flat || fn == mid_flat) {
        continue;
      }
      const sta::Pin* vpin = db_network->dbToSta(iterm);
      if (vpin != nullptr && db_network->isLoad(vpin)) {
        recordVictimInNetSlew(
            fn->getId(), vpin, sta, max_mm, watch.victim_in_net_slews);
      }
      if (!visited_nets.insert(fn->getId()).second) {
        continue;
      }
      appendWatchedNetPins(fn,
                           /*loads_only=*/false,
                           db_orig,
                           db_sink,
                           vpin,
                           resizer,
                           db_network,
                           sta,
                           max_mm,
                           watch.pins,
                           &watch.cap_drivers);
    }
  }
  return watch;
}

void BoundarySlewWatch::recordCreatedInsts(
    const Resizer& resizer,
    const std::vector<sta::Instance*>& created_insts)
{
  created_inst_ids.clear();
  sta::dbNetwork* db_network = resizer.dbNetwork();
  created_inst_ids.reserve(created_insts.size());
  for (sta::Instance* inst : created_insts) {
    if (odb::dbInst* dbi = db_network->staToDb(inst)) {
      created_inst_ids.push_back(dbi->getId());
    }
  }
}

bool BoundarySlewWatch::violated(const Resizer& resizer) const
{
  if (!active()) {
    return false;
  }
  sta::dbNetwork* db_network = resizer.dbNetwork();
  sta::dbSta* sta = resizer.sta();
  const sta::MinMax* max_mm = resizer.maxAnalysisMode();
  odb::dbBlock* block = db_network->block();
  sta->checkSlewsPreamble();
  sta->checkCapacitancesPreamble(sta->scenes());
  odb::dbNet* out_net
      = out_net_id != 0U ? odb::dbNet::getValidNet(block, out_net_id) : nullptr;
  if (out_net != nullptr) {
    for (odb::dbITerm* iterm : out_net->getITerms()) {
      const sta::Pin* pin = db_network->dbToSta(iterm);
      if (pin == nullptr || !db_network->isDriver(pin)) {
        continue;
      }
      if (pinViolatesSceneSlews(sta, pin, max_mm, out_drvr_slacks)
          || pinViolatesSceneCaps(sta, pin, max_mm, out_drvr_caps)) {
        return true;
      }
    }
  }
  for (const BoundarySlewPin& rec : pins) {
    const sta::Pin* pin = resolveWatchedPin(block, db_network, rec.ref);
    if (pin != nullptr
        && pinViolatesSceneSlews(sta, pin, max_mm, rec.scene_slacks)) {
      return true;
    }
  }
  for (const BoundaryCapDriver& drv : cap_drivers) {
    const sta::Pin* pin = resolveWatchedPin(block, db_network, drv.ref);
    if (pin != nullptr
        && pinViolatesSceneCaps(sta, pin, max_mm, drv.scene_caps)) {
      return true;
    }
  }
  return createdInstsViolateElec(
      *this, block, out_net, db_network, sta, max_mm);
}

}  // namespace rsz
