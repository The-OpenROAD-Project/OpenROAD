// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/power/PowerPolicy.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizationPolicy.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/TargetCollector.hh"
#include "estimator/PowerEstimator.hh"
#include "estimator/TimingEstimator.hh"
#include "fmt/format.h"
#include "move/CellSwap.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "policy/power/PowerScorer.hh"
#include "policy/power/VtBudget.hh"
#include "policy/setup/SetupPolicy.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/Scene.hh"
#include "sta/Search.hh"
#include "sta/SearchPred.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "utl/Logger.h"

namespace rsz {

namespace {

bool isRejected(const RejectedSwaps& rejected,
                const sta::Instance* inst,
                const sta::LibertyCell* cell)
{
  const auto cells = rejected.find(inst);
  return cells != rejected.end()
         && std::ranges::find(cells->second, cell) != cells->second.end();
}

// Power-domain VT-swap filter strategy injected into move/CellSwapGenerator.
// Enumerates higher-VT same-size replacements that save leakage (or lower
// over-limit VT budgets) and emits pure move/CellSwapCandidate objects scored
// by PowerScorer.
class PowerVtSwapStrategy : public CellSwapStrategy
{
 public:
  PowerVtSwapStrategy(PowerEstimator& power_estimator,
                      const RejectedSwaps& rejected,
                      const VtBudgetCounts& vt_budget,
                      SlewHeadroomMap& slew_headroom)
      : power_estimator_(power_estimator),
        rejected_(rejected),
        vt_budget_(vt_budget),
        slew_headroom_(slew_headroom)
  {
  }

  MoveType moveType() const override { return MoveType::kVtSwap; }
  bool isApplicable(const CellSwapGenerator& generator,
                    const Target& target) const override;
  // Also reads the slew headroom and the power model inputs.
  // Needs Sta::checkSlewsPreamble().
  void prepareInputs(const CellSwapGenerator& generator,
                     Target& target) const override;
  CandidateOptions enumerate(const CellSwapGenerator& generator,
                             const Target& target) const override;
  std::unique_ptr<MoveCandidate> makeCandidate(
      Resizer& resizer,
      const Target& target,
      sta::Instance* inst,
      sta::LibertyCell* replacement,
      float cost_divisor) const override;

 private:
  SlewHeadroom slewHeadroom(Resizer& resizer, const Target& target) const;
  // The smallest slew limit to slew ratio among the pins of the net, and the
  // smallest limit minus slew in margin.
  float netSlewHeadroom(Resizer& resizer,
                        const sta::Pin* driver_pin,
                        float& margin) const;

  PowerEstimator& power_estimator_;
  const RejectedSwaps& rejected_;
  const VtBudgetCounts& vt_budget_;
  SlewHeadroomMap& slew_headroom_;
};

bool PowerVtSwapStrategy::isApplicable(const CellSwapGenerator& generator,
                                       const Target& target) const
{
  const bool whole_swap = target.sequential_timing_estimator != nullptr;
  if (!(target.estimator_context.has_value() || whole_swap)) {
    return false;
  }
  Resizer& resizer = generator.resizer();
  sta::Instance* inst = target.inst(resizer);
  if (inst == nullptr) {
    return false;
  }
  sta::LibertyCell* current_cell = resizer.network()->libertyCell(inst);
  if (current_cell == nullptr || resizer.dontTouch(inst)
      || !resizer.isLogicStdCell(inst) || !resizer.canVtSwap(current_cell)) {
    return false;
  }
  return resizer.dbNetwork()->staToDb(current_cell) != nullptr
         && !higherVtCells(resizer, current_cell).empty();
}

void PowerVtSwapStrategy::prepareInputs(const CellSwapGenerator& generator,
                                        Target& target) const
{
  Resizer& resizer = generator.resizer();
  slew_headroom_[target.driver_pin] = slewHeadroom(resizer, target);
  if (!vt_budget_.lowering()) {
    power_estimator_.prepare(target.inst(resizer));
  }
}

CellSwapStrategy::CandidateOptions PowerVtSwapStrategy::enumerate(
    const CellSwapGenerator& generator,
    const Target& target) const
{
  CandidateOptions out;
  Resizer& resizer = generator.resizer();
  sta::Instance* inst = target.inst(resizer);
  sta::LibertyCell* current_cell = resizer.network()->libertyCell(inst);
  for (sta::LibertyCell* candidate_cell :
       higherVtCells(resizer, current_cell)) {
    if (isRejected(rejected_, inst, candidate_cell)
        || !vt_budget_.admits(current_cell, candidate_cell)) {
      continue;
    }
    out.cells.push_back(candidate_cell);
  }
  return out;
}

std::unique_ptr<MoveCandidate> PowerVtSwapStrategy::makeCandidate(
    Resizer& resizer,
    const Target& target,
    sta::Instance* inst,
    sta::LibertyCell* replacement,
    const float cost_divisor) const
{
  const bool lowering = vt_budget_.lowering();
  if (!lowering && power_estimator_.gain(inst, replacement) <= 0.0f) {
    return nullptr;
  }
  return CellSwapStrategy::makeCandidate(
      resizer, target, inst, replacement, cost_divisor);
}

SlewHeadroom PowerVtSwapStrategy::slewHeadroom(Resizer& resizer,
                                               const Target& target) const
{
  sta::Network* network = resizer.network();
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  const sta::MinMax* max = sta::MinMax::max();
  const sta::Scene* scene = sta->cmdScene();
  if (target.estimator_context.has_value()) {
    if (const sta::Scene* target_scene
        = target.estimator_context->target().arc.scene) {
      scene = target_scene;
    }
  }
  const sta::DcalcAPIndex slew_ap = scene->dcalcAnalysisPtIndex(max);
  SlewHeadroom headroom;
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network->pinIterator(target.inst(resizer)));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    const sta::LibertyPort* port = network->libertyPort(pin);
    if (port == nullptr) {
      continue;
    }
    if (network->isDriver(pin)) {
      if (network->net(pin) == nullptr) {
        continue;
      }
      float margin = 0.0f;
      netSlewHeadroom(resizer, pin, margin);
      float cur_slew = 0.0f;
      if (sta::Vertex* vertex = graph->pinDrvrVertex(pin)) {
        for (const sta::RiseFall* rf : sta::RiseFall::range()) {
          const float s = sta::delayAsFloat(graph->slew(vertex, rf, slew_ap));
          if (std::isfinite(s) && s < sta::INF * 0.5f) {
            cur_slew = std::max(cur_slew, s);
          }
        }
      }
      headroom.outputs.push_back({
          .port = port->name(),
          .slew_margin = margin,
          .load_cap = sta->graphDelayCalc()->loadCap(pin, scene, max),
          .current_slew = cur_slew,
      });
      continue;
    }
    sta::PinSet* drivers
        = network->isLoad(pin) ? network->drivers(pin) : nullptr;
    if (drivers == nullptr || drivers->empty()) {
      continue;
    }
    const sta::Pin* driver = *drivers->begin();
    float margin = 0.0f;
    headroom.fanins.push_back({
        .port = port->name(),
        .headroom = netSlewHeadroom(resizer, driver, margin),
        .load_cap = sta->graphDelayCalc()->loadCap(driver, scene, max),
    });
  }
  return headroom;
}

