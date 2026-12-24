// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "estimator/SequentialTimingEstimator.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/profile/RepairSetupProfiler.hh"
#include "est/EstimateParasitics.h"
#include "estimator/TimingEstimator.hh"
#include "rsz/Resizer.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathExpanded.hh"
#include "sta/PocvMode.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/SearchPred.hh"
#include "sta/Sequential.hh"
#include "sta/Sta.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/TimingRole.hh"
#include "sta/VisitPathEnds.hh"
#include "utl/Logger.h"

namespace rsz {

RegisterOutputReject registerOutputRejectReason(const sta::LibertyCell* cell,
                                                const sta::LibertyPort* output)
{
  if (cell == nullptr || output == nullptr) {
    return RegisterOutputReject::kNoCellOrOutput;
  }
  if (cell->isClockGate()) {
    return RegisterOutputReject::kClockGate;
  }
  if (std::ranges::any_of(cell->sequentials(),
                          [](const sta::Sequential& sequential) {
                            return !sequential.isRegister();
                          })) {
    return RegisterOutputReject::kLatchGroup;
  }

  // Constrained data inputs: the inputs a setup/hold check lands on.  Not
  // the generic role: recovery/removal (async set/clear) map to setup/hold.
  std::set<const sta::LibertyPort*> data_ports;
  for (const sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    const sta::TimingRole* role = arc_set->role();
    if (role == sta::TimingRole::setup() || role == sta::TimingRole::hold()) {
      data_ports.insert(arc_set->to());
    }
  }

  // Decide from the arcs into this output, not from the statetable: a cell
  // may hold several statetables (OpenSTA keeps the last), and a statetable
  // latch's enable arc is regClkToQ without -infer_latches.  A register
  // output has a clk->Q arc and no arc from a checked data input; a latch is
  // transparent, so its data input also has an arc to the output.
  bool has_clock_to_q = false;
  for (const sta::TimingArcSet* arc_set : cell->timingArcSetsTo(output)) {
    const sta::TimingRole* role = arc_set->role()->genericRole();
    if (role == sta::TimingRole::latchEnToQ()
        || role == sta::TimingRole::latchDtoQ()) {
      return RegisterOutputReject::kLatchArc;
    }
    if (role == sta::TimingRole::regClkToQ()) {
      has_clock_to_q = true;
    } else if (!role->isTimingCheck() && role != sta::TimingRole::regSetClr()
               && data_ports.contains(arc_set->from())) {
      return RegisterOutputReject::kTransparentDataArc;
    }
  }
  return has_clock_to_q ? RegisterOutputReject::kNone
                        : RegisterOutputReject::kNoClkToQ;
}

const char* registerOutputRejectName(const RegisterOutputReject reason)
{
  switch (reason) {
    case RegisterOutputReject::kNone:
      return "none";
    case RegisterOutputReject::kNoCellOrOutput:
      return "no_cell_or_output";
    case RegisterOutputReject::kClockGate:
      return "clock_gate";
    case RegisterOutputReject::kLatchGroup:
      return "latch_group";
    case RegisterOutputReject::kLatchArc:
      return "latch_arc";
    case RegisterOutputReject::kTransparentDataArc:
      return "transparent_data_arc";
    case RegisterOutputReject::kNoClkToQ:
      return "no_clk_to_q";
  }
  return "unknown";
}

bool isRegisterOutput(const sta::LibertyCell* cell,
                      const sta::LibertyPort* output)
{
  return registerOutputRejectReason(cell, output)
         == RegisterOutputReject::kNone;
}

namespace {

using VertexPtrSet = std::unordered_set<const sta::Vertex*>;

// Walks the edges a generated clock's source path takes in one mode: the
// edges STA times (no timing checks, and no disabled pins or arcs,
// conditions or constant values blocking them), only wires and
// combinational arcs for a -combinational clock, and no edge out of a pin
// where set_sense -stop_propagation stops the master clock.
class SourcePathWalker
{
 public:
  SourcePathWalker(sta::Sta* sta, const sta::Mode* mode, sta::Clock* clock)
      : graph_(sta->graph()),
        mode_(mode),
        search_pred_(sta),
        combinational_(clock->combinational()),
        master_(clock->masterClk())
  {
  }

  // The vertices reached from seeds, seeds included, back over in edges or
  // forward over out edges, staying in region when it is given.
  VertexPtrSet reach(const std::vector<sta::Vertex*>& seeds,
                     const bool forward,
                     const VertexPtrSet* region) const
  {
    VertexPtrSet reached(seeds.begin(), seeds.end());
    std::vector<sta::Vertex*> queue(seeds);
    while (!queue.empty()) {
      sta::Vertex* vertex = queue.back();
      queue.pop_back();
      const auto step = [&](sta::Edge* edge) {
        sta::Vertex* from = forward ? vertex : edge->from(graph_);
        sta::Vertex* to = forward ? edge->to(graph_) : vertex;
        sta::Vertex* next = forward ? to : from;
        if ((region == nullptr || region->contains(next))
            && follows(edge, from, to) && reached.insert(next).second) {
          queue.push_back(next);
        }
      };
      if (forward) {
        sta::VertexOutEdgeIterator edge_iter(vertex, graph_);
        while (edge_iter.hasNext()) {
          step(edge_iter.next());
        }
      } else {
        sta::VertexInEdgeIterator edge_iter(vertex, graph_);
        while (edge_iter.hasNext()) {
          step(edge_iter.next());
        }
      }
    }
    return reached;
  }

 private:
  bool follows(sta::Edge* edge,
               const sta::Vertex* from,
               const sta::Vertex* to) const
  {
    const sta::TimingRole* role = edge->role();
    return search_pred_.searchFrom(from, mode_)
           && search_pred_.searchThru(edge, mode_)
           && search_pred_.searchTo(to, mode_)
           && (!combinational_ || role->isWire()
               || role == sta::TimingRole::combinational())
           && (master_ == nullptr
               || !mode_->sdc()->clkStopPropagation(from->pin(), master_));
  }

  sta::Graph* graph_;
  const sta::Mode* mode_;
  const sta::SearchPred1 search_pred_;
  const bool combinational_;
  const sta::Clock* master_;
};

// Adds to insts the instances with an output on the source path of clock in
// mode.  OpenSTA times a generated clock's source latency over the paths
// from its master clock through its -source pin to its definition pins, so a
// cell on such a path moves that latency.  Other clocks that merge on the
// way, such as at a clock mux, or the master clock reaching the definition
// pin over another leg, do not end the path; a leg that case analysis or a
// disabled pin blocks, or where the master clock stops, does.
void addSourcePathInstances(sta::Sta* sta,
                            const sta::Mode* mode,
                            sta::Clock* clock,
                            std::unordered_set<const sta::Instance*>& insts)
{
  sta::Graph* graph = sta->graph();
  sta::Network* network = sta->network();
  const SourcePathWalker walker(sta, mode, clock);

  // The definition pins, where the source path ends, and every vertex back
  // from them.
  std::vector<sta::Vertex*> definitions;
  for (const sta::Pin* pin : clock->leafPins()) {
    sta::Vertex* vertex = nullptr;
    sta::Vertex* bidirect_driver = nullptr;
    graph->pinVertices(pin, vertex, bidirect_driver);
    for (sta::Vertex* definition : {vertex, bidirect_driver}) {
      if (definition != nullptr) {
        definitions.push_back(definition);
      }
    }
  }
  const VertexPtrSet to_definition
      = walker.reach(definitions, /*forward=*/false, nullptr);

  // The vertices of the master clock's pins, where the source path starts,
  // and of the -source pin it passes (a hierarchical pin resolves to its leaf
  // drivers); without a -source pin, the master's.
  std::vector<sta::Vertex*> masters;
  if (clock->masterClk() != nullptr) {
    for (const sta::Pin* pin : clock->masterClk()->leafPins()) {
      graph->verticesApply(
          pin, [&](sta::Vertex* vertex) { masters.push_back(vertex); });
    }
  }
  std::vector<sta::Vertex*> sources = masters;
  if (clock->srcPin() != nullptr) {
    sta::VertexSet source_set(graph);
    clock->srcPinVertices(source_set, network, graph);
    sources.assign(source_set.begin(), source_set.end());
  }

  // An output that reaches a definition pin is on the source path when the
  // master clock reaches it and it passes the source pin, on either side of
  // it: a register that only drives a clock mux's select from another clock
  // is not.
  const VertexPtrSet from_master
      = walker.reach(masters, /*forward=*/true, &to_definition);
  const VertexPtrSet to_source
      = walker.reach(sources, /*forward=*/false, nullptr);
  const VertexPtrSet from_source
      = walker.reach(sources, /*forward=*/true, &to_definition);
  for (const sta::Vertex* vertex : to_definition) {
    const sta::Pin* pin = vertex->pin();
    if (network->isDriver(pin)
        && (masters.empty() || from_master.contains(vertex))
        && (sources.empty() || to_source.contains(vertex)
            || from_source.contains(vertex))) {
      insts.insert(network->instance(pin));
    }
  }
}

}  // namespace

ClockSourceInstances::ClockSourceInstances(sta::Sta* sta) : sta_(sta)
{
  for (const sta::Mode* mode : sta->modes()) {
    for (sta::Clock* clock : mode->sdc()->clocks()) {
      if (clock->isGenerated()) {
        addSourcePathInstances(sta, mode, clock, source_path_insts_);
      }
    }
  }
}

bool ClockSourceInstances::contains(const sta::Instance* inst) const
{
  if (source_path_insts_.contains(inst)) {
    return true;
  }

  // An output that is a clock in some mode.
  sta::Network* network = sta_->network();
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network->pinIterator(inst));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (network->isDriver(pin)
        && std::ranges::any_of(sta_->modes(), [&](const sta::Mode* mode) {
             return sta_->isClock(pin, mode);
           })) {
      return true;
    }
  }
  return false;
}

