// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DecomposeGuard.hh"

#include <cstdint>
#include <memory>
#include <unordered_set>
#include <variant>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "power/Power.hh"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/DisabledPorts.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDelay.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

// Whether any disable is left in dc, whose sets may have been emptied.
bool hasActiveDisable(const sta::DisabledCellPorts* dc)
{
  const auto non_empty
      = [](const auto* set) { return set != nullptr && !set->empty(); };
  return dc != nullptr
         && (dc->all() || non_empty(dc->from()) || non_empty(dc->to())
             || non_empty(dc->fromTo()) || non_empty(dc->timingArcSets()));
}

bool sdcDisablesCellOrPort(const sta::Sdc* sdc, const sta::LibertyCell* cell)
{
  if (sdc == nullptr || cell == nullptr) {
    return false;
  }
  if (sdc->isDisableClockGatingCheck(cell)) {
    return true;
  }
  if (const sta::DisabledCellPortsMap* cmap = sdc->disabledCellPorts()) {
    const sta::DisabledCellPortsMap::const_iterator it
        = cmap->find(const_cast<sta::LibertyCell*>(cell));
    if (it != cmap->end() && hasActiveDisable(it->second)) {
      return true;
    }
  }
  if (const sta::LibertyPortSet* dports = sdc->disabledLibPorts();
      dports != nullptr && !dports->empty()) {
    sta::LibertyCellPortIterator port_iter(cell);
    while (port_iter.hasNext()) {
      if (dports->contains(port_iter.next())) {
        return true;
      }
    }
  }
  return false;
}

bool hasClkSenseConstraint(const sta::Sdc* sdc, const sta::Pin* pin)
{
  const sta::RiseFall* rise = sta::RiseFall::rise();
  const sta::RiseFall* fall = sta::RiseFall::fall();
  if (sdc->clkStopPropagation(nullptr, nullptr, rise, pin, rise)
      || sdc->clkStopPropagation(nullptr, nullptr, rise, pin, fall)) {
    return true;
  }
  for (const sta::Clock* clk : sdc->clocks()) {
    if (sdc->clkStopPropagation(clk, nullptr, rise, pin, rise)
        || sdc->clkStopPropagation(clk, nullptr, rise, pin, fall)) {
      return true;
    }
  }
  return false;
}

bool sdcConstrainsPin(const sta::Sdc* sdc, const sta::Pin* pin)
{
  return sdc != nullptr
         && (sdc->isConstrained(pin) || sdc->isDisabledConstraint(pin)
             || sdc->hasInputDelay(pin) || sdc->hasOutputDelay(pin)
             || sdc->isDisableClockGatingCheck(pin)
             || sdc->drvrPinHasWireCap(pin) || hasClkSenseConstraint(sdc, pin));
}

bool sdcConstrainsNet(const sta::Sdc* sdc, const sta::Net* net)
{
  if (sdc == nullptr) {
    return false;
  }
  if (sdc->isConstrained(net)) {
    return true;
  }
  for (const sta::MinMax* mm : {sta::MinMax::min(), sta::MinMax::max()}) {
    float volt = 0.0f;
    bool has_volt = false;
    sdc->voltage(net, mm, volt, has_volt);
    if (has_volt) {
      return true;
    }
  }
  return false;
}

// True when pred holds for the SDC of any mode or of any of its corners.
template <typename Pred>
bool anySdc(const sta::dbSta* sta, const Pred& pred)
{
  for (const sta::Mode* mode : sta->modes()) {
    if (pred(mode->sdc())) {
      return true;
    }
    for (const auto& [corner, csdc] : mode->cornerSdcs()) {
      static_cast<void>(corner);
      if (csdc != nullptr && pred(csdc)) {
        return true;
      }
    }
  }
  return false;
}

bool isDisabledWireAnySdc(const sta::dbSta* sta,
                          const sta::Pin* from_pin,
                          const sta::Pin* to_pin)
{
  if (from_pin == nullptr || to_pin == nullptr) {
    return false;
  }
  return anySdc(sta, [&](const sta::Sdc* sdc) {
    return sdc->isDisabledWire(from_pin, to_pin);
  });
}

