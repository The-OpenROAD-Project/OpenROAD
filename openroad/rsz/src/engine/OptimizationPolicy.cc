// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "engine/OptimizationPolicy.hh"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "Rebuffer.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "engine/MoveCommitter.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/TargetCollector.hh"
#include "engine/profile/RepairSetupProfiler.hh"
#include "model/DelayModel.hh"
#include "model/SequentialModel.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/StaState.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

OptimizationContext::OptimizationContext(Resizer& resizer)
    : target_collector(&resizer),
      initial_design_area(resizer.computeDesignArea()),
      initial_tns(target_collector.totalNegativeSlack()),
      previous_tns(initial_tns)
{
}

char phaseMarkerForIndex(int phase_index)
{
  constexpr char special_markers[] = "*+^&@!-=";
  constexpr int num_special = 8;
  if (phase_index < num_special) {
    return special_markers[phase_index];
  }
  phase_index -= num_special;
  if (phase_index < 26) {
    return 'a' + phase_index;
  }
  phase_index -= 26;
  if (phase_index < 26) {
    return 'A' + phase_index;
  }
  return '?';
}

OptimizationPolicy::OptimizationPolicy(
    Resizer& resizer,
    MoveCommitter& committer,
    OptimizationContext& setup_context,
    const OptimizerRunConfig& config,
    const OptimizationPolicyConfig& policy_config)
    : resizer_(resizer),
      committer_(committer),
      setup_context_(setup_context),
      config_(config),
      policy_config_(policy_config),
      target_collector_(&setup_context_.target_collector),
      progress_(resizer, committer, setup_context)
{
}

OptimizationPolicy::~OptimizationPolicy() = default;

bool OptimizationPolicy::start()
{
  logger_ = resizer_.logger();
  sta_ = resizer_.sta();
  network_ = resizer_.network();
  graph_ = resizer_.graph();
  estimate_parasitics_ = resizer_.estimateParasitics();
  max_ = resizer_.maxAnalysisMode();
  resetRun();
  estimator_cache_.clear();
  equiv_pin_cache_.clear();
  // Start every phase with the progress table's area cache invalid. The
  // cache is keyed on MoveCommitter::netlistEdits(), which only counts
  // edits made through the committer; GlobalSizingPolicy replaces cells
  // directly (applyPresize/applyDecisions), so a GLOBAL_SIZING phase
  // between two legacy-derived phases would otherwise leave the later
  // phase printing the pre-sizing area. One area walk per phase.
  setup_context_.progress_area_at_edit = -1;
  if (is_experimental) {
    logger_->warn(utl::RSZ,
                  2024,
                  "Experimental repair setup policy '{}' selected. Do not "
                  "use this for production.",
                  name());
  }
  return true;
}

GeneratorContext OptimizationPolicy::makeGeneratorContext() const
{
  return GeneratorContext{
      .resizer = resizer_,
      .committer = committer_,
      .run_config = config_,
      .policy_config = policy_config_,
      .critical_load_pins = &target_collector_->critPathLoadPins(),
      .equiv_pin_cache = &equiv_pin_cache_,
  };
}

PrepareCacheMask OptimizationPolicy::accumulatePrepareRequirements() const
{
  PrepareCacheMask prepare_mask = kNoPrepareCache;
  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    if (!generatorEnabled(generator->type())) {
      continue;
    }
    prepare_mask |= generator->prepareRequirements();
  }
  return prepare_mask;
}

MoveGenerator* OptimizationPolicy::findGenerator(const MoveType type) const
{
  for (const std::unique_ptr<MoveGenerator>& generator : move_generators_) {
    if (generator->type() == type) {
      return generator.get();
    }
  }
  return nullptr;
}

bool OptimizationPolicy::hasGeneratorFor(const TargetViewMask view) const
{
  return std::ranges::any_of(
      move_generators_,
      [view](const std::unique_ptr<MoveGenerator>& generator) {
        return generator->acceptsView(view);
      });
}

void OptimizationPolicy::prepareTargets(std::vector<Target>& targets) const
{
  const ProfileScope profile("prepare");
  RepairSetupProfiler::event("targets_prepared", targets.size());
  const PrepareCacheMask mask = accumulatePrepareRequirements();
  for (Target& target : targets) {
    prepareTarget(target, mask);
  }
}

Target OptimizationPolicy::prepareTarget(const Target& target) const
{
  const ProfileScope profile("prepare");
  RepairSetupProfiler::event("targets_prepared");
  Target prepared_target = target;
  prepareTarget(prepared_target, accumulatePrepareRequirements());
  return prepared_target;
}

