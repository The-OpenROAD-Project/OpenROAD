// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/SwapPinsCandidate.hh"

#include <memory>
#include <utility>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

SwapPinsCandidate::SwapPinsCandidate(Resizer& resizer,
                                     const Target& target,
                                     std::shared_ptr<const SwapPinsInput> input,
                                     const SwapPinsInput::Equivalent& swap)
    : MoveCandidate(resizer, target), input_(std::move(input)), swap_(swap)
{
}

MoveImpact SwapPinsCandidate::impact() const
{
  const SwapPinsInput& input = *input_;
  sta::Network* network = resizer_.network();
  sta::Instance* drvr = target().inst(resizer_);
  sta::LibertyPort* drvr_port = network->libertyPort(target().driver_pin);
  MoveImpact impact = MoveCandidate::impact();
  impact.complete = true;
  impact.write_instances.push_back(drvr);
  impact.timing_effect_instances.push_back(drvr);

  // Both input nets exchange load pins and the output arcs change.
  for (sta::LibertyPort* port : {input.input_port, swap_.port, drvr_port}) {
    sta::Pin* pin = network->findPin(drvr, port);
    if (pin == nullptr) {
      continue;
    }

    if (port != drvr_port) {
      impact.reconnect_pins.push_back(pin);
    }

    appendUnique(impact.timing_effect_nets, network->net(pin));
  }

  return impact;
}

MoveResult SwapPinsCandidate::apply()
{
  const SwapPinsInput& input = *input_;
  sta::Instance* drvr = target().inst(resizer_);
  sta::LibertyPort* drvr_port
      = resizer_.network()->libertyPort(target().driver_pin);
  debugPrint(resizer_.logger(),
             RSZ,
             "swap_pins_move",
             1,
             "ACCEPT SwapPinsMove {}: Cell {}, pins {} <-> {}",
             resizer_.network()->name(target().driver_pin),
             drvr_port->libertyCell()->name(),
             input.input_port->name(),
             swap_.port->name());

  if (!resizer_.swapPins(drvr, input.input_port, swap_.port)) {
    return rejectedMove();
  }
  return {
      .accepted = true,
      .type = MoveType::kSwapPins,
      .move_count = 1,
      .touched_instances = {drvr},
  };
}

}  // namespace rsz
