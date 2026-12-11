// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The delay model of the search, read from STA.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "RegisterTiming.h"
#include "RegisterUtils.h"
#include "RetimeGraph.h"
#include "RetimeSearch.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Search.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"
#include "utl/algorithms.h"

namespace ret {

namespace {

// STA has no arrival below this: its "none" is -sta::INF.
constexpr float kNoArrival = -1e29f;

bool sameFloat(const float a, const float b)
{
  return std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b);
}

// A table with a repeated index value can give a NaN delay; it counts as no
// arc.
std::optional<TableArc> dropNanDelay(const std::optional<TableArc>& arc)
{
  if (arc && std::isnan(arc->delay)) {
    return std::nullopt;
  }
  return arc;
}

// The latest arrival at `to` from `reached`, another output of the gate that
// drives it (a half adder's carry into its sum).
std::optional<float> arrivalThroughOutput(const sta::Graph* graph,
                                          sta::Vertex* reached,
                                          sta::Vertex* to,
                                          const sta::RiseFall* rf,
                                          const float at_reached,
                                          const int ap)
{
  std::optional<float> latest;
  sta::VertexOutEdgeIterator edge_iter(reached, graph);
  while (edge_iter.hasNext()) {
    const sta::Edge* edge = edge_iter.next();
    if (edge->isWire() || edge->to(graph) != to) {
      continue;
    }
    for (const sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
      if (arc->fromEdge()->asRiseFall() == rf) {
        const float at
            = at_reached + sta::delayAsFloat(graph->arcDelay(edge, arc, ap));
        latest = std::max(latest.value_or(at), at);
      }
    }
  }
  return latest;
}

std::optional<float> arrivalThroughGate(const sta::Graph* graph,
                                        sta::Vertex* from,
                                        sta::Vertex* to,
                                        const float in_rise,
                                        const float in_fall,
                                        const int ap)
{
  std::optional<float> latest;
  sta::VertexOutEdgeIterator edge_iter(from, graph);
  while (edge_iter.hasNext()) {
    const sta::Edge* edge = edge_iter.next();
    if (edge->isWire() || edge->timingArcSet()->role()->isTimingCheck()) {
      continue;
    }
    sta::Vertex* reached = edge->to(graph);
    for (const sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
      const sta::RiseFall* rf = arc->fromEdge()->asRiseFall();
      const float in = rf == sta::RiseFall::rise() ? in_rise : in_fall;
      if (rf == nullptr || in < kNoArrival) {
        continue;
      }
      const float at_reached
          = in + sta::delayAsFloat(graph->arcDelay(edge, arc, ap));
      const std::optional<float> at
          = reached == to ? at_reached
                          : arrivalThroughOutput(graph,
                                                 reached,
                                                 to,
                                                 arc->toEdge()->asRiseFall(),
                                                 at_reached,
                                                 ap);
      if (at) {
        latest = std::max(latest.value_or(*at), *at);
      }
    }
  }
  return latest;
}

// In the library of the scene.
float sceneCap(const sta::Scene* scene, const sta::LibertyPort* port)
{
  const sta::LibertyPort* scene_port
      = port->scenePort(scene, sta::MinMax::max());
  return (scene_port != nullptr ? scene_port : port)->capacitance();
}

// The register's first pin with a register clock port; nullptr without one.
const sta::Pin* regClkPin(sta::dbSta* sta, odb::dbInst* reg)
{
  sta::dbNetwork* network = sta->getDbNetwork();
  for (odb::dbITerm* iterm : reg->getITerms()) {
    const sta::Pin* pin = network->dbToSta(iterm);
    const sta::LibertyPort* port = network->libertyPort(pin);
    if (port != nullptr && port->isRegClk()) {
      return pin;
    }
  }
  return nullptr;
}

}  // namespace

void RetimeSearch::graphUpdated(const std::vector<int>& sources)
{
  changed_sources_.insert(
      changed_sources_.end(), sources.begin(), sources.end());
}

void RetimeSearch::discardTrialModel()
{
  gate_arcs_.clear();
  changed_sources_.clear();
  edges_built_ = false;
}

