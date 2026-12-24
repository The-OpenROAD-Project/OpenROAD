// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "SetupParallelEvalPolicy.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BatchSelector.hh"
#include "BottleneckAnalysis.hh"
#include "DecomposeMtGenerator.hh"
#include "DelayEstimator.hh"
#include "MoveCandidate.hh"
#include "MoveCommitter.hh"
#include "MoveGenerator.hh"
#include "OptimizationPolicy.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "ParallelEvalPolicy.hh"
#include "ParallelEvalState.hh"
#include "PathGroupFilter.hh"
#include "RebufferMtGenerator.hh"
#include "RepairSetupContext.hh"
#include "RepairSetupProfiler.hh"
#include "RepairTargetCollector.hh"
#include "SizeDownFanoutMtGenerator.hh"
#include "SizeUpMtGenerator.hh"
#include "SplitLoadMtGenerator.hh"
#include "SwapPinsMtGenerator.hh"
#include "UnbufferMtGenerator.hh"
#include "VtSwapMtGenerator.hh"
#include "decompose/DecomposeRegime.hh"
#include "est/EstimateParasitics.h"
#include "fmt/format.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/TimingArc.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

namespace {

// The PARALLEL_EVAL form of each setup move type.
std::unique_ptr<MoveGenerator> makeParallelEvalGenerator(
    const MoveType type,
    const GeneratorContext& context)
{
  switch (type) {
    case MoveType::kSizeUp:
      return std::make_unique<SizeUpMtGenerator>(context);
    case MoveType::kBuffer:
      return std::make_unique<RebufferMtGenerator>(context);
    case MoveType::kVtSwap:
      return std::make_unique<VtSwapMtGenerator>(context);
    case MoveType::kSwapPins:
      return std::make_unique<SwapPinsMtGenerator>(context);
    case MoveType::kSplitLoad:
      return std::make_unique<SplitLoadMtGenerator>(context);
    case MoveType::kSizeDownFanout:
      return std::make_unique<SizeDownFanoutMtGenerator>(context);
    case MoveType::kUnbuffer:
      return std::make_unique<UnbufferMtGenerator>(context);
    case MoveType::kDecompose:
      return std::make_unique<DecomposeMtGenerator>(context);
    case MoveType::kClone:
    case MoveType::kSizeUpMatch:
    case MoveType::kReroute:
    case MoveType::kBufferToInverters:
    case MoveType::kCount:
      break;
  }

  return nullptr;
}

// Keeps the shortest positive value seen so far in shortest.
void keepShortest(float& shortest, const float value)
{
  if (value > 0.0f && (shortest == 0.0f || value < shortest)) {
    shortest = value;
  }
}

constexpr int kWnsReservePct = 25;
constexpr float kLargeFepDecomposeBottleneckBoost = 1.5f;
constexpr float kSecondsPerPs = 1.0e-12f;

// The batch cap on restructuring decompose moves: batch_pct percent of a batch
// of batch_size moves, at most batch_cap; 0 for no cap.
int computeDecomposeBatchCap(const float batch_pct,
                             const int batch_cap,
                             const size_t batch_size)
{
  int cap = batch_cap;
  if (batch_pct > 0.0f) {
    const int pct_cap = std::max(
        1, static_cast<int>(std::ceil(batch_size * (batch_pct / 100.0f))));
    cap = batch_cap > 0 ? std::min(batch_cap, pct_cap) : pct_cap;
  }
  return cap;
}

// The highest-scoring legal cell swap of evaluation that skip leaves in, the
// first one on a tie; null when there is none.  The best candidate must allow a
// swap fallback; only swaps of the instance it replaces qualify.
MoveCandidate* bestCellSwapFallback(
    const TargetEvaluation& evaluation,
    const std::unordered_set<const MoveCandidate*>* skip,
    const sta::Network* network)
{
  const sta::Instance* live_orig
      = evaluation.bestCandidate().replacedInstance();
  if (live_orig == nullptr) {
    return nullptr;
  }
  std::unordered_set<const sta::Pin*> live_orig_pins;
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network->pinIterator(live_orig));
  while (pin_iter->hasNext()) {
    live_orig_pins.insert(pin_iter->next());
  }

  MoveCandidate* fallback = nullptr;
  float best_score = -std::numeric_limits<float>::infinity();
  for (size_t index = 0; index < evaluation.candidates.size(); ++index) {
    const Estimate& estimate = evaluation.estimates[index];
    MoveCandidate* candidate = evaluation.candidates[index].get();
    if (!estimate.legal
        || !MoveCommitter::isRevertibleCellMove(candidate->type())
        || (skip != nullptr && skip->contains(candidate))) {
      continue;
    }
    const sta::Instance* swap_inst = candidate->replacedInstance();
    const sta::Pin* swap_pin = candidate->target().driver_pin;
    if ((swap_inst != nullptr && swap_inst != live_orig)
        || !live_orig_pins.contains(swap_pin)) {
      continue;
    }
    if (fallback == nullptr || estimate.score > best_score) {
      fallback = candidate;
      best_score = estimate.score;
    }
  }
  return fallback;
}

}  // namespace

SetupParallelEvalPolicy::SetupParallelEvalPolicy(
    Resizer& resizer,
    MoveCommitter& committer,
    RepairSetupContext& setup_context,
    const OptimizerRunConfig& config)
    : ParallelEvalPolicy(
          resizer,
          committer,
          setup_context,
          config,
          OptimizationPolicyConfig::forParallelEval(config.effort)),
      stall_(policy_config_.parallel_eval),
      tail_(policy_config_.parallel_eval)
{
  is_experimental = true;
}

SetupParallelEvalPolicy::~SetupParallelEvalPolicy() = default;

bool SetupParallelEvalPolicy::start()
{
  OptimizationPolicy::start();
  target_collector_->setRecordCritPathLoadPins(policy_config_.fanin_side_loss);
  target_collector_->setCacheGroupWorstPaths(true);

  selectMoveSequence();
  buildMoveGenerators(move_sequence_, makeGeneratorContext());
  bottleneck_ = std::make_unique<BottleneckAnalysis>(sta_, max_);
  // The reserve follows the margin the targets are collected with.  The
  // selector copies its config, so the margin and decompose reserve go in
  // first.
  policy_config_.parallel_eval.selector.slack_margin
      = config_.setup_slack_margin;
  if (decompose_generator_ != nullptr) {
    policy_config_.parallel_eval.selector.wns_reserve_pct = kWnsReservePct;
  }
  batch_selector_
      = std::make_unique<BatchSelector>(policy_config_.parallel_eval.selector);
  resetRunState();

  // The worker threads also run the collector's endpoint scans.
  thread_pool_ = makeWorkerThreadPool();
  target_collector_->setScanThreadPool(thread_pool_.get());
  // Collect the endpoints before the first QoR sample, so the sample follows
  // the same required-time update as in LEGACY.
  target_collector_->init(config_.setup_slack_margin);

  // -repair_tns below 100% limits every batch to as many worst endpoints as
  // LEGACY would repair now, and at least one.
  max_end_repairs_ = std::numeric_limits<size_t>::max();
  if (config_.repair_tns_end_percent < 1.0) {
    max_end_repairs_ = static_cast<size_t>(
        std::max(static_cast<int>(target_collector_->getMaxEndpointCount()
                                  * config_.repair_tns_end_percent),
                 1));
  }

  saveInitialCheckpoint();
  configureAdaptiveRegimes();

  committer_.tracker().captureInitialSlackDistribution();
  committer_.tracker().captureOriginalEndpointSlack();
  // The generators set up their state for the phase's worker threads.
  startGeneratorPhase();
  if (shouldPrintProgress()) {
    progress_.printHeader(showStartpointMetrics());
  }

  // PARALLEL_EVAL is a pipeline entry in its own right, so it subsumes the
  // legacy preamble.  Marking it done keeps a later SetupLegacyBase phase
  // (e.g. a CAPTURE_VT_SWAP listed after it) from running the preamble for the
  // first time here, which would print the violation summary mid-table and,
  // when timing is already closed, short-circuit before the final report.
  setup_context_.legacy_preamble_done = true;
  return true;
}

