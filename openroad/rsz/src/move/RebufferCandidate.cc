// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/RebufferCandidate.hh"

#include <string>
#include <utility>
#include <vector>

#include "BufferedNet.hh"
#include "Rebuffer.hh"
#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "rsz/Resizer.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

namespace {

void appendReconnectedLoad(MoveImpact& impact,
                           sta::Network* network,
                           const sta::Pin* load_pin)
{
  appendUnique(impact.reconnect_pins, load_pin);
  appendUnique(impact.reconnect_instances, network->instance(load_pin));
  appendUnique(impact.timing_effect_instances, network->instance(load_pin));
}

}  // namespace

RebufferCandidate::RebufferCandidate(
    Resizer& resizer,
    const Target& target,
    const RebufferTreePlan& plan,
    std::vector<BufferTreeSidePathContext> side_contexts)
    : MoveCandidate(resizer, target),
      plan_(plan),
      side_contexts_(std::move(side_contexts))
{
}

std::vector<const sta::Pin*> RebufferCandidate::guardedSidePins() const
{
  std::vector<const sta::Pin*> pins;
  pins.reserve(side_contexts_.size());
  for (const BufferTreeSidePathContext& side : side_contexts_) {
    pins.push_back(side.load_pin);
  }

  return pins;
}

MoveImpact RebufferCandidate::impact() const
{
  MoveImpact impact = MoveCandidate::impact();
  impact.complete = true;

  sta::Network* network = resizer_.network();
  sta::Net* net = plan_.flat_net;
  appendUnique(impact.write_nets, net);
  appendUnique(impact.timing_effect_nets, net);
  sta::Instance* driver_inst = network->instance(target().driver_pin);
  appendUnique(impact.write_instances, driver_inst);
  appendUnique(impact.timing_effect_instances, driver_inst);

  for (const BufferTreeLoadPath& load_path : plan_.load_paths) {
    appendReconnectedLoad(impact, network, load_path.load_pin);
  }
  return impact;
}

MoveResult RebufferCandidate::apply()
{
  sta::Instance* driver_inst
      = resizer_.network()->instance(target().driver_pin);
  std::vector<sta::Instance*> touched = {driver_inst};
  const int inserted_count = resizer_.rebuffer().applyRebufferTreePlan(
      plan_, "rebuffer_mt", &touched);
  if (inserted_count <= 0) {
    debugPrint(resizer_.logger(),
               RSZ,
               "rebuffer_mt",
               1,
               "REJECT rebuffer_mt {}: exportBufferTree failed",
               logName());

    return rejectedMove();
  }

  debugPrint(resizer_.logger(),
             RSZ,
             "rebuffer_mt",
             1,
             "ACCEPT rebuffer_mt {}: inserted {} buffers, tree loads {}",
             logName(),
             inserted_count,
             plan_.load_count);

  return {
      .accepted = true,
      .type = MoveType::kBuffer,
      .move_count = inserted_count,
      .touched_instances = std::move(touched),
  };
}

std::string RebufferCandidate::logName() const
{
  return resizer_.network()->pathName(target().driver_pin);
}

}  // namespace rsz
