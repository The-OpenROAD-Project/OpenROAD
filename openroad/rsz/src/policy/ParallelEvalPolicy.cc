// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "ParallelEvalPolicy.hh"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <limits>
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

#include "BatchSelector.hh"
#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizationPolicy.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "ParallelEvalState.hh"
#include "RepairSetupContext.hh"
#include "RepairSetupProfiler.hh"
#include "SequentialTimingEstimator.hh"
#include "db_sta/dbNetwork.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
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

void addRecordTabu(const sta::dbNetwork* db_network,
                   MissTabu& tabu,
                   const InstanceRecord& record,
                   const int batch_index)
{
  const auto add_by_name = [&](const std::string& name) {
    if (odb::dbInst* db_inst = db_network->block()->findInst(name.c_str());
        db_inst != nullptr) {
      tabu.addTabu(db_network->dbToSta(db_inst), batch_index);
    }
  };
  add_by_name(record.name);
  for (const auto& [extra_inst, extra_name] : record.extra_victims) {
    static_cast<void>(extra_inst);
    add_by_name(extra_name);
  }
}

}  // namespace

ParallelEvalPolicy::ParallelEvalPolicy(
    Resizer& resizer,
    MoveCommitter& committer,
    RepairSetupContext& setup_context,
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

ParallelEvalPolicy::~ParallelEvalPolicy() = default;

int ParallelEvalPolicy::adaptiveBatchSize(const size_t failing_endpoint_count,
                                          const int min_cap,
                                          const int max_cap)
{
  // Each batch pays a full timing update, so the configured cap is a floor;
  // the failing endpoint count raises it up to the bound.
  return static_cast<int>(
      std::min(std::max(failing_endpoint_count, static_cast<size_t>(min_cap)),
               static_cast<size_t>(max_cap)));
}

size_t ParallelEvalPolicy::evaluationEndpointLimit(
    const int batch_cap,
    const int eval_endpoint_factor,
    const int min_endpoints)
{
  // The floor keeps small batches and small designs fully evaluated.
  return std::max(static_cast<size_t>(batch_cap)
                      * static_cast<size_t>(eval_endpoint_factor),
                  static_cast<size_t>(min_endpoints));
}

void ParallelEvalPolicy::resetBatchState()
{
  committed_moves_ = 0;
  batch_index_ = 0;
  tentative_moves_ = 0;
  batch_journal_open_ = false;
  batch_instances_.clear();
  batch_candidates_.clear();
  batch_swaps_.clear();
  batch_watches_.clear();
  deferred_pending_nets_ = 0;
  work_.reset(graph_->vertexCount());
  tabu_.reset(resizer_.dbNetwork());
}

void ParallelEvalPolicy::startGeneratorPhase()
{
  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    generator->startPhase(thread_pool_->threadCount());
  }
}

void ParallelEvalPolicy::finishBatchWorkers()
{
  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    generator->finishPhase();
  }
  thread_pool_.reset();
}

void ParallelEvalPolicy::beginBatch()
{
  tabu_.expire(batch_index_);
}

void ParallelEvalPolicy::clearTemporaryTabu()
{
  tabu_.clearTemporary();
}

void ParallelEvalPolicy::resetTabu()
{
  tabu_.reset(resizer_.dbNetwork());
}

void ParallelEvalPolicy::advanceBatchIndex()
{
  ++batch_index_;
}

double ParallelEvalPolicy::workSeconds() const
{
  return work_.seconds(policy_config_.parallel_eval);
}

ParallelEvalPolicy::BatchPool ParallelEvalPolicy::evaluateTargets(
    const BatchScope& scope)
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

void ParallelEvalPolicy::evaluateChunk(BatchPool& pool,
                                       std::vector<Target> chunk)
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

std::vector<Target*> ParallelEvalPolicy::BatchPool::adopt(
    std::vector<Target> chunk)
{
  std::vector<Target*> adopted;
  adopted.reserve(chunk.size());
  for (Target& target : chunk) {
    targets.push_back(std::move(target));
    adopted.push_back(&targets.back());
  }

  return adopted;
}

void ParallelEvalPolicy::BatchPool::append(
    std::vector<TargetEvaluation> chunk_evaluations)
{
  std::ranges::move(chunk_evaluations, std::back_inserter(evaluations));
}