void SetupParallelEvalPolicy::configureAdaptiveRegimes()
{
  // Without decompose moves the default regime from resetRunState() stays.
  if (decompose_generator_ == nullptr) {
    return;
  }

  initial_fep_ = target_collector_->getViolatingEndpoints().size();
  const bool is_routed = estimate_parasitics_->getParasiticsSrc()
                         == est::ParasiticsSrc::kGlobalRouting;

  regime_ = classifyDecomposeRegime(initial_fep_, reference_period_, is_routed);

  // Warmup leaves the first batches to buffering and cell swaps.
  // Iteration-capped runs (-max_iterations) stop without a WNS tail, unplaced
  // designs cannot plan Steiner buffer trees, and a run without buffer moves
  // has nothing to wait for.
  const bool has_placed_instances
      = std::ranges::any_of(resizer_.block()->getInsts(),
                            [](odb::dbInst* inst) { return inst->isPlaced(); });
  if (config_.max_iterations > 0 || !has_placed_instances
      || findGenerator(MoveType::kBuffer) == nullptr) {
    regime_.warmup_batches = 0;
  }

  decompose_generator_->setTimingModelConfig(regime_.timing_model);
}

void SetupParallelEvalPolicy::selectMoveSequence()
{
  // -sequence is the move set; without it the default runs.  The candidates
  // of a target compete on score, and the sequence order only breaks exact
  // ties; the move weights such as size_up_mt_score_scale scale the scores.
  // The default goes through the same filter, so -skip_vt_swap and a
  // single-VT library still remove VtSwapMt.  A library with dont_use VTs
  // keeps it: VtSwapMt can move the instances on a dont_use VT to the usable
  // VT.
  std::vector<MoveType> requested_sequence = config_.sequence;
  if (requested_sequence.empty()) {
    requested_sequence = {
        MoveType::kUnbuffer,
        MoveType::kVtSwap,
        MoveType::kSizeUp,
        MoveType::kBuffer,
        MoveType::kSplitLoad,
        MoveType::kDecompose,
    };
  }

  move_sequence_.clear();
  for (const MoveType type : requested_sequence) {
    if (!moveEnabled(type)) {
      continue;
    }

    // BufferToInverters has no gain estimate to rank it.  Clone, SizeUpMatch
    // and Reroute have no Mt form.
    if (type == MoveType::kBufferToInverters || type == MoveType::kClone
        || type == MoveType::kSizeUpMatch || type == MoveType::kReroute) {
      logger_->warn(utl::RSZ,
                    2028,
                    "PARALLEL_EVAL has no form of move '{}'; it is skipped.",
                    moveName(type));
      continue;
    }

    move_sequence_.push_back(type);
  }

  unbuffer_in_sequence_ = std::ranges::find(move_sequence_, MoveType::kUnbuffer)
                          != move_sequence_.end();
}

void SetupParallelEvalPolicy::resetRunState()
{
  resetBatchState();
  checkpoint_misses_ = 0;
  small_batch_retry_started_ = false;
  max_utilization_warned_ = false;
  rebuffer_targets_in_batch_ = 0;
  initial_fep_ = 0;
  regime_ = {};
  tail_.reset();
}

void SetupParallelEvalPolicy::saveInitialCheckpoint()
{
  const BatchQor qor = measureQor();
  checkpoint_wns_ = qor.wns;
  checkpoint_tns_ = qor.tns;
  best_checkpoint_wns_ = checkpoint_wns_;
  reference_period_ = referencePeriod(checkpoint_wns_);
  stall_.reset(checkpoint_tns_, reference_period_);
  if (RepairSetupProfiler::enabled()) {
    RepairSetupProfiler::current()->metadata(
        "graph_vertices", std::to_string(graph_->vertexCount()));
    RepairSetupProfiler::current()->metadata(
        "reference_period", fmt::format("{:.6e}", reference_period_));
  }
  debugPrint(logger_,
             utl::RSZ,
             "repair_setup",
             1,
             "PARALLEL_EVAL reference clock period {:.3e}",
             reference_period_);

  RepairSetupProfiler::qor(
      "checkpoint_initial", checkpoint_wns_, checkpoint_tns_);
}

float SetupParallelEvalPolicy::referencePeriod(
    const sta::Slack initial_wns) const
{
  // Every mode times the design, so the shortest clock of any mode sets the
  // scale.  A virtual clock times only IO constraints, whose budgets are often
  // rough, so it sets the scale only when no clock has source pins.
  float real_period = 0.0f;
  float virtual_period = 0.0f;
  for (const sta::Mode* mode : sta_->modes()) {
    for (const sta::Clock* clk : mode->sdc()->clocks()) {
      keepShortest(clk->isVirtual() ? virtual_period : real_period,
                   clk->period());
    }
  }
  if (real_period > 0.0f) {
    return real_period;
  }
  if (virtual_period > 0.0f) {
    return virtual_period;
  }

  // set_max_delay sets the scale only when no mode has a clock.
  float max_delay = 0.0f;
  for (const sta::Mode* mode : sta_->modes()) {
    for (const sta::ExceptionPath* exception : mode->sdc()->exceptions()) {
      if (exception->isPathDelay()
          && exception->minMax()->matches(sta::MinMax::max())) {
        keepShortest(max_delay, exception->delay());
      }
    }
  }
  if (max_delay > 0.0f) {
    return max_delay;
  }

  // Without clocks or max delays the initial WNS is the only time scale.
  return std::abs(sta::delayAsFloat(initial_wns));
}