float PowerVtSwapStrategy::netSlewHeadroom(Resizer& resizer,
                                           const sta::Pin* driver_pin,
                                           float& margin) const
{
  float headroom = sta::INF;
  margin = sta::INF;
  const bool check_clks = resizer.haveClkSlewLimits();
  std::unique_ptr<sta::PinConnectedPinIterator> pin_iter(
      resizer.network()->connectedPinIterator(driver_pin));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    sta::Slew slew = 0.0;
    float limit = 0.0f;
    float slack = 0.0f;
    const sta::RiseFall* rf = nullptr;
    const sta::Scene* scene = nullptr;
    resizer.sta()->checkSlew(pin,
                             resizer.sta()->scenes(),
                             sta::MinMax::max(),
                             check_clks,
                             slew,
                             limit,
                             slack,
                             rf,
                             scene);
    const float slew_value = sta::delayAsFloat(slew);
    if (scene != nullptr && limit > 0.0f && slew_value > 0.0f) {
      headroom = std::min(headroom, limit / slew_value);
      margin = std::min(margin, limit - slew_value);
    }
  }
  return headroom;
}

}  // namespace

PowerPolicy::PowerPolicy(Resizer& resizer,
                         MoveCommitter& committer,
                         OptimizationContext& setup_context,
                         const OptimizerRunConfig& config)
    : SetupPolicy(resizer, committer, setup_context, config),
      vt_budget_(config.vt_budgets, config.vt_budget_run),
      // Past the setup contract the floor is the contract; a VT budget run
      // there spends the whole room.
      swap_limits_{
          .setup_floor = static_cast<float>(config.setup_slack_margin),
          .slack_ratio
          = config.vt_budget_ws.has_value() ? 1.0f : PowerScorer::kSlackRatio,
          .cheapest_first = config.vt_budget_run,
      }
{
  ParallelEvalPolicyConfig& pe = policy_config_.parallel_eval;
  pe.selector.min_score_ratio = 0.0f;
  pe.selector.wns_reserve_pct = 0;
  // A missed batch holds few bad moves among thousands, and the run is over
  // in a few batches, so its instances come back soon.
  pe.miss_tabu_batches = 2;
  // Power swaps are many and each spends little slack, so a batch takes far
  // more of them than a setup batch.
  pe.max_batch_cap = 8192;
  // start() records no crit-path load pins, so every side load weighs fully.
  policy_config_.fanin_side_offpath_weight = 1.0f;
  // No RSZ-2024 warning on every repair_power pass.
  is_experimental = false;
}

bool PowerPolicy::start()
{
  if (!SetupPolicy::start()) {
    return false;
  }
  // Avoid expanding PathExpanded for 100% of constrained endpoints on every
  // batch in collectBatchEndpoints() -> target_collector_->init(sta::INF).
  target_collector_->setRecordCritPathLoadPins(false);
  start_contract_ = measureContract();
  if (config_.power_entry_contract != nullptr) {
    const TimingContract& entry = *config_.power_entry_contract;
    if (config_.vt_budget_relaxed_setup) {
      start_contract_.hold_ws = entry.hold_ws;
      start_contract_.hold_tns = entry.hold_tns;
    } else {
      start_contract_ = entry;
    }
  }
  if (config_.vt_budget_ws.has_value()) {
    uniform_setup_floor_ = true;
    setBudgetFloor(0.0);
  }
  if (move_sequence_.empty()) {
    logger_->warn(utl::RSZ,
                  3263,
                  "repair_power found no higher-VT cells; nothing to do.");
    markRunComplete(false);
    return true;
  }
  vt_budget_.count(resizer_);
  if (!vt_budget_.lowering()) {
    power_estimator_.init();
  }
  return true;
}

void PowerPolicy::iterate()
{
  const int committed_before = committedMoves();
  const int batch_before = batchIndex();
  const int excess_before = vt_budget_.excess();
  const double floor_loss_before = budget_floor_loss_;
  batch_saved_ = 0.0f;
  SetupPolicy::iterate();
  vt_budget_.count(resizer_);
  if (config_.verbose && batchIndex() > batch_before) {
    const bool lowering = vt_budget_.lowering();
    logger_->report(
        "{} batch {:4}: kept {:6} moves, {:7} in total, {} missed{}",
        lowering ? "VT budget" : "Power",
        batchIndex(),
        committedMoves() - committed_before,
        committedMoves(),
        checkpointMisses(),
        lowering ? "" : fmt::format(", saved {:.3e} W", batch_saved_));
  }
  // A missed batch is the miss rules' to judge, not the stall rule's.
  if (converged_ || checkpointMisses() > 0) {
    return;
  }
  if (vt_budget_.lowering()) {
    if (vt_budget_.met()) {
      markRunComplete(false);
      return;
    }
    // startTailOrFinish() lowered the floor already: run a batch there first.
    if (budget_floor_loss_ > floor_loss_before) {
      vt_budget_stalls_ = 0;
      return;
    }
    const int committed_in_batch = committedMoves() - committed_before;
    const int excess_drop = excess_before - vt_budget_.excess();
    const int expected_drop
        = std::min(excess_before, std::max(1, last_batch_cap_));
    const bool capped_or_saturated
        = (committed_in_batch >= last_batch_cap_ && last_batch_cap_ > 0)
          || last_batch_group_saturated_;
    if (capped_or_saturated && excess_drop > 0) {
      vt_budget_stalls_ = 0;
      return;
    }
    if (excess_drop <= kStallRatio * expected_drop) {
      ++vt_budget_stalls_;
      if (excess_drop == 0 || vt_budget_stalls_ >= kVtBudgetStallBatches) {
        vt_budget_stalls_ = 0;
        if (!lowerBudgetFloor()) {
          markRunComplete(false);
        }
      }
    } else {
      vt_budget_stalls_ = 0;
    }
    return;
  }

  total_saved_ += batch_saved_;
  saved_window_.push_back(batch_saved_);
  if (saved_window_.size() > kStallBatches) {
    saved_window_.pop_front();
  }
  const float window_saved
      = std::accumulate(saved_window_.begin(), saved_window_.end(), 0.0f);
  if (saved_window_.size() == kStallBatches
      && window_saved <= kStallRatio * total_saved_) {
    markRunComplete(false);
  }
}

