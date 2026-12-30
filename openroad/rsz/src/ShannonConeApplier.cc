// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include <cassert>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "ShannonConePlanner.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

namespace {

using utl::RSZ;

struct HierarchyModNets
{
  odb::dbModNet* root{nullptr};
  odb::dbModNet* late{nullptr};
  std::vector<odb::dbModNet*> boundary;
  odb::dbSigType sig_type{odb::dbSigType::SIGNAL};
};

struct CreatedCone
{
  std::vector<sta::Instance*> insts;
  std::vector<sta::Net*> nets;
};

std::optional<HierarchyModNets> resolveHierarchyModNets(
    sta::dbNetwork* db_network,
    const ShannonConeSnapshot& snapshot)
{
  odb::dbNet* root_flat_net = nullptr;
  odb::dbModNet* root_modnet = nullptr;
  db_network->net(snapshot.root_pin, root_flat_net, root_modnet);
  if (root_flat_net == nullptr) {
    return std::nullopt;
  }
  HierarchyModNets modnets{
      .root = root_modnet,
      .boundary
      = std::vector<odb::dbModNet*>(snapshot.boundary_inputs.size(), nullptr),
      .sig_type = root_flat_net->getSigType(),
  };
  if (!db_network->hasHierarchy()) {
    return modnets;
  }

  for (const ShannonConeGate& cone_gate : snapshot.gates) {
    for (int pin_idx = 0; pin_idx < cone_gate.gate.num_inputs; ++pin_idx) {
      const ShannonSignalRef& input_ref = cone_gate.gate.inputs[pin_idx];
      odb::dbModNet** slot = nullptr;
      if (input_ref.kind == ShannonSignalRef::Kind::kLateNet) {
        slot = &modnets.late;
      } else if (input_ref.kind == ShannonSignalRef::Kind::kBoundaryInput) {
        slot = &modnets.boundary[input_ref.index];
      } else {
        continue;
      }
      sta::Pin* pin = db_network->findPin(cone_gate.inst,
                                          cone_gate.gate.input_ports[pin_idx]);
      if (pin == nullptr) {
        return std::nullopt;
      }
      if (odb::dbModNet* pin_modnet = db_network->hierNet(pin)) {
        if (*slot != nullptr && *slot != pin_modnet) {
          // Two distinct module ports aliased onto the same flat dbNet: reject
          // to preserve bottom-up hierarchical equivalence of the submodule.
          return std::nullopt;
        }
        *slot = pin_modnet;
      }
    }
  }
  return modnets;
}

CreatedCone createPlannedInstancesAndNets(Resizer& resizer,
                                          const ShannonConeSnapshot& snapshot,
                                          const ShannonPlan& plan,
                                          const HierarchyModNets& modnets)
{
  sta::dbNetwork* db_network = resizer.dbNetwork();
  sta::Instance* parent_module
      = db_network->getOwningInstanceParent(snapshot.root_pin);
  const std::string root_name = db_network->name(snapshot.rootInst());
  const int num_new = static_cast<int>(plan.gates.size());

  CreatedCone created;
  created.insts.assign(num_new, nullptr);
  created.nets.assign(num_new, nullptr);

  for (int i = 0; i < num_new; ++i) {
    const ShannonGate& planned_gate = plan.gates[i];
    const std::string inst_name = root_name + "_shannon_" + std::to_string(i);
    created.insts[i] = resizer.makeInstance(planned_gate.cell,
                                            inst_name.c_str(),
                                            parent_module,
                                            planned_gate.loc,
                                            odb::dbNameUniquifyType::IF_NEEDED);
    if (i == num_new - 1) {
      created.nets[i] = snapshot.rootNet();
    } else {
      const std::string net_name
          = root_name + "_shannon_net_" + std::to_string(i);
      created.nets[i] = db_network->makeNet(
          net_name, parent_module, odb::dbNameUniquifyType::IF_NEEDED);
      db_network->staToDb(created.nets[i])->setSigType(modnets.sig_type);
    }
  }
  return created;
}

void deleteOriginalCone(Resizer& resizer, const ShannonConeSnapshot& snapshot)
{
  sta::dbNetwork* db_network = resizer.dbNetwork();
  sta::dbSta* sta = resizer.sta();
  std::vector<sta::Net*> internal_old_nets;
  std::vector<odb::dbModNet*> internal_old_modnets;

  const bool has_hierarchy = db_network->hasHierarchy();
  sta::Net* root_net = snapshot.rootNet();
  for (const ShannonConeGate& cone_gate : std::views::reverse(snapshot.gates)) {
    if (!cone_gate.will_delete) {
      continue;
    }
    if (cone_gate.out_net != nullptr && cone_gate.out_net != root_net) {
      internal_old_nets.push_back(cone_gate.out_net);
      if (has_hierarchy) {
        if (sta::Pin* out_pin
            = db_network->findPin(cone_gate.inst, cone_gate.gate.out_port)) {
          appendUnique(internal_old_modnets, db_network->hierNet(out_pin));
        }
      }
    }
    // dbInst::destroy() disconnects every dbITerm from both dbNet and dbModNet.
    resizer.deleteInstance(cone_gate.inst);
  }
  for (sta::Net* old_net : internal_old_nets) {
    sta->deleteNet(old_net);
  }
  for (odb::dbModNet* mod_net : internal_old_modnets) {
    if (mod_net->connectionCount() == 0) {
      odb::dbModNet::destroy(mod_net);
    }
  }
  resizer.invalidateVertexOrdering();
}

std::pair<sta::Net*, odb::dbModNet*> resolveSignalTarget(
    utl::Logger* logger,
    const ShannonConeSnapshot& snapshot,
    const HierarchyModNets& modnets,
    const CreatedCone& created,
    const ShannonSignalRef& input_ref)
{
  switch (input_ref.kind) {
    case ShannonSignalRef::Kind::kGate:
      return {created.nets[input_ref.index], nullptr};
    case ShannonSignalRef::Kind::kLateNet:
      return {snapshot.late_input.net, modnets.late};
    case ShannonSignalRef::Kind::kBoundaryInput:
      return {snapshot.boundary_inputs[input_ref.index].net,
              modnets.boundary[input_ref.index]};
    case ShannonSignalRef::Kind::kConst0:
    case ShannonSignalRef::Kind::kConst1:
      break;
  }
  logger->critical(
      RSZ, 2040, "Shannon expansion encountered non-net signal reference.");
}

void connectPlannedGates(Resizer& resizer,
                         const ShannonConeSnapshot& snapshot,
                         const ShannonPlan& plan,
                         const HierarchyModNets& modnets,
                         const CreatedCone& created)
{
  sta::dbNetwork* db_network = resizer.dbNetwork();
  const auto connect = [&](sta::Instance* inst,
                           sta::LibertyPort* port,
                           sta::Net* net,
                           odb::dbModNet* modnet) {
    sta::Pin* pin = db_network->findPin(inst, port);
    if (pin == nullptr || net == nullptr) {
      resizer.logger()->critical(
          RSZ,
          2041,
          "Shannon expansion failed to wire port {} on instance {}.",
          port->name(),
          db_network->pathName(inst));
    }
    db_network->connectPin(pin,
                           net,
                           db_network->dbToSta(modnet),
                           /*reassociate_hier_flat=*/false);
  };

  const int num_new = static_cast<int>(plan.gates.size());
  for (int i = 0; i < num_new; ++i) {
    const ShannonGate& planned_gate = plan.gates[i];
    odb::dbModNet* out_modnet = (i == num_new - 1) ? modnets.root : nullptr;
    connect(
        created.insts[i], planned_gate.out_port, created.nets[i], out_modnet);

    for (int pin_idx = 0; pin_idx < planned_gate.num_inputs; ++pin_idx) {
      auto [target_net, target_modnet]
          = resolveSignalTarget(resizer.logger(),
                                snapshot,
                                modnets,
                                created,
                                planned_gate.inputs[pin_idx]);
      connect(created.insts[i],
              planned_gate.input_ports[pin_idx],
              target_net,
              target_modnet);
    }
  }
}

void resetAffectedParasitics(Resizer& resizer,
                             const ShannonConeSnapshot& snapshot)
{
  est::EstimateParasitics* estimate_parasitics = resizer.estimateParasitics();

  // Always erase stale parasitic networks on pre-existing touched nets before
  // marking them invalid: disconnecting root_inst/Y permanently removes its pin
  // node from snapshot.root_net's ParasiticNetwork (including external SPEF),
  // and leaving a driver-less ParasiticNetwork causes Prima/CCS delay
  // calculation to read past an empty threshold_times_ vector. Newly created
  // internal nets have no prior ParasiticNetwork and are marked invalid by
  // est::OdbCallBack on connect.
  const auto reset_parasitics = [&](sta::Net* net) {
    estimate_parasitics->eraseParasitics(net);
    estimate_parasitics->parasiticsInvalid(net);
  };

  reset_parasitics(snapshot.rootNet());
  reset_parasitics(snapshot.late_input.net);
  for (const ShannonBoundaryInput& boundary_input : snapshot.boundary_inputs) {
    reset_parasitics(boundary_input.net);
  }
  for (const ShannonConeGate& cone_gate : snapshot.gates) {
    if (!cone_gate.will_delete) {
      reset_parasitics(cone_gate.out_net);
    }
  }
}

}  // namespace

