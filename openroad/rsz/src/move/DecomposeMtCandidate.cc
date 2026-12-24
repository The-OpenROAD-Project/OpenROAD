// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "DecomposeMtCandidate.hh"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "decompose/BoundarySlewWatch.hh"
#include "decompose/DecomposeTypes.hh"
#include "decompose/LogicDecomposer.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

class DecomposePostApplyWatch final : public MovePostApplyWatch
{
 public:
  DecomposePostApplyWatch(const Resizer& resizer, BoundarySlewWatch watch)
      : resizer_(resizer), watch_(std::move(watch))
  {
  }

  void recordAppliedResult(const MoveResult& result) override
  {
    watch_.recordCreatedInsts(resizer_, result.touched_instances);
  }

  bool active() const override { return watch_.active(); }

  bool violated() const override { return watch_.violated(resizer_); }

 private:
  const Resizer& resizer_;
  BoundarySlewWatch watch_;
};

// Blend 50% intrinsic raw stage gain with 50% side-aware slack gain so high
// speed decompositions remain competitive against sizing and buffering.
constexpr float kDecomposeRawGainWeight = 0.5f;

// Favor zero-overhead single-gate 1-node remaps over multi-cell splits.
constexpr float kOneNodeRemapScoreBonus = 1.2f;

// The output slack change reported when the slack did not improve.  Any
// positive delay keeps the move among the batch culprits.
constexpr float kOutSlackNotImprovedDelay = 1.0f;
// Minimum tolerated critical fanin driver arrival push (1 ps) before a
// decomposition's input loading counts as a net slowdown.
constexpr float kMinFaninArrivalPushFloorSec = 1.0e-12f;

// The STA instance named name; null when the block has none.
sta::Instance* findStaInstance(const Resizer& resizer, const std::string& name)
{
  odb::dbInst* db_inst = resizer.block()->findInst(name.c_str());
  return db_inst != nullptr ? resizer.dbNetwork()->dbToSta(db_inst) : nullptr;
}

struct DriverTimingSample
{
  float slack{0.0f};
  float arrival{0.0f};
};

std::optional<DriverTimingSample> netDriverTiming(const Resizer& resizer,
                                                  odb::dbNet* flat_net)
{
  if (flat_net == nullptr) {
    return std::nullopt;
  }
  sta::dbNetwork* db_network = resizer.dbNetwork();
  sta::dbSta* sta = resizer.sta();
  const sta::MinMax* max_mm = resizer.maxAnalysisMode();
  for (odb::dbITerm* iterm : flat_net->getITerms()) {
    const sta::Pin* pin = db_network->dbToSta(iterm);
    if (pin == nullptr || !db_network->isDriver(pin)) {
      continue;
    }
    sta::Vertex* drvr_v = resizer.graph()->pinDrvrVertex(pin);
    if (drvr_v != nullptr) {
      return DriverTimingSample{
          .slack = sta::delayAsFloat(sta->slack(drvr_v, max_mm)),
          .arrival = sta::delayAsFloat(sta->arrival(
              drvr_v, sta::RiseFallBoth::riseFall(), sta->scenes(), max_mm)),
      };
    }
  }
  return std::nullopt;
}

odb::dbNet* findInstancePortFlatNet(sta::dbNetwork* db_network,
                                    sta::Instance* inst,
                                    const sta::LibertyPort* port)
{
  if (inst == nullptr || port == nullptr) {
    return nullptr;
  }
  const sta::Pin* pin = db_network->findPin(inst, port);
  return pin != nullptr ? db_network->flatNet(pin) : nullptr;
}

