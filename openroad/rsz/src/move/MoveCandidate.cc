// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "MoveCandidate.hh"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "BufferSiteFinder.hh"
#include "OptimizerTypes.hh"
#include "SequentialTimingEstimator.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Liberty.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

MoveCandidate::MoveCandidate(Resizer& resizer, const Target& target)
    : resizer_(resizer), target_(target)
{
}

bool MoveCandidate::isBankSwap() const
{
  return (type() == MoveType::kSizeUp || type() == MoveType::kVtSwap)
         && target_.sequential_timing_estimator != nullptr
         && target_.sequential_timing_estimator->kind() == FlipFlopKind::kBank;
}

std::vector<const sta::Pin*> MoveCandidate::cellSwapSidePins() const
{
  std::vector<const sta::Pin*> pins;
  if (target_.estimator_context) {
    pins = faninSidePins(*target_.estimator_context);
  }
  // A flip-flop swap's estimate reads the slacks of the cell's own pins.
  if (const SequentialTimingEstimator* estimator
      = target_.sequential_timing_estimator.get()) {
    for (const sta::Pin* pin : estimator->sidePins()) {
      appendUnique(pins, pin);
    }
  }
  return pins;
}

bool MoveCandidate::replacementKeepsLimits(sta::Instance* inst,
                                           sta::LibertyCell* replacement) const
{
  // A swap earlier in the batch drops the parasitics of a shared input net;
  // a flip-flop swap estimates them again before it reads the driver's load.
  // commitBatch() verifies deferred flip-flops after one batched parasitics
  // update so each swap does not force a wire update mid-batch.
  const bool flip_flop = target_.sequential_timing_estimator != nullptr;
  if (flip_flop && defer_limit_check_) {
    return true;
  }
  if (!resizer_.replacementPreservesMaxCap(
          inst, replacement, target_.mode(resizer_), flip_flop)) {
    return false;
  }

  // The flip-flop estimate checked the output limits at the pre-batch loads;
  // a swap of a load earlier in the batch can raise them.
  return !flip_flop
         || SequentialTimingEstimator::replacementKeepsOutputLimits(
             resizer_, inst, replacement);
}

std::optional<Estimate> MoveCandidate::sequentialSwapEstimate(
    const sta::LibertyCell* replacement) const
{
  const SequentialTimingEstimator* estimator
      = target_.sequential_timing_estimator.get();
  if (estimator == nullptr) {
    return std::nullopt;
  }

  // The score is the rise of the cell's worst setup slack or, when larger, the
  // target's own gain bounded by the summed slack below margin over its
  // timing points; the target's own gain less the score is what the cell's
  // other timing points cost it, or, when negative, what they add.
  const SequentialTimingEstimator::Result swap
      = estimator->estimate(replacement);
  Estimate estimate{
      .legal = swap.legal,
      .score = swap.gain,
      .raw_gain = swap.target_gain,
      .reason = swap.reason,
      .sequential_penalty = swap.target_gain - swap.gain,
  };
  if (swap.legal && estimate.score <= 0.0f) {
    estimate.legal = false;
    estimate.reason = "sequential_non_improving";
  }
  return estimate;
}

MoveResult MoveCandidate::rejectedMove() const
{
  return {
      .accepted = false,
      .type = type(),
      .touched_instances = {},
  };
}

std::optional<BufferSiteFinder::DriverLoadBoxes> pnrDriverLoadBoxes(
    Resizer& resizer,
    const sta::Pin* drvr_pin,
    const sta::PinSeq& loads)
{
  if (!resizer.pnrAware()) {
    return std::nullopt;
  }
  sta::dbNetwork* network = resizer.dbNetwork();
  std::vector<odb::Point> load_locs;
  load_locs.reserve(loads.size());
  for (const sta::Pin* load : loads) {
    load_locs.push_back(network->location(load));
  }
  return BufferSiteFinder::driverLoadBoxes(network->location(drvr_pin),
                                           load_locs);
}

std::optional<BufferSiteFinder::Site> MoveCandidate::siteNewCell(
    const sta::Pin* drvr_pin,
    const odb::Point& desired,
    sta::LibertyCell* cell,
    const sta::PinSeq& loads) const
{
  // The cell stays between the driver and the load nearest it, under a
  // ceiling set by the mean congestion between the driver and every load.
  return resizer_.bufferSiteFinder().siteNewCell(
      desired,
      resizer_.dbNetwork()->staToDb(cell),
      pnrDriverLoadBoxes(resizer_, drvr_pin, loads));
}

