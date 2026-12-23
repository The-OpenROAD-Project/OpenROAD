// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "Rebuffer.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BufferedNet.hh"
#include "OptimizerTypes.hh"
#include "RebufferPlannerPool.hh"
#include "RepairSetupProfiler.hh"
#include "boost/functional/hash.hpp"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/PortDirection.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/StaState.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"
#include "utl/scope.h"
#include "utl/timer.h"

namespace rsz {

using odb::dbSigType;
using std::make_shared;
using utl::RSZ;

using BnetType = BufferedNetType;
using BnetSeq = BufferedNetSeq;
using BnetPtr = BufferedNetPtr;
using BnetMetrics = BufferedNet::Metrics;

namespace {

// The slack a tree may give back for area in RebufferMt planning: 1 ps while
// the best tree still violates, 20 ps once it has margin (slackLossFloor()).
constexpr float kNegativeSlackLossBudget = 1.0e-12f;
constexpr float kPositiveSlackLossBudget = 20.0e-12f;

// Direct load or next-buffer stages are lumped loads; wires and branches are
// distributed loads for buffer Liberty lookup.
bool drivesDistributedLoadBeforeNextBuffer(const BufferedNetPtr& tree,
                                           utl::Logger* logger)
{
  switch (tree->type()) {
    case BnetType::load:
    case BnetType::buffer:
      return false;
    case BnetType::wire:
    case BnetType::via:
    case BnetType::junction:
      return true;
  }
  logger->critical(RSZ, 1013, "unhandled BufferedNet type");
}

// Count direct load/buffer sinks seen by the root before any downstream buffer.
int countDirectSinks(const BufferedNetPtr& tree)
{
  switch (tree->type()) {
    case BnetType::load:
    case BnetType::buffer:
      return 1;
    case BnetType::wire:
    case BnetType::via:
      return countDirectSinks(tree->ref());
    case BnetType::junction:
      return countDirectSinks(tree->ref()) + countDirectSinks(tree->ref2());
  }
  return 0;
}

// `port` as the library of `scene` defines it for `min_max`, which is what
// STA times; `port` itself when the scene maps it to no other port.
const sta::LibertyPort* scenePort(const sta::LibertyPort* port,
                                  const sta::Scene* scene,
                                  const sta::MinMax* min_max)
{
  const sta::LibertyPort* scene_port = port->scenePort(scene, min_max);
  return scene_port != nullptr ? scene_port : port;
}

// Setup (max) input capacitance of `port` for `rf` in `scene`.
float sceneInputCap(const sta::LibertyPort* port,
                    const sta::RiseFall* rf,
                    const sta::Scene* scene)
{
  const sta::MinMax* max = sta::MinMax::max();
  return scenePort(port, scene, max)->capacitance(rf, max);
}

// Timing vertices of every pin that drives `net`.  Network::drivers() lists
// only the first driver of a net with several.
std::vector<sta::Vertex*> netDriverVertices(sta::Network* network,
                                            sta::Graph* graph,
                                            const sta::Net* net)
{
  std::vector<sta::Vertex*> vertices;
  std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
      network->connectedPinIterator(net));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    sta::Vertex* vertex
        = network->isDriver(pin) ? graph->pinDrvrVertex(pin) : nullptr;
    if (vertex != nullptr) {
      vertices.push_back(vertex);
    }
  }
  return vertices;
}

// Whether a stored STA slack lies within the critical band, which ends at
// `critical_limit`; there is no band when it is unset.
bool inCriticalBand(const std::optional<FixedDelay>& critical_limit,
                    const sta::Slack slack,
                    Resizer* resizer)
{
  return critical_limit && slack < sta::INF
         && FixedDelay(slack, resizer) <= *critical_limit;
}

// Clamps a raw STA delay (including finite sta::INF) into FixedDelay's valid
// range so constructing FixedDelay never trips RSZ-1008.
FixedDelay clampToFixedDelay(const sta::Delay delay, Resizer* resizer)
{
  if (!std::isfinite(delay)) {
    return FixedDelay::ZERO;
  }
  const double limit = FixedDelay::INF.toSeconds();
  return FixedDelay(
      static_cast<float>(std::clamp(static_cast<double>(delay), -limit, limit)),
      resizer);
}

}  // namespace

static bool isPortBuffer(sta::dbNetwork* network, sta::Instance* inst);

Rebuffer::Rebuffer(Resizer* resizer) : resizer_(resizer)
{
}

Rebuffer::~Rebuffer() = default;

void Rebuffer::annotateLoadSlacks(BnetPtr& tree, sta::Vertex* root_vertex)
{
  for (auto rf_index : sta::RiseFall::rangeIndex()) {
    arrival_paths_[rf_index] = nullptr;
  }
  clearDriverArcCache();

  visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> int {
        switch (node->type()) {
          case BnetType::via:
          case BnetType::wire:
          case BnetType::buffer:
            return recurse(node->ref());
          case BnetType::junction:
            return recurse(node->ref()) + recurse(node->ref2());
          case BnetType::load: {
            const sta::Pin* load_pin = node->loadPin();
            sta::Vertex* vertex = graph_->pinLoadVertex(load_pin);
            sta::Path* req_path
                = sta_->vertexWorstSlackPath(vertex, sta::MinMax::max());
            sta::Path* arrival_path = req_path;

            while (req_path && arrival_path->vertex(sta_) != root_vertex) {
              arrival_path = arrival_path->prevPath();
              if (!arrival_path) {
                warnPathTraceFailed(load_pin);
                break;
              }
            }

            if (!arrival_path) {
              node->setSlackTransition(nullptr);
              node->setSlack(FixedDelay::INF);
            } else {
              const sta::RiseFall* rf = req_path->transition(sta_);
              node->setSlackTransition(rf->asRiseFallBoth());
              node->setSlack(FixedDelay(
                  req_path->required() - arrival_path->arrival(), resizer_));

              if (arrival_paths_[rf->index()] == nullptr) {
                arrival_paths_[rf->index()] = arrival_path;
              }
            }
            return 1;
          }
          default:
            logger_->critical(RSZ, 1001, "unhandled BufferedNet type");
        }
      },
      tree);
}

BnetPtr Rebuffer::stripTreeBuffers(const BnetPtr& tree)
{
  return visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> BnetPtr {
        switch (node->type()) {
          case BnetType::via:
            return make_shared<BufferedNet>(BnetType::via,
                                            node->location(),
                                            node->layer(),
                                            node->refLayer(),
                                            recurse(node->ref()),
                                            corner_,
                                            resizer_);
          case BnetType::wire:
            return make_shared<BufferedNet>(BnetType::wire,
                                            node->location(),
                                            node->layer(),
                                            recurse(node->ref()),
                                            corner_,
                                            resizer_,
                                            estimate_parasitics_);
          case BnetType::junction:
            return make_shared<BufferedNet>(BnetType::junction,
                                            node->location(),
                                            recurse(node->ref()),
                                            recurse(node->ref2()),
                                            resizer_);
          case BnetType::load: {
            return node;
          }
          case BnetType::buffer: {
            return recurse(node->ref());
          }
          default:
            logger_->critical(RSZ, 1002, "unhandled BufferedNet type");
        }
      },
      tree);
}

BnetPtr Rebuffer::resteiner(const BnetPtr& tree)
{
  std::vector<BnetPtr> sinks;
  visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> int {
        switch (node->type()) {
          case BnetType::wire:
          case BnetType::via:
            return recurse(node->ref());
          case BnetType::junction:
            return recurse(node->ref()) + recurse(node->ref2());
          case BnetType::load:
            sinks.push_back(node);
            return 1;
          case BnetType::buffer: {
            sinks.push_back(make_shared<BufferedNet>(BnetType::buffer,
                                                     node->location(),
                                                     node->bufferCell(),
                                                     resteiner(node->ref()),
                                                     corner_,
                                                     resizer_,
                                                     estimate_parasitics_));
            return 1;
          }
          default:
            logger_->critical(RSZ, 1006, "unhandled BufferedNet type");
        }
      },
      tree);

  return resizer_->makeBufferedNetSteinerOverBnets(
      tree->location(), sinks, corner_);
}

// Returns: (gate delay, slack correction to account for changed gate pin load,
// gate pin slew)
std::tuple<sta::Delay, sta::Delay, sta::Slew> Rebuffer::drvrPinTiming(
    const BnetPtr& bnet)
{
  if (bnet->slackTransition() == nullptr) {
    return {0, 0, 0};
  }

  sta::Delay delay = 0, correction = sta::INF;
  sta::Slew slew = 0;
  if (plan_cell_ != nullptr) {
    for (const sta::RiseFall* rf : bnet->slackTransition()->range()) {
      // planForDriverCell() only plans for cells with matching arcs.
      const CellArcTiming timing = cellArcTiming(rf, plan_cell_, bnet->cap())
                                       .value_or(CellArcTiming{});
      delay = std::max(timing.delay, delay);
      correction = std::min(timing.correction, correction);
      slew = std::max(timing.slew, slew);
    }
    return {delay, correction, slew};
  }
  for (auto rf : bnet->slackTransition()->range()) {
    const sta::Path* arrival_path = arrival_paths_[rf->index()];
    const sta::Path* driver_path = arrival_path->prevPath();
    const sta::TimingArc* driver_arc = arrival_path->prevArc(resizer_);
    const sta::Edge* driver_edge = arrival_path->prevEdge(resizer_);

    sta::Delay rf_delay, rf_correction;
    sta::Slew rf_slew = 0;

    if (driver_path) {
      sta::LoadPinIndexMap load_pin_index_map(network_);
      sta::Slew slew = graph_delay_calc_->edgeFromSlew(
          driver_path->vertex(sta_),
          driver_arc->fromEdge()->asRiseFall(),
          driver_edge,
          driver_path->scene(sta_),
          driver_path->minMax(sta_));

      auto dcalc_result
          = delayCalc()->gateDelay(nullptr,
                                   driver_arc,
                                   slew,
                                   bnet->cap() + drvr_port_->capacitance(),
                                   nullptr,
                                   load_pin_index_map,
                                   driver_path->scene(sta_),
                                   driver_path->minMax(sta_));
      rf_delay = dcalc_result.gateDelay();

      sta::Arrival prev_arrival = driver_path->isClock(sta_)
                                      ? search_->clkPathArrival(driver_path)
                                      : driver_path->arrival();
      rf_correction
          = arrival_path->arrival() - (prev_arrival + dcalc_result.gateDelay());
      rf_slew = dcalc_result.drvrSlew();
    } else {
      rf_delay = 0;
      rf_correction = 0;
    }

    delay = std::max(rf_delay, delay);
    correction = std::min(rf_correction, correction);
    slew = std::max(rf_slew, slew);
  }

  return {delay, correction, slew};
}

std::optional<Rebuffer::CellArcTiming> Rebuffer::cellArcTiming(
    const sta::RiseFall* rf,
    sta::LibertyCell* cell,
    const float tree_cap)
{
  const sta::Path* arrival_path = arrival_paths_[rf->index()];
  if (arrival_path == nullptr) {
    return {};
  }
  const sta::Path* driver_path = arrival_path->prevPath();
  const sta::TimingArc* driver_arc = arrival_path->prevArc(resizer_);
  const sta::Edge* driver_edge = arrival_path->prevEdge(resizer_);
  if (driver_path == nullptr || driver_arc == nullptr) {
    return CellArcTiming{};
  }
  const CellArc cell_arc = cellArc(rf, cell, driver_arc);
  if (cell_arc.arc == nullptr) {
    return {};
  }
  const DriverArcContext& context
      = driverArcContext(rf, driver_path, driver_arc, driver_edge);

  sta::LoadPinIndexMap load_pin_index_map(network_);
  sta::ArcDcalcResult dcalc_result
      = delayCalc()->gateDelay(nullptr,
                               cell_arc.arc,
                               context.in_slew,
                               tree_cap + cell_arc.out_port->capacitance(),
                               nullptr,
                               load_pin_index_map,
                               driver_path->scene(sta_),
                               driver_path->minMax(sta_));

  // A larger input capacitance slows the previous stage.
  const sta::Delay upstream
      = context.prev_drive_resistance
        * (cell_arc.from->capacitance() - driver_arc->from()->capacitance());

  const sta::Arrival prev_arrival = driver_path->isClock(sta_)
                                        ? search_->clkPathArrival(driver_path)
                                        : driver_path->arrival();
  return CellArcTiming{
      .delay = dcalc_result.gateDelay(),
      .correction = arrival_path->arrival()
                    - (prev_arrival + dcalc_result.gateDelay() + upstream),
      .slew = dcalc_result.drvrSlew(),
      .out_port = cell_arc.out_port,
  };
}

const Rebuffer::DriverArcContext& Rebuffer::driverArcContext(
    const sta::RiseFall* rf,
    const sta::Path* driver_path,
    const sta::TimingArc* driver_arc,
    const sta::Edge* driver_edge)
{
  std::optional<DriverArcContext>& context = driver_arc_contexts_[rf->index()];
  if (context) {
    return *context;
  }
  context.emplace();
  context->in_slew
      = graph_delay_calc_->edgeFromSlew(driver_path->vertex(sta_),
                                        driver_arc->fromEdge()->asRiseFall(),
                                        driver_edge,
                                        driver_path->scene(sta_),
                                        driver_path->minMax(sta_));
  const sta::Path* prev_drvr_path = driver_path->prevPath();
  if (prev_drvr_path != nullptr) {
    const sta::Pin* prev_drvr_pin = prev_drvr_path->pin(sta_);
    if (prev_drvr_pin != nullptr) {
      context->prev_drive_resistance = resizer_->driveResistance(prev_drvr_pin);
    }
  }
  return *context;
}

Rebuffer::CellArc Rebuffer::cellArc(const sta::RiseFall* rf,
                                    sta::LibertyCell* cell,
                                    const sta::TimingArc* driver_arc)
{
  const auto [it, inserted] = cell_arcs_.try_emplace({cell, rf->index()});
  CellArc& cell_arc = it->second;
  if (!inserted) {
    return cell_arc;
  }
  sta::LibertyPort* from = cell->findLibertyPort(driver_arc->from()->name());
  sta::LibertyPort* out_port = cell->findLibertyPort(driver_arc->to()->name());
  if (from == nullptr || out_port == nullptr) {
    return cell_arc;
  }
  for (sta::TimingArcSet* arc_set : cell->timingArcSets(from, out_port)) {
    if (arc_set->role() != driver_arc->role()) {
      continue;
    }
    for (sta::TimingArc* cand : arc_set->arcs()) {
      if (cand->fromEdge() == driver_arc->fromEdge()
          && cand->toEdge() == driver_arc->toEdge()) {
        cell_arc = {.arc = cand, .from = from, .out_port = out_port};
        return cell_arc;
      }
    }
  }
  return cell_arc;
}

void Rebuffer::clearDriverArcCache()
{
  driver_arc_contexts_.fill(std::nullopt);
  cell_arcs_.clear();
}

std::optional<FixedDelay> Rebuffer::slackWithDriverCell(const BnetPtr& bnet,
                                                        sta::LibertyCell* cell)
{
  if (bnet->slackTransition() == nullptr) {
    return {};
  }
  sta::Delay correction = sta::INF;
  sta::LibertyPort* out_port = nullptr;
  for (const sta::RiseFall* rf : bnet->slackTransition()->range()) {
    const std::optional<CellArcTiming> timing
        = cellArcTiming(rf, cell, bnet->cap());
    if (!timing) {
      return {};
    }
    if (timing->out_port == nullptr) {
      // No driver arc: the path starts at the driver pin.
      correction = std::min(correction, sta::Delay(0.0));
      continue;
    }
    if (timing->slew > drvr_pin_max_slew_) {
      return {};
    }
    out_port = timing->out_port;
    correction = std::min(correction, timing->correction);
  }
  if (out_port == nullptr || !loadSlewSatisfactory(out_port, bnet)) {
    return {};
  }
  // The trees were built against the capacitance limits of their buffers,
  // not of the driver cell.
  if (exceedsMaxCap(out_port, bnet->cap())) {
    return {};
  }
  return bnet->slack() + FixedDelay(correction, resizer_);
}

FixedDelay Rebuffer::upstreamSideLoadSlack(sta::LibertyCell* cell)
{
  FixedDelay worst = FixedDelay::INF;
  // Lower `worst` to the slack each load of `net` other than `skip` keeps
  // when `net` slows by `delta`.
  auto slow_loads = [&](sta::Net* net,
                        const sta::Pin* drvr_pin,
                        const sta::Pin* skip,
                        const float delta) {
    std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
        network_->connectedPinIterator(net));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      if (pin == skip || pin == drvr_pin || !network_->isLoad(pin)
          || network_->isHierarchical(pin)) {
        continue;
      }
      sta::Vertex* vertex = graph_->pinLoadVertex(pin);
      if (vertex == nullptr) {
        continue;
      }
      // Stored timing, which can be stale after earlier nets in this pass
      // were rebuffered; querying live slack would force an incremental
      // update per candidate.
      const sta::Path* path = sta_->vertexWorstSlackPath(vertex, max_);
      if (path == nullptr) {
        continue;
      }
      const sta::Slack slack = path->slack(sta_);
      if (slack >= sta::INF || slack <= -sta::INF) {
        continue;  // unconstrained load
      }
      const FixedDelay before(slack, resizer_);
      const FixedDelay after = before - FixedDelay(delta, resizer_);
      if (after < before) {
        worst = std::min(worst, after);
      }
    }
  };

  // The input on the timed path: slackWithDriverCell() charges the path
  // itself, so only the previous net's other loads are checked.
  std::set<const sta::Pin*> timed_inputs;
  for (const sta::Path* arrival_path : arrival_paths_) {
    if (arrival_path == nullptr) {
      continue;
    }
    const sta::Path* driver_path = arrival_path->prevPath();
    const sta::TimingArc* driver_arc = arrival_path->prevArc(resizer_);
    if (driver_path == nullptr || driver_arc == nullptr) {
      continue;
    }
    const sta::Pin* driver_input = driver_path->pin(sta_);
    timed_inputs.insert(driver_input);
    const sta::Path* prev_drvr_path = driver_path->prevPath();
    if (prev_drvr_path == nullptr) {
      continue;
    }
    const sta::Pin* prev_drvr_pin = prev_drvr_path->pin(sta_);
    const sta::LibertyPort* prev_port = network_->libertyPort(prev_drvr_pin);
    const sta::LibertyPort* from
        = cell->findLibertyPort(driver_arc->from()->name());
    if (prev_port == nullptr || from == nullptr) {
      continue;
    }
    const float delta
        = resizer_->driveResistance(prev_drvr_pin)
          * (from->capacitance() - driver_arc->from()->capacitance());
    sta::Net* prev_net = network_->net(prev_drvr_pin);
    if (delta <= 0.0 || prev_net == nullptr) {
      continue;
    }
    slow_loads(prev_net, prev_drvr_pin, driver_input, delta);
  }

  // Every other input takes the new cell's input capacitance too, slowing
  // the paths through it and its net's other loads.  The input's own slack
  // is from the tree before rebuffering, which keeps the check conservative;
  // crediting the new tree there lets upsizes through that slow side paths.
  std::unique_ptr<sta::InstancePinIterator> input_iter(
      network_->pinIterator(network_->instance(pin_)));
  while (input_iter->hasNext()) {
    const sta::Pin* input = input_iter->next();
    if (!network_->direction(input)->isInput()
        || timed_inputs.contains(input)) {
      continue;
    }
    const sta::LibertyPort* old_port = network_->libertyPort(input);
    const sta::LibertyPort* new_port
        = old_port ? cell->findLibertyPort(old_port->name()) : nullptr;
    sta::Net* net = network_->net(input);
    if (new_port == nullptr || net == nullptr) {
      continue;
    }
    const float delta_cap = new_port->capacitance() - old_port->capacitance();
    const sta::PinSet* drivers = network_->drivers(input);
    if (delta_cap <= 0.0 || drivers == nullptr || drivers->empty()) {
      continue;
    }
    const sta::Pin* drvr_pin = *drivers->begin();
    const float delta = resizer_->driveResistance(drvr_pin) * delta_cap;
    slow_loads(net, drvr_pin, nullptr, delta);
  }
  return worst;
}

BnetPtr Rebuffer::cheapestTree(const BnetPtr& timing_tree,
                               const BnetPtr& area_tree)
{
  // Tree area is buffer area, so nothing is cheaper than a buffer-free
  // area_tree; only build the cheapest tree when area_tree has buffers.
  if (area_tree->bufferCount() == 0) {
    return nullptr;
  }
  utl::DebugScopedTimer timer(size_ra_runtime_);
  BnetPtr cheapest = timing_tree;
  for (int i = 0; i < 5 && cheapest; i++) {
    cheapest = recoverArea(
        cheapest, -FixedDelay::INF, static_cast<float>(1 + i) / 5);
  }
  return cheapest;
}

void Rebuffer::appendWithoutFirstBuffer(std::vector<BnetPtr>& trees)
{
  // A stripped root drives at most kMaxWithoutFirstBufFanout sinks, within
  // the collapse guard's limit (at least 2), so it never collapses.
  static_assert(kMaxWithoutFirstBufFanout <= 2,
                "stripped trees must stay within the collapse limit");
  const size_t count = trees.size();
  for (size_t i = 0; i < count; i++) {
    if (trees[i]) {
      BnetPtr stripped = withoutFirstBuffer(trees[i]);
      if (stripped) {
        trees.push_back(std::move(stripped));
      }
    }
  }
}

Rebuffer::CollapseGuard::CollapseGuard(const BnetPtr& timing_tree,
                                       const float fanout_limit)
    : timing_buffers_(timing_tree->bufferCount()),
      timing_root_fo_(timing_buffers_ > 0 ? countDirectSinks(timing_tree) : 0),
      max_flat_fo_(kMaxFlatCollapseFanout)
{
  // Clamp before converting, which would overflow for a huge limit.
  if (fanout_limit < sta::INF) {
    max_flat_fo_ = static_cast<int>(std::clamp(
        fanout_limit / 2.0f, 2.0f, static_cast<float>(kMaxFlatCollapseFanout)));
  }
}

bool Rebuffer::CollapseGuard::collapses(const BnetPtr& tree) const
{
  if (!tree || tree->bufferCount() >= timing_buffers_) {
    return false;
  }
  const int fo = countDirectSinks(tree);
  return fo > max_flat_fo_ && fo > timing_root_fo_;
}

