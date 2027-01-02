// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "BatchSelector.hh"
#include "OptimizationPolicy.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "ParallelEvalState.hh"
#include "RepairSetupContext.hh"
#include "RepairSetupProfiler.hh"
#include "rsz/Resizer.hh"

namespace sta {
class Instance;
class LibertyCell;
class Pin;
}  // namespace sta

namespace rsz {

class MoveCandidate;
class MoveCommitter;
class MoveGenerator;
class MovePostApplyWatch;

// Domain-neutral base for parallel-evaluation batch optimization policies
// (e.g., Setup, Hold, DRV, Power) operating on dbInst-backed targets.
//
// Owns the shared, QoR-agnostic batch execution engine:
//   1. Collect target scope (subclass)
//   2. Chunked prepare (main thread) -> MT generate -> MT estimate
//   3. Conflict-free batch selection (subclass)
//   4. Serial journaled commit + single batched parasitics/timing update
//   5. Two-pass culprit salvage (in-place cell swap revert or
//      rollback/recommit), delegating QoR acceptance to the subclass
//
// Subclasses own their QoR metrics, checkpoint verdict, stop rules, move
// generators, and culprit planning.
class ParallelEvalPolicy : public OptimizationPolicy
{
 public:
  ParallelEvalPolicy(Resizer& resizer,
                     MoveCommitter& committer,
                     RepairSetupContext& setup_context,
                     const OptimizerRunConfig& config,
                     const OptimizationPolicyConfig& policy_config);
  ~ParallelEvalPolicy() override;

  // === Batch rules ==========================================================
  // Pure functions of the batch flow.
  // The failing endpoint count clamped to [min_cap, max_cap].
  static int adaptiveBatchSize(size_t failing_endpoint_count,
                               int min_cap,
                               int max_cap);
  // Endpoints per chunk: a multiple of the batch cap, leaving room for
  // conflicts and targets without candidates.
  static size_t evaluationEndpointLimit(int batch_cap,
                                        int eval_endpoint_factor,
                                        int min_endpoints);

 protected:
  // === Batch types ==========================================================
  // The violating endpoints this batch draws from and its move cap.
  struct BatchScope
  {
    size_t target_endpoints{0};
    int batch_cap{0};
  };

  // The candidate pool of one batch.  Candidates keep references to their
  // Target, so the targets live in a deque that never moves them.
  struct BatchPool
  {
    std::deque<Target> targets;
    std::vector<TargetEvaluation> evaluations;
    std::vector<BatchCandidate> candidates;
    BatchSelection selection;

    // Takes a chunk; the returned pointers stay valid for the whole batch.
    std::vector<Target*> adopt(std::vector<Target> chunk);
    void append(std::vector<TargetEvaluation> chunk_evaluations);
  };

  // The moves a missed batch reverts.
  struct SalvagePlan
  {
    // Reverted first.
    std::vector<MoveCandidate*> reverts;
    // Reverted by a second pass when the batch still misses: the culprit
    // search's spared moves.
    std::vector<MoveCandidate*> second_pass;
    // Whether the first-pass reverts are added to the miss tabu (false when
    // splitting a mixed batch so the next batch can re-judge them on their
    // own).
    bool tabu_reverts{true};
    // False when rolling back the open journal would drop earlier speculative
    // batches kept in the same journal.
    bool allow_rollback{true};
    // False when skipped decompose moves must be dropped outright rather than
    // substituted with cell-swap fallbacks (e.g. bank_split salvage).
    bool allow_swap_fallback{true};
    // Profiler event name recorded for the planned first-pass reverts.
    std::string_view revert_event{"batch_culprits"};
  };

  // A cell swap of the current batch with the cell and location it replaced,
  // so a salvage can revert single moves inside the open journal.
  struct SwapRecord
  {
    MoveCandidate* candidate{nullptr};
    sta::Instance* inst{nullptr};
    sta::LibertyCell* before_cell{nullptr};
    int x{0};
    int y{0};
    MoveResult result{};
    bool deferred_limit_check{false};
    bool reverted{false};
  };

  // A committed move of the current batch with an opaque post-apply boundary
  // watch captured before the commit.
  struct PostApplyWatchRecord
  {
    // Non-owning pointer into the active BatchPool; cleared when iterate()
    // exits so speculative batches retain only the watch and victim names.
    MoveCandidate* candidate{nullptr};
    std::unique_ptr<MovePostApplyWatch> watch;
    // The affected instance(s), recorded before the move deleted them.
    InstanceRecord victim;
  };

