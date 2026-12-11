// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/hold/HoldPolicy.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "engine/BatchEngine.hh"
#include "engine/BatchSelector.hh"
#include "engine/MoveCommitter.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizationPolicy.hh"
#include "engine/OptimizationPolicyConfig.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/PathGroupFilter.hh"
#include "engine/profile/RepairSetupProfiler.hh"
#include "move/CellSwap.hh"
#include "move/HoldBufferCandidate.hh"
#include "move/HoldBufferGenerator.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "policy/hold/HoldPathGroupScope.hh"
#include "policy/hold/HoldScorer.hh"
#include "policy/hold/HoldSlowdownStrategy.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/StaState.hh"

namespace rsz {

namespace {

constexpr float kSlackNoise = 1.0e-15f;

struct DriverLoadKey
{
  const sta::Pin* driver_pin{nullptr};
  const sta::Pin* load_pin{nullptr};

  bool operator==(const DriverLoadKey& other) const = default;
};

struct DriverLoadKeyHash
{
  size_t operator()(const DriverLoadKey& key) const noexcept
  {
    const size_t h1 = std::hash<const sta::Pin*>{}(key.driver_pin);
    const size_t h2 = std::hash<const sta::Pin*>{}(key.load_pin);
    return h1 ^ (h2 + 0x9e3779b9u + (h1 << 6) + (h1 >> 2));
  }
};

using HoldBudgetMap = std::unordered_map<const sta::Pin*, HoldEndpointBudget>;

struct HoldBatchBudgetState
{
  Resizer& resizer;
  const HoldScorer& scorer;
  bool allow_setup_violations{false};
  HoldBudgetMap& budgets;
  int& remaining_buffers;
};

OptimizationPolicyConfig makeHoldPolicyConfig()
{
  OptimizationPolicyConfig cfg
      = OptimizationPolicyConfig::forParallelEval(RepairEffort::kHigh);
  cfg.delay_estimation_levels = 1;
  cfg.sta_slew_bias = false;
  cfg.fanin_side_loss = true;
  cfg.fanin_side_offpath_weight = 1.0f;
  cfg.dual_rf_eval = true;
  // Hold checkpoint requires strict WNS non-degradation (no WNS tolerance),
  // and HoldBufferCandidate charges unbuffered sibling side paths against
  // side_slack_floor directly, so keep side_floor_margin = 0.0f for consistent
  // side-path rules on hold CellSwap moves.
  cfg.side_floor_margin = 0.0f;
  // Hold fixes are mostly local and independent across paths, so larger batch
  // caps reduce full-design timing updates on large hold-violating designs.
  cfg.parallel_eval.max_batch_cap = 2048;
  cfg.parallel_eval.eval_endpoint_factor = 1;
  cfg.parallel_eval.selector.min_score_ratio = 0.0f;
  cfg.parallel_eval.selector.wns_reserve_pct = 0;
  return cfg;
}

std::vector<BatchCandidate> makeHoldBatchCandidates(
    const std::vector<TargetEvaluation>& evaluations)
{
  std::vector<BatchCandidate> candidates;
  candidates.reserve(evaluations.size());
  for (size_t index = 0; index < evaluations.size(); ++index) {
    const TargetEvaluation& evaluation = evaluations[index];
    if (!evaluation.hasBestCandidate()
        || evaluation.best_estimate.score <= 0.0f) {
      continue;
    }
    const MoveCandidate& best = evaluation.bestCandidate();
    candidates.push_back({
        .evaluation_index = index,
        .local_score = evaluation.best_estimate.score,
        .priority_score = evaluation.best_estimate.score,
        .endpoint_slack = sta::delayAsFloat(best.target().slack),
        .impact = best.impact(),
    });
  }
  return candidates;
}

bool admitBufferCandidateWithBudget(const HoldBufferCandidate& buf_cand,
                                    HoldBatchBudgetState& state)
{
  if (buf_cand.bufferCount() > state.remaining_buffers) {
    return false;
  }
  struct EndpointLocalHeadroom
  {
    const sta::Pin* pin{nullptr};
    float setup_headroom{std::numeric_limits<float>::infinity()};
  };
  std::vector<EndpointLocalHeadroom> endpoints;
  std::unordered_map<const sta::Pin*, size_t> endpoint_indices;
  for (const HoldBufferLoadInfo* load : buf_cand.selectedLoads()) {
    for (const HoldCoveredEndpoint& ep : load->covered_endpoints) {
      if (ep.pin == nullptr) {
        continue;
      }
      const auto [it, inserted]
          = endpoint_indices.emplace(ep.pin, endpoints.size());
      if (inserted) {
        endpoints.push_back(
            {.pin = ep.pin, .setup_headroom = load->setup_headroom});
      } else {
        endpoints[it->second].setup_headroom = std::min(
            endpoints[it->second].setup_headroom, load->setup_headroom);
      }
    }
  }
  if (endpoints.empty()) {
    return false;
  }
  bool any_deficit_left = false;
  for (const EndpointLocalHeadroom& ep : endpoints) {
    const auto it = state.budgets.find(ep.pin);
    if (it == state.budgets.end()) {
      any_deficit_left = true;
      continue;
    }
    if (it->second.remaining_deficit > kSlackNoise) {
      any_deficit_left = true;
    }
    if (!state.allow_setup_violations
        && it->second.consumed_setup_delay + buf_cand.estimatedMaxDelay()
               >= ep.setup_headroom) {
      return false;
    }
  }
  if (!any_deficit_left) {
    return false;
  }
  state.remaining_buffers -= buf_cand.bufferCount();
  for (const EndpointLocalHeadroom& ep : endpoints) {
    if (const auto it = state.budgets.find(ep.pin); it != state.budgets.end()) {
      it->second.remaining_deficit -= buf_cand.estimatedMinDelay();
      it->second.consumed_setup_delay += buf_cand.estimatedMaxDelay();
    }
  }
  return true;
}

bool admitSlowdownCandidateWithBudget(const CellSwapCandidate& swap_cand,
                                      const Estimate& estimate,
                                      HoldBatchBudgetState& state)
{
  std::vector<const sta::Pin*> endpoints;
  const HoldSlowdownInput* input = swap_cand.target().hold_slowdown_input.get();
  if (input != nullptr && !input->covered_endpoints.empty()) {
    endpoints.reserve(input->covered_endpoints.size());
    for (const HoldCoveredEndpoint& ep : input->covered_endpoints) {
      if (ep.pin != nullptr) {
        endpoints.push_back(ep.pin);
      }
    }
  } else if (const sta::Pin* ep
             = swap_cand.target().violatedEndpointPin(state.resizer)) {
    endpoints.push_back(ep);
  }
  if (endpoints.empty()) {
    return true;
  }

  const float hold_gain = estimate.raw_gain.value_or(0.0f);
  const float setup_cost = estimate.slack_cost;
  const float remaining_setup_headroom
      = (!state.allow_setup_violations && setup_cost > 0.0f)
            ? state.scorer.slowdownRemainingSetupHeadroom(swap_cand)
            : std::numeric_limits<float>::infinity();
  bool any_deficit_left = false;
  for (const sta::Pin* ep_pin : endpoints) {
    const auto it = state.budgets.find(ep_pin);
    if (it == state.budgets.end()) {
      any_deficit_left = true;
      continue;
    }
    if (it->second.remaining_deficit > kSlackNoise) {
      any_deficit_left = true;
    }
    if (!state.allow_setup_violations && setup_cost > 0.0f
        && it->second.consumed_setup_delay >= remaining_setup_headroom) {
      return false;
    }
  }
  if (!any_deficit_left) {
    return false;
  }
  for (const sta::Pin* ep_pin : endpoints) {
    if (const auto it = state.budgets.find(ep_pin); it != state.budgets.end()) {
      it->second.remaining_deficit -= hold_gain;
      it->second.consumed_setup_delay += setup_cost;
    }
  }
  return true;
}

bool admitHoldCandidateWithBudget(MoveCandidate& candidate,
                                  const Estimate& estimate,
                                  HoldBatchBudgetState& state)
{
  if (const auto* buf_cand
      = dynamic_cast<const HoldBufferCandidate*>(&candidate)) {
    return admitBufferCandidateWithBudget(*buf_cand, state);
  }
  if (const auto* swap_cand
      = dynamic_cast<const CellSwapCandidate*>(&candidate)) {
    return admitSlowdownCandidateWithBudget(*swap_cand, estimate, state);
  }

  const sta::Pin* ep = candidate.target().violatedEndpointPin(state.resizer);
  const auto it = state.budgets.find(ep);
  if (it == state.budgets.end()) {
    return true;
  }
  if (it->second.remaining_deficit <= kSlackNoise) {
    return false;
  }
  it->second.remaining_deficit -= estimate.raw_gain.value_or(0.0f);
  return true;
}

}  // namespace

// === HoldPolicy =============================================================

HoldPolicy::HoldPolicy(Resizer& resizer,
                       MoveCommitter& committer,
                       OptimizationContext& setup_context,
                       const OptimizerRunConfig& config,
                       const bool allow_buffering)
    : BatchEngine(resizer,
                  committer,
                  setup_context,
                  config,
                  makeHoldPolicyConfig()),
      allow_buffering_(allow_buffering),
      scorer_(slowdown_cache_)
{
}

HoldPolicy::~HoldPolicy() = default;

bool HoldPolicy::start()
{
  OptimizationPolicy::start();
  min_ = sta::MinMax::min();
  resetBatchState();
  slowdown_cache_.clear();
  checkpoint_misses_ = 0;
  retry_batch_cap_ = 0;
  can_retry_temporary_tabu_ = false;
  max_buffer_count_ = computeMaxBufferCount();

  const HoldQor initial = measureQor();
  checkpoint_wns_ = initial.wns;
  checkpoint_tns_ = initial.tns;
  if (!sta::fuzzyLess(checkpoint_wns_, config_.hold_slack_margin)) {
    markRunComplete(true);
    return true;
  }

  resizer_.runRepairHoldPreamble();
  resizer_.invalidateClockTreePins();

  buildHoldGenerators();

  BatchSelectorConfig selector_cfg;
  selector_cfg.min_score_ratio = 0.0f;
  selector_cfg.wns_reserve_pct = 0;
  selector_cfg.slack_margin = static_cast<float>(config_.hold_slack_margin);
  batch_selector_ = std::make_unique<BatchSelector>(selector_cfg);

  startGeneratorPhase();

  pre_batch_wns_ = checkpoint_wns_;
  setup_guard_.init(resizer_,
                    static_cast<float>(config_.setup_slack_margin),
                    !config_.allow_setup_violations);
  setup_guard_.captureBaseline();
  pre_batch_state_dirty_ = false;

  return true;
}

void HoldPolicy::finish()
{
  violating_endpoints_.clear();
  driver_covered_endpoints_.clear();
  driver_load_endpoints_.clear();
  path_group_scope_.clear();
  slowdown_cache_.clear();
  if (auto* buf_gen = dynamic_cast<HoldBufferGenerator*>(
          findGenerator(MoveType::kHoldBuffer))) {
    buf_gen->setGroupSidePinSlacks(nullptr);
  }
  restoreBatchCheckpoint();
  finishBatchWorkers();
}

void HoldPolicy::buildHoldGenerators()
{
  move_generators_.clear();
  const GeneratorContext gen_ctx = makeGeneratorContext();
  // Register higher-VT swap before downsizing so equal-score ties keep the
  // zero-area VT swap over downsizing, matching single-stage priority order.
  if (!config_.skip_vt_swap) {
    move_generators_.push_back(std::make_unique<CellSwapGenerator>(
        gen_ctx, std::make_unique<HoldVtSwapStrategy>(slowdown_cache_)));
  }
  move_generators_.push_back(std::make_unique<CellSwapGenerator>(
      gen_ctx, std::make_unique<HoldSizeDownStrategy>(slowdown_cache_)));
  if (allow_buffering_ && !config_.skip_buffering && max_buffer_count_ > 0) {
    move_generators_.push_back(std::make_unique<HoldBufferGenerator>(gen_ctx));
  }
}

int HoldPolicy::computeMaxBufferCount() const
{
  if (config_.max_buffer_percent <= 0.0f) {
    return 0;
  }
  const int scaled
      = static_cast<int>(config_.max_buffer_percent
                         * static_cast<float>(network_->instanceCount()));
  return std::max(scaled, 100);
}

int HoldPolicy::remainingBufferBudget() const
{
  const int used = committer_.totalMoves(MoveType::kHoldBuffer);
  return std::max(0, max_buffer_count_ - used);
}

bool HoldPolicy::slowdownEnabled() const
{
  return generatorEnabled(MoveType::kVtSwap)
         || generatorEnabled(MoveType::kSizeDown);
}

bool HoldPolicy::generatorEnabled(const MoveType type) const
{
  if (type == MoveType::kVtSwap) {
    return !config_.skip_vt_swap && findGenerator(MoveType::kVtSwap) != nullptr;
  }
  if (type == MoveType::kSizeDown) {
    return findGenerator(MoveType::kSizeDown) != nullptr;
  }
  if (type == MoveType::kHoldBuffer) {
    if (!allow_buffering_ || config_.skip_buffering
        || remainingBufferBudget() <= 0) {
      return false;
    }
    const auto* buf_gen = dynamic_cast<const HoldBufferGenerator*>(
        findGenerator(MoveType::kHoldBuffer));
    return buf_gen != nullptr && buf_gen->hasBufferTiers();
  }
  return false;
}

bool HoldPolicy::generatorAllowed(const MoveGenerator& generator) const
{
  return generatorEnabled(generator.type());
}

void HoldPolicy::prewarmTargets(const std::vector<Target>& targets) const
{
  if (slowdownEnabled()) {
    prewarmTargetLibertyCaches(
        targets,
        /*prewarm_swappable_cells=*/true,
        /*prewarm_vt_equiv_cells=*/!config_.skip_vt_swap);
  }
}

void HoldPolicy::prepareTargets(std::vector<Target>& targets) const
{
  const ProfileScope profile("prepare");
  RepairSetupProfiler::event("targets_prepared", targets.size());
  const PathGroupFilter path_group(&resizer_);
  const bool filter_group_sides = path_group.enabled();
  const float hold_margin = static_cast<float>(config_.hold_slack_margin);
  if (filter_group_sides) {
    const auto* buf_gen = dynamic_cast<const HoldBufferGenerator*>(
        findGenerator(MoveType::kHoldBuffer));
    path_group_scope_.prepareForChunk(
        resizer_,
        path_group,
        targets,
        driver_covered_endpoints_,
        driver_load_endpoints_,
        buf_gen != nullptr ? buf_gen->bufferTiers() : nullptr,
        hold_margin);
  }
  if (!slowdownEnabled()) {
    return;
  }
  // Prepare MinMax::min() EstimatorContext only for slowdown-eligible drivers
  // (already classified once per unique driver pin in buildBatchCoverage()) so
  // buffer-only targets do not pay unnecessary delay-window construction.
  const bool has_side_floor = !sta::delayInf(pre_batch_wns_, sta_);
  const float side_slack_floor = sta::delayAsFloat(pre_batch_wns_);
  for (Target& target : targets) {
    if (target.driver_pin != nullptr
        && driver_covered_endpoints_.contains(target.driver_pin)) {
      prepareEstimatorContext(target);
      if (target.estimator_context.has_value()) {
        EstimatorContext& est_ctx = *target.estimator_context;
        if (has_side_floor) {
          est_ctx.side_slack_floor = side_slack_floor;
        }
        est_ctx.slack_margin = hold_margin;
        // Multi-input combinational cells' own non-selected inputs receive
        // the gate's own slowdown; do not charge them as uncompensated fanin
        // speedup side loads.
        est_ctx.skip_target_side_loads = true;
        if (filter_group_sides) {
          path_group_scope_.applyEstimatorScope(est_ctx, target.driver_pin);
        }
      }
    }
  }
}

bool HoldPolicy::finishIfNoHoldViolations()
{
  if (sta::fuzzyLess(checkpoint_wns_, config_.hold_slack_margin)) {
    return false;
  }
  markRunComplete(true);
  return true;
}

void HoldPolicy::stopAtCheckpoint()
{
  markRunComplete(false);
}

BatchEngine::BatchScope HoldPolicy::collectHoldScope()
{
  if (batchIndex() > 0) {
    prewarmStaForPrepareStage();
  }
  sta_->findRequireds();
  const PathGroupFilter path_group(&resizer_);
  if (pre_batch_state_dirty_) {
    setup_guard_.savePreBatchEndpoints();
    pre_batch_state_dirty_ = false;
  }

  violating_endpoints_.clear();
  endpoint_budgets_.clear();
  const float hold_margin = static_cast<float>(config_.hold_slack_margin);

  const auto add_endpoint =
      [&](sta::Vertex* ep, const sta::Slack slack, sta::Path* path) {
        if (ep == nullptr) {
          return;
        }
        const sta::Pin* pin = ep->pin();
        if (sta_->isClock(pin, sta_->cmdMode()) && !ep->hasChecks()) {
          return;
        }
        if (sta::delayInf(slack, sta_) || !sta::fuzzyLess(slack, hold_margin)) {
          return;
        }
        violating_endpoints_.push_back({
            .pin = pin,
            .vertex = ep,
            .slack = slack,
            .path = path,
            .drivers = {},
        });
        endpoint_budgets_[pin] = {
            .remaining_deficit = hold_margin - sta::delayAsFloat(slack),
            .consumed_setup_delay = 0.0f,
        };
      };

  const sta::StaState* sta_state = resizer_.staState();
  if (path_group.enabled()) {
    for (const PathGroupFilter::GroupEndpointPath& entry :
         path_group.groupEndpointPaths(min_, hold_margin)) {
      add_endpoint(graph_->pinLoadVertex(entry.pin), entry.slack, entry.path);
    }
  } else {
    for (sta::Vertex* ep : sta_->endpoints()) {
      const sta::Slack slack
          = vertexCachedSlack(ep, nullptr, min_, nullptr, sta_state);
      if (!sta::delayInf(slack, sta_) && sta::fuzzyLess(slack, hold_margin)) {
        add_endpoint(ep, slack, sta_->vertexWorstSlackPath(ep, min_));
      }
    }
  }

  std::ranges::sort(violating_endpoints_,
                    [this](const HoldEndpoint& a, const HoldEndpoint& b) {
                      if (a.slack != b.slack) {
                        return a.slack < b.slack;
                      }
                      return graph_->id(a.vertex) < graph_->id(b.vertex);
                    });
  pre_batch_wns_ = !violating_endpoints_.empty()
                       ? violating_endpoints_.front().slack
                       : checkpoint_wns_;
  buildBatchCoverage(path_group.enabled());
  if (auto* buf_gen = dynamic_cast<HoldBufferGenerator*>(
          findGenerator(MoveType::kHoldBuffer))) {
    buf_gen->setSideSlackFloor(sta::delayInf(pre_batch_wns_, sta_)
                                   ? -std::numeric_limits<float>::infinity()
                                   : sta::delayAsFloat(pre_batch_wns_));
    buf_gen->setGroupSidePinSlacks(
        path_group.enabled() ? &path_group_scope_.sidePinSlacks() : nullptr);
  }

  int batch_cap = adaptiveBatchSize(violating_endpoints_.size(),
                                    policy_config_.parallel_eval.min_batch_cap,
                                    policy_config_.parallel_eval.max_batch_cap);
  if (retry_batch_cap_ > 0) {
    batch_cap = std::min(batch_cap, retry_batch_cap_);
  }
  return {
      .target_endpoints = violating_endpoints_.size(),
      .batch_cap = batch_cap,
  };
}

void HoldPolicy::buildBatchCoverage(const bool record_group_slacks)
{
  driver_covered_endpoints_.clear();
  driver_load_endpoints_.clear();
  path_group_scope_.clear();
  const bool slowdown_enabled = slowdownEnabled();
  const bool buffer_enabled = generatorEnabled(MoveType::kHoldBuffer);
  if (!slowdown_enabled && !buffer_enabled) {
    return;
  }

  constexpr uint8_t kSlowdownBit = 1u << 0;
  constexpr uint8_t kBufferBit = 1u << 1;

  const float hold_margin = static_cast<float>(config_.hold_slack_margin);
  std::unordered_map<const sta::Pin*, uint8_t> driver_eligibility;
  std::unordered_map<DriverLoadKey, size_t, DriverLoadKeyHash> load_ep_indices;
  std::unordered_set<const sta::Pin*> first_ep_pins;
  std::unordered_set<const sta::Pin*> ep_seen_pins;
  for (HoldEndpoint& ep : violating_endpoints_) {
    if (ep.path == nullptr) {
      continue;
    }
    const float ep_slack_f = sta::delayAsFloat(ep.slack);
    const float ep_deficit = std::max(0.0f, hold_margin - ep_slack_f);
    ep_seen_pins.clear();
    sta::PathExpanded expanded(ep.path, sta_);
    const int path_len = static_cast<int>(expanded.size());
    for (int idx = static_cast<int>(expanded.startIndex()); idx < path_len;
         ++idx) {
      const sta::Path* pt = expanded.path(idx);
      sta::Pin* pin = pt->pin(sta_);
      if (pin == nullptr) {
        continue;
      }
      if (record_group_slacks) {
        path_group_scope_.recordEndpointPathPin(pin, ep_slack_f);
      }
      if (idx + 1 >= path_len) {
        continue;
      }
      sta::Vertex* vertex = pt->vertex(sta_);
      if (vertex == nullptr || !vertex->isDriver(network_)) {
        continue;
      }
      auto [elig_it, elig_inserted] = driver_eligibility.emplace(pin, 0);
      if (elig_inserted && !resizer_.isClockTreeDriver(pin)) {
        uint8_t flags = 0;
        if (slowdown_enabled && isSlowdownEligibleDriver(pin, vertex)) {
          flags |= kSlowdownBit;
        }
        if (buffer_enabled && resizer_.okToBufferNet(pin)) {
          flags |= kBufferBit;
        }
        elig_it->second = flags;
      }
      const uint8_t flags = elig_it->second;
      if (record_group_slacks && (flags & kSlowdownBit) != 0) {
        path_group_scope_.recordDriverRfSlack(
            pin, pt->transition(sta_), ep_slack_f);
      }
      if (flags == 0 || !ep_seen_pins.insert(pin).second) {
        continue;
      }
      sta::Pin* load_pin = expanded.path(idx + 1)->pin(sta_);
      if (first_ep_pins.insert(pin).second) {
        ep.drivers.push_back({
            .driver_path = pt,
            .driver_pin = pin,
            .load_pin = load_pin,
            .path_index = idx,
        });
      }
      if ((flags & kSlowdownBit) != 0) {
        driver_covered_endpoints_[pin].push_back(
            {.pin = ep.pin, .hold_deficit = ep_deficit});
      }
      if ((flags & kBufferBit) != 0 && load_pin != nullptr) {
        auto& load_entries = driver_load_endpoints_[pin];
        const auto [it, inserted] = load_ep_indices.emplace(
            DriverLoadKey{.driver_pin = pin, .load_pin = load_pin},
            load_entries.size());
        if (inserted) {
          load_entries.push_back({.load_pin = load_pin});
        }
        load_entries[it->second].endpoints.push_back(
            {.pin = ep.pin, .hold_deficit = ep_deficit});
      }
    }
  }
}

bool HoldPolicy::isSlowdownEligibleDriver(const sta::Pin* pin,
                                          sta::Vertex* vertex)
{
  sta::Instance* inst = network_->instance(pin);
  if (!resizer_.isEditableLogicStdCell(inst) || resizer_.isFixed(inst)) {
    return false;
  }
  sta::LibertyCell* cell = network_->libertyCell(inst);
  if (cell == nullptr || !resizer_.isSingleOutputCombinational(cell)) {
    return false;
  }
  const sta::LibertyPort* out_port = network_->libertyPort(pin);
  if (out_port == nullptr) {
    return false;
  }
  if (!slowdown_cache_.hasAnyOption(
          resizer_, config_, cell, out_port->name())) {
    return false;
  }
  if (!config_.allow_setup_violations) {
    const sta::Slack setup_slack = vertexCachedSlack(
        vertex, nullptr, max_, nullptr, resizer_.staState());
    if (!sta::delayInf(setup_slack, sta_)
        && sta::delayAsFloat(setup_slack)
               <= static_cast<float>(config_.setup_slack_margin)) {
      return false;
    }
  }
  return true;
}

std::vector<Target> HoldPolicy::collectTargets(
    const size_t begin_endpoint,
    const size_t end_endpoint,
    std::unordered_set<sta::Pin*>& visited_pins) const
{
  std::vector<Target> targets;
  const sta::StaState* sta_state = resizer_.staState();
  const size_t stop = std::min(end_endpoint, violating_endpoints_.size());
  for (size_t i = begin_endpoint; i < stop; ++i) {
    const HoldEndpoint& ep = violating_endpoints_[i];
    if (ep.path == nullptr || ep.drivers.empty()) {
      continue;
    }
    const sta::Pin* endpoint_pin = ep.path->pin(sta_state);
    const sta::Scene* scene = ep.path->scene(sta_state);
    const sta::MinMax* min_max = ep.path->minMax(sta_state);
    for (const HoldPathDriverHit& hit : ep.drivers) {
      if (!visited_pins.insert(hit.driver_pin).second) {
        continue;
      }
      Target target;
      target.views = kPathDriverView;
      target.endpoint_path = ep.path;
      target.endpoint_pin = endpoint_pin;
      target.violated_endpoint_pin = ep.pin;
      target.driver_path = hit.driver_path;
      target.driver_rf = hit.driver_path->transition(sta_state);
      target.scene = scene;
      target.min_max = min_max;
      target.driver_pin = hit.driver_pin;
      target.load_pin = hit.load_pin;
      target.path_index = hit.path_index;
      target.slack = ep.slack;
      if (network_->instance(hit.driver_pin) != nullptr) {
        target.views |= kInstanceView;
      }
      target.fanout = targetFanout(target);
      if (const auto it = driver_covered_endpoints_.find(hit.driver_pin);
          it != driver_covered_endpoints_.end()) {
        target.hold_covered_endpoints = it->second;
      }
      if (const auto it = driver_load_endpoints_.find(hit.driver_pin);
          it != driver_load_endpoints_.end()) {
        target.hold_load_endpoints = it->second;
      }
      targets.push_back(std::move(target));
    }
  }
  return targets;
}

void HoldPolicy::selectBatch(BatchPool& pool, const int batch_cap)
{
  pool.candidates = makeHoldBatchCandidates(pool.evaluations);
  HoldBudgetMap budgets = endpoint_budgets_;
  int remaining_buffers = remainingBufferBudget();
  HoldBatchBudgetState state{
      .resizer = resizer_,
      .scorer = scorer_,
      .allow_setup_violations = config_.allow_setup_violations,
      .budgets = budgets,
      .remaining_buffers = remaining_buffers,
  };
  const BatchSelector::AdmissionGuard guard
      = [&](const BatchCandidate& candidate) {
          TargetEvaluation& eval = pool.evaluations[candidate.evaluation_index];
          return admitHoldCandidateWithBudget(
              eval.bestCandidate(), eval.best_estimate, state);
        };
  pool.selection = batch_selector_->select(
      pool.candidates, batch_cap, /*reserve_worst=*/false, guard);
}

HoldQor measureHoldQor(Resizer& resizer,
                       const double hold_margin,
                       const bool respect_path_group)
{
  sta::dbSta* sta = resizer.sta();
  sta::Graph* graph = resizer.graph();
  const sta::MinMax* min_mm = sta::MinMax::min();
  const auto is_clock_tree_endpoint = [&](const sta::Vertex* ep) {
    return ep == nullptr
           || (sta->isClock(ep->pin(), sta->cmdMode()) && !ep->hasChecks());
  };

  const auto sum_violating_tns
      = [hold_margin](std::vector<std::pair<sta::VertexId, float>>& violating) {
          std::ranges::sort(
              violating, {}, &std::pair<sta::VertexId, float>::first);
          double tns = 0.0;
          for (const auto& [id, slack] : violating) {
            tns += static_cast<double>(slack) - hold_margin;
          }
          return static_cast<float>(tns);
        };

  const PathGroupFilter path_group(&resizer);
  if (respect_path_group && path_group.enabled()) {
    const float margin_f = static_cast<float>(hold_margin);
    const PathGroupFilter::GroupSlacks slacks
        = path_group.groupEndpointSlacks(min_mm, margin_f);
    sta::Slack wns = sta::INF;
    std::vector<std::pair<sta::VertexId, float>> violating;
    bool found_in_margin = false;
    for (const auto& [pin, slack] : slacks) {
      sta::Vertex* ep = graph->pinLoadVertex(pin);
      if (is_clock_tree_endpoint(ep) || sta::delayInf(slack, sta)) {
        continue;
      }
      wns = std::min(wns, slack);
      found_in_margin = true;
      if (sta::fuzzyLess(slack, hold_margin)) {
        violating.emplace_back(graph->id(ep), sta::delayAsFloat(slack));
      }
    }
    if (found_in_margin) {
      return {.wns = wns, .tns = sum_violating_tns(violating)};
    }
    if (const std::optional<PathGroupFilter::GroupWorst> worst
        = path_group.groupWorst(min_mm);
        worst.has_value()) {
      if (!is_clock_tree_endpoint(graph->pinLoadVertex(worst->endpoint))) {
        wns = worst->slack;
      } else {
        for (const auto& [pin, slack] :
             path_group.groupEndpointSlacks(min_mm, sta::INF)) {
          sta::Vertex* ep = graph->pinLoadVertex(pin);
          if (!is_clock_tree_endpoint(ep) && !sta::delayInf(slack, sta)) {
            wns = slack;
            break;
          }
        }
      }
    }
    return {.wns = wns, .tns = 0.0f};
  }

  sta->findRequireds();
  const sta::StaState* sta_state = resizer.staState();
  sta::Slack wns = sta::INF;
  std::vector<std::pair<sta::VertexId, float>> violating;
  for (sta::Vertex* ep : sta->endpoints()) {
    if (is_clock_tree_endpoint(ep)) {
      continue;
    }
    const sta::Slack slack
        = vertexCachedSlack(ep, nullptr, min_mm, nullptr, sta_state);
    if (sta::delayInf(slack, sta)) {
      continue;
    }
    wns = std::min(wns, slack);
    if (sta::fuzzyLess(slack, hold_margin)) {
      violating.emplace_back(graph->id(ep), sta::delayAsFloat(slack));
    }
  }
  return {.wns = wns, .tns = sum_violating_tns(violating)};
}

HoldQor HoldPolicy::measureQor() const
{
  return measureHoldQor(
      resizer_, config_.hold_slack_margin, /*respect_path_group=*/true);
}

bool HoldPolicy::acceptsBatch(const sta::Slack wns_after,
                              const sta::Slack tns_after) const
{
  const bool hold_improved = !sta::fuzzyLess(wns_after, checkpoint_wns_)
                             && !sta::fuzzyLess(tns_after, checkpoint_tns_)
                             && (sta::fuzzyLess(checkpoint_wns_, wns_after)
                                 || sta::fuzzyLess(checkpoint_tns_, tns_after));
  return hold_improved && setup_guard_.isKept();
}

void HoldPolicy::saveBatchCheckpoint(const sta::Slack wns, const sta::Slack tns)
{
  commitBatchJournal();
  checkpoint_wns_ = wns;
  checkpoint_tns_ = tns;
  pre_batch_state_dirty_ = true;
  checkpoint_misses_ = 0;
}

bool HoldPolicy::tryAcceptSalvagedBatch()
{
  const HoldQor after = measureQor();
  if (withinMaxUtilization() && acceptsBatch(after.wns, after.tns)) {
    RepairSetupProfiler::event("batches_salvaged");
    saveBatchCheckpoint(after.wns, after.tns);
    return true;
  }
  return false;
}

BatchEngine::SalvagePlan HoldPolicy::planSalvage(const sta::Slack pre_batch_wns,
                                                 const bool tns_regressed) const
{
  SalvagePlan plan;
  plan.reverts
      = findBatchCulprits(pre_batch_wns, plan.second_pass, tns_regressed);
  return plan;
}

std::vector<MoveCandidate*> HoldPolicy::findBatchCulprits(
    const sta::Slack pre_batch_wns,
    std::vector<MoveCandidate*>& spared,
    const bool tns_regressed) const
{
  const std::vector<MoveCandidate*>& candidates = batchCandidates();
  std::vector<bool> is_setup_culprit(candidates.size(), false);
  for (const size_t idx : setup_guard_.findCulprits(candidates)) {
    if (idx < is_setup_culprit.size()) {
      is_setup_culprit[idx] = true;
    }
  }

  std::vector<MoveCandidate*> culprits;
  std::vector<MoveCandidate*> victims;
  sta_->findRequireds();
  const sta::StaState* sta_state = resizer_.staState();
  const PathGroupFilter path_group(&resizer_);
  const float hold_margin = static_cast<float>(config_.hold_slack_margin);
  const PostBatchGroupCulprits group_culprits
      = HoldPathGroupScope::collectPostBatchCulprits(resizer_,
                                                     path_group,
                                                     candidates,
                                                     pre_batch_wns,
                                                     hold_margin,
                                                     tns_regressed);
  const auto endpoint_hold_slack = [&](const sta::Pin* pin, sta::Vertex* v) {
    if (!path_group.enabled()) {
      return vertexCachedSlack(v, nullptr, min_, nullptr, sta_state);
    }
    const auto it = group_culprits.slacks.find(pin);
    return it != group_culprits.slacks.end() ? it->second
                                             : sta::Slack(sta::INF);
  };

  for (size_t i = 0; i < candidates.size(); ++i) {
    MoveCandidate* candidate = candidates[i];
    bool culprit = is_setup_culprit[i];
    bool victim = false;

    if (!culprit) {
      const sta::Pin* ep = candidate->target().endpointPin(resizer_);
      sta::Vertex* ep_v = ep != nullptr ? graph_->pinLoadVertex(ep) : nullptr;
      if (ep_v != nullptr
          && sta::fuzzyLess(endpoint_hold_slack(ep, ep_v),
                            candidate->target().slack)) {
        culprit = true;
        const std::optional<float> self_delta = selfStageDelayDelta(*candidate);
        if (self_delta.has_value() && *self_delta <= 0.0f) {
          victim = true;
          culprit = false;
        }
      }
    }

    if (!culprit) {
      culprit = std::ranges::any_of(
          candidate->guardedSidePins(), [&](const sta::Pin* pin) {
            if (path_group.enabled()) {
              return group_culprits.broken_pins.contains(pin);
            }
            sta::Vertex* v = graph_->pinLoadVertex(pin);
            return v != nullptr
                   && sta::fuzzyLess(
                       vertexCachedSlack(v, nullptr, min_, nullptr, sta_state),
                       pre_batch_wns);
          });
    }

    if (!culprit && tns_regressed) {
      culprit = std::ranges::any_of(
          candidate->guardedSidePinSlacks(),
          [&](const std::pair<const sta::Pin*, float>& entry) {
            const sta::Pin* pin = entry.first;
            const float floor = std::isfinite(entry.second)
                                    ? std::min(entry.second, hold_margin)
                                    : hold_margin;
            if (path_group.enabled()) {
              const auto it = group_culprits.pin_min_slacks.find(pin);
              return it != group_culprits.pin_min_slacks.end()
                     && sta::fuzzyLess(it->second, floor);
            }
            sta::Vertex* v = graph_->pinLoadVertex(pin);
            return v != nullptr
                   && sta::fuzzyLess(
                       vertexCachedSlack(v, nullptr, min_, nullptr, sta_state),
                       floor);
          });
    }

    if (culprit) {
      culprits.push_back(candidate);
    } else if (victim) {
      victims.push_back(candidate);
    }
  }

  if (!victims.empty()) {
    if (culprits.empty()) {
      return victims;
    }
    spared = std::move(victims);
  }
  return culprits;
}

void HoldPolicy::updateRetryState(const bool saved, const int pre_salvage_moves)
{
  if (saved) {
    if (hasTemporaryTabu()) {
      can_retry_temporary_tabu_ = true;
    }
    if (retry_batch_cap_ > 0) {
      retry_batch_cap_ *= 2;
      if (retry_batch_cap_ >= policy_config_.parallel_eval.max_batch_cap) {
        retry_batch_cap_ = 0;
      }
    }
    return;
  }

  if (pre_salvage_moves > 1) {
    can_retry_temporary_tabu_ = true;
    retry_batch_cap_ = std::max(1, pre_salvage_moves / 2);
  } else if (retry_batch_cap_ > 0) {
    retry_batch_cap_ = 1;
  }
}

void HoldPolicy::iterate()
{
  if (converged_) {
    return;
  }

  beginBatch();
  if (finishIfNoHoldViolations()) {
    return;
  }
  if (!withinMaxUtilization()) {
    stopAtCheckpoint();
    return;
  }
  if (config_.max_iterations > 0 && batchIndex() >= config_.max_iterations) {
    stopAtCheckpoint();
    return;
  }
  if (!slowdownEnabled() && !generatorEnabled(MoveType::kHoldBuffer)) {
    stopAtCheckpoint();
    return;
  }

  BatchScope scope = collectHoldScope();
  if (scope.target_endpoints == 0) {
    markRunComplete(true);
    return;
  }

  BatchPool pool = evaluateTargets(scope);
  if (pool.selection.evaluation_indices.empty() && can_retry_temporary_tabu_
      && hasTemporaryTabu()) {
    // Remaining violating drivers are only blocked by temporary miss tabu
    // from a multi-move miss or before a committed state change; clear
    // temporary entries (preserving permanent exclusions) and retry at cap 1.
    clearTemporaryTabu();
    can_retry_temporary_tabu_ = false;
    retry_batch_cap_ = 1;
    scope.batch_cap = 1;
    pool = evaluateTargets(scope);
  }
  if (pool.targets.empty() || pool.selection.evaluation_indices.empty()) {
    stopAtCheckpoint();
    return;
  }

  const BatchTransientScope transient_scope(*this);
  openBatchJournal();
  int batch_moves = commitBatch(pool.evaluations, pool.selection);
  const int pre_salvage_moves = batch_moves;
  if (batch_moves > 0) {
    updateTiming();
  }
  advanceBatchIndex();

  const HoldQor after = measureQor();
  bool saved = false;
  if (batch_moves > 0 && withinMaxUtilization()
      && acceptsBatch(after.wns, after.tns)) {
    saveBatchCheckpoint(after.wns, after.tns);
    saved = true;
  } else {
    ++checkpoint_misses_;
    const bool tns_regressed = sta::fuzzyLess(after.tns, checkpoint_tns_);
    if (canSalvageBatch()
        && salvageMissedBatch(pool.evaluations,
                              pool.selection,
                              planSalvage(pre_batch_wns_, tns_regressed),
                              batch_moves)) {
      saved = true;
    } else {
      undoBatch({});
    }
  }
  updateRetryState(saved, pre_salvage_moves);

  if (finishIfNoHoldViolations()) {
    return;
  }
  if (!saved
      && (pre_salvage_moves == 0
          || checkpoint_misses_ >= kMaxCheckpointMisses)) {
    stopAtCheckpoint();
  }
}

}  // namespace rsz