BnetPtr Rebuffer::sizeDriverWithTree(const sta::Pin* drvr_pin,
                                     const BnetPtr& unbuffered_tree,
                                     const BnetPtr& timing_tree,
                                     const BnetPtr& area_tree,
                                     const FixedDelay slack_target,
                                     const sta::Delay hurdle_delay,
                                     sta::LibertyCell*& chosen_cell,
                                     BnetPtr& baseline_tree)
{
  chosen_cell = nullptr;
  // Tree the net keeps with the current driver: area_tree, or timing_tree
  // when the guard below drops a collapsed area_tree.  Returned when no
  // driver is chosen, so a rejected flat tree is never exported.
  baseline_tree = area_tree;
  if (!size_driver_ || timing_tree->slackTransition() == nullptr
      || network_->isTopLevelPort(drvr_pin)) {
    return area_tree;
  }
  sta::Instance* drvr_inst = network_->instance(drvr_pin);
  sta::LibertyCell* current_cell
      = drvr_inst != nullptr ? network_->libertyCell(drvr_inst) : nullptr;
  // Only the output being rebuffered is timed, so cells with other outputs or
  // sequential checks are left alone; fixed cells may not change footprint.
  if (current_cell == nullptr || resizer_->dontTouch(drvr_inst)
      || resizer_->isFixed(drvr_inst) || current_cell->isSequential()
      || resizer_->hasMultipleOutputs(drvr_inst)) {
    return area_tree;
  }
  // The caches hold timing from before this net's evaluation, which nothing
  // below changes until the driver is resized.
  clearDriverArcCache();
  BnetPtr cheapest = cheapestTree(timing_tree, area_tree);
  chosen_cell = current_cell;
  BnetPtr chosen;
  {
    utl::DebugScopedTimer timer(size_eval_runtime_);
    // A candidate with fewer buffers than the timing tree may not leave the
    // driver more direct sinks than the guard's limit; the check covers the
    // base candidates and the trees planned for another cell.
    const CollapseGuard collapse_guard(timing_tree, fanout_limit_);

    // Drop collapsed base candidates. The area tree is what the net gets
    // without driver sizing, so a collapsed one stays with the current
    // driver, but no resized driver takes it.  A port buffer drops it too:
    // there the flat net was measured to cost routed timing (asap7/aes,
    // 36 sinks); other drivers keep the option-off result until area
    // recovery itself limits the fanout.
    if (collapse_guard.collapses(cheapest)) {
      cheapest = nullptr;
    }
    BnetPtr area_cand = area_tree;
    const bool area_collapses = collapse_guard.collapses(area_tree);
    if (area_collapses && isPortBuffer(db_network_, drvr_inst)) {
      area_cand = nullptr;
      baseline_tree = timing_tree;
    }
    // area_cand and timing_tree sit at kAreaTreeIndex and kTimingTreeIndex.
    std::vector<BnetPtr> trees{cheapest, area_cand, timing_tree};
    // Also offer each candidate without its first buffer.
    appendWithoutFirstBuffer(trees);
    // Anchor the whole-net leakage budget to the baseline tree on passing
    // nets so dropped timing-tree buffers do not create a phantom leakage
    // allowance, and the baseline with the current driver always fits it.
    // The budget is a multiple of the leakage of the current driver plus the
    // reference tree's buffers, so one leaky buffer in the timing tree would
    // let a net that already passes swap its driver to a leakier VT for
    // slack it does not need.  chooseTreeAndDriver() also keeps equal-area
    // swaps on a passing net within the reference leakage itself.
    const BnetPtr& leakage_ref_tree
        = slack_target >= FixedDelay::ZERO ? baseline_tree : timing_tree;
    DriverChoices choices = driverChoices(current_cell, leakage_ref_tree);
    choices.hurdle_delay = hurdle_delay;
    dropCapGrowthCells(drvr_inst, current_cell, choices.cells);
    // Evaluated lazily; the planned trees are appended to `trees` below,
    // before any tree leakage is read.
    TreeDriverEvaluation eval(trees);
    if (area_collapses && area_cand) {
      eval.area_tree_cell = current_cell;
    }
    // slack_target is the timing tree's slack with the current driver less
    // the relaxation allowed for area recovery, which is zero on a failing
    // net near the worst slack.  Anchored to the current driver, it lets a
    // cheaper combination win over a resize that gains slack.  When it is
    // negative, anchor it instead to the best slack any tree reaches with any
    // allowed driver cell (less the area hurdle off the critical band), less
    // the same relaxation; the smallest area meeting it still wins.
    FixedDelay target = slack_target;
    if (slack_target < FixedDelay::ZERO) {
      const FixedDelay relaxation
          = slackAtDriverPin(timing_tree) - slack_target;
      std::pair<BnetPtr, BnetPtr> planned;
      {
        utl::DebugScopedTimer plan_timer(size_plan_runtime_);
        planned = planTreesForBestDriver(
            unbuffered_tree, current_cell, choices, relaxation, eval);
      }
      // Offer the planned timing tree, and its area-recovered tree when
      // recovery changed it, unless they collapse.
      if (planned.first && !collapse_guard.collapses(planned.first)) {
        trees.push_back(planned.first);
      }
      if (planned.second && planned.second != planned.first
          && !collapse_guard.collapses(planned.second)) {
        trees.push_back(planned.second);
      }
      target = std::max(
          slack_target,
          bestSlackWithDriver(eval, current_cell, choices, relaxation)
              - relaxation);
    }
    chosen
        = chooseTreeAndDriver(eval, current_cell, choices, target, chosen_cell);
  }
  if (!chosen) {
    chosen_cell = nullptr;
    return baseline_tree;
  }
  if (chosen_cell == current_cell) {
    chosen_cell = nullptr;
  }
  return chosen;
}

void Rebuffer::dropCapGrowthCells(sta::Instance* drvr_inst,
                                  const sta::LibertyCell* current_cell,
                                  sta::LibertyCellSeq& cells)
{
  // Candidates may not load the capped transitions more.
  const CappedPorts capped_ports = cappedInputPorts(drvr_inst);
  if (capped_ports.empty()) {
    return;
  }
  // Drop the candidate cells that raise the setup capacitance of a capped
  // port on a transition over the limit.
  std::erase_if(cells, [&](const sta::LibertyCell* cell) {
    if (cell == current_cell) {
      return false;
    }
    for (const auto& [port, grown] : capped_ports) {
      const sta::LibertyPort* cand = cell->findLibertyPort(port->name());
      if (cand == nullptr) {
        continue;
      }
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        if (grown[rf->index()]
            && sceneInputCap(cand, rf, corner_)
                   > sceneInputCap(port, rf, corner_)) {
          return true;
        }
      }
    }
    return false;
  });
}

Rebuffer::CappedPorts Rebuffer::cappedInputPorts(sta::Instance* drvr_inst)
{
  CappedPorts capped_ports;
  if (net_cap_growth_.empty()) {
    return capped_ports;
  }
  // Input ports on failing nets whose pin load grew past kCapGrowthLimit
  // from resizes since the last timing refresh, with the transitions over
  // the limit.
  // The slack read is the stored one, without that growth, so a net that
  // still passes on it is not held.
  std::unique_ptr<sta::InstancePinIterator> in_iter(
      network_->pinIterator(drvr_inst));
  while (in_iter->hasNext()) {
    const sta::Pin* in_pin = in_iter->next();
    if (!network_->direction(in_pin)->isInput()) {
      continue;
    }
    const odb::dbNet* in_net = db_network_->flatNet(in_pin);
    const NetCapGrowth::const_iterator growth = net_cap_growth_.find(in_net);
    if (growth == net_cap_growth_.end()) {
      continue;
    }
    // Each transition, which STA times on its own, against its own limit.
    const CapGrowth& cap = growth->second;
    PinLoadGrown grown{};
    for (size_t rf = 0; rf < cap.orig_cap.size(); rf++) {
      grown[rf] = cap.orig_cap[rf] > 0.0f
                  && cap.added_cap[rf] > kCapGrowthLimit * cap.orig_cap[rf];
    }
    if (std::ranges::none_of(grown, [](const bool g) { return g; })) {
      continue;
    }
    const sta::LibertyPort* port = network_->libertyPort(in_pin);
    if (port == nullptr) {
      continue;
    }
    // Only a failing net is held; one with slack, or unconstrained, may
    // still absorb load.  A net with several drivers fails when any of them
    // does.
    const bool failing = std::ranges::any_of(
        netDriverVertices(network_, graph_, network_->net(in_pin)),
        [&](sta::Vertex* net_drvr) {
          const sta::Path* path = sta_->vertexWorstSlackPath(net_drvr, max_);
          return path != nullptr && path->slack(sta_) < 0.0f;
        });
    if (!failing) {
      continue;
    }
    capped_ports.emplace_back(port, grown);
  }
  return capped_ports;
}

Rebuffer::NetPinLoads Rebuffer::inputNetPinLoads(sta::Instance* drvr_inst) const
{
  NetPinLoads loads;
  std::unique_ptr<sta::InstancePinIterator> in_iter(
      network_->pinIterator(drvr_inst));
  while (in_iter->hasNext()) {
    const sta::Pin* in_pin = in_iter->next();
    if (!network_->direction(in_pin)->isInput()) {
      continue;
    }
    const odb::dbNet* in_net = db_network_->flatNet(in_pin);
    const sta::PinSet* drivers = network_->drivers(in_pin);
    if (in_net == nullptr || drivers == nullptr || drivers->empty()) {
      continue;
    }
    // Tied input pins share one net and one entry.
    const auto [load, inserted] = loads.try_emplace(in_net);
    if (!inserted) {  // second: false when the net already has an entry
      continue;
    }
    // connectedCap() sums the pins and set_load of the active scene as they
    // are now; GraphDelayCalc::netCaps() caches the load of a net with
    // several drivers.
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      float pin_cap = 0.0f;
      float wire_cap = 0.0f;
      float fanout = 0.0f;
      bool has_net_load = false;
      corner_->sdc()->connectedCap(*drivers->begin(),
                                   rf,
                                   corner_,
                                   max_,
                                   pin_cap,
                                   wire_cap,
                                   fanout,
                                   has_net_load);
      load->second[rf->index()] = pin_cap + wire_cap;
    }
  }
  return loads;
}

void Rebuffer::recordCapGrowth(const NetPinLoads& before,
                               const NetPinLoads& after)
{
  for (const auto& [net, load_before] : before) {
    const PinLoad& load_after = after.at(net);
    if (load_after == load_before && !net_cap_growth_.contains(net)) {
      continue;  // nothing changed on a net with no record
    }
    // The first resize on `net` since the last timing refresh sets its
    // reference load.
    CapGrowth& growth
        = net_cap_growth_.try_emplace(net, CapGrowth{.orig_cap = load_before})
              .first->second;
    for (size_t rf = 0; rf < load_before.size(); rf++) {
      growth.added_cap[rf] += load_after[rf] - load_before[rf];
    }
  }
}

std::pair<BnetPtr, BnetPtr> Rebuffer::planTreesForBestDriver(
    const BnetPtr& unbuffered_tree,
    sta::LibertyCell* current_cell,
    const DriverChoices& choices,
    const FixedDelay relaxation,
    TreeDriverEvaluation& eval)
{
  // Planning costs a full rebuffer per cell, and planning for more than the
  // fastest feasible cell gained no slack on the designs measured.  The one
  // plan must go to a cell the final choice can accept: a cell that fails
  // the upstream side-load check, or a tree over the planned cell's max cap,
  // would waste it and leave the feasible faster cells with no planned tree.
  // So the cell is picked by hurdle-adjusted slack among cells that pass the
  // leakage and side-load checks, and evaluateOption() refuses trees over
  // its max capacitance while planning.
  const BnetPtr& timing_tree = eval.trees[kTimingTreeIndex];
  sta::LibertyCell* best_cell = nullptr;
  FixedDelay best_slack = slackAtDriverPin(timing_tree);
  for (sta::LibertyCell* cell : choices.cells) {
    if (cell == current_cell) {
      continue;
    }
    // A cell over the leakage budget on its own fails with any tree.
    if (choices.leakage_budget) {
      const std::optional<float> leakage = resizer_->cellLeakage(cell);
      if (leakage && *leakage > *choices.leakage_budget) {
        continue;
      }
    }
    // Only plan for a cell that improves the current timing tree net of the
    // non-critical area-upsize hurdle and keeps upstream side loads feasible.
    const std::optional<FixedDelay> slack
        = slackWithDriverCell(eval, cell, kTimingTreeIndex);
    if (!slack) {
      continue;
    }
    const FixedDelay hurdle
        = areaUpsizeHurdle(current_cell, cell, choices.hurdle_delay);
    const FixedDelay effective = *slack - hurdle;
    // A new best must also keep the upstream side loads at its slack less
    // relaxation, the check bestSlackWithDriver() applies later.
    if (effective > best_slack) {
      if (upstreamSideLoadSlack(eval, cell) < *slack - relaxation) {
        continue;
      }
      best_slack = effective;
      best_cell = cell;
    }
  }
  if (best_cell == nullptr) {
    return {};
  }
  // Re-buffer the net from scratch for best_cell.
  return planForDriverCell(unbuffered_tree, timing_tree, best_cell, relaxation);
}

std::pair<BnetPtr, BnetPtr> Rebuffer::planForDriverCell(
    const BnetPtr& unbuffered_tree,
    const BnetPtr& baseline_tree,
    sta::LibertyCell* cell,
    const FixedDelay relaxation)
{
  sta::LibertyPort* out_port = cell->findLibertyPort(drvr_port_->name());
  if (out_port == nullptr) {
    return {};
  }
  // Driver timing and slew checks follow `cell` until this returns.
  const utl::SetAndRestore<sta::LibertyCell*> plan_cell(plan_cell_, cell);
  const utl::SetAndRestore<sta::LibertyPort*> plan_port(plan_port_, out_port);
  const utl::SetAndRestore<float> high_water_mark(drvr_load_high_water_mark_,
                                                  0.0f);

  // Keep driver resistance, slack correction, and failing-sink classification
  // aligned with candidate `cell` anchored to the buffered `baseline_tree`
  // during bulk fullyRebuffer().
  const BnetPtr& ref_tree = baseline_tree ? baseline_tree : unbuffered_tree;
  const FixedDelay saved_drvr_corr = plan_drvr_corr_;
  std::optional<utl::SetAndRestore<float>> drvr_r_guard;
  std::optional<utl::SetAndRestore<FixedDelay>> drvr_corr_guard;
  std::optional<utl::SetAndRestore<int>> net_fail_guard;
  if (in_fully_rebuffer_) {
    drvr_r_guard.emplace(plan_drvr_r_, computePlanDriverResistance());
    const FixedDelay cand_corr
        = clampToFixedDelay(std::get<1>(drvrPinTiming(ref_tree)), resizer_);
    drvr_corr_guard.emplace(plan_drvr_corr_, cand_corr);
    net_fail_guard.emplace(plan_net_failing_sinks_,
                           annotateFailingSinks(ref_tree, cand_corr));
  }

  BnetPtr timing_tree = unbuffered_tree;
  for (int i = 0; i < 3 && timing_tree; i++) {
    timing_tree = bufferForTiming(timing_tree);
  }
  BnetPtr area_tree = timing_tree;
  if (timing_tree && timing_tree->slackTransition() != nullptr) {
    const FixedDelay target = slackAtDriverPin(timing_tree) - relaxation;
    for (int i = 0; i < 5 && area_tree; i++) {
      area_tree = recoverArea(area_tree, target, static_cast<float>(1 + i) / 5);
    }
  }
  if (in_fully_rebuffer_) {
    annotateFailingSinks(ref_tree, saved_drvr_corr);
  }
  return {timing_tree, area_tree};
}

BnetPtr Rebuffer::withoutFirstBuffer(const BnetPtr& tree)
{
  BnetPtr node = tree;
  int layer = BufferedNet::null_layer;
  while (node->type() == BnetType::wire) {
    layer = node->layer();
    node = node->ref();
  }
  if (node->type() != BnetType::buffer) {
    return nullptr;
  }
  const BnetPtr& below = node->ref();
  // Keep a buffer that drives many sinks; removing it would leave the driver
  // a flat high-fanout net that is slow once routed.
  if (countDirectSinks(below) > kMaxWithoutFirstBufFanout) {
    return nullptr;
  }
  if (below->location() == tree->location()) {
    return below;
  }
  return addWire(below, tree->location(), layer);
}

Rebuffer::DriverChoices Rebuffer::driverChoices(sta::LibertyCell* current_cell,
                                                const BnetPtr& reference_tree)
{
  // The sizing leakage limit applies to the net, the driver and its buffers
  // together, relative to the current driver with `reference_tree`.  Applied
  // to the driver alone it refuses an upsized driver that replaces buffers
  // and lowers the net's leakage.
  const std::optional<float> current
      = netLeakage(current_cell, bufferLeakages(reference_tree));
  const std::optional<double> limit = resizer_->sizing_leakage_limit_;
  if (limit && current) {
    return {
        .cells = resizer_->getSwappableCellsAnyLeakage(current_cell),
        .leakage_budget = static_cast<float>(*limit * *current),
        .reference_leakage = current,
    };
  }
  return {
      .cells = resizer_->getSwappableCells(current_cell),
      .leakage_budget = std::nullopt,
      .reference_leakage = current,
  };
}

std::optional<std::vector<float>> Rebuffer::bufferLeakages(const BnetPtr& tree)
{
  std::optional<std::vector<float>> leakages(std::in_place);
  visitTree(
      [&](auto& recurse, int, const BnetPtr& bnet) -> int {
        switch (bnet->type()) {
          case BnetType::buffer: {
            const std::optional<float> buffer
                = resizer_->cellLeakage(bnet->bufferCell());
            if (leakages && buffer) {
              leakages->push_back(*buffer);
            } else {
              leakages.reset();
            }
            return recurse(bnet->ref());
          }
          case BnetType::wire:
          case BnetType::via:
            return recurse(bnet->ref());
          case BnetType::junction:
            return recurse(bnet->ref()) + recurse(bnet->ref2());
          case BnetType::load:
            return 0;
        }
        return 0;
      },
      tree);
  return leakages;
}

std::optional<float> Rebuffer::netLeakage(
    sta::LibertyCell* cell,
    const std::optional<std::vector<float>>& buffer_leakages)
{
  std::optional<float> leakage = resizer_->cellLeakage(cell);
  if (!leakage || !buffer_leakages) {
    return {};
  }
  // Summed from the driver in visit order, so the rounding is the same for
  // every caller.
  for (const float buffer : *buffer_leakages) {
    *leakage += buffer;
  }
  return leakage;
}

std::optional<float> Rebuffer::treeNetLeakage(TreeDriverEvaluation& eval,
                                              sta::LibertyCell* cell,
                                              const size_t tree_index)
{
  // Collect the buffer leakages of every tree once per evaluation.
  if (eval.buffer_leakages.empty()) {
    eval.buffer_leakages.reserve(eval.trees.size());
    for (const BnetPtr& tree : eval.trees) {
      eval.buffer_leakages.push_back(tree ? bufferLeakages(tree)
                                          : std::nullopt);
    }
  }
  return netLeakage(cell, eval.buffer_leakages[tree_index]);
}

bool Rebuffer::withinLeakageBudget(TreeDriverEvaluation& eval,
                                   const DriverChoices& choices,
                                   sta::LibertyCell* cell,
                                   const size_t tree_index)
{
  if (!choices.leakage_budget) {
    return true;
  }
  const std::optional<float> leakage = treeNetLeakage(eval, cell, tree_index);
  return !leakage || *leakage <= *choices.leakage_budget;
}

bool Rebuffer::withinReferenceLeakage(TreeDriverEvaluation& eval,
                                      const DriverChoices& choices,
                                      sta::LibertyCell* current_cell,
                                      sta::LibertyCell* cell,
                                      const size_t tree_index)
{
  // Compared on the cells alone when tree leakage is unknown.
  std::optional<float> cand_leak = treeNetLeakage(eval, cell, tree_index);
  std::optional<float> limit_leak = choices.reference_leakage;
  if (!cand_leak || !limit_leak) {
    cand_leak = resizer_->cellLeakage(cell);
    limit_leak = resizer_->cellLeakage(current_cell);
  }
  return !cand_leak || !limit_leak || *cand_leak <= *limit_leak;
}

std::optional<FixedDelay> Rebuffer::slackWithDriverCell(
    TreeDriverEvaluation& eval,
    sta::LibertyCell* cell,
    const size_t tree_index)
{
  // A resized driver never takes a tree reserved for the current one.
  if (tree_index == kAreaTreeIndex && eval.area_tree_cell != nullptr
      && cell != eval.area_tree_cell) {
    return {};
  }
  const auto [it, inserted] = eval.slacks.try_emplace({cell, tree_index});
  if (inserted) {
    it->second = slackWithDriverCell(eval.trees[tree_index], cell);
  }
  return it->second;
}

FixedDelay Rebuffer::upstreamSideLoadSlack(TreeDriverEvaluation& eval,
                                           sta::LibertyCell* cell)
{
  const auto it = eval.side_load_slacks.find(cell);
  if (it != eval.side_load_slacks.end()) {
    return it->second;
  }
  const FixedDelay slack = upstreamSideLoadSlack(cell);
  eval.side_load_slacks.emplace(cell, slack);
  return slack;
}

// Without a hurdle every failing net aims its sizing target at the best slack
// any cell reaches, so nets far from the worst slack upsize for slack that
// does not move WNS.  Outside the critical band a candidate that grows the
// driver area is scored slower by kAreaUpsizeHurdle x relative area growth x
// the driver gate delay, so a larger cell must beat a smaller one by more
// than the hurdle to raise the target.  Same-area swaps such as VT changes
// and critical nets pay nothing, and the smallest area meeting the target
// still wins.
FixedDelay Rebuffer::areaUpsizeHurdle(const sta::LibertyCell* current_cell,
                                      const sta::LibertyCell* cell,
                                      const sta::Delay hurdle_delay) const
{
  // No hurdle on a critical net, which chases slack at any area and gets a
  // zero hurdle_delay, or without a gate delay to scale it.
  if (hurdle_delay <= 0.0f) {
    return FixedDelay::ZERO;
  }
  // A candidate that does not grow area, such as a VT swap, is free.
  const float cur_area = current_cell->area();
  const float cand_area = cell->area();
  if (cur_area <= 0.0f || cand_area <= cur_area) {
    return FixedDelay::ZERO;
  }
  // kAreaUpsizeHurdle x relative area growth x driver gate delay, clamped
  // so the FixedDelay conversion cannot overflow.
  const float rel_area_inc = (cand_area / cur_area) - 1.0f;
  const float hurdle_sec = std::min(
      kAreaUpsizeHurdle * rel_area_inc * static_cast<float>(hurdle_delay),
      FixedDelay::INF.toSeconds() * 0.5f);
  return FixedDelay(hurdle_sec, resizer_);
}

