// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <type_traits>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "rsz/Resizer.hh"

namespace rsz {

class MoveScorer;

// Appends a non-null value that the list does not hold yet.
template <typename T>
void appendUnique(std::vector<T>& values, const std::type_identity_t<T> value)
{
  if (value != nullptr && std::ranges::find(values, value) == values.end()) {
    values.push_back(value);
  }
}

// === Move candidate interface ==============================================

// Base class for one concrete ECO proposal (swap this cell to LVT, insert a
// buffer at that pin, etc.).
//
// Lifecycle:
//   constructed by a MoveGenerator -> policy scores the proposal via
//   candidate.accept(policy.moveScorer()) (worker-safe, no DB mutation) ->
//   policy picks winners -> MoveCommitter::commit(candidate) opens an ECO
//   journal, calls apply() once, and commits or rolls back depending on
//   MoveResult.accepted.
//
// Separation of concerns:
//   Active move/ candidates represent domain-neutral physical ECO proposals
//   (apply, impact, guardedSidePins, and physical parameters).  All objective
//   scoring lives in policy/.  The virtual estimate() hook remains only for
//   move/legacy/ candidates and test stubs.
//
class MoveCandidate
{
 public:
  // === Candidate lifecycle ==================================================
  virtual ~MoveCandidate() = default;

  // Double-dispatch hook for policy-owned MoveScorer implementations
  // (worker-safe, no DB mutation).  Default returns unsupported_move for
  // legacy candidates and test stubs that do not participate in MoveScorer.
  virtual Estimate accept(const MoveScorer& /*scorer*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  // Legacy-only and test-stub fallback; active BatchEngine policies score
  // candidates through moveScorer() -> accept().
  virtual Estimate estimate() { return {.legal = true, .score = 1.0f}; }
  virtual MoveResult apply() = 0;
  virtual MoveType type() const = 0;
  // What applying the move writes and what its estimate read.  The base
  // impact holds the target path's stages the estimate read.
  virtual MoveImpact impact() const;
  // Side pins whose slack the estimate charged; PARALLEL_EVAL checks them
  // after the batch STA to find moves whose side effects were underestimated.
  virtual std::vector<const sta::Pin*> guardedSidePins() const;
  // Side pins paired with their pre-batch slacks for TNS culprit attribution.
  virtual std::vector<std::pair<const sta::Pin*, float>> guardedSidePinSlacks()
      const
  {
    return {};
  }
  static std::vector<const sta::Pin*> faninSidePins(
      const EstimatorContext& estimator_context);
  const Target& target() const { return target_; }
  bool isBankSwap() const;
  // When enabled, the caller must verify deferred flip-flop limits after
  // updating parasitics.
  void setDeferLimitCheck(bool defer) { defer_limit_check_ = defer; }

 protected:
  MoveCandidate(Resizer& resizer, const Target& target);
  // The base impact plus a new cell on inst: inst and every net on its pins.
  MoveImpact cellSwapImpact(sta::Instance* inst) const;
  // Append the net of pin to nets and, when a hierarchical netlist gives pin
  // a module net of its own, its flat net too.
  void appendPinNets(const sta::Pin* pin, std::vector<sta::Net*>& nets) const;
  MoveResult rejectedMove() const;
  std::vector<const sta::Pin*> cellSwapSidePins() const;
  // Whether replacing inst's cell with replacement keeps the electrical
  // limits at the loads after the earlier moves of the batch: the drivers of
  // its inputs keep their max capacitance and, for a flip-flop target, its
  // outputs keep their max capacitance and max slew
  // (SequentialModel::replacementKeepsOutputLimits()).
  bool replacementKeepsLimits(sta::Instance* inst,
                              sta::LibertyCell* replacement) const;

  // === Candidate identity ===================================================
  Resizer& resizer_;
  const Target& target_;  // From the active policy target vector.
  bool defer_limit_check_{false};
};

}  // namespace rsz
