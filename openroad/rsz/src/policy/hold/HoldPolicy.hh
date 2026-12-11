// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/BatchEngine.hh"
#include "engine/BatchSelector.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizerTypes.hh"
#include "policy/hold/HoldPathGroupScope.hh"
#include "policy/hold/HoldScorer.hh"
#include "policy/hold/HoldSetupGuard.hh"
#include "policy/hold/HoldSlowdownStrategy.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"

namespace sta {
class MinMax;
class Path;
class Pin;
class Vertex;
}  // namespace sta

namespace rsz {

class MoveCandidate;
class MoveCommitter;
class MoveGenerator;
class MoveScorer;

// Per-endpoint hold deficit and cumulative setup-delay consumption tracked
// during HoldPolicy batch admission.
struct HoldEndpointBudget
{
  float remaining_deficit{0.0f};
  float consumed_setup_delay{0.0f};
};

// Hold WNS/TNS measured across repairable non-clock-tree endpoints
// (excluding isClock && !hasChecks per #8075).
struct HoldQor
{
  sta::Slack wns{sta::INF};
  sta::Slack tns{0.0f};
};

HoldQor measureHoldQor(Resizer& resizer,
                       double hold_margin,
                       bool respect_path_group = true);

// Native batch parallel-evaluation hold repair policy built directly on
// engine/BatchEngine.  Competes bufferless slowdown (CellSwapGenerator with
// HoldVtSwapStrategy + HoldSizeDownStrategy) and shared hold delay buffering
// (HoldBufferGenerator) in a single stage via HoldScorer; buffering is
// disabled when `-skip_buffering` or `allow_buffering == false`.
class HoldPolicy : public BatchEngine
{
 public:
  HoldPolicy(Resizer& resizer,
             MoveCommitter& committer,
             OptimizationContext& setup_context,
             const OptimizerRunConfig& config,
             bool allow_buffering = true);
  ~HoldPolicy() override;

  const char* name() const override
  {
    return allow_buffering_ ? "HoldPolicy" : "HoldSlowdownPolicy";
  }
  bool start() override;
  void iterate() override;
  void finish() override;

 private:
  struct HoldPathDriverHit
  {
    const sta::Path* driver_path{nullptr};
    sta::Pin* driver_pin{nullptr};
    sta::Pin* load_pin{nullptr};
    int path_index{0};
  };

  struct HoldEndpoint
  {
    const sta::Pin* pin{nullptr};
    sta::Vertex* vertex{nullptr};
    sta::Slack slack{0.0f};
    sta::Path* path{nullptr};
    // Unique eligible drivers first encountered on this endpoint's worst min
    // path (sorted worst-slack-first), reused directly by collectTargets().
    std::vector<HoldPathDriverHit> drivers;
  };

  static constexpr int kMaxCheckpointMisses = 4;

  // === Lifecycle control ====================================================
  void buildHoldGenerators();
  int computeMaxBufferCount() const;
  int remainingBufferBudget() const;
  bool slowdownEnabled() const;
  bool finishIfNoHoldViolations();
  void stopAtCheckpoint();
  void updateRetryState(bool saved, int pre_salvage_moves);

  // === Endpoint collection ==================================================
  BatchScope collectHoldScope();
  void buildBatchCoverage(bool record_group_slacks);
  bool isSlowdownEligibleDriver(const sta::Pin* pin, sta::Vertex* vertex);

  // === BatchEngine hooks ====================================================
  const MoveScorer& moveScorer() const override { return scorer_; }
  bool generatorEnabled(MoveType type) const override;
  bool generatorAllowed(const MoveGenerator& generator) const override;
  void prewarmTargets(const std::vector<Target>& targets) const override;
  void prepareTargets(std::vector<Target>& targets) const override;
  std::vector<Target> collectTargets(
      size_t begin_endpoint,
      size_t end_endpoint,
      std::unordered_set<sta::Pin*>& visited_pins) const override;
  void selectBatch(BatchPool& pool, int batch_cap) override;
  bool tryAcceptSalvagedBatch() override;

  // === Hold QoR, checkpoint, and salvage ====================================
  HoldQor measureQor() const;
  bool acceptsBatch(sta::Slack wns_after, sta::Slack tns_after) const;
  void saveBatchCheckpoint(sta::Slack wns, sta::Slack tns);
  SalvagePlan planSalvage(sta::Slack pre_batch_wns,
                          bool tns_regressed = false) const;
  std::vector<MoveCandidate*> findBatchCulprits(
      sta::Slack pre_batch_wns,
      std::vector<MoveCandidate*>& spared,
      bool tns_regressed = false) const;

  const bool allow_buffering_;
  const sta::MinMax* min_{nullptr};
  int max_buffer_count_{0};
  int checkpoint_misses_{0};
  // Active cap override after a multi-move miss or tabu retry (0 = adaptive).
  int retry_batch_cap_{0};
  // True when temporary tabu entries may hold targets not yet tried alone on
  // the current checkpoint (from a multi-move miss or prior to a saved batch).
  bool can_retry_temporary_tabu_{false};
  sta::Slack checkpoint_wns_{0.0f};
  sta::Slack checkpoint_tns_{0.0f};
  // Active-scope non-clock-tree hold WNS for the batch (path-group WNS under
  // -path_group, design-wide WNS otherwise), shared consistently by
  // EstimatorContext::side_slack_floor, HoldBufferGenerator, and
  // findBatchCulprits().
  sta::Slack pre_batch_wns_{sta::INF};
  // Set when saveBatchCheckpoint() advances timing so SetupGuard pre-batch
  // slacks are refreshed only after a real netlist/timing change.
  bool pre_batch_state_dirty_{false};
  std::vector<HoldEndpoint> violating_endpoints_;
  std::unordered_map<const sta::Pin*, HoldEndpointBudget> endpoint_budgets_;
  std::unordered_map<const sta::Pin*, std::vector<HoldCoveredEndpoint>>
      driver_covered_endpoints_;
  std::unordered_map<const sta::Pin*, std::vector<HoldLoadEndpoints>>
      driver_load_endpoints_;
  mutable HoldPathGroupScope path_group_scope_;
  HoldSlowdownCache slowdown_cache_;
  HoldScorer scorer_;
  std::unique_ptr<BatchSelector> batch_selector_;
  HoldSetupGuard setup_guard_;
};

}  // namespace rsz
