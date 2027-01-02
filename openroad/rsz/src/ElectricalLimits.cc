// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "ElectricalLimits.hh"

#include <algorithm>
#include <array>
#include <limits>

#include "db_sta/dbSta.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/InputDrive.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

constexpr float kUnsetLimitSentinel = 1.0e20f;

bool sdcHasPropagatedClock(const sta::Sdc* sdc)
{
  if (sdc == nullptr) {
    return false;
  }
  for (const sta::Clock* clk : sdc->clocks()) {
    if (clk->isPropagated()) {
      return true;
    }
    for (const sta::Pin* pin : clk->leafPins()) {
      if (pin != nullptr && sdc->isPropagatedClock(pin)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool findPinMaxCapacitance(sta::dbSta* sta,
                           const sta::Pin* pin,
                           sta::Scene* scene,
                           const sta::MinMax* max_mm,
                           float& limit_out)
{
  limit_out = 0.0f;
  if (pin == nullptr || scene == nullptr) {
    return false;
  }
  const sta::Mode* mode = scene->mode();
  const sta::Network* network = sta->network();
  const sta::Sdc* sdc = scene->sdc();
  bool scene_mapped = true;
  if (network->isTopLevelPort(pin)) {
    sta::Port* port = network->port(pin);
    if (const sta::InputDrive* drive = sdc->findInputDrive(port)) {
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        const sta::LibertyCell* cell = nullptr;
        const sta::LibertyPort* from_port = nullptr;
        const sta::DriveCellSlews* from_slews = nullptr;
        const sta::LibertyPort* to_port = nullptr;
        drive->driveCell(rf, max_mm, cell, from_port, from_slews, to_port);
        if (to_port != nullptr
            && to_port->scenePort(scene, max_mm) == nullptr) {
          scene_mapped = false;
          break;
        }
      }
    }
  } else if (const sta::LibertyPort* lport = network->libertyPort(pin);
             lport != nullptr && lport->scenePort(scene, max_mm) == nullptr) {
    scene_mapped = false;
  }

  float limit = 0.0f;
  bool has_limit = false;
  const auto tighten = [&](const float cand, const bool cand_exists) {
    if (cand_exists && cand >= 0.0f
        && (!has_limit || max_mm->compare(limit, cand))) {
      limit = cand;
      has_limit = true;
    }
  };
  if (scene_mapped) {
    float cap = 0.0f;
    float slack = 0.0f;
    const sta::RiseFall* rf = nullptr;
    const sta::Scene* res_scene = nullptr;
    const sta::SceneSeq sc_seq{scene};
    sta->checkCapacitance(
        pin, sc_seq, max_mm, cap, limit, slack, rf, res_scene);
    has_limit = (res_scene != nullptr && limit >= 0.0f);
  } else if (!sta->isConstant(pin, mode) && !sdc->isDisabledConstraint(pin)
             && !mode->clkNetwork()->isIdealClock(pin)) {
    float lim1 = 0.0f;
    bool ex1 = false;
    sta::Cell* top_cell = network->cell(network->topInstance());
    sdc->capacitanceLimit(top_cell, max_mm, lim1, ex1);
    tighten(lim1, ex1);
    if (network->isTopLevelPort(pin)) {
      sta::Port* port = network->port(pin);
      sdc->capacitanceLimit(port, max_mm, lim1, ex1);
      tighten(lim1, ex1);
      if (const sta::InputDrive* drive = sdc->findInputDrive(port)) {
        for (const sta::RiseFall* rf : sta::RiseFall::range()) {
          const sta::LibertyCell* cell = nullptr;
          const sta::LibertyPort* from_port = nullptr;
          const sta::DriveCellSlews* from_slews = nullptr;
          const sta::LibertyPort* to_port = nullptr;
          drive->driveCell(rf, max_mm, cell, from_port, from_slews, to_port);
          if (to_port != nullptr) {
            const sta::LibertyPort* sp = to_port->scenePort(scene, max_mm);
            const sta::LibertyPort* eff = sp != nullptr ? sp : to_port;
            eff->capacitanceLimit(max_mm, lim1, ex1);
            if (!ex1 && eff->direction()->isAnyOutput()
                && max_mm == sta::MinMax::max()) {
              eff->libertyLibrary()->defaultMaxCapacitance(lim1, ex1);
            }
            tighten(lim1, ex1);
          }
        }
      }
    } else {
      sta::Cell* cell = network->cell(network->instance(pin));
      sdc->capacitanceLimit(cell, max_mm, lim1, ex1);
      tighten(lim1, ex1);
      if (const sta::LibertyPort* lport = network->libertyPort(pin)) {
        lport->capacitanceLimit(max_mm, lim1, ex1);
        if (!ex1 && lport->direction()->isAnyOutput()) {
          lport->libertyLibrary()->defaultMaxCapacitance(lim1, ex1);
        }
        tighten(lim1, ex1);
      }
    }
  }
  if (network->isDriver(pin) && !sta->isConstant(pin, mode)
      && !sdc->isDisabledConstraint(pin)
      && !mode->clkNetwork()->isIdealClock(pin)) {
    float pin_limit = 0.0f;
    bool pin_exists = false;
    sdc->capacitanceLimit(
        const_cast<sta::Pin*>(pin), max_mm, pin_limit, pin_exists);
    tighten(pin_limit, pin_exists);
  }
  if (!has_limit) {
    return false;
  }
  limit_out = limit;
  return true;
}

std::array<float, 2> pinLoadCapRf(const sta::dbSta* sta,
                                  const sta::Pin* drvr_pin,
                                  const sta::Scene* scene,
                                  const sta::MinMax* max_mm)
{
  const sta::GraphDelayCalc* dcalc = sta->graphDelayCalc();
  return {
      dcalc->loadCap(drvr_pin, sta::RiseFall::rise(), scene, max_mm),
      dcalc->loadCap(drvr_pin, sta::RiseFall::fall(), scene, max_mm),
  };
}

std::array<float, 2> driverCapHeadroomRf(sta::dbSta* sta,
                                         const sta::Pin* drvr_pin,
                                         sta::Scene* scene,
                                         const sta::MinMax* max_mm)
{
  float max_cap = 0.0f;
  if (!findPinMaxCapacitance(sta, drvr_pin, scene, max_mm, max_cap)) {
    constexpr float kInf = std::numeric_limits<float>::infinity();
    return {kInf, kInf};
  }
  const std::array<float, 2> load_rf
      = pinLoadCapRf(sta, drvr_pin, scene, max_mm);
  return {
      std::max(0.0f, max_cap - load_rf[0]),
      std::max(0.0f, max_cap - load_rf[1]),
  };
}

float driverFanoutHeadroom(sta::dbSta* sta,
                           const sta::Pin* drvr_pin,
                           const sta::MinMax* max_mm,
                           const float fanout_margin)
{
  float headroom = std::numeric_limits<float>::infinity();
  if (drvr_pin == nullptr) {
    return headroom;
  }
  for (const sta::Mode* mode : sta->modes()) {
    float fanout = 0.0f;
    float max_fanout = 0.0f;
    float fanout_slack = 0.0f;
    sta->checkFanout(drvr_pin, mode, max_mm, fanout, max_fanout, fanout_slack);
    if (max_fanout < 0.5f * kUnsetLimitSentinel) {
      const float eff_max = max_fanout - fanout_margin;
      headroom = std::min(headroom, std::max(0.0f, eff_max - fanout));
    }
  }
  return headroom;
}

void findPortSlewLimit(sta::dbSta* sta,
                       const sta::LibertyPort* lport,
                       const sta::Scene* scene,
                       const sta::MinMax* max_mm,
                       float& limit,
                       bool& exists)
{
  const bool scene_mapped
      = lport == nullptr || lport->scenePort(scene, max_mm) != nullptr;
  sta->findSlewLimit(
      scene_mapped ? lport : nullptr, scene, max_mm, limit, exists);
  if (!scene_mapped) {
    float port_lim = 0.0f;
    bool port_exists = false;
    lport->slewLimit(max_mm, port_lim, port_exists);
    if (!port_exists && lport->direction()->isAnyOutput()
        && max_mm == sta::MinMax::max()) {
      lport->libertyLibrary()->defaultMaxSlew(port_lim, port_exists);
    }
    if (port_exists && (!exists || max_mm->compare(limit, port_lim))) {
      limit = port_lim;
      exists = true;
    }
  }
}

std::array<float, 2> portCapRf(const sta::LibertyPort* port,
                               const sta::MinMax* max_mm)
{
  if (port == nullptr) {
    return {0.0f, 0.0f};
  }
  return {
      port->capacitance(sta::RiseFall::rise(), max_mm),
      port->capacitance(sta::RiseFall::fall(), max_mm),
  };
}

sta::LibertyCell* sceneCellOrSelf(sta::LibertyCell* cell,
                                  const sta::Scene* scene,
                                  const sta::MinMax* max_mm)
{
  sta::LibertyCell* scene_cell = cell != nullptr && scene != nullptr
                                     ? cell->sceneCell(scene, max_mm)
                                     : nullptr;
  return scene_cell != nullptr ? scene_cell : cell;
}

std::array<float, 2> sceneCellPortCapRf(sta::LibertyCell* cell,
                                        const sta::LibertyPort* port,
                                        const sta::Scene* scene,
                                        const sta::MinMax* max_mm)
{
  if (port == nullptr) {
    return {0.0f, 0.0f};
  }
  sta::LibertyCell* sc_cell = sceneCellOrSelf(cell, scene, max_mm);
  const sta::LibertyPort* sc_port
      = sc_cell != nullptr ? sc_cell->findLibertyPort(port->name()) : nullptr;
  return portCapRf(sc_port != nullptr ? sc_port : port, max_mm);
}

float maxPortCap(const sta::LibertyPort* port, const sta::MinMax* max_mm)
{
  const std::array<float, 2> cap_rf = portCapRf(port, max_mm);
  return std::max(cap_rf[0], cap_rf[1]);
}

const sta::Pvt* resolvePvt(const sta::Scene* scene,
                           sta::Instance* inst,
                           const sta::MinMax* min_max)
{
  if (scene == nullptr || min_max == nullptr) {
    return nullptr;
  }
  const sta::Pvt* pvt = scene->sdc()->pvt(inst, min_max);
  if (pvt == nullptr) {
    pvt = scene->sdc()->operatingConditions(min_max);
  }
  return pvt;
}

sta::LibertyCell* resolveSceneMaxCell(sta::LibertyCell* link_cell,
                                      const sta::Scene* scene,
                                      const sta::MinMax* max_mm)
{
  if (link_cell == nullptr) {
    return nullptr;
  }
  if (scene == nullptr) {
    return link_cell;
  }
  const sta::LibertyLibrarySeq& max_libs = scene->libertyLibraries(max_mm);
  sta::LibertyCell* sc = link_cell->sceneCell(scene, max_mm);
  if (max_libs.empty()) {
    return sc != nullptr ? sc : link_cell;
  }
  if (sc == nullptr) {
    return nullptr;
  }
  const sta::LibertyLibrary* sc_lib = sc->libertyLibrary();
  for (const sta::LibertyLibrary* lib : max_libs) {
    if (lib == sc_lib) {
      return sc;
    }
  }
  return nullptr;
}

bool hasPropagatedClockInSta(const sta::dbSta* sta)
{
  for (const sta::Mode* mode : sta->modes()) {
    if (sdcHasPropagatedClock(mode->sdc())) {
      return true;
    }
    for (const auto& [corner, csdc] : mode->cornerSdcs()) {
      static_cast<void>(corner);
      if (sdcHasPropagatedClock(csdc)) {
        return true;
      }
    }
    sta::ClkNetwork* clk_net = mode->clkNetwork();
    if (sta->graph() != nullptr) {
      clk_net->ensureClkNetwork();
      for (const sta::Clock* clk : mode->sdc()->clocks()) {
        const sta::PinSet* clk_pins = clk_net->pins(clk);
        if (clk_pins == nullptr) {
          continue;
        }
        for (const sta::Pin* pin : *clk_pins) {
          if (pin != nullptr
              && (clk_net->isPropagatedClock(pin)
                  || mode->sdc()->isPropagatedClock(pin))) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

const sta::GateTableModel* completeGateTableModel(const sta::TimingArc* arc)
{
  const sta::GateTableModel* model = arc->gateTableModel();
  return model != nullptr && model->delayModel() != nullptr
                 && model->slewModel() != nullptr
             ? model
             : nullptr;
}

void propagateResolvedPinArcs(sta::LibertyCell* scene_cell,
                              sta::LibertyPort* in_port,
                              sta::LibertyPort* out_port,
                              const sta::Pvt* pvt,
                              const std::array<float, 2>& in_arr,
                              const std::array<float, 2>& in_slew,
                              const float load_cap,
                              std::array<float, 2>& out_arr,
                              std::array<float, 2>& out_slew,
                              bool& has_arc)
{
  if (scene_cell == nullptr || in_port == nullptr || out_port == nullptr) {
    return;
  }
  for (const sta::TimingArcSet* arc_set :
       scene_cell->timingArcSets(in_port, out_port)) {
    if (arc_set->role() != sta::TimingRole::combinational()) {
      continue;
    }
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
      const sta::RiseFall* out_rf = arc->toEdge()->asRiseFall();
      const sta::GateTableModel* model = completeGateTableModel(arc);
      if (in_rf == nullptr || out_rf == nullptr || model == nullptr
          || in_arr[in_rf->index()] <= -0.5f * kUnsetLimitSentinel) {
        continue;
      }
      float delay = 0.0f;
      float slew = 0.0f;
      model->gateDelay(pvt, in_slew[in_rf->index()], load_cap, delay, slew);
      const int o_idx = out_rf->index();
      const float cand_arr = in_arr[in_rf->index()] + delay;
      // Merge worst arrival and worst slew independently across all active
      // arcs (matching OpenSTA GraphDelayCalc) so pin order never affects slew.
      out_arr[o_idx] = std::max(out_arr[o_idx], cand_arr);
      out_slew[o_idx] = std::max(out_slew[o_idx], slew);
      has_arc = true;
    }
  }
}

void propagatePinArcs(sta::LibertyCell* scene_cell,
                      const sta::LibertyPort* in_port_ref,
                      const sta::LibertyPort* out_port_ref,
                      const sta::Pvt* pvt,
                      const std::array<float, 2>& in_arr,
                      const std::array<float, 2>& in_slew,
                      const float load_cap,
                      std::array<float, 2>& out_arr,
                      std::array<float, 2>& out_slew,
                      bool& has_arc)
{
  if (scene_cell == nullptr || in_port_ref == nullptr
      || out_port_ref == nullptr) {
    return;
  }
  sta::LibertyPort* in_port = scene_cell->findLibertyPort(in_port_ref->name());
  sta::LibertyPort* out_port
      = scene_cell->findLibertyPort(out_port_ref->name());
  propagateResolvedPinArcs(scene_cell,
                           in_port,
                           out_port,
                           pvt,
                           in_arr,
                           in_slew,
                           load_cap,
                           out_arr,
                           out_slew,
                           has_arc);
}

}  // namespace rsz