FixedDelay Rebuffer::bestSlackWithDriver(TreeDriverEvaluation& eval,
                                         sta::LibertyCell* current_cell,
                                         const DriverChoices& choices,
                                         const FixedDelay relaxation)
{
  FixedDelay best_slack = -FixedDelay::INF;
  auto consider = [&](sta::LibertyCell* cell) {
    // Every tree driven by `cell` is ranked by its slack less this hurdle.
    const FixedDelay hurdle
        = areaUpsizeHurdle(current_cell, cell, choices.hurdle_delay);
    for (size_t i = 0; i < eval.trees.size(); i++) {
      if (!eval.trees[i] || !withinLeakageBudget(eval, choices, cell, i)) {
        continue;
      }
      const std::optional<FixedDelay> slack
          = slackWithDriverCell(eval, cell, i);
      if (!slack) {
        continue;
      }
      const FixedDelay effective = *slack - hurdle;
      if (effective <= best_slack) {
        continue;
      }
      // Keep upstream side loads no worse than this candidate's slack less
      // relaxation (which also ensures chooseTreeAndDriver() accepts `cell`
      // since effective <= *slack).
      const FixedDelay side_load_slack
          = cell == current_cell ? FixedDelay::INF
                                 : upstreamSideLoadSlack(eval, cell);
      if (side_load_slack < *slack - relaxation) {
        continue;
      }
      best_slack = effective;
    }
  };
  consider(current_cell);
  for (sta::LibertyCell* cell : choices.cells) {
    if (cell != current_cell) {
      consider(cell);
    }
  }
  return best_slack;
}

// Minimum slack gain for picking an equal-area tree/driver combination.
constexpr float kEqualAreaMinGain = 1e-12;

BnetPtr Rebuffer::chooseTreeAndDriver(TreeDriverEvaluation& eval,
                                      sta::LibertyCell* current_cell,
                                      const DriverChoices& choices,
                                      const FixedDelay slack_target,
                                      sta::LibertyCell*& chosen_cell)
{
  chosen_cell = current_cell;
  BnetPtr best_tree = nullptr;
  float best_area = std::numeric_limits<float>::max();
  FixedDelay best_slack = -FixedDelay::INF;
  float min_tree_area = std::numeric_limits<float>::max();
  for (const BnetPtr& tree : eval.trees) {
    if (tree) {
      min_tree_area = std::min(min_tree_area, tree->area());
    }
  }

  auto consider = [&](sta::LibertyCell* cell) {
    const float area_delta = cell->area() - current_cell->area();
    for (size_t i = 0; i < eval.trees.size(); i++) {
      const BnetPtr& tree = eval.trees[i];
      if (!tree) {
        continue;
      }
      const float area = tree->area() + area_delta;
      if (area > best_area || !withinLeakageBudget(eval, choices, cell, i)) {
        continue;
      }
      const std::optional<FixedDelay> slack
          = slackWithDriverCell(eval, cell, i);
      if (!slack || *slack < slack_target) {
        continue;
      }
      // An equal-area swap must gain real slack to be worth a resize, which
      // costs an upstream timing update.  On a passing net with a pick
      // already made, take the slack-only gain only if net leakage stays
      // within the reference leakage, so extra positive slack at equal area
      // does not raise leakage above the baseline.
      const bool better
          = area < best_area
            || (*slack > best_slack + FixedDelay(kEqualAreaMinGain, resizer_)
                && (slack_target < FixedDelay::ZERO || best_tree == nullptr
                    || withinReferenceLeakage(
                        eval, choices, current_cell, cell, i)));
      if (better) {
        if (cell != current_cell
            && upstreamSideLoadSlack(eval, cell) < slack_target) {
          return;
        }
        best_area = area;
        best_slack = *slack;
        best_tree = tree;
        chosen_cell = cell;
      }
    }
  };

  // The current cell first: its best feasible area bounds every other cell.
  consider(current_cell);
  sta::LibertyCellSeq cells = choices.cells;
  std::ranges::stable_sort(
      cells, [](const sta::LibertyCell* a, const sta::LibertyCell* b) {
        return a->area() < b->area();
      });
  for (sta::LibertyCell* cell : cells) {
    if (cell == current_cell) {
      continue;
    }
    // Cells are in increasing area, so once even the cheapest tree cannot
    // match the best area, no later cell can either.  Equal area is still
    // evaluated: a same-area cell with more slack wins the tie.
    if (min_tree_area + cell->area() - current_cell->area() > best_area) {
      break;
    }
    consider(cell);
  }
  return best_tree;
}

bool Rebuffer::loadSlewSatisfactory(sta::LibertyPort* driver,
                                    const BnetPtr& bnet)
{
  const float r_drvr = (driver == drvr_port_ && pin_ != nullptr)
                           ? resizer_->driveResistance(pin_)
                           : driver->driveResistance();
  return r_drvr * bnet->cap()
         <= maxSlewMargined(std::min(bnet->maxLoadSlew(), net_clk_slew_limit_));
}

FixedDelay Rebuffer::slackAtDriverPin(const BufferedNetPtr& bnet)
{
  sta::Delay correction;
  std::tie(std::ignore, correction, std::ignore) = drvrPinTiming(bnet);
  return bnet->slack() + FixedDelay(correction, resizer_);
}

std::optional<FixedDelay> Rebuffer::evaluateOption(const BnetPtr& option,
                                                   // Only used for debug print.
                                                   int index)
{
  // While planning for another driver cell, refuse trees over that cell's
  // max capacitance, as slackWithDriverCell() would later.
  if (plan_port_ != nullptr && exceedsMaxCap(plan_port_, option->cap())) {
    return {};
  }

  sta::Delay correction;
  sta::Slew slew;
  std::tie(std::ignore, correction, slew) = drvrPinTiming(option);
  FixedDelay slack = option->slack() + FixedDelay(correction, resizer_);

  sta::LibertyPort* drvr_port = plan_port_ != nullptr ? plan_port_ : drvr_port_;
  if (!loadSlewSatisfactory(drvr_port, option)) {
    return {};
  }

  // Refuse buffering option if we are violating max slew on the driver pin.
  // There's one exception: If we previously observed satisfactory slew with
  // an even higher load, ficticiously assume this load satisfies max slew.
  // This is a precaution against non-monotonic slew vs load data which would
  // cause inconsistencies in the algorithm.
  if (slew > drvr_pin_max_slew_ && option->cap() > drvr_load_high_water_mark_) {
    return {};
  }

  drvr_load_high_water_mark_
      = std::max(option->cap(), drvr_load_high_water_mark_);

  debugPrint(logger_,
             RSZ,
             "rebuffer",
             2,
             "option {:3d}: {:2d} buffers {:.2f} area slack {} cap {}",
             index,
             option->bufferCount(),
             option->area(),
             delayAsString(slack.toSeconds(), 3, this),
             units_->capacitanceUnit()->asString(option->cap()));
  return slack;
}

static BnetPtr stripWireOnBnet(BnetPtr ptr)
{
  while (ptr->type() == BnetType::wire || ptr->type() == BnetType::via) {
    ptr = ptr->ref();
  }
  return ptr;
}

static BnetPtr stripWiresAndBuffersOnBnet(BnetPtr ptr)
{
  while (ptr->type() == BnetType::wire || ptr->type() == BnetType::buffer
         || ptr->type() == BnetType::via) {
    ptr = ptr->ref();
  }
  return ptr;
}

static const sta::RiseFallBoth* combinedTransition(const sta::RiseFallBoth* a,
                                                   const sta::RiseFallBoth* b)
{
  if (a == b) {
    return a;
  }
  if (a == nullptr) {
    return b;
  }
  if (b == nullptr) {
    return a;
  }
  return sta::RiseFallBoth::riseFall();
}

static BufferedNetPtr createBnetJunction(Resizer* resizer,
                                         const BufferedNetPtr& p,
                                         const BufferedNetPtr& q,
                                         odb::Point location)
{
  BufferedNetPtr junc = make_shared<BufferedNet>(
      BufferedNetType::junction, location, p, q, resizer);
  junc->setSlackTransition(
      combinedTransition(p->slackTransition(), q->slackTransition()));
  junc->setSlack(std::min(p->slack(), q->slack()));
  return junc;
}

float Rebuffer::maxSlewMargined(float max_slew)
{
  return max_slew * (1.0 - slew_margin_ / 100.0);
}

float Rebuffer::maxCapMargined(float max_cap)
{
  return max_cap * (1.0 - cap_margin_ / 100.0);
}

bool Rebuffer::exceedsMaxCap(const sta::LibertyPort* port, const float cap)
{
  // STA checks the limit of each scene's library, not of the library the
  // netlist was linked to.
  for (const sta::Scene* scene : sta_->scenes()) {
    bool cap_limit_exists = false;
    float cap_limit = 0.0f;
    scenePort(port, scene, max_)
        ->capacitanceLimit(max_, cap_limit, cap_limit_exists);
    if (cap_limit_exists && cap > maxCapMargined(cap_limit)) {
      return true;
    }
  }
  return false;
}

float Rebuffer::computePlanDriverResistance() const
{
  if (plan_port_ != nullptr) {
    return plan_port_->driveResistance();
  }
  if (pin_ != nullptr) {
    return resizer_->driveResistance(pin_);
  }
  if (drvr_port_ != nullptr) {
    return drvr_port_->driveResistance();
  }
  return 0.0f;
}

bool Rebuffer::canSkipBufferDrcSafe(const BnetPtr& opt, int next_segment_wl)
{
  // Ensure strong_driver can drive opt across any upstream wire segment all
  // the way to the root driver so ancestor wire nodes keep a DRC-valid option.
  const BufferSize& strong_driver = buffer_sizes_.back();
  const int to_drvr_wl
      = std::max(next_segment_wl,
                 static_cast<int>(odb::Point::manhattanDistance(opt->location(),
                                                                drvr_loc_)));
  if (!bufferSizeCanDriveLoad(strong_driver, opt, to_drvr_wl)) {
    return false;
  }
  // Ensure the actual net driver (or candidate plan_port_) can drive opt
  // without violating max_cap, load slew, or driver pin max slew.
  sta::LibertyPort* active_drvr
      = plan_port_ != nullptr ? plan_port_ : drvr_port_;
  if (active_drvr != nullptr) {
    if (exceedsMaxCap(active_drvr, opt->cap())
        || !loadSlewSatisfactory(active_drvr, opt)) {
      return false;
    }
    const sta::Slew drvr_slew = std::get<2>(drvrPinTiming(opt));
    if (drvr_slew > drvr_pin_max_slew_
        && opt->cap() > drvr_load_high_water_mark_) {
      return false;
    }
  }
  return true;
}

int Rebuffer::annotateFailingSinks(const BnetPtr& node,
                                   const FixedDelay drvr_corr,
                                   const FixedDelay upstream_delay)
{
  switch (node->type()) {
    case BnetType::load: {
      if (node->slackTransition() == nullptr
          || node->slack() >= FixedDelay::INF) {
        node->setFailingSinkCount(0);
        return 0;
      }
      const FixedDelay post_wire_slack
          = node->slack() + drvr_corr - upstream_delay;
      const int failing = post_wire_slack < FixedDelay::ZERO ? 1 : 0;
      node->setFailingSinkCount(failing);
      return failing;
    }
    case BnetType::wire:
    case BnetType::via:
    case BnetType::buffer: {
      const int failing = annotateFailingSinks(
          node->ref(), drvr_corr, upstream_delay + node->delay());
      node->setFailingSinkCount(failing);
      return failing;
    }
    case BnetType::junction: {
      const int failing
          = annotateFailingSinks(node->ref(), drvr_corr, upstream_delay)
            + annotateFailingSinks(node->ref2(), drvr_corr, upstream_delay);
      node->setFailingSinkCount(failing);
      return failing;
    }
  }
  return 0;
}

double Rebuffer::branchTnsLoss(const BnetPtr& node,
                               const double base_offset,
                               const double delta,
                               const double downstream_delay)
{
  switch (node->type()) {
    case BnetType::load: {
      if (node->slackTransition() == nullptr
          || node->slack() >= FixedDelay::INF) {
        return 0.0;
      }
      const double sink_s
          = node->slack().toSeconds() + base_offset - downstream_delay;
      return std::max(0.0,
                      std::min(0.0, sink_s) - std::min(0.0, sink_s + delta));
    }
    case BnetType::wire:
    case BnetType::via:
    case BnetType::buffer:
      return branchTnsLoss(node->ref(),
                           base_offset,
                           delta,
                           downstream_delay + node->delay().toSeconds());
    case BnetType::junction:
      return branchTnsLoss(node->ref(), base_offset, delta, downstream_delay)
             + branchTnsLoss(
                 node->ref2(), base_offset, delta, downstream_delay);
  }
  return 0.0;
}

bool Rebuffer::bufferSizeCanDriveLoad(const BufferSize& size,
                                      const BnetPtr& bnet,
                                      int extra_wire_length)
{
  double wire_res, wire_cap;
  estimate_parasitics_->wireSignalRC(corner_, wire_res, wire_cap);

  const float segment_cap = resizer_->dbuToMeters(extra_wire_length) * wire_cap;
  const float segment_res = resizer_->dbuToMeters(extra_wire_length) * wire_res;

  const float load_slew
      = size.driver_resistance * (bnet->cap() + segment_cap)
        + segment_cap * segment_res * resizer_->slew_shape_factor_ / 2;

  bool load_slew_satisfied = load_slew <= maxSlewMargined(std::min(
                                 bnet->maxLoadSlew(), net_clk_slew_limit_));
  bool max_cap_satisfied = (bnet->cap() + segment_cap) <= size.margined_max_cap;
  return load_slew_satisfied && max_cap_satisfied;
}

int Rebuffer::wireLengthLimitImpliedByLoadSlew(sta::LibertyCell* cell)
{
  sta::LibertyPort *in, *out;
  cell->bufferPorts(in, out);

  const float r_drvr = out->driveResistance();
  double wire_res, wire_cap;
  estimate_parasitics_->wireSignalRC(corner_, wire_res, wire_cap);

  const float max_slew = maxSlewMargined(resizer_->maxInputSlew(in, corner_));

  const double a = wire_res * wire_cap * resizer_->slew_shape_factor_ / 2;
  const double b
      = (r_drvr * wire_cap)
        + (wire_res * in->capacitance() * resizer_->slew_shape_factor_);
  const double c = (r_drvr * in->capacitance()) - max_slew;
  const double D = b * b - 4 * a * c;

  if (D < 0) {
    logger_->error(RSZ,
                   2010,
                   "cannot determine wire length limit implied by load slew on "
                   "cell {} in corner {}",
                   cell->name(),
                   corner_->name());
  }

  const double meters = (-b + std::sqrt(D)) / (2 * a);

  if (meters > 1) {
    // no limit
    return std::numeric_limits<int>::max();
  }

  if (meters < 0 || resizer_->metersToDbu(meters) == 0) {
    logger_->error(RSZ,
                   2011,
                   "cannot determine wire length limit implied by load slew on "
                   "cell {} in corner {}",
                   cell->name(),
                   corner_->name());
  }

  debugPrint(logger_,
             RSZ,
             "rebuffer",
             1,
             "wire length limiy implied by max load slew {:.2e} meters, {} dbu",
             meters,
             resizer_->metersToDbu(meters));
  return resizer_->metersToDbu(meters);
}

int Rebuffer::wireLengthLimitImpliedByMaxCap(sta::LibertyCell* cell)
{
  sta::LibertyPort *in, *out;
  cell->bufferPorts(in, out);

  bool cap_limit_exists;
  float cap_limit;
  out->capacitanceLimit(max_, cap_limit, cap_limit_exists);

  if (cap_limit_exists) {
    double wire_res, wire_cap;
    estimate_parasitics_->wireSignalRC(corner_, wire_res, wire_cap);
    double slack = maxCapMargined(cap_limit) - in->capacitance();
    return std::max(0, resizer_->metersToDbu(slack / wire_cap));
  }

  return std::numeric_limits<int>::max();
}

int middleValue(int a, int b, int c)
{
  if (b < a) {
    std::swap(a, b);
  }

  if (c > b) {
    return b;
  } else if (c > a) {
    return c;
  } else {
    return a;
  }
}

BnetPtr Rebuffer::attemptTopologyRewrite(const BnetPtr& node,
                                         const BnetPtr& left,
                                         const BnetPtr& right,
                                         float best_cap)
{
  FixedDelay junc_slack = std::min(left->slack(), right->slack());

  // Diversify topology and provide shortcut for critical paths.
  //
  // If we encounter:
  //
  //     +-----[buffer*]- a
  //     |
  // ----+
  //     |   +-[buffer*]- b
  //     |   |
  //     +---+
  //         |
  //         +---------- (critical)
  //
  // with at least one [buffer*] site occupied, we rewrite to:
  //
  //     +-------------- (critical)
  //     |
  // ----+
  //     |           +-- b
  //     |           |
  //     +-[buffer]--+
  //                 |
  //                 +-- a
  //
  // provided some additional criteria are met (see code).
  //
  BnetPtr crit1, aux1;
  if (left->slack() < right->slack()) {
    crit1 = stripWireOnBnet(left);
    aux1 = stripWireOnBnet(right);
  } else {
    crit1 = stripWireOnBnet(right);
    aux1 = stripWireOnBnet(left);
  }
  if (crit1->type() == BnetType::junction) {
    BnetPtr crit2 = crit1->ref(), aux2 = crit1->ref2();
    if (crit2->slack() > aux2->slack()) {
      std::swap(crit2, aux2);
    }
    aux2 = stripWireOnBnet(aux2);
    if (aux1->type() == BnetType::buffer || aux2->type() == BnetType::buffer) {
      aux1 = stripWiresAndBuffersOnBnet(aux1);
      aux2 = stripWiresAndBuffersOnBnet(aux2);
      crit2 = stripWiresAndBuffersOnBnet(crit2);

      odb::Point p1 = aux1->location();
      odb::Point p2 = aux2->location();
      odb::Point p3 = crit2->location();
      odb::Point junction_point = {middleValue(p1.x(), p2.x(), p3.x()),
                                   middleValue(p1.y(), p2.y(), p3.y())};

      const BnetPtr in1 = addWire(aux1, junction_point, -1);
      const BnetPtr in2 = addWire(aux2, junction_point, -1);
      const BnetPtr junc1
          = addWire(createBnetJunction(resizer_, in1, in2, junction_point),
                    node->location(),
                    -1);
      const BnetPtr in3 = addWire(crit2, node->location(), -1);

      // Find a buffer size with smallest input pin capacitance such that
      // crit2 stays being the critical branch; if none can be found
      // abort rewriting
      for (const BufferSize& size : buffer_sizes_) {
        sta::LibertyPort *in, *out;
        size.cell->bufferPorts(in, out);

        if (sta::fuzzyGreaterEqual(in->capacitance() + in3->cap(), best_cap)
            || sta::fuzzyGreaterEqual(in->capacitance() + in3->cap(),
                                      left->cap() + right->cap())
            || junc1->slack() - size.intrinsic_delay < junc_slack) {
          break;
        }

        const FixedDelay buffer_delay
            = bufferDelay(size.cell, junc1->slackTransition(), junc1->cap());
        const FixedDelay buffer_slack = junc1->slack() - buffer_delay;

        if (buffer_slack >= junc_slack && bufferSizeCanDriveLoad(size, junc1)) {
          // We are comitting to the rewrite
          BnetPtr buffer = make_shared<BufferedNet>(BnetType::buffer,
                                                    node->location(),
                                                    size.cell,
                                                    junc1,
                                                    corner_,
                                                    resizer_,
                                                    estimate_parasitics_);
          buffer->setSlack(buffer_slack);
          buffer->setSlackTransition(junc1->slackTransition());
          buffer->setDelay(buffer_delay);
          return createBnetJunction(resizer_, buffer, in3, node->location());
        }
      }
    }
  }

  return {};
}

static std::optional<int> findWireLayer(BnetPtr node)
{
  while (node->type() != BnetType::wire && node->type() != BnetType::load
         && node->type() != BnetType::junction) {
    node = node->ref();
  }
  if (node->type() == BnetType::wire) {
    return {node->layer()};
  }
  return {};
}

// Lengths of the upstream stage of an evenly spaced chain, relative to its
// other stages.
constexpr std::array<float, 3> kUpstreamStageFractions{1.0f, 0.5f, 0.25f};

// The point `distance` along a Manhattan path from `from` to `to`, moving in
// x and y in proportion to the remaining offsets.
static odb::Point stepToward(const odb::Point& from,
                             const odb::Point& to,
                             const int distance)
{
  int dx = to.x() - from.x();
  int dy = to.y() - from.y();
  if (abs(dx) + abs(dy) >= distance) {
    const float ratio
        = static_cast<float>(abs(dx)) / static_cast<float>(abs(dx) + abs(dy));
    const int dx_abs = std::min(static_cast<int>(ratio * distance), distance);
    const int dy_abs = distance - dx_abs;
    dx = dx > 0 ? dx_abs : -dx_abs;
    dy = dy > 0 ? dy_abs : -dy_abs;
  }
  odb::Point point = from;
  point.addX(dx);
  point.addY(dy);
  return point;
}

BnetPtr Rebuffer::bufferAt(const BnetPtr& head,
                           const odb::Point location,
                           const int layer,
                           BufferSize& size)
{
  const BnetPtr wire_head = addWire(head, location, layer);
  if (!bufferSizeCanDriveLoad(size, wire_head, 0)) {
    return nullptr;
  }
  // The buffer delay depends on wire_head->slackTransition().
  const FixedDelay buffer_delay
      = bufferDelay(size.cell, wire_head->slackTransition(), wire_head->cap());
  BnetPtr buffer = make_shared<BufferedNet>(BnetType::buffer,
                                            location,
                                            size.cell,
                                            wire_head,
                                            corner_,
                                            resizer_,
                                            estimate_parasitics_);
  buffer->setSlack(wire_head->slack() - buffer_delay);
  buffer->setSlackTransition(wire_head->slackTransition());
  buffer->setDelay(buffer_delay);
  return buffer;
}

BnetPtr Rebuffer::evenlySpacedChain(const BnetPtr& head,
                                    const odb::Point target_location,
                                    const int layer,
                                    BufferSize& size,
                                    const int count,
                                    const float upstream_fraction)
{
  const odb::Point start = head->location();
  const double length = odb::Point::manhattanDistance(target_location, start);
  const double spacing = length / (count + upstream_fraction);
  BnetPtr chain = head;
  for (int i = 1; i <= count && chain; i++) {
    const int distance = static_cast<int>(spacing * i);
    chain = bufferAt(
        chain, stepToward(start, target_location, distance), layer, size);
  }
  return chain;
}

