// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "MoveGenerator.hh"
#include "OptimizerTypes.hh"
#include "PowerModel.hh"
#include "PowerSwapCandidate.hh"
#include "VtBudget.hh"
#include "VtSwapMtGenerator.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class dbSta;
class LibertyCell;
class Path;
class Vertex;
}  // namespace sta

namespace rsz {

// The cells each instance failed to estimate to or broke a batch with.
// Power swaps only spend slack, so those stay out of reach for the run.
using RejectedSwaps = std::unordered_map<const sta::Instance*,
                                         std::vector<const sta::LibertyCell*>>;

bool isRejected(const RejectedSwaps& rejected,
                const sta::Instance* inst,
                const sta::LibertyCell* cell);

// The VT-equivalent cells of cell that leak less, slowest first.
// getVTEquivCells() puts the lowest-leakage VT first.
std::vector<sta::LibertyCell*> higherVtCells(Resizer& resizer,
                                             sta::LibertyCell* cell);
// Needs Sta::ensureClkNetwork() of every mode.
bool isClockInAnyMode(sta::dbSta* sta, const sta::Pin* pin);
// The path a swap of the driver at vertex is timed on: its worst slack path,
// or worst arrival path when unconstrained.  Null at a startpoint.
const sta::Path* driverPath(sta::dbSta* sta, sta::Vertex* vertex);
// Non-clock driver pins of an editable logic stdcell that have a timing path.
// Empty when inst is not editable, drives any clock pin, or has no timed
// driver.  Needs Sta::ensureClkNetwork() of every mode.
std::vector<sta::Pin*> swappableDriverPins(Resizer& resizer,
                                           sta::Instance* inst);

// The repair_power form of VtSwapMt: every higher VT of the same size, which
// leaks less and spends the target's slack.  A VT budget run ranks them by
// the slack they spend alone.
class PowerVtSwapGenerator : public VtSwapMtGenerator
{
 public:
  PowerVtSwapGenerator(const GeneratorContext& context,
                       PowerModel& power_model,
                       const RejectedSwaps& rejected,
                       const VtBudgetCounts& vt_budget,
                       const PowerSwapLimits& limits);

  void clearBatchState() { slew_headroom_.clear(); }
  bool isApplicable(const Target& target) const override;
  // Also reads the slew headroom and the power model inputs, and lowers the
  // side slack floor to the setup floor.  Needs Sta::checkSlewsPreamble().
  void prepareInputs(Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

 protected:
  // A capture-cell target has no estimator context to price the slowdown.
  TargetViewMask requiredViews() const override { return kPathDriverView; }

 private:
  SlewHeadroom slewHeadroom(const Target& target) const;
  // The smallest slew limit to slew ratio among the pins of the net, and the
  // smallest limit minus slew in margin.
  float netSlewHeadroom(const sta::Pin* driver_pin, float& margin) const;

  PowerModel& power_model_;
  const RejectedSwaps& rejected_;
  const VtBudgetCounts& vt_budget_;
  const PowerSwapLimits& limits_;
  mutable std::unordered_map<const sta::Pin*, SlewHeadroom> slew_headroom_;
};

}  // namespace rsz