void SetupParallelEvalPolicy::buildMoveGenerators(
    const std::vector<MoveType>& move_types,
    const GeneratorContext& context)
{
  move_generators_.clear();
  decompose_generator_ = nullptr;
  move_generators_.reserve(move_types.size());
  for (const MoveType type : move_types) {
    std::unique_ptr<MoveGenerator> generator
        = makeParallelEvalGenerator(type, context);
    if (generator != nullptr && generator->isSupported()) {
      if (type == MoveType::kDecompose) {
        decompose_generator_
            = static_cast<DecomposeMtGenerator*>(generator.get());
      }
      move_generators_.push_back(std::move(generator));
    }
  }
}

void SetupParallelEvalPolicy::iterate()
{
  if (converged_) {
    return;
  }

  const ProfileIteration iteration("batch_iter");
  beginBatch();
  if (finishIfNoSetupViolations() || finishAtMaxArea()) {
    return;
  }

  // Collect, weigh, evaluate: the pool comes back with its batch selected,
  // because the chunk loop needs the selection to know when to stop.
  const BatchScope scope = collectTargetEndpoints();
  analyzeBottlenecks(scope);
  // Design wide even under -path_group: the side pins of a missed batch may
  // lie on any group's paths.
  const sta::Slack pre_batch_wns = sta_->worstSlack(max_);
  BatchPool pool = evaluateTargets(scope);
  target_collector_->clearGroupWorstPaths();
  if (pool.targets.empty()) {
    finishWithoutTargets();
    return;
  }

  // Commit, judge, stop.  The scope guard clears non-owning candidate/swap
  // pointers into `pool` when iterate() returns.
  const BatchTransientScope transient_scope(*this);
  openBatchJournal();
  int batch_moves = commitBatch(pool.evaluations, pool.selection);
  if (batch_moves > 0) {
    updateTiming();
  }
  advanceBatchIndex();

  const sta::Slack best_wns_before = best_checkpoint_wns_;
  const bool batch_saved = judgeBatch(pool, pre_batch_wns, batch_moves);
  if (tail_.active()) {
    tail_.afterBatch(best_wns_before, best_checkpoint_wns_, batch_saved);
  }

  applyStopRules(batch_moves);
  printTrackerBatchSummary();
}

bool SetupParallelEvalPolicy::judgeBatch(BatchPool& pool,
                                         const sta::Slack pre_batch_wns,
                                         int& batch_moves)
{
  const BatchQor after = measureQor();
  RepairSetupProfiler::qor("batch_after", after.wns, after.tns);
  stall_.endBatch(batch_moves);
  const bool utilization_legal = withinMaxUtilization();
  const PostApplyWatchVerdict watch_verdict = evaluatePostApplyWatches();
  if (utilization_legal && watch_verdict.legal()
      && acceptsBatch(after.wns, after.tns)) {
    if (!sta::fuzzyLess(checkpoint_wns_, after.wns)) {
      RepairSetupProfiler::event("checkpoints_saved_wns_tolerance");
    }

    saveBatchCheckpoint(after.wns, after.tns);
    return true;
  }

  noteMissedBatch(utilization_legal);
  bool salvage_modified_batch = false;
  if (canSalvageBatch()) {
    SalvagePlan plan = planSalvage(pre_batch_wns, after.wns, watch_verdict);
    const size_t batch_size = batchCandidates().size();
    salvage_modified_batch
        = !plan.reverts.empty() && plan.reverts.size() < batch_size;
    if (salvageMissedBatch(
            pool.evaluations, pool.selection, std::move(plan), batch_moves)) {
      return true;
    }
  }

  std::vector<InstanceRecord> watch_violators
      = salvage_modified_batch ? evaluatePostApplyWatches().violated_moves
                               : watch_verdict.violated_moves;
  if (watch_violators.empty() && tentativeMoves() == 0) {
    watch_violators = watch_verdict.violated_moves;
  }
  settleMissedBatch(batch_moves, watch_violators);
  return false;
}

bool SetupParallelEvalPolicy::finishIfNoSetupViolations()
{
  // The verdict's slack decides.  Under -path_group a clean group ends the run
  // here; the empty target list would roll back the batch that cleaned it.
  const BatchQor qor = measureQor();
  if (sta::fuzzyLess(qor.wns, config_.setup_slack_margin)) {
    return false;
  }

  if (batchJournalOpen()) {
    if (postApplyWatchesLegal()) {
      saveBatchCheckpoint(qor.wns, qor.tns);
    } else {
      restoreBatchCheckpoint();
      return false;
    }
  }

  RepairSetupProfiler::stop("no_setup_violations");
  markRunComplete(true);
  return true;
}

bool SetupParallelEvalPolicy::finishAtMaxArea()
{
  // Like LEGACY, nothing runs at the -max_utilization area.  The verdict keeps
  // batches below the limit, so normally only a design that starts there stops
  // here.
  if (withinMaxUtilization()) {
    return false;
  }

  stopAtCheckpoint("max_area");
  return true;
}

void SetupParallelEvalPolicy::stopAtCheckpoint(const char* reason)
{
  // An open speculative run has not reached a checkpoint, so it is undone.
  RepairSetupProfiler::stop(reason);
  restoreBatchCheckpoint();
  if (tail_.active()) {
    RepairSetupProfiler::event("wns_tail_batches", tail_.batches());
    tail_.stop();
  }
  markRunComplete(false);
}

void SetupParallelEvalPolicy::finishWithoutTargets()
{
  RepairSetupProfiler::stop("no_targets");
  restoreBatchCheckpoint();
  markRunComplete(false);
}

void SetupParallelEvalPolicy::analyzeBottlenecks(const BatchScope& scope)
{
  const bool always_bottleneck = regime_.large_fep;
  // The weights apply only while the saved batches stall WNS, or continuously
  // on large violating cones; after a pause the next analysis starts fresh.
  if (!stall_.weightsPriority() && !always_bottleneck) {
    bottleneck_age_ = std::numeric_limits<int>::max();
    return;
  }

  // One analysis serves bottleneck_refresh_batches batches in the tail and
  // twice as many in the broad phase; the narrower tail gets a fresh one.
  const BatchPriorityConfig& priority = policy_config_.parallel_eval.priority;
  const int refresh_batches
      = priority.bottleneck_refresh_batches * (tail_.active() ? 1 : 2);
  const bool tail_changed = tail_.active() != bottleneck_in_tail_;
  if (bottleneck_age_ < std::numeric_limits<int>::max()) {
    ++bottleneck_age_;
  }
  if (!tail_changed && bottleneck_age_ < refresh_batches) {
    return;
  }
  bottleneck_age_ = 0;
  bottleneck_in_tail_ = tail_.active();

  const ProfileScope profile("bottleneck_analysis");
  const size_t endpoint_limit
      = std::min(static_cast<size_t>(priority.bottleneck_max_endpoints),
                 scope.target_endpoints);
  bottleneck_->analyze(target_collector_->getViolatingEndpoints(),
                       static_cast<float>(config_.setup_slack_margin),
                       static_cast<int>(endpoint_limit),
                       priority.bottleneck_max_startpoints);
  RepairSetupProfiler::event("bottleneck_analyses");
  RepairSetupProfiler::event("bottleneck_cone_vertices",
                             bottleneck_->coneSize());
}

