// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "SweepEngine.hh"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <ranges>
#include <unordered_map>
#include <utility>
#include <vector>

#include "LrState.hh"
#include "LrSubproblem.hh"
#include "ObjectivePower.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sta.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

using utl::RSZ;

namespace {

constexpr float kMinPricedLambdaMultiple = 4.0f;
constexpr float kGammaLocalSlack = 1.0f;
constexpr float kUpsizeHysteresis = 0.02f;
constexpr int kCapRecheckMaxPasses = 4;

struct MovedGate
{
  sta::Instance* inst = nullptr;
  sta::LibertyCell* prev_cell = nullptr;
};

struct LiveCapCheck
{
  bool limit_exists = false;
  float limit = 0.0f;
  float slack = 0.0f;
};

LiveCapCheck liveCapCheck(sta::dbSta* sta,
                          const sta::Pin* drvr_pin,
                          const sta::MinMax* max_mm)
{
  float cap = 0.0f;
  float limit = 0.0f;
  float slack = 0.0f;
  const sta::RiseFall* rf = nullptr;
  const sta::Scene* scene = nullptr;
  sta->checkCapacitance(
      drvr_pin, sta->scenes(), max_mm, cap, limit, slack, rf, scene);
  return {
      .limit_exists = (scene != nullptr && limit > 0.0f),
      .limit = limit,
      .slack = slack,
  };
}

struct NetRecheck
{
  LiveCapCheck live;
  std::vector<CapContribution> contributions;
};

using NetMap = std::unordered_map<const sta::Pin*, NetRecheck>;

void addContribution(NetMap& nets,
                     sta::dbSta* sta,
                     const sta::Pin* drvr_pin,
                     const sta::MinMax* max_mm,
                     const int mover,
                     const float slack_delta,
                     const LiveCapCheck* known_live = nullptr)
{
  auto [it, inserted] = nets.try_emplace(drvr_pin);
  if (inserted) {
    it->second.live = known_live != nullptr
                          ? *known_live
                          : liveCapCheck(sta, drvr_pin, max_mm);
  }
  for (CapContribution& c : it->second.contributions) {
    if (c.mover == mover) {
      c.slack_delta += slack_delta;
      return;
    }
  }
  it->second.contributions.push_back(
      {.mover = mover, .slack_delta = slack_delta});
}

void collectMoverNets(LrState& state,
                      const MovedGate& mover,
                      const int mover_index,
                      const sta::LibertyCell* cur_cell,
                      NetMap& nets)
{
  sta::Network* network = state.network;
  sta::dbSta* sta = state.sta;
  const sta::MinMax* max_mm = state.max;

  std::unique_ptr<sta::InstancePinIterator> pit(
      network->pinIterator(mover.inst));
  while (pit->hasNext()) {
    sta::Pin* pin = pit->next();
    const sta::PortDirection* dir = network->direction(pin);
    if (dir->isOutput()) {
      const sta::LibertyPort* out_port = network->libertyPort(pin);
      if (out_port == nullptr) {
        continue;
      }
      const LiveCapCheck live = liveCapCheck(sta, pin, max_mm);
      if (!live.limit_exists) {
        continue;
      }
      float cur_limit = 0.0f;
      bool cur_exists = false;
      out_port->capacitanceLimit(max_mm, cur_limit, cur_exists);
      const sta::LibertyPort* prev_port
          = mover.prev_cell->findLibertyPort(out_port->name());
      float prev_limit = 0.0f;
      bool prev_exists = false;
      if (prev_port != nullptr) {
        prev_port->capacitanceLimit(max_mm, prev_limit, prev_exists);
      }
      const float limit_delta = driverLimitDelta(
          cur_exists, cur_limit, prev_exists, prev_limit, live.limit);
      addContribution(nets, sta, pin, max_mm, mover_index, limit_delta, &live);
    } else if (dir->isInput()) {
      if (state.resizer->skipsFaninMaxCap(pin, sta->cmdMode())) {
        continue;
      }
      const sta::LibertyPort* in_port = network->libertyPort(pin);
      if (in_port == nullptr) {
        continue;
      }
      const char* port_name = in_port->name().c_str();
      const float delta = portInputCap(mover.prev_cell, port_name, max_mm)
                          - portInputCap(cur_cell, port_name, max_mm);
      if (delta >= 0.0f) {
        continue;
      }
      if (sta::PinSet* drivers = network->drivers(pin)) {
        for (const sta::Pin* drvr_pin : *drivers) {
          addContribution(nets, sta, drvr_pin, max_mm, mover_index, delta);
        }
      }
    }
  }
}

void recheckMaxCapAfterSweep(LrState& state,
                             std::vector<MovedGate>& movers,
                             SweepEngine::Stats& stats)
{
  if (movers.empty()) {
    return;
  }

  sta::Network* network = state.network;
  NetMap nets;
  std::vector<bool> revert;
  std::vector<MovedGate> kept;

  for (int pass = 0; pass < kCapRecheckMaxPasses && !movers.empty(); ++pass) {
    state.resizer->estimateParasitics()->updateParasitics();

    nets.clear();
    for (size_t i = 0; i < movers.size(); ++i) {
      const sta::LibertyCell* cur_cell = network->libertyCell(movers[i].inst);
      if (cur_cell != nullptr && cur_cell != movers[i].prev_cell) {
        collectMoverNets(state, movers[i], static_cast<int>(i), cur_cell, nets);
      }
    }

    revert.assign(movers.size(), false);
    bool any = false;
    for (const auto& [drvr_pin, net] : nets) {
      if (!net.live.limit_exists) {
        continue;
      }
      for (const int mover :
           selectCapReverts(net.live.slack, net.contributions)) {
        revert[mover] = true;
        any = true;
      }
    }
    if (!any) {
      break;
    }

    kept.clear();
    for (size_t i = 0; i < movers.size(); ++i) {
      if (!revert[i]) {
        kept.push_back(movers[i]);
        continue;
      }
      if (state.resizer->replaceCell(movers[i].inst, movers[i].prev_cell)) {
        ++stats.cap_reverts;
      }
    }
    movers.swap(kept);
    stats.cap_recheck_bound_hit = (pass + 1 == kCapRecheckMaxPasses);
  }
}

float median(std::vector<float>& v)
{
  if (v.empty()) {
    return 0.0f;
  }
  const auto mid = v.size() / 2;
  std::nth_element(v.begin(), v.begin() + mid, v.end());
  return v[mid];
}

std::vector<float> captureVertexSlacks(const LrState& state)
{
  sta::Graph* graph = state.graph;
  std::vector<float> slacks(static_cast<size_t>(graph->vertexCount()), 0.0f);
  sta::VertexIterator vit(graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    const size_t id = static_cast<size_t>(graph->id(v));
    if (id >= slacks.size()) {
      slacks.resize(id + 1, 0.0f);
    }
    const float slack = sta::delayAsFloat(state.sta->slack(v, state.max));
    slacks[id]
        = sta::fuzzyInf(slack) ? slack : slack - state.setup_slack_margin;
  }
  return slacks;
}

TimingScaleInput collectTimingScaleInput(const LrState& state,
                                         const LrSubproblem& subproblem)
{
  Resizer* resizer = state.resizer;
  sta::Network* network = state.network;
  sta::Graph* graph = state.graph;
  const sta::Scene* scene = state.sta->cmdScene();
  TimingScaleInput in;

  std::unique_ptr<sta::LeafInstanceIterator> iit(
      network->leafInstanceIterator());
  while (iit->hasNext()) {
    sta::Instance* inst = iit->next();
    if (resizer->dontTouch(inst)) {
      continue;
    }
    sta::LibertyCell* cell = network->libertyCell(inst);
    if (cell == nullptr) {
      continue;
    }

    TimingScaleInput::Gate gate;
    const float leakage = subproblem.leakageOrArea(cell);
    gate.power = state.objective_power.power(
        cell,
        leakage,
        sizingPowerInputs(state.objective_power, *resizer, inst, state.max));

    std::unique_ptr<sta::InstancePinIterator> pit(network->pinIterator(inst));
    while (pit->hasNext()) {
      sta::Pin* pin = pit->next();
      if (!network->direction(pin)->isOutput()) {
        continue;
      }
      sta::Vertex* v = graph->pinDrvrVertex(pin);
      if (v == nullptr) {
        continue;
      }
      const float lam_sum = LrState::internalDataLambdaSum(
          graph,
          network,
          inst,
          v,
          state.lambda.data(),
          static_cast<int>(state.lambda.size()));
      if (lam_sum <= kMinPricedLambdaMultiple * LrState::kLambdaFloor) {
        continue;
      }
      sta::LibertyPort* port = network->libertyPort(pin);
      if (port == nullptr) {
        continue;
      }
      const float load
          = state.sta->graphDelayCalc()->loadCap(pin, scene, state.max);
      const float d
          = sta::delayAsFloat(resizer->gateDelay(port, load, scene, state.max));
      gate.lambda_delay += lam_sum * d;
      gate.has_pressure = true;
    }
    in.gates.push_back(gate);
  }
  return in;
}

}  // namespace

