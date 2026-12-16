// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "engine/OptimizationContext.hh"
#include "engine/OptimizerTypes.hh"
#include "move/CellSwap.hh"
#include "move/MoveScorer.hh"
#include "policy/batch/BatchPolicy.hh"
#include "policy/batch/BatchSelector.hh"
#include "policy/batch/BatchState.hh"
#include "policy/batch/BottleneckAnalysis.hh"
#include "policy/setup/SetupScorer.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"

namespace sta {
class LibertyCell;
class LibertyPort;
class MinMax;
class Pin;
class Scene;
}  // namespace sta

namespace rsz {

struct DelayStageState;
class MoveCandidate;
class MoveCommitter;
class MoveGenerator;

// Setup VT-swap filter strategy injected into move/CellSwapGenerator.
class SetupVtSwapStrategy : public CellSwapStrategy
{
 public:
  MoveType moveType() const override { return MoveType::kVtSwap; }
  TargetViewMask requiredViews() const override
  {
    return kPathDriverView | kCaptureCellView;
  }
  bool isApplicable(const CellSwapGenerator& generator,
                    const Target& target) const override;
  CandidateOptions enumerate(const CellSwapGenerator& generator,
                             const Target& target) const override;

 private:
  struct CandidateCells
  {
    bool applicable{false};
    std::vector<sta::LibertyCell*> cells;
    std::vector<float> cost_ratios;
  };

  mutable std::map<sta::LibertyCell*, CandidateCells> candidate_cells_cache_;
};

// Setup size-up filter strategy injected into move/CellSwapGenerator.
class SetupSizeUpStrategy : public CellSwapStrategy
{
 public:
  MoveType moveType() const override { return MoveType::kSizeUp; }
  bool isApplicable(const CellSwapGenerator& generator,
                    const Target& target) const override;
  void prepareInputs(const CellSwapGenerator& generator,
                     Target& target) const override;
  CandidateOptions enumerate(const CellSwapGenerator& generator,
                             const Target& target) const override;

 private:
  friend class ResizerTestPeer;

  struct SizeUpOptions
  {
    std::vector<sta::LibertyCell*> cells;
    std::vector<float> cost_ratios;
    int dual_rf_rejects{0};
  };

  using SizeUpOptionKey = std::
      tuple<const sta::LibertyPort*, const sta::Scene*, const sta::MinMax*>;

  const SizeUpOptions& findSizeUpOptions(const CellSwapGenerator& generator,
                                         const sta::LibertyPort* drvr_port,
                                         const sta::Scene* scene,
                                         const sta::MinMax* min_max) const;
  SizeUpOptions buildSizeUpOptions(const CellSwapGenerator& generator,
                                   const sta::LibertyPort* drvr_port,
                                   const sta::Scene* scene,
                                   const sta::MinMax* min_max) const;

  mutable std::map<SizeUpOptionKey, SizeUpOptions> size_up_options_;
};

// Batch setup repair.  Inherits the domain-neutral MT batch execution engine
// from BatchPolicy and adds setup WNS/TNS checkpointing,
// bottleneck cone weighting, capture-cell evaluation, small-batch retry, and
// the WNS tail.
class SetupPolicy : public BatchPolicy
{
 public:
  SetupPolicy(Resizer& resizer,
              MoveCommitter& committer,
              OptimizationContext& setup_context,
              const OptimizerRunConfig& config);
  ~SetupPolicy() override;

  const char* name() const override { return "SetupPolicy"; }
  bool start() override;
  // One batch: collect endpoints, evaluate them in chunks, select, commit,
  // update timing once and judge the checkpoint.
  void iterate() override;
  void finish() override;

  // WNS better, or TNS better while WNS stays within wns_tolerance of the best
  // checkpoint WNS (a tie when the tolerance is 0).
  static bool batchImprovesCheckpoint(sta::Slack checkpoint_wns,
                                      sta::Slack checkpoint_tns,
                                      sta::Slack current_wns,
                                      sta::Slack current_tns,
                                      sta::Slack best_wns,
                                      sta::Slack wns_tolerance);