size_t PowerPolicy::collectBatchEndpoints(size_t& failing_endpoint_count)
{
  power_estimator_.clear();
  slew_headroom_.clear();
  batch_metrics_.clear();

  // Every constrained endpoint, worst slack first.
  target_collector_->init(sta::INF);
  pre_batch_endpoints_ = target_collector_->getViolatingEndpoints();
  pre_batch_hold_endpoints_.clear();
  const sta::VertexSet& all_endpoints = sta_->endpoints();
  pre_batch_hold_endpoints_.reserve(all_endpoints.size());
  const sta::MinMax* min = sta::MinMax::min();
  for (sta::Vertex* vertex : all_endpoints) {
    const sta::Slack slack = sta_->slack(vertex, min);
    if (sta::fuzzyLess(sta::delayAsFloat(slack), sta::INF)) {
      pre_batch_hold_endpoints_.emplace_back(vertex->pin(), slack);
    }
  }
  savePreBatchSlews();

  collectSwappableDrivers();
  while (swappable_drivers_.empty() && lowerBudgetFloor()) {
    collectSwappableDrivers();
  }
  worst_paths_.clear();
  // PowerVtSwapStrategy reads slew checks.
  sta_->checkSlewsPreamble();

  failing_endpoint_count = swappable_drivers_.size();
  return failing_endpoint_count;
}

int PowerPolicy::adjustBatchCap(int batch_cap)
{
  if (vt_budget_.lowering()) {
    batch_cap = std::min(batch_cap, std::max(1, vt_budget_.excess()));
  }
  last_batch_cap_ = batch_cap;
  last_batch_group_saturated_ = false;
  return batch_cap;
}

void PowerPolicy::collectSwappableDrivers()
{
  for (sta::Mode* mode : sta_->modes()) {
    sta_->ensureClkNetwork(mode);
  }
  std::vector<std::pair<sta::Pin*, float>> drivers;
  std::unique_ptr<sta::LeafInstanceIterator> inst_iter(
      network_->leafInstanceIterator());
  while (inst_iter->hasNext()) {
    sta::Instance* inst = inst_iter->next();
    if (!resizer_.isEditableLogicStdCell(inst) || !canSwap(inst)) {
      continue;
    }
    const std::vector<sta::Pin*> inst_drivers
        = swappableDriverPins(resizer_, inst);
    // One pin per instance: its tightest non-clock output.
    sta::Pin* tightest_pin = nullptr;
    float min_room = sta::INF;
    float tightest_sort_key = sta::INF;
    for (sta::Pin* pin : inst_drivers) {
      sta::Vertex* vertex = graph_->pinDrvrVertex(pin);
      const float slack = sta::delayAsFloat(sta_->slack(vertex, max_));
      const float room
          = slack < sta::INF ? slack - swap_limits_.setup_floor : sta::INF;
      const float sort_key = uniform_setup_floor_ ? room : slack;
      if (tightest_pin == nullptr || room < min_room) {
        tightest_pin = pin;
        min_room = room;
        tightest_sort_key = sort_key;
      }
    }
    if (tightest_pin != nullptr && min_room > 0.0f) {
      drivers.emplace_back(tightest_pin, tightest_sort_key);
    }
  }
  std::ranges::stable_sort(drivers, [](const auto& a, const auto& b) {
    return a.second > b.second;
  });
  swappable_drivers_.clear();
  for (const auto& [pin, slack] : drivers) {
    swappable_drivers_.push_back(pin);
  }
}

void PowerPolicy::setBudgetFloor(const double loss)
{
  if (!config_.vt_budget_ws.has_value()) {
    return;
  }
  budget_floor_loss_ = loss;
  const float period = referencePeriod();
  const float below = period < sta::INF ? loss / 100.0 * period : 0.0f;
  const float floor = std::min(*config_.vt_budget_ws,
                               static_cast<float>(config_.setup_slack_margin))
                      - below;
  swap_limits_.setup_floor = floor;
  const sta::Unit* time_unit = sta_->units()->timeUnit();
  logger_->info(utl::RSZ,
                3267,
                "VT budget: every endpoint may fall to setup slack {}{}.",
                time_unit->asString(floor),
                time_unit->scaleAbbrevSuffix());
}

bool PowerPolicy::lowerBudgetFloor()
{
  const float period = referencePeriod();
  if (!config_.vt_budget_ws.has_value() || budget_floor_loss_ >= 100.0
      || period <= 0.0f || period >= sta::INF) {
    return false;
  }
  // Fine steps first, then half again each time.
  setBudgetFloor(
      budget_floor_loss_ == 0.0
          ? 1.0
          : std::min(100.0,
                     std::max(budget_floor_loss_ + 1.0,
                              std::round(budget_floor_loss_ * 1.5))));
  // The room grew, so previously rejected, tabued, and excluded swaps may fit.
  rejected_.clear();
  resetRetryState();
  vt_budget_stalls_ = 0;
  return true;
}