ParallelEvalPolicy::BatchScope SetupParallelEvalPolicy::collectTargetEndpoints()
{
  rebuffer_targets_in_batch_ = 0;
  if (decompose_generator_ != nullptr) {
    decompose_generator_->setTailActive(tail_.active());
  }

  {
    const ProfileScope profile("init_per_iter");
    committer_.tracker().capturePrePhaseSlack();
    if (batchIndex() > 0) {
      prewarmStaForPrepareStage();
    }
  }

  size_t failing_endpoint_count = 0;
  const size_t target_endpoints = collectBatchEndpoints(failing_endpoint_count);
  const int batch_cap = adjustBatchCap(effectiveBatchCap(target_endpoints));
  stall_.beginBatch(batch_cap, failing_endpoint_count);
  RepairSetupProfiler::event("batch_fep_at_collect", failing_endpoint_count);
  RepairSetupProfiler::event("batch_effective_cap", batch_cap);

  return {.target_endpoints = target_endpoints, .batch_cap = batch_cap};
}

size_t SetupParallelEvalPolicy::collectBatchEndpoints(
    size_t& failing_endpoint_count)
{
  target_collector_->init(config_.setup_slack_margin);

  // The row shows the state this collection saw: after batchIndex()
  // batches.  As in LEGACY, -verbose prints every row; without it only the
  // first row and the final one appear.
  if (shouldPrintProgress() && (config_.verbose || batchIndex() == 0)) {
    progress_.printRow(
        fmt::format("{}{}",
                    batchIndex(),
                    phaseMarkerForIndex(setup_context_.phase_index)),
        *target_collector_,
        nullptr,
        showStartpointMetrics(),
        /*worst_by_startpoint=*/false);
  }
  failing_endpoint_count = target_collector_->getViolatingEndpoints().size();

  // -repair_tns and the WNS tail visit only the worst endpoints, so the batch
  // and the evaluation chunks are sized on that subset.
  size_t target_endpoints = std::min(failing_endpoint_count, max_end_repairs_);
  if (tail_.active()) {
    target_endpoints
        = std::min(target_endpoints, static_cast<size_t>(tail_.endpoints()));
  }
  return target_endpoints;
}

std::vector<Target> SetupParallelEvalPolicy::collectTargets(
    const size_t begin_endpoint,
    const size_t end_endpoint,
    std::unordered_set<sta::Pin*>& visited_pins) const
{
  std::vector<Target> targets
      = target_collector_->collectCritPathDriverPinTargets(
          [this](sta::Pin* pin) {
            return resizer_.isEditableLogicStdCell(network_->instance(pin));
          },
          begin_endpoint,
          end_endpoint,
          visited_pins);
  for (Target& target : targets) {
    target.fanout = targetFanout(target);
  }

  RepairSetupProfiler::event("targets_collected", targets.size());
  return targets;
}

void SetupParallelEvalPolicy::onChunksEvaluated(BatchPool& pool,
                                                const BatchScope& scope,
                                                const size_t next_endpoint)
{
  // Prepare capture-cell targets for the scanned endpoints so they compete by
  // priority score alongside path-driver moves.
  if (shouldEvaluateCaptureCells()) {
    std::vector<Target> capture_targets
        = collectCaptureCellTargets(next_endpoint);
    if (!capture_targets.empty()) {
      evaluateChunk(pool, std::move(capture_targets));
      selectBatch(pool, scope.batch_cap);
    }
  }
}

std::vector<Target> SetupParallelEvalPolicy::collectCaptureCellTargets(
    const size_t end_endpoint) const
{
  // Only VtSwapMt takes these targets, and it reads no fanout.
  std::vector<Target> targets = target_collector_->collectCaptureCellTargets(
      [this](sta::Instance* inst) {
        return resizer_.isEditableLogicStdCell(inst);
      },
      end_endpoint);

  RepairSetupProfiler::event("capture_cell_targets_collected", targets.size());
  return targets;
}

bool SetupParallelEvalPolicy::shouldEvaluateCaptureCells() const
{
  // A capturing flip-flop sets its endpoint's required time, which only a
  // move that takes capture-cell targets changes.  Always prepare capture
  // cells when a generator is available so they compete by priority score
  // alongside path-driver moves rather than waiting for WNS stall.
  return hasGeneratorFor(kCaptureCellView);
}

bool SetupParallelEvalPolicy::generatorAllowed(
    const MoveGenerator& generator) const
{
  switch (generator.type()) {
    case MoveType::kBuffer: {
      // Targets come worst slack first, so the budget keeps the trees that
      // matter.
      const int max_targets = policy_config_.parallel_eval.rebuffer_max_targets;
      if (rebuffer_targets_in_batch_ >= max_targets) {
        RepairSetupProfiler::event("skip_rebuffer_target_budget");
        return false;
      }
      return true;
    }
    case MoveType::kUnbuffer:
      // The tail's own removal generator runs only in single-move batches; a
      // requested unbuffer move runs in every batch.
      if (!unbuffer_in_sequence_ && !tail_.unbufferAllowed()) {
        RepairSetupProfiler::event("skip_unbuffer_batch");
        return false;
      }
      return true;
    case MoveType::kClone:
    case MoveType::kSizeUp:
    case MoveType::kSizeUpMatch:
    case MoveType::kSizeDownFanout:
    case MoveType::kSwapPins:
    case MoveType::kVtSwap:
    case MoveType::kSplitLoad:
    case MoveType::kReroute:
    case MoveType::kBufferToInverters:
    case MoveType::kCount:
      return true;
    case MoveType::kDecompose:
      // Let initial batches repair gross fanout and slew violations via
      // buffering and cell swaps before logic decomposition competes.
      return tail_.active() || batchIndex() >= regime_.warmup_batches;
  }
  logger_->critical(utl::RSZ, 2030, "unhandled MoveType in generatorAllowed");
}

void SetupParallelEvalPolicy::onGeneratorPlanned(const MoveGenerator& generator)
{
  if (generator.type() == MoveType::kBuffer) {
    ++rebuffer_targets_in_batch_;
  }
}

float SetupParallelEvalPolicy::preferCellSwapMarginSec() const
{
  if (tail_.active()) {
    return 0.0f;
  }
  const float time_scale = decompose_generator_ != nullptr
                               ? decompose_generator_->timeScale()
                               : 1.0f;
  return regime_.prefer_swap_ps * kSecondsPerPs * time_scale;
}

