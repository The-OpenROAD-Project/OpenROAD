// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "DelayEstimator.hh"
#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "VtSwapMtCandidate.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class LibertyCell;
}  // namespace sta

namespace rsz {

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

// Run-level limits shared from PowerParallelEvalPolicy through
// PowerVtSwapGenerator to each PowerSwapCandidate.  cheapest_first scores by
// slack spent alone (used while lowering over-limit VT budgets).
struct PowerSwapLimits
{
  // Share of the target's slack a swap, and the swaps admitted in series with
  // it in one batch, may spend; the rest covers estimate error.
  static constexpr float kDefaultSlackRatio = 0.5f;

  float setup_floor{0.0f};
  float hold_margin{0.0f};
  float slack_ratio{kDefaultSlackRatio};
  bool cheapest_first{false};
};

// Per-candidate inputs prepared by PowerVtSwapGenerator.
struct PowerSwapInputs
{
  float power_gain{0.0f};
  float slack{0.0f};
  SlewHeadroom slew_headroom;
};

// A VT swap that saves power by spending positive setup slack.  estimate()
// prices the slowdown with the same DelayEstimator window as the setup moves;
// the score is the power saved per second of slack spent.
class PowerSwapCandidate : public VtSwapMtCandidate
{
 public:
  PowerSwapCandidate(Resizer& resizer,
                     const Target& target,
                     sta::Instance* inst,
                     sta::LibertyCell* candidate_cell,
                     PowerSwapInputs inputs,
                     const PowerSwapLimits& limits);

  Estimate estimate() override;
  float powerGain() const { return power_gain_; }
  sta::LibertyCell* candidateCell() const { return candidate_cell_; }
  // The slack the swap spends; set by estimate().
  float cost() const { return cost_; }

  static constexpr float kSlackRatio = PowerSwapLimits::kDefaultSlackRatio;
  // The estimate reason of a swap over that share.
  static constexpr std::string_view kBudgetReason = "power_slack_budget";

 private:
  bool breaksDrvLimits(const EstimatorContext& context,
                       const sta::LibertyCell* new_cell,
                       const std::vector<StageEvaluation>& trace,
                       const OppositeRfChange& opposite) const;
  bool breaksOutputDrvLimits(const EstimatorContext& context,
                             const sta::LibertyCell* cur_cell,
                             const sta::LibertyCell* new_cell,
                             const std::vector<StageEvaluation>& trace,
                             const OppositeRfChange& opposite) const;
  bool breaksFaninSlewLimits(const sta::LibertyCell* cur_cell,
                             const sta::LibertyCell* new_cell) const;

  float power_gain_{0.0f};
  float slack_{0.0f};
  SlewHeadroom slew_headroom_;
  PowerSwapLimits limits_;
  float cost_{0.0f};
};

}  // namespace rsz