namespace {

// A check the estimator cannot model is skipped when its slack is at least
// this; a cell swap moves a check margin by a few ps at most.
constexpr float kUnscoredCheckSlackGuard = 25.0e-12f;

// A worst slack that moves by less than this is unchanged; float rounding of
// a point the swap does not touch stays far below it.
constexpr double kWorstSlackTolerance = 1.0e-15;

// What drives a prepared pin, which decides how its timing moves with the
// input capacitance a candidate connects to the pin's net.
enum class PinDriver : uint8_t
{
  // No driver model: the timing holds only for an unchanged load.
  kUnmodeled,
  // An ideal clock: the timing never moves.
  kIdealClock,
  // A gate: its table models replay the load change.
  kGate,
  // A top-level port, which has no gate model: the port's drive resistance
  // (set_driving_cell or set_drive; zero for an ideal input) moves the
  // arrival with the load, and the slew stays.
  kTopLevelPort,
  // An output of the flip-flop itself: the candidate replaces the driver too.
  // Each candidate's clock-to-output model replays the launch at the changed
  // load, from a launch clock prepared on its own clock path.
  kOwnClkToQ,
};

// The timing at a pin of the flip-flop and the models that replay it for
// each candidate.
struct PreparedPinTiming
{
  const sta::MinMax* min_max{nullptr};
  PinDriver driver{PinDriver::kUnmodeled};
  std::optional<sta::Pvt> driver_pvt;
  // kGate and kOwnClkToQ: the driver's stage at the current load.
  DelayStageState driver_stage;
  // kGate: the table models of the stage's arc and its slew merge arcs.
  std::vector<const sta::GateTimingModel*> driver_gate_models;
  // kOwnClkToQ: each candidate's clock-to-output model, in candidate order.
  std::vector<const sta::GateTimingModel*> candidate_clk_to_q_models;
  std::vector<float> candidate_connected_input_caps;
  float current_connected_input_cap{0.0f};
  float slew{0.0f};
  float delay_derate{1.0f};
  // kTopLevelPort: the port's drive resistance.
  float port_drive_resistance{0.0f};
};

struct PreparedSetupHoldCheck
{
  const sta::MinMax* min_max{nullptr};
  std::optional<sta::Pvt> pvt;
  PreparedPinTiming data;
  PreparedPinTiming clock;
  // A data input driven by the flip-flop itself: the clock input on the
  // launch side of that path, which may be another clock path or OCV sense
  // than the capture clock.
  std::optional<PreparedPinTiming> own_launch_clock;
  std::optional<PreparedPinTiming> clock_check_slew_input;
  std::vector<const sta::CheckTimingModel*> candidate_check_models;
  float related_out_cap{0.0f};
  float baseline_check_margin{0.0f};
  float check_derate{1.0f};
  double baseline_slack{0.0};
  bool setup{false};
  // A path-delay end that ignores clock latency: the capture clock's arrival
  // is not in its required time, but its slew still sets the check margin.
  bool ignore_clock_latency{false};
  // A setup check of a capture-cell target's endpoint, one of the target's
  // own points.
  bool gain_check{false};
};

std::optional<sta::Pvt> copyPvt(const sta::Pvt* pvt)
{
  if (pvt == nullptr) {
    return std::nullopt;
  }
  return *pvt;
}

const sta::Pvt* pvtValue(const std::optional<sta::Pvt>& pvt)
{
  return pvt ? &*pvt : nullptr;
}

const sta::TimingArc* matchingArc(const sta::TimingArc* reference,
                                  const sta::LibertyCell* cell)
{
  const sta::LibertyPort* from
      = cell->findLibertyPort(reference->from()->name());
  const sta::LibertyPort* to = cell->findLibertyPort(reference->to()->name());
  if (from == nullptr || to == nullptr) {
    return nullptr;
  }

  for (const sta::TimingArcSet* set : cell->timingArcSets(from, to)) {
    const sta::TimingArc* arc = findMatchingTimingArc(reference, set);
    if (arc != nullptr) {
      const sta::LibertyPort* related = reference->set()->relatedOut();
      const sta::LibertyPort* candidate_related = set->relatedOut();
      if ((related == nullptr) != (candidate_related == nullptr)
          || (related != nullptr
              && related->name() != candidate_related->name())) {
        continue;
      }
      return arc;
    }
  }

  return nullptr;
}

// The gate model of reference's arc on each candidate's scene cell, in
// candidate order; null for a candidate without the arc.
std::vector<const sta::GateTimingModel*> candidateGateModels(
    const sta::TimingArc* reference,
    const sta::LibertyCellSeq& candidates,
    const sta::Scene* scene,
    const sta::MinMax* min_max)
{
  std::vector<const sta::GateTimingModel*> models;
  models.reserve(candidates.size());
  for (sta::LibertyCell* candidate : candidates) {
    const sta::LibertyCell* candidate_cell
        = candidate->sceneCell(scene, min_max);
    const sta::TimingArc* candidate_arc
        = candidate_cell != nullptr ? matchingArc(reference, candidate_cell)
                                    : nullptr;
    models.push_back(candidate_arc != nullptr
                         ? candidate_arc->gateModel(scene, min_max)
                         : nullptr);
  }
  return models;
}

// The check model of reference's arc on each candidate's scene cell, in
// candidate order; null for a candidate without the arc.
std::vector<const sta::CheckTimingModel*> candidateCheckModels(
    const sta::TimingArc* reference,
    const sta::LibertyCellSeq& candidates,
    const sta::Scene* scene,
    const sta::MinMax* min_max)
{
  std::vector<const sta::CheckTimingModel*> models;
  models.reserve(candidates.size());
  for (sta::LibertyCell* candidate : candidates) {
    const sta::LibertyCell* candidate_cell
        = candidate->sceneCell(scene, min_max);
    const sta::TimingArc* candidate_arc
        = candidate_cell != nullptr ? matchingArc(reference, candidate_cell)
                                    : nullptr;
    models.push_back(candidate_arc != nullptr
                         ? candidate_arc->checkModel(scene, min_max)
                         : nullptr);
  }
  return models;
}

float pinCapacitance(sta::LibertyCell* cell,
                     std::string_view port_name,
                     const sta::Scene* scene,
                     const sta::RiseFall* rf,
                     const sta::MinMax* min_max,
                     const sta::Pvt* pvt)
{
  const float missing = std::numeric_limits<float>::quiet_NaN();
  const sta::LibertyCell* scene_cell = cell->sceneCell(scene, min_max);
  const sta::LibertyPort* port = scene_cell == nullptr
                                     ? nullptr
                                     : scene_cell->findLibertyPort(port_name);
  if (port == nullptr) {
    return missing;
  }

  // The unscaled lookup tells whether the port has a capacitance at all.
  bool exists = false;
  float unscaled_cap = 0.0f;
  port->capacitance(rf, min_max, unscaled_cap, exists);

  // The scaled-port overload can insert into a Liberty map: prepare only.
  const float cap = port->capacitance(
      rf, min_max, scene->sdc()->operatingConditions(min_max), pvt);
  return (exists || cap > 0.0f) && std::isfinite(cap) && cap >= 0.0f ? cap
                                                                     : missing;
}

bool tableDelay(const sta::GateTimingModel* model,
                const sta::Pvt* pvt,
                float slew,
                float cap,
                float& delay,
                float& output_slew)
{
  if (model == nullptr) {
    return false;
  }

  model->gateDelay(pvt, slew, cap, delay, output_slew);
  return std::isfinite(delay) && std::isfinite(output_slew)
         && output_slew >= 0.0f;
}

// The flip-flop a swap replaces and the cells that may replace it.
struct FlipFlopSwap
{
  Resizer& resizer;
  sta::Instance* inst;
  const sta::LibertyCellSeq& candidates;
};

bool prepareInputCaps(const FlipFlopSwap& swap,
                      const sta::Path* path,
                      PreparedPinTiming& context)
{
  Resizer& resizer = swap.resizer;
  const sta::LibertyCellSeq& candidates = swap.candidates;
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  const sta::RiseFall* rf = path->transition(sta);
  const sta::Pvt* pvt
      = resizer.sta()->pvt(swap.inst, context.min_max, scene->sdc());

  // Include every replaced input sharing this net, not just the selected D/CK.
  sta::Network* network = resizer.network();
  std::unique_ptr<sta::PinConnectedPinIterator> pins(
      network->connectedPinIterator(path->pin(sta)));

  int drivers = 0;
  bool found_load_port = false;
  while (pins->hasNext()) {
    const sta::Pin* pin = pins->next();
    drivers += network->isDriver(pin);
    if (network->instance(pin) != swap.inst || !network->isLoad(pin)) {
      continue;
    }

    const sta::LibertyPort* port = network->libertyPort(pin);
    found_load_port = true;

    context.current_connected_input_cap += pinCapacitance(
        port->libertyCell(), port->name(), scene, rf, context.min_max, pvt);
    for (size_t index = 0; index < candidates.size(); ++index) {
      context.candidate_connected_input_caps[index] += pinCapacitance(
          candidates[index], port->name(), scene, rf, context.min_max, pvt);
    }
  }

  return drivers == 1 && (found_load_port || network->isDriver(path->pin(sta)))
         && std::isfinite(context.current_connected_input_cap);
}

// The gate driving the input on path (kGate): its table models at the current
// load and its delay derate, so the estimates can replay a load change.
bool prepareInputDriver(Resizer& resizer,
                        const sta::Path* path,
                        const sta::Path* driver_path,
                        const sta::MinMax* min_max,
                        PreparedPinTiming& context)
{
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  sta::Pin* driver_pin = driver_path->pin(sta);
  sta::Instance* driver_inst = resizer.network()->instance(driver_pin);
  sta::PathExpanded expanded(driver_path, sta);
  const std::optional<EstimatorContext> prepared
      = TimingEstimator::buildContext(resizer,
                                      driver_inst,
                                      driver_pin,
                                      expanded,
                                      expanded.size() - 1,
                                      scene,
                                      context.min_max,
                                      0);
  if (!prepared) {
    return false;
  }

  context.driver = PinDriver::kGate;
  context.driver_stage = prepared->target();
  DelayStageState& stage = context.driver_stage;
  context.driver_pvt = copyPvt(stage.arc.pvt);
  stage.load_cap = sta->graphDelayCalc()->loadCap(
      driver_pin, path->transition(sta), scene, min_max);
  context.driver_gate_models.push_back(
      stage.arc.ref_arc->gateModel(scene, min_max));
  if (!tableDelay(context.driver_gate_models.front(),
                  pvtValue(context.driver_pvt),
                  stage.input_slew,
                  stage.load_cap,
                  stage.current_model_delay,
                  stage.current_model_slew)) {
    return false;
  }

  for (OutputSlewMergeArc& arc : stage.output_slew_merge_arcs) {
    const sta::GateTimingModel* model = arc.ref_arc->gateModel(scene, min_max);
    float delay = 0.0f;
    if (!tableDelay(model,
                    pvtValue(context.driver_pvt),
                    arc.input_slew,
                    stage.load_cap,
                    delay,
                    arc.current_model_slew)) {
      return false;
    }

    context.driver_gate_models.push_back(model);
    if (min_max->compare(arc.current_model_slew, stage.current_model_slew)) {
      stage.current_model_slew = arc.current_model_slew;
    }
  }

  context.delay_derate = scene->sdc()->timingDerateInstance(
      driver_path->prevPath()->pin(sta),
      sta::TimingDerateCellType::cell_delay,
      driver_path->isClock(sta) ? sta::PathClkOrData::clk
                                : sta::PathClkOrData::data,
      stage.arc.inputRiseFall(),
      context.min_max);

  // Leave only immutable Liberty handles and numerical state in the prepared
  // timing.
  stage.arc.scene = nullptr;
  stage.arc.pvt = nullptr;
  stage.driver_pin = nullptr;

  return std::isfinite(stage.load_cap) && std::isfinite(context.delay_derate);
}

// A pin the flip-flop's own output drives (kOwnClkToQ), a data input or an
// output that launches a path: the clock-to-output arc of the current cell
// and of each candidate at the current launch slew and output load, so the
// estimates can replay a candidate's launch.
bool prepareOwnClkToQ(const FlipFlopSwap& swap,
                      const sta::Path* driver_path,
                      PreparedPinTiming& context)
{
  Resizer& resizer = swap.resizer;
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = driver_path->scene(sta);
  const sta::Path* clock_path = driver_path->prevPath();
  const sta::TimingArc* arc = driver_path->prevArc(sta);
  const sta::Pin* driver_pin = driver_path->pin(sta);
  if (clock_path == nullptr || arc == nullptr
      || (arc->role() != sta::TimingRole::regClkToQ()
          && arc->role() != sta::TimingRole::regSetClr())) {
    return false;
  }

  // Use the same launch slew as delay calculation, including ideal clocks.
  DelayStageState stage;
  stage.input_slew = sta::delayAsFloat(
      sta->graphDelayCalc()->edgeFromSlew(clock_path->vertex(sta),
                                          arc->fromEdge()->asRiseFall(),
                                          arc->role(),
                                          scene,
                                          context.min_max));
  stage.load_cap = sta->graphDelayCalc()->loadCap(
      driver_pin, driver_path->transition(sta), scene, context.min_max);
  context.driver_pvt
      = copyPvt(resizer.sta()->pvt(swap.inst, context.min_max, scene->sdc()));
  if (!tableDelay(arc->gateModel(scene, context.min_max),
                  pvtValue(context.driver_pvt),
                  stage.input_slew,
                  stage.load_cap,
                  stage.current_model_delay,
                  stage.current_model_slew)) {
    return false;
  }

  // The same arc of each candidate; a candidate without it is unscorable.
  context.candidate_clk_to_q_models
      = candidateGateModels(arc, swap.candidates, scene, context.min_max);

  context.delay_derate = scene->sdc()->timingDerateInstance(
      clock_path->pin(sta),
      sta::TimingDerateCellType::cell_delay,
      sta::PathClkOrData::data,
      arc->fromEdge()->asRiseFall(),
      context.min_max);
  context.driver = PinDriver::kOwnClkToQ;
  context.driver_stage = stage;
  return std::isfinite(stage.load_cap) && std::isfinite(context.delay_derate);
}

bool prepareInput(const FlipFlopSwap& swap,
                  const sta::Path* path,
                  float check_slew,
                  const sta::MinMax* min_max,
                  PreparedPinTiming& context)
{
  Resizer& resizer = swap.resizer;
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  context.min_max = min_max;
  context.slew = check_slew;
  context.candidate_connected_input_caps.resize(swap.candidates.size(), 0.0f);
  if (!std::isfinite(check_slew) || check_slew < 0.0f) {
    return false;
  }

  if (path->isClock(sta)
      && scene->mode()->clkNetwork()->isIdealClock(path->pin(sta))) {
    context.driver = PinDriver::kIdealClock;
    return true;
  }

  if (!prepareInputCaps(swap, path, context)) {
    return false;
  }

  // An input that a wire does not reach has no driver to model; it is usable
  // only for unchanged load.
  const sta::Path* driver_path = path->prevPath();
  if (driver_path == nullptr || path->prevArc(sta) == nullptr
      || !path->prevArc(sta)->role()->isWire()) {
    return true;
  }

  sta::Instance* driver_inst
      = resizer.network()->instance(driver_path->pin(sta));
  if (driver_inst == swap.inst) {
    return prepareOwnClkToQ(swap, driver_path, context);
  }

  // A path that starts at the driver: a top-level port drives the input at its
  // drive resistance; any other start is usable only for unchanged load.
  if (driver_path->prevArc(sta) == nullptr) {
    const sta::Pin* driver_pin = driver_path->pin(sta);
    if (resizer.network()->isTopLevelPort(driver_pin)) {
      context.driver = PinDriver::kTopLevelPort;
      context.port_drive_resistance = resizer.driveResistance(driver_pin);
    }
    return true;
  }

  return prepareInputDriver(resizer, path, driver_path, min_max, context);
}

bool checkMargin(const sta::CheckTimingModel* model,
                 const PreparedSetupHoldCheck& context,
                 float data_slew,
                 float clock_slew,
                 float& margin)
{
  if (model == nullptr) {
    return false;
  }

  // Liberty check arcs run from related clock to constrained data, in that
  // order.
  margin = sta::delayAsFloat(model->checkDelay(pvtValue(context.pvt),
                                               clock_slew,
                                               data_slew,
                                               context.related_out_cap,
                                               context.min_max,
                                               sta::PocvMode::scalar));
  return std::isfinite(margin);
}

// The slew of the rf edge at vertex, the input of a cell, in scene for
// slew_min_max: the ideal clock slew at an ideal clock pin, as STA uses it;
// zero without a vertex.
sta::Slew inputSlew(Resizer& resizer,
                    const sta::Vertex* vertex,
                    const sta::RiseFall* rf,
                    const sta::Scene* scene,
                    const sta::MinMax* slew_min_max)
{
  if (vertex == nullptr) {
    return 0.0f;
  }
  const sta::ClkNetwork* clock_network = scene->mode()->clkNetwork();
  if (clock_network->isIdealClock(vertex->pin())) {
    return clock_network->idealClkSlew(vertex->pin(), rf, slew_min_max);
  }
  return resizer.graph()->slew(
      vertex, rf, scene->dcalcAnalysisPtIndex(slew_min_max));
}

// The clock input that launches clk_to_q, a kOwnClkToQ output: its timing on
// the clock path launch, at the slew the clock-to-output arc was prepared
// with.  False when the clock input cannot be prepared.
bool prepareLaunchClock(const FlipFlopSwap& swap,
                        const sta::Path* launch,
                        const PreparedPinTiming& clk_to_q,
                        PreparedPinTiming& launch_clock)
{
  return prepareInput(swap,
                      launch,
                      clk_to_q.driver_stage.input_slew,
                      launch->minMax(swap.resizer.staState()),
                      launch_clock);
}

// The data and clock inputs of end's check at the slews it reads, the launch
// clock of a path the flip-flop launches into its own input, and the clock
// input again for the check-slew analysis when it differs from the capture
// arrival's.
bool prepareCheckInputs(const FlipFlopSwap& swap,
                        const sta::PathEnd* end,
                        const float data_slew,
                        const float clock_slew,
                        PreparedSetupHoldCheck& context)
{
  const sta::StaState* sta = swap.resizer.staState();
  const sta::Path* data_path = end->path();
  const sta::Path* clock_path = end->targetClkPath();
  const sta::MinMax* clock_min_max = clock_path->minMax(sta);
  const sta::MinMax* waveform_min_max
      = data_path->scene(sta)->checkClkSlewMinMax(context.min_max);
  if (!prepareInput(swap, data_path, data_slew, context.min_max, context.data)
      || !prepareInput(
          swap, clock_path, clock_slew, clock_min_max, context.clock)) {
    return false;
  }

  if (context.data.driver == PinDriver::kOwnClkToQ) {
    // A path the flip-flop launches into its own input may launch on a
    // different clock path or OCV sense, and its clock-to-output arc sees the
    // candidate's change of the launch clock's arrival and slew.
    const sta::Path* launch = data_path->prevPath()->prevPath();
    if (!prepareLaunchClock(
            swap, launch, context.data, context.own_launch_clock.emplace())) {
      return false;
    }
  }

  // The check-slew analysis reuses the fixed clock topology, not its arrival
  // sense.  Its delay delta never replaces the capture-arrival delta.
  if (waveform_min_max != clock_min_max
      && context.clock.driver != PinDriver::kIdealClock) {
    context.clock_check_slew_input.emplace();
    if (!prepareInput(swap,
                      clock_path,
                      clock_slew,
                      waveform_min_max,
                      *context.clock_check_slew_input)) {
      return false;
    }
  }
  return true;
}

// The load of the output check_arc's set names as related, which the check
// model may read, into context.related_out_cap; it stays zero without one.
// False when the cell has no such pin.
bool prepareRelatedOutputCap(const FlipFlopSwap& swap,
                             const sta::TimingArc* check_arc,
                             const sta::Path* data_path,
                             PreparedSetupHoldCheck& context)
{
  const sta::LibertyPort* related_out = check_arc->set()->relatedOut();
  if (related_out == nullptr) {
    return true;
  }

  const sta::StaState* sta = swap.resizer.staState();
  const sta::Pin* pin
      = swap.resizer.network()->findPin(swap.inst, related_out->name());
  if (pin == nullptr) {
    return false;
  }

  context.related_out_cap = sta->graphDelayCalc()->loadCap(
      pin, data_path->transition(sta), data_path->scene(sta), context.min_max);
  return true;
}

bool prepareSetupHoldCheck(const FlipFlopSwap& swap,
                           const sta::PathEnd* end,
                           PreparedSetupHoldCheck& context)
{
  Resizer& resizer = swap.resizer;
  sta::Instance* inst = swap.inst;
  const sta::StaState* sta = resizer.staState();
  const sta::Path* data_path = end->path();
  const sta::Path* clock_path = end->targetClkPath();
  const sta::Scene* scene = data_path->scene(sta);
  context.min_max = data_path->minMax(sta);
  const sta::LibertyCell* cell
      = resizer.network()->libertyCell(inst)->sceneCell(scene, context.min_max);
  if (cell == nullptr || clock_path == nullptr) {
    return false;
  }

  const sta::TimingArc* check_arc = matchingArc(end->checkArc(), cell);
  if (check_arc == nullptr) {
    return false;
  }

  context.pvt
      = copyPvt(resizer.sta()->pvt(inst, context.min_max, scene->sdc()));
  context.setup = check_arc->role() == sta::TimingRole::setup();
  context.baseline_slack = sta::delayAsFloat(end->slack(sta));
  context.check_derate = scene->sdc()->timingDerateInstance(
      clock_path->pin(sta),
      sta::TimingDerateCellType::cell_check,
      sta::PathClkOrData::data,
      data_path->transition(sta),
      context.min_max);
  context.candidate_check_models = candidateCheckModels(
      check_arc, swap.candidates, scene, context.min_max);

  const float clock_slew = sta::delayAsFloat(
      inputSlew(resizer,
                clock_path->vertex(sta),
                check_arc->fromEdge()->asRiseFall(),
                scene,
                scene->checkClkSlewMinMax(context.min_max)));
  const float data_slew = sta::delayAsFloat(data_path->slew(sta));
  if (!prepareCheckInputs(swap, end, data_slew, clock_slew, context)
      || !prepareRelatedOutputCap(swap, check_arc, data_path, context)) {
    return false;
  }

  return std::isfinite(context.baseline_slack)
         && std::isfinite(context.check_derate)
         && std::isfinite(context.related_out_cap)
         && checkMargin(end->checkArc()->checkModel(scene, context.min_max),
                        context,
                        data_slew,
                        clock_slew,
                        context.baseline_check_margin);
}

class SetupHoldCheckCollector : public sta::PathEndVisitor
{
 public:
  SetupHoldCheckCollector(const FlipFlopSwap& swap,
                          std::vector<PreparedSetupHoldCheck>& checks,
                          std::string_view& failure)
      : swap_(swap), checks_(checks), failure_(failure)
  {
  }