bool RetimeSearch::FaninEdge::operator==(const FaninEdge& other) const
{
  return source == other.source && edge == other.edge && weight == other.weight
         && sink == other.sink && sameFloat(wire, other.wire)
         && sameFloat(arc_comb, other.arc_comb)
         && sameFloat(arc_reg, other.arc_reg) && sameFloat(launch, other.launch)
         && sameFloat(driver_shift, other.driver_shift)
         && sameFloat(cross_extra, other.cross_extra);
}

bool RetimeSearch::sameModel(const RetimeSearch& other) const
{
  const auto same
      = [](const std::vector<double>& a, const std::vector<double>& b) {
          return std::ranges::equal(a, b, [](const double x, const double y) {
            return std::bit_cast<uint64_t>(x) == std::bit_cast<uint64_t>(y);
          });
        };
  return fanin_ == other.fanin_ && fanout_ == other.fanout_
         && latest_output_ == other.latest_output_
         && launch_cell_ == other.launch_cell_
         && same(pinned_floor_, other.pinned_floor_)
         && same(new_launch_, other.new_launch_)
         && same(new_setup_, other.new_setup_)
         && same(orig_end_shift_, other.orig_end_shift_)
         && same(fixed_end_shift_, other.fixed_end_shift_);
}

void RetimeSearch::buildModel(const bool full_read)
{
  sta_->updateTiming(/*full=*/false);
  if (scenes_.empty() || scenes_.front() != sta_->cmdScene()) {
    gate_arcs_.clear();
    scenes_ = {sta_->cmdScene()};
  }
  full_read_ = full_read;
  drivers_.clear();
  timing_pins_.clear();
  endpoint_slacks_.clear();
  dcalc_ap_ = scenes_.front()->dcalcAnalysisPtIndex(sta::MinMax::max());

  resolveFlopDCap();
  if (edges_built_) {
    updateEdges();
  } else {
    buildEdges();
    edges_built_ = true;
  }
  changed_sources_.clear();
  updateEdgeTiming();
  computePinnedFloors();
  computeLatestOutputs();
  computeGateArcs();
  computeCrossExtra();
  computeLaunch();
  computeDriverShifts();
  computeEndpoints();
}

void RetimeSearch::resolveFlopDCap()
{
  const sta::dbNetwork* network = sta_->getDbNetwork();
  const sta::LibertyPort* d
      = network->libertyPort(network->dbToSta(flop_d_mterm_));
  flop_d_cap_ = d != nullptr ? sceneCap(scenes_.front(), d) : 0.0f;
  if (flop_d_cap_ <= 0.0f) {
    logger_->warn(
        utl::RET,
        17,
        "No register D-pin capacitance found; using combinational arcs.");
  }
}

void RetimeSearch::buildEdges()
{
  const int n = graph_->size();
  fanin_.assign(n, {});
  fanout_.assign(n, {});
  for (int u = 0; u < n; ++u) {
    const std::vector<Edge>& edges = graph_->adj()[u];
    fanout_[u].resize(edges.size());
    const int edge_count = static_cast<int>(edges.size());
    for (int k = 0; k < edge_count; ++k) {
      linkEdge(u, k);
    }
  }
}

void RetimeSearch::updateEdges()
{
  fanout_.resize(graph_->size());
  fanin_.resize(graph_->size());
  utl::sort_and_unique(changed_sources_);
  std::vector<int> targets;
  for (const int source : changed_sources_) {
    for (const EdgeRef& old : fanout_[source]) {
      targets.push_back(old.gate);
    }
    const std::vector<Edge>& edges = graph_->adj()[source];
    for (const Edge& edge : edges) {
      targets.push_back(edge.target);
    }
    fanout_[source].resize(edges.size());
  }
  utl::sort_and_unique(targets);
  for (const int target : targets) {
    // A graph rewalk appends incoming edges. Keep the order of a full build.
    std::vector<EdgeRef> refs = graph_->fanin()[target];
    std::ranges::sort(refs);
    fanin_[target].clear();
    for (const auto& [source, edge] : refs) {
      linkEdge(source, edge);
    }
  }
}