void PowerPolicy::startTailOrFinish(const char* reason)
{
  if (vt_budget_.lowering() && !vt_budget_.met() && lowerBudgetFloor()) {
    return;
  }
  SetupPolicy::startTailOrFinish(reason);
}

bool PowerPolicy::canSwap(const sta::Instance* inst) const
{
  sta::LibertyCell* from = network_->libertyCell(inst);
  return std::ranges::any_of(higherVtCells(resizer_, from),
                             [&](const sta::LibertyCell* cell) {
                               return !isRejected(rejected_, inst, cell)
                                      && vt_budget_.admits(from, cell);
                             });
}

std::vector<Target> PowerPolicy::collectTargets(
    const size_t begin_endpoint,
    const size_t end_endpoint,
    std::unordered_set<sta::Pin*>& visited_pins) const
{
  std::vector<Target> targets;
  for (size_t index = begin_endpoint; index < end_endpoint; ++index) {
    sta::Pin* pin = swappable_drivers_[index];
    if (visited_pins.insert(pin).second) {
      Target target = instanceTarget(pin);
      if (target.driver_pin != nullptr) {
        target.fanout = targetFanout(target);
        targets.push_back(target);
      }
    }
  }
  return targets;
}

Target PowerPolicy::instanceTarget(sta::Pin* driver_pin) const
{
  sta::Vertex* vertex = graph_->pinDrvrVertex(driver_pin);
  const sta::Path* path = driverPath(sta_, vertex);
  if (path == nullptr) {
    return {};
  }
  const sta::PathExpanded expanded(path, sta_);
  if (expanded.size() == 0) {
    return {};
  }
  const size_t index = expanded.size() - 1;
  if (index < expanded.startIndex()
      || expanded.path(index)->pin(sta_) != driver_pin) {
    return {};
  }
  return makePathDriverTarget(path,
                              expanded,
                              static_cast<int>(index),
                              sta_->slack(vertex, max_),
                              resizer_);
}

const std::vector<sta::Vertex*>& PowerPolicy::worstPathDrivers(
    sta::Vertex* driver) const
{
  const auto memo = worst_paths_.find(driver);
  if (memo != worst_paths_.end()) {
    return memo->second;
  }
  std::vector<sta::Vertex*>& drivers = worst_paths_[driver];
  if (const sta::Path* path = sta_->vertexWorstSlackPath(driver, max_)) {
    const sta::PathExpanded expanded(path, sta_);
    for (size_t i = expanded.startIndex(); i < expanded.size(); ++i) {
      sta::Vertex* vertex = expanded.path(i)->vertex(sta_);
      if (vertex->isDriver(network_)) {
        drivers.push_back(vertex);
      }
    }
  }
  if (drivers.empty() || drivers.back() != driver) {
    drivers.push_back(driver);
  }

  // The edges STA times forward raise the level, so the walk ends on a
  // combinational loop too.
  const sta::SearchPred* pred = sta_->search()->evalPred();
  sta::Vertex* vertex = driver;
  while (!sta_->search()->isEndpoint(vertex)) {
    sta::Vertex* next = nullptr;
    float next_slack = sta::INF;
    sta::VertexOutEdgeIterator edge_iter(vertex, graph_);
    while (edge_iter.hasNext()) {
      sta::Edge* edge = edge_iter.next();
      sta::Vertex* to = edge->to(graph_);
      if (to->level() <= vertex->level() || !pred->searchThru(edge)) {
        continue;
      }
      const float slack = sta::delayAsFloat(sta_->slack(to, max_));
      if (slack < next_slack) {
        next = to;
        next_slack = slack;
      }
    }
    if (next == nullptr) {
      break;
    }
    vertex = next;
    if (vertex->isDriver(network_)) {
      drivers.push_back(vertex);
    }
  }
  return drivers;
}

void PowerPolicy::selectMoveSequence()
{
  move_sequence_.clear();
  if (moveEnabled(MoveType::kVtSwap)) {
    move_sequence_.push_back(MoveType::kVtSwap);
  }
}

void PowerPolicy::buildMoveGenerators(const std::vector<MoveType>& move_types,
                                      const GeneratorContext& context)
{
  move_generators_.clear();
  for (const MoveType type : move_types) {
    if (type == MoveType::kVtSwap) {
      auto strategy = std::make_unique<PowerVtSwapStrategy>(
          power_estimator_, rejected_, vt_budget_, slew_headroom_);
      move_generators_.push_back(
          std::make_unique<CellSwapGenerator>(context, std::move(strategy)));
    }
  }
}

SideSlackRules PowerPolicy::targetSideSlackRules() const
{
  SideSlackRules rules = OptimizationPolicy::targetSideSlackRules();
  rules.side_slack_floor
      = std::min(rules.side_slack_floor, swap_limits_.setup_floor);
  return rules;
}

TimingContract PowerPolicy::measureContract() const
{
  const sta::MinMax* min = sta::MinMax::min();
  return {
      .setup_ws = sta_->worstSlack(max_),
      .setup_tns = sta_->totalNegativeSlack(max_),
      .hold_ws = sta_->worstSlack(min),
      .hold_tns = sta_->totalNegativeSlack(min),
  };
}

namespace {

// Floor-dependent rejects (side slack floor, dual-RF, sequential setup)
// may clear if the active floor opens up or timing shifts during the run.
bool staysRejected(const std::string_view reason)
{
  return reason != failReasonName(FailReason::kSideSlackFloorViolation)
         && reason != failReasonName(FailReason::kDualRfNonImproving)
         && reason != "sequential_setup_violation";
}

// Float arrivals near 1 ns round at ~0.1 fs, and a re-estimated net moves
// an untouched path by a few of those.
constexpr float kSlackNoise = 1e-15f;

bool wsKept(const sta::Slack ws, const sta::Slack start, const float margin)
{
  return std::min(sta::delayAsFloat(ws) - margin, 0.0f)
         >= std::min(sta::delayAsFloat(start) - margin, 0.0f) - kSlackNoise;
}

bool tnsKept(const sta::Slack tns,
             const sta::Slack start,
             const float tolerance)
{
  return !sta::fuzzyLess(sta::delayAsFloat(tns),
                         sta::delayAsFloat(start) * (1.0f + tolerance));
}

}  // namespace

