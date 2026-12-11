// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/CellSwap.hh"
#include "rsz/Resizer.hh"

namespace sta {
class LibertyCell;
}  // namespace sta

namespace rsz {

// One max-corner timing arc (connected input pin and input edge -> output edge)
// contributing to a (scene, output transition) check of a hold slowdown target.
struct HoldMaxArcCheck
{
  SelectedArc arc;
  float input_slew{0.0f};
  float current_model_delay{0.0f};
  float setup_headroom{std::numeric_limits<float>::infinity()};
};

// Max-corner setup and DRV snapshot for one (scene, output transition) of a
// hold slowdown target, prepared on the main thread so worker threads never
// read live STA state.
struct HoldMaxCornerCheck
{
  size_t scene_index{0};
  float load_cap{0.0f};
  float current_sta_slew{0.0f};
  float slew_bias{0.0f};
  float driver_slew_limit{0.0f};
  float current_cap_excess{0.0f};
  // Tightest driver output slew allowed by all fanout load max_transition
  // limits on this net (INF when no fanout load has a slew limit).
  float load_slew_drvr_cap{std::numeric_limits<float>::infinity()};
  std::vector<HoldMaxArcCheck> arcs;
};

// Prepared per-target inputs for hold CellSwap scoring.
struct HoldSlowdownInput
{
  float hold_deficit{0.0f};
  bool allow_setup_violations{false};
  std::vector<HoldCoveredEndpoint> covered_endpoints;
  std::vector<HoldMaxCornerCheck> max_checks;
};

// Per-scene output max-cap and max-slew limits for one replacement cell port,
// prepared on the main thread and read concurrently by HoldScorer workers.
struct HoldSlowdownCellLimits
{
  std::vector<float> scene_max_cap_limits;
  std::vector<float> scene_max_slew_limits;
};

// Main-thread cache shared between HoldVtSwapStrategy, HoldSizeDownStrategy,
// HoldPolicy, and HoldScorer (read-only on worker threads after prepareInputs).
class HoldSlowdownCache
{
 public:
  struct OptionList
  {
    std::vector<sta::LibertyCell*> vt_cells;
    std::vector<sta::LibertyCell*> size_down_cells;
  };

  void clear();

  // Main-thread only: populate options, per-scene output limits, and cost
  // savings for (current_cell, drvr_port_name).
  const OptionList& prepareOptions(const CellSwapGenerator& generator,
                                   sta::LibertyCell* current_cell,
                                   const std::string& drvr_port_name);

  // Main-thread helper for HoldPolicy::isSlowdownEligibleDriver() before
  // generator preparation.
  bool hasAnyOption(Resizer& resizer,
                    const OptimizerRunConfig& run_config,
                    sta::LibertyCell* current_cell,
                    const std::string& drvr_port_name);

  // Worker-safe lookups (entries must be prepared on main thread first).
  const OptionList* findOptions(sta::LibertyCell* current_cell,
                                const std::string& drvr_port_name) const;
  const HoldSlowdownCellLimits* findLimits(
      const sta::LibertyCell* candidate_cell,
      const std::string& drvr_port_name) const;
  float costSavings(const sta::LibertyCell* current_cell,
                    const sta::LibertyCell* candidate_cell) const;

 private:
  using OptionKey = std::pair<const sta::LibertyCell*, std::string>;
  using PairKey = std::pair<const sta::LibertyCell*, const sta::LibertyCell*>;

  const OptionList& ensureOptions(Resizer& resizer,
                                  const OptimizerRunConfig& run_config,
                                  const CellSwapGenerator* generator,
                                  sta::LibertyCell* current_cell,
                                  const std::string& drvr_port_name);

  std::map<OptionKey, OptionList> options_cache_;
  std::map<OptionKey, HoldSlowdownCellLimits> limits_cache_;
  std::map<PairKey, float> cost_savings_cache_;
};

// Policy-injected CellSwapStrategy enumerating higher-VT same-size slowdown
// replacements (MoveType::kVtSwap) for HoldPolicy.
class HoldVtSwapStrategy : public CellSwapStrategy
{
 public:
  explicit HoldVtSwapStrategy(HoldSlowdownCache& cache) : cache_(cache) {}

  MoveType moveType() const override { return MoveType::kVtSwap; }
  bool isApplicable(const CellSwapGenerator& generator,
                    const Target& target) const override;
  void prepareInputs(const CellSwapGenerator& generator,
                     Target& target) const override;
  CandidateOptions enumerate(const CellSwapGenerator& generator,
                             const Target& target) const override;

 private:
  HoldSlowdownCache& cache_;
};

// Policy-injected CellSwapStrategy enumerating same-VT smaller-drive slowdown
// replacements (MoveType::kSizeDown) for HoldPolicy.
class HoldSizeDownStrategy : public CellSwapStrategy
{
 public:
  explicit HoldSizeDownStrategy(HoldSlowdownCache& cache) : cache_(cache) {}

  MoveType moveType() const override { return MoveType::kSizeDown; }
  bool isApplicable(const CellSwapGenerator& generator,
                    const Target& target) const override;
  void prepareInputs(const CellSwapGenerator& generator,
                     Target& target) const override;
  CandidateOptions enumerate(const CellSwapGenerator& generator,
                             const Target& target) const override;

 private:
  HoldSlowdownCache& cache_;
};

}  // namespace rsz
