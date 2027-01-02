// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "OptimizerTypes.hh"
#include "SetupParallelEvalPolicy.hh"
#include "sta/Delay.hh"

namespace rsz {

class MoveCommitter;
class Resizer;
struct RepairSetupContext;

// SetupDecomposePolicy: standalone complex-gate logic decomposition phase
// ("DECOMPOSE").  Specializes SetupParallelEvalPolicy to run only kDecompose
// moves with DECOMPOSE-phase diagnostics and parasitics/area gating.
class SetupDecomposePolicy : public SetupParallelEvalPolicy
{
 public:
  SetupDecomposePolicy(Resizer& resizer,
                       MoveCommitter& committer,
                       RepairSetupContext& setup_context,
                       const OptimizerRunConfig& config);
  ~SetupDecomposePolicy() override;

  const char* name() const override { return "SetupDecomposePolicy"; }
  bool start() override;
  void finish() override;

 protected:
  void selectMoveSequence() override;
  void configureAdaptiveRegimes() override;
  bool tailMayAddMove(MoveType type) const override { return false; }
  bool shouldPrintProgress() const override { return config_.verbose; }
  bool finishAtMaxArea() override;
  void saveBatchCheckpoint(sta::Slack wns, sta::Slack tns) override;
  void printTrackerBatchSummary() const override {}

 private:
  const char* stageTag() const;
  void warnMaxUtilization();

  bool started_parallel_eval_{false};
  bool area_limit_warned_{false};
  int saved_batches_{0};
  float initial_wns_{0.0f};
};

}  // namespace rsz
