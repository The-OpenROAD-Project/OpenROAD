// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include "LrState.hh"
#include "sta/LibertyClass.hh"
#include "sta/NetworkClass.hh"

namespace rsz {

enum class BatteryPhase
{
  kTiming = 0,
  kPower = 1,
};

enum class StopReason
{
  kNone,
  kTnsTarget,
  kWnsTarget,
  kTnsStall,
  kPowerStall,
  kTnsDegraded,
  kWallClock,
  kIterationCap,
};

struct ThresholdBatteryInputs
{
  BatteryPhase phase = BatteryPhase::kTiming;
  float tns = 0.0f;
  float wns = 0.0f;
  float T = 0.0f;
  float power = 0.0f;
  bool have_window = false;
  float tns_window_ago = 0.0f;
  float power_window_ago = 0.0f;
  float tns_at_handover = 0.0f;
  float elapsed_s = 0.0f;
  float max_wall_time_s = 3600.0f;
};

StopReason thresholdBatteryStop(const ThresholdBatteryInputs& in);

std::string totalPowerField(const LrState& state, const IterMetrics& metrics);

// Two-phase threshold-battery termination (Chinnery & Keutzer, DAC 2005;
// Sharma et al., TCAD 2020): timing-phase exits hand over to the power
// reduction phase, whose exits stop the loop.
class Termination
{
 public:
  bool stopAfterSweep(const LrState& state,
                      int iter,
                      const IterMetrics& metrics);
  bool inPowerPhase() const { return phase_ == BatteryPhase::kPower; }
  StopReason lastStopReason() const { return last_reason_; }
  void reportRunEnd(const LrState& state);

 private:
  void reportStop(const LrState& state,
                  StopReason reason,
                  const IterMetrics& metrics);

  std::vector<float> tns_history_;
  std::vector<float> power_history_;
  BatteryPhase phase_ = BatteryPhase::kTiming;
  StopReason last_reason_ = StopReason::kNone;
  float tns_at_handover_ = 0.0f;
  int iters_run_ = 0;
  int handover_iter_ = -1;
  bool reported_ = false;
  IterMetrics last_metrics_;
  std::chrono::steady_clock::time_point start_
      = std::chrono::steady_clock::now();
};

class BestTracker
{
 public:
  void consider(const LrState& state, int iter, const IterMetrics& metrics);
  bool restore(LrState& state);

 private:
  bool has_best_ = false;
  bool best_closed_ = false;
  int best_iter_ = -1;
  float best_tns_ = 0.0f;
  float best_power_ = 0.0f;
  std::vector<std::pair<sta::Instance*, sta::LibertyCell*>> best_cells_;
};

}  // namespace rsz
