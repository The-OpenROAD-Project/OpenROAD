// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "engine/BatchEngine.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "engine/BatchSelector.hh"
#include "engine/BatchState.hh"
#include "engine/MoveCommitter.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizationPolicy.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/profile/RepairSetupProfiler.hh"
#include "est/EstimateParasitics.h"
#include "model/SequentialModel.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/TimingArc.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

namespace {

// The wall time of one worker task for the profiler; a null sink measures
// nothing.
class WorkerTimer
{
 public:
  explicit WorkerTimer(double* elapsed) : elapsed_(elapsed)
  {
    if (elapsed_ != nullptr) {
      start_ = std::chrono::steady_clock::now();
    }
  }
  ~WorkerTimer()
  {
    if (elapsed_ != nullptr) {
      *elapsed_ = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - start_)
                      .count();
    }
  }

 private:
  double* elapsed_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace

BatchEngine::BatchEngine(Resizer& resizer,
                         MoveCommitter& committer,
                         OptimizationContext& setup_context,
                         const OptimizerRunConfig& config,
                         const OptimizationPolicyConfig& policy_config)
    : OptimizationPolicy(resizer,
                         committer,
                         setup_context,
                         config,
                         policy_config),
      tabu_(policy_config_.parallel_eval)
{
}

BatchEngine::~BatchEngine() = default;

int BatchEngine::adaptiveBatchSize(const size_t failing_endpoint_count,
                                   const int min_cap,
                                   const int max_cap)
{
  // Each batch pays a full timing update, so the configured cap is a floor;
  // the failing endpoint count raises it up to the bound.
  return static_cast<int>(
      std::min(std::max(failing_endpoint_count, static_cast<size_t>(min_cap)),
               static_cast<size_t>(max_cap)));
}

size_t BatchEngine::evaluationEndpointLimit(const int batch_cap,
                                            const int eval_endpoint_factor,
                                            const int min_endpoints)
{
  // The floor keeps small batches and small designs fully evaluated.
  return std::max(static_cast<size_t>(batch_cap)
                      * static_cast<size_t>(eval_endpoint_factor),
                  static_cast<size_t>(min_endpoints));
}

void BatchEngine::resetBatchState()
{
  committed_moves_ = 0;
  batch_index_ = 0;
  tentative_moves_ = 0;
  batch_journal_open_ = false;
  batch_instances_.clear();
  batch_candidates_.clear();
  batch_swaps_.clear();
  deferred_pending_nets_ = 0;
  work_.reset(graph_->vertexCount());
  tabu_.reset(resizer_.dbNetwork());
}

void BatchEngine::startGeneratorPhase()
{
  if (thread_pool_ == nullptr) {
    thread_pool_ = makeWorkerThreadPool();
  }
  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    generator->startPhase(thread_pool_->threadCount());
  }
}

void BatchEngine::finishBatchWorkers()
{
  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    generator->finishPhase();
  }
  thread_pool_.reset();
}

void BatchEngine::beginBatch()
{
  tabu_.expire(batch_index_);
}

void BatchEngine::clearTemporaryTabu()
{
  tabu_.clearTemporary();
}

void BatchEngine::resetTabu()
{
  tabu_.reset(resizer_.dbNetwork());
}

void BatchEngine::advanceBatchIndex()
{
  ++batch_index_;
}

double BatchEngine::workSeconds() const
{
  return work_.seconds(policy_config_.parallel_eval);
}