  // Clears non-owning candidate/swap pointers into the local BatchPool when
  // the batch scope exits, including on early returns.
  class BatchTransientScope
  {
   public:
    explicit BatchTransientScope(ParallelEvalPolicy& policy) : policy_(policy)
    {
    }
    ~BatchTransientScope() { policy_.clearBatchTransientState(); }
    BatchTransientScope(const BatchTransientScope&) = delete;
    BatchTransientScope& operator=(const BatchTransientScope&) = delete;

   private:
    ParallelEvalPolicy& policy_;
  };

  // === Shared lifecycle helpers =============================================
  void resetBatchState();
  void startGeneratorPhase();
  void finishBatchWorkers();
  // Expire temporary tabu entries for the current batch index.
  void beginBatch();
  // Drop temporary tabu entries (e.g. before a retry or tail transition).
  void clearTemporaryTabu();
  // Reset all miss/undo tabu state (e.g. when a budget floor opens new room).
  void resetTabu();
  // Advance the batch counter after committing a batch.
  void advanceBatchIndex();
  // Deterministic work spent so far, in reference seconds.
  double workSeconds() const;

  // Read-only accessors for base-owned batch state.
  int committedMoves() const { return committed_moves_; }
  int tentativeMoves() const { return tentative_moves_; }
  int batchIndex() const { return batch_index_; }
  bool batchJournalOpen() const { return batch_journal_open_; }
  const std::vector<InstanceRecord>& batchInstances() const
  {
    return batch_instances_;
  }
  const std::vector<MoveCandidate*>& batchCandidates() const
  {
    return batch_candidates_;
  }
  const std::vector<SwapRecord>& batchSwaps() const { return batch_swaps_; }

  // === Evaluation ===========================================================
  // Evaluates the scope in chunks, worst slack first, until the batch is full.
  // The returned pool carries the selected batch.
  BatchPool evaluateTargets(const BatchScope& scope);
  // Prepares, generates and estimates one chunk of targets into the pool.
  void evaluateChunk(BatchPool& pool, std::vector<Target> chunk);
  // Resolve the target driver's fanout for generation limits.
  int targetFanout(const Target& target) const;

  // === Commit, timing, and rollback =========================================
  // Start the journal that owns all moves of the next batch.
  void openBatchJournal();
  // Commit the open batch journal (timing is already current from the
  // batch-level update) and clear tentative move accounting.
  void commitBatchJournal();
  // skip lists candidates left out of a re-commit after a salvage.
  int commitBatch(std::vector<TargetEvaluation>& evaluations,
                  const BatchSelection& selection,
                  const std::unordered_set<const MoveCandidate*>* skip
                  = nullptr,
                  bool allow_swap_fallback = true);
  // The batch's parasitics-and-timing update, charged to the work meter.
  virtual void updateTiming();
  // Outcome of evaluating every active post-apply watch in the open journal.
  struct PostApplyWatchVerdict
  {
    std::vector<InstanceRecord> violated_moves;
    std::vector<MoveCandidate*> violated_candidates;

    bool legal() const { return violated_moves.empty(); }
  };

  bool withinMaxUtilization() const;
  bool postApplyWatchesLegal() const;
  PostApplyWatchVerdict evaluatePostApplyWatches() const;
  // Rolls back the current batch and puts the `blamed` instances (all the
  // batch's instances when null), and the `speculative` instances of a failed
  // run, on the tabu.
  void undoBatch(const std::vector<InstanceRecord>& speculative = {},
                 const std::vector<InstanceRecord>* blamed = nullptr);
  // Restore the last saved design before another batch is attempted.
  void restoreBatchCheckpoint();

  // === Salvage ==============================================================
  // True when the current batch has an open journal and committed moves.
  // Callers may pre-check this to skip building a SalvagePlan;
  // salvageMissedBatch() also checks it defensively.
  bool canSalvageBatch() const;
  // Reverts only the planned moves of a missed batch: cell swaps in place,
  // else a rollback and re-commit.  Subclasses that call this must override
  // tryAcceptSalvagedBatch(), which judges each post-salvage timing update.
  bool salvageMissedBatch(std::vector<TargetEvaluation>& evaluations,
                          const BatchSelection& selection,
                          SalvagePlan plan,
                          int& batch_moves);

  // === Domain hooks (implemented by concrete policies) ======================
  virtual std::vector<Target> collectTargets(
      size_t begin_endpoint,
      size_t end_endpoint,
      std::unordered_set<sta::Pin*>& visited_pins) const = 0;
  virtual void selectBatch(BatchPool& pool, int batch_cap) = 0;