void RetimeSearch::linkEdge(const int source, const int edge)
{
  const Edge& topology = graph_->adj()[source][edge];
  std::vector<FaninEdge>& into = fanin_[topology.target];
  fanout_[source][edge]
      = {.gate = topology.target, .index = static_cast<int>(into.size())};
  into.push_back({
      .source = source,
      .edge = edge,
      .weight = topology.weight,
      .wire = 0.0f,
      .arc_comb = 0.0f,
      .arc_reg = 0.0f,
      .sink = graph_->phys()[source][edge].sink,
      .launch = 0.0f,
      .driver_shift = 0.0f,
      .cross_extra = 0.0f,
  });
}

const EdgePhys& RetimeSearch::physicalEdge(const FaninEdge& edge) const
{
  return graph_->phys()[edge.source][edge.edge];
}

void RetimeSearch::updateEdgeTiming()
{
  for (auto& edges : fanin_) {
    for (FaninEdge& edge : edges) {
      edge.wire = wireDelay(physicalEdge(edge));
      edge.launch = pinArrival(edge.sink);
      edge.arc_comb = edge.arc_reg = slowestStaArc(edge.sink);
      edge.driver_shift = 0.0f;
      edge.cross_extra = 0.0f;
    }
  }
}

float RetimeSearch::wireDelay(const EdgePhys& phys) const
{
  float wire = std::max(pinArrival(phys.sink) - pinArrival(phys.driver), 0.0f);
  for (odb::dbITerm* entry : phys.entries) {
    odb::dbITerm* source = drivers_.driverOf(entry->getNet());
    if (source != nullptr) {
      wire += std::max(pinArrival(entry) - pinArrival(source), 0.0f);
    }
  }
  return wire;
}

float RetimeSearch::pinArrival(odb::dbITerm* db_pin) const
{
  const auto read = [this, db_pin] {
    const sta::Pin* pin = sta_->getDbNetwork()->dbToSta(db_pin);
    sta::Vertex* vertex = sta_->ensureGraph()->pinLoadVertex(pin);
    return vertex != nullptr ? latestArrival(vertex) : 0.0f;
  };
  if (full_read_) {
    return read();
  }
  std::optional<float>& arrival = timing_pins_[db_pin].arrival;
  if (!arrival) {
    arrival = read();
  }
  return *arrival;
}

float RetimeSearch::arrivalAt(sta::Vertex* vertex,
                              const sta::RiseFall* rf) const
{
  return sta::delayAsFloat(
      sta_->arrival(vertex, rf->asRiseFallBoth(), scenes_, sta::MinMax::max()));
}

float RetimeSearch::latestArrival(sta::Vertex* vertex) const
{
  return sta::delayAsFloat(sta_->arrival(
      vertex, sta::RiseFallBoth::riseFall(), scenes_, sta::MinMax::max()));
}

float RetimeSearch::slowestStaArc(odb::dbITerm* input_pin) const
{
  const sta::Pin* pin = sta_->getDbNetwork()->dbToSta(input_pin);
  const sta::Graph* graph = sta_->ensureGraph();
  sta::Vertex* vertex = graph->pinLoadVertex(pin);
  if (vertex == nullptr) {
    return 0.0f;
  }
  float slowest = 0.0f;
  sta::VertexOutEdgeIterator edge_iter(vertex, graph);
  while (edge_iter.hasNext()) {
    const sta::Edge* edge = edge_iter.next();
    if (edge->isWire()) {
      continue;
    }
    for (const sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
      slowest = std::max(
          slowest, sta::delayAsFloat(graph->arcDelay(edge, arc, dcalc_ap_)));
    }
  }
  return slowest;
}

float RetimeSearch::inputSlew(odb::dbITerm* pin) const
{
  const auto read = [this, pin] {
    return pinSlew(sta_, sta_->getDbNetwork()->dbToSta(pin));
  };
  if (full_read_) {
    return read();
  }
  std::optional<float>& slew = timing_pins_[pin].slew;
  if (!slew) {
    slew = read();
  }
  return *slew;
}