BatchEngine::BatchPool BatchEngine::evaluateTargets(const BatchScope& scope)
{
  // Why chunks: a batch commits at most batch_cap moves per timing update,
  // but evaluation cost grows with every target.  So the scope is evaluated
  // worst-first, one chunk at a time, and the next chunk runs only while the
  // batch is not full.
  const size_t chunk_endpoints = evaluationEndpointLimit(
      scope.batch_cap,
      policy_config_.parallel_eval.eval_endpoint_factor,
      policy_config_.parallel_eval.eval_min_endpoints);

  BatchPool pool;
  std::unordered_set<sta::Pin*> visited_pins;
  size_t next_endpoint = 0;
  while (next_endpoint < scope.target_endpoints) {
    const size_t chunk_end
        = std::min(scope.target_endpoints, next_endpoint + chunk_endpoints);
    evaluateChunk(pool, collectTargets(next_endpoint, chunk_end, visited_pins));
    next_endpoint = chunk_end;

    // The selection so far decides whether another chunk is needed; the last
    // selection is the batch iterate() commits.  A batch cut short by the score
    // floor still extends so later chunks can supply candidates above it.
    selectBatch(pool, scope.batch_cap);
    if (next_endpoint >= scope.target_endpoints
        || std::cmp_greater_equal(pool.selection.evaluation_indices.size(),
                                  scope.batch_cap)) {
      break;
    }

    RepairSetupProfiler::event("batch_eval_chunks_extended");
  }

  onChunksEvaluated(pool, scope, next_endpoint);

  work_.addEndpoints(next_endpoint);
  RepairSetupProfiler::event("batch_endpoints_evaluated", next_endpoint);
  if (!pool.targets.empty()) {
    recordSelection(pool);
  }

  return pool;
}

void BatchEngine::evaluateChunk(BatchPool& pool, std::vector<Target> chunk)
{
  if (chunk.empty()) {
    return;
  }

  // Prepare reads live STA on the main thread; generation and estimation
  // then run on the worker pool.
  prewarmTargets(chunk);
  prepareTargets(chunk);

  const std::vector<Target*> targets = pool.adopt(std::move(chunk));
  std::vector<TargetEvaluation> evaluations = generateCandidates(targets);
  // One worker owns each TargetEvaluation, so the pool is never nested.
  estimateTargets(evaluations);

  pool.append(std::move(evaluations));
}

std::vector<Target*> BatchEngine::BatchPool::adopt(std::vector<Target> chunk)
{
  std::vector<Target*> adopted;
  adopted.reserve(chunk.size());
  for (Target& target : chunk) {
    targets.push_back(std::move(target));
    adopted.push_back(&targets.back());
  }

  return adopted;
}

void BatchEngine::BatchPool::append(
    std::vector<TargetEvaluation> chunk_evaluations)
{
  std::ranges::move(chunk_evaluations, std::back_inserter(evaluations));
}

int BatchEngine::targetFanout(const Target& target) const
{
  sta::Vertex* vertex = target.vertex(resizer_);
  int fanout = 0;
  sta::VertexOutEdgeIterator edge_iter(vertex, graph_);
  while (edge_iter.hasNext()) {
    if (edge_iter.next()->isWire()) {
      ++fanout;
    }
  }

  return fanout;
}

std::vector<TargetEvaluation> BatchEngine::generateCandidates(
    const std::vector<Target*>& targets)
{
  const ProfileScope profile("candidate_generation");
  // The main thread applies the skip rules and prepares the generation
  // inputs of each target.
  std::vector<GenerationTask> tasks;
  tasks.reserve(targets.size());
  for (Target* target : targets) {
    tasks.push_back(planGeneration(*target));
  }

  // Every generator runs on the pool; a task without generators stays out.
  std::vector<GenerationTask*> worker_tasks;
  for (GenerationTask& task : tasks) {
    if (!task.generators.empty()) {
      worker_tasks.push_back(&task);
    }
  }

  const bool profiling = RepairSetupProfiler::enabled();
  thread_pool_->parallelFor(
      worker_tasks, [profiling](GenerationTask* const& task) {
        const WorkerTimer timer(profiling ? &task->worker_elapsed : nullptr);
        // Workers have no profiler; collectGenerated() replays their counts.
        const DeferredCountScope counts(profiling ? &task->counts : nullptr);
        for (size_t index = 0; index < task->generators.size(); ++index) {
          task->generated[index]
              = task->generators[index]->generate(*task->target);
        }
      });

  // The main thread folds the tasks back in target order.
  std::vector<TargetEvaluation> evaluations;
  evaluations.reserve(tasks.size());
  for (GenerationTask& task : tasks) {
    evaluations.push_back(collectGenerated(task));
  }

  return evaluations;
}