bool hasEdgeClockLatencyAnySdc(const sta::dbSta* sta, sta::Edge* edge)
{
  if (edge == nullptr) {
    return false;
  }
  return anySdc(sta, [&](const sta::Sdc* sdc) {
    return sdc->graph() != nullptr && sdc->clockLatency(edge) != nullptr;
  });
}

bool isEdgeDelayAnnotated(const sta::Graph* graph,
                          const sta::dbSta* sta,
                          const sta::Edge* edge)
{
  if (edge == nullptr) {
    return false;
  }
  const bool is_wire = edge->isWire();
  const sta::TimingArcSet* arc_set = is_wire ? nullptr : edge->timingArcSet();
  for (const sta::Scene* scene : sta->scenes()) {
    for (const sta::MinMax* mm : {sta::MinMax::min(), sta::MinMax::max()}) {
      const sta::DcalcAPIndex ap = scene->dcalcAnalysisPtIndex(mm);
      if (is_wire) {
        for (const sta::RiseFall* rf : sta::RiseFall::range()) {
          if (graph->wireDelayAnnotated(edge, rf, ap)) {
            return true;
          }
        }
      } else if (arc_set != nullptr) {
        for (const sta::TimingArc* arc : arc_set->arcs()) {
          if (graph->arcDelayAnnotated(edge, arc, ap)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

// A gate with two input pins on one net would map them to two variables,
// and a replacement gate could then get both of its pins on that net.
bool hasInputPinsOnOneNet(odb::dbInst* db_inst)
{
  std::unordered_set<odb::dbNet*> input_nets;
  for (odb::dbITerm* iterm : db_inst->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    if (net != nullptr && iterm->isInputSignal()
        && !input_nets.insert(net).second) {
      return true;
    }
  }
  return false;
}

// Decomposition does not assign regions or groups to the cells it creates,
// so it leaves alone a victim that belongs to either.
bool victimInRegionOrGroup(odb::dbInst* db_inst)
{
  return db_inst->getRegion() != nullptr || db_inst->getGroup() != nullptr;
}

}  // namespace

DecomposeGuard::DecomposeGuard(Resizer& resizer) : resizer_(resizer)
{
}

void DecomposeGuard::resetForBlock()
{
  decomposed_inst_ids_.clear();
  sta_checks_ready_ = false;
  protected_odb_valid_ = false;
  protected_odb_inst_ids_.clear();
}

void DecomposeGuard::refreshCaches() const
{
  refreshSdcConstraintCache();
  refreshProtectedOdbCache();
}

void DecomposeGuard::ensureStaCheckPreambles() const
{
  if (sta_checks_ready_) {
    return;
  }
  if (resizer_.block() != nullptr) {
    sta::dbSta* sta = resizer_.sta();
    sta->checkFanoutPreamble();
    sta->checkCapacitancesPreamble(sta->scenes());
    sta_checks_ready_ = true;
  }
}

void DecomposeGuard::markDecomposedInst(const uint32_t inst_id)
{
  decomposed_inst_ids_.insert(inst_id);
}

void DecomposeGuard::eraseDecomposedInst(const uint32_t inst_id)
{
  decomposed_inst_ids_.erase(inst_id);
}

void DecomposeGuard::indexSdcObjectConstraints(const sta::Sdc* sdc) const
{
  if (sdc == nullptr) {
    return;
  }
  const auto index_pt = [this](sta::ExceptionPt* pt) {
    if (pt == nullptr) {
      return;
    }
    if (sta::PinSet* pins = pt->pins()) {
      sdc_constrained_pins_.insert(pins->begin(), pins->end());
    }
    if (sta::InstanceSet* insts = pt->instances()) {
      sdc_constrained_insts_.insert(insts->begin(), insts->end());
    }
    if (sta::NetSet* nets = pt->nets()) {
      sdc_constrained_nets_.insert(nets->begin(), nets->end());
    }
    if (sta::EdgePinsSet* edges = pt->edges()) {
      for (const sta::EdgePins& edge : *edges) {
        if (edge.first != nullptr) {
          sdc_constrained_pins_.insert(edge.first);
        }
        if (edge.second != nullptr) {
          sdc_constrained_pins_.insert(edge.second);
        }
      }
    }
  };
  const auto index_exc = [&index_pt](const sta::ExceptionPath* exc) {
    if (exc == nullptr) {
      return;
    }
    index_pt(exc->from());
    if (sta::ExceptionThruSeq* thrus = exc->thrus()) {
      for (sta::ExceptionThru* thru : *thrus) {
        index_pt(thru);
      }
    }
    index_pt(exc->to());
  };

  for (const sta::ExceptionPath* exc : sdc->exceptions()) {
    index_exc(exc);
  }
  for (const auto& [group_name, group_set] : sdc->groupPaths()) {
    static_cast<void>(group_name);
    if (group_set == nullptr) {
      continue;
    }
    for (const sta::GroupPath* gp : *group_set) {
      index_exc(gp);
    }
  }
  index_exc(sdc->filter());

  for (const sta::Clock* clk : sdc->clocks()) {
    if (clk->srcPin() != nullptr) {
      sdc_constrained_pins_.insert(clk->srcPin());
    }
  }
  for (const sta::InputDelay* dly : sdc->inputDelays()) {
    if (dly->refPin() != nullptr) {
      sdc_constrained_pins_.insert(dly->refPin());
    }
  }
  for (const sta::OutputDelay* dly : sdc->outputDelays()) {
    if (dly->refPin() != nullptr) {
      sdc_constrained_pins_.insert(dly->refPin());
    }
  }

  sta::Graph* graph = resizer_.graph();
  if (graph != nullptr && sdc->disabledEdges() != nullptr) {
    for (const sta::Edge* edge : *sdc->disabledEdges()) {
      if (sta::Vertex* fv = edge->from(graph)) {
        sdc_constrained_pins_.insert(fv->pin());
      }
      if (sta::Vertex* tv = edge->to(graph)) {
        sdc_constrained_pins_.insert(tv->pin());
      }
    }
  }
}

void DecomposeGuard::refreshSdcConstraintCache() const
{
  sdc_constrained_pins_.clear();
  sdc_constrained_insts_.clear();
  sdc_constrained_nets_.clear();
  for (const sta::Mode* mode : resizer_.sta()->modes()) {
    indexSdcObjectConstraints(mode->sdc());
    for (const auto& [corner, csdc] : mode->cornerSdcs()) {
      static_cast<void>(corner);
      indexSdcObjectConstraints(csdc);
    }
  }
  sdc_cache_valid_ = true;
}

bool DecomposeGuard::hasLibraryDisabledTiming(sta::LibertyCell* cell) const
{
  const sta::dbSta* sta = resizer_.sta();
  if (cell == nullptr) {
    return false;
  }
  return anySdc(sta, [&](const sta::Sdc* sdc) {
    if (sdcDisablesCellOrPort(sdc, cell)) {
      return true;
    }
    for (const sta::Scene* scene : sta->scenes()) {
      for (const sta::MinMax* mm : {sta::MinMax::max(), sta::MinMax::min()}) {
        const sta::LibertyCell* sc = cell->sceneCell(scene, mm);
        if (sc != nullptr && sc != cell && sdcDisablesCellOrPort(sdc, sc)) {
          return true;
        }
      }
    }
    return false;
  });
}

bool DecomposeGuard::isSdcConstrainedPin(const sta::Pin* pin) const
{
  if (pin == nullptr) {
    return false;
  }
  return sdc_constrained_pins_.contains(pin)
         || anySdc(resizer_.sta(), [&](const sta::Sdc* sdc) {
              return sdcConstrainsPin(sdc, pin);
            });
}

bool DecomposeGuard::isSdcConstrainedInstance(const sta::Instance* inst) const
{
  if (inst == nullptr) {
    return false;
  }
  const sta::dbNetwork* db_network = resizer_.dbNetwork();
  const sta::Instance* top_inst = db_network->topInstance();
  for (const sta::Instance* cur = inst; cur != nullptr && cur != top_inst;
       cur = db_network->parent(cur)) {
    if (sdc_constrained_insts_.contains(cur)
        || anySdc(resizer_.sta(), [&](const sta::Sdc* sdc) {
             return sdc->isConstrained(cur)
                    || sdc->isDisableClockGatingCheck(cur);
           })) {
      return true;
    }
  }
  return false;
}

bool DecomposeGuard::isSdcConstrainedNet(const sta::Net* net) const
{
  if (net == nullptr) {
    return false;
  }
  return sdc_constrained_nets_.contains(net)
         || anySdc(resizer_.sta(), [&](const sta::Sdc* sdc) {
              return sdcConstrainsNet(sdc, net);
            });
}

void DecomposeGuard::refreshProtectedOdbCache() const
{
  protected_odb_inst_ids_.clear();
  odb::dbBlock* block = resizer_.dbNetwork()->block();
  if (block != nullptr) {
    for (odb::dbBlockage* bkg : block->getBlockages()) {
      if (odb::dbInst* owner = bkg->getInstance()) {
        protected_odb_inst_ids_.insert(owner->getId());
      }
    }
    for (odb::dbObstruction* obs : block->getObstructions()) {
      if (odb::dbInst* owner = obs->getInstance()) {
        protected_odb_inst_ids_.insert(owner->getId());
      }
    }
    // A scan chain keeps its scan-in, scan-out, enable and test-mode ITerms by
    // id, so deleting the owner would leave the chain on whatever ITerm reuses
    // that id.
    for (odb::dbScanChain* chain : block->getDft()->getScanChains()) {
      for (const std::variant<odb::dbBTerm*, odb::dbITerm*>& pin : {
               chain->getScanIn(),
               chain->getScanOut(),
               chain->getScanEnable(),
               chain->getTestMode(),
           }) {
        if (odb::dbITerm* const* iterm = std::get_if<odb::dbITerm*>(&pin);
            iterm != nullptr && *iterm != nullptr) {
          protected_odb_inst_ids_.insert((*iterm)->getInst()->getId());
        }
      }
    }
  }
  protected_odb_valid_ = true;
}

bool DecomposeGuard::hasAnnotatedPinState(const sta::Pin* pin) const
{
  sta::dbSta* sta = resizer_.sta();
  if (pin == nullptr) {
    return false;
  }
  if (sta->power() != nullptr && sta->power()->hasUserActivity(pin)) {
    return true;
  }
  sta::Graph* graph = resizer_.graph();
  if (graph == nullptr) {
    return false;
  }
  if (sta::Vertex* load_v = graph->pinLoadVertex(pin); load_v != nullptr) {
    if (load_v->slewAnnotated()) {
      return true;
    }
    sta::VertexInEdgeIterator eit(load_v, graph);
    while (eit.hasNext()) {
      if (isEdgeDelayAnnotated(graph, sta, eit.next())) {
        return true;
      }
    }
  }
  if (sta::Vertex* drvr_v = graph->pinDrvrVertex(pin); drvr_v != nullptr) {
    if (drvr_v->slewAnnotated()) {
      return true;
    }
    sta::VertexInEdgeIterator ieit(drvr_v, graph);
    while (ieit.hasNext()) {
      if (isEdgeDelayAnnotated(graph, sta, ieit.next())) {
        return true;
      }
    }
    sta::VertexOutEdgeIterator oeit(drvr_v, graph);
    while (oeit.hasNext()) {
      if (isEdgeDelayAnnotated(graph, sta, oeit.next())) {
        return true;
      }
    }
  }
  return false;
}

bool DecomposeGuard::hasDisabledIncidentWire(const sta::Pin* pin,
                                             const sta::Net* sta_net) const
{
  const sta::dbSta* sta = resizer_.sta();
  if (pin == nullptr) {
    return false;
  }
  if (sta::Graph* graph = resizer_.graph(); graph != nullptr) {
    if (sta::Vertex* load_v = graph->pinLoadVertex(pin); load_v != nullptr) {
      sta::VertexInEdgeIterator eit(load_v, graph);
      while (eit.hasNext()) {
        sta::Edge* edge = eit.next();
        if (hasEdgeClockLatencyAnySdc(sta, edge)) {
          return true;
        }
        if (edge->role()->isWire()) {
          sta::Vertex* fv = edge->from(graph);
          if (fv != nullptr && isDisabledWireAnySdc(sta, fv->pin(), pin)) {
            return true;
          }
        }
      }
    }
    if (sta::Vertex* drvr_v = graph->pinDrvrVertex(pin); drvr_v != nullptr) {
      sta::VertexInEdgeIterator ieit(drvr_v, graph);
      while (ieit.hasNext()) {
        if (hasEdgeClockLatencyAnySdc(sta, ieit.next())) {
          return true;
        }
      }
      sta::VertexOutEdgeIterator eit(drvr_v, graph);
      while (eit.hasNext()) {
        sta::Edge* edge = eit.next();
        if (hasEdgeClockLatencyAnySdc(sta, edge)) {
          return true;
        }
        if (edge->role()->isWire()) {
          sta::Vertex* tv = edge->to(graph);
          if (tv != nullptr && isDisabledWireAnySdc(sta, pin, tv->pin())) {
            return true;
          }
        }
      }
    }
    return false;
  }
  const sta::dbNetwork* db_network = resizer_.dbNetwork();
  if (sta_net == nullptr) {
    return false;
  }
  const bool pin_is_drvr = db_network->isDriver(pin);
  const bool pin_is_load = db_network->isLoad(pin);
  std::unique_ptr<sta::NetConnectedPinIterator> pit(
      db_network->connectedPinIterator(sta_net));
  while (pit->hasNext()) {
    const sta::Pin* other = pit->next();
    if (other == pin) {
      continue;
    }
    if ((pin_is_drvr && db_network->isLoad(other)
         && isDisabledWireAnySdc(sta, pin, other))
        || (pin_is_load && db_network->isDriver(other)
            && isDisabledWireAnySdc(sta, other, pin))) {
      return true;
    }
  }
  return false;
}

bool DecomposeGuard::isClockPinAnyMode(const sta::Pin* pin) const
{
  sta::dbSta* sta = resizer_.sta();
  if (pin == nullptr) {
    return false;
  }
  for (const sta::Mode* mode : sta->modes()) {
    if (sta->isClock(pin, mode)) {
      return true;
    }
  }
  return false;
}

bool DecomposeGuard::haveSameSupplyNets(odb::dbInst* db_g1, odb::dbInst* db_g2)
{
  for (odb::dbInst* inst : {db_g1, db_g2}) {
    odb::dbInst* other = inst == db_g1 ? db_g2 : db_g1;
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (!iterm->getSigType().isSupply()) {
        continue;
      }
      odb::dbITerm* other_iterm
          = other->findITerm(iterm->getMTerm()->getConstName());
      odb::dbNet* other_net
          = other_iterm != nullptr ? other_iterm->getNet() : nullptr;
      if (iterm->getNet() != other_net) {
        return false;
      }
    }
  }
  return true;
}

bool DecomposeGuard::isSignalNetEditable(const sta::Net* sta_net,
                                         odb::dbNet* db_net) const
{
  if (sta_net == nullptr || db_net == nullptr) {
    return false;
  }
  if (db_net->isDoNotTouch() || resizer_.dontTouch(sta_net)
      || db_net->isSpecial() || db_net->isConnectedByAbutment()
      || !db_net->getSWires().empty() || db_net->getWire() != nullptr
      || db_net->get1stCapNodeId() != 0U || db_net->get1stRSegId() != 0U
      || !resizer_.isPlacedNet(db_net)) {
    return false;
  }
  return !isSdcConstrainedNet(sta_net);
}

bool DecomposeGuard::isRemovableMidNet(const sta::Net* mid_sta_net,
                                       odb::dbNet* mid_db) const
{
  if (!isSignalNetEditable(mid_sta_net, mid_db)) {
    return false;
  }
  if (mid_db->getWeight() != 1 || mid_db->getXTalkClass() != 0
      || mid_db->getNonDefaultRule() != nullptr
      || !mid_db->getTracks().empty()) {
    return false;
  }
  if (odb::dbBlock* block = mid_db->getBlock()) {
    for (odb::dbGlobalConnect* gc : block->getGlobalConnects()) {
      if (gc->getNet() == mid_db) {
        return false;
      }
    }
  }
  return true;
}

bool DecomposeGuard::isDecomposableInstance(sta::Instance* inst) const
{
  if (inst == nullptr || !resizer_.isEditableLogicStdCell(inst)
      || resizer_.isFixed(inst)) {
    return false;
  }
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  odb::dbInst* db_inst = db_network->staToDb(inst);
  sta::LibertyCell* lib_cell = db_network->libertyCell(inst);
  if (db_inst == nullptr || db_inst->isDoNotTouch()
      || db_inst->getChipBump() != nullptr || db_inst->getScanInst() != nullptr
      || db_inst->getHalo() != nullptr || db_inst->getWeight() != 0
      || lib_cell == nullptr || lib_cell->alwaysOn() || lib_cell->isClockCell()
      || resizer_.getBufferUse(lib_cell) == BufferUse::CLOCK
      || decomposed_inst_ids_.contains(db_inst->getId())) {
    return false;
  }
  // Replacement cells get no region or group.
  if (victimInRegionOrGroup(db_inst) || hasInputPinsOnOneNet(db_inst)) {
    return false;
  }
  // prepareForPhase() builds both protection caches once per phase; a caller
  // outside a phase builds them here on first use.
  if (!sdc_cache_valid_) {
    refreshSdcConstraintCache();
  }
  if (!protected_odb_valid_) {
    refreshProtectedOdbCache();
  }
  if (protected_odb_inst_ids_.contains(db_inst->getId())
      || isSdcConstrainedInstance(inst) || hasLibraryDisabledTiming(lib_cell)) {
    return false;
  }

  for (odb::dbITerm* iterm : db_inst->getITerms()) {
    odb::dbNet* db_net = iterm->getNet();
    const odb::dbModNet* mod_net = iterm->getModNet();
    // OpenDB throws ODB-0372 if any connected net (including POWER/GROUND)
    // is marked dont_touch when disconnecting or destroying the victim.
    if ((db_net != nullptr && db_net->isDoNotTouch())
        || (mod_net != nullptr
            && resizer_.dontTouch(db_network->dbToSta(mod_net)))) {
      return false;
    }
    if (iterm->getSigType().isSupply()) {
      continue;
    }
    if (db_net == nullptr) {
      return false;
    }
    const sta::Pin* pin = db_network->dbToSta(iterm);
    const sta::LibertyPort* lp
        = pin != nullptr ? db_network->libertyPort(pin) : nullptr;
    const sta::Net* sta_net = db_network->dbToSta(db_net);
    const sta::Net* hier_sta_net
        = mod_net != nullptr ? db_network->dbToSta(mod_net) : nullptr;
    if (pin == nullptr || lp == nullptr || lp->isPwrGnd()
        || resizer_.dontTouch(pin) || isClockPinAnyMode(pin)
        || isSdcConstrainedPin(pin) || hasDisabledIncidentWire(pin, sta_net)
        || hasAnnotatedPinState(pin) || !isSignalNetEditable(sta_net, db_net)
        || (hier_sta_net != nullptr && isSdcConstrainedNet(hier_sta_net))) {
      return false;
    }
  }
  return true;
}

}  // namespace rsz
