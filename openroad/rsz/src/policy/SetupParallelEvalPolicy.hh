// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

#include "BatchSelector.hh"
#include "BottleneckAnalysis.hh"
#include "OptimizerTypes.hh"
#include "ParallelEvalPolicy.hh"
#include "ParallelEvalState.hh"
#include "RepairSetupContext.hh"
#include "decompose/DecomposeRegime.hh"
#include "move/MoveGenerator.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"

namespace sta {
class Pin;
}  // namespace sta

namespace rsz {

struct DelayStageState;
class DecomposeMtGenerator;
class MoveCandidate;
class MoveCommitter;
class MoveGenerator;

// Batch setup repair.  Inherits the domain-neutral MT batch execution engine
// from ParallelEvalPolicy and adds setup WNS/TNS checkpointing,
// bottleneck cone weighting, capture-cell evaluation, small-batch retry, and
// the WNS tail.
class SetupParallelEvalPolicy : public ParallelEvalPolicy
{
 public:
  SetupParallelEvalPolicy(Resizer& resizer,
                          MoveCommitter& committer,
                          RepairSetupContext& setup_context,
                          const OptimizerRunConfig& config);
  ~SetupParallelEvalPolicy() override;

  const char* name() const override { return "SetupParallelEvalPolicy"; }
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
  // Configure regime-adaptive batch caps and generator scoring weights before
  // worker generators start the phase.
  virtual void configureAdaptiveRegimes();
  void buildMoveGenerators(const std::vector<MoveType>& move_types,
                           const GeneratorContext& context) override;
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
  float preferCellSwapMarginSec() const override;
  // Enforce per-batch worst-slack-first decompose cap and fall back capped or
  // salvage-skipped decompose targets to legal VtSwap/SizeUp candidates.
  std::vector<MoveCandidate*> selectCommittedBatchMoves(
      const std::vector<TargetEvaluation>& evaluations,
      const BatchSelection& selection,
      const std::unordered_set<const MoveCandidate*>* skip,
      bool allow_swap_fallback) const override;
  // batchImprovesCheckpoint() plus the tail's limit on the TNS a WNS gain may
  // cost.
  virtual bool acceptsBatch(sta::Slack wns_after, sta::Slack tns_after) const;
  // Keep the batch and advance the saved WNS/TNS reference.
  virtual void saveBatchCheckpoint(sta::Slack wns, sta::Slack tns);
  // Moves whose guarded side pins fell below the pre-batch design WNS, or
  // whose own endpoint got worse than the slack its target was collected with
  // (the group's under -path_group).  spared gets the endpoint-worse cell
  // swaps whose own stages did not slow down.  The moves watch_verdict lists
  // are culprits too.
  virtual std::vector<MoveCandidate*> findBatchCulprits(
      sta::Slack pre_batch_wns,
      const PostApplyWatchVerdict& watch_verdict,
      std::vector<MoveCandidate*>& spared);
  // Ends the run when no setup violation is left in what the verdict judges.
  virtual bool finishIfNoSetupViolations();
  // Ends the run at the -max_utilization area, where nothing may run.
  virtual bool finishAtMaxArea();
  // True when setup batch stall rules end the batch phase; sets reason.
  virtual bool batchStalled(const char*& reason) const;
  // Hands a stalled run to the small-batch retry when no move was kept, else
  // to the WNS tail, or ends it with `reason`.
  virtual void startTailOrFinish(const char* reason);
  // Starts the tail if it is on and has not run.  False when the run should
  // stop instead.
  virtual bool startWnsTail(const char* reason);
  // Whether the tail may add a generator for a move the batches did not run.
  virtual bool tailMayAddMove(MoveType type) const;
  // Print progress table header and iteration rows during this phase.
  virtual bool shouldPrintProgress() const { return true; }
  // Print per-batch tracker summary at the end of iterate().
  virtual void printTrackerBatchSummary() const;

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
  void disableDecomposeBatchCap()
  {
    regime_.batch_pct = 0.0f;
    regime_.batch_cap = 0;
  }

  int checkpointMisses() const { return checkpoint_misses_; }
  sta::Slack checkpointWns() const { return checkpoint_wns_; }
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

  // === ParallelEvalPolicy hooks =============================================
  void onChunksEvaluated(BatchPool& pool,
                         const BatchScope& scope,
                         size_t next_endpoint) override;
  // The capture-cell targets of the violating endpoints [0, end).
  std::vector<Target> collectCaptureCellTargets(size_t end_endpoint) const;
  // Whether to prepare capture-cell targets for this batch: always when a
  // generator takes them, so their moves compete by priority score.
  bool shouldEvaluateCaptureCells() const;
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
  // Whether the WNS tail or a WNS-only run (-repair_tns 0) focuses on the
  // worst path.
  bool worstPathFocus() const;
  // Whether bank swaps' measured setup WNS gain is exempt from per-bit TNS
  // loss on this batch.
  bool bankSwapsExemptFromTns(sta::Slack wns_after) const;
  // Whether the batch has moves and every one is a bank swap.
  bool allMovesAreBankSwaps() const;
  // Which moves a missed batch reverts: the non-bank moves of a mixed batch
  // that gained WNS in the tail or under -repair_tns 0, else the culprits.
  SalvagePlan planSalvage(sta::Slack pre_batch_wns,
                          sta::Slack wns_after,
                          const PostApplyWatchVerdict& watch_verdict);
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
  // `watch_violators` are the moves whose post-apply watches failed.
  void settleMissedBatch(int batch_moves,
                         const std::vector<InstanceRecord>& watch_violators);
  // Undoes the current batch; a failed speculative run also puts all its
  // instances on the tabu.  A batch with `watch_violators` blames only them.
  void undoMissedBatch(const std::vector<InstanceRecord>& watch_violators);
  // Ends the run at a hard limit with `reason`: the open journal rolls back to
  // the last checkpoint and a running tail stops.
  void stopAtCheckpoint(const char* reason);
  // Ends the run when the evaluated endpoints yield no target.
  void finishWithoutTargets();
  // Apply the batch-stage stall, miss, and work-budget stop rules.
  void applyStopRules(int batch_moves);

  // === WNS tail =============================================================
  // The generators the tail adds for moves the batches did not run.
  void addTailGenerators();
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

  // Violating endpoints when the phase starts.
  size_t initial_fep_{0};
  DecomposeRegime regime_;
  // Non-owning pointer into move_generators_ when kDecompose is active.
  DecomposeMtGenerator* decompose_generator_{nullptr};
};

}  // namespace rsz