BatchEngine::GenerationTask BatchEngine::planGeneration(Target& target)
{
  GenerationTask task{.target = &target};
  const bool is_port = target.driver_pin != nullptr
                       && network_->isTopLevelPort(target.driver_pin);
  sta::Instance* inst = is_port ? nullptr : target.inst(resizer_);
  if (is_port ? tabu_.isExcluded(target.driver_pin) : tabu_.isExcluded(inst)) {
    RepairSetupProfiler::event("skip_undo_blocked");
    return task;
  }

  if (is_port ? tabu_.isTabu(target.driver_pin) : tabu_.isTabu(inst)) {
    RepairSetupProfiler::event("skip_miss_tabu");
    return task;
  }

  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    if (!generatorAllowed(*generator)) {
      continue;
    }

    if (!generator->isApplicable(target)) {
      RepairSetupProfiler::event(
          "skip_not_applicable", 1, moveName(generator->type()));
      continue;
    }

    if (generator->type() == MoveType::kBuffer) {
      work_.addPlanRequest();
    }
    onGeneratorPlanned(*generator);

    // Prepare the generator's live STA reads here, so its generate() can run
    // on a worker.
    generator->prepareInputs(target);
    task.generators.push_back(generator.get());
  }

  task.generated.resize(task.generators.size());
  return task;
}

TargetEvaluation BatchEngine::collectGenerated(GenerationTask& task)
{
  const bool profiling = RepairSetupProfiler::enabled();
  TargetEvaluation evaluation;
  for (size_t index = 0; index < task.generators.size(); ++index) {
    CandidateVector& generated = task.generated[index];
    RepairSetupProfiler::movesGenerated(task.generators[index]->type(),
                                        generated);

    evaluation.candidates.reserve(evaluation.candidates.size()
                                  + generated.size());
    std::ranges::move(generated, std::back_inserter(evaluation.candidates));
  }

  if (profiling && !task.generators.empty()) {
    RepairSetupProfiler::replay(task.counts);
    RepairSetupProfiler::workerTime("generation", task.worker_elapsed);
  }

  return evaluation;
}

void BatchEngine::estimateTargets(std::vector<TargetEvaluation>& evaluations)
{
  const ProfileScope profile("candidate_estimation");
  const bool profiling = RepairSetupProfiler::enabled();
  const char* permissive_reason = permissiveEstimateReason();

  std::vector<TargetEvaluation*> tasks;
  tasks.reserve(evaluations.size());
  for (TargetEvaluation& evaluation : evaluations) {
    tasks.push_back(&evaluation);
  }

  thread_pool_->parallelFor(
      tasks,
      [this, profiling, permissive_reason](
          TargetEvaluation* const& evaluation) {
        const WorkerTimer timer(profiling ? &evaluation->worker_elapsed
                                          : nullptr);
        estimateTarget(*evaluation, permissive_reason);
      });

  // Fold the candidate counters into the profiler on the main thread, after
  // the workers finish.
  const ProfileScope reporting("reporting");
  for (TargetEvaluation& evaluation : evaluations) {
    work_.addEstimates(evaluation.candidates.size());
    if (profiling) {
      RepairSetupProfiler::workerTime("estimation", evaluation.worker_elapsed);
      for (size_t index = 0; index < evaluation.candidates.size(); ++index) {
        RepairSetupProfiler::moveEstimated(*evaluation.candidates[index],
                                           evaluation.estimates[index]);
      }

      if (evaluation.hasBestCandidate()) {
        RepairSetupProfiler::event(
            "winners", 1, moveName(evaluation.bestCandidate().type()));
      } else {
        RepairSetupProfiler::event("skip_no_legal_candidate");
      }
    }
  }
}

void BatchEngine::estimateTarget(TargetEvaluation& evaluation,
                                 const char* permissive_reason) const
{
  const MoveScorer& scorer = moveScorer();
  evaluation.estimates.reserve(evaluation.candidates.size());
  for (std::unique_ptr<MoveCandidate>& candidate : evaluation.candidates) {
    Estimate estimate = candidate->accept(scorer);
    // The policy's MoveScorer evaluates domain gain and cost; the move weight
    // sets the balance between moves.
    estimate.score *= policy_config_.scoreScale(candidate->type());
    if (permissive_reason != nullptr && !estimate.legal
        && estimate.tail_admissible) {
      // Trust the own-path gain and leave the side cost to the batch STA.
      estimate.legal = true;
      estimate.reason = permissive_reason;
    }

    evaluation.estimates.push_back(estimate);
    if (!estimate.legal) {
      continue;
    }

    // The first candidate with the highest score wins.
    if (!evaluation.hasBestCandidate()
        || estimate.score > evaluation.best_estimate.score) {
      evaluation.best_candidate = candidate.get();
      evaluation.best_estimate = estimate;
    }
  }
}