std::vector<int> selectCapReverts(
    const float slack,
    const std::vector<CapContribution>& contributions)
{
  std::vector<int> reverts;
  if (slack >= 0.0f) {
    return reverts;
  }
  std::vector<CapContribution> harmful;
  harmful.reserve(contributions.size());
  for (const CapContribution& c : contributions) {
    if (c.slack_delta < 0.0f) {
      harmful.push_back(c);
    }
  }
  std::ranges::sort(harmful,
                    [](const CapContribution& a, const CapContribution& b) {
                      if (a.slack_delta != b.slack_delta) {
                        return a.slack_delta < b.slack_delta;
                      }
                      return a.mover < b.mover;
                    });
  float recovered = slack;
  for (const CapContribution& c : harmful) {
    if (recovered >= 0.0f) {
      break;
    }
    recovered -= c.slack_delta;
    reverts.push_back(c.mover);
  }
  return reverts;
}

float driverLimitDelta(const bool cur_liberty_exists,
                       const float cur_liberty_limit,
                       const bool prev_liberty_exists,
                       const float prev_liberty_limit,
                       const float effective_limit)
{
  if (!cur_liberty_exists || effective_limit < cur_liberty_limit) {
    return 0.0f;
  }
  if (!prev_liberty_exists || prev_liberty_limit <= 0.0f) {
    return 0.0f;
  }
  return effective_limit - prev_liberty_limit;
}