 protected:
  // === Subclass hooks (for setup-derived policies such as repair_power) =====
  // start() step: choose the move set from -sequence.
  virtual void selectMoveSequence();
  virtual void buildMoveGenerators(const std::vector<MoveType>& move_types,
                                   const GeneratorContext& context);
  // Collects this batch's target endpoints and returns how many to evaluate;
  // sets failing_endpoint_count for stall/profiling telemetry.
  virtual size_t collectBatchEndpoints(size_t& failing_endpoint_count);
  // Optionally narrows or records the effective batch cap.
  virtual int adjustBatchCap(int batch_cap) { return batch_cap; }
  // The cone weights while the saved batches stall WNS; one analysis serves
  // several batches, and a pause starts the next one fresh.
  virtual void analyzeBottlenecks(const BatchScope& scope);
  // The path-driver targets of the violating endpoints [begin, end);
  // visited_pins dedups drivers across chunks.
  std::vector<Target> collectTargets(
      size_t begin_endpoint,
      size_t end_endpoint,
      std::unordered_set<sta::Pin*>& visited_pins) const override;
  // The conflict-free batch over the whole pool.
  void selectBatch(BatchPool& pool, int batch_cap) override;
  // Worker-safe setup-domain scorer for all active move/ candidates.
  const MoveScorer& moveScorer() const override { return scorer_; }
  // batchImprovesCheckpoint() plus the tail's limit on the TNS a WNS gain may
  // cost.
  virtual bool acceptsBatch(sta::Slack wns_after, sta::Slack tns_after) const;
  // Keep the batch and advance the saved WNS/TNS reference.
  virtual void saveBatchCheckpoint(sta::Slack wns, sta::Slack tns);
  // Moves whose guarded side pins fell below the pre-batch design WNS, or
  // whose own endpoint got worse than the slack its target was collected with
  // (the group's under -path_group).  spared gets the endpoint-worse cell
  // swaps whose own stages did not slow down.
  virtual std::vector<MoveCandidate*> findBatchCulprits(
      sta::Slack pre_batch_wns,
      std::vector<MoveCandidate*>& spared);
  // Ends the run when no setup violation is left in what the verdict judges.
  virtual bool finishIfNoSetupViolations();
  // True when setup batch stall rules end the batch phase; sets reason.
  virtual bool batchStalled(const char*& reason) const;
  // Hands a stalled run to the small-batch retry when no move was kept, else
  // to the WNS tail, or ends it with `reason`.
  virtual void startTailOrFinish(const char* reason);
  // Starts the tail if it is on and has not run.  False when the run should
  // stop instead.
  virtual bool startWnsTail(const char* reason);

  // === Subclass helpers =====================================================
  // A move type runs only when its -skip_* option and the library allow it.
  bool moveEnabled(MoveType type) const;
  // The change of a cell swap's own and fanin stage delays since prepare, less
  // the culprit slowdown threshold; nullopt for other moves or when a stage
  // arc is gone.
  std::optional<float> selfStageDelayDelta(
      const MoveCandidate& candidate) const;
  // Clears the miss tabu and consecutive miss counter (e.g. when a budget
  // floor opens new room).
  void resetRetryState();

  int checkpointMisses() const { return checkpoint_misses_; }
  float referencePeriod() const { return reference_period_; }

 private:
  // The unit tests (TestResizerMt) reach the internals through this peer.
  friend class ResizerTestPeer;

  // WNS and TNS after a timing update.
  struct BatchQor
  {
    sta::Slack wns{0.0f};
    sta::Slack tns{0.0f};
  };

  // === Run setup ============================================================
  void resetRunState();
  // Capture initial QoR and reset checkpoint and stall references.
  void saveInitialCheckpoint();
  // The shortest period of a clock with source pins in any mode, else of a
  // virtual clock, else the shortest set_max_delay; without any of them, the
  // magnitude of the initial WNS.
  float referencePeriod(sta::Slack initial_wns) const;

  // === Batch scope ==========================================================
  // Collects the violating endpoints, prints the progress row and sets the
  // batch scope.
  BatchScope collectTargetEndpoints();
  // Clamp the current failing-endpoint count to the active batch limits.
  int effectiveBatchCap(size_t failing_endpoint_count) const;
  // Restart a run whose batches kept no move with a smaller batch cap once.
  void startSmallBatchRetry();

  // === BatchPolicy hooks =============================================
  void onChunksEvaluated(BatchPool& pool,
                         const BatchScope& scope,
                         size_t next_endpoint) override;
  // The capture-cell targets of the violating endpoints [0, end).
  std::vector<Target> collectCaptureCellTargets(size_t end_endpoint) const;
  // Whether a capture-cell move can enter the batch selection would take:
  // a slot the path-driver moves leave, or the stalled-WNS reserve.
  bool shouldEvaluateCaptureCells(const BatchSelection& selection,
                                  int batch_cap) const;
  // Whether `generator` may run on a target of this batch.
  bool generatorAllowed(const MoveGenerator& generator) const override;
  void onGeneratorPlanned(const MoveGenerator& generator) override;
  // In the WNS tail, admit estimator-rejected moves with positive own-path gain
  // (e.g. side-loss non-improving, below RebufferMt score floor, or SizeUpMt's
  // opposite-transition reject) and let the batch STA judge them.
  const char* permissiveEstimateReason() const override
  {
    return tail_.active() ? "wns_tail_permissive" : nullptr;
  }
  // Candidates know their Target, so the pool alone identifies each entry.
  std::vector<BatchCandidate> makeBatchCandidates(
      const std::vector<TargetEvaluation>& evaluations) const;
  bool tryAcceptSalvagedBatch() override;