void BatchEngine::recordSelection(const BatchPool& pool) const
{
  if (!RepairSetupProfiler::enabled()) {
    return;
  }

  for (const size_t index : pool.selection.evaluation_indices) {
    RepairSetupProfiler::moveSelected(pool.evaluations[index].bestCandidate());
  }

  const BatchSelectionStats& stats = pool.selection.stats;
  RepairSetupProfiler::event("batch_considered", stats.considered);
  RepairSetupProfiler::event("batch_limited", stats.batch_limited);
  RepairSetupProfiler::event("score_limited", stats.score_limited);
  RepairSetupProfiler::event("batch_capture_cells", stats.capture_cells);
  for (size_t index = 0; index < stats.deferred.size(); ++index) {
    const BatchConflictReason reason = static_cast<BatchConflictReason>(index);
    RepairSetupProfiler::event(
        std::string("conflict_") + batchConflictReasonName(reason),
        stats.deferred[index]);
  }
}

void BatchEngine::openBatchJournal()
{
  if (!batch_journal_open_) {
    committer_.beginJournal();
    batch_journal_open_ = true;
  }
}

void BatchEngine::commitBatchJournal()
{
  if (batch_journal_open_) {
    // Timing is already current from the batch-level update.
    committer_.commitJournal(false);
    batch_journal_open_ = false;
  }
  tentative_moves_ = 0;
}

std::optional<BatchEngine::SwapRecord> BatchEngine::recordSwap(
    MoveCandidate& candidate,
    sta::Instance* inst) const
{
  // Remember the cell a size or VT swap replaces, so a salvage can revert it
  // alone.  replaceCell finds masters by name, so a cell whose name maps to
  // another master than the instance has is not recorded.  Target collection
  // already ensures the instance has a Liberty cell and a dbInst master.
  if (!MoveCommitter::isRevertibleCellMove(candidate.type())) {
    return std::nullopt;
  }

  sta::LibertyCell* cell = network_->libertyCell(inst);
  odb::dbInst* physical = resizer_.dbNetwork()->staToDb(inst);
  if (resizer_.block()->getDb()->findMaster(cell->name().c_str())
      != physical->getMaster()) {
    return std::nullopt;
  }

  SwapRecord swap{.candidate = &candidate, .inst = inst, .before_cell = cell};
  physical->getLocation(swap.x, swap.y);
  return swap;
}

