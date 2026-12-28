// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "DecomposeTypes.hh"

namespace sta {
class Instance;
class LibertyCell;
}  // namespace sta

namespace rsz {

class Resizer;

// Runtime Liberty FuncExpr-driven complex-gate restructurer that discovers cell
// Boolean functions without cell-name patterns and decomposes multi-input
// combinational cells into faster primitive DAGs when arrival skew or deep
// series transistor stacks limit setup slack.
//
// Compilation-firewall facade (Pimpl) coordinating the decompose subsystems:
//   - BooleanFunc: pure truth-table / FuncExpr / PrimOp manipulation.
//   - DecomposeGuard: main-thread SDC and OpenDB editability caches.
//   - PrimitiveCatalog: immutable Liberty primitive catalog built per phase.
//   - GateContextBuilder: main-thread STA/ODB snapshot capture & net cache.
//   - PaddedDensityGrid: padded placement utilization grid for area checks.
//   - PlanSynthesizer: stateless worker-safe candidate DAG generator.
//   - PlanTimingEvaluator: worker-safe timing, sizing, and electrical scorer.
//   - PlanMaterializer: main-thread DB mutation and live electrical guards.
//   - BoundarySlewWatch: pre/post-apply boundary slew & cap verification.
class LogicDecomposer
{
 public:
  explicit LogicDecomposer(Resizer& resizer);
  ~LogicDecomposer();

  LogicDecomposer(const LogicDecomposer&) = delete;
  LogicDecomposer& operator=(const LogicDecomposer&) = delete;

  // Build the primitive catalog and refresh SDC protection caches on the main
  // thread before single-gate or parallel planning queries.
  void prepareForPhase();
  void setBatchUpstreamCacheEnabled(bool enabled) const;

  // Parasitics decomposition does not support: detailed-routing parasitics
  // and parasitics read from SPEF.
  enum class UnsupportedParasitics : uint8_t
  {
    kNone,
    kDetailedRouting,
    kSpef,
  };
  static UnsupportedParasitics unsupportedParasitics(const Resizer& resizer);
  // Warns (RSZ-0113/0115) and returns true when the current parasitics are
  // unsupported for the decompose move.
  static bool warnIfUnsupportedMoveParasitics(const Resizer& resizer);
  // prepareForPhase() for a decompose move phase; under unsupported
  // parasitics it warns (RSZ-0113/0115) instead and returns false.
  bool prepareForMovePhase();

  // A gate the decompose move can target now: within -max_utilization, under
  // supported parasitics, and an eligible, decomposable instance.
  bool isMoveTarget(sta::Instance* inst) const;
  // A multi-input combinational stdcell eligible as the fanout-1 driver of a
  // 2-gate supergate merge in WNS-tail restructuring.
  bool isSupergateDriverTarget(sta::Instance* inst) const;
  bool phaseHasPropagatedClock() const;
  bool isDecomposableInstance(sta::Instance* inst) const;
  bool isEligibleCell(const sta::LibertyCell* cell) const;

  void setTimingModelConfig(const TimingModelConfig& config);
  // 1.0x-floored library FO4 inverter time scale derived during
  // prepareForPhase().
  float fo4TimeScale() const;

  // Capture main-thread STA/ODB context so worker threads can run planPrepared
  // without touching STA or OpenDB.
  std::shared_ptr<const DecompMtInput> prepareInstance(
      sta::Instance* inst,
      bool skew_safe = false,
      bool allow_supergate = false,
      std::optional<bool> propagated_clk = std::nullopt,
      bool supergate_skew_safe = false) const;
  DecompPlan planPrepared(const DecompMtInput& input,
                          float min_gain,
                          bool allow_tail_own_gain = false) const;

  // Plan a timing-improving decomposition for inst on the main thread.
  DecompPlan planInstance(sta::Instance* inst,
                          float min_gain = 1.0e-12f,
                          bool skew_safe = false,
                          bool allow_supergate = false,
                          std::optional<bool> propagated_clk
                          = std::nullopt) const;

  // Apply a previously planned decomposition to OpenDB/STA. Parallel batch
  // commits set check_live_max_cap so earlier moves in the batch cannot
  // combine with this plan past a shared fanin driver's max_capacitance.
  bool applyPlan(const DecompPlan& plan,
                 std::vector<sta::Instance*>& created_insts,
                 bool check_live_max_cap = false);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rsz