// Find ranked timing-optimized buffering choices over the provided tree.
std::vector<Rebuffer::RankedOption> Rebuffer::bufferForTimingTopK(
    const BnetPtr& tree,
    bool allow_topology_rewrite,
    int max_plans)
{
  const utl::SetAndRestore<bool> reset_skipped(guard_skipped_in_bft_, false);
  const utl::SetAndRestore<double> reset_up_res(upstream_tree_res_, 0.0);
  const utl::SetAndRestore<double> reset_up_self_d(upstream_tree_self_d_, 0.0);
  sta::LibertyPort* strong_driver;
  {
    sta::LibertyPort* dummy;
    buffer_sizes_.back().cell->bufferPorts(dummy, strong_driver);
  }

  BnetSeq top_opts = visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> BnetSeq {
        switch (node->type()) {
          case BnetType::via:
          case BnetType::buffer:
          case BnetType::wire: {
            int layer = -1;
            if (auto wire_layer = findWireLayer(node)) {
              layer = wire_layer.value();
            }

            BnetPtr ref = stripWiresAndBuffersOnBnet(node->ref());
            odb::Point ref_location = ref->location();
            odb::Point target_location = node->location();
            const int segment_wl
                = odb::Point::manhattanDistance(target_location, ref_location);

            double wire_res, wire_cap;
            if (layer == BufferedNet::null_layer) {
              estimate_parasitics_->wireSignalRC(corner_, wire_res, wire_cap);
            } else {
              estimate_parasitics_->layerRC(
                  resizer_->db_->getTech()->findRoutingLayer(layer),
                  corner_,
                  wire_res,
                  wire_cap);
            }

            BnetSeq opts;
            {
              // Accumulate actual upstream tree resistance and Elmore
              // self-delay along the root-to-node path so descendant options
              // see a true upper bound on upstream resistance even on
              // non-monotone Steiner trees.
              const double seg_len_m = resizer_->dbuToMeters(segment_wl);
              const double seg_res = seg_len_m * wire_res;
              const double seg_cap = seg_len_m * wire_cap;
              const double next_up_res = upstream_tree_res_ + seg_res;
              const double next_up_self_d = upstream_tree_self_d_
                                            + upstream_tree_res_ * seg_cap
                                            + 0.5 * seg_res * seg_cap;
              const utl::SetAndRestore<double> up_res(upstream_tree_res_,
                                                      next_up_res);
              const utl::SetAndRestore<double> up_self_d(upstream_tree_self_d_,
                                                         next_up_self_d);
              opts = recurse(ref);
            }
            BnetSeq wired_opts;
            wired_opts.reserve(opts.size());

            for (BnetPtr& opt : opts) {
              BufferSize& strong_driver = buffer_sizes_.back();
              if (bufferSizeCanDriveLoad(strong_driver, opt, segment_wl)) {
                wired_opts.push_back(addWire(opt, target_location, layer));
              }
            }
            for (auto& size : buffer_sizes_) {
              // Pick the best downstream choice
              BufferSize::Asymptotics& asymptotics
                  = size.long_wire_asymptotics[layer];
              float target_load = asymptotics.input_cap
                                  + asymptotics.buffer_spacing * wire_cap;
              float best_appraisal = -std::numeric_limits<float>::infinity();
              BnetPtr head;
              for (auto& opt : opts) {
                float appraisal = opt->slack().toSeconds()
                                  - asymptotics.delay_per_farad * opt->cap();
                if (appraisal > best_appraisal && opt->cap() < target_load) {
                  head = opt;
                  best_appraisal = appraisal;
                }
              }

              if (head && wire_cap > 0.0) {
                utl::DebugScopedTimer timer(long_wire_stepping_runtime_);
                // Chains are wired to the segment's upstream end and kept in
                // increasing cap order.
                auto add_chain = [&](BnetPtr chain) {
                  const int remaining_wl = odb::Point::manhattanDistance(
                      target_location, chain->location());
                  BufferSize& strong_driver = buffer_sizes_.back();
                  if (!bufferSizeCanDriveLoad(
                          strong_driver, chain, remaining_wl)) {
                    return;
                  }
                  chain = addWire(chain, target_location, layer);
                  auto it = std::ranges::find_if(
                      wired_opts, [&](const BnetPtr& opt) {
                        return opt->cap() >= chain->cap();
                      });
                  wired_opts.insert(it, std::move(chain));
                };

                // Step from the load end at the asymptotic spacing.
                BnetPtr stepped = head;
                int stepped_count = 0;
                while (true) {
                  const int remaining_wl = odb::Point::manhattanDistance(
                      target_location, stepped->location());
                  const int step_wl = resizer_->metersToDbu(
                      (target_load - stepped->cap()) / wire_cap);
                  if (step_wl >= remaining_wl) {
                    break;
                  }
                  stepped = bufferAt(
                      stepped,
                      stepToward(stepped->location(), target_location, step_wl),
                      layer,
                      size);
                  if (!stepped) {
                    break;
                  }
                  stepped_count++;
                }
                if (stepped && stepped_count > 0) {
                  add_chain(stepped);
                }

                // Stepping leaves the remainder on the upstream side; also
                // offer the same and one more buffer spaced evenly, with
                // the upstream stage a fraction of the others for a weak
                // upstream driver.
                if (stepped_count > 0) {
                  for (const int count : {stepped_count, stepped_count + 1}) {
                    for (const float fraction : kUpstreamStageFractions) {
                      BnetPtr even = evenlySpacedChain(
                          head, target_location, layer, size, count, fraction);
                      if (even) {
                        add_chain(even);
                      }
                    }
                  }
                }
              }
            }

            insertBufferOptions(wired_opts, level, 0);
            return wired_opts;
          }

          case BnetType::junction: {
            const BnetSeq& opts_left = recurse(node->ref());
            const BnetSeq& opts_right = recurse(node->ref2());

            BnetSeq opts;
            opts.reserve(std::max(opts_left.size(), opts_right.size()));
            float best_cap = sta::INF;

            auto li = opts_left.rbegin(), lend = opts_left.rend();
            auto ri = opts_right.rbegin(), rend = opts_right.rend();

            while (li != lend && ri != rend) {
              while (li + 1 != lend && (*(li + 1))->slack() >= (*ri)->slack()) {
                li++;
              }
              while (ri + 1 != rend && (*(ri + 1))->slack() >= (*li)->slack()) {
                ri++;
              }

              bool rewrote = false;
              BnetPtr junc;

              if (allow_topology_rewrite) {
                junc = attemptTopologyRewrite(node, *li, *ri, best_cap);
                if (junc) {
                  rewrote = true;
                }
              }

              if (!rewrote) {
                junc = createBnetJunction(resizer_, *li, *ri, node->location());
              }

              if (junc->fanout() <= fanout_limit_) {
                debugPrint(logger_,
                           RSZ,
                           "rebuffer",
                           3,
                           "{:{}s}{}{}",
                           "",
                           level,
                           rewrote ? "(rewritten) " : "",
                           junc->to_string(resizer_));

                best_cap = junc->cap();
                opts.push_back(std::move(junc));
              }

              while (true) {
                // increment either li or ri, whichever leads to smaller slack
                // decrease
                FixedDelay next_li_slack = (li + 1 != lend)
                                               ? (*(li + 1))->slack()
                                               : -FixedDelay::INF;
                FixedDelay next_ri_slack = (ri + 1 != rend)
                                               ? (*(ri + 1))->slack()
                                               : -FixedDelay::INF;

                if (next_li_slack > next_ri_slack) {
                  li++;
                } else {
                  ri++;
                }

                if (li == lend || ri == rend
                    || (*li)->cap() + (*ri)->cap() < best_cap) {
                  break;
                }
              }
            }
            std::ranges::reverse(opts);
            return opts;
          }

          case BufferedNetType::load: {
            debugPrint(logger_,
                       RSZ,
                       "rebuffer",
                       3,
                       "{:{}s}{}",
                       "",
                       level,
                       node->to_string(resizer_));
            return {node};
          }
          default:
            logger_->error(RSZ, 1004, "unhandled BufferedNet type");
        }
      },
      tree);

  std::vector<RankedOption> selected
      = top_opts.empty() ? std::vector<RankedOption>{}
                         : selectTimingOptions(top_opts, max_plans);
  const bool drvr_cap_violated
      = !selected.empty() && plan_port_ == nullptr && drvr_port_ != nullptr
        && exceedsMaxCap(drvr_port_, selected.front().option->cap());
  if (in_fully_rebuffer_ && guard_skipped_in_bft_
      && (selected.empty() || drvr_cap_violated)) {
    // Retry once without the branch-shield guard if skipping a child branch
    // shield caused merged root/interior branches to exceed driver or upstream
    // DRC limits.
    const utl::SetAndRestore<bool> no_guard(in_fully_rebuffer_, false);
    return bufferForTimingTopK(tree, allow_topology_rewrite, max_plans);
  }
  if (top_opts.empty()) {
    warnNoDesignRuleSolution();
    return {};
  }

  return selected;
}

void Rebuffer::warnTopPortDriver(const sta::Pin* drvr_pin)
{
  logger_->warn(RSZ,
                2020,
                "rebuffering does not support top port as the driver pin: {}",
                network_->name(drvr_pin));
}

void Rebuffer::warnBufferedNetFailed(const sta::Pin* drvr_pin)
{
  logger_->warn(RSZ,
                75,
                "makeBufferedNet failed for driver {}",
                network_->pathName(drvr_pin));
}

void Rebuffer::errorAreaRecoveryFailed()
{
  logger_->error(RSZ, 2022, "failed area recovery");
}

void Rebuffer::errorAreaRecoveryUnreproducible()
{
  logger_->error(
      RSZ,
      501,
      "buffering pin {} failed: area recovery cannot reproduce solution",
      network_->name(pin_));
}

void Rebuffer::warnPathTraceFailed(const sta::Pin* load_pin)
{
  if (countWorkerWarning(2006)) {
    return;
  }
  logger_->warn(RSZ,
                2006,
                "failed to trace timing path for load {} when buffering {}",
                network_->name(load_pin),
                network_->name(pin_));
}

void Rebuffer::warnNoDesignRuleSolution()
{
  if (countWorkerWarning(2009)) {
    return;
  }
  logger_->warn(RSZ,
                2009,
                "Skipping buffering because no valid buffering solution "
                "satisfying the design rules can be found for net "
                "connected to pin {}.",
                network_->name(pin_));
}

void Rebuffer::warnNoViableBuffering(const sta::Pin* drvr_pin, const int rounds)
{
  if (countWorkerWarning(2021)) {
    return;
  }
  logger_->warn(RSZ,
                2021,
                "cannot find a viable buffering solution on pin {} after {} "
                "rounds of buffering (no solution meets design rules)",
                network_->name(drvr_pin),
                rounds);
}

bool Rebuffer::countWorkerWarning(const int id)
{
  // Only a worker planner owns a delay calculator (see initForPlanning()).
  if (owned_delay_calc_ == nullptr) {
    return false;
  }
  ++worker_warning_counts_[id];
  return true;
}

bool Rebuffer::timingOrder(const RankedOption& lhs, const RankedOption& rhs)
{
  if (lhs.unconstrained != rhs.unconstrained) {
    return lhs.unconstrained;
  }
  if (lhs.slack.toSeconds() != rhs.slack.toSeconds()) {
    return lhs.slack > rhs.slack;
  }
  if (lhs.option->cap() != rhs.option->cap()) {
    return lhs.option->cap() < rhs.option->cap();
  }
  if (lhs.option->area() != rhs.option->area()) {
    return lhs.option->area() < rhs.option->area();
  }
  return lhs.option->bufferCount() < rhs.option->bufferCount();
}

bool Rebuffer::areaOrder(const RankedOption& lhs, const RankedOption& rhs)
{
  if (lhs.meets_target != rhs.meets_target) {
    return lhs.meets_target;
  }
  if (lhs.preserves_best_slack != rhs.preserves_best_slack) {
    return lhs.preserves_best_slack;
  }
  if (!lhs.preserves_best_slack
      && lhs.slack.toSeconds() != rhs.slack.toSeconds()) {
    return lhs.slack > rhs.slack;
  }
  if (lhs.meets_target && lhs.preserves_best_slack
      && lhs.option->area() != rhs.option->area()) {
    return lhs.option->area() < rhs.option->area();
  }
  if (lhs.option->cap() != rhs.option->cap()) {
    return lhs.option->cap() < rhs.option->cap();
  }
  if (lhs.option->bufferCount() != rhs.option->bufferCount()) {
    return lhs.option->bufferCount() < rhs.option->bufferCount();
  }
  if (lhs.slack.toSeconds() != rhs.slack.toSeconds()) {
    return lhs.slack > rhs.slack;
  }
  return lhs.index < rhs.index;
}

FixedDelay Rebuffer::slackLossFloor(const FixedDelay best_slack) const
{
  const float slack_loss_budget = best_slack.toSeconds() < 0.0f
                                      ? kNegativeSlackLossBudget
                                      : kPositiveSlackLossBudget;
  return best_slack - FixedDelay(slack_loss_budget, resizer_);
}

std::vector<Rebuffer::RankedOption> Rebuffer::selectTimingOptions(
    const BnetSeq& top_opts,
    const int max_plans)
{
  if (max_plans == 1) {
    FixedDelay best_slack = -FixedDelay::INF;
    BufferedNetPtr best_option = nullptr;
    int best_index = 0;
    int i = 1;
    debugPrint(logger_, RSZ, "rebuffer", 2, "timing-optimized options");
    for (const BufferedNetPtr& p : top_opts) {
      // Find slack for drvr_pin into option.
      std::optional<FixedDelay> slack = evaluateOption(p, i);

      if (!slack) {
        // ignore this option as it doesn't pass ERC
        continue;
      }

      if (best_option == nullptr
          || p->slackTransition() == nullptr /* buffer tree unconstrained */
          || slack.value() > best_slack) {
        best_slack = slack.value();
        best_option = p;
        best_index = i;
      }
      i++;
    }

    if (best_option) {
      debugPrint(logger_, RSZ, "rebuffer", 2, "best option {}", best_index);
      return {RankedOption{
          .option = best_option,
          .slack = best_slack,
          .unconstrained = best_option->slackTransition() == nullptr,
          .index = best_index}};
    }

    debugPrint(logger_, RSZ, "rebuffer", 2, "no available option");
    return {};
  }

  std::vector<RankedOption> ranked_options;
  ranked_options.reserve(top_opts.size());
  int i = 1;
  debugPrint(logger_, RSZ, "rebuffer", 2, "timing-optimized options");
  for (const BufferedNetPtr& p : top_opts) {
    // Find slack for drvr_pin into option.
    std::optional<FixedDelay> slack = evaluateOption(p, i);

    if (!slack) {
      // ignore this option as it doesn't pass ERC
      continue;
    }

    ranked_options.push_back({.option = p,
                              .slack = slack.value(),
                              .unconstrained = p->slackTransition() == nullptr,
                              .index = i});
    i++;
  }

  std::ranges::sort(ranked_options, timingOrder);

  if (!ranked_options.empty()) {
    debugPrint(logger_,
               RSZ,
               "rebuffer",
               2,
               "best option {}",
               ranked_options.front().index);
  } else {
    debugPrint(logger_, RSZ, "rebuffer", 2, "no available option");
  }

  const int selected_count
      = std::min(max_plans, static_cast<int>(ranked_options.size()));
  ranked_options.erase(ranked_options.begin() + selected_count,
                       ranked_options.end());
  return ranked_options;
}

// Find initial timing-optimized buffering choice over the provided tree.
BnetPtr Rebuffer::bufferForTiming(const BnetPtr& tree,
                                  bool allow_topology_rewrite)
{
  const std::vector<RankedOption> top_options
      = bufferForTimingTopK(tree, allow_topology_rewrite, 1);
  if (top_options.empty()) {
    return nullptr;
  }

  return top_options.front().option;
}

static void pruneCapVsAreaOptions(sta::StaState* sta, BufferedNetSeq& options)
{
  std::ranges::sort(
      options,
      [](const BufferedNetPtr& option1, const BufferedNetPtr& option2) {
        return std::make_tuple(option1->area(), option1->cap())
               < std::make_tuple(option2->area(), option2->cap());
      });

  if (options.empty()) {
    return;
  }

  float lowest_cap_seen = options[0]->cap();
  size_t si = 1;
  for (size_t pi = si; pi < options.size(); pi++) {
    const BufferedNetPtr& p = options[pi];
    float cap = p->cap();
    // If cap is the same or worse than lowest_cap_seen, remove solution p.
    if (sta::fuzzyLess(cap, lowest_cap_seen)) {
      // Otherwise copy the survivor down.
      options[si++] = p;
      lowest_cap_seen = cap;
    }
  }
  options.resize(si);
  std::ranges::reverse(options);
}

// Used in area recovery: we need to make sure that there will always be
// one good option passing all ERCs and other constraints. To that end
// we may need to insert an "assured" option, i.e. an option which is no
// worse (in the sense of `BufferedNet::metrics()`) than the option selected,
// on the current node, in the previous pass over the tree. This is supposed
// to be a rare occurrence and when it happens, we use this helper.
void Rebuffer::insertAssuredOption(BnetSeq& opts,
                                   BnetPtr assured_opt,
                                   int level)
{
  auto it = std::ranges::find_if(opts, [&](const BnetPtr& opt) {
    return opt->cap() >= assured_opt->cap();
  });
  debugPrint(logger_,
             RSZ,
             "rebuffer",
             3,
             "{:{}s}assured fixup: {}",
             "",
             level,
             assured_opt->to_string(resizer_));
  opts.insert(it, std::move(assured_opt));
}

FixedDelay Rebuffer::annotateArrivalDelays(const BufferedNetPtr& root,
                                           FixedDelay slack_target)
{
  sta::Delay slack_correction;
  std::tie(std::ignore, slack_correction, std::ignore) = drvrPinTiming(root);

  if (!root->slackTransition()) {
    // zero out correction if tree has unconstrained timing
    // (all slacks are FixedDelay::INF)
    slack_correction = 0;
    slack_target = -FixedDelay::INF;
  }
  // spread down arrival delay from the root of the tree to each
  // point on the tree
  visitTree(
      [](auto& recurse, int level, const BnetPtr& node, FixedDelay arrival)
          -> int {
        node->setArrivalDelay(arrival);
        switch (node->type()) {
          case BnetType::wire:
          case BnetType::buffer:
          case BnetType::via:
            recurse(node->ref(), arrival + node->delay());
            break;
          case BnetType::junction:
            recurse(node->ref(), arrival);
            recurse(node->ref2(), arrival);
            break;
          case BnetType::load:
            break;
        }
        return 0;
      },
      root,
      -FixedDelay(slack_correction, resizer_));

  return slack_target;
}

BnetSeq Rebuffer::areaRecoveryOptions(const BufferedNetPtr& root,
                                      const FixedDelay slack_target,
                                      const float alpha,
                                      const bool strict_assured)
{
  return visitTree(
      [&](auto& recurse, int level, const BnetPtr& node, int upstream_wl)
          -> BufferedNetSeq {
        switch (node->type()) {
          case BnetType::buffer:
          case BnetType::wire: {
            const BnetPtr& inner
                = (node->type() == BnetType::buffer) ? node->ref() : node;

            BnetSeq opts;
            if (inner->type() == BnetType::wire) {
              opts = recurse(inner->ref(), inner->length());
              for (BnetPtr& opt : opts) {
                opt = addWire(opt, inner->location(), inner->layer(), level);
              }
            } else {
              opts = recurse(inner, 0);
            }

            FixedDelay threshold = FixedDelay::lerp(
                node->slack(), slack_target + node->arrivalDelay(), alpha);
            const bool valid_options
                = insertBufferOptions(opts,
                                      level,
                                      /*next_segment_wl=*/upstream_wl,
                                      /*area_oriented=*/true,
                                      threshold,
                                      /*exemplar=*/node.get(),
                                      strict_assured);
            if (!valid_options) {
              return {};
            }
            return opts;
          }
          case BnetType::junction: {
            const BnetSeq& left_opts = recurse(node->ref(), upstream_wl);
            const BnetSeq& right_opts = recurse(node->ref2(), upstream_wl);

            FixedDelay threshold = FixedDelay::lerp(
                node->slack(), slack_target + node->arrivalDelay(), alpha);
            BnetMetrics assured_envelope = node->metrics().withSlack(threshold);
            BnetPtr assured_fallback;

            BnetSeq opts;
            opts.reserve(left_opts.size() * right_opts.size());
            for (const BnetPtr& left : left_opts) {
              for (const BnetPtr& right : right_opts) {
                BnetPtr junc = createBnetJunction(
                    resizer_, left, right, node->location());
                if (!assured_fallback && junc->fitsEnvelope(assured_envelope)) {
                  assured_fallback = junc;
                }

                if (junc->fanout() <= fanout_limit_) {
                  opts.push_back(std::move(junc));
                }
              }
            }

            pruneCapVsAreaOptions(sta_, opts);
            debugPrint(logger_,
                       RSZ,
                       "rebuffer",
                       3,
                       "{:{}s}junction: {} options",
                       "",
                       level,
                       opts.size());
            for (const auto& opt : opts) {
              debugPrint(logger_,
                         RSZ,
                         "rebuffer",
                         3,
                         "{:{}s} - {}",
                         "",
                         level,
                         opt->to_string(resizer_));
            }

            bool assured_found = false;
            for (const BnetPtr& opt : opts) {
              if (opt->fitsEnvelope(assured_envelope)) {
                assured_found = true;
                break;
              }
            }

            if (!assured_found && assured_fallback == nullptr) {
              if (!strict_assured) {
                return {};
              }
              errorAreaRecoveryUnreproducible();
            }
            if (!assured_found) {
              insertAssuredOption(opts, std::move(assured_fallback), level);
            }
            return opts;
          }
          case BnetType::load: {
            debugPrint(logger_,
                       RSZ,
                       "rebuffer",
                       3,
                       "{:{}s}{}",
                       "",
                       level,
                       node->to_string(resizer_));
            return {node};
          }
          default:
            logger_->error(RSZ, 1005, "unhandled BufferedNet type");
        }
      },
      root,
      0);
}