int BatchEngine::commitBatch(
    std::vector<TargetEvaluation>& evaluations,
    const BatchSelection& selection,
    const std::unordered_set<const MoveCandidate*>* skip)
{
  int batch_moves = 0;
  batch_instances_.clear();
  batch_candidates_.clear();
  batch_swaps_.clear();
  for (const size_t evaluation_index : selection.evaluation_indices) {
    TargetEvaluation& evaluation = evaluations[evaluation_index];
    MoveCandidate& candidate = evaluation.bestCandidate();
    if (skip != nullptr && skip->contains(&candidate)) {
      continue;
    }

    const Target& target = candidate.target();
    sta::Instance* inst = target.inst(resizer_);
    const sta::dbNetwork* db_network = resizer_.dbNetwork();
    odb::dbInst* db_inst
        = inst != nullptr ? db_network->staToDb(inst) : nullptr;
    // The name is read before the move, which may delete the instance.
    // Top-level port targets (e.g. in2reg hold buffering) have no dbInst; track
    // their dbBTerm so undo/tabu skips them and batch_instances_ stays aligned
    // with batch_candidates_ for revertInPlace().
    InstanceRecord record;
    if (db_inst != nullptr) {
      record = {.inst = inst, .name = db_inst->getName()};
    } else if (target.driver_pin != nullptr
               && db_network->isTopLevelPort(target.driver_pin)) {
      odb::dbITerm* iterm = nullptr;
      odb::dbBTerm* bterm = nullptr;
      odb::dbModITerm* moditerm = nullptr;
      db_network->staToDb(target.driver_pin, iterm, bterm, moditerm);
      if (bterm != nullptr) {
        record = {.name = bterm->getName(), .port_pin = target.driver_pin};
      }
    }

    std::optional<SwapRecord> swap
        = db_inst != nullptr ? recordSwap(candidate, inst) : std::nullopt;
    const bool defer_limits
        = swap.has_value() && batch_journal_open_
          && target.sequential_timing_estimator != nullptr
          && !RepairSetupProfiler::analysis()
          && resizer_.estimateParasitics()->isIncrementalParasiticsEnabled();
    struct DeferGuard
    {
      MoveCandidate& candidate;
      ~DeferGuard() { candidate.setDeferLimitCheck(false); }
    };
    if (defer_limits) {
      candidate.setDeferLimitCheck(true);
    }
    const DeferGuard defer_guard{candidate};
    const MoveResult result = committer_.commit(candidate);
    if (!result.accepted) {
      continue;
    }

    batch_instances_.push_back(std::move(record));
    batch_candidates_.push_back(&candidate);
    if (swap.has_value() && result.move_count == 1
        && result.touched_instances.size() == 1
        && result.touched_instances.front() == inst) {
      swap->result = result;
      swap->deferred_limit_check = defer_limits;
      batch_swaps_.push_back(std::move(*swap));
    }

    committer_.trackMoveAttempt(
        candidate, target.driver_pin, target.endpointPin(resizer_));
    ++batch_moves;
    ++committed_moves_;
    ++tentative_moves_;
  }

  verifyDeferredFlipFlopLimits(batch_moves);
  return batch_moves;
}

void BatchEngine::verifyDeferredFlipFlopLimits(int& batch_moves)
{
  std::vector<size_t> deferred_indices;
  deferred_indices.reserve(batch_swaps_.size());
  for (size_t i = 0; i < batch_swaps_.size(); ++i) {
    if (batch_swaps_[i].deferred_limit_check) {
      deferred_indices.push_back(i);
    }
  }
  if (deferred_indices.empty()) {
    return;
  }

  est::EstimateParasitics* parasitics = resizer_.estimateParasitics();
  const sta::dbNetwork* db_network = resizer_.dbNetwork();

  // Swaps sharing an instance or non-supply flat net can interact, so each
  // pass reverts at most one violator per component to keep reverse commit
  // order.
  std::vector<size_t> component(deferred_indices.size());
  std::iota(component.begin(), component.end(), 0);
  if (deferred_indices.size() > 1) {
    const auto find_root = [&](size_t x) {
      while (component[x] != x) {
        component[x] = component[component[x]];
        x = component[x];
      }
      return x;
    };
    const auto unite = [&](const size_t a, const size_t b) {
      const size_t ra = find_root(a);
      const size_t rb = find_root(b);
      if (ra != rb) {
        component[rb] = ra;
      }
    };
    std::unordered_map<const sta::Instance*, size_t> inst_owner;
    std::unordered_map<const odb::dbNet*, size_t> net_owner;
    for (size_t k = 0; k < deferred_indices.size(); ++k) {
      const sta::Instance* inst = batch_swaps_[deferred_indices[k]].inst;
      if (const auto [it, inserted] = inst_owner.emplace(inst, k); !inserted) {
        unite(it->second, k);
      }
      std::unique_ptr<sta::InstancePinIterator> pin_iter(
          db_network->pinIterator(inst));
      while (pin_iter->hasNext()) {
        const odb::dbNet* db_net = db_network->findFlatDbNet(pin_iter->next());
        if (db_net != nullptr && !db_net->getSigType().isSupply()) {
          if (const auto [it, inserted] = net_owner.emplace(db_net, k);
              !inserted) {
            unite(it->second, k);
          }
        }
      }
    }
    for (size_t k = 0; k < deferred_indices.size(); ++k) {
      component[k] = find_root(k);
    }
  }

  bool any_reverted = false;
  std::vector<char> blocked_component(deferred_indices.size(), 0);
  std::vector<MoveCandidate*> violators;
  while (true) {
    if (parasitics->pendingNetCount() > 0) {
      deferred_pending_nets_ += parasitics->pendingNetCount();
      const ProfileScope scope("incremental_rc");
      parasitics->updateParasitics();
    }
    std::ranges::fill(blocked_component, 0);
    violators.clear();
    bool has_remaining_deferred = false;
    for (size_t k = deferred_indices.size(); k-- > 0;) {
      const SwapRecord& swap = batch_swaps_[deferred_indices[k]];
      if (swap.reverted) {
        continue;
      }
      if (blocked_component[component[k]] != 0) {
        has_remaining_deferred = true;
        continue;
      }
      if (!resizer_.swappedInputPinsKeepMaxCap(
              swap.inst,
              swap.before_cell,
              swap.candidate->target().mode(resizer_))
          || !SequentialModel::swappedCellKeepsOutputLimits(
              resizer_, swap.inst, swap.before_cell)) {
        violators.push_back(swap.candidate);
        blocked_component[component[k]] = 1;
      } else {
        has_remaining_deferred = true;
      }
    }
    if (violators.empty()) {
      break;
    }
    revertInPlace(violators, batch_moves, "limit_recheck");
    any_reverted = true;
    if (!has_remaining_deferred) {
      break;
    }
  }

  if (any_reverted && batch_moves == 0) {
    updateTiming();
  }
}