void RetimeSearch::computePinnedFloors()
{
  const int n = graph_->size();
  pinned_floor_.assign(n, kUnreached);
  for (int u = 0; u < n; ++u) {
    if (!graph_->pinned()[u]) {
      continue;
    }
    for (odb::dbITerm* iterm : graph_->unmodeledInputs(u)) {
      pinned_floor_[u] = std::max(
          pinned_floor_[u],
          static_cast<double>(pinArrival(iterm) + slowestStaArc(iterm)));
    }
  }
}

void RetimeSearch::computeLatestOutputs()
{
  const int n = graph_->size();
  latest_output_.assign(n, nullptr);
  for (int v = 0; v < n; ++v) {
    latest_output_[v] = latestOutput(v);
  }
}

odb::dbITerm* RetimeSearch::latestOutput(const int v) const
{
  odb::dbITerm* latest = nullptr;
  for (odb::dbITerm* iterm : graph_->nodes()[v]->getITerms()) {
    if (drivesNet(iterm)
        && (latest == nullptr || pinArrival(iterm) > pinArrival(latest))) {
      latest = iterm;
    }
  }
  return latest;
}

void RetimeSearch::computeGateArcs()
{
  const int n = graph_->size();
  for (int v = 0; v < n; ++v) {
    float load = 0.0f;
    for (const EdgePhys& phys : graph_->phys()[v]) {
      load += pinCap(phys.sink);
    }
    for (FaninEdge& fe : fanin_[v]) {
      fillGateArcs(v, fe, load);
    }
    calibrateArcs(v);
  }
}

bool RetimeSearch::ArcInput::operator==(const ArcInput& other) const
{
  return cell == other.cell && port == other.port && pvt == other.pvt
         && sameFloat(slew, other.slew);
}

void RetimeSearch::fillGateArcs(const int v, FaninEdge& edge, const float load)
{
  const ArcInput input = arcInput(v, edge.sink);
  if (input.port == nullptr) {
    return;
  }
  if (full_read_) {
    if (const auto arc = characterizeArc(input, load)) {
      edge.arc_comb = arc->delay;
    }
    if (const auto arc = characterizeArc(input, flop_d_cap_)) {
      edge.arc_reg = arc->delay;
    }
    return;
  }
  GateArcs& arcs = gate_arcs_[edge.sink];
  const bool same_input = arcs.input == input;
  if (!same_input || !sameFloat(arcs.load, load)) {
    arcs.combinational = characterizeArc(input, load);
    arcs.load = load;
  }
  if (!same_input || !sameFloat(arcs.register_load, flop_d_cap_)) {
    arcs.registered = characterizeArc(input, flop_d_cap_);
    arcs.register_load = flop_d_cap_;
  }
  arcs.input = input;
  if (arcs.combinational) {
    edge.arc_comb = arcs.combinational->delay;
  }
  if (arcs.registered) {
    edge.arc_reg = arcs.registered->delay;
  }
}

RetimeSearch::ArcInput RetimeSearch::arcInput(
    const int v,
    odb::dbITerm* input,
    const std::optional<float> forced_slew) const
{
  sta::dbNetwork* network = sta_->getDbNetwork();
  odb::dbInst* gate = graph_->nodes()[v];
  const sta::Pin* pin = network->dbToSta(input);
  const sta::LibertyCell* cell = network->libertyCell(gate);
  const sta::LibertyPort* from = network->libertyPort(pin);
  if (cell == nullptr || from == nullptr) {
    return {};
  }
  return {
      .cell = cell,
      .port = from,
      .pvt = tablePvt(sta_, cell, network->dbToSta(gate)),
      .slew = forced_slew ? *forced_slew : inputSlew(input),
  };
}

std::optional<TableArc> RetimeSearch::characterizeArc(const ArcInput& input,
                                                      const float load) const
{
  if (input.port == nullptr) {
    return std::nullopt;
  }
  std::optional<TableArc> slowest;
  for (const sta::TimingArcSet* set :
       input.cell->timingArcSets(input.port, nullptr)) {
    if (set->role()->isTimingCheck()) {
      continue;
    }
    slowest = slowestTableArc(sta_, set, input.pvt, input.slew, load, slowest);
  }
  if (slowest) {
    slowest->delay = std::max(slowest->delay, 0.0f);
  }
  return slowest;
}