bool PowerPolicy::setupKept(const TimingContract& now) const
{
  if (uniform_setup_floor_) {
    return brokenEndpoints(now, max_).empty();
  }
  return wsKept(
             now.setup_ws, start_contract_.setup_ws, config_.setup_slack_margin)
         && tnsKept(now.setup_tns, start_contract_.setup_tns, kTnsTolerance);
}

bool PowerPolicy::holdKept(const TimingContract& now) const
{
  return wsKept(now.hold_ws, start_contract_.hold_ws, config_.hold_slack_margin)
         && tnsKept(now.hold_tns, start_contract_.hold_tns, kTnsTolerance);
}

bool PowerPolicy::acceptsBatch(sta::Slack, sta::Slack) const
{
  const TimingContract now = measureContract();
  return setupKept(now) && holdKept(now);
}

std::vector<sta::Vertex*> PowerPolicy::brokenEndpoints(
    const TimingContract& now,
    const sta::MinMax* min_max) const
{
  const bool hold = min_max == sta::MinMax::min();
  if (!hold && uniform_setup_floor_) {
    std::vector<sta::Vertex*> broken;
    for (const auto& [pin, before] : pre_batch_endpoints_) {
      sta::Vertex* vertex = graph_->pinLoadVertex(pin);
      if (vertex != nullptr
          && sta::delayAsFloat(sta_->slack(vertex, max_))
                 < swap_limits_.setup_floor - kSlackNoise) {
        broken.push_back(vertex);
      }
    }
    return broken;
  }
  const float margin
      = hold ? config_.hold_slack_margin : config_.setup_slack_margin;
  const float ws_bound
      = std::min(sta::delayAsFloat(hold ? start_contract_.hold_ws
                                        : start_contract_.setup_ws)
                     - margin,
                 0.0f);
  float excess = sta::delayAsFloat(hold ? start_contract_.hold_tns
                                        : start_contract_.setup_tns)
                     * (1.0f + kTnsTolerance)
                 - sta::delayAsFloat(hold ? now.hold_tns : now.setup_tns);
  std::vector<sta::Vertex*> broken;
  std::vector<std::pair<float, sta::Vertex*>> drops;
  for (const auto& [pin, before] :
       hold ? pre_batch_hold_endpoints_ : pre_batch_endpoints_) {
    sta::Vertex* vertex = graph_->pinLoadVertex(pin);
    if (vertex == nullptr) {
      continue;
    }
    const float after = sta::delayAsFloat(sta_->slack(vertex, min_max));
    const float drop
        = std::min(sta::delayAsFloat(before), 0.0f) - std::min(after, 0.0f);
    if (std::min(after - margin, 0.0f) < ws_bound - kSlackNoise) {
      broken.push_back(vertex);
      excess -= std::max(drop, 0.0f);
    } else if (drop > 0.0f) {
      drops.emplace_back(drop, vertex);
    }
  }

  std::ranges::stable_sort(
      drops, std::greater{}, [](const auto& drop) { return drop.first; });
  for (const auto& [drop, vertex] : drops) {
    if (excess <= 0.0f) {
      break;
    }
    broken.push_back(vertex);
    excess -= drop;
  }
  return broken;
}

namespace {

// Adds the move of inst to into; true when inst has one.
bool addMove(const InstMoves& moves,
             const sta::Instance* inst,
             std::unordered_set<MoveCandidate*>& into)
{
  const auto move = moves.find(inst);
  if (move == moves.end()) {
    return false;
  }
  into.insert(move->second);
  return true;
}

void addNetMoves(const sta::Network* network,
                 const InstMoves& moves,
                 const sta::Net* net,
                 std::unordered_set<MoveCandidate*>& into)
{
  if (net == nullptr) {
    return;
  }
  std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
      network->connectedPinIterator(net));
  while (pin_iter->hasNext()) {
    addMove(moves, network->instance(pin_iter->next()), into);
  }
}

}  // namespace

void PowerPolicy::addPathMoves(sta::Vertex* endpoint,
                               const InstMoves& moves,
                               std::unordered_set<MoveCandidate*>& on_path,
                               std::unordered_set<MoveCandidate*>& beside) const
{
  const sta::Path* path = sta_->vertexWorstSlackPath(endpoint, max_);
  if (path == nullptr) {
    return;
  }
  // A path through a transparent latch starts at its D pin, which the moves
  // on the worst path to that pin delay too.
  sta::PathExpanded expanded(path, sta_);
  visitPathSegments(
      path, expanded, sta_, [&](const sta::Path*, sta::PathExpanded& segment) {
        for (size_t i = segment.startIndex(); i < segment.size(); ++i) {
          const sta::Pin* pin = segment.path(i)->pin(sta_);
          const sta::Instance* inst = network_->instance(pin);
          if (inst == network_->topInstance()) {
            continue;
          }
          addMove(moves, inst, on_path);
          const bool driver = network_->isDriver(pin);
          const sta::LibertyCell* cell = network_->libertyCell(inst);
          if (!driver && (cell == nullptr || !cell->isSequential())) {
            continue;
          }
          if (driver) {
            addNetMoves(network_, moves, network_->net(pin), beside);
          }
          std::unique_ptr<sta::InstancePinIterator> pin_iter(
              network_->pinIterator(inst));
          while (pin_iter->hasNext()) {
            const sta::Pin* inst_pin = pin_iter->next();
            if (network_->isLoad(inst_pin)
                && (driver || isClockInAnyMode(sta_, inst_pin))) {
              addNetMoves(network_, moves, network_->net(inst_pin), beside);
            }
          }
        }
        return false;
      });
}

std::array<float, 2> PowerPolicy::maxSlews(sta::Vertex* vertex) const
{
  std::array<float, 2> slews{-sta::INF, -sta::INF};
  for (const sta::Scene* scene : sta_->scenes()) {
    const sta::DcalcAPIndex ap = scene->dcalcAnalysisPtIndex(max_);
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      slews[rf->index()] = std::max(
          slews[rf->index()], sta::delayAsFloat(graph_->slew(vertex, rf, ap)));
    }
  }
  return slews;
}