void BatchEngine::noteTimingUpdate()
{
  work_.addTimingUpdate(resizer_.estimateParasitics()->pendingNetCount()
                        + std::exchange(deferred_pending_nets_, 0));
}

void BatchEngine::updateTiming()
{
  noteTimingUpdate();
  resizer_.updateParasiticsAndTiming();
}

bool BatchEngine::withinMaxUtilization() const
{
  // Only the -max_utilization area limit of repair_timing applies, as in
  // LEGACY; without it any area is legal.
  return !resizer_.overMaxArea();
}

void BatchEngine::undoBatch(const std::vector<InstanceRecord>& speculative)
{
  if (!batch_journal_open_) {
    return;
  }

  RepairSetupProfiler::event("batches_undone");
  RepairSetupProfiler::event("moves_undone", tentative_moves_);
  noteTimingUpdate();
  rollBackJournal();

  // The rollback deleted the instances the open journal created, such as the
  // buffers of a speculative run, so only the instances it kept go on the
  // tabu.
  const sta::dbNetwork* db_network = resizer_.dbNetwork();
  for (sta::Instance* inst : keptInstances(db_network, speculative)) {
    tabu_.addTabu(inst, batch_index_);
  }
  for (const sta::Pin* port_pin : keptPortPins(db_network, speculative)) {
    tabu_.addTabu(port_pin, batch_index_);
  }

  // The same targets would win again from this state, so skip them for a
  // few batches.
  for (sta::Instance* inst : keptInstances(db_network, batch_instances_)) {
    if (tabu_.recordUndo(inst, batch_index_)) {
      RepairSetupProfiler::event("undo_blocked_instances");
    }
  }
  for (const sta::Pin* port_pin : keptPortPins(db_network, batch_instances_)) {
    if (tabu_.recordUndo(port_pin, batch_index_)) {
      RepairSetupProfiler::event("undo_blocked_instances");
    }
  }

  batch_instances_.clear();
}

void BatchEngine::restoreBatchCheckpoint()
{
  if (!batch_journal_open_) {
    return;
  }

  RepairSetupProfiler::event("checkpoints_restored");
  noteTimingUpdate();
  rollBackJournal();
}

void BatchEngine::rollBackJournal()
{
  committer_.restoreJournal();
  // The restore leaves the undone edits in the tracked area, which later
  // phases and the final report read through overMaxArea().
  resizer_.recountDesignAreaAfterUndo();
  batch_journal_open_ = false;
  committed_moves_ -= tentative_moves_;
  tentative_moves_ = 0;
}

void BatchEngine::clearBatchTransientState()
{
  batch_candidates_.clear();
  batch_swaps_.clear();
}