int ParallelEvalPolicy::targetFanout(const Target& target) const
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

std::vector<TargetEvaluation> ParallelEvalPolicy::generateCandidates(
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

ParallelEvalPolicy::GenerationTask ParallelEvalPolicy::planGeneration(
    Target& target)
{
  GenerationTask task{.target = &target};
  sta::Instance* inst = target.inst(resizer_);
  if (tabu_.isExcluded(inst)) {
    RepairSetupProfiler::event("skip_undo_blocked");
    return task;
  }

  if (tabu_.isTabu(inst)) {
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

TargetEvaluation ParallelEvalPolicy::collectGenerated(GenerationTask& task)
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

void ParallelEvalPolicy::estimateTargets(
    std::vector<TargetEvaluation>& evaluations)
{
  const ProfileScope profile("candidate_estimation");
  const bool profiling = RepairSetupProfiler::enabled();
  const char* permissive_reason = permissiveEstimateReason();

  std::vector<TargetEvaluation*> tasks;
  tasks.reserve(evaluations.size());
  for (TargetEvaluation& evaluation : evaluations) {
    tasks.push_back(&evaluation);
  }

  const OptimizationPolicyConfig& policy_config = policy_config_;
  const float prefer_swap_margin_sec = preferCellSwapMarginSec();
  thread_pool_->parallelFor(
      tasks,
      [profiling, permissive_reason, &policy_config, prefer_swap_margin_sec](
          TargetEvaluation* const& evaluation) {
        const WorkerTimer timer(profiling ? &evaluation->worker_elapsed
                                          : nullptr);
        estimateTarget(*evaluation,
                       permissive_reason,
                       policy_config,
                       prefer_swap_margin_sec);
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

void ParallelEvalPolicy::estimateTarget(
    TargetEvaluation& evaluation,
    const char* permissive_reason,
    const OptimizationPolicyConfig& policy_config,
    const float prefer_swap_margin_sec)
{
  bool has_legal_swap = false;
  float best_swap_score = -std::numeric_limits<float>::infinity();

  evaluation.estimates.reserve(evaluation.candidates.size());
  for (std::unique_ptr<MoveCandidate>& candidate : evaluation.candidates) {
    Estimate estimate = candidate->estimate();
    // The candidate scores its own gain and cost; the move weight sets the
    // balance between moves.
    estimate.score *= policy_config.scoreScale(candidate->type());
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

    if (MoveCommitter::isRevertibleCellMove(candidate->type())
        && (!has_legal_swap || estimate.score > best_swap_score)) {
      has_legal_swap = true;
      best_swap_score = estimate.score;
    }
  }

  // A restructuring decompose that does not beat the best legal cell swap by
  // the margin leaves the target to the swap.
  for (size_t index = 0; index < evaluation.candidates.size(); ++index) {
    const Estimate& estimate = evaluation.estimates[index];
    if (!estimate.legal) {
      continue;
    }
    MoveCandidate* candidate = evaluation.candidates[index].get();
    if (prefer_swap_margin_sec > 0.0f && has_legal_swap
        && estimate.score <= best_swap_score + prefer_swap_margin_sec
        && candidate->isRestructuring()) {
      continue;
    }

    // The first candidate with the highest score wins.
    if (!evaluation.hasBestCandidate()
        || estimate.score > evaluation.best_estimate.score) {
      evaluation.best_candidate = candidate;
      evaluation.best_estimate = estimate;
    }
  }
}

void ParallelEvalPolicy::recordSelection(const BatchPool& pool) const
{
  if (!RepairSetupProfiler::enabled()) {
    return;
  }

  const std::vector<MoveCandidate*> chosen
      = selectCommittedBatchMoves(pool.evaluations,
                                  pool.selection,
                                  /*skip=*/nullptr,
                                  /*allow_swap_fallback=*/false);
  for (size_t pos = 0; pos < chosen.size(); ++pos) {
    MoveCandidate* candidate = chosen[pos];
    if (candidate == nullptr) {
      continue;
    }
    RepairSetupProfiler::moveSelected(*candidate);
    if (!RepairSetupProfiler::analysis() || !candidate->allowsSwapFallback()) {
      continue;
    }
    // Salvage rollback can substitute a legal cell-swap fallback from the same
    // TargetEvaluation after journalRestore() invalidates
    // Target::endpoint_path. Pre-capture each fallback's observer now while STA
    // paths are still live.
    const TargetEvaluation& evaluation
        = pool.evaluations[pool.selection.evaluation_indices[pos]];
    for (size_t i = 0; i < evaluation.candidates.size(); ++i) {
      MoveCandidate* fallback = evaluation.candidates[i].get();
      if (fallback != candidate && evaluation.estimates[i].legal
          && MoveCommitter::isRevertibleCellMove(fallback->type())) {
        RepairSetupProfiler::copySelectedObserver(*fallback, *candidate);
      }
    }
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

void ParallelEvalPolicy::openBatchJournal()
{
  if (!batch_journal_open_) {
    committer_.beginJournal();
    batch_journal_open_ = true;
  }
}

void ParallelEvalPolicy::commitBatchJournal()
{
  if (batch_journal_open_) {
    // Timing is already current from the batch-level update.
    committer_.commitJournal(false);
    batch_journal_open_ = false;
  }
  batch_watches_.clear();
  tentative_moves_ = 0;
}

std::optional<ParallelEvalPolicy::SwapRecord> ParallelEvalPolicy::recordSwap(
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

std::vector<MoveCandidate*> ParallelEvalPolicy::selectCommittedBatchMoves(
    const std::vector<TargetEvaluation>& evaluations,
    const BatchSelection& selection,
    const std::unordered_set<const MoveCandidate*>* skip,
    const bool /*allow_swap_fallback*/) const
{
  std::vector<MoveCandidate*> chosen(selection.evaluation_indices.size(),
                                     nullptr);
  for (size_t pos = 0; pos < selection.evaluation_indices.size(); ++pos) {
    MoveCandidate& cand
        = evaluations[selection.evaluation_indices[pos]].bestCandidate();
    if (skip == nullptr || !skip->contains(&cand)) {
      chosen[pos] = &cand;
    }
  }
  return chosen;
}

int ParallelEvalPolicy::commitBatch(
    std::vector<TargetEvaluation>& evaluations,
    const BatchSelection& selection,
    const std::unordered_set<const MoveCandidate*>* skip,
    const bool allow_swap_fallback)
{
  int batch_moves = 0;
  const std::vector<MoveCandidate*> chosen = selectCommittedBatchMoves(
      evaluations, selection, skip, allow_swap_fallback);

  batch_instances_.clear();
  batch_candidates_.clear();
  batch_swaps_.clear();
  std::vector<std::unique_ptr<MovePostApplyWatch>> pre_watches(
      selection.evaluation_indices.size());
  for (size_t pos = 0; pos < selection.evaluation_indices.size(); ++pos) {
    if (chosen[pos] != nullptr) {
      pre_watches[pos] = chosen[pos]->beginPostApplyWatch();
    }
  }

  for (size_t pos = 0; pos < selection.evaluation_indices.size(); ++pos) {
    if (chosen[pos] == nullptr) {
      continue;
    }
    MoveCandidate& candidate = *chosen[pos];

    const Target& target = candidate.target();
    const std::vector<sta::Instance*> victims = candidate.victimInstances();
    sta::Instance* inst
        = !victims.empty() ? victims.front() : target.inst(resizer_);
    // Names are read before the move, which may delete the instances.
    InstanceRecord record{
        .inst = inst,
        .name = resizer_.dbNetwork()->staToDb(inst)->getName(),
        .extra_victims = {},
    };
    for (size_t v = 1; v < victims.size(); ++v) {
      record.extra_victims.emplace_back(
          victims[v], resizer_.dbNetwork()->staToDb(victims[v])->getName());
    }

    std::optional<SwapRecord> swap = recordSwap(candidate, inst);
    // The tracker names the target pin before the move, which may delete its
    // instance; the attempt is recorded after the commit.
    if (committer_.moveTrackerEnabled(2)) {
      if (const sta::Pin* endpoint_pin = target.endpointPin(resizer_)) {
        committer_.setCurrentEndpoint(endpoint_pin);
      }
      committer_.trackViolator(target.driver_pin);
    }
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

    if (pre_watches[pos] != nullptr) {
      pre_watches[pos]->recordAppliedResult(result);
      if (pre_watches[pos]->active()) {
        batch_watches_.push_back({
            .candidate = &candidate,
            .watch = std::move(pre_watches[pos]),
            .victim = record,
        });
      }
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

    committer_.trackMoveAttempt(target.driver_pin, candidate.type());
    ++batch_moves;
    ++committed_moves_;
    ++tentative_moves_;
  }

  verifyDeferredFlipFlopLimits(batch_moves);
  return batch_moves;
}

void ParallelEvalPolicy::verifyDeferredFlipFlopLimits(int& batch_moves)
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
          || !SequentialTimingEstimator::swappedCellKeepsOutputLimits(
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

void ParallelEvalPolicy::noteTimingUpdate()
{
  work_.addTimingUpdate(resizer_.estimateParasitics()->pendingNetCount()
                        + std::exchange(deferred_pending_nets_, 0));
}

void ParallelEvalPolicy::updateTiming()
{
  noteTimingUpdate();
  resizer_.updateParasiticsAndTiming();
}

bool ParallelEvalPolicy::withinMaxUtilization() const
{
  // Only the -max_utilization area limit of repair_timing applies, as in
  // LEGACY; without it any area is legal.
  return !resizer_.overMaxArea();
}

bool ParallelEvalPolicy::postApplyWatchesLegal() const
{
  for (const PostApplyWatchRecord& record : batch_watches_) {
    if (record.watch->violated()) {
      return false;
    }
  }
  return true;
}

ParallelEvalPolicy::PostApplyWatchVerdict
ParallelEvalPolicy::evaluatePostApplyWatches() const
{
  PostApplyWatchVerdict verdict;
  for (const PostApplyWatchRecord& record : batch_watches_) {
    if (record.watch->violated()) {
      verdict.violated_moves.push_back(record.victim);
      if (record.candidate != nullptr) {
        verdict.violated_candidates.push_back(record.candidate);
      }
    }
  }
  return verdict;
}

void ParallelEvalPolicy::undoBatch(
    const std::vector<InstanceRecord>& speculative,
    const std::vector<InstanceRecord>* blamed)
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

  // The same targets would win again from this state, so skip them for a
  // few batches.
  const std::vector<InstanceRecord>& undone
      = blamed != nullptr ? *blamed : batch_instances_;
  for (sta::Instance* inst : keptInstances(db_network, undone)) {
    if (tabu_.recordUndo(inst, batch_index_)) {
      RepairSetupProfiler::event("undo_blocked_instances");
    }
  }

  batch_instances_.clear();
}

void ParallelEvalPolicy::restoreBatchCheckpoint()
{
  if (!batch_journal_open_) {
    return;
  }

  RepairSetupProfiler::event("checkpoints_restored");
  noteTimingUpdate();
  rollBackJournal();
}

void ParallelEvalPolicy::rollBackJournal()
{
  // restoreJournal() calls undoEcoAndUpdateTiming(), which recounts design
  // area when edits are undone.
  committer_.restoreJournal();
  batch_journal_open_ = false;
  batch_watches_.clear();
  committed_moves_ -= tentative_moves_;
  tentative_moves_ = 0;
}

void ParallelEvalPolicy::clearBatchTransientState()
{
  batch_candidates_.clear();
  batch_swaps_.clear();
  for (PostApplyWatchRecord& record : batch_watches_) {
    record.candidate = nullptr;
  }
}

bool ParallelEvalPolicy::canSalvageBatch() const
{
  return batch_journal_open_ && !batch_candidates_.empty();
}

bool ParallelEvalPolicy::salvageMissedBatch(
    std::vector<TargetEvaluation>& evaluations,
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

  const int orig_batch_moves = batch_moves;
  const std::vector<InstanceRecord> orig_batch_instances = batch_instances_;
  // The records in orig_batch_instances outlive the reverts and re-commits.
  std::unordered_map<const MoveCandidate*, const InstanceRecord*>
      candidate_records;
  candidate_records.reserve(batch_candidates_.size());
  for (size_t i = 0;
       i < batch_candidates_.size() && i < orig_batch_instances.size();
       ++i) {
    candidate_records.emplace(batch_candidates_[i], &orig_batch_instances[i]);
  }
  int current_moves = batch_moves;

  std::unordered_set<const MoveCandidate*> skip;
  std::vector<const InstanceRecord*> tabued_records;
  const sta::dbNetwork* db_network = resizer_.dbNetwork();
  const auto tabu_moves = [&](const std::vector<MoveCandidate*>& moves) {
    for (MoveCandidate* move : moves) {
      skip.insert(move);
      const auto it = candidate_records.find(move);
      if (it != candidate_records.end()) {
        tabued_records.push_back(it->second);
        // Resolve by name so deleted kUnbuffer/kDecompose victims are skipped
        // safely before rollback and restored cleanly after rollback.
        addRecordTabu(db_network, tabu_, *it->second, batch_index_);
      }
    }
  };
  const auto refresh_restored_tabu = [&] {
    // Unbuffer and decompose moves deleted their original/sink instances before
    // rollback; record their tabu entries once the journal restores them.
    for (const InstanceRecord* record : tabued_records) {
      addRecordTabu(db_network, tabu_, *record, batch_index_);
    }
  };
  // Rolls the batch back, restores tabu of instances the rollback recreated,
  // and re-commits what skip leaves in, never the kUnbuffer moves.
  const auto recommit = [&] {
    for (const MoveCandidate* move : batch_candidates_) {
      if (move->type() == MoveType::kUnbuffer) {
        skip.insert(move);
      }
    }
    noteTimingUpdate();
    rollBackJournal();
    refresh_restored_tabu();
    openBatchJournal();
    current_moves
        = commitBatch(evaluations, selection, &skip, plan.allow_swap_fallback);
  };
  const auto finish_failed = [&](const bool in_place_state) {
    if (in_place_state) {
      batch_moves = current_moves;
    } else {
      batch_moves = current_moves > 0 ? current_moves : orig_batch_moves;
      if (current_moves == 0) {
        batch_instances_ = orig_batch_instances;
      }
    }
    return false;
  };
  if (plan.tabu_reverts) {
    tabu_moves(plan.reverts);
  } else {
    skip.insert(plan.reverts.begin(), plan.reverts.end());
  }

  // Revert only the planned moves and keep the others.  Cell swaps go back to
  // their old cells in place; any other move rolls the batch back and
  // re-commits the rest while substituting swap fallbacks on skipped
  // decompose targets.  Spared moves that still miss get a second pass.
  bool in_place = true;
  std::vector<MoveCandidate*> blocked = plan.reverts;
  for (int pass = 0; pass < 2; ++pass) {
    if (in_place && revertInPlace(blocked, current_moves)) {
      RepairSetupProfiler::event("batch_salvage_in_place");
    } else {
      // The roll-back would also drop speculative batches kept in the same
      // journal; the caller keeps or rolls back all of them together.
      if (!plan.allow_rollback) {
        RepairSetupProfiler::event("batch_salvage_skipped_speculating");
        return finish_failed(in_place);
      }
      // Once the batch is rolled back, later passes re-commit as well.  The
      // restore updates timing, so it counts like an undo.
      in_place = false;
      recommit();
      if (current_moves == 0) {
        RepairSetupProfiler::event("batch_salvage_failed");
        return finish_failed(/*in_place_state=*/false);
      }
    }

    updateTiming();
    if (tryAcceptSalvagedBatch()) {
      batch_moves = current_moves;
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

  // If culprit reverts still missed on a batch containing remaining
  // restructuring decompositions, try one rollback substituting cell-swap
  // fallbacks for the restructuring decompositions (sparing 1-node remaps)
  // before abandoning it.
  if (plan.allow_rollback && plan.allow_swap_fallback
      && std::ranges::any_of(batch_candidates_, [&](const MoveCandidate* move) {
           return !skip.contains(move) && move->isRestructuring();
         })) {
    for (const MoveCandidate* move : batch_candidates_) {
      if (move->isRestructuring()) {
        skip.insert(move);
      }
    }
    in_place = false;
    recommit();
    if (current_moves > 0) {
      updateTiming();
      if (tryAcceptSalvagedBatch()) {
        batch_moves = current_moves;
        return true;
      }
    }
  }

  RepairSetupProfiler::event("batch_salvage_failed");
  return finish_failed(in_place);
}

bool ParallelEvalPolicy::revertInPlace(const std::vector<MoveCandidate*>& moves,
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

}  // namespace rsz