std::optional<TableArc> RetimeSearch::characterizeArc(
    const int v,
    odb::dbITerm* input,
    const float load,
    const std::optional<float> forced_slew) const
{
  return characterizeArc(arcInput(v, input, forced_slew), load);
}

float RetimeSearch::pinCap(odb::dbITerm* pin) const
{
  const sta::LibertyPort* port = libertyPort(sta_, pin);
  return port != nullptr ? sceneCap(scenes_.front(), port) : 0.0f;
}

void RetimeSearch::calibrateArcs(const int t)
{
  odb::dbITerm* output = latest_output_[t];
  if (output == nullptr || fanin_[t].empty()) {
    return;
  }
  // As STA timed the gate.
  const bool registered = outputRegisteredInGraph(t);
  const double latest = modeledOutputArrival(t, registered);
  const double timed_arrival = pinArrival(output);
  // Without an arrival (a constant) there is nothing to compare.
  if (latest < kNoArrival || timed_arrival < kNoArrival) {
    return;
  }
  const double shift = timed_arrival - latest;
  for (FaninEdge& fe : fanin_[t]) {
    float& timed = registered ? fe.arc_reg : fe.arc_comb;
    float& other = registered ? fe.arc_comb : fe.arc_reg;
    // Without STA's arc for this input, the gate's shift, which is right
    // only for the input that sets the gate's arrival.
    const float target
        = staArc(fe.sink, output).value_or(timed + static_cast<float>(shift));
    other = std::max(other + target - timed, 0.0f);
    timed = std::max(target, 0.0f);
  }
}

double RetimeSearch::modeledOutputArrival(const int t,
                                          const bool registered) const
{
  double latest = kNegInf;
  for (odb::dbITerm* iterm : graph_->nodes()[t]->getITerms()) {
    if (!isSignalInput(iterm)) {
      continue;
    }
    const auto edge = std::ranges::find(fanin_[t], iterm, &FaninEdge::sink);
    double arc = 0.0;
    if (edge == fanin_[t].end()) {
      arc = slowestStaArc(iterm);
    } else {
      arc = registered ? edge->arc_reg : edge->arc_comb;
    }
    latest = std::max(latest, pinArrival(iterm) + arc);
  }
  return latest;
}

std::optional<float> RetimeSearch::staArc(odb::dbITerm* input,
                                          odb::dbITerm* output) const
{
  sta::dbNetwork* network = sta_->getDbNetwork();
  const sta::Graph* graph = sta_->ensureGraph();
  sta::Vertex* from = graph->pinLoadVertex(network->dbToSta(input));
  sta::Vertex* to = graph->pinDrvrVertex(network->dbToSta(output));
  if (from == nullptr || to == nullptr) {
    return std::nullopt;
  }
  const float in_rise = arrivalAt(from, sta::RiseFall::rise());
  const float in_fall = arrivalAt(from, sta::RiseFall::fall());
  const float in_latest = std::max(in_rise, in_fall);
  if (in_latest < kNoArrival) {
    return std::nullopt;
  }
  const std::optional<float> via
      = arrivalThroughGate(graph, from, to, in_rise, in_fall, dcalc_ap_);
  if (!via) {
    return std::nullopt;
  }
  // No later than STA has the output itself.
  const float out_latest = latestArrival(to);
  return std::max(std::min(*via, out_latest) - in_latest, 0.0f);
}

void RetimeSearch::computeCrossExtra()
{
  // Read once per driver and per net, not per edge: one net can be on
  // thousands of edges.
  std::unordered_map<odb::dbITerm*, float> loads;
  const auto load_of = [&](odb::dbITerm* driver) {
    const auto [entry, is_new] = loads.try_emplace(driver);
    if (is_new) {
      entry->second = loadCap(driver);
    }
    return entry->second;
  };
  std::unordered_map<odb::dbNet*, NetReaders> readers;
  const auto readers_of = [&](odb::dbNet* net) {
    const auto [entry, is_new] = readers.try_emplace(net);
    if (is_new) {
      entry->second = netReaders(net);
    }
    return entry->second;
  };

  const int n = graph_->size();
  for (int t = 0; t < n; ++t) {
    for (FaninEdge& fe : fanin_[t]) {
      if (fe.weight == 0) {
        continue;
      }
      odb::dbITerm* source = edgeSource(fe);
      if (source == nullptr) {
        continue;
      }
      odb::dbITerm* last = physicalEdge(fe).driver;
      const float source_load = load_of(source);
      const float new_load
          = sourceLoadAfterSlide(fe, source_load, readers_of(last->getNet()));
      fe.cross_extra = crossExtra(t, fe, source_load, new_load);
    }
  }
}