std::vector<BatchCandidate> SetupParallelEvalPolicy::makeBatchCandidates(
    const std::vector<TargetEvaluation>& evaluations) const
{
  // A stalled batch (or large violating cone) ranks targets by their share of
  // the violating cone.
  const bool large_fep = regime_.large_fep;
  const bool weighted = stall_.weightsPriority() || large_fep;

  std::vector<BatchCandidate> candidates;
  candidates.reserve(evaluations.size());
  for (size_t index = 0; index < evaluations.size(); ++index) {
    const TargetEvaluation& evaluation = evaluations[index];
    if (!evaluation.hasBestCandidate()) {
      continue;
    }

    const MoveCandidate& best = evaluation.bestCandidate();
    const float local_score = evaluation.best_estimate.score;
    sta::Vertex* repair_vertex = best.target().repairVertex(resizer_);
    float priority_score = weighted ? bottleneck_->bottleneckPriorityScore(
                                          local_score,
                                          repair_vertex,
                                          policy_config_.parallel_eval.priority)
                                    : local_score;
    // A large-FEP run also boosts decompositions on bottleneck nodes.
    if (large_fep && best.type() == MoveType::kDecompose
        && bottleneck_->coneSize() > 0) {
      const float b_mult = bottleneck_->bottleneckPriorityScore(
          1.0f, repair_vertex, policy_config_.parallel_eval.priority);
      priority_score *= (1.0f
                         + kLargeFepDecomposeBottleneckBoost
                               * std::max(0.0f, b_mult - 1.0f));
    }
    candidates.push_back({
        .evaluation_index = index,
        .local_score = local_score,
        .priority_score = priority_score,
        .endpoint_slack = sta::delayAsFloat(best.target().slack),
        .is_capture_cell = best.target().canBeCaptureCell(),
        .impact = best.impact(),
    });
  }

  return candidates;
}

std::vector<MoveCandidate*> SetupParallelEvalPolicy::selectCommittedBatchMoves(
    const std::vector<TargetEvaluation>& evaluations,
    const BatchSelection& selection,
    const std::unordered_set<const MoveCandidate*>* skip,
    const bool allow_swap_fallback) const
{
  const size_t batch_size = selection.evaluation_indices.size();
  const int eff_dec_cap = computeDecomposeBatchCap(
      regime_.batch_pct, regime_.batch_cap, batch_size);
  const auto is_skipped = [skip](const MoveCandidate* candidate) {
    return skip != nullptr && skip->contains(candidate);
  };

  // Reserve decomposition slots for the worst-slack targets first.  Compute
  // the cap over the full selection (ignoring skip) so salvage never promotes
  // previously capped decompositions into newly vacated slots.
  std::vector<bool> dec_cap_allowed(batch_size, true);
  if (eff_dec_cap > 0) {
    std::vector<size_t> dec_positions;
    dec_positions.reserve(batch_size);
    for (size_t pos = 0; pos < batch_size; ++pos) {
      const MoveCandidate& cand
          = evaluations[selection.evaluation_indices[pos]].bestCandidate();
      if (cand.isRestructuring()) {
        dec_positions.push_back(pos);
      }
    }
    if (std::cmp_greater(dec_positions.size(), eff_dec_cap)) {
      std::ranges::sort(dec_positions, [&](const size_t a, const size_t b) {
        const MoveCandidate& ca
            = evaluations[selection.evaluation_indices[a]].bestCandidate();
        const MoveCandidate& cb
            = evaluations[selection.evaluation_indices[b]].bestCandidate();
        const float sa = sta::delayAsFloat(ca.target().slack);
        const float sb = sta::delayAsFloat(cb.target().slack);
        return (sa != sb) ? (sa < sb) : (a < b);
      });
      for (size_t k = static_cast<size_t>(eff_dec_cap);
           k < dec_positions.size();
           ++k) {
        dec_cap_allowed[dec_positions[k]] = false;
      }
    }
  }

  // A capped decompose uses its initial best cell swap.  During culprit
  // salvage, a skipped committed decompose falls back to its best unskipped
  // cell swap unless swap fallback is disabled (e.g. bank_split); any other
  // skipped move leaves the batch.
  std::vector<MoveCandidate*> chosen(batch_size, nullptr);
  for (size_t pos = 0; pos < batch_size; ++pos) {
    const TargetEvaluation& evaluation
        = evaluations[selection.evaluation_indices[pos]];
    MoveCandidate* cand = &evaluation.bestCandidate();
    if (!dec_cap_allowed[pos]) {
      cand = bestCellSwapFallback(evaluation, nullptr, network_);
    }
    if (cand == nullptr || is_skipped(cand)) {
      if (allow_swap_fallback && cand != nullptr
          && cand->allowsSwapFallback()) {
        cand = bestCellSwapFallback(evaluation, skip, network_);
      } else {
        cand = nullptr;
      }
    }
    chosen[pos] = cand;
  }
  return chosen;
}

void SetupParallelEvalPolicy::selectBatch(BatchPool& pool, const int batch_cap)
{
  const ProfileScope profile("batch_selection");
  pool.candidates = makeBatchCandidates(pool.evaluations);
  pool.selection = batch_selector_->select(
      pool.candidates, batch_cap, stall_.wnsStalled());
}

bool SetupParallelEvalPolicy::tryAcceptSalvagedBatch()
{
  const BatchQor after = measureQor();
  RepairSetupProfiler::qor("batch_salvaged_after", after.wns, after.tns);
  if (withinMaxUtilization() && postApplyWatchesLegal()
      && acceptsBatch(after.wns, after.tns)) {
    RepairSetupProfiler::event("batches_salvaged");
    saveBatchCheckpoint(after.wns, after.tns);
    return true;
  }
  return false;
}

SetupParallelEvalPolicy::BatchQor SetupParallelEvalPolicy::measureQor() const
{
  const ProfileScope profile("qor_collection");
  sta::Slack wns = 0.0;
  sta::Vertex* worst_vertex = nullptr;
  sta::Slack tns = 0.0;
  target_collector_->worstAndTotalNegativeSlack(wns, worst_vertex, tns);
  return {.wns = wns, .tns = tns};
}

bool SetupParallelEvalPolicy::batchImprovesCheckpoint(
    const sta::Slack checkpoint_wns,
    const sta::Slack checkpoint_tns,
    const sta::Slack current_wns,
    const sta::Slack current_tns,
    const sta::Slack best_wns,
    const sta::Slack wns_tolerance)
{
  if (sta::fuzzyLess(checkpoint_wns, current_wns)) {
    return true;
  }

  // TNS progress counts while WNS stays in the tolerated band below the best
  // checkpoint, so tiny WNS jitter cannot discard whole batches.
  const bool wns_within_band
      = sta::fuzzyEqual(checkpoint_wns, current_wns)
        || sta::fuzzyGreaterEqual(current_wns, best_wns - wns_tolerance);
  return wns_within_band && sta::fuzzyLess(checkpoint_tns, current_tns);
}

