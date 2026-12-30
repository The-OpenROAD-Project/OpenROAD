// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "ShannonMuxCandidate.hh"

#include <memory>
#include <utility>

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"
#include "db_sta/dbNetwork.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

ShannonMuxCandidate::ShannonMuxCandidate(
    Resizer& resizer,
    const Target& target,
    std::shared_ptr<const ShannonConeSnapshot> snapshot,
    ShannonPlan plan)
    : MoveCandidate(resizer, target),
      snapshot_(std::move(snapshot)),
      plan_(std::move(plan))
{
}

Estimate ShannonMuxCandidate::estimate()
{
  return plan_.estimate;
}

MoveResult ShannonMuxCandidate::apply()
{
  return applyShannonPlan(resizer_, *snapshot_, plan_);
}

MoveImpact ShannonMuxCandidate::impact() const
{
  MoveImpact impact = MoveCandidate::impact();
  impact.complete = true;

  sta::dbNetwork* network = resizer_.dbNetwork();
  const auto record_nets
      = [&](const sta::Pin* pin, sta::Net* fallback_net = nullptr) {
          if (pin != nullptr) {
            appendPinNets(pin, impact.write_nets);
            appendPinNets(pin, impact.timing_effect_nets);
            appendPinNets(pin, impact.timing_dependency_nets);
          } else {
            appendUnique(impact.write_nets, fallback_net);
            appendUnique(impact.timing_effect_nets, fallback_net);
            appendUnique(impact.timing_dependency_nets, fallback_net);
          }
        };

  for (const ShannonConeGate& cone_gate : snapshot_->gates) {
    sta::Pin* out_pin
        = network->findPin(cone_gate.inst, cone_gate.gate.out_port);
    // Guard every cone gate (including kept gates whose pins are read by
    // resolveHierarchyModNets() and whose fanout changes when consumers go).
    appendUnique(impact.reconnect_instances, cone_gate.inst);
    appendUnique(impact.timing_dependency_instances, cone_gate.inst);
    record_nets(out_pin, cone_gate.out_net);
    if (cone_gate.will_delete) {
      appendUnique(impact.write_instances, cone_gate.inst);
      appendUnique(impact.timing_effect_instances, cone_gate.inst);
      appendUnique(impact.reconnect_pins, out_pin);
    }
    for (int pin_idx = 0; pin_idx < cone_gate.gate.num_inputs; ++pin_idx) {
      if (sta::Pin* pin = network->findPin(
              cone_gate.inst, cone_gate.gate.input_ports[pin_idx])) {
        // Guard local hierarchical dbModNets on cone inputs read by
        // resolveHierarchyModNets() and reattached by connectPlannedGates().
        record_nets(pin);
        if (cone_gate.will_delete) {
          appendUnique(impact.reconnect_pins, pin);
        }
      }
    }
  }

  const auto record_boundary = [&](const ShannonBoundaryInput& boundary_input) {
    const sta::Pin* drvr_pin = boundary_input.drvrPin();
    record_nets(drvr_pin, boundary_input.net);
    if (drvr_pin != nullptr && !network->isTopLevelPort(drvr_pin)) {
      sta::Instance* drvr_inst = network->instance(drvr_pin);
      appendUnique(impact.timing_effect_instances, drvr_inst);
      appendUnique(impact.timing_dependency_instances, drvr_inst);
    }
  };

  record_boundary(snapshot_->late_input);
  for (const ShannonBoundaryInput& boundary_input :
       snapshot_->boundary_inputs) {
    record_boundary(boundary_input);
  }

  return impact;
}

}  // namespace rsz