void MoveCandidate::reportSitedCell(sta::Instance* inst,
                                    const std::string& why,
                                    const BufferSiteFinder::Site& site) const
{
  if (!resizer_.pnrAware()) {
    return;
  }
  odb::dbInst* db_inst = resizer_.dbNetwork()->staToDb(inst);
  odb::dbBlock* block = resizer_.block();
  if (db_inst == nullptr || block == nullptr) {
    return;
  }
  const odb::Point loc = db_inst->getLocation();
  debugPrint(resizer_.logger(),
             RSZ,
             "pnr_aware",
             1,
             "insert {} {} {} at ({:.2f}, {:.2f}), congestion {:.2f}, "
             "density {:.2f}{}",
             db_inst->getName(),
             db_inst->getMaster()->getName(),
             why,
             block->dbuToMicrons(loc.x()),
             block->dbuToMicrons(loc.y()),
             site.congestion,
             site.density,
             loc == site.location ? "" : " (moved after siting)");
}

bool MoveCandidate::upsizeFits(sta::Instance* inst,
                               sta::LibertyCell* cell) const
{
  if (!resizer_.pnrAware()) {
    return true;
  }
  sta::dbNetwork* network = resizer_.dbNetwork();
  return resizer_.bufferSiteFinder().upsizeFits(network->staToDb(inst),
                                                network->staToDb(cell));
}

std::optional<BufferSiteFinder::Site> MoveCandidate::siteResizedBuffer(
    const sta::Pin* drvr_pin,
    const odb::Point& drvr_loc,
    sta::LibertyCell* buffer_cell,
    sta::LibertyCell* resized,
    const sta::PinSeq& loads,
    sta::LibertyCell*& sited) const
{
  sited = buffer_cell;
  std::optional<BufferSiteFinder::Site> site
      = siteNewCell(drvr_pin, drvr_loc, buffer_cell, loads);
  if (!site || !resizer_.pnrAware() || resized == nullptr) {
    return site;
  }
  // The buffer is resized afterwards: it moves to a free site of the judged
  // GCell that holds the wider cell, and stays the inserted cell without one.
  sta::dbNetwork* network = resizer_.dbNetwork();
  odb::dbMaster* wide = network->staToDb(resized);
  if (wide->getWidth() <= network->staToDb(buffer_cell)->getWidth()) {
    return site;
  }
  if (const std::optional<odb::Point> spot
      = resizer_.bufferSiteFinder().findFreeSite(*site, wide)) {
    site->location = *spot;
    sited = resized;
  }
  return site;
}

sta::LibertyCell* MoveCandidate::resizedBufferCell(
    sta::LibertyCell* buffer_cell,
    const odb::Point& drvr_loc,
    const sta::PinSeq& loads) const
{
  sta::dbNetwork* network = resizer_.dbNetwork();
  const sta::Scene* scene = resizer_.sta()->cmdScene();
  const int lib_ap = scene->libertyIndex(resizer_.maxAnalysisMode());
  double wire_res_per_meter = 0.0;
  double wire_cap_per_meter = 0.0;
  resizer_.estimateParasitics()->wireSignalRC(
      scene, wire_res_per_meter, wire_cap_per_meter);

  float pin_cap = 0.0f;
  odb::Rect box(drvr_loc.x(), drvr_loc.y(), drvr_loc.x(), drvr_loc.y());
  for (const sta::Pin* load : loads) {
    const odb::Point at = network->location(load);
    box.merge(odb::Rect(at.x(), at.y(), at.x(), at.y()));
    const sta::LibertyPort* port = network->libertyPort(load);
    const sta::LibertyPort* scene_port
        = port != nullptr ? port->scenePort(lib_ap) : nullptr;
    if (scene_port != nullptr) {
      pin_cap += scene_port->capacitance();
    }
  }
  const float wire_cap = static_cast<float>(
      wire_cap_per_meter * resizer_.dbuToMeters(box.dx() + box.dy()));
  return resizer_.findTargetCell(buffer_cell, pin_cap + wire_cap, false);
}