  // Whether the setup checks of the pin visited next give the gain.
  void setGainCheck(const bool gain_check) { gain_check_ = gain_check; }

  sta::PathEndVisitor* copy() const override
  {
    return new SetupHoldCheckCollector(*this);
  }

  void visit(sta::PathEnd* end) override
  {
    // A set_max_delay end on a register input keeps the register's check
    // margin and the capture clock's arrival in its required time, so it is
    // scored like the check itself.
    const bool path_delay_check
        = end->isPathDelay() && end->checkArc() != nullptr;
    if (!failure_.empty() || !(end->isCheck() || path_delay_check)) {
      return;
    }

    const sta::TimingRole* role = end->checkArc()->role();
    if (role != sta::TimingRole::setup() && role != sta::TimingRole::hold()) {
      return;
    }

    // An exception that ignores clock latency keeps the check margin but
    // drops the capture clock arrival from the required time, and the launch
    // clock arrival of a path the cell launches into itself, which the
    // estimate cannot separate from its clock-to-output change.
    PreparedSetupHoldCheck check;
    check.ignore_clock_latency
        = end->ignoreClkLatency(swap_.resizer.staState());
    if (!prepareSetupHoldCheck(swap_, end, check)
        || (check.ignore_clock_latency && check.own_launch_clock)) {
      // A check whose data path this estimator cannot model (an unusual
      // timing model, or a driver whose arc it cannot prepare) would make
      // every candidate of the register unscorable.  Skip it when its slack
      // covers any margin a VT or size change could move.
      const float slack
          = sta::delayAsFloat(end->slack(swap_.resizer.staState()));
      if (std::isfinite(slack) && slack >= kUnscoredCheckSlackGuard) {
        RepairSetupProfiler::event("sequential_unscored_check_skipped");
        return;
      }
      failure_ = "sequential_missing_check_context";
      return;
    }

    check.gain_check = gain_check_ && check.setup;
    checks_.push_back(std::move(check));
  }