void collectFlatNetNeighborImpact(sta::dbNetwork* db_network,
                                  const sta::Net* flat_sta_net,
                                  sta::Instance* orig_inst,
                                  sta::Instance* sink_inst,
                                  const bool is_out_or_mid,
                                  MoveImpact& imp)
{
  std::unique_ptr<sta::NetConnectedPinIterator> pit(
      db_network->connectedPinIterator(flat_sta_net));
  while (pit->hasNext()) {
    const sta::Pin* np = pit->next();
    if (db_network->isTopLevelPort(np)) {
      appendUnique(imp.reconnect_pins, np);
      continue;
    }
    sta::Instance* other = db_network->instance(np);
    if (other == nullptr || other == orig_inst || other == sink_inst
        || db_network->staToDb(other) == nullptr) {
      continue;
    }
    if (is_out_or_mid) {
      appendUnique(imp.reconnect_instances, other);
      appendUnique(imp.timing_effect_instances, other);
    } else if (db_network->isDriver(np)) {
      appendUnique(imp.timing_dependency_instances, other);
      appendUnique(imp.reconnect_instances, other);
    }
  }
}

}  // namespace

DecomposeMtCandidate::DecomposeMtCandidate(
    Resizer& resizer,
    const Target& target,
    LogicDecomposer& decomposer,
    std::shared_ptr<const DecompPlan> plan)
    : MoveCandidate(resizer, target),
      decomposer_(decomposer),
      plan_(std::move(plan))
{
}

MoveImpact DecomposeMtCandidate::impact() const
{
  MoveImpact imp = MoveCandidate::impact();
  if (!plan_->valid()) {
    return imp;
  }
  imp.complete = true;
  sta::Instance* orig_inst = plan_->orig_inst;
  sta::Instance* sink_inst = plan_->sink_inst;
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  appendUnique(imp.write_instances, orig_inst);
  appendUnique(imp.timing_effect_instances, orig_inst);
  if (sink_inst != nullptr) {
    appendUnique(imp.write_instances, sink_inst);
    appendUnique(imp.timing_effect_instances, sink_inst);
  }

  odb::dbNet* orig_out_flat
      = findInstancePortFlatNet(db_network, orig_inst, plan_->orig_out_port);
  odb::dbNet* sink_out_flat
      = findInstancePortFlatNet(db_network, sink_inst, plan_->sink_out_port);

  std::unordered_set<odb::dbNet*> seen_flat_nets;
  for (sta::Instance* victim : {orig_inst, sink_inst}) {
    if (victim == nullptr) {
      continue;
    }
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        db_network->pinIterator(victim));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      const sta::LibertyPort* lp = db_network->libertyPort(pin);
      if (lp != nullptr && lp->isPwrGnd()) {
        continue;
      }

      appendUnique(imp.reconnect_pins, pin);
      appendPinNets(pin,
                    {
                        &imp.write_nets,
                        &imp.timing_effect_nets,
                        &imp.timing_dependency_nets,
                    });

      odb::dbNet* flat_net = db_network->flatNet(pin);
      if (flat_net == nullptr || !seen_flat_nets.insert(flat_net).second) {
        continue;
      }
      const sta::Net* flat_sta_net = db_network->dbToSta(flat_net);
      if (flat_sta_net == nullptr) {
        continue;
      }
      const bool is_out_or_mid
          = (flat_net == orig_out_flat || flat_net == sink_out_flat);
      collectFlatNetNeighborImpact(
          db_network, flat_sta_net, orig_inst, sink_inst, is_out_or_mid, imp);
    }
  }
  return imp;
}

Estimate DecomposeMtCandidate::estimate()
{
  if (!plan_->valid()) {
    return {.legal = false, .score = 0.0f};
  }
  const std::optional<float> side_loss
      = plan_->side_loss > 0.0f ? std::optional<float>(plan_->side_loss)
                                : std::nullopt;
  const bool own_only = plan_->side_loss_rejected;
  const float raw_gain = plan_->rankedRawGain();
  float score = (1.0f - kDecomposeRawGainWeight) * plan_->rankedSlackGain()
                + kDecomposeRawGainWeight * raw_gain;
  if (isOneNodeRemap()) {
    score *= kOneNodeRemapScoreBonus;
  }
  return {
      .legal = !own_only,
      .score = score,
      .raw_gain = raw_gain,
      .reason = own_only ? "side_loss_non_improving"
                         : failReasonName(FailReason::kEstimateLegal),
      .tail_admissible = own_only && raw_gain > 0.0f,
      .side_loss = side_loss,
  };
}

