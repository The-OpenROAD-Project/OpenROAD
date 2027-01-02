// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <unordered_set>

namespace odb {
class dbInst;
class dbNet;
}  // namespace odb

namespace sta {
class Instance;
class LibertyCell;
class Net;
class Pin;
class Sdc;
}  // namespace sta

namespace rsz {

class Resizer;

// Main-thread SDC and OpenDB editability guard for logic decomposition.
// Tracks SDC exceptions/constraints, ODB blockages/obstructions/scan chains,
// disabled timing arcs, clock pins, and already-decomposed instances.
class DecomposeGuard
{
 public:
  explicit DecomposeGuard(Resizer& resizer);

  void resetForBlock();
  void refreshCaches() const;
  void invalidateProtectedOdb() const { protected_odb_valid_ = false; }
  void ensureStaCheckPreambles() const;

  void markDecomposedInst(uint32_t inst_id);
  void eraseDecomposedInst(uint32_t inst_id);

  bool isDecomposableInstance(sta::Instance* inst) const;
  bool isSignalNetEditable(const sta::Net* sta_net, odb::dbNet* db_net) const;
  bool isRemovableMidNet(const sta::Net* mid_sta_net, odb::dbNet* mid_db) const;
  bool hasLibraryDisabledTiming(sta::LibertyCell* cell) const;
  bool isClockPinAnyMode(const sta::Pin* pin) const;

  // Supergate fusion replaces two gates by cells that the flow connects to one
  // set of supplies, so fuse only gates whose supply ITerms connect to the same
  // net by MTerm name.
  static bool haveSameSupplyNets(odb::dbInst* db_g1, odb::dbInst* db_g2);

 private:
  void refreshProtectedOdbCache() const;
  void refreshSdcConstraintCache() const;
  void indexSdcObjectConstraints(const sta::Sdc* sdc) const;
  bool isSdcConstrainedPin(const sta::Pin* pin) const;
  bool isSdcConstrainedInstance(const sta::Instance* inst) const;
  bool isSdcConstrainedNet(const sta::Net* net) const;
  bool hasAnnotatedPinState(const sta::Pin* pin) const;
  bool hasDisabledIncidentWire(const sta::Pin* pin,
                               const sta::Net* sta_net) const;

  Resizer& resizer_;
  // OpenDB IDs of instances created by applyPlan in the active block.
  std::unordered_set<uint32_t> decomposed_inst_ids_;
  // Cached SDC exception/group_path/disabled_arc pin, instance, and net sets
  // refreshed on the main thread once per phase.
  mutable bool sdc_cache_valid_{false};
  mutable std::unordered_set<const sta::Pin*> sdc_constrained_pins_;
  mutable std::unordered_set<const sta::Instance*> sdc_constrained_insts_;
  mutable std::unordered_set<const sta::Net*> sdc_constrained_nets_;
  // The STA fanout/capacitance check preamble ran for this block.
  mutable bool sta_checks_ready_{false};
  // protected_odb_inst_ids_ is current.
  mutable bool protected_odb_valid_{false};
  // OpenDB IDs of instances owning a blockage, obstruction, or scan-chain
  // endpoint/enable ITerm.
  mutable std::unordered_set<uint32_t> protected_odb_inst_ids_;
};

}  // namespace rsz