 private:
  const FlipFlopSwap swap_;
  std::vector<PreparedSetupHoldCheck>& checks_;
  std::string_view& failure_;
  bool gain_check_{false};
};

// The current cell and its size and VT alternatives of the same kind, the
// candidates a swap may choose.  A launch-cell candidate must drive output as
// a register, as the current cell does; a capture-cell or bank candidate is
// scored through its checks and launches instead.
sta::LibertyCellSeq candidateCells(Resizer& resizer,
                                   sta::LibertyCell* cell,
                                   const FlipFlopKind kind,
                                   const sta::LibertyPort* output)
{
  const auto same_kind = [kind, output](const sta::LibertyCell* candidate) {
    if (kind != FlipFlopKind::kLaunchCell) {
      return SequentialTimingEstimator::isFlipFlop(candidate);
    }
    return isRegisterOutput(candidate,
                            candidate->findLibertyPort(output->name()));
  };
  std::set<sta::LibertyCell*> candidates{cell};
  for (sta::LibertyCell* candidate : resizer.getSwappableCells(cell)) {
    if (same_kind(candidate)) {
      candidates.insert(candidate);
    }
  }

  for (sta::LibertyCell* candidate : resizer.getVTEquivCells(cell)) {
    if (same_kind(candidate)) {
      candidates.insert(candidate);
    }
  }

  return {candidates.begin(), candidates.end()};
}

// The setup checks of every constrained input of swap's cell; those of
// gain_pin, when given, are the target's.  Return the constrained pins.
std::vector<const sta::Pin*> prepareChecks(
    const FlipFlopSwap& swap,
    const sta::Pin* gain_pin,
    std::vector<PreparedSetupHoldCheck>& checks,
    std::string_view& failure)
{
  Resizer& resizer = swap.resizer;
  const sta::LibertyCell* cell = resizer.network()->libertyCell(swap.inst);
  // Liberty roles identify constrained inputs, including scan-data inputs.
  std::set<const sta::LibertyPort*> data_ports;
  for (const sta::TimingArcSet* set : cell->timingArcSets()) {
    if (set->role() == sta::TimingRole::setup()
        || set->role() == sta::TimingRole::hold()) {
      data_ports.insert(set->to());
    }
  }

  SetupHoldCheckCollector visitor(swap, checks, failure);

  std::vector<const sta::Pin*> pins;
  sta::VisitPathEnds visit_ends(resizer.staState());
  const sta::SceneSet scenes = sta::Scene::sceneSet(resizer.sta()->scenes());
  for (const sta::LibertyPort* port : data_ports) {
    const sta::Pin* pin = resizer.network()->findPin(swap.inst, port->name());
    sta::Vertex* vertex
        = pin == nullptr ? nullptr : resizer.graph()->pinLoadVertex(pin);
    if (vertex == nullptr) {
      failure = "sequential_missing_data_pin";
      break;
    }

    pins.push_back(pin);
    visitor.setGainCheck(pin == gain_pin);
    visit_ends.visitPathEnds(
        vertex, scenes, sta::MinMaxAll::max(), false, &visitor);
    if (!failure.empty()) {
      break;
    }
  }

  if (data_ports.empty() && failure.empty()) {
    failure = "sequential_missing_check_context";
  }

  return pins;
}

// The arrival and slew change at the pin of context when its driver's table
// gives delay and model_slew: the measured wire contribution stays, only the
// driver table delta moves.
bool driverTableDelta(const PreparedPinTiming& context,
                      const float delay,
                      const float model_slew,
                      double& arrival_delta,
                      float& slew)
{
  const DelayStageState& driver = context.driver_stage;
  arrival_delta = (static_cast<double>(delay) - driver.current_model_delay)
                  * context.delay_derate;
  slew = std::max(0.0f, context.slew + model_slew - driver.current_model_slew);
  return std::isfinite(arrival_delta) && std::isfinite(slew);
}

bool estimateInputTimingForCap(const PreparedPinTiming& context,
                               float candidate_connected_input_cap,
                               double& arrival_delta,
                               float& slew)
{
  arrival_delta = 0.0;
  slew = context.slew;
  if (context.driver == PinDriver::kIdealClock) {
    return true;
  }

  if (!std::isfinite(candidate_connected_input_cap)) {
    return false;
  }

  const float delta_cap
      = candidate_connected_input_cap - context.current_connected_input_cap;
  if (delta_cap == 0.0f) {
    return true;
  }

  switch (context.driver) {
    case PinDriver::kTopLevelPort:
      arrival_delta = context.port_drive_resistance * delta_cap;
      return true;
    case PinDriver::kGate:
      break;
    case PinDriver::kUnmodeled:
    case PinDriver::kIdealClock:
    case PinDriver::kOwnClkToQ:
      // An unmodeled driver holds only for an unchanged load, and the
      // flip-flop's own launch is replayed by estimateOwnClkToQ().
      return false;
  }

  const DelayStageState& driver = context.driver_stage;
  const float load_cap = driver.load_cap + delta_cap;
  float delay = 0.0f;
  float model_slew = 0.0f;
  if (!std::isfinite(load_cap) || load_cap < 0.0f
      || !tableDelay(context.driver_gate_models.front(),
                     pvtValue(context.driver_pvt),
                     driver.input_slew,
                     load_cap,
                     delay,
                     model_slew)) {
    return false;
  }

  for (size_t index = 0; index < driver.output_slew_merge_arcs.size();
       ++index) {
    const OutputSlewMergeArc& arc = driver.output_slew_merge_arcs[index];
    float merge_delay = 0.0f;
    float merge_slew = 0.0f;
    if (!tableDelay(context.driver_gate_models[index + 1],
                    pvtValue(context.driver_pvt),
                    arc.input_slew,
                    load_cap,
                    merge_delay,
                    merge_slew)) {
      return false;
    }

    if (context.min_max->compare(merge_slew, model_slew)) {
      model_slew = merge_slew;
    }
  }

  // Preserve the measured wire contribution; only the driver table delta moves.
  return driverTableDelta(context, delay, model_slew, arrival_delta, slew);
}

// The timing of a kOwnClkToQ pin when the candidate launches it: the
// candidate's clock-to-output delay at the changed load, after the moved
// clock.
bool estimateOwnClkToQ(const PreparedPinTiming& context,
                       const size_t index,
                       const double clock_delta,
                       const float clock_slew_delta,
                       double& arrival_delta,
                       float& slew)
{
  const DelayStageState& driver = context.driver_stage;
  const float load_cap = driver.load_cap
                         + context.candidate_connected_input_caps[index]
                         - context.current_connected_input_cap;
  float delay = 0.0f;
  float model_slew = 0.0f;
  if (!std::isfinite(load_cap) || load_cap < 0.0f
      || !tableDelay(context.candidate_clk_to_q_models[index],
                     pvtValue(context.driver_pvt),
                     std::max(0.0f, driver.input_slew + clock_slew_delta),
                     load_cap,
                     delay,
                     model_slew)) {
    return false;
  }

  if (!driverTableDelta(context, delay, model_slew, arrival_delta, slew)) {
    return false;
  }
  arrival_delta += clock_delta;
  return std::isfinite(arrival_delta);
}

// The arrival and slew change at clk_to_q when candidate index replaces the
// cell: the launch clock's change first, then the clock-to-output arc
// replayed at that clock.  False when unscorable.
bool estimateOwnLaunch(const PreparedPinTiming& launch_clock,
                       const PreparedPinTiming& clk_to_q,
                       size_t index,
                       double& arrival_delta,
                       float& slew)
{
  double clock_delta;
  float clock_slew;
  return estimateInputTimingForCap(
             launch_clock,
             launch_clock.candidate_connected_input_caps[index],
             clock_delta,
             clock_slew)
         && estimateOwnClkToQ(clk_to_q,
                              index,
                              clock_delta,
                              clock_slew - launch_clock.slew,
                              arrival_delta,
                              slew);
}

// The slack change of check when candidate index replaces the cell; null when
// unscorable.
std::optional<double> checkSlackDelta(const PreparedSetupHoldCheck& check,
                                      const size_t index)
{
  double clock_delta = 0.0;
  double data_delta = 0.0;
  float data_slew = 0.0f;
  float clock_slew = 0.0f;
  float candidate_check_margin = 0.0f;
  if (!estimateInputTimingForCap(
          check.clock,
          check.clock.candidate_connected_input_caps[index],
          clock_delta,
          clock_slew)) {
    return std::nullopt;
  }
  if (check.own_launch_clock) {
    if (!estimateOwnLaunch(*check.own_launch_clock,
                           check.data,
                           index,
                           data_delta,
                           data_slew)) {
      return std::nullopt;
    }
  } else if (!estimateInputTimingForCap(
                 check.data,
                 check.data.candidate_connected_input_caps[index],
                 data_delta,
                 data_slew)) {
    return std::nullopt;
  }

  if (check.clock_check_slew_input) {
    double unused_arrival_delta = 0.0;
    const PreparedPinTiming& clock_check_slew_input
        = *check.clock_check_slew_input;
    if (!estimateInputTimingForCap(
            clock_check_slew_input,
            clock_check_slew_input.candidate_connected_input_caps[index],
            unused_arrival_delta,
            clock_slew)) {
      return std::nullopt;
    }
  }

  if (!checkMargin(check.candidate_check_models[index],
                   check,
                   data_slew,
                   clock_slew,
                   candidate_check_margin)) {
    return std::nullopt;
  }

  const double margin_delta = (static_cast<double>(candidate_check_margin)
                               - check.baseline_check_margin)
                              * check.check_derate;
  // Setup = clock - data - setup; hold = data - clock - hold.
  // Signed Liberty constraints (including negative hold) keep the same signs.
  if (check.ignore_clock_latency) {
    clock_delta = 0.0;
  }
  return (check.setup ? clock_delta - data_delta : data_delta - clock_delta)
         - margin_delta;
}

// The worst of a set of slacks before and after a swap.
struct WorstSlack
{
  double before{std::numeric_limits<double>::infinity()};
  double after{std::numeric_limits<double>::infinity()};

