// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "MoveCandidate.hh"

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <optional>
#include <vector>

#include "OptimizerTypes.hh"
#include "SequentialTimingEstimator.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Liberty.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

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

std::vector<sta::Instance*> MoveCandidate::victimInstances() const
{
  std::vector<sta::Instance*> victims;
  if (sta::Instance* inst = target_.inst(resizer_); inst != nullptr) {
    victims.push_back(inst);
  }
  return victims;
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
    appendPinNets(driver_pin, impact.timing_dependency_nets);
  }

  return impact;
}

void MoveCandidate::appendPinNets(const sta::Pin* pin,
                                  std::vector<sta::Net*>& nets) const
{
  appendPinNets(pin, {&nets});
}

void MoveCandidate::appendPinNets(
    const sta::Pin* pin,
    const std::initializer_list<std::vector<sta::Net*>*> net_lists) const
{
  sta::Net* net = resizer_.network()->net(pin);
  // A hierarchical netlist gives a pin inside a module a net of its own; the
  // flat net orders two swaps on loads of one driver across modules.
  sta::Net* flat_net = resizer_.dbNetwork()->findFlatNet(pin);
  const bool add_flat = flat_net != nullptr && flat_net != net;
  for (std::vector<sta::Net*>* nets : net_lists) {
    appendUnique(*nets, net);
    if (add_flat) {
      appendUnique(*nets, flat_net);
    }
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
