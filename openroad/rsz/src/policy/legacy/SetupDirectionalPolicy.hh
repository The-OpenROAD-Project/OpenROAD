// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include "engine/MoveCommitter.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizerTypes.hh"
#include "policy/legacy/SetupLegacyBase.hh"

namespace rsz {

class SetupDirectionalPolicy : public SetupLegacyBase
{
 public:
  SetupDirectionalPolicy(Resizer& resizer,
                         MoveCommitter& committer,
                         OptimizationContext& setup_context,
                         const OptimizerRunConfig& config,
                         bool use_startpoints)
      : SetupLegacyBase(resizer, committer, setup_context, config),
        use_startpoints_(use_startpoints)
  {
  }

  const char* name() const override { return "SetupDirectionalPolicy"; }
  void iterate() override;
  bool showStartpointMetrics() const override { return use_startpoints_; }

 private:
  void repairSetupDirectional(bool use_startpoints,
                              float setup_slack_margin,
                              int max_passes_per_point,
                              bool verbose);

  bool use_startpoints_{false};
};

}  // namespace rsz