// Recover area on rebuffering choices without regressing timing.
std::vector<Rebuffer::RankedOption> Rebuffer::recoverAreaTopK(
    const BufferedNetPtr& root,
    FixedDelay slack_target,
    float alpha,
    int max_plans,
    bool strict_assured)
{
  slack_target = annotateArrivalDelays(root, slack_target);
  const BnetSeq top_opts
      = areaRecoveryOptions(root, slack_target, alpha, strict_assured);

  std::vector<RankedOption> ranked_options;
  ranked_options.reserve(top_opts.size());
  FixedDelay best_slack = -FixedDelay::INF;
  BufferedNetPtr best_slack_option = nullptr;
  int best_slack_index = 0;
  int i = 1;
  debugPrint(logger_, RSZ, "rebuffer", 2, "area-optimized options");
  for (const BufferedNetPtr& p : top_opts) {
    // Find slack for drvr_pin into option.
    std::optional<FixedDelay> slack = evaluateOption(p, i);

    if (!slack) {
      // ignore this option as it doesn't pass ERC
      continue;
    }

    if (best_slack_option == nullptr
        || p->slackTransition() == nullptr /* buffer tree unconstrained */
        || slack.value() > best_slack) {
      best_slack = slack.value();
      best_slack_option = p;
      best_slack_index = i;
    }

    const bool unconstrained = p->slackTransition() == nullptr;
    ranked_options.push_back(
        {.option = p,
         .slack = slack.value(),
         .unconstrained = unconstrained,
         .meets_target = slack.value() >= slack_target || unconstrained,
         .preserves_best_slack = false,
         .index = i});
    i++;
  }

  const FixedDelay slack_floor = slackLossFloor(best_slack);
  for (RankedOption& option : ranked_options) {
    option.preserves_best_slack
        = option.slack >= slack_floor || option.unconstrained;
  }

  std::ranges::sort(ranked_options, areaOrder);

  if (!ranked_options.empty() && ranked_options.front().meets_target) {
    debugPrint(logger_,
               RSZ,
               "rebuffer",
               2,
               "best option {} (area optimized)",
               ranked_options.front().index);
    const int selected_count
        = std::min(max_plans, static_cast<int>(ranked_options.size()));
    ranked_options.erase(ranked_options.begin() + selected_count,
                         ranked_options.end());
    return ranked_options;
  }

  if (best_slack_option) {
    debugPrint(logger_,
               RSZ,
               "rebuffer",
               2,
               "best option {} (closest to meeting timing target)",
               best_slack_index);
    return {RankedOption{
        .option = best_slack_option,
        .slack = best_slack,
        .unconstrained = best_slack_option->slackTransition() == nullptr,
        .index = best_slack_index}};
  }

  debugPrint(logger_, RSZ, "rebuffer", 2, "no available option");
  return {};
}

// Recover area on a rebuffering choice without regressing timing.
BufferedNetPtr Rebuffer::recoverArea(const BufferedNetPtr& root,
                                     FixedDelay slack_target,
                                     float alpha)
{
  slack_target = annotateArrivalDelays(root, slack_target);
  const BnetSeq top_opts
      = areaRecoveryOptions(root, slack_target, alpha, /*strict_assured=*/true);

  FixedDelay best_slack = -FixedDelay::INF;
  float best_area = std::numeric_limits<float>::max();
  BufferedNetPtr best_slack_option = nullptr, best_area_option = nullptr;
  int best_slack_index = 0, best_area_index = 0;
  int i = 1;
  debugPrint(logger_, RSZ, "rebuffer", 2, "area-optimized options");
  for (const BufferedNetPtr& p : top_opts) {
    // Find slack for drvr_pin into option.
    std::optional<FixedDelay> slack = evaluateOption(p, i);

    if (!slack) {
      // ignore this option as it doesn't pass ERC
      continue;
    }

    if (best_slack_option == nullptr
        || p->slackTransition() == nullptr /* buffer tree unconstrained */
        || slack.value() > best_slack) {
      best_slack = slack.value();
      best_slack_option = p;
      best_slack_index = i;
    }
    if ((slack.value() >= slack_target
         || p->slackTransition() == nullptr /* buffer tree unconstrained */)
        && (best_area_option == nullptr
            || sta::fuzzyLess(p->area(), best_area))) {
      best_area = p->area();
      best_area_option = p;
      best_area_index = i;
    }
    i++;
  }

  if (best_area_option) {
    debugPrint(logger_,
               RSZ,
               "rebuffer",
               2,
               "best option {} (area optimized)",
               best_area_index);
    return best_area_option;
  }
  if (best_slack_option) {
    debugPrint(logger_,
               RSZ,
               "rebuffer",
               2,
               "best option {} (closest to meeting timing target)",
               best_slack_index);
    return best_slack_option;
  }
  debugPrint(logger_, RSZ, "rebuffer", 2, "no available option");
  return nullptr;
}

void Rebuffer::annotateTiming(const BnetPtr& tree)
{
  visitTree(
      [&](auto& recurse, int level, const BnetPtr& bnet) -> int {
        switch (bnet->type()) {
          case BnetType::load:
            return 0;
          case BnetType::junction: {
            int ret = recurse(bnet->ref()) + recurse(bnet->ref2());
            const BnetPtr& p = bnet->ref();
            const BnetPtr& q = bnet->ref2();
            bnet->setSlackTransition(
                combinedTransition(p->slackTransition(), q->slackTransition()));
            bnet->setSlack(std::min(p->slack(), q->slack()));
            bnet->setCapacitance(p->cap() + q->cap());
            bnet->setMaxLoadSlew(std::min(p->maxLoadSlew(), q->maxLoadSlew()));
            return ret;
          }
          case BnetType::wire: {
            int ret = recurse(bnet->ref());
            BnetPtr p = bnet->ref();
            double layer_res, layer_cap;
            bnet->wireRC(
                corner_, resizer_, estimate_parasitics_, layer_res, layer_cap);
            double wire_length = resizer_->dbuToMeters(bnet->length());
            double wire_res = wire_length * layer_res;
            double wire_cap = wire_length * layer_cap;
            FixedDelay wire_delay
                = FixedDelay(wire_res * (wire_cap / 2 + p->cap()), resizer_);
            if (bnet->length() == 0) {
              wire_res = 0;
              wire_cap = 0;
              wire_delay = FixedDelay::ZERO;
            }
            bnet->setDelay(wire_delay);
            bnet->setSlack(p->slack() - wire_delay);
            bnet->setSlackTransition(p->slackTransition());
            bnet->setMaxLoadSlew(p->maxLoadSlew()
                                 - wire_res * (wire_cap / 2 + p->cap())
                                       * resizer_->slew_shape_factor_);
            return ret;
          }
          case BnetType::via: {
            int ret = recurse(bnet->ref());
            BnetPtr p = bnet->ref();
            double via_res
                = bnet->viaResistance(corner_, resizer_, estimate_parasitics_);
            FixedDelay via_delay = FixedDelay(via_res * p->cap(), resizer_);
            bnet->setDelay(via_delay);
            bnet->setSlack(p->slack() - via_delay);
            bnet->setSlackTransition(p->slackTransition());
            return ret;
          }
          case BnetType::buffer: {
            int ret = recurse(bnet->ref());
            BnetPtr p = bnet->ref();
            FixedDelay buffer_delay = bufferDelay(
                bnet->bufferCell(), p->slackTransition(), p->cap());
            bnet->setDelay(buffer_delay);
            bnet->setSlack(p->slack() - buffer_delay);
            bnet->setSlackTransition(p->slackTransition());
            return ret;
          }
          default:
            abort();
        }
      },
      tree);
}

FixedDelay Rebuffer::bufferDelay(sta::LibertyCell* cell,
                                 const sta::RiseFallBoth* rf,
                                 float load_cap)
{
  FixedDelay delay = FixedDelay::ZERO;

  if (rf) {
    sta::LibertyPort *input, *output;
    cell->bufferPorts(input, output);
    for (auto rf1 : rf->range()) {
      const sta::Scene* scene = arrival_paths_[rf1->index()]->scene(sta_);
      const std::array<sta::ArcDelay, sta::RiseFall::index_count>& gate_delays
          = gateDelaysForLoad(output, scene, load_cap);
      delay = std::max<FixedDelay>(
          delay, FixedDelay(gate_delays[rf1->index()], resizer_));
    }
  }

  return delay;
}

size_t Rebuffer::BufferDelayKeyHash::operator()(const BufferDelayKey& key) const
{
  size_t seed = 0;
  boost::hash_combine(seed, key.port);
  boost::hash_combine(seed, key.scene);
  boost::hash_combine(seed, key.load_cap);
  boost::hash_combine(seed, key.rise_slew);
  boost::hash_combine(seed, key.fall_slew);
  return seed;
}

const std::array<sta::ArcDelay, sta::RiseFall::index_count>&
Rebuffer::gateDelaysForLoad(sta::LibertyPort* output,
                            const sta::Scene* scene,
                            const float load_cap)
{
  sta::Slew slews[sta::RiseFall::index_count];

  // Annotated input slews make gateDelays() depend on the current instance.
  if (!resizer_->input_slew_map_.empty()) {
    resizer_->gateDelays(output,
                         load_cap,
                         scene,
                         max_,
                         delayCalc(),
                         uncached_gate_delays_.data(),
                         slews);
    return uncached_gate_delays_;
  }

  const BufferDelayKey key{
      .port = output,
      .scene = scene,
      .load_cap = load_cap,
      .rise_slew = resizer_->tgt_slews_[sta::RiseFall::riseIndex()],
      .fall_slew = resizer_->tgt_slews_[sta::RiseFall::fallIndex()]};
  BufferDelayCache::iterator cached = buffer_delay_cache_.find(key);
  if (cached == buffer_delay_cache_.end()) {
    std::array<sta::ArcDelay, sta::RiseFall::index_count> gate_delays;
    resizer_->gateDelays(
        output, load_cap, scene, max_, delayCalc(), gate_delays.data(), slews);
    cached = buffer_delay_cache_.emplace(key, gate_delays).first;
  }

  return cached->second;
}

BnetPtr Rebuffer::addWire(const BnetPtr& p,
                          odb::Point wire_end,
                          int wire_layer,
                          int level)
{
  BnetPtr z = make_shared<BufferedNet>(BnetType::wire,
                                       wire_end,
                                       wire_layer,
                                       p,
                                       corner_,
                                       resizer_,
                                       estimate_parasitics_);

  double layer_res, layer_cap;
  z->wireRC(corner_, resizer_, estimate_parasitics_, layer_res, layer_cap);
  double wire_length = resizer_->dbuToMeters(z->length());
  double wire_res = wire_length * layer_res;
  double wire_cap = wire_length * layer_cap;
  FixedDelay wire_delay
      = FixedDelay(wire_res * (wire_cap / 2 + p->cap()), resizer_);

  // account for wire delay
  z->setDelay(wire_delay);
  z->setSlack(p->slack() - wire_delay);
  z->setSlackTransition(p->slackTransition());
  z->setMaxLoadSlew(p->maxLoadSlew()
                    - wire_res * (wire_cap / 2 + p->cap())
                          * resizer_->slew_shape_factor_);

  if (level != -1) {
    debugPrint(logger_,
               RSZ,
               "rebuffer",
               3,
               "{:{}s}wire wl {} {}",
               "",
               level,
               z->length(),
               z->to_string(resizer_));
  }

  return z;
}

bool Rebuffer::insertBufferOptions(
    BufferedNetSeq& opts,
    int level,
    int next_segment_wl,
    bool area_oriented /*=false*/,
    FixedDelay slack_threshold /*=0; used for area mode only*/,
    BufferedNet* exemplar /*=nullptr; used for area mode only*/,
    bool strict_assured /*=true*/)
{
  if (opts.empty()) {
    return true;
  }

  BufferSize& strong_driver = buffer_sizes_.back();

  BnetMetrics assured_envelope
      = area_oriented ? exemplar->metrics().withSlack(slack_threshold)
                      : BnetMetrics{};
  bool assured_satisfied = !area_oriented;

  float best_area = sta::INF;
  FixedDelay best_slack = -FixedDelay::INF;

  // both `opts` and `buffer_sizes_` are ordered by ascending input
  // capacitance
  BufferedNetSeq new_opts;
  new_opts.reserve(opts.size() * 2);
  auto opts_iter = opts.begin();

  auto pass_through = [&](float threshold_cap) {
    // pass through non-redundant options with cap below `threshold_cap`
    for (; opts_iter != opts.end() && (*opts_iter)->cap() <= threshold_cap;
         opts_iter++) {
      BnetPtr& opt = *opts_iter;

      bool keep = area_oriented ? (sta::fuzzyLess(opt->area(), best_area)
                                   && opt->slack() >= slack_threshold)
                                : (opt->slack() > best_slack);

      if (!bufferSizeCanDriveLoad(strong_driver, opt, next_segment_wl)) {
        keep = false;
      }

      if (keep) {
        new_opts.push_back(opt);

        debugPrint(logger_,
                   RSZ,
                   "rebuffer",
                   3,
                   "{:{}s}{}",
                   "",
                   level,
                   opt->to_string(resizer_));

        if (!assured_satisfied && opt->fitsEnvelope(assured_envelope)) {
          assured_satisfied = true;
        }
        best_slack = opt->slack();
        best_area = opt->area();
      }
    }
  };

  // Lazily cached per-`opt` DRC safety across buffer_sizes_ when the bulk
  // TNS guard considers skipping a branch shield (-1 unknown, 0 unsafe, 1 ok).
  std::vector<int8_t> opt_drc_safe;
  auto can_skip_option
      = [&](const BnetPtr& opt, const size_t opt_idx, sta::LibertyPort* in) {
          if (fanout_limit_ < sta::INF && plan_net_fanout_ > fanout_limit_
              && opt->fanout() > resizer_->portFanoutLoad(in)) {
            return false;
          }
          if (opt_drc_safe.empty()) {
            opt_drc_safe.assign(opts.size(), -1);
          }
          int8_t& cached = opt_drc_safe[opt_idx];
          if (cached < 0) {
            cached = canSkipBufferDrcSafe(opt, next_segment_wl) ? 1 : 0;
          }
          return cached != 0;
        };

  for (const BufferSize& buffer_size : buffer_sizes_) {
    sta::LibertyCell* buffer_cell = buffer_size.cell;
    sta::LibertyPort *in, *out;
    buffer_cell->bufferPorts(in, out);
    pass_through(in->capacitance());

    BnetPtr load_opt;
    FixedDelay load_opt_buffer_delay = FixedDelay::ZERO;
    auto it = (new_opts.empty() && opts_iter == opts.end()
               && opts_iter > opts.begin())
                  ? (opts_iter - 1)
                  : opts_iter;
    for (; it != opts.end(); it++) {
      BnetPtr& opt = *it;

      if ((area_oriented
               ? (opt->slack() - buffer_size.intrinsic_delay >= slack_threshold
                  && sta::fuzzyLess(opt->area() + buffer_cell->area(),
                                    best_area))
               : (opt->slack() - buffer_size.intrinsic_delay) > best_slack)
          && bufferSizeCanDriveLoad(buffer_size, opt)) {
        // this is a candidate, make the detailed delay calculation
        const FixedDelay buffer_delay
            = bufferDelay(buffer_cell, opt->slackTransition(), opt->cap());
        const FixedDelay slack = opt->slack() - buffer_delay;

        if (!(area_oriented ? slack >= slack_threshold : slack > best_slack)) {
          continue;
        }

        // In bulk fullyRebuffer(), avoid inserting a non-DRC branch shield
        // that degrades net TNS. Accounting for the upper-bound upstream
        // load-reduction gain max_gain = r_up * (C_load - C_in) (using the
        // accumulated upstream tree path resistance) on both the n_sib_fail
        // failing sibling sinks and each candidate sink in `opt`, skip when
        // n_sib_fail * max_gain < branchTnsLoss(opt). Trunk repeaters
        // (n_sub == plan_net_sinks_) and net-speedup buffers (max_gain >=
        // buffer_delay, so net_neg_loss == 0) are automatically preserved with
        // zero tunable constants.
        if (!area_oriented && in_fully_rebuffer_
            && opt->loadCount() < plan_net_sinks_) {
          const double r_up = plan_drvr_r_ + upstream_tree_res_;
          const double upstream_wire_d
              = upstream_tree_self_d_ + upstream_tree_res_ * opt->cap();
          const double base_offset
              = plan_drvr_corr_.toSeconds() - upstream_wire_d;
          const double opt_s = opt->slack().toSeconds() + base_offset;
          const double buf_d = buffer_delay.toSeconds();
          if (opt_s - buf_d < 0.0) {
            const double max_gain
                = r_up * std::max(0.0f, opt->cap() - in->capacitance());
            const double delta = max_gain - buf_d;
            const double new_s = opt_s + delta;
            const double net_neg_loss
                = std::max(0.0, std::min(0.0, opt_s) - std::min(0.0, new_s));
            if (r_up > 0.0 && net_neg_loss > 0.0) {
              const int n_sib_fail = std::max(
                  0, plan_net_failing_sinks_ - opt->failingSinkCount());
              const double sib_gain = n_sib_fail * max_gain;
              // Every sink in `opt` has slack >= opt_s, so
              // opt->loadCount() * net_neg_loss upper-bounds the exact
              // candidate branch TNS loss. Skip the leaf walk when even that
              // upper bound cannot exceed sib_gain, or when n_sib_fail == 0 or
              // single-load (where net_neg_loss is already exact).
              bool degrades_tns = false;
              if (n_sib_fail == 0) {
                degrades_tns = true;
              } else if (opt->loadCount() == 1) {
                degrades_tns = sib_gain < net_neg_loss;
              } else if (sib_gain < opt->loadCount() * net_neg_loss) {
                degrades_tns
                    = sib_gain < branchTnsLoss(opt, base_offset, delta);
              }
              if (degrades_tns) {
                const size_t opt_idx = static_cast<size_t>(it - opts.begin());
                if (can_skip_option(opt, opt_idx, in)) {
                  guard_skipped_in_bft_ = true;
                  continue;
                }
              }
            }
          }
        }

        load_opt = opt;
        load_opt_buffer_delay = buffer_delay;
        best_slack = slack;
        best_area = load_opt->area() + buffer_cell->area();
      }
    }

    if (load_opt) {
      BnetPtr z = make_shared<BufferedNet>(BnetType::buffer,
                                           load_opt->location(),
                                           buffer_cell,
                                           load_opt,
                                           corner_,
                                           resizer_,
                                           estimate_parasitics_);
      z->setSlack(best_slack);
      z->setSlackTransition(load_opt->slackTransition());
      z->setDelay(load_opt_buffer_delay);

      if (!assured_satisfied && z->fitsEnvelope(assured_envelope)) {
        assured_satisfied = true;
      }

      debugPrint(logger_,
                 RSZ,
                 "rebuffer",
                 3,
                 "{:{}s}buffer {} load {} delay {}: {}",
                 "",
                 level,
                 buffer_cell->name(),
                 units_->capacitanceUnit()->asString(load_opt->cap()),
                 delayAsString(load_opt_buffer_delay.toSeconds(), this),
                 z->to_string(resizer_));
      new_opts.push_back(std::move(z));
    }
  }
  pass_through(sta::INF);

  if (!assured_satisfied) {
    assert(exemplar != nullptr);

    if (exemplar && exemplar->type() == BnetType::buffer) {
      sta::LibertyCell* buffer_cell = exemplar->bufferCell();
      sta::LibertyPort *in, *out;
      buffer_cell->bufferPorts(in, out);

      float best_area = sta::INF;
      BnetPtr best_option;
      for (const BnetPtr& load_opt : opts) {
        if (load_opt->area() >= best_area) {
          continue;
        }

        const FixedDelay buffer_delay = bufferDelay(
            buffer_cell, load_opt->slackTransition(), load_opt->cap());
        if (bufferSizeCanDriveLoad(*buffer_sizes_index_.at(buffer_cell),
                                   load_opt)
            && load_opt->slack() - buffer_delay >= slack_threshold) {
          BnetPtr z = make_shared<BufferedNet>(BnetType::buffer,
                                               load_opt->location(),
                                               buffer_cell,
                                               load_opt,
                                               corner_,
                                               resizer_,
                                               estimate_parasitics_);
          z->setSlack(load_opt->slack() - buffer_delay);
          z->setSlackTransition(load_opt->slackTransition());
          z->setDelay(buffer_delay);
          if (z->fitsEnvelope(assured_envelope)) {
            best_area = load_opt->area();
            best_option = z;
          }
        }
      }

      if (best_option) {
        insertAssuredOption(new_opts, best_option, level);
        assured_satisfied = true;
      }
    } else {
      for (const BnetPtr& opt : opts) {
        if (opt->fitsEnvelope(assured_envelope)) {
          insertAssuredOption(new_opts, opt, level);
          assured_satisfied = true;
          break;
        }
      }
    }

    if (!assured_satisfied) {
      if (!strict_assured) {
        opts.clear();
        return false;
      }
      errorAreaRecoveryUnreproducible();
    }
  }

  new_opts.swap(opts);
  return true;
}

static float bufferCin(const sta::LibertyCell* cell)
{
  sta::LibertyPort *a, *y;
  cell->bufferPorts(a, y);
  return a->capacitance();
}

void Rebuffer::init(const bool find_max_wire_length)
{
  logger_ = resizer_->logger_;
  dbStaState::init(resizer_->sta_);
  db_network_ = resizer_->db_network_;
  estimate_parasitics_ = resizer_->estimate_parasitics_;
  // Re-read on every init so that set_opt_config takes effect immediately.
  odb::dbBoolProperty* size_driver_prop
      = odb::dbBoolProperty::find(resizer_->block_, "rebuffer_size_driver");
  size_driver_ = size_driver_prop != nullptr && size_driver_prop->getValue();
  if (find_max_wire_length) {
    resizer_max_wire_length_
        = resizer_->metersToDbu(resizer_->findMaxWireLength());
  }
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();
  sta_->checkFanoutPreamble();

  resizer_->findFastBuffers();
  buffer_sizes_.clear();

  for (auto cell : resizer_->buffer_fast_sizes_) {
    sta::LibertyPort *in, *out;
    cell->bufferPorts(in, out);
    buffer_sizes_.push_back(BufferSize{
        .cell = cell,
        .intrinsic_delay = FixedDelay(out->intrinsicDelay(sta_), resizer_),
        .margined_max_cap = 0.0f,
        .driver_resistance = out->driveResistance(),
        .long_wire_asymptotics = {}});
  }

  std::ranges::sort(buffer_sizes_,
                    [=](const BufferSize& a, const BufferSize& b) {
                      const float cin_a = bufferCin(a.cell);
                      const float cin_b = bufferCin(b.cell);
                      if (cin_a != cin_b) {
                        return cin_a < cin_b;
                      }
                      return a.cell->id() < b.cell->id();
                    });

  buffer_sizes_index_.clear();
  for (auto& size : buffer_sizes_) {
    buffer_sizes_index_[size.cell] = &size;
  }
}

void Rebuffer::initOnCorner(sta::Scene* corner)
{
  corner_ = corner;
  characterizeBuffers();
}

void Rebuffer::initForPlanning(sta::Scene* corner, const bool worker)
{
  // A worker planner skips the max wire length search, which takes nearly all
  // of a planner's set-up and whose result no planner reads.  The Resizer's
  // planner, which RebufferMtGenerator::startPhase() initializes first, still
  // runs it, so the buffers are found and the wire RC is checked once.
  init(/*find_max_wire_length=*/!worker);
  owned_delay_calc_.reset(worker ? arc_delay_calc_->copy() : nullptr);
  initOnCorner(corner);
}