bool SetupParallelEvalPolicy::acceptsBatch(const sta::Slack wns_after,
                                           const sta::Slack tns_after) const
{
  if (!batchImprovesCheckpoint(checkpoint_wns_,
                               checkpoint_tns_,
                               wns_after,
                               tns_after,
                               best_checkpoint_wns_,
                               checkpointWnsTolerance())) {
    return false;
  }

  // For a batch of bank swaps in the WNS tail or under -repair_tns 0, the
  // measured setup WNS takes precedence over per-bit TNS losses.  planSalvage()
  // splits a mixed batch, and the exemption stays off while a speculative run
  // keeps earlier missed batches in the same journal, so other moves never pass
  // on a bank swap's exemption.
  if (bankSwapsExemptFromTns(wns_after) && allMovesAreBankSwaps()) {
    return true;
  }

  // The tail also takes estimator-rejected moves, so a WNS gain may cost
  // only a bounded multiple of itself in TNS.
  if (tail_.active()) {
    const float wns_gain = std::max(
        0.0f,
        sta::delayAsFloat(wns_after) - sta::delayAsFloat(checkpoint_wns_));
    if (sta::fuzzyLess(
            tns_after,
            checkpoint_tns_
                - wns_gain * policy_config_.parallel_eval.wns_tail_tns_ratio)) {
      RepairSetupProfiler::event("wns_tail_reject_tns");
      return false;
    }
  }

  return true;
}

bool SetupParallelEvalPolicy::improvesCheckpointWns(
    const sta::Slack wns_after) const
{
  return sta::fuzzyLess(checkpoint_wns_, wns_after);
}

bool SetupParallelEvalPolicy::worstPathFocus() const
{
  return tail_.active() || config_.repair_tns_end_percent == 0.0;
}

bool SetupParallelEvalPolicy::bankSwapsExemptFromTns(
    const sta::Slack wns_after) const
{
  return worstPathFocus() && !tail_.speculating()
         && improvesCheckpointWns(wns_after);
}

bool SetupParallelEvalPolicy::allMovesAreBankSwaps() const
{
  return !batchCandidates().empty()
         && std::ranges::all_of(batchCandidates(), &MoveCandidate::isBankSwap);
}

sta::Slack SetupParallelEvalPolicy::checkpointWnsTolerance() const
{
  // The tail and WNS-only runs work on the worst path, allowing no WNS drift.
  if (worstPathFocus()) {
    return 0.0f;
  }
  return reference_period_
         * policy_config_.parallel_eval.checkpoint_wns_tolerance_period_pct
         / 100.0f;
}

void SetupParallelEvalPolicy::noteMissedBatch(const bool utilization_legal)
{
  // The batch spent its moves without progress, so they count against the
  // stall budget.  A later salvage resets the budget only if it progresses.
  ++checkpoint_misses_;
  stall_.onMissed();
  RepairSetupProfiler::event("checkpoint_misses");
  if (!utilization_legal) {
    RepairSetupProfiler::event("checkpoint_reject_utilization");
    // Without a warning the user sees no sign of the limit: the undone
    // batches leave the design below it.
    if (!max_utilization_warned_) {
      max_utilization_warned_ = true;
      const double core_area = resizer_.coreArea();
      logger_->warn(utl::RSZ,
                    2033,
                    "PARALLEL_EVAL reached the -max_utilization limit of "
                    "{:.2f}%: batch {} would grow the design area to {:.1f} "
                    "um^2, over the {:.1f} um^2 limit. Batches over the "
                    "limit are undone.",
                    100.0 * resizer_.maxArea() / core_area,
                    batchIndex(),
                    progress_.designArea() * 1e12,
                    resizer_.maxArea() * 1e12);
    }
  }
}

void SetupParallelEvalPolicy::settleMissedBatch(
    const int batch_moves,
    const std::vector<InstanceRecord>& watch_violators)
{
  // A batch over the utilization limit, empty after a failed salvage rollback,
  // or failing a post-apply watch is never built on.
  if (tail_.active() && batch_moves > 0 && tentativeMoves() > 0
      && withinMaxUtilization() && watch_violators.empty()
      && tail_.maySpeculate()) {
    // Keep the missed batch and let the next batches build on it, like the
    // serial loop's non-improving passes.  A later save keeps the whole run; a
    // spent budget rolls it all back.
    tail_.keepSpeculative(batchInstances());
    RepairSetupProfiler::event(
        "wns_tail_speculate",
        {
            .metric = "wns_tail_speculative_batches",
            .detail = std::to_string(tail_.speculativeBatches()),
            .trace = true,
        });
  } else {
    undoMissedBatch(watch_violators);
  }
}

void SetupParallelEvalPolicy::undoMissedBatch(
    const std::vector<InstanceRecord>& watch_violators)
{
  std::vector<InstanceRecord> speculative;
  if (tail_.speculating()) {
    // Every batch of the failed run goes on the tabu list, or the first one
    // would be picked again at once.  Only the last batch counts toward the
    // undo limit.
    RepairSetupProfiler::event("wns_tail_speculation_failed");
    speculative = tail_.endSpeculation();
  }

  // When salvage cannot rescue the batch, only the moves whose post-apply
  // watches failed are blamed; the other moves may return in later batches
  // after the whole batch is rolled back.
  undoBatch(speculative, watch_violators.empty() ? nullptr : &watch_violators);
}

void SetupParallelEvalPolicy::startSmallBatchRetry()
{
  RepairSetupProfiler::event(
      "retry", {.metric = "retries", .detail = "small_batch", .trace = true});
  small_batch_retry_started_ = true;
  checkpoint_misses_ = 0;

  // The missed batches spent the stall budget at the full cap, and the small
  // budget of the retry would end it after one batch.  The retry also tries
  // again the targets that the undone batches left on the tabu list.
  stall_.reset(checkpoint_tns_, reference_period_);
  clearTemporaryTabu();

  // The retry keeps the conflict rules but drops the score floor and the
  // worst-path reserve so the small batch fills with the best targets.
  BatchSelectorConfig selector = policy_config_.parallel_eval.selector;
  selector.min_score_ratio = 0.0f;
  selector.wns_reserve_pct = 0;
  batch_selector_ = std::make_unique<BatchSelector>(selector);
}

int SetupParallelEvalPolicy::effectiveBatchCap(
    const size_t failing_endpoint_count) const
{
  if (tail_.active()) {
    return tail_.batchCap();
  }

  // The low-progress retry keeps its small fixed batches.
  if (small_batch_retry_started_) {
    return policy_config_.parallel_eval.retry_batch_cap;
  }

  return adaptiveBatchSize(failing_endpoint_count,
                           policy_config_.parallel_eval.min_batch_cap,
                           policy_config_.parallel_eval.max_batch_cap);
}

void SetupParallelEvalPolicy::saveBatchCheckpoint(const sta::Slack wns,
                                                  const sta::Slack tns)
{
  RepairSetupProfiler::event("checkpoints_saved");
  RepairSetupProfiler::qor("checkpoint_saved", wns, tns);
  if (tail_.speculating()) {
    RepairSetupProfiler::event("wns_tail_speculation_paid");
    RepairSetupProfiler::event("wns_tail_speculation_paid_batches",
                               tail_.speculativeBatches());
    tail_.endSpeculation();
  }

  commitBatchJournal();

  stall_.onSaved(
      checkpoint_tns_, best_checkpoint_wns_, wns, tns, workSeconds());
  checkpoint_wns_ = wns;
  checkpoint_tns_ = tns;
  best_checkpoint_wns_ = std::max(best_checkpoint_wns_, wns);
  checkpoint_misses_ = 0;
}