void PowerPolicy::savePreBatchSlews()
{
  sta::VertexId max_id = 0;
  sta::VertexIterator id_iter(graph_);
  while (id_iter.hasNext()) {
    max_id = std::max(max_id, graph_->id(id_iter.next()));
  }
  pre_batch_slews_.assign(max_id + 1, {sta::INF, sta::INF});
  sta::VertexIterator vertex_iter(graph_);
  while (vertex_iter.hasNext()) {
    sta::Vertex* vertex = vertex_iter.next();
    pre_batch_slews_[graph_->id(vertex)] = maxSlews(vertex);
  }
}

namespace {

// True when load's swapped instance grew input capacitance in any scene.
bool loadCapGrew(
    const sta::Network* network,
    const sta::dbSta* sta,
    const sta::MinMax* max,
    const sta::Pin* load,
    const std::unordered_map<const sta::Instance*, const sta::LibertyCell*>&
        before_cells)
{
  const sta::LibertyPort* port = network->libertyPort(load);
  const auto it = before_cells.find(network->instance(load));
  if (port == nullptr || it == before_cells.end()) {
    return false;
  }
  const sta::LibertyPort* before = it->second->findLibertyPort(port->name());
  if (before == nullptr) {
    return false;
  }
  for (sta::Scene* scene : sta->scenes()) {
    const sta::LibertyPort* cur_p = port->scenePort(scene, max);
    const sta::LibertyPort* old_p = before->scenePort(scene, max);
    if (cur_p == nullptr) {
      cur_p = port;
    }
    if (old_p == nullptr) {
      old_p = before;
    }
    if (cur_p->capacitance() > old_p->capacitance()) {
      return true;
    }
  }
  return false;
}

}  // namespace

void PowerPolicy::addSlewSources(
    const std::vector<sta::Vertex*>& endpoints,
    const InstMoves& moves,
    const std::unordered_map<const sta::Instance*, const SwapRecord*>&
        swap_by_inst,
    std::unordered_set<MoveCandidate*>& sources) const
{
  std::unordered_map<const sta::Instance*, const sta::LibertyCell*>
      before_cells;
  before_cells.reserve(swap_by_inst.size());
  for (const auto& [inst, swap] : swap_by_inst) {
    if (!swap->reverted) {
      before_cells[inst] = swap->before_cell;
    }
  }
  const auto slew_grew = [&](sta::Vertex* vertex) {
    const size_t id = graph_->id(vertex);
    if (id >= pre_batch_slews_.size()) {
      return false;
    }
    const std::array<float, 2> now = maxSlews(vertex);
    const std::array<float, 2>& before = pre_batch_slews_[id];
    return now[0] > before[0] + kSlackNoise || now[1] > before[1] + kSlackNoise;
  };
  const auto add = [&](const sta::Pin* pin) {
    return addMove(moves, network_->instance(pin), sources);
  };

  // One walk from all broken paths.
  std::unordered_set<sta::Vertex*> path_vertices;
  std::unordered_set<sta::Vertex*> seen;
  std::vector<sta::Vertex*> stack;
  for (sta::Vertex* endpoint : endpoints) {
    const sta::Path* path = sta_->vertexWorstSlackPath(endpoint, max_);
    if (path == nullptr) {
      continue;
    }
    const sta::PathExpanded expanded(path, sta_);
    for (size_t i = 0; i < expanded.size(); ++i) {
      sta::Vertex* vertex = expanded.path(i)->vertex(sta_);
      path_vertices.insert(vertex);
      if (slew_grew(vertex) && seen.insert(vertex).second) {
        stack.push_back(vertex);
      }
    }
  }
  while (!stack.empty()) {
    sta::Vertex* vertex = stack.back();
    stack.pop_back();
    const sta::Pin* pin = vertex->pin();
    if (vertex->isDriver(network_)) {
      // Swapped loads on every net the walk reaches.
      std::unique_ptr<sta::PinConnectedPinIterator> pin_iter(
          network_->connectedPinIterator(pin));
      while (pin_iter->hasNext()) {
        const sta::Pin* load = pin_iter->next();
        if (load != pin && network_->isLoad(load)
            && loadCapGrew(network_, sta_, max_, load, before_cells)) {
          add(load);
        }
      }
      // An off-path driver only, so a path cell's side input does not blame
      // the path cell.
      if (!path_vertices.contains(vertex) && add(pin)) {
        continue;
      }
    }
    // A timing check does not carry slew.
    sta::VertexInEdgeIterator edge_iter(vertex, graph_);
    while (edge_iter.hasNext()) {
      sta::Edge* edge = edge_iter.next();
      sta::Vertex* from = edge->from(graph_);
      if (!edge->role()->isTimingCheck() && slew_grew(from)
          && seen.insert(from).second) {
        stack.push_back(from);
      }
    }
  }
}

void PowerPolicy::addHoldPathMoves(
    sta::Vertex* endpoint,
    const InstMoves& moves,
    std::unordered_set<MoveCandidate*>& culprits,
    std::unordered_set<MoveCandidate*>& beside) const
{
  const auto add_clock_siblings = [&](const sta::Instance* inst) {
    if (inst == nullptr || inst == network_->topInstance()) {
      return;
    }
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network_->pinIterator(inst));
    while (pin_iter->hasNext()) {
      const sta::Pin* inst_pin = pin_iter->next();
      if (isClockInAnyMode(sta_, inst_pin)) {
        addNetMoves(network_, moves, network_->net(inst_pin), beside);
      }
    }
  };

  const sta::Instance* capture_inst = network_->instance(endpoint->pin());
  addMove(moves, capture_inst, culprits);
  add_clock_siblings(capture_inst);

  const sta::Path* path
      = sta_->vertexWorstSlackPath(endpoint, sta::MinMax::min());
  if (path == nullptr) {
    return;
  }
  const sta::PathExpanded expanded(path, sta_);
  for (size_t i = expanded.startIndex(); i < expanded.size(); ++i) {
    const sta::Pin* pin = expanded.path(i)->pin(sta_);
    const sta::Instance* inst = network_->instance(pin);
    if (inst == network_->topInstance()) {
      continue;
    }
    addMove(moves, inst, culprits);
    if (i == expanded.startIndex()) {
      add_clock_siblings(inst);
    }
    if (network_->isDriver(pin)) {
      addNetMoves(network_, moves, network_->net(pin), beside);
    }
  }
}