MoveResult DecomposeMtCandidate::apply()
{
  if (resizer_.overMaxArea()) {
    return rejectedMove();
  }
  odb::dbBlock* block = resizer_.block();
  odb::dbDatabase::beginEco(block);
  std::vector<sta::Instance*> created;
  const bool applied
      = decomposer_.applyPlan(*plan_, created, /*check_live_max_cap=*/true);
  odb::dbDatabase::commitEco(block);
  if (!applied) {
    return rejectedMove();
  }
  return {
      .accepted = true,
      .type = MoveType::kDecompose,
      .move_count = 1,
      .touched_instances = std::move(created),
  };
}

std::vector<const sta::Pin*> DecomposeMtCandidate::guardedSidePins() const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  std::vector<const sta::Pin*> pins;
  pins.reserve(side_pin_refs_.size());
  for (const SidePinRef& ref : side_pin_refs_) {
    sta::Instance* inst = findStaInstance(resizer_, ref.inst_name);
    if (inst == nullptr) {
      continue;
    }
    const sta::Pin* pin = db_network->findPin(inst, ref.port);
    if (pin != nullptr) {
      pins.push_back(pin);
    }
  }
  return pins;
}

sta::Instance* DecomposeMtCandidate::origInstance() const
{
  return findStaInstance(resizer_, plan_->orig_inst_name);
}

sta::Instance* DecomposeMtCandidate::sinkInstance() const
{
  return plan_->isSupergate() ? findStaInstance(resizer_, plan_->sink_inst_name)
                              : nullptr;
}

std::vector<sta::Instance*> DecomposeMtCandidate::victimInstances() const
{
  std::vector<sta::Instance*> victims;
  sta::Instance* primary = origInstance();
  if (primary == nullptr) {
    primary = target_.inst(resizer_);
  }
  if (primary != nullptr) {
    victims.push_back(primary);
  }
  if (sta::Instance* sink = sinkInstance();
      sink != nullptr && sink != primary) {
    victims.push_back(sink);
  }
  return victims;
}

std::unique_ptr<MovePostApplyWatch> DecomposeMtCandidate::beginPostApplyWatch()
{
  // A re-commit during salvage keeps the state of the first commit.
  if (out_net_ == nullptr) {
    capturePreOutSlack();
  }
  if (side_pin_refs_.empty() && pre_in_arrivals_.empty()) {
    capturePreBatchPinRefs();
  }
  return std::make_unique<DecomposePostApplyWatch>(
      resizer_, BoundarySlewWatch::capture(resizer_, *plan_));
}

void DecomposeMtCandidate::capturePreOutSlack()
{
  sta::Instance* root_inst = findStaInstance(resizer_, plan_->rootInstName());
  const sta::LibertyPort* out_port = plan_->rootOutPort();
  if (root_inst == nullptr || out_port == nullptr) {
    return;
  }

  sta::dbNetwork* db_network = resizer_.dbNetwork();
  const sta::Pin* out_pin = db_network->findPin(root_inst, out_port);
  if (out_pin == nullptr) {
    return;
  }
  odb::dbNet* out_flat = db_network->flatNet(out_pin);
  sta::Net* out_net
      = out_flat != nullptr ? db_network->dbToSta(out_flat) : nullptr;
  sta::Vertex* drvr_v = resizer_.graph()->pinDrvrVertex(out_pin);
  if (out_net == nullptr || drvr_v == nullptr) {
    return;
  }
  out_net_ = out_net;
  pre_out_slack_ = resizer_.sta()->slack(drvr_v, resizer_.maxAnalysisMode());
}