  void add(const double slack_before, const double slack_after)
  {
    before = std::min(before, slack_before);
    after = std::min(after, slack_after);
  }
};

// The change of the summed slack below margin of a set of points, an
// estimate of the TNS change a swap brings to them.  A point that feeds
// several failing endpoints counts once.
struct NegativeSlackGain
{
  double margin{0.0};
  double gain{0.0};

  void add(const double slack_before, const double slack_after)
  {
    gain += std::min(slack_after - margin, 0.0)
            - std::min(slack_before - margin, 0.0);
  }
};

// The verdict for a candidate without a model of one of the prepared arcs.
SequentialTimingEstimator::Result missingCandidateModel()
{
  return {
      .reason = "sequential_missing_candidate_model",
  };
}

// One timed setup path an output of the flip-flop launches.
struct PreparedLaunch
{
  // The setup slack of the path at prepare time.
  double baseline_slack{0.0};
  // The output that launches the path.
  const sta::Pin* output_pin{nullptr};
  // The bank's clock input that launches the path.
  PreparedPinTiming launch_clock;
  // The bit's output, whose clock-to-output arc each candidate replays;
  // kUnmodeled for a path segmented at the output.
  PreparedPinTiming clk_to_q;
};

// A direct Q-to-D path of the flip-flop is already scored at D, including the
// change in its required time. In that case observe only the external loads
// of Q; otherwise one traversal at Q covers its entire fanout.
std::vector<sta::Vertex*> launchVertices(
    sta::Vertex* driver,
    sta::Graph* graph,
    const std::vector<const sta::Pin*>& data_pins)
{
  bool feeds_bank = false;
  std::vector<sta::Vertex*> external;
  sta::VertexOutEdgeIterator edges(driver, graph);
  while (edges.hasNext()) {
    sta::Edge* edge = edges.next();
    if (edge->isWire()) {
      sta::Vertex* load = edge->to(graph);
      if (std::ranges::find(data_pins, load->pin()) != data_pins.end()) {
        feeds_bank = true;
      } else {
        external.push_back(load);
      }
    }
  }
  if (feeds_bank) {
    return external;
  }
  return {driver};
}

// The outputs of inst with a driver vertex: those whose launched paths and
// output limits a flip-flop swap is scored on.
std::vector<const sta::Pin*> timedOutputPins(Resizer& resizer,
                                             const sta::Instance* inst)
{
  std::vector<const sta::Pin*> output_pins;
  sta::Network* network = resizer.network();
  std::unique_ptr<sta::InstancePinIterator> iter(network->pinIterator(inst));
  while (iter->hasNext()) {
    const sta::Pin* pin = iter->next();
    if (network->isDriver(pin)
        && resizer.graph()->pinDrvrVertex(pin) != nullptr) {
      output_pins.push_back(pin);
    }
  }
  return output_pins;
}

// Capture each timed Q/QN setup path from output_pins with its own launch
// clock, edge and scene.
bool prepareLaunches(const FlipFlopSwap& swap,
                     const std::vector<const sta::Pin*>& data_pins,
                     const std::vector<const sta::Pin*>& output_pins,
                     std::vector<PreparedLaunch>& launches)
{
  Resizer& resizer = swap.resizer;
  // A launched path's slack needs its required time, which STA finds lazily.
  resizer.sta()->findRequireds();
  const sta::StaState* sta = resizer.staState();
  for (const sta::Pin* pin : output_pins) {
    sta::Vertex* driver = resizer.graph()->pinDrvrVertex(pin);
    for (sta::Vertex* vertex :
         launchVertices(driver, resizer.graph(), data_pins)) {
      sta::VertexPathIterator paths(vertex, sta);
      while (paths.hasNext()) {
        const sta::Path* path = paths.next();
        if (path->minMax(sta) != sta::MinMax::max()
            || sta::delayInf(path->required(), sta)) {
          continue;
        }
        PreparedLaunch launch;
        launch.baseline_slack = sta::delayAsFloat(path->slack(sta));
        launch.output_pin = pin;
        const sta::Path* output = driver == vertex ? path : path->prevPath();
        if (output == nullptr || output->pin(sta) != pin) {
          continue;
        }
        // A path segmented at Q has no cell arc contributing to its arrival.
        if (output->prevPath() == nullptr) {
          launches.push_back(std::move(launch));
          continue;
        }
        launch.clk_to_q.min_max = output->minMax(sta);
        launch.clk_to_q.candidate_connected_input_caps.resize(
            swap.candidates.size());
        const sta::Path* clock = output->prevPath();
        if (!prepareOwnClkToQ(swap, output, launch.clk_to_q)
            || !prepareInputCaps(swap, output, launch.clk_to_q)
            || !prepareLaunchClock(
                swap, clock, launch.clk_to_q, launch.launch_clock)) {
          return false;
        }
        launches.push_back(std::move(launch));
      }
    }
  }
  return true;
}

// The other loads of a swapped cell's input nets, and the scene cell of
// each candidate whose input capacitances slow their drivers.
struct InputNetLoads
{
  std::vector<FaninSideNet> side_nets;
  std::vector<const sta::LibertyCell*> candidate_scene_cells;
};

// The arrival change of launch when candidate index replaces the cell; zero
// for a path segmented at the output.  False when unscorable.
bool launchArrivalDelta(const PreparedLaunch& launch,
                        const size_t index,
                        double& arrival_delta)
{
  arrival_delta = 0.0;
  float clk_to_q_slew = 0.0f;
  return launch.clk_to_q.driver != PinDriver::kOwnClkToQ
         || estimateOwnLaunch(launch.launch_clock,
                              launch.clk_to_q,
                              index,
                              arrival_delta,
                              clk_to_q_slew);
}

// Check the other loads of the input nets for the input capacitances of
// candidate index: none of their slacks may fall below the side slack floor of
// rules for the swap's gain.  False when the candidate has no cell in the
// scene, which leaves it unscorable.
bool checkInputNetLoads(const InputNetLoads& input_nets,
                        const SideSlackRules& rules,
                        const size_t index,
                        SequentialTimingEstimator::Result& result)
{
  if (input_nets.side_nets.empty()) {
    return true;
  }

  const sta::LibertyCell* candidate_scene_cell
      = input_nets.candidate_scene_cells[index];
  if (candidate_scene_cell == nullptr) {
    return false;
  }
  const TimingEstimator::FaninSideLoss side = TimingEstimator::faninSideLoss(
      input_nets.side_nets, candidate_scene_cell, 0.0f, 0.0f, true);
  if (side.worst_slack_after < rules.sideSlackFloor(result.gain)) {
    result.legal = false;
    result.reason = failReasonName(FailReason::kSideSlackFloorViolation);
  }
  return true;
}

// The other loads of the swapped cell's input nets that fanin_side_loads
// selects, priced by the candidates' cells in scene.
InputNetLoads prepareInputNetLoads(const FlipFlopSwap& swap,
                                   const sta::Scene* scene,
                                   const FaninSideLoadOptions& fanin_side_loads)
{
  const sta::MinMax* max = swap.resizer.maxAnalysisMode();
  InputNetLoads input_nets;
  input_nets.side_nets = TimingEstimator::collectFaninSideNets(
      swap.resizer, swap.inst, max, fanin_side_loads);
  for (sta::LibertyCell* candidate : swap.candidates) {
    input_nets.candidate_scene_cells.push_back(
        candidate->sceneCell(scene, max));
  }
  return input_nets;
}

// A value of an output for each of its edges, by RiseFall::index(): its load
// capacitance (pin capacitances may differ for rise and fall), slew or slew
// limit.
using EdgeValues = std::array<float, sta::RiseFall::index_count>;

// The max-capacitance slack, and the max-slew slack of each edge, of port
// driving loads at pin in scene; infinite for a limit that does not bind.
struct OutputLimitSlacks
{
  float cap{std::numeric_limits<float>::infinity()};
  EdgeValues slew{
      std::numeric_limits<float>::infinity(),
      std::numeric_limits<float>::infinity(),
  };