MoveResult applyShannonPlan(Resizer& resizer,
                            const ShannonConeSnapshot& snapshot,
                            const ShannonPlan& plan)
{
  assert(!plan.gates.empty());
  assert(snapshot.root_pin != nullptr && !snapshot.gates.empty()
         && snapshot.rootInst() != nullptr && snapshot.rootNet() != nullptr);

  sta::dbNetwork* db_network = resizer.dbNetwork();
  // Strict 5-step rewrite order:
  // 1. Resolve hierarchical dbModNets while original pins still exist.
  // 2. Create new instances/nets (using root_inst's name as prefix) before
  //    deleting it.
  // 3. Delete original deletable gates in reverse topological order.
  // 4. Connect new gates (including re-driving reused snapshot.root_net).
  // 5. Erase and invalidate parasitics on every reused touched net.
  const auto modnets = resolveHierarchyModNets(db_network, snapshot);
  if (!modnets.has_value()) {
    return {
        .accepted = false,
        .type = MoveType::kShannonMux,
        .move_count = 0,
        .touched_instances = {},
    };
  }
  CreatedCone created
      = createPlannedInstancesAndNets(resizer, snapshot, plan, *modnets);

  const bool debug = resizer.logger()->debugCheck(RSZ, "shannon_mux_move", 1);
  const std::string root_pin_name
      = debug ? db_network->pathName(snapshot.root_pin) : std::string();
  deleteOriginalCone(resizer, snapshot);
  connectPlannedGates(resizer, snapshot, plan, *modnets, created);
  resetAffectedParasitics(resizer, snapshot);

  if (debug) {
    debugPrint(resizer.logger(),
               RSZ,
               "shannon_mux_move",
               1,
               "ACCEPT ShannonMuxMove {}: {} gates (gain {:.3e}s)",
               root_pin_name,
               static_cast<int>(created.insts.size()),
               plan.estimate.raw_gain.value_or(0.0f));
  }

  return {
      .accepted = true,
      .type = MoveType::kShannonMux,
      .move_count = 1,
      .touched_instances = std::move(created.insts),
  };
}

}  // namespace rsz
