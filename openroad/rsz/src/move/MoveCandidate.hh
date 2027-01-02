// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <optional>
#include <type_traits>
#include <vector>

#include "OptimizerTypes.hh"
#include "rsz/Resizer.hh"

namespace rsz {

// Appends a non-null value that the list does not hold yet.
template <typename T>
void appendUnique(std::vector<T>& values, const std::type_identity_t<T> value)
{
  if (value != nullptr && std::ranges::find(values, value) == values.end()) {
    values.push_back(value);
  }
}

// Opaque post-apply boundary watch returned by
// MoveCandidate::beginPostApplyWatch(). May outlive its MoveCandidate across
// speculative batches inside one journal.
class MovePostApplyWatch
{
 public:
  virtual ~MovePostApplyWatch() = default;
  virtual void recordAppliedResult(const MoveResult& result) = 0;
  virtual bool active() const = 0;
  virtual bool violated() const = 0;
};

// === Move candidate interface ==============================================

// Base class for one concrete ECO proposal (swap this cell to LVT, insert a
// buffer at that pin, etc.).
//
// Lifecycle:
//   constructed by a MoveGenerator -> estimate() scores the move without
//   mutating design state -> policy compares estimates and picks a winner
//   -> MoveCommitter::commit(candidate) opens an ECO journal, calls apply()
//   once, and commits or rolls back depending on MoveResult.accepted.
//
// Separation of concerns:
//   estimate() must be pure w.r.t. OpenDB/STA so MT policies can call it
//   from worker threads using only prepared Target data.  apply() runs under
//   an open ECO journal on the main thread and is the only place that may
//   mutate the database or perform live STA checks that are not worker-safe.
//
class MoveCandidate
{
 public:
  // === Candidate lifecycle ==================================================
  virtual ~MoveCandidate() = default;

  // Provide a dummy implementation for legacy policy
  virtual Estimate estimate() { return {.legal = true, .score = 1.0f}; }
  virtual MoveResult apply() = 0;
  virtual MoveType type() const = 0;
  // What applying the move writes and what its estimate read.  The base
  // impact holds the target path's stages the estimate read.
  virtual MoveImpact impact() const;
  // Side pins whose slack the estimate charged; PARALLEL_EVAL checks them
  // after the batch STA to find moves whose side effects were underestimated.
  virtual std::vector<const sta::Pin*> guardedSidePins() const { return {}; }
  static std::vector<const sta::Pin*> faninSidePins(
      const EstimatorContext& estimator_context);
  const Target& target() const { return target_; }
  // Instance replaced or swapped by this candidate, compared by address
  // without dereferencing; null when not applicable.
  virtual const sta::Instance* replacedInstance() const { return nullptr; }
  // True for multi-cell restructuring moves subject to restructuring caps and
  // swap-fallback salvage; single-cell remaps/swaps return false.
  virtual bool isRestructuring() const { return false; }
  // True when a capped or salvage-skipped candidate may fall back to a legal
  // in-place cell swap (VtSwap/SizeUp) on the same victim instance.
  virtual bool allowsSwapFallback() const { return false; }
  // Live victim instances deleted or modified by this candidate (primary
  // first, followed by any secondary victims such as a merged supergate sink).
  virtual std::vector<sta::Instance*> victimInstances() const;
  // Capture optional pre-apply watch state before apply(); null when none.
  virtual std::unique_ptr<MovePostApplyWatch> beginPostApplyWatch()
  {
    return nullptr;
  }
  // Custom post-commit stage delay delta for culprit classification; nullopt
  // falls back to the policy's standard revertible cell-move delta check.
  virtual std::optional<float> postCommitStageDelta() const
  {
    return std::nullopt;
  }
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
  void appendPinNets(
      const sta::Pin* pin,
      std::initializer_list<std::vector<sta::Net*>*> net_lists) const;
  MoveResult rejectedMove() const;
  std::vector<const sta::Pin*> cellSwapSidePins() const;
  // Whether replacing inst's cell with replacement keeps the electrical
  // limits at the loads after the earlier moves of the batch: the drivers of
  // its inputs keep their max capacitance and, for a flip-flop target, its
  // outputs keep their max capacitance and max slew
  // (SequentialTimingEstimator::replacementKeepsOutputLimits()).
  bool replacementKeepsLimits(sta::Instance* inst,
                              sta::LibertyCell* replacement) const;
  // The estimate of a flip-flop swap, which the sequential estimator scores,
  // before the candidate's cost scaling; null for any other target.
  std::optional<Estimate> sequentialSwapEstimate(
      const sta::LibertyCell* replacement) const;
  // The fanin side paths' cost of a cell swap, charged against the own-path
  // gain of delay_est.  Updates estimate's side loss and score (the adjusted
  // gain) and rejects it once the gain is gone.
  void chargeCellSwapSideCosts(const DelayEstimate& delay_est,
                               Estimate& estimate) const;

  // === Candidate identity ===================================================
  Resizer& resizer_;
  const Target& target_;  // From the active policy target vector.
  bool defer_limit_check_{false};
};

}  // namespace rsz