void DecomposeMtCandidate::capturePreBatchPinRefs()
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  sta::Instance* orig_i = origInstance();
  sta::Instance* sink_i = sinkInstance();
  std::unordered_set<const sta::Pin*> seen_side_pins;
  std::unordered_set<odb::dbNet*> seen_in_nets;
  for (const DecompInputBinding& bind : plan_->input_bindings) {
    sta::Instance* owner = bind.from_sink ? sink_i : orig_i;
    if (owner == nullptr || bind.port == nullptr) {
      continue;
    }
    const sta::Pin* in_pin = db_network->findPin(owner, bind.port);
    odb::dbNet* flat_net
        = in_pin != nullptr ? db_network->flatNet(in_pin) : nullptr;
    if (flat_net != nullptr && seen_in_nets.insert(flat_net).second) {
      if (const std::optional<DriverTimingSample> drvr
          = netDriverTiming(resizer_, flat_net);
          drvr.has_value()
          && std::abs(drvr->arrival) < kDecompArrivalSentinel) {
        pre_in_arrivals_.emplace_back(flat_net->getName(), drvr->arrival);
      }
    }
    const sta::Net* in_net = nullptr;
    if (flat_net != nullptr) {
      in_net = db_network->dbToSta(flat_net);
    } else if (in_pin != nullptr) {
      in_net = db_network->net(in_pin);
    }
    if (in_net == nullptr) {
      continue;
    }
    // Every other instance's input pin on the net is a side load.
    std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
        db_network->connectedPinIterator(in_net));
    while (pin_iter->hasNext()) {
      const sta::Pin* np = pin_iter->next();
      if (np == nullptr || db_network->isTopLevelPort(np)
          || !db_network->direction(np)->isInput()) {
        continue;
      }
      sta::Instance* other = db_network->instance(np);
      if (other == nullptr || other == orig_i || other == sink_i
          || !seen_side_pins.insert(np).second) {
        continue;
      }
      odb::dbInst* db_other = db_network->staToDb(other);
      const sta::LibertyPort* lport = db_network->libertyPort(np);
      if (db_other != nullptr && lport != nullptr) {
        side_pin_refs_.push_back(
            {.inst_name = db_other->getName(), .port = lport});
      }
    }
  }
}

std::optional<float> DecomposeMtCandidate::postCommitStageDelta() const
{
  if (out_net_ == nullptr) {
    return std::nullopt;
  }
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  odb::dbNet* out_flat = db_network->staToDb(out_net_);
  const std::optional<DriverTimingSample> post_out
      = netDriverTiming(resizer_, out_flat);
  if (!post_out.has_value()) {
    return std::nullopt;
  }
  const float pre_out_slack = sta::delayAsFloat(pre_out_slack_);
  const float post_out_slack = post_out->slack;
  const float out_gain = post_out_slack - pre_out_slack;
  if (out_gain <= 0.0f) {
    return kOutSlackNotImprovedDelay;
  }
  const float critical_slack_ceil = std::min(0.0f, post_out_slack);
  const float max_arrival_push = std::max(
      out_gain, kMinFaninArrivalPushFloorSec * decomposer_.fo4TimeScale());
  odb::dbBlock* block = resizer_.block();
  for (const auto& [net_name, pre_in_arrival] : pre_in_arrivals_) {
    odb::dbNet* in_flat = block->findNet(net_name.c_str());
    const std::optional<DriverTimingSample> post_in
        = netDriverTiming(resizer_, in_flat);
    if (!post_in.has_value()) {
      continue;
    }
    if (post_in->slack < critical_slack_ceil
        && std::abs(post_in->arrival) < kDecompArrivalSentinel
        && post_in->arrival - pre_in_arrival > max_arrival_push) {
      return kOutSlackNotImprovedDelay;
    }
  }
  return -out_gain;
}

}  // namespace rsz