float Rebuffer::findBufferLoadLimitImpliedByDriverSlew(sta::LibertyCell* cell)
{
  sta::LibertyPort *inp, *outp;
  cell->bufferPorts(inp, outp);

  float max_slew;
  bool max_slew_exists = false;
  sta_->findSlewLimit(
      outp, corner_, sta::MinMax::max(), max_slew, max_slew_exists);
  max_slew = maxSlewMargined(max_slew);
  float in_slew = maxSlewMargined(resizer_->maxInputSlew(inp, corner_));

  auto objective = [&](float load_cap) {
    sta::Slew slew = -sta::INF;
    for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
      if (!arc_set->role()->isTimingCheck()) {
        for (sta::TimingArc* arc : arc_set->arcs()) {
          sta::LoadPinIndexMap load_pin_index_map(network_);
          sta::ArcDcalcResult dcalc_result
              = delayCalc()->gateDelay(nullptr,
                                       arc,
                                       in_slew,
                                       load_cap,
                                       nullptr,
                                       load_pin_index_map,
                                       corner_,
                                       max_);
          const sta::Slew& drvr_slew = dcalc_result.drvrSlew();
          slew = std::max(slew, drvr_slew);
        }
      }
    }
    return slew - max_slew;
  };

  double drvr_res = outp->driveResistance();
  if (drvr_res == 0.0) {
    return sta::INF;
  }

  // cap1 lower bound
  // cap2 upper bound
  double cap1 = 0.0;
  double cap2 = max_slew / drvr_res * 2;
  double tol = .01;  // 1%
  double diff1 = objective(cap2);
  // binary search for diff = 0.
  while (abs(cap1 - cap2) > std::max(cap1, cap2) * tol) {
    if (diff1 < 0.0) {
      cap1 = cap2;
      cap2 *= 2;
      diff1 = objective(cap2);
    } else {
      double cap3 = (cap1 + cap2) / 2.0;
      double diff2 = objective(cap3);
      if (diff2 < 0.0) {
        cap1 = cap3;
      } else {
        cap2 = cap3;
        diff1 = diff2;
      }
    }
  }
  return cap1;
}

sta::Delay Rebuffer::characterizationDelay(BufferSize& size, float load_cap)
{
  sta::LibertyPort *input, *output;
  sta::ArcDelay gate_delays[sta::RiseFall::index_count];
  sta::Slew slews[sta::RiseFall::index_count];
  size.cell->bufferPorts(input, output);
  resizer_->gateDelays(
      output, load_cap, corner_, max_, delayCalc(), gate_delays, slews);
  return std::max(gate_delays[sta::RiseFall::rise()->index()],
                  gate_delays[sta::RiseFall::fall()->index()]);
}

void Rebuffer::findLongWireAsymptotics(int layer, Rebuffer::BufferSize& size)
{
  double wire_res, wire_cap;
  if (layer == BufferedNet::null_layer) {
    estimate_parasitics_->wireSignalRC(corner_, wire_res, wire_cap);
  } else {
    estimate_parasitics_->layerRC(
        resizer_->db_->getTech()->findRoutingLayer(layer),
        corner_,
        wire_res,
        wire_cap);
  }

  // Without parasitics the RC products are zero; skip to avoid NaN in the
  // iterative length estimate (0 * inf = NaN when passed to gateDelays).
  if (wire_res <= 0.0 || wire_cap <= 0.0) {
    return;
  }

  float length = 0;
  float buffer_delay;

  sta::LibertyPort *in, *out;
  size.cell->bufferPorts(in, out);

  for (int i = 0; i < 3; i++) {
    const float buffer_load
        = wire_cap * length
          + in->scenePort(corner_, sta::MinMax::max())->capacitance();
    const float eps = 0.01;

    buffer_delay = characterizationDelay(size, buffer_load);
    const float buffer_delay_slope
        = (characterizationDelay(size, buffer_load * (1 + eps)) - buffer_delay)
          / (buffer_load * eps) * wire_cap;
    const float intrinsic_delay
        = std::max(buffer_delay - buffer_delay_slope * length, 0.0f);
    const float new_length = sqrt(2 * intrinsic_delay / (wire_res * wire_cap));
    length = new_length;

    debugPrint(logger_,
               RSZ,
               "bufchar",
               2,
               "{}: iteration {}: length={:.2e} intrinsic_delay={:.2e} "
               "delay={:.2e} slope={:.2e} new length={}",
               size.cell->name(),
               i,
               length,
               intrinsic_delay,
               buffer_delay,
               buffer_delay_slope,
               new_length);
  }

  const float wire_delay = wire_res * wire_cap / 2 * length * length;
  debugPrint(logger_,
             RSZ,
             "bufchar",
             1,
             "{:<41} {:>3.2e} {:>3.2e} {:>3.2e} {:>3.2e}",
             size.cell->name(),
             length,
             size.cell->area() / length,
             (buffer_delay + wire_delay) / length,
             (buffer_delay + wire_delay) / (length * wire_cap));

  float delay_per_meter = (buffer_delay + wire_delay) / length;

  size.long_wire_asymptotics[layer] = BufferSize::Asymptotics{
      .buffer_spacing = length,
      .delay_per_meter = delay_per_meter,
      .delay_per_farad = (float) (delay_per_meter / wire_cap),
      .input_cap = in->scenePort(corner_, sta::MinMax::max())->capacitance()};
}

// Needs to be called when the margins (slew_margin_, cap_margin_) change
void Rebuffer::characterizeBuffers()
{
  for (auto& size : buffer_sizes_) {
    sta::LibertyPort *in, *out;
    size.cell->bufferPorts(in, out);

    bool cap_limit_exists;
    float cap_limit;
    out->capacitanceLimit(max_, cap_limit, cap_limit_exists);
    size.margined_max_cap
        = std::min(cap_limit_exists ? maxCapMargined(cap_limit) : sta::INF,
                   findBufferLoadLimitImpliedByDriverSlew(size.cell));

    findLongWireAsymptotics(-1, size);
    int nrouting_layers = resizer_->db_->getTech()->getRoutingLayerCount();
    for (int layer = 1; layer <= nrouting_layers; layer++) {
      findLongWireAsymptotics(layer, size);
    }
  }
}

static bool isPortBuffer(sta::dbNetwork* network, sta::Instance* inst)
{
  if (network->libertyCell(inst) && network->libertyCell(inst)->isBuffer()) {
    odb::dbInst* db_inst = network->staToDb(inst);
    for (odb::dbITerm* iterm : db_inst->getITerms()) {
      odb::dbNet* net = iterm->getNet();
      if (net && net->getITerms().hasExactly(1) && !net->getBTerms().empty()) {
        return true;
      }
    }
  }

  return false;
}

void Rebuffer::reportBnetFailure(const sta::Pin* pin, const bool inner)
{
  if (inner) {
    logger_->error(
        RSZ, 2002, "failed bnet construction for {}", network_->name(pin));
  }
  logger_->error(
      RSZ, 2001, "failed bnet construction for {}", network_->name(pin));
}

BnetPtr Rebuffer::importBufferTree(
    const sta::Pin* drvr_pin,
    const sta::Scene* corner,
    std::vector<const sta::Pin*>* failed_inner_pins)
{
  BufferedNetPtr tree = resizer_->makeBufferedNet(drvr_pin, corner);
  if (!tree) {
    return nullptr;
  }

  return visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> BnetPtr {
        switch (node->type()) {
          case BnetType::wire: {
            auto inner = recurse(node->ref());
            if (inner) {
              return make_shared<BufferedNet>(BnetType::wire,
                                              node->location(),
                                              node->layer(),
                                              inner,
                                              corner,
                                              resizer_,
                                              estimate_parasitics_);
            }
            return nullptr;
          }
          case BnetType::via: {
            auto inner = recurse(node->ref());
            if (inner) {
              return make_shared<BufferedNet>(BnetType::via,
                                              node->location(),
                                              node->layer(),
                                              node->refLayer(),
                                              inner,
                                              corner,
                                              resizer_);
            }
            return nullptr;
          }
          case BnetType::junction: {
            auto left = recurse(node->ref());
            auto right = recurse(node->ref2());
            if (left && right) {
              return make_shared<BufferedNet>(
                  BnetType::junction, node->location(), left, right, resizer_);
            }
            return nullptr;
          }
          case BnetType::load: {
            auto pin = node->loadPin();
            auto port = network_->libertyPort(pin);
            if (!port) {
              return node;
            }
            auto cell = port->libertyCell();
            if (!cell->isBuffer() || !port->direction()->isInput()) {
              return node;
            }

            sta::Instance* inst = network_->instance(pin);
            if (!resizer_->isLogicStdCell(inst)
                || isPortBuffer(db_network_, inst)
                || !resizer_->canRemoveBuffer(inst, true)) {
              return node;
            }

            sta::LibertyPort *in_port, *out_port;
            cell->bufferPorts(in_port, out_port);
            auto buffer_drvr_pin
                = network_->findPin(network_->instance(pin), out_port);

            if (!buffer_drvr_pin) {
              return node;
            }

            auto inner_bnet
                = importBufferTree(buffer_drvr_pin, corner, failed_inner_pins);
            sta::Vertex* buffer_drvr = graph_->pinDrvrVertex(buffer_drvr_pin);

            if (!inner_bnet) {
              if (fanout(buffer_drvr) != 0) {
                if (failed_inner_pins != nullptr) {
                  failed_inner_pins->push_back(pin);
                } else {
                  reportBnetFailure(pin, /*inner=*/true);
                }
              }
              return node;
            }

            return make_shared<BufferedNet>(BnetType::buffer,
                                            node->location(),
                                            cell,
                                            inner_bnet,
                                            corner,
                                            resizer_,
                                            estimate_parasitics_);
          }
          default:
            logger_->critical(RSZ, 1003, "unhandled BufferedNet type");
        }
      },
      tree);
}

static FixedDelay criticalPathDelay(utl::Logger* logger, const BnetPtr& root)
{
  FixedDelay worst_load_slack = FixedDelay::INF;
  visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> int {
        switch (node->type()) {
          case BnetType::wire:
          case BnetType::via:
          case BnetType::buffer:
            return recurse(node->ref());
          case BnetType::junction:
            return recurse(node->ref()) + recurse(node->ref2());
          case BnetType::load:
            if (node->slack() < worst_load_slack) {
              worst_load_slack = node->slack();
            }
            return 1;
          default:
            logger->critical(RSZ, 1007, "unhandled BufferedNet type");
        }
      },
      root);
  return worst_load_slack - root->slack();
}

std::vector<sta::Instance*> Rebuffer::collectImportedTreeBufferInstances(
    sta::Pin* drvr_pin,
    const BnetPtr& imported_tree)
{
  std::set<const sta::Pin*> imported_as_loads;
  visitTree(
      [&](auto& recurse, int level, const BnetPtr& node) -> int {
        switch (node->type()) {
          case BnetType::wire:
          case BnetType::buffer:
            return recurse(node->ref());
          case BnetType::junction:
            return recurse(node->ref()) + recurse(node->ref2());
          case BnetType::load:
            imported_as_loads.insert(node->loadPin());
            return 1;
          default:
            abort();
        }
      },
      imported_tree);

  std::vector<sta::Instance*> insts;
  sta::Net* net = network_->net(drvr_pin);
  if (!net) {
    return {};
  }
  std::vector<sta::Net*> queue = {net};

  while (!queue.empty()) {
    sta::Net* net_ = queue.back();
    sta::NetConnectedPinIterator* pin_iter
        = network_->connectedPinIterator(net_);
    queue.pop_back();

    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      const sta::LibertyPort* port = network_->libertyPort(pin);
      if (port && port->libertyCell()->isBuffer()) {
        sta::LibertyPort *in, *out;
        port->libertyCell()->bufferPorts(in, out);

        if (port == in && !imported_as_loads.contains(pin)) {
          sta::Instance* inst = network_->instance(pin);
          insts.push_back(inst);
          const sta::Pin* out_pin = network_->findPin(inst, out);
          if (out_pin) {
            queue.push_back(network_->net(out_pin));
          }
        }
      }
    }
    delete pin_iter;
  }

  return insts;
}

BufferedNetPtr Rebuffer::cloneBufferedNetTree(const BufferedNetPtr& tree)
{
  if (tree == nullptr) {
    return nullptr;
  }

  BufferedNetPtr cloned;
  switch (tree->type()) {
    case BnetType::load:
      cloned = make_shared<BufferedNet>(
          BnetType::load, tree->location(), tree->loadPin(), corner_, resizer_);
      break;
    case BnetType::wire:
      cloned = make_shared<BufferedNet>(BnetType::wire,
                                        tree->location(),
                                        tree->layer(),
                                        cloneBufferedNetTree(tree->ref()),
                                        corner_,
                                        resizer_,
                                        estimate_parasitics_);
      break;
    case BnetType::via:
      cloned = make_shared<BufferedNet>(BnetType::via,
                                        tree->location(),
                                        tree->layer(),
                                        tree->refLayer(),
                                        cloneBufferedNetTree(tree->ref()),
                                        corner_,
                                        resizer_);
      break;
    case BnetType::junction:
      cloned = make_shared<BufferedNet>(BnetType::junction,
                                        tree->location(),
                                        cloneBufferedNetTree(tree->ref()),
                                        cloneBufferedNetTree(tree->ref2()),
                                        resizer_);
      break;
    case BnetType::buffer:
      cloned = make_shared<BufferedNet>(BnetType::buffer,
                                        tree->location(),
                                        tree->bufferCell(),
                                        cloneBufferedNetTree(tree->ref()),
                                        corner_,
                                        resizer_,
                                        estimate_parasitics_);
      break;
  }
  if (cloned == nullptr) {
    logger_->critical(RSZ, 1009, "unhandled BufferedNet type");
  }

  cloned->setSlackTransition(tree->slackTransition());
  cloned->setSlack(tree->slack());
  cloned->setDelay(tree->delay());
  cloned->setArrivalDelay(tree->arrivalDelay());

  return cloned;
}

void Rebuffer::buildLoadPaths(const BufferedNetPtr& tree,
                              std::vector<BufferTreePathStage>& prefix,
                              std::vector<BufferTreeLoadPath>& load_paths)
{
  switch (tree->type()) {
    case BnetType::load:
      load_paths.push_back({.load_pin = tree->loadPin(), .stages = prefix});
      return;
    case BnetType::wire: {
      const BufferedNetPtr child = tree->ref();
      double layer_res = 0.0;
      double layer_cap = 0.0;
      tree->wireRC(
          corner_, resizer_, estimate_parasitics_, layer_res, layer_cap);
      const float wire_length
          = static_cast<float>(resizer_->dbuToMeters(tree->length()));
      WireRC wire_rc{.length = wire_length,
                     .res = static_cast<float>(wire_length * layer_res),
                     .cap = static_cast<float>(wire_length * layer_cap)};
      prefix.push_back({.type = BufferTreeStageType::kWire,
                        .wire_rc = wire_rc,
                        .downstream_cap = child->cap()});
      buildLoadPaths(child, prefix, load_paths);
      prefix.pop_back();
      return;
    }
    case BnetType::via: {
      const BufferedNetPtr child = tree->ref();
      const float via_res = static_cast<float>(
          tree->viaResistance(corner_, resizer_, estimate_parasitics_));
      prefix.push_back(
          {.type = BufferTreeStageType::kVia,
           .wire_rc = {.length = 0.0f, .res = via_res, .cap = 0.0f},
           .downstream_cap = child->cap()});
      buildLoadPaths(child, prefix, load_paths);
      prefix.pop_back();
      return;
    }
    case BnetType::buffer: {
      const BufferedNetPtr child = tree->ref();
      sta::LibertyPort* input = nullptr;
      sta::LibertyPort* output = nullptr;
      tree->bufferCell()->bufferPorts(input, output);
      const float output_cap = output != nullptr ? output->capacitance() : 0.0f;
      const bool drives_distributed_load
          = drivesDistributedLoadBeforeNextBuffer(child, logger_);
      prefix.push_back({.type = BufferTreeStageType::kBuffer,
                        .buffer_cell = tree->bufferCell(),
                        .wire_rc = {},
                        .downstream_cap = child->cap() + output_cap,
                        .drives_distributed_load = drives_distributed_load});
      buildLoadPaths(child, prefix, load_paths);
      prefix.pop_back();
      return;
    }
    case BnetType::junction:
      buildLoadPaths(tree->ref(), prefix, load_paths);
      buildLoadPaths(tree->ref2(), prefix, load_paths);
      return;
  }
  logger_->critical(RSZ, 1011, "unhandled BufferedNet type");
}

Rebuffer::TreeSignature Rebuffer::treeSignature(const BufferedNetPtr& tree)
{
  TreeSignature signature;
  appendTreeSignature(tree, signature);
  return signature;
}

void Rebuffer::appendTreeSignature(const BufferedNetPtr& tree,
                                   TreeSignature& signature)
{
  auto pointer_bits = [](const void* pointer) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pointer));
  };
  auto int_bits = [](const int value) {
    return static_cast<uint64_t>(static_cast<int64_t>(value));
  };
  if (tree == nullptr) {
    signature.push_back(0);
    return;
  }

  // Each node type fixes its child count, so a type-tagged pre-order walk is
  // unambiguous without brackets.
  signature.push_back(static_cast<uint64_t>(tree->type()) + 1);
  switch (tree->type()) {
    case BnetType::load:
      signature.push_back(pointer_bits(tree->loadPin()));
      return;
    case BnetType::wire:
      signature.push_back(int_bits(tree->location().x()));
      signature.push_back(int_bits(tree->location().y()));
      signature.push_back(int_bits(tree->layer()));
      appendTreeSignature(tree->ref(), signature);
      return;
    case BnetType::via:
      signature.push_back(int_bits(tree->location().x()));
      signature.push_back(int_bits(tree->location().y()));
      signature.push_back(int_bits(tree->layer()));
      signature.push_back(int_bits(tree->refLayer()));
      appendTreeSignature(tree->ref(), signature);
      return;
    case BnetType::buffer:
      signature.push_back(pointer_bits(tree->bufferCell()));
      signature.push_back(int_bits(tree->location().x()));
      signature.push_back(int_bits(tree->location().y()));
      appendTreeSignature(tree->ref(), signature);
      return;
    case BnetType::junction:
      signature.push_back(int_bits(tree->location().x()));
      signature.push_back(int_bits(tree->location().y()));
      appendTreeSignature(tree->ref(), signature);
      appendTreeSignature(tree->ref2(), signature);
      return;
  }
  logger_->critical(RSZ, 1012, "unhandled BufferedNet type");
}

bool BufferTreeLoadPath::hasBufferAfter(const size_t index) const
{
  for (size_t later_index = index + 1; later_index < stages.size();
       ++later_index) {
    if (stages[later_index].type == BufferTreeStageType::kBuffer) {
      return true;
    }
  }
  return false;
}

const BufferTreeLoadPath* RebufferTreePlan::loadPath(
    const sta::Pin* load_pin) const
{
  for (const BufferTreeLoadPath& load_path : load_paths) {
    if (load_path.load_pin == load_pin) {
      return &load_path;
    }
  }
  return nullptr;
}

const BufferTreeLoadPath* RebufferTreePlan::targetPath() const
{
  return loadPath(target_load_pin);
}

RebufferTreePlan Rebuffer::makePlanFromTree(const BufferedNetPtr& tree,
                                            const PlanRequest& request)
{
  BufferedNetPtr plan_tree = cloneBufferedNetTree(tree);

  // The load paths list every load of the tree, so the target path exists
  // exactly when the target load is one of them.
  std::vector<BufferTreeLoadPath> load_paths;
  std::vector<BufferTreePathStage> load_path_prefix;
  buildLoadPaths(plan_tree, load_path_prefix, load_paths);

  const FixedDelay final_slack = slackAtDriverPin(plan_tree);
  return RebufferTreePlan{
      .tree = plan_tree,
      .flat_net = request.flat_net,
      .driver_pin = const_cast<sta::Pin*>(request.drvr_pin),
      .parent = request.parent,
      .target_load_pin = request.target_load_pin,
      .load_paths = std::move(load_paths),
      .tree_input_cap = plan_tree->cap(),
      .driver_slack_gain = (final_slack - request.original_slack).toSeconds(),
      .buffer_count = plan_tree->bufferCount(),
      .load_count = plan_tree->loadCount()};
}