float RetimeSearch::crossExtra(const int t,
                               const FaninEdge& fe,
                               const float source_load,
                               const float new_load) const
{
  float slew = -1.0f;
  const float source_extra
      = slowdownAtLoad(fe.source, source_load, new_load, slew);
  const float gate_extra
      = slew >= 0.0f ? slowdownAtSlew(t, fe.sink, slew) : 0.0f;
  return source_extra + gate_extra;
}

odb::dbITerm* RetimeSearch::edgeSource(const FaninEdge& fe) const
{
  const EdgePhys& phys = physicalEdge(fe);
  odb::dbITerm* source = phys.driver;
  if (!phys.flops.empty()) {
    source = drivers_.driverOf(chainNet(phys));
  }
  if (source == nullptr || source->getInst() != graph_->nodes()[fe.source]) {
    return nullptr;
  }
  return source;
}

RetimeSearch::NetReaders RetimeSearch::netReaders(odb::dbNet* net) const
{
  NetReaders readers;
  readers.count = static_cast<int>(
      std::ranges::count_if(net->getITerms(), [](odb::dbITerm* reader) {
        return reader->getIoType() == odb::dbIoType::INPUT;
      }));
  float pin_cap = 0.0f;
  sta_->connectedCap(sta_->getDbNetwork()->dbToSta(net),
                     scenes_.front(),
                     sta::MinMax::max(),
                     pin_cap,
                     readers.wire);
  return readers;
}

float RetimeSearch::sourceLoadAfterSlide(const FaninEdge& fe,
                                         const float source_load,
                                         const NetReaders& readers) const
{
  // The gate takes its share of the wire the last register drove.
  const float load = source_load + pinCap(fe.sink)
                     + readers.wire / std::max(readers.count, 1);
  if (readers.count > 1) {
    return load;
  }
  // The gate was the only reader: the first register comes off the net.
  return std::max(load - pinCap(physicalEdge(fe).entries.front()), 0.0f);
}

float RetimeSearch::loadCap(odb::dbITerm* driver) const
{
  return sta_->graphDelayCalc()->loadCap(sta_->getDbNetwork()->dbToSta(driver),
                                         scenes_.front(),
                                         sta::MinMax::max());
}

float RetimeSearch::slowdownAtLoad(const int u,
                                   const float load,
                                   const float new_load,
                                   float& slew) const
{
  float slowdown = 0.0f;
  slew = -1.0f;
  for (odb::dbITerm* input : graph_->nodes()[u]->getITerms()) {
    if (!isSignalInput(input)) {
      continue;
    }
    const std::optional<TableArc> now
        = dropNanDelay(characterizeArc(u, input, load));
    const std::optional<TableArc> then
        = dropNanDelay(characterizeArc(u, input, new_load));
    if (now && then) {
      slowdown = std::max(slowdown, then->delay - now->delay);
      slew = std::max(slew, then->slew);
    }
  }
  return slowdown;
}

float RetimeSearch::slowdownAtSlew(const int t,
                                   odb::dbITerm* sink,
                                   const float slew) const
{
  const std::optional<TableArc> now
      = dropNanDelay(characterizeArc(t, sink, flop_d_cap_));
  const std::optional<TableArc> then
      = dropNanDelay(characterizeArc(t, sink, flop_d_cap_, slew));
  return now && then ? then->delay - now->delay : 0.0f;
}

void RetimeSearch::computeLaunch()
{
  sampleLaunchOffset();
  const float offset = static_cast<float>(launch_offset_);
  const int n = graph_->size();
  new_launch_.assign(n, 0.0);
  launch_cell_.assign(n, nullptr);
  for (int u = 0; u < n; ++u) {
    // The register a slide across u builds drives the net u drives today.
    odb::dbITerm* output = firstOutput(u);
    const LaunchCell launch = output != nullptr
                                  ? fastestLaunchCell(u, loadCap(output))
                                  : LaunchCell{};
    launch_cell_[u] = launch.cell;
    new_launch_[u] = offset + launch.clock_to_q;
  }
}