void MoveCandidate::resizeNewBuffer(sta::Pin* buffer_output,
                                    sta::LibertyCell* sited) const
{
  sta::dbNetwork* network = resizer_.dbNetwork();
  sta::Instance* buffer = network->instance(buffer_output);
  odb::dbInst* db_buffer = network->staToDb(buffer);
  const odb::Point sited_at = db_buffer->getLocation();
  static_cast<void>(resizer_.resizeToTargetSlew(buffer_output));
  if (!resizer_.pnrAware()) {
    return;
  }
  // The estimate sited for may fall short of the load the buffer really sees.
  if (db_buffer->getMaster()->getWidth()
      > network->staToDb(sited)->getWidth()) {
    resizer_.replaceCell(buffer, sited);
    // Legalizing the wider cell may have pushed it off its site.
    db_buffer->setLocation(sited_at.x(), sited_at.y());
  }
}

std::vector<const sta::Pin*> MoveCandidate::faninSidePins(
    const EstimatorContext& estimator_context)
{
  std::vector<const sta::Pin*> pins;
  for (const FaninSideNet& side_net : estimator_context.fanin_side_nets) {
    for (const SideLoad& load : side_net.loads) {
      if (load.pin != nullptr) {
        pins.push_back(load.pin);
      }
    }
  }

  return pins;
}

MoveImpact MoveCandidate::impact() const
{
  MoveImpact impact;
  sta::Network* network = resizer_.network();
  // A capture-cell estimate reads the endpoint's data net and its driver, as
  // a path move reads its fanin stage, so the selector defers it behind a
  // batch member that changes them.
  if (target_.canBeCaptureCell()) {
    appendPinNets(target_.endpoint_pin, impact.timing_dependency_nets);
    sta::Net* data_net = network->net(target_.endpoint_pin);
    for (const sta::Pin* driver_pin : *network->drivers(data_net)) {
      if (!network->isTopLevelPort(driver_pin)) {
        appendUnique(impact.timing_dependency_instances,
                     network->instance(driver_pin));
      }
    }
  }

  if (!target_.estimator_context.has_value()) {
    return impact;
  }

  for (const DelayStageState& stage : target_.estimator_context->path_stages) {
    sta::Pin* driver_pin = stage.driver_pin;
    if (driver_pin == nullptr) {
      continue;
    }

    appendUnique(impact.timing_dependency_instances,
                 network->instance(driver_pin));
    appendUnique(impact.timing_dependency_nets, network->net(driver_pin));
  }

  return impact;
}

void MoveCandidate::appendPinNets(const sta::Pin* pin,
                                  std::vector<sta::Net*>& nets) const
{
  sta::Net* net = resizer_.network()->net(pin);
  appendUnique(nets, net);
  // A hierarchical netlist gives a pin inside a module a net of its own; the
  // flat net orders two swaps on loads of one driver across modules.
  sta::Net* flat_net = resizer_.dbNetwork()->findFlatNet(pin);
  if (flat_net != nullptr && flat_net != net) {
    appendUnique(nets, flat_net);
  }
}

MoveImpact MoveCandidate::cellSwapImpact(sta::Instance* inst) const
{
  MoveImpact impact = MoveCandidate::impact();
  impact.complete = true;
  appendUnique(impact.write_instances, inst);
  appendUnique(impact.timing_effect_instances, inst);

  // A new cell changes its input capacitances and output timing, so every
  // net on its pins is in the effect cone except a register clock net that is
  // ideal in every mode.
  sta::Network* network = resizer_.network();
  const auto& modes = resizer_.sta()->modes();
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network->pinIterator(inst));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (network->isRegClkPin(pin) && !modes.empty()
        && std::ranges::all_of(modes, [pin](const sta::Mode* mode) {
             return mode->clkNetwork()->isIdealClock(pin);
           })) {
      continue;
    }
    appendPinNets(pin, impact.timing_effect_nets);
  }

  return impact;
}

void MoveCandidate::chargeCellSwapSideCosts(const DelayEstimate& delay_est,
                                            Estimate& estimate) const
{
  float adjusted_gain = delay_est.arrival_impr;
  // Sibling paths on the fanin net pay for the larger input capacitance.
  if (delay_est.side_paths_evaluated > 0) {
    estimate.side_loss = delay_est.side_loss;
    adjusted_gain -= delay_est.side_loss;
    estimate.score = adjusted_gain;
    if (adjusted_gain <= 0.0f) {
      estimate.legal = false;
      estimate.reason = "side_loss_non_improving";
      estimate.tail_admissible = delay_est.arrival_impr > 0.0f;
    }
  }
}

}  // namespace rsz