TimingScaleWeight computeTimingWeight(const TimingScaleInput& in,
                                      const float timing_bias)
{
  std::vector<float> powers;
  std::vector<float> anchors;
  powers.reserve(in.gates.size());
  anchors.reserve(in.gates.size());
  for (const TimingScaleInput::Gate& g : in.gates) {
    powers.push_back(g.power);
    if (g.has_pressure) {
      anchors.push_back(g.lambda_delay);
    }
  }

  TimingScaleWeight out;
  out.degenerate = powers.empty() || anchors.empty();
  if (!out.degenerate) {
    out.l_med = median(powers);
    out.anchor_med = median(anchors);
    if (out.l_med <= 0.0f || out.anchor_med <= 0.0f) {
      out.degenerate = true;
    }
  }
  if (out.degenerate) {
    out.tw = 1.0f;
    return out;
  }

  out.tw = timing_bias * out.l_med / out.anchor_med;
  return out;
}

bool acceptGateMove(const LrSubproblem::GateDecision& decision,
                    const float upsize_hysteresis)
{
  const float tol = decision.best_is_downsize ? 0.0f : upsize_hysteresis;
  return decision.best_cost < decision.baseline_cost * (1.0f - tol);
}

SweepEngine::SweepEngine(Resizer* resizer, utl::ThreadPool* thread_pool)
    : resizer_(resizer), thread_pool_(thread_pool), subproblem_(resizer)
{
}