void RetimeSearch::sampleLaunchOffset()
{
  const int n = graph_->size();
  clock_slew_ = 0.0f;
  launch_offset_ = 0.0;
  std::vector<float> offsets;
  std::unordered_set<odb::dbInst*> seen;
  for (int u = 0; u < n; ++u) {
    for (const EdgePhys& phys : graph_->phys()[u]) {
      for (odb::dbInst* flop : phys.flops) {
        if (seen.insert(flop).second) {
          sampleLaunch(flop, offsets);
        }
      }
    }
  }
  if (!offsets.empty()) {
    std::ranges::nth_element(offsets, offsets.begin() + offsets.size() / 2);
    launch_offset_ = offsets[offsets.size() / 2];
  }
}

void RetimeSearch::sampleLaunch(odb::dbInst* flop, std::vector<float>& offsets)
{
  const sta::Pin* clock = regClkPin(sta_, flop);
  if (clock == nullptr) {
    return;
  }
  clock_slew_ = clockPinSlew(sta_, clock);
  sta::dbNetwork* network = sta_->getDbNetwork();
  const sta::LibertyCell* cell = libertyCell(sta_, flop->getMaster());
  for (odb::dbITerm* iterm : flop->getITerms()) {
    const sta::LibertyPort* port
        = network->libertyPort(network->dbToSta(iterm));
    if (port != nullptr && drivesNet(iterm)) {
      const float arrival = pinArrival(iterm);
      const float table
          = registerClockToQ(sta_, cell, port, clock_slew_, loadCap(iterm));
      if (arrival > kNoArrival && table >= 0.0f) {
        offsets.push_back(arrival - table);
      }
    }
  }
}

odb::dbITerm* RetimeSearch::firstOutput(const int v) const
{
  for (odb::dbITerm* iterm : graph_->nodes()[v]->getITerms()) {
    if (drivesNet(iterm)) {
      return iterm;
    }
  }
  return nullptr;
}

RetimeSearch::LaunchCell RetimeSearch::fastestLaunchCell(const int u,
                                                         const float load) const
{
  LaunchCell fastest;
  for (sta::LibertyCell* cell : newRegisterCells(u)) {
    const float delay
        = registerClockToQ(sta_, cell, nullptr, clock_slew_, load);
    if (delay >= 0.0f
        && (fastest.cell == nullptr || delay < fastest.clock_to_q)) {
      fastest = LaunchCell{.cell = cell, .clock_to_q = delay};
    }
  }
  return fastest;
}

std::vector<sta::LibertyCell*> RetimeSearch::newRegisterCells(const int u) const
{
  std::vector<sta::LibertyCell*> cells;
  const auto add = [&](odb::dbMaster* master) {
    sta::LibertyCell* cell = libertyCell(sta_, master);
    if (cell != nullptr && std::ranges::find(cells, cell) == cells.end()) {
      cells.push_back(cell);
    }
  };
  const std::vector<odb::dbInst*> moved = registersInto(u);
  const bool keeps = graph_->moveKeepsClass(moved, u);
  for (odb::dbInst* flop : moved) {
    if (keeps && keepsClass(graph_->regClass(flop))) {
      for (odb::dbMaster* master : cells_of_(flop->getMaster())) {
        add(master);
      }
    }
  }
  if (cells.empty()) {
    for (odb::dbMaster* master : base_cells_) {
      add(master);
    }
  }
  return cells;
}

std::vector<odb::dbInst*> RetimeSearch::registersInto(const int t) const
{
  std::vector<odb::dbInst*> registers;
  for (const FaninEdge& fe : fanin_[t]) {
    const auto& flops = physicalEdge(fe).flops;
    registers.insert(registers.end(), flops.begin(), flops.end());
  }
  return registers;
}