int Rebuffer::exportBufferTree(const BufferedNetPtr& choice,
                               sta::Net* net,  // Original Driver Net (flat)
                               int level,
                               sta::Instance* parent_in,
                               const char* instance_base_name,
                               std::vector<sta::Instance*>* inserted_buffers)
{
  // Algorithm: Bottom-Up Buffer Tree Insertion
  //
  // This recursive lambda traverses the BufferedNet tree in a bottom-up manner
  // to insert buffers while handling hierarchical connections properly.
  //
  // The algorithm works as follows:
  // 1. For leaf nodes (load), collect the physical terminal
  // (odb::dbITerm/dbBTerm)
  //    and return it as a load to the parent.
  // 2. For wire/junction nodes, recursively process children and propagate
  //    their loads upward.
  // 3. For buffer nodes:
  //    a) First, recursively collect all loads from the subtree (child_loads)
  //    b) Insert a buffer that drives those child_loads using
  //       insertBufferBeforeLoads()
  //    c) Return the buffer's input terminal as a load to the parent,
  //       effectively "intercepting" the connection
  //
  // The key insight is that we build from leaves to root, so when we insert
  // a buffer, all its downstream loads are already identified. The buffer's
  // input then becomes a load for the next level up, creating a chain of
  // buffers and hierarchical connections as specified by the BufferedNet tree.
  //
  // Return: A set of dbObjects (odb::dbITerm, dbBTerm, or dbModITerm)
  // representing
  //         the terminals that this subtree drives (i.e., the "loads" seen
  //         from the parent's perspective).
  std::function<void(const BufferedNetPtr&, sta::PinSet&, int&)> insertBuffers;

  insertBuffers = [&](const BufferedNetPtr& node,
                      sta::PinSet& current_loads,
                      int& count) {
    switch (node->type()) {
      case BufferedNetType::via:
      case BufferedNetType::wire: {
        insertBuffers(node->ref(), current_loads, count);
        break;
      }

      case BufferedNetType::junction: {
        insertBuffers(node->ref(), current_loads, count);
        insertBuffers(node->ref2(), current_loads, count);
        break;
      }

      case BufferedNetType::load: {
        const sta::Pin* load_pin = node->loadPin();

        // Skip DontTouch pins
        if (resizer_->dontTouch(load_pin)) {
          debugPrint(logger_,
                     RSZ,
                     "rebuffer",
                     3,
                     "exportBufferTree: skipped load {} due to dont touch",
                     sdc_network_->pathName(load_pin));
          return;
        }

        // Collect physical terminal
        if (load_pin != nullptr) {
          assert(db_network_->staToDb(load_pin) != nullptr);
          current_loads.insert(load_pin);
        }
        break;
      }

      case BufferedNetType::buffer: {
        // 1. Collect loads from children first (Bottom-Up)
        sta::PinSet child_loads(network_);
        insertBuffers(node->ref(), child_loads, count);

        if (child_loads.empty()) {
          return;
        }

        // 2. Insert Buffer
        // Note: We always pass 'net' (the original driver net) because
        // as we build bottom-up, the 'input' of the subtree we just processed
        // is attached to the original driver net until this buffer intercepts
        // it.
        sta::LibertyCell* buffer_cell = node->bufferCell();

        // In this rebuffer logic, target loads can be on different dbNets.
        // So we pass 'true' to 'loads_on_diff_nets' argument.
        odb::Point buffer_loc = node->location();
        odb::dbInst* buf_inst = db_network_->staToDb(
            resizer_->insertBufferBeforeLoads(net,
                                              &child_loads,
                                              buffer_cell,
                                              &buffer_loc,
                                              instance_base_name,
                                              kDefaultNetBaseName,
                                              odb::dbNameUniquifyType::ALWAYS,
                                              true /*loads_on_diff_nets*/));

        if (buf_inst) {
          count++;
          if (inserted_buffers != nullptr) {
            inserted_buffers->push_back(db_network_->dbToSta(buf_inst));
          }

          sta::LibertyPort *input, *output;
          buffer_cell->bufferPorts(input, output);

          // 3. The input of this new buffer becomes the load for the parent
          // node
          odb::dbITerm* input_term = buf_inst->findITerm(input->name().c_str());
          if (input_term) {
            sta::Pin* sta_input_pin = db_network_->dbToSta(input_term);
            current_loads.insert(sta_input_pin);
          }

          debugPrint(logger_,
                     RSZ,
                     "rebuffer",
                     3,
                     "insert {} ({}) -> {} loads",
                     buf_inst->getName(),
                     buffer_cell->name(),
                     child_loads.size());

          // Print each load pin's full hierarchical name
          if (logger_->debugCheck(RSZ, "rebuffer", 3)) {
            for (const sta::Pin* load_pin : child_loads) {
              if (load_pin) {
                debugPrint(logger_,
                           RSZ,
                           "rebuffer",
                           3,
                           "  load pin: {}",
                           sdc_network_->pathName(load_pin));
              }
            }
          }
        } else {
          // No need to issue a WARNING or ERROR because a proper
          // WARNING or ERROR has been issued already by insertBuffer API.

          // If insertion failed, pass the child loads up so connectivity isn't
          // lost
          current_loads.insert(child_loads.begin(), child_loads.end());
        }
        break;
      }
    }
  };

  int inserted_count = 0;
  sta::PinSet top_loads(network_);

  // Start the bottom-up traversal
  insertBuffers(choice, top_loads, inserted_count);

  return inserted_count;
}

void Rebuffer::printProgress(int iteration,
                             bool force,
                             bool end,
                             int remaining) const
{
  const bool start = iteration == 0;

  if (start && !end) {
    logger_->report("   Iter   |    Area   | Removed | Inserted |   Pins");
    logger_->report("          |           | Buffers | Buffers  | Remaining");
    logger_->report("-------------------------------------------------------");
  }

  if (iteration % print_interval_ == 0 || force || end) {
    const double design_area = resizer_->computeDesignArea();
    const double area_growth = design_area - initial_design_area_;
    double area_growth_percent = std::numeric_limits<double>::infinity();
    if (std::abs(initial_design_area_) > 0.0) {
      area_growth_percent = area_growth / initial_design_area_ * 100.0;
    }

    logger_->report("{: >9s} | {: >+8.1f}% | {: >7d} | {: >8d} | {: >9d}",
                    end ? "final" : std::to_string(iteration),
                    area_growth_percent,
                    removed_count_,
                    inserted_count_,
                    remaining);
  }

  if (end) {
    logger_->report("-------------------------------------------------------");
  }
}

int Rebuffer::fanout(sta::Vertex* vertex) const
{
  int fanout = 0;
  sta::VertexOutEdgeIterator edge_iter(vertex, graph_);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    // Disregard output->output timing arcs
    if (edge->isWire()) {
      fanout++;
    }
  }
  return fanout;
}

void Rebuffer::setPin(sta::Pin* drvr_pin)
{
  // set rebuffering globals
  pin_ = drvr_pin;
  drvr_port_ = network_->libertyPort(drvr_pin);
  drvr_load_high_water_mark_ = 0;
  // The gate-delay memo serves the planning of one driver.
  buffer_delay_cache_.clear();

  {
    float fanout, max_fanout, fanout_slack;
    resizer_->checkFanout(
        drvr_pin, corner_->mode(), max_, fanout, max_fanout, fanout_slack);
    if (max_fanout > 0.0) {
      fanout_limit_ = max_fanout;
    } else {
      fanout_limit_ = sta::INF;
    }

    float max_slew;
    bool max_slew_exists = false;
    sta_->findSlewLimit(
        drvr_port_, corner_, sta::MinMax::max(), max_slew, max_slew_exists);
    // Clamp the root driver pin's max slew (used by the driver-slew feasibility
    // checks in slackWithDriverCell/evaluateOption) by the clock
    // -data_path/-clock_path slew limit, as repair_design does.  Keep the raw
    // clock limit too, applied to every buffering load-slew check so inserted
    // buffers and intermediate nodes honor it (their pins are not yet in the
    // timing graph, so findSlewLimit cannot see the clock limit for them).
    net_clk_slew_limit_ = resizer_->clockSlewLimit(drvr_pin, corner_);
    const float slew_limit
        = std::min(max_slew_exists ? max_slew : sta::INF, net_clk_slew_limit_);
    drvr_pin_max_slew_ = maxSlewMargined(slew_limit);
  }
}

void Rebuffer::fullyRebuffer(sta::Pin* user_pin)
{
  double sta_runtime = 0;
  bft_runtime_ = 0;
  ra_runtime_ = 0;
  long_wire_stepping_runtime_ = 0;

  init();

  // Driver sizing on worker threads reads Resizer caches that fill on a
  // miss, so fill them for every driver here, on the main thread.
  auto warm_sizing_caches = [&](sta::Instance* inst) {
    sta::LibertyCell* cell = network_->libertyCell(inst);
    resizer_->cellLeakage(cell);
    // The any-leakage cells include every candidate driver sizing reads.
    for (sta::LibertyCell* swap : resizer_->getSwappableCellsAnyLeakage(cell)) {
      resizer_->cellLeakage(swap);
    }
  };
  // The side-load checks read the drivers of each input net from a network
  // cache that netlist edits clear per net, so fill it for a batch's drivers
  // after the previous batch's edits, before workers plan them.
  auto warm_input_drivers = [&](const sta::Pin* drvr_pin) {
    if (network_->isTopLevelPort(drvr_pin)) {
      return;
    }
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network_->pinIterator(network_->instance(drvr_pin)));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      if (network_->direction(pin)->isInput()) {
        network_->drivers(pin);
      }
    }
  };
  if (size_driver_) {
    // Tree leakage reads the leakage of every buffer the trees can use.
    for (const BufferSize& size : buffer_sizes_) {
      resizer_->cellLeakage(size.cell);
    }
  }

  std::vector<sta::Pin*> filtered_pins;
  const sta::VertexSeq drvrs = sta_->levelizedDrvrVertices();
  for (auto drvr : drvrs) {
    sta::Pin* drvr_pin = drvr->pin();
    sta::Net* net = nullptr;
    odb::dbNet* net_db = nullptr;

    // Get the flat net safely
    if (network_->isTopLevelPort(drvr_pin)) {
      net = network_->net(network_->term(drvr_pin));
      net_db = db_network_->flatNet(network_->term(drvr_pin));
    } else {
      net_db = db_network_->flatNet(drvr_pin);
      net = db_network_->dbToSta(net_db);
    }

    if (net && !resizer_->dontTouch(net) && !net_db->isConnectedByAbutment()
        && !net_db->isSpecial() && net_db->getSigType() == dbSigType::SIGNAL
        && resizer_->isPlacedNet(net_db)
        && !sta_->isClock(drvr_pin, sta_->cmdMode())
        && !sta_->isClockSrc(drvr_pin, sta_->cmdMode()->sdc())
        // Exclude tie hi/low cells and supply nets.
        && !sta_->isConstant(drvr_pin, sta_->cmdMode())
        && !resizer_->isTristateDriver(drvr_pin)) {
      sta::Instance* inst = network_->instance(drvr_pin);

      if (inst && network_->libertyCell(inst)
          && (!network_->libertyCell(inst)->isBuffer()
              || !resizer_->isLogicStdCell(inst)
              || isPortBuffer(db_network_, inst))) {
        filtered_pins.push_back(drvr_pin);
        if (size_driver_) {
          warm_sizing_caches(inst);
        }
      }
    }
  }

  std::ranges::reverse(filtered_pins);

  if (user_pin) {
    filtered_pins = {user_pin};
  }

  sta_->findRequireds();

  // Each driver's slack at pass start, for the driver sizing area hurdle;
  // its critical band below is measured against the pass-start worst slack
  // too.
  std::vector<sta::Slack> start_slacks;
  if (size_driver_) {
    start_slacks.reserve(filtered_pins.size());
    for (const sta::Pin* pin : filtered_pins) {
      const sta::Path* path
          = sta_->vertexWorstSlackPath(graph_->pinDrvrVertex(pin), max_);
      start_slacks.push_back(path != nullptr ? path->slack(sta_)
                                             : sta::Slack(sta::INF));
    }
  }

  initial_design_area_ = resizer_->computeDesignArea();
  print_interval_ = std::max((int) filtered_pins.size() / 10, 1);
  removed_count_ = 0;
  inserted_count_ = 0;

  if (print_interval_ >= 1000) {
    print_interval_ = (print_interval_ / 100) * 100;
  } else if (print_interval_ >= 100) {
    print_interval_ = (print_interval_ / 10) * 10;
  }

  initOnCorner(sta_->cmdScene());
  est::IncrementalParasiticsGuard guard(estimate_parasitics_);

  driver_resize_count_ = 0;
  size_ra_runtime_ = 0;
  size_eval_runtime_ = 0;
  size_plan_runtime_ = 0;

  // Drivers are visited in decreasing level order. Drivers on one level are
  // not in each other's fanin or fanout, and sizeDriverWithTree() skips
  // multi-output cells, so netlist edits are propagated to timing once per
  // level rather than once per driver. Siblings on one level that share an
  // input net are sized on timing without each other's resizes, so a failing
  // net whose pin load has grown past kCapGrowthLimit since the last timing
  // refresh takes no more input capacitance (dropCapGrowthCells()), which
  // stops them upsizing together without re-timing per driver.
  sta::Level timing_level = -1;
  // Loads of edited trees whose edits are not yet propagated. Their levels
  // are read when propagating, after the whole batch has been levelized.
  std::vector<const sta::Pin*> edited_loads;
  net_cap_growth_.clear();

  auto record_loads = [&](const BnetPtr& tree) {
    visitTree(
        [&](auto& recurse, int, const BnetPtr& bnet) -> int {
          switch (bnet->type()) {
            case BnetType::wire:
            case BnetType::via:
            case BnetType::buffer:
              return recurse(bnet->ref());
            case BnetType::junction:
              return recurse(bnet->ref()) + recurse(bnet->ref2());
            case BnetType::load:
              edited_loads.push_back(bnet->loadPin());
              return 1;
          }
          abort();
        },
        tree);
  };

  auto propagate_edits = [&]() {
    if (edited_loads.empty()) {
      return;
    }
    sta_->ensureLevelized();
    sta::Level max_level = 0;
    for (const sta::Pin* load : edited_loads) {
      max_level = std::max(max_level, graph_->pinDrvrVertex(load)->level());
    }
    estimate_parasitics_->updateParasitics();
    utl::DebugScopedTimer timer(sta_runtime);
    sta_->findDelays(max_level);
    search_->findArrivals(max_level);
    edited_loads.clear();
    // Stored timing now includes every resize so far, so the cap growth
    // guard only spans the next batch of edits.
    net_cap_growth_.clear();
  };

  // Lowest level whose slack driver sizing reads for the drivers on
  // `drvr`'s level from filtered_pins[first] on: the side-load checks and
  // the cap growth guard read the drivers and loads of their input nets.
  auto sizing_read_level = [&](const sta::Vertex* drvr, const size_t first) {
    sta::Level level = drvr->level();
    // Input nets already visited; a net feeds many drivers of a level.
    std::unordered_set<const sta::Net*> visited;
    for (size_t i = first; i < filtered_pins.size(); i++) {
      if (graph_->pinDrvrVertex(filtered_pins[i])->level() != drvr->level()) {
        break;
      }
      std::unique_ptr<sta::InstancePinIterator> pin_iter(
          network_->pinIterator(network_->instance(filtered_pins[i])));
      while (pin_iter->hasNext()) {
        const sta::Pin* input = pin_iter->next();
        const sta::Net* net = network_->net(input);
        if (!network_->direction(input)->isInput() || net == nullptr
            || !visited.insert(net).second) {
          continue;
        }
        for (const sta::Vertex* vertex :
             netDriverVertices(network_, graph_, net)) {
          level = std::min(level, vertex->level());
        }
      }
    }
    return level;
  };

  // Propagate all pending edits and compute required times down to `drvr`.
  // Driver sizing also reads the slack of input-net drivers and loads below
  // `drvr`, so it computes them down to the lowest of those here, while
  // arrivals and required times agree; computing them later in the level
  // would see the level's new buffers without arrivals and take their
  // fanin as unconstrained.
  auto refresh_timing = [&](sta::Vertex* drvr, const size_t first) {
    propagate_edits();
    utl::DebugScopedTimer timer(sta_runtime);
    search_->findRequireds(size_driver_ ? sizing_read_level(drvr, first)
                                        : drvr->level());
  };

  // Worst slack before rebuffering, clamped to zero; failing nets near it
  // get no area recovery relaxation.  The clamp keeps an unconstrained
  // design's infinite slack out of FixedDelay.
  const FixedDelay worst_slack(std::min<float>(sta_->worstSlack(max_), 0.0f),
                               resizer_);
  const FixedDelay critical_band(-kCriticalSlackBand * worst_slack.toSeconds(),
                                 resizer_);
  // Upper end of the critical band; a design with no failing slack has none.
  std::optional<FixedDelay> critical_limit;
  if (worst_slack < FixedDelay::ZERO) {
    critical_limit = worst_slack + critical_band;
  }

  const size_t pool_threads
      = (user_pin == nullptr && resizer_->debug_pin_ == nullptr
         && !logger_->debugCheck(RSZ, "rebuffer", 1) && sta_->threadCount() > 1
         && filtered_pins.size() >= kMinParallelDrivers)
            ? sta_->threadCount()
            : 0;
  utl::ThreadPool worker_pool(pool_threads);
  RebufferPlannerPool planners(*resizer_);
  planners.reset(sta_->cmdScene(), pool_threads);
  const bool parallel_import = pool_threads > 0
                               && estimate_parasitics_->getParasiticsSrc()
                                      == est::ParasiticsSrc::kPlacement;
  if (parallel_import) {
    estimate_parasitics_->prepareForThreads();
  }
  std::vector<DriverPlan> jobs;
  std::unordered_set<odb::dbNet*> seen_nets;
  int next_progress_iter = 0;

  const std::function<void(int)> print_progress_through = [&](const int iter) {
    for (; next_progress_iter <= iter; next_progress_iter++) {
      printProgress(next_progress_iter,
                    false,
                    false,
                    filtered_pins.size() - next_progress_iter);
    }
  };

  const std::function<void()> flush_batch = [&] {
    if (jobs.empty()) {
      return;
    }
    print_progress_through(jobs.front().iter - 1);
    std::atomic<size_t> next_job{0};
    if (pool_threads > 0 && jobs.size() > 1) {
      if (size_driver_) {
        for (const DriverPlan& job : jobs) {
          warm_input_drivers(job.drvr_pin);
        }
      }
      const std::vector<int> slots(std::min(pool_threads, jobs.size()));
      worker_pool.parallelFor(slots, [&](int) {
        const RebufferPlannerPool::Lease lease(planners);
        lease.planner().planDrivers(jobs, next_job, critical_limit);
      });
    } else {
      planDrivers(jobs, next_job, critical_limit);
    }
    commitDrivers(jobs, critical_limit, record_loads, print_progress_through);
    jobs.clear();
  };

  for (auto iter = 0; iter < filtered_pins.size(); iter++) {
    sta::Pin* drvr_pin = filtered_pins[iter];

    odb::dbNet* db_net = nullptr;
    if (network_->isTopLevelPort(drvr_pin)) {
      db_net = db_network_->flatNet(network_->term(drvr_pin));
    } else {
      db_net = db_network_->flatNet(drvr_pin);
    }

    sta::Vertex* drvr = graph_->pinDrvrVertex(drvr_pin);

    if (drvr->level() != timing_level
        || (db_net != nullptr && !seen_nets.insert(db_net).second)) {
      flush_batch();
      seen_nets.clear();
      timing_level = drvr->level();
      refresh_timing(drvr, iter);
      if (db_net != nullptr) {
        seen_nets.insert(db_net);
      }
    }

    // set rebuffering globals
    if (pool_threads == 0 && logger_->debugCheck(RSZ, "rebuffer", 1)) {
      setPin(drvr_pin);
    }

    debugPrint(logger_,
               RSZ,
               "rebuffer",
               1,
               "[iter {}] buffering pin {} max_fanout={} max_slew={}",
               iter,
               network_->name(drvr_pin),
               fanout_limit_,
               delayAsString(drvr_pin_max_slew_, 3, this));

    const bool start_critical
        = size_driver_
          && inCriticalBand(critical_limit, start_slacks[iter], resizer_);
    if (parallel_import) {
      // planDriver() imports the tree on the worker.
      jobs.push_back(DriverPlan{
          .iter = iter,
          .drvr_pin = drvr_pin,
          .db_net = db_net,
          .start_critical = start_critical,
      });
      continue;
    }
    BnetPtr original_tree = importBufferTree(drvr_pin, corner_);
    if (!original_tree) {
      if (fanout(drvr) != 0) {
        reportBnetFailure(drvr_pin, /*inner=*/false);
      }
      continue;
    }

    jobs.push_back(DriverPlan{
        .iter = iter,
        .drvr_pin = drvr_pin,
        .db_net = db_net,
        .start_critical = start_critical,
        .original_tree = original_tree,
        .unbuffered_tree = resteiner(stripTreeBuffers(original_tree)),
    });
    if (pool_threads == 0) {
      flush_batch();
    }
  }
  flush_batch();
  print_progress_through(static_cast<int>(filtered_pins.size()) - 1);
  propagate_edits();
  finishFullyRebuffer(filtered_pins.size(), sta_runtime, planners);
}

void Rebuffer::planDrivers(std::vector<DriverPlan>& jobs,
                           std::atomic<size_t>& next_job,
                           const std::optional<FixedDelay>& critical_limit)
{
  for (size_t idx = next_job.fetch_add(1, std::memory_order_relaxed);
       idx < jobs.size();
       idx = next_job.fetch_add(1, std::memory_order_relaxed)) {
    planDriver(jobs[idx], critical_limit);
  }
}