void OptimizationPolicy::prewarmTargets(
    const std::vector<Target>& targets) const
{
  const ProfileScope profile("prepare");
  const bool prewarm_swappable_cells
      = findGenerator(MoveType::kSizeUp) != nullptr;
  const bool prewarm_vt_equiv_cells
      = findGenerator(MoveType::kVtSwap) != nullptr;
  prewarmTargetLibertyCaches(
      targets, prewarm_swappable_cells, prewarm_vt_equiv_cells);
}

bool OptimizationPolicy::generatorEnabled(const MoveType) const
{
  return true;
}

void OptimizationPolicy::prepareTarget(Target& target,
                                       const PrepareCacheMask mask) const
{
  if ((mask & kEstimatorContextCache) != 0) {
    prepareEstimatorContext(target);
  }
  if ((mask & kSequentialEstimatorCache) != 0) {
    prepareSequentialEstimator(target);
  }
}

SideSlackRules OptimizationPolicy::sideSlackRules(
    Resizer& resizer,
    const OptimizationPolicyConfig& policy_config,
    const sta::MinMax* min_max)
{
  const sta::MinMax* mode
      = min_max != nullptr ? min_max : resizer.maxAnalysisMode();
  // Side paths may not be pushed below the current global worst slack.
  return {
      .side_slack_floor = sta::delayAsFloat(resizer.sta()->worstSlack(mode)),
      .side_floor_margin = policy_config.side_floor_margin,
      .fanin_side_loss_weight = policy_config.fanin_side_loss_weight,
  };
}

SideSlackRules OptimizationPolicy::targetSideSlackRules(
    const sta::MinMax* min_max) const
{
  return sideSlackRules(resizer_, policy_config_, min_max);
}

std::optional<EstimatorContext> OptimizationPolicy::buildPolicyContext(
    Resizer& resizer,
    const Target& target,
    const OptimizationPolicyConfig& policy_config,
    const std::unordered_set<const sta::Pin*>* critical_load_pins,
    const bool include_latch_fanin,
    DelayModelCache* cache,
    FailReason* fail_reason)
{
  const FaninSideLoadOptions fanin_side_loads{
      .critical_load_pins = critical_load_pins,
      .off_path_weight = policy_config.fanin_side_offpath_weight};
  std::optional<EstimatorContext> context = DelayModel::buildContext(
      resizer,
      target,
      policy_config.delay_estimation_levels,
      fail_reason,
      policy_config.sta_slew_bias,
      include_latch_fanin,
      cache,
      policy_config.fanin_side_loss ? &fanin_side_loads : nullptr,
      policy_config.dual_rf_eval);

  if ((policy_config.fanin_side_loss || policy_config.dual_rf_eval
       || policy_config.rebuffer_mt_side_loads)
      && context.has_value()) {
    SideSlackRules& rules = *context;
    rules = sideSlackRules(resizer, policy_config, context->minMax());
  }
  return context;
}

void OptimizationPolicy::prepareEstimatorContext(Target& target) const
{
  if (target.estimator_context.has_value() || !target.canBePathDriver()) {
    return;
  }

  FailReason fail_reason = FailReason::kNone;
  {
    const ProfileScope profile("prepare_context");
    target.estimator_context
        = buildPolicyContext(resizer_,
                             target,
                             policy_config_,
                             &target_collector_->critPathLoadPins(),
                             /* include_latch_fanin */ true,
                             &estimator_cache_,
                             &fail_reason);
    if ((policy_config_.fanin_side_loss || policy_config_.dual_rf_eval
         || policy_config_.rebuffer_mt_side_loads)
        && target.estimator_context.has_value()) {
      SideSlackRules& rules = *target.estimator_context;
      rules = targetSideSlackRules(target.estimator_context->minMax());
    }
  }

  if (!target.estimator_context.has_value() && RepairSetupProfiler::enabled()) {
    RepairSetupProfiler::event(std::string("prepare_reject_")
                               + failReasonName(fail_reason));
  }
}

