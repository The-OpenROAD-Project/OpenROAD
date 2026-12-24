// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "SetupDecomposePolicy.hh"

#include "ElectricalLimits.hh"
#include "MoveCommitter.hh"
#include "OptimizerTypes.hh"
#include "PathGroupFilter.hh"
#include "RepairSetupContext.hh"
#include "SetupParallelEvalPolicy.hh"
#include "db_sta/dbSta.hh"
#include "decompose/LogicDecomposer.hh"
#include "est/EstimateParasitics.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

SetupDecomposePolicy::SetupDecomposePolicy(Resizer& resizer,
                                           MoveCommitter& committer,
                                           RepairSetupContext& setup_context,
                                           const OptimizerRunConfig& config)
    : SetupParallelEvalPolicy(resizer, committer, setup_context, config)
{
  is_experimental = false;
}

SetupDecomposePolicy::~SetupDecomposePolicy() = default;

void SetupDecomposePolicy::selectMoveSequence()
{
  move_sequence_ = {MoveType::kDecompose};
}

void SetupDecomposePolicy::configureAdaptiveRegimes()
{
  SetupParallelEvalPolicy::configureAdaptiveRegimes();
  // DECOMPOSE runs only decomposition moves, so the mixed-batch restructuring
  // cap is disabled and BatchSelector's conflict-free selection applies
  // directly.
  disableDecomposeBatchCap();
}

bool SetupDecomposePolicy::start()
{
  started_parallel_eval_ = false;
  area_limit_warned_ = false;
  saved_batches_ = 0;
  initial_wns_ = 0.0f;

  switch (LogicDecomposer::unsupportedParasitics(resizer_)) {
    case LogicDecomposer::UnsupportedParasitics::kDetailedRouting:
      resizer_.logger()->warn(
          RSZ,
          112,
          "Skipping DECOMPOSE phase under detailed-routing parasitics.");
      converged_ = true;
      return true;
    case LogicDecomposer::UnsupportedParasitics::kSpef:
      resizer_.logger()->warn(
          RSZ,
          114,
          "Skipping DECOMPOSE phase: decomposition does not support "
          "parasitics read from SPEF.");
      converged_ = true;
      return true;
    case LogicDecomposer::UnsupportedParasitics::kNone:
      break;
  }

  resizer_.estimateParasitics()->updateParasitics();
  resizer_.sta()->findRequireds();
  if (!PathGroupFilter(&resizer_).enabled()
      && !sta::fuzzyLess(resizer_.sta()->worstSlack(resizer_.maxAnalysisMode()),
                         config_.setup_slack_margin)) {
    converged_ = true;
    return true;
  }

  const bool prev_legacy_preamble_done = setup_context_.legacy_preamble_done;
  started_parallel_eval_ = SetupParallelEvalPolicy::start();
  setup_context_.legacy_preamble_done = prev_legacy_preamble_done;
  if (!started_parallel_eval_) {
    return false;
  }

  initial_wns_ = sta::delayAsFloat(checkpointWns());
  if (!sta::fuzzyLess(checkpointWns(), config_.setup_slack_margin)) {
    converged_ = true;
  } else if (!withinMaxUtilization()) {
    warnMaxUtilization();
    converged_ = true;
  }
  return true;
}

bool SetupDecomposePolicy::finishAtMaxArea()
{
  if (withinMaxUtilization()) {
    return false;
  }
  warnMaxUtilization();
  return SetupParallelEvalPolicy::finishAtMaxArea();
}

void SetupDecomposePolicy::saveBatchCheckpoint(const sta::Slack wns,
                                               const sta::Slack tns)
{
  SetupParallelEvalPolicy::saveBatchCheckpoint(wns, tns);
  ++saved_batches_;
}

const char* SetupDecomposePolicy::stageTag() const
{
  if (estimate_parasitics_->getParasiticsSrc()
      == est::ParasiticsSrc::kGlobalRouting) {
    return config_.repair_tns_end_percent <= 0.0 ? "post-GRT WNS-only"
                                                 : "post-GRT";
  }
  return hasPropagatedClockInSta(sta_) ? "post-CTS" : "pre-CTS";
}

void SetupDecomposePolicy::warnMaxUtilization()
{
  if (area_limit_warned_) {
    return;
  }
  area_limit_warned_ = true;
  logger_->warn(RSZ,
                116,
                "DECOMPOSE stopped at the -max_utilization limit of {:.2f}%: "
                "further decomposition would grow the design area over "
                "{:.1f} um^2.",
                100.0 * resizer_.maxArea() / resizer_.coreArea(),
                resizer_.maxArea() * 1e12);
}

void SetupDecomposePolicy::finish()
{
  if (started_parallel_eval_) {
    SetupParallelEvalPolicy::finish();
  }
  committer_.printTrackerPhaseSummary(
      "DECOMPOSE Phase Summary", nullptr, false);
  if (committedMoves() > 0) {
    logger_->info(
        RSZ,
        440,
        "DECOMPOSE ({}): Applied decomposition moves in {} {} "
        "(WNS {} -> {}).",
        stageTag(),
        saved_batches_,
        saved_batches_ == 1 ? "pass" : "passes",
        sta::delayAsString(initial_wns_, 3, sta_),
        sta::delayAsString(sta::delayAsFloat(checkpointWns()), 3, sta_));
  }
}

}  // namespace rsz