ParallelEvalPolicy::SalvagePlan SetupParallelEvalPolicy::planSalvage(
    const sta::Slack pre_batch_wns,
    const sta::Slack wns_after,
    const PostApplyWatchVerdict& watch_verdict)
{
  // Only a batch of bank swaps may trade TNS for its measured WNS gain (see
  // acceptsBatch()).  A mixed batch that gained WNS in the tail and still
  // missed keeps its bank swaps alone, unless a speculative run turns the
  // exemption off.
  SalvagePlan plan;
  plan.allow_rollback = !tail_.speculating();
  const bool bank_split
      = bankSwapsExemptFromTns(wns_after)
        && std::ranges::any_of(batchCandidates(), &MoveCandidate::isBankSwap);
  if (bank_split) {
    plan.tabu_reverts = false;
    plan.allow_swap_fallback = false;
    plan.revert_event = "batch_salvage_bank_split";
    std::ranges::remove_copy_if(batchCandidates(),
                                std::back_inserter(plan.reverts),
                                &MoveCandidate::isBankSwap);
  } else {
    plan.reverts
        = findBatchCulprits(pre_batch_wns, watch_verdict, plan.second_pass);
  }
  return plan;
}

std::vector<MoveCandidate*> SetupParallelEvalPolicy::findBatchCulprits(
    const sta::Slack pre_batch_wns,
    const PostApplyWatchVerdict& watch_verdict,
    std::vector<MoveCandidate*>& spared)
{
  const ProfileScope profile("qor_collection");
  std::vector<MoveCandidate*> culprits;
  std::vector<MoveCandidate*> victims;
  sta::Graph* graph = sta_->graph();

  // A target carries the slack its endpoint was collected with, the group's
  // under -path_group, so the endpoint is read the same way.  One group query
  // covers the batch; a query per endpoint would test every path against the
  // group_path exception again.
  const PathGroupFilter path_group(&resizer_);
  std::unordered_map<const sta::Pin*, sta::Slack> group_slacks;
  if (path_group.enabled()) {
    sta::Slack slack_max = -sta::INF;
    for (const MoveCandidate* candidate : batchCandidates()) {
      slack_max = std::max(slack_max, candidate->target().slack);
    }
    const PathGroupFilter::GroupSlacks slacks = path_group.groupEndpointSlacks(
        max_,
        slack_max,
        /*max_endpoints=*/0,
        thread_pool_.get(),
        RepairTargetCollector::kMinParallelScanEndpoints);
    group_slacks.insert(slacks.begin(), slacks.end());
  }
  const auto endpoint_slack = [&](const sta::Pin* pin, sta::Vertex* vertex) {
    if (!path_group.enabled()) {
      return sta_->slack(vertex, max_);
    }
    // A missing endpoint is above every target slack, so it got no worse.
    return group_slacks.contains(pin) ? group_slacks.at(pin)
                                      : sta::Slack(sta::INF);
  };

  const std::unordered_set<const MoveCandidate*> watch_culprits(
      watch_verdict.violated_candidates.begin(),
      watch_verdict.violated_candidates.end());

  for (MoveCandidate* candidate : batchCandidates()) {
    bool culprit = watch_culprits.contains(candidate);
    bool victim = false;

    // The move's own endpoint must not end up worse than before the batch.
    const sta::Pin* endpoint = candidate->target().endpointPin(resizer_);
    sta::Vertex* endpoint_vertex
        = endpoint != nullptr ? graph->pinLoadVertex(endpoint) : nullptr;
    const sta::Slack floor
        = candidate->isBankSwap() ? pre_batch_wns : candidate->target().slack;
    if (!culprit && endpoint_vertex != nullptr
        && sta::fuzzyLess(endpoint_slack(endpoint, endpoint_vertex), floor)) {
      culprit = true;

      // Many moves share an endpoint, so one bad estimate marks every move on
      // that path.  A swap whose own stages did not slow down lost its slack to
      // another move, so it stays in the batch.
      const std::optional<float> self_delta = selfStageDelayDelta(*candidate);
      if (self_delta.has_value() && *self_delta <= 0.0f) {
        victim = true;
        culprit = false;
      }
    }

    // A guarded side pin below the pre-batch WNS created a new worst path.
    if (!culprit) {
      culprit = std::ranges::any_of(
          candidate->guardedSidePins(), [&](const sta::Pin* pin) {
            sta::Vertex* vertex = graph->pinLoadVertex(pin);
            return vertex != nullptr
                   && sta::fuzzyLess(sta_->slack(vertex, max_), pre_batch_wns);
          });
    }

    // A move is one or the other: a spared swap that also sank a side pin is
    // a culprit, so the two lists never revert the same move twice.
    if (culprit) {
      culprits.push_back(candidate);
    } else if (victim) {
      victims.push_back(candidate);
    }
  }

  if (!victims.empty()) {
    RepairSetupProfiler::event("batch_victims_spared", victims.size());
    if (culprits.empty()) {
      // No move slowed its own stages, so the endpoint rule is all there is.
      RepairSetupProfiler::event("batch_culprits_endpoint_fallback");
      return victims;
    }

    spared = std::move(victims);
  }

  return culprits;
}

std::optional<float> SetupParallelEvalPolicy::selfStageDelayDelta(
    const MoveCandidate& candidate) const
{
  if (const std::optional<float> custom = candidate.postCommitStageDelta();
      custom.has_value()) {
    return custom;
  }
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

  // Only a visible fraction of the stage delay counts as a slowdown.
  return delta
         - policy_config_.parallel_eval.culprit_delay_ratio
               * std::abs(baseline);
}

