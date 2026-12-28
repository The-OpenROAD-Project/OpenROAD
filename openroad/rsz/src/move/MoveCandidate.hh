// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "BufferSiteFinder.hh"
#include "OptimizerTypes.hh"
#include "odb/geom.h"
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

// The boxes -pnr_aware judges a cell between `drvr_pin` and `loads` by; see
// BufferSiteFinder::driverLoadBoxes().  Nothing with -pnr_aware off, or
// without a load.
std::optional<BufferSiteFinder::DriverLoadBoxes> pnrDriverLoadBoxes(
    Resizer& resizer,
    const sta::Pin* drvr_pin,
    const sta::PinSeq& loads);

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

  // Where -pnr_aware puts a cell this move adds between `drvr_pin` and
  // `loads`, near `desired`; see BufferSiteFinder::siteNewCell(). Nothing when
  // no site qualifies and the move should be declined.
  std::optional<BufferSiteFinder::Site> siteNewCell(
      const sta::Pin* drvr_pin,
      const odb::Point& desired,
      sta::LibertyCell* cell,
      const sta::PinSeq& loads) const;
  // One -pnr_aware level-1 line for a cell placed with siteNewCell(): `why` it
  // was added, where it stands, and the numbers its site was judged on.
  void reportSitedCell(sta::Instance* inst,
                       const std::string& why,
                       const BufferSiteFinder::Site& site) const;
  // Whether -pnr_aware lets `inst` become `cell` where it stands; see
  // BufferSiteFinder::upsizeFits().
  bool upsizeFits(sta::Instance* inst, sta::LibertyCell* cell) const;

  // siteNewCell() for a `buffer_cell` buffer that is resized afterwards, as
  // resizeNewBuffer() does: with -pnr_aware it is sited for the cell it is
  // expected to end as, found from `loads` and `drvr_loc`, unless its GCell has
  // no free site for that cell and has one for `buffer_cell`. `sited` is the
  // cell the site was made for.
  std::optional<BufferSiteFinder::Site> siteResizedBuffer(
      const sta::Pin* drvr_pin,
      const odb::Point& drvr_loc,
      sta::LibertyCell* buffer_cell,
      sta::LibertyCell* resized,
      const sta::PinSeq& loads,
      sta::LibertyCell*& sited) const;
  // The cell resizeToTargetSlew() should give a `buffer_cell` buffer that
  // drives `loads` from `drvr_loc`, estimated before it exists from their pin
  // capacitance and the wire to them.
  sta::LibertyCell* resizedBufferCell(sta::LibertyCell* buffer_cell,
                                      const odb::Point& drvr_loc,
                                      const sta::PinSeq& loads) const;
  // Resizes the new buffer that drives `buffer_output` to the target slew of
  // its load. With -pnr_aware it takes no cell wider than `sited`, which
  // siteResizedBuffer() made room for.
  void resizeNewBuffer(sta::Pin* buffer_output, sta::LibertyCell* sited) const;

  // === Candidate identity ===================================================
  Resizer& resizer_;
  const Target& target_;  // From the active policy target vector.
  bool defer_limit_check_{false};
};

}  // namespace rsz