void Rebuffer::planDriver(DriverPlan& job,
                          const std::optional<FixedDelay>& critical_limit)
{
  // Planned again at commit when a worker planned it without the guard;
  // start from no plan.
  job.planner = this;
  job.area_tree = nullptr;
  job.chosen_tree = nullptr;
  job.baseline_tree = nullptr;
  job.chosen_cell = nullptr;
  job.area_recovery_failed = false;

  sta::Pin* drvr_pin = job.drvr_pin;
  sta::Vertex* drvr = graph_->pinDrvrVertex(drvr_pin);
  BnetPtr& original_tree = job.original_tree;
  if (!original_tree) {
    original_tree
        = importBufferTree(drvr_pin, corner_, &job.inner_import_failed_pins);
    if (!original_tree) {
      job.import_failed = fanout(drvr) != 0;
      return;
    }
    job.unbuffered_tree = resteiner(stripTreeBuffers(original_tree));
  }
  setPin(drvr_pin);

  bool debug = (drvr_pin == resizer_->debug_pin_);
  if (debug) {
    logger_->setDebugLevel(RSZ, "rebuffer", 4);
  }

  const utl::SetAndRestore<bool> in_bulk(in_fully_rebuffer_, true);
  drvr_loc_ = db_network_->location(drvr_pin);

  annotateLoadSlacks(original_tree, drvr);
  annotateTiming(original_tree);
  plan_net_sinks_ = original_tree->loadCount();
  plan_net_fanout_ = job.unbuffered_tree->fanout();
  plan_drvr_r_ = computePlanDriverResistance();

  // Classify each sink as failing using original_tree (already timing-annotated
  // above) rather than job.unbuffered_tree so already-buffered multi-branch
  // nets do not distort plan_drvr_corr_ or misclassify positive-slack branches
  // when all buffers are stripped simultaneously.
  const FixedDelay baseline_drvr_corr
      = clampToFixedDelay(std::get<1>(drvrPinTiming(original_tree)), resizer_);
  const utl::SetAndRestore<FixedDelay> drvr_corr_guard(plan_drvr_corr_,
                                                       baseline_drvr_corr);
  plan_net_failing_sinks_
      = annotateFailingSinks(original_tree, baseline_drvr_corr);

  sta::Slack slack = slackAtDriverPin(original_tree).toSeconds();
  sta::Path* req_path = sta_->vertexWorstSlackPath(drvr, sta::MinMax::max());
  sta::Slack sta_slack
      = req_path ? (req_path->required() - req_path->arrival()) : sta::INF;

  // Optimistic slack estimation error on the original tree: positive when our
  // timing model is optimistic relative to full STA.
  const float optimistic_slack_error = std::max(slack - sta_slack, 0.0f);

  BnetPtr timing_tree = job.unbuffered_tree;

  {
    utl::DebugScopedTimer timer(bft_runtime_);
    for (int i = 0; i < 3 && timing_tree; i++) {
      timing_tree = bufferForTiming(timing_tree);
      if (!timing_tree) {
        if (countWorkerWarning(2005)) {
          break;
        }
        logger_->warn(
            RSZ,
            2005,
            "cannot find a viable buffering solution on pin {} after {} "
            "rounds of buffering (no solution meets design rules)",
            network_->name(drvr_pin),
            i + 1);
        break;
      }
    }
  }

  if (!timing_tree) {
    return;
  }

  sta::Delay drvr_gate_delay;
  std::tie(drvr_gate_delay, std::ignore, std::ignore)
      = drvrPinTiming(timing_tree);

  // At this point `timing_tree` holds a timing-optimized solution. Now we
  // move onto area recovery. We compute `relaxation` which is the total
  // amount by which the slack is allowed to decrease as we are searching for
  // lower area solutions.
  //
  // There are two contributions:
  //
  //  - If we are projecting positive slack, we trade away quarter of it for
  //    area. If we observed on `original_tree` that our timing model was too
  //    optimistic compared to full STA, we compensate and reduce the
  //    relaxation by the error amount.
  //
  //  - No matter the projected slack, we always add a small amount
  //    (`relaxation_factor_`) of the overall projected critical path delay.
  //    This helps with not introducing buffers for marginal benefit, or to no
  //    actual benefit due to tiny timing model discrepancy. Esp. if we are
  //    keeping buffers from previous rounds of rebuffering this helps with
  //    edge cases where we cyclically insert buffers on non-critical
  //    branches. (Because the load from a newly inserted buffer and its
  //    connecting wire is evaluated as smaller by a minuscule amount from
  //    that of an existing buffer/wire. This can happen because, in the
  //    computation of wire load, we are using pin position for the existing
  //    buffer, but instance position for the new buffer.)
  //
  // A failing net whose slack before rebuffering is within
  // `kCriticalSlackBand` of the worst slack gets no relaxation: any area
  // recovered there costs WNS.  Other failing nets keep it, as recovering
  // no area on every failing net grows the design too much.
  //

  FixedDelay target_slack = -FixedDelay::INF;
  // Whether driver sizing skips the area hurdle: this failing net is within
  // kCriticalSlackBand of the worst slack, now or at pass start.
  bool hurdle_free = false;
  // Gate delay of the current driver, never negative; a term of the
  // relaxation below and the scale of the driver sizing area hurdle.
  const sta::Delay clamped_gate_delay
      = std::max(0.0f, static_cast<float>(drvr_gate_delay));

  // Check the tree isn't fully unconstrained
  if (timing_tree->slackTransition() != nullptr) {
    const FixedDelay timing_slack = slackAtDriverPin(timing_tree);
    const bool critical
        = timing_slack < FixedDelay::ZERO
          && inCriticalBand(critical_limit, sta_slack, resizer_);
    // Rebuffering downstream nets earlier in the pass can lift a driver on
    // the worst path out of the band, which stays at the pass-start worst
    // slack; one that was in the band at pass start pays no hurdle either.
    hurdle_free = critical
                  || (size_driver_ && timing_slack < FixedDelay::ZERO
                      && job.start_critical);
    sta::Delay relaxation = 0.0;
    if (!critical) {
      relaxation
          = std::max(0.0f, timing_slack.toSeconds() - optimistic_slack_error)
                / 4.0f
            + (clamped_gate_delay
               + criticalPathDelay(logger_, timing_tree).toSeconds())
                  * relaxation_factor_;
    }
    target_slack = timing_slack - FixedDelay(relaxation, resizer_);
  }

  BnetPtr area_opt_tree = timing_tree;
  {
    utl::DebugScopedTimer timer(ra_runtime_);
    for (int i = 0; i < 5 && area_opt_tree; i++) {
      area_opt_tree = recoverArea(
          area_opt_tree, target_slack, static_cast<float>(1 + i) / 5);
    }
  }

  if (!area_opt_tree) {
    job.area_recovery_failed = true;
    return;
  }

  job.area_tree = area_opt_tree;
  job.chosen_tree
      = sizeDriverWithTree(drvr_pin,
                           job.unbuffered_tree,
                           timing_tree,
                           area_opt_tree,
                           target_slack,
                           hurdle_free ? sta::Delay(0.0f) : clamped_gate_delay,
                           job.chosen_cell,
                           job.baseline_tree);

  debugPrint(logger_, RSZ, "rebuffer", 2, "-------------------------------");

  if (debug) {
    logger_->setDebugLevel(RSZ, "rebuffer", 0);
  }
}

void Rebuffer::commitDrivers(
    std::vector<DriverPlan>& jobs,
    const std::optional<FixedDelay>& critical_limit,
    const std::function<void(const BnetPtr&)>& record_loads,
    const std::function<void(int)>& print_progress_through)
{
  for (DriverPlan& job : jobs) {
    if (job.import_failed) {
      reportBnetFailure(job.drvr_pin, /*inner=*/false);
    }
    for (const sta::Pin* failed_pin : job.inner_import_failed_pins) {
      reportBnetFailure(failed_pin, /*inner=*/true);
    }
    if (!job.original_tree) {
      continue;  // No tree and no fanout: nothing to rebuffer.
    }
    print_progress_through(job.iter);
    sta::Pin* drvr_pin = job.drvr_pin;
    sta::Instance* drvr_inst = network_->instance(drvr_pin);
    // A worker planned this driver without the resizes committed before it
    // in the batch.  When the cap growth guard holds one of its inputs, plan
    // it again here, where the guard sees them, as planning in order does.
    if (job.chosen_tree && job.planner != this && size_driver_
        && !network_->isTopLevelPort(drvr_pin)
        && !cappedInputPorts(drvr_inst).empty()) {
      planDriver(job, critical_limit);
    }
    job.original_tree.reset();
    if (job.area_recovery_failed) {
      logger_->error(RSZ, 2004, "failed area recovery");
    }
    if (!job.chosen_tree) {
      continue;
    }
    odb::dbNet* db_net = job.db_net;
    BnetPtr& unbuffered_tree = job.unbuffered_tree;
    bool driver_resized = false;
    if (job.chosen_cell != nullptr) {
      // Input net pin loads before the resize, for the cap growth guard.
      const NetPinLoads loads_before = inputNetPinLoads(drvr_inst);
      driver_resized = resizer_->replaceCell(drvr_inst, job.chosen_cell);
      if (driver_resized) {
        driver_resize_count_++;
        recordCapGrowth(loads_before, inputNetPinLoads(drvr_inst));
      }
    }
    // The chosen tree was timed with the new cell; keep the baseline tree
    // if replaceCell finds no master for it.
    BnetPtr area_opt_tree = (job.chosen_cell != nullptr && !driver_resized)
                                ? job.baseline_tree
                                : job.chosen_tree;

    sta::Instance* parent = db_network_->getOwningInstanceParent(drvr_pin);
    odb::dbITerm* drvr_op_iterm = nullptr;
    odb::dbBTerm* drvr_op_bterm = nullptr;
    odb::dbModITerm* drvr_op_moditerm = nullptr;
    db_network_->staToDb(
        drvr_pin, drvr_op_iterm, drvr_op_bterm, drvr_op_moditerm);

    auto insts = collectImportedTreeBufferInstances(drvr_pin, unbuffered_tree);

    const int inserted = exportBufferTree(
        area_opt_tree, db_network_->dbToSta(db_net), 1, parent, "place");
    inserted_count_ += inserted;

    for (auto* inst : insts) {
      resizer_->removeBuffer(inst);
      removed_count_++;
    }

    if (driver_resized || inserted > 0 || !insts.empty()) {
      record_loads(unbuffered_tree);
    }
  }
}

void Rebuffer::finishFullyRebuffer(const size_t total_pins,
                                   const double sta_runtime,
                                   const RebufferPlannerPool& planners)
{
  printProgress(total_pins, false, true, 0);
  planners.reportWorkerWarnings();
  if (size_driver_) {
    logger_->info(RSZ,
                  2023,
                  "Resized {} drivers while rebuffering.",
                  driver_resize_count_);
  }

  debugPrint(logger_, RSZ, "rebuffer", 1, "Time spent");
  debugPrint(logger_, RSZ, "rebuffer", 1, "----------");
  debugPrint(logger_, RSZ, "rebuffer", 1, "STA {:.2f}", sta_runtime);
  debugPrint(
      logger_, RSZ, "rebuffer", 1, "Buffer for timing {:.2f}", bft_runtime_);
  debugPrint(logger_,
             RSZ,
             "rebuffer",
             1,
             "  of which long wire stepping {:.2f}",
             long_wire_stepping_runtime_);
  debugPrint(logger_, RSZ, "rebuffer", 1, "Recover area {:.2f}", ra_runtime_);
  debugPrint(logger_,
             RSZ,
             "rebuffer",
             1,
             "Driver sizing: recover area {:.2f}, evaluate {:.2f}, of "
             "which plan per driver {:.2f}",
             size_ra_runtime_,
             size_eval_runtime_,
             size_plan_runtime_);
}

bool Rebuffer::hasTopLevelOutputPort(sta::Net* net)
{
  sta::NetConnectedPinIterator* pin_iter = network_->connectedPinIterator(net);
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (network_->isTopLevelPort(pin) && network_->direction(pin)->isOutput()) {
      delete pin_iter;
      return true;
    }
  }
  delete pin_iter;
  return false;
}

// Keep the anchor tree in a beam: it replaces its structural twin among the
// selected options, else the last slot or a free one.  Signatures are unique
// after uniqueTreeOptions(), so the twin is a single option.
void Rebuffer::keepAnchorTree(const std::vector<RankedOption>& ranked_options,
                              const RankedOption& anchor,
                              const TreeSignature& anchor_signature,
                              const int plan_limit,
                              std::vector<RankedOption>& selected_options)
{
  const BnetPtr* anchor_twin = nullptr;
  for (const RankedOption& ranked_option : ranked_options) {
    if (ranked_option.signature == anchor_signature) {
      anchor_twin = &ranked_option.option;
      break;
    }
  }

  if (anchor_twin == nullptr) {
    return;
  }

  for (RankedOption& selected_option : selected_options) {
    if (selected_option.option == *anchor_twin) {
      selected_option = anchor;
      return;
    }
  }

  if (static_cast<int>(selected_options.size()) < plan_limit) {
    selected_options.push_back(anchor);
  } else {
    selected_options.back() = anchor;
  }
}

std::vector<Rebuffer::RankedOption> Rebuffer::uniqueTreeOptions(
    std::vector<RankedOption> options)
{
  std::vector<RankedOption> unique_options;
  // Deduplicate by the structural encoding of each tree.
  std::unordered_set<TreeSignature, boost::hash<TreeSignature>> signatures;
  for (RankedOption& option : options) {
    option.signature = treeSignature(option.option);
    if (signatures.insert(option.signature).second) {
      unique_options.push_back(std::move(option));
    }
  }

  return unique_options;
}

std::vector<Rebuffer::RankedOption> Rebuffer::limitTimingOptions(
    std::vector<RankedOption> options,
    const RankedOption& anchor,
    const int plan_limit)
{
  // The options keep the slack their selection evaluated.
  std::vector<RankedOption> ranked_options
      = uniqueTreeOptions(std::move(options));
  std::ranges::sort(ranked_options, timingOrder);

  const int selected_count
      = std::min(plan_limit, static_cast<int>(ranked_options.size()));
  std::vector<RankedOption> selected_options(
      ranked_options.begin(), ranked_options.begin() + selected_count);

  if (anchor.option != nullptr) {
    keepAnchorTree(ranked_options,
                   anchor,
                   treeSignature(anchor.option),
                   plan_limit,
                   selected_options);
  }

  return selected_options;
}

std::vector<Rebuffer::RankedOption> Rebuffer::limitAreaOptions(
    std::vector<RankedOption> options,
    const FixedDelay slack_target,
    const RankedOption& anchor,
    const int plan_limit)
{
  // The options keep the slack their selection evaluated; the target and the
  // order position are this round's.
  std::vector<RankedOption> ranked_options
      = uniqueTreeOptions(std::move(options));
  FixedDelay best_slack = -FixedDelay::INF;
  int index = 0;
  for (RankedOption& option : ranked_options) {
    best_slack = std::max(best_slack, option.slack);
    option.meets_target = option.slack >= slack_target || option.unconstrained;
    option.index = index++;
  }

  const FixedDelay slack_floor = slackLossFloor(best_slack);
  for (RankedOption& option : ranked_options) {
    option.preserves_best_slack
        = option.slack >= slack_floor || option.unconstrained;
  }

  std::ranges::sort(ranked_options, areaOrder);

  const int selected_count
      = std::min(plan_limit, static_cast<int>(ranked_options.size()));
  std::vector<RankedOption> selected_options(
      ranked_options.begin(), ranked_options.begin() + selected_count);

  if (anchor.option != nullptr) {
    keepAnchorTree(ranked_options,
                   anchor,
                   treeSignature(anchor.option),
                   plan_limit,
                   selected_options);
  }

  return selected_options;
}

FixedDelay Rebuffer::areaRecoveryTarget(const BnetPtr& tree)
{
  sta::Delay drvr_gate_delay;
  std::tie(drvr_gate_delay, std::ignore, std::ignore) = drvrPinTiming(tree);
  sta::Delay relaxation = (std::max(float(drvr_gate_delay), 0.0f)
                           + criticalPathDelay(logger_, tree).toSeconds())
                          * relaxation_factor_;
  return slackAtDriverPin(tree) - FixedDelay(relaxation, resizer_);
}

bool Rebuffer::runTimingBeam(const BnetPtr& bnet,
                             const sta::Pin* drvr_pin,
                             const bool allow_topology_rewrite,
                             const int plan_limit,
                             std::vector<RankedOption>& beam,
                             RankedOption& anchor)
{
  beam = {RankedOption{.option = bnet}};
  anchor = {.option = bnet};
  for (int i = 0; i < 3; i++) {
    std::vector<RankedOption> next_options;
    RankedOption next_anchor;
    for (const RankedOption& beam_option : beam) {
      std::vector<RankedOption> timing_options = bufferForTimingTopK(
          beam_option.option, allow_topology_rewrite, plan_limit);
      if (anchor.option != nullptr && beam_option.option == anchor.option
          && !timing_options.empty()) {
        next_anchor = timing_options.front();
      }

      next_options.insert(
          next_options.end(), timing_options.begin(), timing_options.end());
    }

    beam = limitTimingOptions(std::move(next_options), next_anchor, plan_limit);
    anchor = next_anchor;
    if (beam.empty()) {
      warnNoViableBuffering(drvr_pin, i + 1);
      return false;
    }
  }

  return true;
}

void Rebuffer::runAreaRecoveryBeam(const int plan_limit,
                                   std::vector<RankedOption>& beam,
                                   RankedOption& anchor)
{
  const FixedDelay target = areaRecoveryTarget(beam.front().option);
  FixedDelay anchor_target = target;
  if (anchor.option != nullptr) {
    anchor_target = areaRecoveryTarget(anchor.option);
  }

  for (int i = 0; i < 5 && !beam.empty(); i++) {
    std::vector<RankedOption> next_options;
    if (plan_limit > 1) {
      next_options = beam;
    }

    RankedOption next_anchor;
    for (const RankedOption& beam_option : beam) {
      if (anchor.option != nullptr && beam_option.option == anchor.option) {
        std::vector<RankedOption> anchor_area_options = recoverAreaTopK(
            beam_option.option, anchor_target, ((float) (1 + i)) / 5, 1, true);
        if (!anchor_area_options.empty()) {
          next_anchor = anchor_area_options.front();
        }

        next_options.insert(next_options.end(),
                            anchor_area_options.begin(),
                            anchor_area_options.end());
      }

      std::vector<RankedOption> area_options
          = recoverAreaTopK(beam_option.option,
                            target,
                            ((float) (1 + i)) / 5,
                            plan_limit,
                            /*strict_assured=*/false);
      next_options.insert(
          next_options.end(), area_options.begin(), area_options.end());
    }

    beam = limitAreaOptions(
        std::move(next_options), target, next_anchor, plan_limit);
    anchor = next_anchor;
  }
}

std::vector<RebufferTreePlan> Rebuffer::plansFromBeam(
    const std::vector<RankedOption>& beam,
    const RankedOption& anchor,
    const PlanRequest& request,
    const int plan_limit)
{
  std::vector<RebufferTreePlan> plans;
  plans.reserve(std::min(plan_limit, static_cast<int>(beam.size())));
  for (const RankedOption& beam_option : beam) {
    RebufferTreePlan plan = makePlanFromTree(beam_option.option, request);
    plan.anchor_tree
        = anchor.option != nullptr && beam_option.option == anchor.option;
    if (plan.targetPath() != nullptr) {
      plans.push_back(std::move(plan));
    }
  }

  return plans;
}

BufferedNetPtr Rebuffer::makeBufferedNet(const sta::Pin* drvr_pin)
{
  if (network_->isTopLevelPort(drvr_pin)) {
    warnTopPortDriver(drvr_pin);
    return nullptr;
  }

  sta::Net* const net = network_->net(drvr_pin);

  // Verilog connects by net name, so there is no way to distinguish the net
  // from the port.
  if (net == nullptr || network_->libertyPort(drvr_pin) == nullptr
      || hasTopLevelOutputPort(net)) {
    return nullptr;
  }

  BufferedNetPtr bnet = resizer_->makeBufferedNet(drvr_pin, corner_);
  if (!bnet) {
    warnBufferedNetFailed(drvr_pin);
  }

  return bnet;
}

std::vector<RebufferTreePlan> Rebuffer::makeRebufferTreePlans(
    const sta::Pin* drvr_pin,
    BufferedNetPtr bnet,
    const sta::Pin* target_load_pin,
    int max_plans)
{
  const ProfileScope profile("buffer_tree_generation");
  RepairSetupProfiler::event("buffer_tree_plan_requests");
  if (bnet == nullptr) {
    return {};
  }

  const int plan_limit = std::max(max_plans, 1);
  odb::dbNet* const db_net = db_network_->flatNet(drvr_pin);
  setPin(const_cast<sta::Pin*>(drvr_pin));

  // set_debug_pin raises the level for main-thread planning only: a worker
  // planner must not write the shared logger's level while others read it.
  const bool debug = (drvr_pin == resizer_->debug_pin_);
  if (debug && owned_delay_calc_ == nullptr) {
    logger_->setDebugLevel(RSZ, "rebuffer", 4);
  }

  debugPrint(logger_,
             RSZ,
             "rebuffer",
             2,
             "driver {}",
             sdc_network_->pathName(drvr_pin));

  sta::Vertex* drvr = graph_->pinDrvrVertex(drvr_pin);

  // annotateLoadSlacks() reads the required times the caller keeps current.
  annotateLoadSlacks(bnet, drvr);
  const PlanRequest request{.drvr_pin = drvr_pin,
                            .target_load_pin = target_load_pin,
                            .flat_net = db_network_->dbToSta(db_net),
                            .parent = db_network_->getOwningInstanceParent(
                                const_cast<sta::Pin*>(drvr_pin)),
                            .original_slack = slackAtDriverPin(bnet)};

  const bool allow_topology_rewrite = (estimate_parasitics_->getParasiticsSrc()
                                       == est::ParasiticsSrc::kPlacement);

  // The anchor tree rides along in a reserved beam slot.  The beam keeps the
  // slack each option was evaluated at.
  std::vector<RankedOption> beam;
  RankedOption anchor;
  if (!runTimingBeam(
          bnet, drvr_pin, allow_topology_rewrite, plan_limit, beam, anchor)) {
    return {};
  }

  runAreaRecoveryBeam(plan_limit, beam, anchor);
  if (beam.empty()) {
    errorAreaRecoveryFailed();
    return {};
  }

  return plansFromBeam(beam, anchor, request, plan_limit);
}

int Rebuffer::applyRebufferTreePlan(
    const RebufferTreePlan& plan,
    const char* instance_base_name,
    std::vector<sta::Instance*>* inserted_buffers)
{
  const ProfileScope profile("apply_buffer_tree");
  RepairSetupProfiler::event("buffer_tree_apply_requests");
  if (plan.flat_net == nullptr) {
    return 0;
  }

  return exportBufferTree(plan.tree,
                          plan.flat_net,
                          1,
                          plan.parent,
                          instance_base_name,
                          inserted_buffers);
}

int Rebuffer::rebufferPin(const sta::Pin* drvr_pin,
                          std::vector<sta::Instance*>* inserted_buffers)
{
  const ProfileScope profile("buffer_tree_generation");
  RepairSetupProfiler::event("buffer_tree_plan_requests");
  BufferedNetPtr bnet = makeBufferedNet(drvr_pin);
  if (bnet == nullptr) {
    return 0;
  }

  odb::dbNet* const db_net = db_network_->flatNet(drvr_pin);
  setPin(const_cast<sta::Pin*>(drvr_pin));

  const bool debug = (drvr_pin == resizer_->debug_pin_);
  if (debug) {
    logger_->setDebugLevel(RSZ, "rebuffer", 4);
  }
  debugPrint(logger_,
             RSZ,
             "rebuffer",
             2,
             "driver {}",
             sdc_network_->pathName(drvr_pin));

  sta::Vertex* drvr = graph_->pinDrvrVertex(drvr_pin);

  {
    const ProfileScope sta_profile("incremental_sta");
    sta_->findRequireds();
  }
  annotateLoadSlacks(bnet, drvr);

  const bool allow_topology_rewrite = (estimate_parasitics_->getParasiticsSrc()
                                       == est::ParasiticsSrc::kPlacement);

  for (int i = 0; i < 3; i++) {
    bnet = bufferForTiming(bnet, allow_topology_rewrite);
    if (!bnet) {
      warnNoViableBuffering(drvr_pin, i + 1);
      break;
    }
  }

  if (!bnet) {
    return 0;
  }

  const FixedDelay target = areaRecoveryTarget(bnet);
  for (int i = 0; i < 5 && bnet; i++) {
    bnet = recoverArea(bnet, target, ((float) (1 + i)) / 5);
  }

  if (!bnet) {
    errorAreaRecoveryFailed();
    return 0;
  }

  sta::Instance* parent
      = db_network_->getOwningInstanceParent(const_cast<sta::Pin*>(drvr_pin));
  odb::dbITerm* drvr_op_iterm = nullptr;
  odb::dbBTerm* drvr_op_bterm = nullptr;
  odb::dbModITerm* drvr_op_moditerm = nullptr;
  db_network_->staToDb(
      drvr_pin, drvr_op_iterm, drvr_op_bterm, drvr_op_moditerm);

  int inserted_count;
  {
    const ProfileScope apply_profile("apply_buffer_tree");
    RepairSetupProfiler::event("buffer_tree_apply_requests");
    inserted_count = exportBufferTree(bnet,
                                      db_network_->dbToSta(db_net),
                                      1,
                                      parent,
                                      "rebuffer",
                                      inserted_buffers);
  }

  debugPrint(logger_, RSZ, "rebuffer", 2, "-------------------------------");

  return inserted_count;
}

void Rebuffer::rebufferNet(const sta::Pin* drvr_pin)
{
  init();
  initOnCorner(sta_->cmdScene());
  est::IncrementalParasiticsGuard guard(estimate_parasitics_);
  const int inserted_buffer_count = rebufferPin(drvr_pin);
  logger_->report("Inserted {} buffers.", inserted_buffer_count);
}

};  // namespace rsz