  // Whether a candidate with these slacks makes a limit fail, or fail by more
  // than current does.  A limit that does not bind on the current cell has
  // infinite slack, so the candidate may not make it fail at all.
  bool worsens(const OutputLimitSlacks& current) const
  {
    const auto worse
        = [](const float candidate_slack, const float current_slack) {
            return candidate_slack < 0.0f && candidate_slack < current_slack;
          };
    return worse(cap, current.cap)
           || worse(slew[sta::RiseFall::riseIndex()],
                    current.slew[sta::RiseFall::riseIndex()])
           || worse(slew[sta::RiseFall::fallIndex()],
                    current.slew[sta::RiseFall::fallIndex()]);
  }
};

// The max-slew limit of each edge of pin, an output driven by port: the
// port's or the design's, or the clock-scoped limit of pin for that edge when
// tighter, as STA checks each edge; INF for an edge without a limit.
EdgeValues edgeSlewLimits(Resizer& resizer,
                          const sta::Pin* pin,
                          const sta::LibertyPort* port,
                          const sta::Scene* scene)
{
  float port_slew_limit = 0.0f;
  bool port_slew_limit_exists = false;
  resizer.sta()->findSlewLimit(
      port, scene, sta::MinMax::max(), port_slew_limit, port_slew_limit_exists);
  EdgeValues slew_limits{};
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    float limit = resizer.clockSlewLimit(pin, scene, rf);
    if (port_slew_limit_exists) {
      limit = std::min(limit, port_slew_limit);
    }
    slew_limits[rf->index()] = limit;
  }
  return slew_limits;
}

// The worst slew of each output edge of port at pin over the arcs into port;
// -infinity for an edge no arc drives.  Each arc drives the load of its output
// edge and starts from the slew at the cell's pin of its own related port, so
// a second clock input of a bank times the outputs it launches.
EdgeValues worstEdgeSlews(const FlipFlopSwap& swap,
                          const sta::Pin* pin,
                          const sta::LibertyPort* port,
                          const EdgeValues& loads,
                          const sta::Scene* scene)
{
  Resizer& resizer = swap.resizer;
  sta::Network* network = resizer.network();
  const sta::MinMax* max = sta::MinMax::max();
  EdgeValues slews{
      -std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity(),
  };
  sta::ArcDelayCalc* arc_delay_calc = resizer.staState()->arcDelayCalc();
  for (const sta::TimingArcSet* arc_set :
       port->libertyCell()->timingArcSetsTo(port)) {
    // STA times neither check arcs nor, unless enabled, preset/clear arcs.
    const sta::TimingRole* role = arc_set->role();
    const sta::Pin* from_pin
        = role->isTimingCheck()
                  || (role == sta::TimingRole::regSetClr()
                      && !resizer.sta()->presetClrArcsEnabled())
              ? nullptr
              : network->findPin(swap.inst, arc_set->from()->name());
    if (from_pin == nullptr) {
      continue;
    }
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      const sta::Slew in_slew
          = inputSlew(resizer,
                      resizer.graph()->pinLoadVertex(from_pin),
                      arc->fromEdge()->asRiseFall(),
                      scene,
                      max);
      const int out_index = arc->toEdge()->asRiseFall()->index();
      sta::LoadPinIndexMap load_pin_index_map(network);
      // The output pin gives the arc the instance's PVT.
      sta::ArcDcalcResult result = arc_delay_calc->gateDelay(pin,
                                                             arc,
                                                             in_slew,
                                                             loads[out_index],
                                                             nullptr,
                                                             load_pin_index_map,
                                                             scene,
                                                             max);
      float& slew = slews[out_index];
      slew = std::max(slew, sta::delayAsFloat(result.drvrSlew()));
    }
  }
  return slews;
}

// The output limit slacks of port, an output of swap's cell or of a
// candidate, at pin.  The max capacitance holds the larger edge load, as STA
// checks each edge against it, and the max slew of each edge holds the worst
// slew over the arcs into port.
OutputLimitSlacks outputLimitSlacks(const FlipFlopSwap& swap,
                                    const sta::Pin* pin,
                                    const sta::LibertyPort* port,
                                    const EdgeValues& loads,
                                    const sta::Scene* scene)
{
  OutputLimitSlacks slacks;
  const float cap_limit = swap.resizer.outputMaxCap(port, scene);
  if (cap_limit > 0.0f) {
    slacks.cap = cap_limit - std::max(loads[0], loads[1]);
  }

  const EdgeValues slew_limits = edgeSlewLimits(swap.resizer, pin, port, scene);
  if (std::ranges::none_of(
          slew_limits, [](const float limit) { return limit < sta::INF; })) {
    return slacks;
  }
  const EdgeValues slews = worstEdgeSlews(swap, pin, port, loads, scene);
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const int index = rf->index();
    if (slew_limits[index] < sta::INF && std::isfinite(slews[index])) {
      slacks.slew[index] = slew_limits[index] - slews[index];
    }
  }
  return slacks;
}

// The pin capacitance candidate adds to the net of output for each edge,
// through the pins of swap's cell connected to output, also across
// hierarchy: the output itself and any input on the net, since a flip-flop
// may load its own output.  As STA does, it scales pin capacitances to the
// scene and the instance's PVT and counts an unspecified one as zero.  Main
// thread only.
EdgeValues ownLoadDelta(const FlipFlopSwap& swap,
                        const sta::Pin* output,
                        sta::LibertyCell* candidate,
                        const sta::Scene* scene)
{
  Resizer& resizer = swap.resizer;
  sta::Network* network = resizer.network();
  const sta::MinMax* max = sta::MinMax::max();
  const sta::Pvt* pvt = resizer.sta()->pvt(swap.inst, max, scene->sdc());
  sta::LibertyCell* current = network->libertyCell(swap.inst);
  EdgeValues delta{};
  std::unique_ptr<sta::PinConnectedPinIterator> pins(
      network->connectedPinIterator(output));
  while (pins->hasNext()) {
    const sta::Pin* pin = pins->next();
    const sta::LibertyPort* port = network->libertyPort(pin);
    if (network->instance(pin) != swap.inst || port == nullptr) {
      continue;
    }
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      const float before
          = pinCapacitance(current, port->name(), scene, rf, max, pvt);
      const float after
          = pinCapacitance(candidate, port->name(), scene, rf, max, pvt);
      delta[rf->index()] += (std::isfinite(after) ? after : 0.0f)
                            - (std::isfinite(before) ? before : 0.0f);
    }
  }
  return delta;
}

