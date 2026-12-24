// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "decompose/LogicDecomposer.hh"

namespace rsz {

class DecomposeMtCandidate : public MoveCandidate
{
 public:
  DecomposeMtCandidate(Resizer& resizer,
                       const Target& target,
                       LogicDecomposer& decomposer,
                       std::shared_ptr<const DecompPlan> plan);

  MoveType type() const override { return MoveType::kDecompose; }
  MoveImpact impact() const override;
  Estimate estimate() override;
  MoveResult apply() override;
  // The side-load input pins captured by beginPostApplyWatch() that still
  // exist.
  std::vector<const sta::Pin*> guardedSidePins() const override;
  const sta::Instance* replacedInstance() const override
  {
    return origInstance();
  }
  bool isRestructuring() const override { return !isOneNodeRemap(); }
  bool allowsSwapFallback() const override { return true; }
  std::vector<sta::Instance*> victimInstances() const override;
  std::unique_ptr<MovePostApplyWatch> beginPostApplyWatch() override;
  std::optional<float> postCommitStageDelta() const override;

 private:
  // A side-load input pin, held by instance name and port.
  struct SidePinRef
  {
    std::string inst_name;
    const sta::LibertyPort* port;
  };

  // A single-node plan without a sink merge only remaps the gate's cell.
  bool isOneNodeRemap() const
  {
    return plan_->nodes.size() == 1 && !plan_->isSupergate();
  }
  // The plan's original instance, looked up by name; null when absent.
  sta::Instance* origInstance() const;
  // The plan's supergate sink instance, looked up by name; null when absent.
  sta::Instance* sinkInstance() const;
  // Record the root driver's output slack before apply().
  void capturePreOutSlack();
  // Record the fanin driver arrivals and the side-load input pins on the
  // plan's input nets before apply().
  void capturePreBatchPinRefs();

  LogicDecomposer& decomposer_;
  // Never null.
  std::shared_ptr<const DecompPlan> plan_;
  // Flat output net of the root driver; null until the slack is captured.
  sta::Net* out_net_{nullptr};
  sta::Slack pre_out_slack_{0.0f};
  // Pre-batch driver arrivals on distinct flat fanin nets, keyed by net name.
  std::vector<std::pair<std::string, float>> pre_in_arrivals_;
  std::vector<SidePinRef> side_pin_refs_;
};

}  // namespace rsz