std::optional<float> SetupParallelEvalPolicy::graphStageDelay(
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

void SetupParallelEvalPolicy::resetRetryState()
{
  resetTabu();
  checkpoint_misses_ = 0;
}

bool SetupParallelEvalPolicy::batchStalled(const char*& reason) const
{
  if (stall_.windowStalled()) {
    reason = "stalled_window";
    return true;
  }

  const StallMonitor::Stall stall = stall_.stall();
  if (stall != StallMonitor::Stall::kNone) {
    reason = stall == StallMonitor::Stall::kMoves ? "stalled_moves"
                                                  : "stalled_batches";
    return true;
  }
  return false;
}

void SetupParallelEvalPolicy::applyStopRules(const int batch_moves)
{
  if (finishIfNoSetupViolations()) {
    return;
  }

  // -max_iterations ends the run: it starts no WNS tail and stops a running
  // one.
  if (config_.max_iterations > 0 && batchIndex() >= config_.max_iterations) {
    stopAtCheckpoint("max_iterations");
    return;
  }

  if (tail_.active()) {
    applyTailStopRules(batch_moves);
    return;
  }

  // The journal is closed here: the verdict saved or undid the batch.
  if (batch_moves == 0) {
    if (regime_.warmup_batches > 0 && batchIndex() <= regime_.warmup_batches) {
      regime_.warmup_batches = 0;
      checkpoint_misses_ = 0;
      return;
    }
    startTailOrFinish("no_committed_moves");
    return;
  }

  const char* stall_reason = nullptr;
  if (batchStalled(stall_reason)) {
    startTailOrFinish(stall_reason);
    return;
  }

  if (checkpoint_misses_
      >= policy_config_.parallel_eval.max_checkpoint_misses) {
    startTailOrFinish("max_checkpoint_misses");
  }
}

void SetupParallelEvalPolicy::startTailOrFinish(const char* reason)
{
  // Whichever rule ends the batches, a run that has kept no move retries once
  // with small batches first.  Full batches spend the stall budget before
  // they reach the miss limit, so the miss rule alone would never retry.
  if (!small_batch_retry_started_ && committedMoves() == 0) {
    startSmallBatchRetry();
    return;
  }

  if (startWnsTail(reason)) {
    return;
  }

  RepairSetupProfiler::stop(reason);
  markRunComplete(false);
}

bool SetupParallelEvalPolicy::startWnsTail(const char* reason)
{
  if (!tail_.start(workSeconds(), reference_period_)) {
    return false;
  }
  // Large-FEP regimes give the tail more work budget; the default scale is 1.
  tail_.scaleWorkBudget(regime_.tail_work_scale);

  if (RepairSetupProfiler::enabled()) {
    RepairSetupProfiler::current()->metadata(
        "wns_tail_work_start", fmt::format("{:.3f}", tail_.workStart()));
    RepairSetupProfiler::current()->metadata(
        "wns_tail_budget_work", fmt::format("{:.3f}", tail_.workBudget()));
  }

  checkpoint_misses_ = 0;

  // The stalled main loop left the worst path's instances on the tabu list;
  // the tail exists to work on exactly those.
  clearTemporaryTabu();
  addTailGenerators();

  RepairSetupProfiler::event(
      "wns_tail_begin",
      {.metric = "wns_tail_starts", .detail = reason, .trace = true});
  RepairSetupProfiler::qor("wns_tail_begin", checkpoint_wns_, checkpoint_tns_);
  debugPrint(logger_,
             utl::RSZ,
             "repair_setup",
             1,
             "PARALLEL_EVAL WNS tail after {} at batch {} (WNS {:.3e})",
             reason,
             batchIndex(),
             sta::delayAsFloat(checkpoint_wns_));

  return true;
}

void SetupParallelEvalPolicy::addTailGenerators()
{
  // Pin swaps, buffer removal and size down join the tail when the default
  // sequence left them out.  Buffer removal runs only in single-move batches.
  for (const MoveType type :
       {MoveType::kSwapPins, MoveType::kUnbuffer, MoveType::kSizeDownFanout}) {
    if (tailMayAddMove(type)) {
      move_generators_.push_back(
          makeParallelEvalGenerator(type, makeGeneratorContext()));
      move_generators_.back()->startPhase(thread_pool_->threadCount());
      RepairSetupProfiler::event("wns_tail_generator", 1, moveName(type));
    }
  }
}

bool SetupParallelEvalPolicy::moveEnabled(const MoveType type) const
{
  switch (type) {
    case MoveType::kVtSwap:
      return !config_.skip_vt_swap && resizer_.vtCategoryCountWithDontUse() > 1;
    case MoveType::kSizeUp:
    case MoveType::kSizeUpMatch:
    case MoveType::kReroute:
      return true;
    case MoveType::kBuffer:
      return !config_.skip_buffering;
    case MoveType::kSwapPins:
      return !config_.skip_pin_swap;
    // The topology moves follow the same skip options as the serial
    // sequence.
    case MoveType::kClone:
      return !config_.skip_gate_cloning;
    case MoveType::kSplitLoad:
      return !config_.skip_buffering;
    case MoveType::kUnbuffer:
      return !config_.skip_buffer_removal;
    case MoveType::kSizeDownFanout:
      return !config_.skip_size_down_fanout;
    case MoveType::kBufferToInverters:
      return !config_.skip_buffer_to_inverters;
    case MoveType::kDecompose:
      return true;
    // parseMoveSequence() never yields kCount.
    case MoveType::kCount:
      break;
  }

  return false;
}

bool SetupParallelEvalPolicy::tailMayAddMove(const MoveType type) const
{
  // An explicit -sequence is the complete move set of the run, and the
  // -skip_* options apply to the tail as they do to the batches.
  return config_.sequence.empty() && moveEnabled(type)
         && findGenerator(type) == nullptr;
}

void SetupParallelEvalPolicy::applyTailStopRules(const int batch_moves)
{
  const char* reason = nullptr;
  switch (tail_.nextStep(batch_moves, workSeconds(), reason)) {
    case WnsTail::Step::kContinue:
      return;
    case WnsTail::Step::kSpeculate:
      // The stalled greedy stage undid its last batch, so the journal is
      // closed.
      tail_.beginSpeculativeStage();
      clearTemporaryTabu();
      RepairSetupProfiler::event(
          "wns_tail_speculative_stage",
          {
              .metric = "wns_tail_speculative_stages",
              .detail = std::to_string(tail_.endpoints()),
              .trace = true,
          });
      return;
    case WnsTail::Step::kWiden:
      // The restore also drops an open speculative run.
      restoreBatchCheckpoint();
      tail_.widen();
      clearTemporaryTabu();
      RepairSetupProfiler::event(
          "wns_tail_grow",
          {.detail = std::to_string(tail_.endpoints()), .trace = true});
      return;
    case WnsTail::Step::kStop:
      break;
  }

  RepairSetupProfiler::event("wns_tail_batches", tail_.batches());
  RepairSetupProfiler::stop(reason);
  restoreBatchCheckpoint();
  tail_.stop();
  markRunComplete(false);
}

void SetupParallelEvalPolicy::printTrackerBatchSummary() const
{
  if (!batchJournalOpen()) {
    committer_.printTrackerPhaseSummary("PARALLEL_EVAL Batch Summary",
                                        "PARALLEL_EVAL Batch Endpoint Profiler",
                                        true);
  }
}

void SetupParallelEvalPolicy::finish()
{
  target_collector_->setCacheGroupWorstPaths(false);
  // Only this policy reads the crit-path load pins of every endpoint.
  target_collector_->setRecordCritPathLoadPins(false);
  // The worker threads and the generators' state for them end with the phase.
  target_collector_->setScanThreadPool(nullptr);
  finishBatchWorkers();

  if (RepairSetupProfiler::enabled()) {
    // The work the run spent, for checking the meter against the wall clock.
    RepairSetupProfiler::current()->metadata(
        "work_seconds", fmt::format("{:.3f}", workSeconds()));
  }
}

}  // namespace rsz