// For each candidate of swap, whether it keeps the max-capacitance and
// max-slew limits of the cell's connected outputs in every scene, at no load
// too: it may not make
// a limit fail, or fail by more than the current cell does.  A larger bank can
// carry a weaker or lower-limit output.  A candidate without the output in a
// scene does not keep them.
std::vector<bool> keepsOutputLimits(
    const FlipFlopSwap& swap,
    const std::vector<const sta::Pin*>& output_pins,
    sta::LibertyCell* baseline_cell = nullptr)
{
  Resizer& resizer = swap.resizer;
  sta::Network* network = resizer.network();
  const sta::StaState* sta = resizer.staState();
  const sta::MinMax* max = sta::MinMax::max();
  std::vector<bool> keeps(swap.candidates.size(), true);
  for (const sta::Scene* scene : resizer.sta()->scenes()) {
    for (const sta::Pin* pin : output_pins) {
      const sta::LibertyPort* port = network->libertyPort(pin);
      EdgeValues loads{};
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        loads[rf->index()]
            = sta->graphDelayCalc()->loadCap(pin, rf, scene, max);
      }
      if (port == nullptr || network->net(pin) == nullptr) {
        continue;
      }
      const sta::LibertyPort* current_port
          = baseline_cell != nullptr
                ? baseline_cell->findLibertyPort(port->name())
                : port;
      if (current_port == nullptr
          || current_port->scenePort(scene, max) == nullptr) {
        continue;
      }
      EdgeValues current_loads = loads;
      if (baseline_cell != nullptr) {
        const EdgeValues delta = ownLoadDelta(swap, pin, baseline_cell, scene);
        for (size_t edge = 0; edge < current_loads.size(); ++edge) {
          current_loads[edge] += delta[edge];
        }
      }
      const OutputLimitSlacks current
          = outputLimitSlacks(swap, pin, current_port, current_loads, scene);
      for (size_t i = 0; i < swap.candidates.size(); ++i) {
        // A candidate that broke a limit at another output or scene stays out.
        if (!keeps[i]) {
          continue;
        }
        sta::LibertyCell* candidate = swap.candidates[i];
        const sta::LibertyPort* candidate_port
            = candidate->findLibertyPort(port->name());
        if (candidate_port == nullptr
            || candidate_port->scenePort(scene, max) == nullptr) {
          keeps[i] = false;
          continue;
        }
        EdgeValues candidate_loads = loads;
        if (baseline_cell == nullptr) {
          const EdgeValues delta = ownLoadDelta(swap, pin, candidate, scene);
          for (size_t edge = 0; edge < candidate_loads.size(); ++edge) {
            candidate_loads[edge] += delta[edge];
          }
        }
        const OutputLimitSlacks after = outputLimitSlacks(
            swap, pin, candidate_port, candidate_loads, scene);
        if (after.worsens(current)) {
          keeps[i] = false;
        }
      }
    }
  }
  return keeps;
}

// The kind of target's cell, whose output target_pin names, or null when the
// cell is not a register the estimator can score.  A bank is
// scored through the outputs of all its bits, whichever pin nominated it, so
// the target output needs no clk->Q arc of its own.
std::optional<FlipFlopKind> kindFor(Resizer& resizer,
                                    const Target& target,
                                    const sta::LibertyCell* cell,
                                    const sta::Pin* target_pin,
                                    const sta::LibertyPort* output)
{
  const bool bank = SequentialTimingEstimator::isRegisterBank(cell);
  if (target.canBeCaptureCell() && !bank) {
    if (!SequentialTimingEstimator::isFlipFlop(cell)) {
      return std::nullopt;
    }
    return FlipFlopKind::kCaptureCell;
  }

  const RegisterOutputReject reject_reason
      = registerOutputRejectReason(cell, output);
  const bool bank_without_clk_to_q
      = bank && reject_reason == RegisterOutputReject::kNoClkToQ;
  if (reject_reason != RegisterOutputReject::kNone && !bank_without_clk_to_q) {
    // A cell with a timing-checked input that is not classified as a
    // register is the case to look at: set_debug_level RSZ sequential 1.
    debugPrint(resizer.logger(),
               utl::RSZ,
               "sequential",
               1,
               "no sequential estimator for {} ({}): {}",
               target_pin ? resizer.network()->pathName(target_pin) : "?",
               cell ? cell->name() : "?",
               registerOutputRejectName(reject_reason));
    return std::nullopt;
  }
  return bank ? FlipFlopKind::kBank : FlipFlopKind::kLaunchCell;
}

}  // namespace

bool SequentialTimingEstimator::isFlipFlop(const sta::LibertyCell* cell)
{
  // Only an ff or ff_bank group or a statetable stores a bit; a macro with
  // clocked outputs has neither.
  if (cell == nullptr
      || (cell->sequentials().empty() && cell->statetable() == nullptr)) {
    return false;
  }

  // Decide from the arcs into each output bit, as registerOutputRejectReason()
  // does, not from sequentials(): a statetable register has no ff group.
  bool has_register_output = false;
  sta::LibertyCellPortBitIterator port_iter(cell);
  while (port_iter.hasNext()) {
    const sta::LibertyPort* port = port_iter.next();
    if (!port->direction()->isAnyOutput()) {
      continue;
    }
    const RegisterOutputReject reason = registerOutputRejectReason(cell, port);
    if (reason == RegisterOutputReject::kNone) {
      has_register_output = true;
    } else if (reason != RegisterOutputReject::kNoClkToQ) {
      return false;
    }
  }
  return has_register_output;
}

bool SequentialTimingEstimator::isRegisterBank(const sta::LibertyCell* cell)
{
  // OpenSTA expands an ff_bank into a Sequential for each storage bit.
  return cell != nullptr && cell->sequentials().size() > 1 && isFlipFlop(cell);
}

struct SequentialTimingEstimator::PreparedFlipFlopTiming
{
  FlipFlopKind kind{FlipFlopKind::kLaunchCell};
  sta::LibertyCellSeq candidates;
  // The setup checks of every data input; the target's carry gain_check.
  std::vector<PreparedSetupHoldCheck> checks;
  // Empty unless prepare failed, which leaves every candidate unscorable.
  std::string_view prepare_failure;
  // The side slack rules of the path-driver moves.
  SideSlackRules rules;
  // The timed setup paths the outputs launch.
  std::vector<PreparedLaunch> launches;
  // A path-driver target's output: the paths it launches are the target's.
  const sta::Pin* target_pin{nullptr};
  // The other loads of the cell's input nets.
  InputNetLoads input_nets;
  // For each candidate, whether it keeps the limits of the connected outputs.
  std::vector<bool> keeps_output_limits;
  // The pins whose slack the estimate reads, other than the target's.
  std::vector<const sta::Pin*> side_pins;

  // Prepare the setup checks of swap's cell, the paths its outputs launch and
  // the other loads of its input nets.  The setup checks of gain_pin are a
  // capture-cell target's own.
  void prepareSwap(const FlipFlopSwap& swap,
                   const sta::Pin* gain_pin,
                   const sta::Scene* scene,
                   const FaninSideLoadOptions* fanin_side_loads);
};

void SequentialTimingEstimator::PreparedFlipFlopTiming::prepareSwap(
    const FlipFlopSwap& swap,
    const sta::Pin* gain_pin,
    const sta::Scene* scene,
    const FaninSideLoadOptions* fanin_side_loads)
{
  const std::vector<const sta::Pin*> constrained_pins
      = prepareChecks(swap, gain_pin, checks, prepare_failure);

  // A capture-cell target is scored at its endpoint, so the endpoint needs a
  // check.
  if (gain_pin != nullptr && prepare_failure.empty()
      && std::ranges::none_of(checks, &PreparedSetupHoldCheck::gain_check)) {
    prepare_failure = "sequential_missing_endpoint_check";
  }
  if (!prepare_failure.empty()) {
    return;
  }

  // The estimate also reads every setup path the outputs launch: every
  // constrained pin but the gain pin, then every output.
  const std::vector<const sta::Pin*> output_pins
      = timedOutputPins(swap.resizer, swap.inst);
  if (!prepareLaunches(swap, constrained_pins, output_pins, launches)) {
    prepare_failure = "sequential_missing_output_context";
  }
  // The target's own pins carry the gain; the others are side pins.
  std::ranges::copy_if(
      constrained_pins,
      std::back_inserter(side_pins),
      [gain_pin](const sta::Pin* pin) { return pin != gain_pin; });
  std::ranges::copy_if(
      output_pins, std::back_inserter(side_pins), [this](const sta::Pin* pin) {
        return pin != target_pin;
      });
  keeps_output_limits = keepsOutputLimits(swap, output_pins);

  // A candidate's input capacitances slow the drivers of its input nets for
  // every other load, as for a path-driver cell swap.  Those loads may fall
  // to the side slack floor, so they are side pins too.
  if (prepare_failure.empty() && fanin_side_loads != nullptr
      && scene != nullptr) {
    input_nets = prepareInputNetLoads(swap, scene, *fanin_side_loads);
    for (const FaninSideNet& side_net : input_nets.side_nets) {
      for (const SideLoad& load : side_net.loads) {
        if (!load.on_target) {
          side_pins.push_back(load.pin);
        }
      }
    }
  }
}

SequentialTimingEstimator::SequentialTimingEstimator(
    std::shared_ptr<const PreparedFlipFlopTiming> prepared_timing)
    : prepared_timing_(std::move(prepared_timing))
{
}