bool BatchEngine::canSalvageBatch() const
{
  if (!batch_journal_open_ || batch_candidates_.empty()) {
    return false;
  }
  // A removed buffer comes back as a new instance when the journal rolls
  // back, so a batch with a removal is not re-committed in part.
  if (std::ranges::any_of(batch_candidates_, [](const MoveCandidate* move) {
        return move->type() == MoveType::kUnbuffer;
      })) {
    RepairSetupProfiler::event("batch_salvage_skipped_removal");
    return false;
  }
  return true;
}

bool BatchEngine::salvageMissedBatch(std::vector<TargetEvaluation>& evaluations,
                                     const BatchSelection& selection,
                                     SalvagePlan plan,
                                     int& batch_moves)
{
  if (!canSalvageBatch()) {
    return false;
  }

  const size_t batch_size = batch_candidates_.size();
  if (plan.reverts.empty() || plan.reverts.size() >= batch_size) {
    return false;
  }

  RepairSetupProfiler::event("batch_salvage_attempts");
  RepairSetupProfiler::event(plan.revert_event, plan.reverts.size());

  std::unordered_set<const MoveCandidate*> skip;
  const auto tabu_moves = [&](const std::vector<MoveCandidate*>& moves) {
    for (MoveCandidate* move : moves) {
      skip.insert(move);
      const Target& target = move->target();
      if (target.driver_pin != nullptr
          && network_->isTopLevelPort(target.driver_pin)) {
        tabu_.addTabu(target.driver_pin, batch_index_);
      } else {
        tabu_.addTabu(target.inst(resizer_), batch_index_);
      }
    }
  };
  if (plan.tabu_reverts) {
    tabu_moves(plan.reverts);
  } else {
    skip.insert(plan.reverts.begin(), plan.reverts.end());
  }

  // Revert only the planned moves and keep the others.  Cell swaps go back to
  // their old cells in place; any other move rolls the batch back and
  // re-commits the rest.  Spared moves that still miss get a second pass.
  bool in_place = true;
  std::vector<MoveCandidate*> blocked = plan.reverts;
  for (int pass = 0; pass < 2; ++pass) {
    if (in_place && revertInPlace(blocked, batch_moves)) {
      RepairSetupProfiler::event("batch_salvage_in_place");
    } else {
      // The roll-back would also drop speculative batches kept in the same
      // journal; the caller keeps or rolls back all of them together.
      if (!plan.allow_rollback) {
        RepairSetupProfiler::event("batch_salvage_skipped_speculating");
        return false;
      }

      // Once the batch is rolled back, later passes re-commit as well.  The
      // restore updates timing, so it counts like an undo.
      in_place = false;
      noteTimingUpdate();
      rollBackJournal();
      openBatchJournal();
      batch_moves = commitBatch(evaluations, selection, &skip);
      if (batch_moves == 0) {
        return false;
      }
    }

    updateTiming();
    if (tryAcceptSalvagedBatch()) {
      return true;
    }

    if (plan.second_pass.empty()
        || skip.size() + plan.second_pass.size() >= batch_size) {
      break;
    }

    RepairSetupProfiler::event("batch_salvage_second_pass");
    tabu_moves(plan.second_pass);
    blocked = std::move(plan.second_pass);
    plan.second_pass.clear();
  }

  RepairSetupProfiler::event("batch_salvage_failed");
  return false;
}