void OptimizationPolicy::prepareSequentialEstimator(Target& target) const
{
  if (target.sequential_timing_estimator != nullptr) {
    return;
  }

  // A flip-flop swap keeps the other loads of the cell's input nets above the
  // side slack floor; they are selected like the fanin side loads of a
  // path-driver move.
  const FaninSideLoadOptions fanin_side_loads{
      .critical_load_pins = &target_collector_->critPathLoadPins(),
      .off_path_weight = policy_config_.fanin_side_offpath_weight,
  };
  const FaninSideLoadOptions* input_net_loads
      = policy_config_.fanin_side_loss ? &fanin_side_loads : nullptr;

  // Only SizeUpMt and VtSwapMt read a path-driver target's estimator, so a
  // run without them skips the flip-flop snapshots.  SequentialModel is
  // setup-only (MinMax::max()), so skip MinMax::min() targets to avoid mixing
  // hold slack floors with setup side-load checks.
  const bool capture_cell = target.canBeCaptureCell();
  if (!capture_cell) {
    if (!target.estimator_context.has_value()
        || target.estimator_context->minMax() != resizer_.maxAnalysisMode()) {
      return;
    }
  } else if (target.minMax(resizer_) != resizer_.maxAnalysisMode()) {
    return;
  }

  // A capture-cell target has no estimator context: its input nets get the
  // side slack rules of the path-driver moves.  The input nets of a launch
  // flip-flop get the target's side slack rules.  Either kind counts a point
  // below the setup margin as failing.
  SideSlackRules rules
      = capture_cell ? targetSideSlackRules() : *target.estimator_context;
  rules.slack_margin = config_.setup_slack_margin;
  target.sequential_timing_estimator
      = SequentialModel::prepare(resizer_,
                                 target,
                                 rules,
                                 input_net_loads,
                                 &target_collector_->clockSourceInstances());
  if (target.sequential_timing_estimator == nullptr) {
    return;
  }
  if (capture_cell) {
    RepairSetupProfiler::event("capture_cell_targets_prepared");
  } else {
    target.estimator_context->skip_target_side_loads = true;
    RepairSetupProfiler::event("sequential_targets_prepared");
  }
}

void OptimizationPolicy::prewarmTargetLibertyCaches(
    const std::vector<Target>& targets,
    const bool prewarm_swappable_cells,
    const bool prewarm_vt_equiv_cells) const
{
  if (!prewarm_swappable_cells && !prewarm_vt_equiv_cells) {
    return;
  }

  std::unordered_set<sta::LibertyCell*> seen_cells;
  std::vector<sta::LibertyCell*> cells_to_prewarm;
  for (const Target& target : targets) {
    sta::Instance* inst = target.inst(resizer_);
    if (inst == nullptr) {
      continue;
    }
    sta::LibertyCell* current_cell = resizer_.network()->libertyCell(inst);
    if (current_cell != nullptr && seen_cells.insert(current_cell).second) {
      cells_to_prewarm.push_back(current_cell);
    }
  }

  for (sta::LibertyCell* current_cell : cells_to_prewarm) {
    odb::dbMaster* current_master = resizer_.dbNetwork()->staToDb(current_cell);
    if (current_master != nullptr) {
      static_cast<void>(resizer_.cellVTType(current_master));
    }

    if (prewarm_swappable_cells) {
      const sta::LibertyCellSeq swappable_cells
          = resizer_.getSwappableCells(current_cell);
      for (sta::LibertyCell* swappable_cell : swappable_cells) {
        odb::dbMaster* swappable_master
            = resizer_.dbNetwork()->staToDb(swappable_cell);
        if (swappable_master != nullptr) {
          static_cast<void>(resizer_.cellVTType(swappable_master));
        }
      }
    }

    if (prewarm_vt_equiv_cells) {
      const sta::LibertyCellSeq vt_equiv_cells
          = resizer_.getVTEquivCells(current_cell);
      for (sta::LibertyCell* equiv_cell : vt_equiv_cells) {
        odb::dbMaster* equiv_master = resizer_.dbNetwork()->staToDb(equiv_cell);
        if (equiv_master != nullptr) {
          static_cast<void>(resizer_.cellVTType(equiv_master));
        }
      }
    }
  }
}

sta::Slack OptimizationPolicy::totalNegativeSlack() const
{
  const ProfileScope profile("qor_collection");
  return target_collector_->totalNegativeSlack();
}

void OptimizationPolicy::prewarmStaForPrepareStage() const
{
  sta::dbSta* sta = resizer_.sta();
  // Capacitance checks do not run their own preamble, so refresh only that
  // service before prepare-stage snapshots are rebuilt.
  sta->checkCapacitancesPreamble(sta->scenes());
}

std::unique_ptr<utl::ThreadPool> OptimizationPolicy::makeWorkerThreadPool()
    const
{
  // Honor OpenROAD thread budget and keep the main thread for orchestration.
  // Zero workers fall back to caller-thread execution.
  const int thread_count = static_cast<int>(resizer_.staState()->threadCount());
  const int worker_thread_count = std::max(0, thread_count - 1);
  return std::make_unique<utl::ThreadPool>(worker_thread_count);
}

}  // namespace rsz