  // Optional customization hooks with domain-neutral defaults.
  // Selects the candidate each position in `selection.evaluation_indices`
  // commits (nullptr skips the position).  By default commits each position's
  // bestCandidate() unless `skip` excludes it.
  virtual std::vector<MoveCandidate*> selectCommittedBatchMoves(
      const std::vector<TargetEvaluation>& evaluations,
      const BatchSelection& selection,
      const std::unordered_set<const MoveCandidate*>* skip,
      bool allow_swap_fallback) const;
  virtual void onChunksEvaluated(BatchPool& pool,
                                 const BatchScope& scope,
                                 size_t next_endpoint)
  {
  }
  // Checked per generator in planGeneration() before isApplicable().
  virtual bool generatorAllowed(const MoveGenerator& generator) const
  {
    return true;
  }
  // Called once per generator that passes both generatorAllowed() and
  // isApplicable(), immediately before prepareInputs() (after base WorkMeter
  // accounting for MoveType::kBuffer).
  virtual void onGeneratorPlanned(const MoveGenerator& generator) {}
  // Non-null static string literal enables permissive admission of
  // tail_admissible rejected estimates and supplies their profiler reason.
  virtual const char* permissiveEstimateReason() const { return nullptr; }
  // Score margin (seconds) by which a restructuring decompose must beat the
  // target's best legal cell swap to win; 0 disables the preference.
  virtual float preferCellSwapMarginSec() const { return 0.0f; }
  // Judges the post-salvage state after updateTiming(); commits the checkpoint
  // and returns true if the salvaged batch is accepted.  Must be overridden by
  // subclasses that call salvageMissedBatch().
  virtual bool tryAcceptSalvagedBatch() { return false; }

 private:
  // The unit tests (TestResizerMt) reach the internals through this peer.
  friend class ResizerTestPeer;

  // One target's generation: its generators in sequence order and what each
  // produced.  Workers write only the task's own slots and profiler counts;
  // the main thread folds the task afterwards.
  struct GenerationTask
  {
    Target* target{nullptr};
    std::vector<MoveGenerator*> generators{};
    std::vector<CandidateVector> generated{};
    RepairSetupProfiler::DeferredCounts counts{};
    double worker_elapsed{0.0};
  };

  // Candidates in target order, each target's in generator order:
  // planGeneration() on the main thread, generate() on the pool, then
  // collectGenerated().
  std::vector<TargetEvaluation> generateCandidates(
      const std::vector<Target*>& targets);
  // One target's tabu checks, generator filtering, and input preparation.
  GenerationTask planGeneration(Target& target);
  // The task's candidates in generator order; also replays the profiler
  // counts and the generation time the worker recorded for the task.
  TargetEvaluation collectGenerated(GenerationTask& task);
  // Score each target's generated candidates on the worker pool.
  void estimateTargets(std::vector<TargetEvaluation>& evaluations);
  // Non-null permissive_reason keeps tail_admissible estimator-rejected
  // candidates so the batch STA can judge them.  policy_config holds the move
  // weights; prefer_swap_margin_sec requires restructuring decompositions to
  // clear the target's best legal cell swap by that margin.
  static void estimateTarget(TargetEvaluation& evaluation,
                             const char* permissive_reason,
                             const OptimizationPolicyConfig& policy_config,
                             float prefer_swap_margin_sec);
  // The profiler records of the batch evaluateTargets() selected.
  void recordSelection(const BatchPool& pool) const;

  // Capture the original cell and placement for selective salvage.
  std::optional<SwapRecord> recordSwap(MoveCandidate& candidate,
                                       sta::Instance* inst) const;
  // A parasitics-and-timing update or journal restore the policy requests.
  void noteTimingUpdate();
  // Restores the batch journal and takes back its moves.  The callers count the
  // timing update.
  void rollBackJournal();
  void clearBatchTransientState();
  // Restores fanin and output limits for swaps that skipped mid-batch checks
  // after batched parasitics updates.
  void verifyDeferredFlipFlopLimits(int& batch_moves);
  // Swaps the listed moves back to their old cells.  False, with nothing
  // touched, when a move is not a recorded cell swap.
  bool revertInPlace(const std::vector<MoveCandidate*>& moves,
                     int& batch_moves,
                     const char* reason = "salvage");

  // Applied moves, including the current tentative batch until rollback.
  int committed_moves_{0};
  int batch_index_{0};
  // Moves committed since the last saved checkpoint.
  int tentative_moves_{0};
  size_t deferred_pending_nets_{0};
  bool batch_journal_open_{false};

  // Moves of the batch under evaluation.  The candidates and swaps point into
  // the BatchPool of iterate() and are cleared by BatchTransientScope.
  std::vector<InstanceRecord> batch_instances_;
  std::vector<MoveCandidate*> batch_candidates_;
  std::vector<SwapRecord> batch_swaps_;
  // Pre-commit post-apply boundary watches for uncommitted moves in the open
  // batch journal.
  std::vector<PostApplyWatchRecord> batch_watches_;

  WorkMeter work_;
  MissTabu tabu_;
};

}  // namespace rsz