PowerPolicy::BrokenPathMoves PowerPolicy::collectBrokenPathMoves(
    const TimingContract& now,
    const bool setup_failed,
    const bool hold_failed) const
{
  BrokenPathMoves broken_moves;
  if (!setup_failed && !hold_failed) {
    return broken_moves;
  }
  InstMoves moves;
  moves.reserve(batchCandidates().size());
  for (MoveCandidate* candidate : batchCandidates()) {
    moves[candidate->target().inst(resizer_)] = candidate;
  }
  if (setup_failed) {
    std::unordered_map<const sta::Instance*, const SwapRecord*> swap_by_inst;
    swap_by_inst.reserve(batchSwaps().size());
    for (const SwapRecord& swap : batchSwaps()) {
      swap_by_inst[swap.inst] = &swap;
    }
    const std::vector<sta::Vertex*> broken = brokenEndpoints(now, max_);
    broken_moves.broken_endpoints = broken.size();
    for (sta::Vertex* endpoint : broken) {
      addPathMoves(endpoint, moves, broken_moves.on_path, broken_moves.beside);
    }
    addSlewSources(broken, moves, swap_by_inst, broken_moves.slew_sources);
  }
  if (hold_failed) {
    for (sta::Vertex* endpoint : brokenEndpoints(now, sta::MinMax::min())) {
      addHoldPathMoves(
          endpoint, moves, broken_moves.hold_culprits, broken_moves.beside);
    }
  }
  return broken_moves;
}

std::vector<MoveCandidate*> PowerPolicy::findBatchCulprits(
    const sta::Slack pre_batch_wns,
    std::vector<MoveCandidate*>& spared)
{
  const TimingContract now = measureContract();
  const bool setup_failed = !setupKept(now);
  const bool hold_failed = !holdKept(now);
  const float side_floor
      = uniform_setup_floor_
            ? swap_limits_.setup_floor
            : std::min(static_cast<float>(config_.setup_slack_margin),
                       sta::delayAsFloat(pre_batch_wns));
  const auto side_broke
      = [&](const sta::Pin* pin) { return setupBelow(pin, side_floor); };
  const float hold_floor
      = std::min(static_cast<float>(config_.hold_slack_margin),
                 sta::delayAsFloat(start_contract_.hold_ws));

  const BrokenPathMoves broken
      = collectBrokenPathMoves(now, setup_failed, hold_failed);

  // The moves beside a path may be innocent, so they go back only when the
  // culprits alone do not restore the contract.
  std::vector<MoveCandidate*> culprits;
  std::vector<MoveCandidate*> lasting;
  for (MoveCandidate* candidate : batchCandidates()) {
    const Target& target = candidate->target();
    const bool slew_source = broken.slew_sources.contains(candidate);
    const bool hold_culprit = hold_failed
                              && (broken.hold_culprits.contains(candidate)
                                  || holdBelow(target, hold_floor));
    const bool broke = broken.on_path.contains(candidate) || slew_source
                       || hold_culprit
                       || (setup_failed
                           && (driverFell(target)
                               || std::ranges::any_of(
                                   candidate->guardedSidePins(), side_broke)));
    if (broke) {
      culprits.push_back(candidate);
      if (slew_source || hold_culprit || misestimated(*candidate)) {
        lasting.push_back(candidate);
      }
    } else if (broken.beside.contains(candidate)) {
      spared.push_back(candidate);
    }
  }
  if (culprits.empty()) {
    culprits = std::move(spared);
    spared.clear();
  }
  debugPrint(logger_,
             utl::RSZ,
             "repair_power",
             1,
             "batch {} missed: setup WS {:.6e} -> {:.6e}, {} culprits ({} "
             "rejected for the run) and {} spared of {} moves, {} broken "
             "endpoints",
             batchIndex(),
             sta::delayAsFloat(start_contract_.setup_ws),
             sta::delayAsFloat(now.setup_ws),
             culprits.size(),
             lasting.size(),
             spared.size(),
             batchCandidates().size(),
             broken.broken_endpoints);
  // A swap whose estimate was short, or whose slew growth reached a broken
  // path its estimate does not see, would break it again; the others broke
  // the contract together and come back after the tabu.  Culprits that cover
  // the batch are not salvaged.
  if (culprits.size() < batchCandidates().size()) {
    for (const MoveCandidate* culprit : lasting) {
      rejectSwap(*culprit);
    }
  }
  return culprits;
}

bool PowerPolicy::misestimated(const MoveCandidate& candidate) const
{
  const std::optional<float> slowdown = selfStageDelayDelta(candidate);
  const auto it = batch_metrics_.find(&candidate);
  const float cost = it != batch_metrics_.end() ? it->second.slack_cost : 0.0f;
  return !slowdown.has_value() || *slowdown > cost;
}

bool PowerPolicy::setupBelow(const sta::Pin* pin, const float floor) const
{
  sta::Vertex* vertex = pin != nullptr ? graph_->pinLoadVertex(pin) : nullptr;
  return vertex != nullptr
         && sta::fuzzyLess(sta::delayAsFloat(sta_->slack(vertex, max_)), floor);
}

bool PowerPolicy::driverFell(const Target& target) const
{
  sta::Vertex* vertex = graph_->pinDrvrVertex(target.driver_pin);
  if (vertex == nullptr) {
    return false;
  }
  const float slack = sta::delayAsFloat(sta_->slack(vertex, max_));
  return sta::fuzzyLess(slack, swap_limits_.setup_floor)
         && sta::fuzzyLess(slack, sta::delayAsFloat(target.slack));
}

bool PowerPolicy::holdBelow(const Target& target, const float floor) const
{
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network_->pinIterator(target.inst(resizer_)));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    for (sta::Vertex* vertex :
         {graph_->pinLoadVertex(pin), graph_->pinDrvrVertex(pin)}) {
      if (vertex != nullptr
          && sta::fuzzyLess(
              sta::delayAsFloat(sta_->slack(vertex, sta::MinMax::min())),
              floor)) {
        return true;
      }
    }
  }
  return false;
}

