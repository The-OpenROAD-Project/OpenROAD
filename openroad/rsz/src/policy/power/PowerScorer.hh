// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "estimator/PowerEstimator.hh"
#include "estimator/TimingEstimator.hh"
#include "move/MoveScorer.hh"
#include "policy/power/VtBudget.hh"

namespace sta {
class LibertyCell;
class Pin;
}  // namespace sta

namespace rsz {

class Resizer;

// The slew room among the pins of each net whose slews a swap changes: the
// smallest limit minus slew on the output net, and the smallest limit to slew
// ratio on each input's fanin net, whose load grows with the input pin.
struct SlewHeadroom
{
  struct Output
  {
    std::string port;
    float slew_margin{0.0f};
    float load_cap{0.0f};
    float current_slew{0.0f};
  };
  struct Fanin
  {
    std::string port;
    float headroom{0.0f};
    float load_cap{0.0f};
  };
  std::vector<Output> outputs;
  std::vector<Fanin> fanins;
};

using SlewHeadroomMap = std::unordered_map<const sta::Pin*, SlewHeadroom>;

// Run-level limits shared from PowerPolicy to PowerScorer.  cheapest_first
// scores by slack spent alone (used while lowering over-limit VT budgets).
struct PowerSwapLimits
{
  // Share of the target's slack a swap, and the swaps admitted in series with
  // it in one batch, may spend; the rest covers estimate error.
  static constexpr float kDefaultSlackRatio = 0.5f;

  float setup_floor{0.0f};
  float slack_ratio{kDefaultSlackRatio};
  bool cheapest_first{false};
};

// Power-domain MoveScorer for pure move/CellSwapCandidate proposals.
// Evaluates DRV slew/cap headroom, opposite-RF and sequential setup floor,
// slack budget, and power-per-slack ranking; records slack spent in
// Estimate::slack_cost without subclassing or mutating CellSwapCandidate.
class PowerScorer : public MoveScorer
{
 public:
  PowerScorer(Resizer& resizer,
              const PowerEstimator& power_estimator,
              const VtBudgetCounts& vt_budget,
              const PowerSwapLimits& limits,
              const SlewHeadroomMap& slew_headroom);

  Estimate score(const CellSwapCandidate& candidate) const override;

  static constexpr float kSlackRatio = PowerSwapLimits::kDefaultSlackRatio;
  // The estimate reason of a swap over the allowed slack share.
  static constexpr std::string_view kBudgetReason = "power_slack_budget";

 private:
  bool breaksDrvLimits(const EstimatorContext& context,
                       const sta::LibertyCell* new_cell,
                       const SlewHeadroom& slew_headroom,
                       const std::vector<StageEvaluation>& trace,
                       const OppositeRfChange& opposite) const;
  bool breaksOutputDrvLimits(const EstimatorContext& context,
                             const sta::LibertyCell* cur_cell,
                             const sta::LibertyCell* new_cell,
                             const SlewHeadroom& slew_headroom,
                             const std::vector<StageEvaluation>& trace,
                             const OppositeRfChange& opposite) const;
  bool breaksFaninSlewLimits(const sta::LibertyCell* cur_cell,
                             const sta::LibertyCell* new_cell,
                             const SlewHeadroom& slew_headroom) const;

  Resizer& resizer_;
  const PowerEstimator& power_estimator_;
  const VtBudgetCounts& vt_budget_;
  const PowerSwapLimits& limits_;
  const SlewHeadroomMap& slew_headroom_;
};

}  // namespace rsz