SweepEngine::Stats SweepEngine::sweep(LrState& state,
                                      const float timing_weight,
                                      const bool power_phase)
{
  std::vector<float> fallback_vertex_slack;
  const std::vector<float>& vertex_slack
      = state.hasTimingCache()
            ? state.cached_vertex_slacks
            : (fallback_vertex_slack = captureVertexSlacks(state));
  const float eff_wns = sta::delayAsFloat(state.sta->worstSlack(state.max))
                        - state.setup_slack_margin;
  // Local-negative-slack veto tolerance (Flach et al., TCAD 2014, Eq. 14).
  const float gamma
      = state.T > 0.0f
            ? 1.0f + kGammaLocalSlack * (-std::min(0.0f, eff_wns) / state.T)
            : 1.0f;
  const GlobalSizingConfig& cfg = *state.config;
  const LrSubproblem::SnapshotInputs in{
      .lambda = state.lambda.data(),
      .lambda_size = static_cast<int>(state.lambda.size()),
      .include_clock_network = cfg.include_clock_network,
      .size_registers = cfg.size_registers,
      .objective_power = &state.objective_power,
      .power_phase_filter = power_phase,
      .gamma = gamma,
      .vertex_slack = vertex_slack.data(),
      .vertex_slack_size = static_cast<int>(vertex_slack.size()),
  };
  std::vector<LrSubproblem::GateSnapshot> snapshots;
  std::unique_ptr<sta::LeafInstanceIterator> iit(
      state.network->leafInstanceIterator());
  while (iit->hasNext()) {
    LrSubproblem::GateSnapshot snap;
    if (subproblem_.snapshot(iit->next(), in, snap)) {
      snapshots.push_back(std::move(snap));
    }
  }

  sta::ArcDelayCalc* const src = state.sta->arcDelayCalc();
  std::vector<LrSubproblem::GateDecision> decisions(snapshots.size());
  const bool parallel = thread_pool_ != nullptr
                        && thread_pool_->threadCount() > 0
                        && !snapshots.empty();
  parallelForRange(thread_pool_,
                   snapshots.size(),
                   /*min_parallel=*/1,
                   [&](const size_t begin, const size_t end) {
                     std::unique_ptr<sta::ArcDelayCalc> owned_adc;
                     sta::ArcDelayCalc* adc = src;
                     if (parallel) {
                       owned_adc.reset(src->copy());
                       adc = owned_adc.get();
                     }
                     for (size_t i = begin; i < end; ++i) {
                       decisions[i] = subproblem_.evaluateSnapshot(
                           snapshots[i], timing_weight, adc);
                     }
                   });

  // Invalidate cached timing before replaceCell() mutates the netlist.
  state.invalidateTimingCache();

  SweepEngine::Stats stats;
  std::vector<MovedGate> movers;
  sta::Network* network = state.network;
  const sta::dbNetwork* db_net = state.sta->getDbNetwork();
  const auto cellArea = [&](const sta::LibertyCell* cell) {
    odb::dbMaster* master = cell != nullptr ? db_net->staToDb(cell) : nullptr;
    return master != nullptr ? resizer_->area(master) : 0.0;
  };
  const double max_area = resizer_->maxArea();
  double cur_area = max_area > 0.0 ? resizer_->designArea() : 0.0;
  for (const LrSubproblem::GateDecision& r : decisions) {
    if (r.best_cell == nullptr || !acceptGateMove(r, kUpsizeHysteresis)) {
      continue;
    }
    sta::LibertyCell* prev = network->libertyCell(r.inst);
    const double area_delta
        = max_area > 0.0 ? cellArea(r.best_cell) - cellArea(prev) : 0.0;
    if (max_area > 0.0 && area_delta > 0.0
        && sta::fuzzyGreaterEqual(cur_area + area_delta, max_area)) {
      continue;
    }
    if (resizer_->replaceCell(r.inst, r.best_cell)) {
      cur_area += area_delta;
      ++stats.moves;
      movers.push_back({.inst = r.inst, .prev_cell = prev});
      if (r.best_is_downsize) {
        ++stats.downsizes;
      } else {
        ++stats.upsizes;
      }
    }
  }

  recheckMaxCapAfterSweep(state, movers, stats);
  // If reverting a driver downsize during max-cap re-check pushed design area
  // over max_area_, undo surviving area-growing moves until back under budget.
  if (max_area > 0.0 && resizer_->overMaxArea()) {
    bool reverted_any = false;
    std::vector<MovedGate> surviving;
    for (const MovedGate& mover : std::views::reverse(movers)) {
      const sta::LibertyCell* cur = network->libertyCell(mover.inst);
      if (resizer_->overMaxArea() && cellArea(cur) > cellArea(mover.prev_cell)
          && resizer_->replaceCell(mover.inst, mover.prev_cell)) {
        ++stats.cap_reverts;
        reverted_any = true;
      } else {
        surviving.push_back(mover);
      }
    }
    if (reverted_any) {
      recheckMaxCapAfterSweep(state, surviving, stats);
    }
  }
  return stats;
}

float SweepEngine::computeTimingWeightBase(const LrState& state)
{
  const GlobalSizingConfig& params = *state.config;
  const TimingScaleInput in = collectTimingScaleInput(state, subproblem_);
  const TimingScaleWeight w = computeTimingWeight(in, params.timing_bias);
  const char* med_name
      = params.power_objective == GlobalSizingConfig::PowerObjective::kTotal
            ? "P_med"
            : "L_med";
  if (w.degenerate) {
    debugPrint(state.logger,
               RSZ,
               "global_sizing",
               1,
               "LR timing_weight: degenerate "
               "(gates={}, {}={:.3g}, anchor_med={:.3g}); using 1.0",
               in.gates.size(),
               med_name,
               w.l_med,
               w.anchor_med);
  } else {
    debugPrint(state.logger,
               RSZ,
               "global_sizing",
               1,
               "LR timing_weight: bias={:.3g} {}={:.3g} anchor_med={:.3g} "
               "-> tw={:.3g}",
               params.timing_bias,
               med_name,
               w.l_med,
               w.anchor_med,
               w.tw);
  }
  return w.tw;
}

}  // namespace rsz