void RetimeSearch::computeDriverShifts()
{
  const int n = graph_->size();
  for (int t = 0; t < n; ++t) {
    for (FaninEdge& fe : fanin_[t]) {
      odb::dbITerm* source = edgeSource(fe);
      odb::dbITerm* latest = latest_output_[fe.source];
      if (source == nullptr || latest == nullptr) {
        continue;
      }
      const double source_arrival = pinArrival(source);
      const double latest_arrival = pinArrival(latest);
      if (source_arrival > kNoArrival && latest_arrival > kNoArrival) {
        fe.driver_shift = static_cast<float>(source_arrival - latest_arrival);
      }
    }
  }
}

void RetimeSearch::computeEndpoints()
{
  sta::dbNetwork* network = sta_->getDbNetwork();
  const int n = graph_->size();
  new_setup_.assign(n, 0.0);
  orig_end_shift_.assign(n, kNegInf);
  fixed_end_shift_.assign(n, kNegInf);
  for (int v = 0; v < n; ++v) {
    odb::dbITerm* output = latest_output_[v];
    if (output == nullptr) {
      continue;
    }
    const double arrival = pinArrival(output);
    orig_end_shift_[v] = registerEndShift(v, arrival);
    fixed_end_shift_[v] = fixedEndShift(v, arrival);
    const float setup
        = registerSetupTime(sta_,
                            launch_cell_[v],
                            clock_slew_,
                            pinSlew(sta_, network->dbToSta(output)));
    new_setup_[v] = std::max(setup, 0.0f);
  }
}

double RetimeSearch::registerEndShift(const int v, const double arrival) const
{
  sta::dbNetwork* network = sta_->getDbNetwork();
  double shift = kNegInf;
  for (const EdgePhys& phys : graph_->phys()[v]) {
    if (!phys.entries.empty()) {
      const sta::Pin* pin = network->dbToSta(phys.entries.front());
      shift = std::max(shift, endShiftAt(pin, arrival));
    }
  }
  return shift;
}

double RetimeSearch::fixedEndShift(const int v, const double arrival) const
{
  sta::dbNetwork* network = sta_->getDbNetwork();
  std::unordered_set<odb::dbITerm*> on_edges;
  for (const EdgePhys& phys : graph_->phys()[v]) {
    if (!phys.entries.empty()) {
      on_edges.insert(phys.entries.front());
    }
  }
  double shift = kNegInf;
  for (odb::dbITerm* iterm : graph_->nodes()[v]->getITerms()) {
    if (!drivesNet(iterm)) {
      continue;
    }
    odb::dbNet* net = iterm->getNet();
    for (odb::dbBTerm* port : net->getBTerms()) {
      if (port->getIoType() == odb::dbIoType::OUTPUT) {
        shift = std::max(shift, endShiftAt(network->dbToSta(port), arrival));
      }
    }
    for (odb::dbITerm* load : net->getITerms()) {
      if (load->getIoType() == odb::dbIoType::INPUT
          && !on_edges.contains(load)) {
        shift = std::max(shift, endShiftAt(network->dbToSta(load), arrival));
      }
    }
  }
  return shift;
}

double RetimeSearch::endShiftAt(const sta::Pin* pin, const double arrival) const
{
  if (full_read_) {
    const float slack = endpointSlack(pin);
    return slack < sta::INF / 2 ? requiredTime() - slack - arrival : kNegInf;
  }
  const auto [entry, inserted] = endpoint_slacks_.try_emplace(pin);
  if (inserted) {
    entry->second = endpointSlack(pin);
  }
  const float slack = entry->second;
  return slack < sta::INF / 2 ? requiredTime() - slack - arrival : kNegInf;
}

float RetimeSearch::endpointSlack(const sta::Pin* pin) const
{
  sta::Vertex* vertex = sta_->ensureGraph()->pinLoadVertex(pin);
  if (vertex == nullptr) {
    return sta::INF;
  }
  sta::Search* search = sta_->search();
  const bool endpoint = full_read_ ? search->isEndpoint(vertex)
                                   : search->endpoints().contains(vertex);
  if (!endpoint) {
    return sta::INF;
  }
  return sta::delayAsFloat(sta_->slack(
      vertex, sta::RiseFallBoth::riseFall(), scenes_, sta::MinMax::max()));
}

}  // namespace ret