float PowerPolicy::candidatePowerGain(const MoveCandidate& candidate) const
{
  if (vt_budget_.lowering()) {
    return 0.0f;
  }
  const auto& swap = static_cast<const CellSwapCandidate&>(candidate);
  return power_estimator_.gain(swap.inst(), swap.candidateCell());
}

void PowerPolicy::noteBudgetReject(const MoveCandidate& candidate)
{
  const auto& swap = static_cast<const CellSwapCandidate&>(candidate);
  const sta::Instance* inst = swap.inst();
  const sta::LibertyCell* cell = network_->libertyCell(inst);
  BudgetReject& reject = budget_rejects_[inst];
  if (reject.from_cell != cell) {
    reject = {.from_cell = cell, .gain = 0.0f};
  }
  reject.gain = std::max(reject.gain, candidatePowerGain(candidate));
}

void PowerPolicy::finish()
{
  SetupPolicy::finish();
  // The power the slack budget left: instances still on the cell a budget
  // reject would have left.  Summed in hash order, so in double for printed
  // digits that do not change from run to run.
  double left = 0.0;
  size_t stayed = 0;
  for (const auto& [inst, reject] : budget_rejects_) {
    if (network_->libertyCell(inst) == reject.from_cell) {
      left += reject.gain;
      ++stayed;
    }
  }
  debugPrint(logger_,
             utl::RSZ,
             "repair_power",
             1,
             "slack budget left {:.3e} W on {} instances ({:.1f}% of the "
             "{:.3e} W saved); {} more instances swapped after their reject",
             left,
             stayed,
             total_saved_ > 0.0f ? 100.0f * left / total_saved_ : 0.0f,
             total_saved_,
             budget_rejects_.size() - stayed);
}

void PowerPolicy::selectBatch(BatchPool& pool, const int batch_cap)
{
  last_batch_cap_ = batch_cap;
  last_batch_group_saturated_ = false;
  batch_metrics_.clear();
  // The budgets turn some of the best scores away, so the selection takes
  // twice the cap and the cap applies to the admitted moves.
  for (const TargetEvaluation& evaluation : pool.evaluations) {
    for (size_t i = 0; i < evaluation.candidates.size(); ++i) {
      const Estimate& estimate = evaluation.estimates[i];
      if (!estimate.legal && staysRejected(estimate.reason)) {
        rejectSwap(*evaluation.candidates[i]);
        if (estimate.reason == PowerScorer::kBudgetReason) {
          noteBudgetReject(*evaluation.candidates[i]);
        }
      }
    }
  }
  SetupPolicy::selectBatch(pool, 2 * batch_cap);
  // The cost admitted at each driver, the admitted moves whose worst path
  // covers each driver, and what each admitted move has left to spend.
  std::unordered_map<sta::Vertex*, float> cost_at;
  std::unordered_map<sta::Vertex*, std::vector<size_t>> covering;
  std::vector<float> remaining;
  std::vector<size_t> admitted;
  // The VT budgets with the admitted swaps.
  VtBudgetCounts vt_budget = vt_budget_;
  for (const size_t index : pool.selection.evaluation_indices) {
    if (std::cmp_greater_equal(admitted.size(), batch_cap)) {
      break;
    }
    const TargetEvaluation& evaluation = pool.evaluations[index];
    const auto& candidate
        = static_cast<const CellSwapCandidate&>(evaluation.bestCandidate());
    const Target& target = candidate.target();
    sta::Vertex* driver = graph_->pinDrvrVertex(target.driver_pin);
    const std::vector<sta::Vertex*>& path = worstPathDrivers(driver);
    const float cost = evaluation.best_estimate.slack_cost;
    float spent = 0.0f;
    for (sta::Vertex* vertex : path) {
      const auto at = cost_at.find(vertex);
      if (at != cost_at.end()) {
        spent += at->second;
      }
    }
    const float limit
        = swap_limits_.slack_ratio
          * (sta::delayAsFloat(target.slack) - swap_limits_.setup_floor);
    if (spent + cost > limit) {
      continue;
    }
    std::vector<size_t>& covered_by = covering[driver];
    if (std::ranges::any_of(covered_by, [&](const size_t move) {
          return remaining[move] < cost;
        })) {
      continue;
    }
    const sta::LibertyCell* from = network_->libertyCell(candidate.inst());
    if (!vt_budget.admits(from, candidate.candidateCell())) {
      last_batch_group_saturated_ = true;
      continue;
    }
    vt_budget.move(from, candidate.candidateCell());
    for (const size_t move : covered_by) {
      remaining[move] -= cost;
    }
    cost_at[driver] += cost;
    const size_t move = remaining.size();
    remaining.push_back(limit - spent - cost);
    for (sta::Vertex* vertex : path) {
      covering[vertex].push_back(move);
    }
    batch_metrics_[&candidate] = {
        .slack_cost = cost,
        .power_gain = candidatePowerGain(candidate),
    };
    admitted.push_back(index);
  }
  pool.selection.evaluation_indices = std::move(admitted);
}

void PowerPolicy::updateTiming()
{
  resizer_.estimateParasitics()->finishIncrementalRoutes();
  SetupPolicy::updateTiming();
}

void PowerPolicy::rejectSwap(const MoveCandidate& candidate)
{
  const auto& swap = static_cast<const CellSwapCandidate&>(candidate);
  const sta::Instance* inst = swap.inst();
  if (!isRejected(rejected_, inst, swap.candidateCell())) {
    rejected_[inst].push_back(swap.candidateCell());
  }
}

void PowerPolicy::saveBatchCheckpoint(const sta::Slack wns,
                                      const sta::Slack tns)
{
  std::unordered_set<const MoveCandidate*> reverted;
  for (const SwapRecord& swap : batchSwaps()) {
    if (swap.reverted) {
      reverted.insert(swap.candidate);
    }
  }
  for (const MoveCandidate* candidate : batchCandidates()) {
    if (!reverted.contains(candidate)) {
      const auto it = batch_metrics_.find(candidate);
      if (it != batch_metrics_.end()) {
        batch_saved_ += it->second.power_gain;
      }
    }
  }
  SetupPolicy::saveBatchCheckpoint(wns, tns);
}

}  // namespace rsz