std::shared_ptr<const SequentialTimingEstimator>
SequentialTimingEstimator::prepare(Resizer& resizer,
                                   const Target& target,
                                   const SideSlackRules& rules,
                                   const FaninSideLoadOptions* fanin_side_loads,
                                   const ClockSourceInstances* clock_sources)
{
  sta::Instance* inst = target.inst(resizer);
  sta::LibertyCell* cell
      = inst != nullptr ? resizer.network()->libertyCell(inst) : nullptr;
  const sta::Pin* target_pin = target.resolvedPin(resizer);
  const sta::LibertyPort* output
      = target_pin != nullptr ? resizer.network()->libertyPort(target_pin)
                              : nullptr;
  const std::optional<FlipFlopKind> kind
      = kindFor(resizer, target, cell, target_pin, output);
  if (!kind) {
    return nullptr;
  }

  const ProfileScope profile("prepare_sequential");
  std::shared_ptr<PreparedFlipFlopTiming> prepared_timing
      = std::make_shared<PreparedFlipFlopTiming>();
  prepared_timing->kind = *kind;
  prepared_timing->rules = rules;
  // A capture-cell target owns the setup checks of its endpoint, a path-driver
  // target the paths its output launches.
  const bool capture_target = target.canBeCaptureCell();
  if (!capture_target) {
    prepared_timing->target_pin = target_pin;
  }
  const sta::Scene* scene = target.activeScene(resizer);
  // Without a shared set, the clock sources are found for this target alone.
  std::optional<ClockSourceInstances> own_clock_sources;
  if (clock_sources == nullptr) {
    own_clock_sources.emplace(resizer.sta());
    clock_sources = &*own_clock_sources;
  }
  if (clock_sources->contains(inst)) {
    // A register that sources a clock is never swapped; other moves on its
    // outputs, which do not read this estimator, stay.
    prepared_timing->prepare_failure = "sequential_clock_source";
  } else if (*kind == FlipFlopKind::kCaptureCell && scene == nullptr) {
    prepared_timing->prepare_failure = "sequential_unsupported_target_context";
  } else {
    // POCV/LVF runs are scored on mean delays and nominal check margins, like
    // the rest of the estimator; post-ECO STA has the final word.
    prepared_timing->candidates = candidateCells(resizer, cell, *kind, output);
    const FlipFlopSwap swap{
        .resizer = resizer,
        .inst = inst,
        .candidates = prepared_timing->candidates,
    };
    prepared_timing->prepareSwap(swap,
                                 capture_target ? target.endpoint_pin : nullptr,
                                 scene,
                                 fanin_side_loads);
  }

  debugPrint(resizer.logger(),
             utl::RSZ,
             "sequential",
             1,
             "sequential estimator for {}: {} checks, {} candidates{}{}",
             resizer.network()->pathName(target_pin),
             prepared_timing->checks.size(),
             prepared_timing->candidates.size(),
             prepared_timing->prepare_failure.empty() ? "" : ", ",
             prepared_timing->prepare_failure);
  RepairSetupProfiler::event("sequential_active_checks",
                             prepared_timing->checks.size());
  RepairSetupProfiler::event("sequential_candidate_cells_prepared",
                             prepared_timing->candidates.size());
  return std::shared_ptr<const SequentialTimingEstimator>(
      new SequentialTimingEstimator(std::move(prepared_timing)));
}

FlipFlopKind SequentialTimingEstimator::kind() const
{
  return prepared_timing_->kind;
}

SequentialTimingEstimator::Result SequentialTimingEstimator::estimate(
    const sta::LibertyCell* candidate_cell) const
{
  return estimateImpl(candidate_cell, std::nullopt);
}

SequentialTimingEstimator::Result
SequentialTimingEstimator::estimateWithSetupFloor(
    const sta::LibertyCell* candidate_cell,
    const float setup_floor) const
{
  return estimateImpl(candidate_cell, setup_floor);
}

SequentialTimingEstimator::Result SequentialTimingEstimator::estimateImpl(
    const sta::LibertyCell* candidate_cell,
    const std::optional<float> setup_floor) const
{
  std::string_view reject;
  const std::optional<size_t> index = candidateIndex(candidate_cell, reject);
  if (!index) {
    return {.reason = reject};
  }

  // A candidate that would make an output limit fail is not a swap.
  const PreparedFlipFlopTiming& prepared = *prepared_timing_;
  if (!prepared.keeps_output_limits[*index]) {
    return {.reason = "sequential_output_limit"};
  }

  // The worst setup slack over every timing point of the cell, and over the
  // target's own points, before and after the swap.  The worst point can
  // change, so compare the two minima, not one point's gain less the losses
  // of the others.  The summed negative slack of the points measures the
  // swap when the worst point does not move.
  WorstSlack worst;
  WorstSlack target;
  NegativeSlackGain negative{.margin = prepared.rules.slack_margin};
  const auto violates_floor = [setup_floor](const double before,
                                            const double after) {
    if (!setup_floor.has_value()) {
      return false;
    }
    const double floor = std::min(static_cast<double>(*setup_floor), before);
    return after < floor - kWorstSlackTolerance;
  };
  for (const PreparedSetupHoldCheck& check : prepared.checks) {
    const std::optional<double> slack_delta = checkSlackDelta(check, *index);
    if (!slack_delta) {
      return missingCandidateModel();
    }
    const double after = check.baseline_slack + *slack_delta;
    if (violates_floor(check.baseline_slack, after)) {
      return {.reason = "sequential_setup_violation"};
    }
    worst.add(check.baseline_slack, after);
    negative.add(check.baseline_slack, after);
    if (check.gain_check) {
      target.add(check.baseline_slack, after);
    }
  }
  for (const PreparedLaunch& launch : prepared.launches) {
    double arrival_delta = 0.0;
    if (!launchArrivalDelta(launch, *index, arrival_delta)) {
      return missingCandidateModel();
    }
    const double after = launch.baseline_slack - arrival_delta;
    if (violates_floor(launch.baseline_slack, after)) {
      return {.reason = "sequential_setup_violation"};
    }
    worst.add(launch.baseline_slack, after);
    negative.add(launch.baseline_slack, after);
    if (launch.output_pin == prepared.target_pin) {
      target.add(launch.baseline_slack, after);
    }
  }

  if (setup_floor.has_value()) {
    const double worst_gain
        = std::isfinite(worst.before) && std::isfinite(worst.after)
              ? worst.after - worst.before
              : 0.0;
    const double target_gain
        = std::isfinite(target.before) && std::isfinite(target.after)
              ? target.after - target.before
              : 0.0;
    Result result{
        .legal = true,
        // Cap gain at 0 so checkInputNetLoads never relaxes side_slack_floor.
        .gain = std::min(static_cast<float>(worst_gain), 0.0f),
        .worst_gain = static_cast<float>(worst_gain),
        .target_gain = static_cast<float>(target_gain),
        .reason = "sequential_estimate_legal",
    };
    if (!checkInputNetLoads(
            prepared.input_nets, prepared.rules, *index, result)) {
      return missingCandidateModel();
    }
    return result;
  }

  // The swap is scored only when the target has a point of its own.
  if (!std::isfinite(target.before) || !std::isfinite(target.after)) {
    return {.reason = "sequential_missing_endpoint_check"};
  }
  // A swap that lowers the cell's worst setup slack scores that drop, which
  // rejects it.  Otherwise it scores the rise of the worst slack or, when
  // larger, the gain at its own target bounded by the TNS gain over all the
  // points: a swap that improves its own path while the worst point stays
  // put counts as much as that path gains, as a path move does, unless the
  // other failing points lose more.
  const double worst_gain = worst.after - worst.before;
  const double target_gain = target.after - target.before;
  const bool keeps_worst = worst_gain >= -kWorstSlackTolerance;
  Result result{
      .legal = true,
      .gain = static_cast<float>(
          keeps_worst
              ? std::max(worst_gain, std::min(target_gain, negative.gain))
              : worst_gain),
      .worst_gain = static_cast<float>(worst_gain),
      .target_gain = static_cast<float>(target_gain),
      .reason = "sequential_estimate_legal",
  };
  if (!checkInputNetLoads(
          prepared.input_nets, prepared.rules, *index, result)) {
    return missingCandidateModel();
  }
  return result;
}

bool SequentialTimingEstimator::replacementKeepsOutputLimits(
    Resizer& resizer,
    sta::Instance* inst,
    sta::LibertyCell* replacement)
{
  const std::vector<const sta::Pin*> output_pins
      = timedOutputPins(resizer, inst);
  for (const sta::Pin* pin : output_pins) {
    // A load swapped earlier in the batch drops the net's parasitics, which
    // would leave only pin capacitances in its load; estimate them again
    // first.
    resizer.estimateParasitics()->ensureWireParasitic(pin);
  }
  const sta::LibertyCellSeq candidates{replacement};
  const FlipFlopSwap swap{
      .resizer = resizer,
      .inst = inst,
      .candidates = candidates,
  };
  return keepsOutputLimits(swap, output_pins).front();
}

bool SequentialTimingEstimator::swappedCellKeepsOutputLimits(
    Resizer& resizer,
    sta::Instance* inst,
    sta::LibertyCell* before_cell)
{
  sta::LibertyCell* after_cell = resizer.network()->libertyCell(inst);
  if (before_cell == nullptr || after_cell == nullptr) {
    return true;
  }
  const std::vector<const sta::Pin*> output_pins
      = timedOutputPins(resizer, inst);
  const sta::LibertyCellSeq candidates{after_cell};
  const FlipFlopSwap swap{
      .resizer = resizer,
      .inst = inst,
      .candidates = candidates,
  };
  return keepsOutputLimits(swap, output_pins, before_cell).front();
}

std::optional<size_t> SequentialTimingEstimator::candidateIndex(
    const sta::LibertyCell* candidate_cell,
    std::string_view& reject) const
{
  // A failed prepare leaves every candidate unscorable.
  if (!prepared_timing_->prepare_failure.empty()) {
    reject = prepared_timing_->prepare_failure;
    return std::nullopt;
  }

  const sta::LibertyCellSeq& candidates = prepared_timing_->candidates;
  const sta::LibertyCellSeq::const_iterator candidate
      = std::ranges::find(candidates, candidate_cell);
  if (candidate == candidates.end()) {
    reject = "sequential_missing_candidate_cell";
    return std::nullopt;
  }
  return candidate - candidates.begin();
}

const std::vector<const sta::Pin*>& SequentialTimingEstimator::sidePins() const
{
  return prepared_timing_->side_pins;
}

}  // namespace rsz