bool BatchEngine::revertInPlace(const std::vector<MoveCandidate*>& moves,
                                int& batch_moves,
                                const char* reason)
{
  std::vector<SwapRecord*> swaps;
  swaps.reserve(moves.size());
  for (const MoveCandidate* move : moves) {
    // Only a recorded cell swap can be reverted in place.
    const std::vector<SwapRecord>::iterator swap
        = std::ranges::find(batch_swaps_, move, &SwapRecord::candidate);
    if (swap == batch_swaps_.end()) {
      return false;
    }

    // A move reverted by an earlier pass has nothing left to undo.
    if (!swap->reverted) {
      swaps.push_back(&*swap);
    }
  }

  const ProfileScope profile("apply");
  for (SwapRecord* swap : swaps) {
    RepairSetupProfiler::beginRevert(*swap->candidate);

    // The inverse swap stays in the open batch journal, so a later restore of
    // the whole batch still lands on the pre-batch state.
    if (!resizer_.replaceCell(swap->inst, swap->before_cell)) {
      logger_->error(
          utl::RSZ, 2037, "PARALLEL_EVAL salvage could not revert a cell swap");
    }

    resizer_.dbNetwork()->staToDb(swap->inst)->setLocation(swap->x, swap->y);

    // Drop the move's pending accounting so the journal commit does not
    // accept it and a later restore does not reject it twice.
    if (!committer_.rejectPendingCellMove(
            swap->result, swap->candidate->target().driver_pin)) {
      logger_->error(
          utl::RSZ, 2038, "PARALLEL_EVAL salvage lost its pending cell move");
    }

    RepairSetupProfiler::endRevert(reason);
    swap->reverted = true;
    // The batch keeps the other moves, as a re-commit without this one would:
    // a later undo or speculation of the batch must not count this move.  The
    // two lists run in parallel, and another kept move may record the same
    // instance.
    const std::vector<MoveCandidate*>::iterator position
        = std::ranges::find(batch_candidates_, swap->candidate);
    batch_instances_.erase(batch_instances_.begin()
                           + (position - batch_candidates_.begin()));
    batch_candidates_.erase(position);
  }

  const int reverted = static_cast<int>(swaps.size());
  batch_moves -= reverted;
  committed_moves_ -= reverted;
  tentative_moves_ -= reverted;
  RepairSetupProfiler::event(std::string_view(reason) == "salvage"
                                 ? "batch_salvage_in_place_reverts"
                                 : "batch_limit_recheck_in_place_reverts",
                             reverted);

  return true;
}

std::optional<float> BatchEngine::selfStageDelayDelta(
    const MoveCandidate& candidate) const
{
  if (!MoveCommitter::isRevertibleCellMove(candidate.type())) {
    return std::nullopt;
  }

  const std::optional<EstimatorContext>& state
      = candidate.target().estimator_context;
  if (!state.has_value() || state->path_stages.empty()) {
    return std::nullopt;
  }

  // The swap changes its own arc and, through the input capacitance, the
  // fanin arc that drives it; the prepared window holds both baselines.
  float delta = 0.0f;
  float baseline = 0.0f;
  const int first = std::max(state->target_stage_index - 1, 0);
  for (int index = first; index <= state->target_stage_index; ++index) {
    const DelayStageState& stage = state->path_stages[index];
    const std::optional<float> delay = graphStageDelay(stage);
    if (!delay.has_value()) {
      return std::nullopt;
    }

    delta += *delay - stage.current_delay;
    baseline += stage.current_delay;
  }

  // Positive when the swap regressed its own stages (slowdown under max,
  // speedup under min); only a visible fraction of the stage delay counts.
  const bool is_min = state->minMax() == sta::MinMax::min();
  const float regression_delta = is_min ? -delta : delta;
  return regression_delta
         - policy_config_.parallel_eval.culprit_delay_ratio
               * std::abs(baseline);
}

std::optional<float> BatchEngine::graphStageDelay(
    const DelayStageState& stage) const
{
  const sta::TimingArc* reference = stage.arc.ref_arc;
  if (stage.driver_pin == nullptr || reference == nullptr) {
    return std::nullopt;
  }

  sta::Vertex* driver = graph_->pinDrvrVertex(stage.driver_pin);
  if (driver == nullptr) {
    return std::nullopt;
  }

  const int dcalc_ap = stage.arc.scene->dcalcAnalysisPtIndex(stage.arc.min_max);
  sta::VertexInEdgeIterator edge_iter(driver, graph_);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    if (edge->isWire()) {
      continue;
    }

    // The swapped cell carries a new arc set; match it by ports and edges.
    const sta::TimingArc* arc
        = findMatchingTimingArc(reference, edge->timingArcSet());
    if (arc != nullptr) {
      return sta::delayAsFloat(graph_->arcDelay(edge, arc, dcalc_ap));
    }
  }

  return std::nullopt;
}

}  // namespace rsz