  // === Setup QoR, checkpoint, and culprits ==================================
  // Read WNS and TNS after the batch timing update.  Under -path_group they
  // are the group's, as LEGACY judges: another group's worse paths at the
  // same endpoints would hide every gain in the group.
  BatchQor measureQor() const;
  // Whether wns_after improves on the checkpoint WNS.
  bool improvesCheckpointWns(sta::Slack wns_after) const;
  // Whether the batch has moves and every one is a bank swap.
  bool allMovesAreBankSwaps() const;
  // Which moves a missed batch reverts: the non-bank moves of a mixed batch
  // that gained WNS in the tail, else the culprits.
  SalvagePlan planSalvage(sta::Slack pre_batch_wns, sta::Slack wns_after);
  std::optional<float> graphStageDelay(const DelayStageState& stage) const;

  // === Verdict and stop rules ===============================================
  // The verdict: saves a batch that beats the checkpoint, else salvages it
  // without its culprits, speculates on it in the WNS tail, or undoes it.
  // True when the batch or its salvage was saved.
  bool judgeBatch(BatchPool& pool, sta::Slack pre_batch_wns, int& batch_moves);
  sta::Slack checkpointWnsTolerance() const;
  // Charge a missed batch to the checkpoint-miss and stall counters.
  void noteMissedBatch(bool utilization_legal);
  // Speculates on a missed batch in the WNS tail, else undoes it.
  void settleMissedBatch(int batch_moves);
  // Undoes the current batch; a failed speculative run also puts all its
  // instances on the tabu.
  void undoMissedBatch();
  // Ends the run at the -max_utilization area, where nothing may run.
  bool finishAtMaxArea();
  // Ends the run at a hard limit with `reason`: the open journal rolls back to
  // the last checkpoint and a running tail stops.
  void stopAtCheckpoint(const char* reason);
  // Ends the run when the evaluated endpoints yield no target.
  void finishWithoutTargets();
  // Apply the batch-stage stall, miss, and work-budget stop rules.
  void applyStopRules(int batch_moves);
  void printTrackerBatchSummary() const;

  // === WNS tail =============================================================
  // The generators the tail adds for moves the batches did not run.
  void addTailGenerators();
  // Whether the tail may add a generator for a move the batches did not run.
  bool tailMayAddMove(MoveType type) const;
  // Apply the WNS-tail stall and work-budget stop rules.
  void applyTailStopRules(int batch_moves);

  // === Setup-specific state =================================================
  std::unique_ptr<BatchSelector> batch_selector_;
  // The cone weights of stalled batches; refreshed every few batches and when
  // the WNS tail starts.
  std::unique_ptr<BottleneckAnalysis> bottleneck_;
  int bottleneck_age_{std::numeric_limits<int>::max()};
  bool bottleneck_in_tail_{false};

  // Consecutive batches not saved as checkpoints.
  int checkpoint_misses_{0};
  bool small_batch_retry_started_{false};
  // The -max_utilization warning prints once per run.
  bool max_utilization_warned_{false};
  sta::Slack checkpoint_wns_{0.0f};
  sta::Slack checkpoint_tns_{0.0f};
  // Best WNS among saved checkpoints; bounds the tolerated WNS drift.
  sta::Slack best_checkpoint_wns_{0.0f};
  // Scales the WNS thresholds of the stall rules, the checkpoint tolerance
  // and the tail; fixed for the run (see OptimizationPolicyConfig.hh).
  float reference_period_{0.0f};
  // Endpoints a batch may target under -repair_tns.
  size_t max_end_repairs_{std::numeric_limits<size_t>::max()};
  // An unbuffer move in -sequence runs in every batch, not only in the tail's
  // single-move batches.
  bool unbuffer_in_sequence_{false};
  // RebufferMt targets planned in the current batch, against
  // rebuffer_max_targets.
  int rebuffer_targets_in_batch_{0};

  StallMonitor stall_;
  WnsTail tail_;
  SetupScorer scorer_{policy_config_};
};

}  // namespace rsz
