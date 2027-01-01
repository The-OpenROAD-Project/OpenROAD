// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "LrState.hh"
#include "LrSubproblem.hh"

namespace sta {
class Instance;
class LibertyCell;
}  // namespace sta

namespace utl {
class ThreadPool;
}  // namespace utl

namespace rsz {

class Resizer;

// STA-free view of the design for computing the LR timing weight tw in
//   power + tw * sum(lambda * d).
struct TimingScaleInput
{
  struct Gate
  {
    float power = 0.0f;
    float lambda_delay = 0.0f;
    bool has_pressure = false;
  };
  std::vector<Gate> gates;
};

struct TimingScaleWeight
{
  float tw = 1.0f;
  float l_med = 0.0f;
  float anchor_med = 0.0f;
  bool degenerate = false;
};

// Auto-median timing weight (no STA): tw = timing_bias * l_med / anchor_med.
// Falls back to 1.0 when either median is empty or non-positive.
TimingScaleWeight computeTimingWeight(const TimingScaleInput& in,
                                      float timing_bias);

// One moved gate's signed effect on a net's max-cap slack, in farads.
// Negative means the move pushed the net toward violation.
struct CapContribution
{
  int mover = 0;  // Index into the sweep's commit-ordered movers list.
  float slack_delta = 0.0f;
};

// Pure (no STA): returns the fewest negative contributors (largest offender
// first) needed to bring `slack` back to non-negative, or all negative
// contributors if the net already violated before the sweep.
std::vector<int> selectCapReverts(
    float slack,
    const std::vector<CapContribution>& contributions);

// Pure (no STA): change in effective max-cap limit on a driven pin, in farads.
// Returns 0 when an SDC limit binds or the previous cell had no Liberty limit.
float driverLimitDelta(bool cur_liberty_exists,
                       float cur_liberty_limit,
                       bool prev_liberty_exists,
                       float prev_liberty_limit,
                       float effective_limit);

// Parallel Jacobi sweep over frozen per-gate snapshots, followed by serial
// commit in snapshot order and post-sweep max-capacitance re-check.
class SweepEngine
{
 public:
  struct Stats
  {
    int moves = 0;
    int upsizes = 0;
    int downsizes = 0;
    int cap_reverts = 0;
    bool cap_recheck_bound_hit = false;
  };

  SweepEngine(Resizer* resizer, utl::ThreadPool* thread_pool);

  float computeTimingWeightBase(const LrState& state);
  float leakageOrArea(sta::LibertyCell* cell) const
  {
    return subproblem_.leakageOrArea(cell);
  }
  Stats sweep(LrState& state, float timing_weight, bool power_phase);

 private:
  Resizer* resizer_ = nullptr;
  utl::ThreadPool* thread_pool_ = nullptr;  // Owned by GlobalSizingPolicy.
  LrSubproblem subproblem_;
  std::vector<LrSubproblem::GateSnapshot> snapshots_;
  std::vector<LrSubproblem::GateDecision> decisions_;
};

bool acceptGateMove(const LrSubproblem::GateDecision& decision,
                    float upsize_hysteresis);

}  // namespace rsz
