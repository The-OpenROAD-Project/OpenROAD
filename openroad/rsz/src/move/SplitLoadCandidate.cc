// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/SplitLoadCandidate.hh"

#include <memory>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

SplitLoadCandidate::SplitLoadCandidate(
    Resizer& resizer,
    const Target& target,
    std::shared_ptr<const SplitLoadInput> input)
    : MoveCandidate(resizer, target), input_(std::move(input))
{
}

sta::Pin* SplitLoadCandidate::bufferOutputPin(sta::Instance* buffer) const
{
  sta::LibertyPort* input = nullptr;
  sta::LibertyPort* output = nullptr;
  input_->buffer_cell->bufferPorts(input, output);
  return resizer_.network()->findPin(buffer, output);
}

MoveResult SplitLoadCandidate::apply()
{
  // The insertion takes a mutable load list, so it works on a copy.
  sta::PinSeq load_pins = input_->load_pins;
  sta::Instance* buffer
      = resizer_.insertBufferBeforeLoads(input_->drvr_net,
                                         &load_pins,
                                         input_->buffer_cell,
                                         &input_->drvr_loc,
                                         "split",
                                         nullptr,
                                         odb::dbNameUniquifyType::IF_NEEDED);
  if (buffer == nullptr) {
    debugPrint(resizer_.logger(),
               RSZ,
               "split_load_move",
               2,
               "REJECT SplitLoadMove {}: Couldn't insert buffer",
               resizer_.network()->pathName(target().driver_pin));
    return rejectedMove();
  }

  debugPrint(resizer_.logger(),
             RSZ,
             "split_load_move",
             1,
             "ACCEPT SplitLoadMove {}: Inserted buffer {}",
             resizer_.network()->pathName(target().driver_pin),
             resizer_.network()->pathName(buffer));

  // The new buffer takes the target slew of its load, and both nets drop
  // their stale parasitics.  The resize keeps the instance pins.
  sta::Pin* buffer_output = bufferOutputPin(buffer);
  static_cast<void>(resizer_.resizeToTargetSlew(buffer_output));
  resizer_.invalidateParasitics(input_->drvr_net);
  resizer_.invalidateParasitics(resizer_.network()->net(buffer_output));

  return {
      .accepted = true,
      .type = MoveType::kSplitLoad,
      .move_count = 1,
      .touched_instances = {buffer},
  };
}

MoveImpact SplitLoadCandidate::impact() const
{
  MoveImpact impact = MoveCandidate::impact();
  impact.complete = true;

  // The driver net loses the moved loads; the driver keeps its cell but no
  // other move may count on its current load.
  sta::Network* network = resizer_.network();
  sta::Instance* driver = network->instance(target().driver_pin);
  appendUnique(impact.write_instances, driver);
  appendUnique(impact.timing_effect_instances, driver);
  appendUnique(impact.write_nets, input_->drvr_net);
  appendUnique(impact.timing_effect_nets, input_->drvr_net);
  for (const sta::Pin* pin : input_->load_pins) {
    impact.reconnect_pins.push_back(pin);
    appendUnique(impact.reconnect_instances, network->instance(pin));
    appendUnique(impact.timing_effect_instances, network->instance(pin));
  }

  return impact;
}

std::vector<const sta::Pin*> SplitLoadCandidate::guardedSidePins() const
{
  std::vector<const sta::Pin*> pins;
  pins.reserve(input_->moved_loads.size());
  for (const SideLoad& load : input_->moved_loads) {
    pins.push_back(load.pin);
  }

  return pins;
}

}  // namespace rsz
