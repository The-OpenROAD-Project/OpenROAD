// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "flow/acd.h"
#include "odb/db.h"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/SearchClass.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace syn {
namespace acd {

float& ArrivalSet::atExit(const int out, const sta::RiseFall* out_rf)
{
  assert((size_t) out * 2 + out_rf->index() < v.size());
  return v[(size_t) out * 2 + out_rf->index()];
}

float ArrivalSet::atExit(const int out, const sta::RiseFall* out_rf) const
{
  assert((size_t) out * 2 + out_rf->index() < v.size());
  return v[(size_t) out * 2 + out_rf->index()];
}

// Elementwise max into this value.
void ArrivalSet::mergeMax(const ArrivalSet& o)
{
  for (int i = 0; i < 4; i++) {
    v[i] = std::max(v[i], o.v[i]);
  }
}

// This value with a scalar delay added to every entry (-inf stays -inf).
ArrivalSet ArrivalSet::plus(const float d) const
{
  ArrivalSet r;
  for (int i = 0; i < 4; i++) {
    r.v[i] = v[i] + d;
  }
  return r;
}

float ArrivalSet::maxEntry() const
{
  return std::max(std::max(v[0], v[1]), std::max(v[2], v[3]));
}

ArrivalSet& NodeArrivals::atTransition(const sta::RiseFall* rf)
{
  if (rf == sta::RiseFall::rise()) {
    return rise;
  }
  return fall;
}

const ArrivalSet& NodeArrivals::atTransition(const sta::RiseFall* rf) const
{
  if (rf == sta::RiseFall::rise()) {
    return rise;
  }
  return fall;
}

float NodeArrivals::maxEntry() const
{
  return std::max(rise.maxEntry(), fall.maxEntry());
}

float NodeArrivals::exitSlack(const int idx) const
{
  float ret = std::numeric_limits<float>::infinity();
  for (auto rf : sta::RiseFall::range()) {
    ret = std::min(ret, -atTransition(rf).atExit(idx, rf));
  }
  return ret;
}

NodeArrivals outputArrival(const sta::LibertyPort* out_port,
                           const std::vector<NodeArrivals>& input_pin_arrivals,
                           const float load,
                           const sta::Scene* corner,
                           const float fixed_slew[2])
{
  NodeArrivals result;
  const sta::MinMax* min_max = sta::MinMax::max();
  const sta::Pvt* pvt = corner->sdc()->operatingConditions(min_max);
  const sta::LibertyCell* cell = out_port->libertyCell();

  std::vector<sta::LibertyPort*> in_ports;

  {
    // Collect input ports
    sta::LibertyCellPortIterator iterator(cell);
    while (iterator.hasNext()) {
      sta::LibertyPort* p = iterator.next();
      if (p->direction()->isInput() && !p->isPwrGnd()) {
        in_ports.push_back(p);
      }
    }
  }

  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (arc_set->to() == out_port && !arc_set->role()->isTimingCheck()) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        auto* model = dynamic_cast<sta::GateTimingModel*>(arc->model());
        if (model == nullptr) {
          continue;
        }

        auto it = std::find(in_ports.begin(), in_ports.end(), arc->from());
        if (it == in_ports.end()) {
          // This can happen with output->output edges, which we choose
          // to ignore
          continue;
        }

        int in_idx = it - in_ports.begin();
        const auto* in_rf = arc->fromEdge()->asRiseFall();
        const auto* out_rf = arc->toEdge()->asRiseFall();

        float gate_delay = 0.0f;
        float drvr_slew = 0.0f;
        model->gateDelay(
            pvt, fixed_slew[in_rf->index()], load, gate_delay, drvr_slew);

        auto& input_rf_arr = input_pin_arrivals[in_idx].atTransition(in_rf);
        result.atTransition(out_rf).mergeMax(input_rf_arr.plus(gate_delay));
      }
    }
  }
  return result;
}

float networkSlack(utl::Logger* logger,
                   const acd::SynthesisProblem& problem,
                   const acd::GateNetwork& net,
                   const sta::Scene* corner,
                   const float fixed_slew[2])
{
  assert(net.outs.size() == problem.numOutputs());

  std::vector<float> load(net.nodes.size(), 0.0f);

  for (size_t i = 0; i < problem.numOutputs(); i++) {
    const auto [is_pi, gate_idx] = net.outs[i];
    if (!is_pi) {
      load[gate_idx] += problem.output(i).external_load;
    }
  }

  for (size_t i = 0; i < net.nodes.size(); i++) {
    const acd::GateNode& node = net.nodes[i];

    sta::LibertyCellPortIterator iterator(node.driver_port->libertyCell());
    size_t port_idx = 0;
    while (iterator.hasNext()) {
      sta::LibertyPort* port = iterator.next();
      if (!port->isPwrGnd() && port->direction()->isInput()) {
        const auto [is_pi, idx] = node.fanins[port_idx++];
        if (!is_pi) {
          load[idx] += port->capacitance();
        }
      }
    }
  }

  std::vector<NodeArrivals> node_arrivals(net.nodes.size());
  auto src_arr = [&](std::pair<bool, int> ref) -> const NodeArrivals& {
    if (ref.first) {
      return problem.input(ref.second).arrivals;
    } else {
      return node_arrivals[ref.second];
    }
  };

  for (size_t i = 0; i < net.nodes.size(); i++) {
    const acd::GateNode& node = net.nodes[i];

    std::vector<NodeArrivals> input_pin_arrivals(node.fanins.size());
    for (size_t t = 0; t < node.fanins.size(); t++) {
      input_pin_arrivals[t] = src_arr(node.fanins[t]);
    }

    node_arrivals[i] = outputArrival(
        node.driver_port, input_pin_arrivals, load[i], corner, fixed_slew);
  }

  float ws = std::numeric_limits<float>::infinity();
  for (size_t i = 0; i < net.outs.size(); i++) {
    const NodeArrivals& arrivals = src_arr(net.outs[i]);

    for (auto rf : sta::RiseFall::range()) {
      // See comment above `acd::ArrivalSet` to understand the connection
      // between arrivals and slacks by convention inside ACD
      float path_ws = -arrivals.atTransition(rf).atExit(i, rf);
      ws = std::min(ws, path_ws);
    }
  }

  return ws;
}

float avgInputCap(const sta::LibertyCell* cell)
{
  float sum = 0.0f;
  int n = 0;
  sta::LibertyCellPortIterator pit(cell);
  while (pit.hasNext()) {
    sta::LibertyPort* p = pit.next();
    if (p->direction()->isInput() && !p->isPwrGnd()) {
      sum += p->capacitance();
      n++;
    }
  }
  return n > 0 ? sum / (float) n : 0.0f;
}

float findDelayLowerBound(const sta::Scene* corner,
                          const sta::LibertyCell* cell,
                          const float fixed_slew[2])
{
  const sta::MinMax* max = sta::MinMax::max();
  const sta::Pvt* pvt = corner->sdc()->operatingConditions(max);
  const float avg_cin = avgInputCap(const_cast<const sta::LibertyCell*>(
      const_cast<sta::LibertyCell*>(cell)->sceneCell(corner, max)));
  float bound = std::numeric_limits<float>::infinity();

  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (!arc_set->role()->isTimingCheck()) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        auto* model = dynamic_cast<sta::GateTimingModel*>(arc->model());
        if (model == nullptr) {
          continue;
        }
        const auto* in_rf = arc->fromEdge()->asRiseFall();
        float gate_delay = 0.0f;
        float drvr_slew = 0.0f;
        model->gateDelay(pvt,
                         fixed_slew[in_rf->index()],
                         2 * avg_cin,
                         gate_delay,
                         drvr_slew);
        bound = std::min(bound, gate_delay);
      }
    }
  }

  return bound;
}

namespace {

// The required time of an output of a cut, for the paths that leave the cut.
// A gate of the cut that stays is left by the paths that go on through the
// outputs that it keeps.
class CutOutputRequired
{
 public:
  CutOutputRequired(sta::dbNetwork* network,
                    sta::Sta* sta,
                    const std::unordered_set<sta::Instance*>& cone,
                    const std::unordered_set<const sta::Instance*>& staying,
                    const std::unordered_set<const sta::Pin*>& kept_outputs);

  // The required time of `path`, a path at the driver `output` of an output
  // of the cut.
  float at(sta::Vertex* output, sta::Path* path) const;

 private:
  // The earliest required time at the near end of `edge` over its arcs that
  // a path with `tag` takes from `rf`.  Null when no arc has a path.  The
  // far end of an edge `to_staying_gate` is an input of a gate that stays,
  // and only the paths through the outputs that the gate keeps count.
  std::optional<float> acrossEdge(sta::Edge* edge,
                                  sta::Tag* tag,
                                  const sta::RiseFall* rf,
                                  bool to_staying_gate) const;
  std::optional<float> throughKeptOutputs(sta::Vertex* input,
                                          sta::Tag* tag,
                                          const sta::RiseFall* rf) const;

  sta::dbNetwork* network_;
  sta::Sta* sta_;
  sta::Graph* graph_;
  sta::Search* search_;
  const sta::DcalcAPIndex dcalc_ap_;
  const std::unordered_set<sta::Instance*>& cone_;
  const std::unordered_set<const sta::Instance*>& staying_;
  const std::unordered_set<const sta::Pin*>& kept_outputs_;
};

void keepEarliest(std::optional<float>& earliest,
                  const std::optional<float> required)
{
  if (required && (!earliest || *required < *earliest)) {
    earliest = required;
  }
}

CutOutputRequired::CutOutputRequired(
    sta::dbNetwork* network,
    sta::Sta* sta,
    const std::unordered_set<sta::Instance*>& cone,
    const std::unordered_set<const sta::Instance*>& staying,
    const std::unordered_set<const sta::Pin*>& kept_outputs)
    : network_(network),
      sta_(sta),
      graph_(sta->graph()),
      search_(sta->search()),
      dcalc_ap_(sta->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max())),
      cone_(cone),
      staying_(staying),
      kept_outputs_(kept_outputs)
{
}

float CutOutputRequired::at(sta::Vertex* output, sta::Path* path) const
{
  const sta::RiseFall* rf = path->transition(sta_);
  sta::Tag* tag = path->tag(sta_);
  std::optional<float> external;
  bool has_internal = false;
  sta::VertexOutEdgeIterator edge_iter(output, graph_);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    sta::Instance* load = network_->instance(edge->to(graph_)->pin());
    const bool in_cone = cone_.contains(load);
    const bool stays = in_cone && staying_.contains(load);
    has_internal |= in_cone;
    if (in_cone && !stays) {
      continue;
    }
    keepEarliest(external, acrossEdge(edge, tag, rf, stays));
  }
  // An output that only the cut reads, or only loads outside it, has the
  // required time of its path.
  return has_internal && external ? *external
                                  : static_cast<float>(path->required());
}

std::optional<float> CutOutputRequired::acrossEdge(
    sta::Edge* edge,
    sta::Tag* tag,
    const sta::RiseFall* rf,
    const bool to_staying_gate) const
{
  sta::Vertex* to = edge->to(graph_);
  std::optional<float> earliest;
  for (sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
    if (arc->fromEdge()->asRiseFall() != rf) {
      continue;
    }
    const sta::RiseFall* to_rf = arc->toEdge()->asRiseFall();
    sta::Tag* to_tag = search_->thruTag(tag, edge, to_rf, nullptr);
    if (!to_tag) {
      continue;
    }
    std::optional<float> required;
    if (to_staying_gate) {
      required = throughKeptOutputs(to, to_tag, to_rf);
    } else if (const sta::Path* path
               = sta::Path::vertexPath(to, to_tag, sta_)) {
      required = static_cast<float>(path->required());
    }
    if (required) {
      const float delay
          = static_cast<float>(graph_->arcDelay(edge, arc, dcalc_ap_));
      keepEarliest(earliest, *required - delay);
    }
  }
  return earliest;
}

std::optional<float> CutOutputRequired::throughKeptOutputs(
    sta::Vertex* input,
    sta::Tag* tag,
    const sta::RiseFall* rf) const
{
  std::optional<float> earliest;
  sta::VertexOutEdgeIterator edge_iter(input, graph_);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    if (kept_outputs_.contains(edge->to(graph_)->pin())) {
      keepEarliest(earliest,
                   acrossEdge(edge, tag, rf, /*to_staying_gate=*/false));
    }
  }
  return earliest;
}

}  // namespace

void populateCutTiming(sta::dbNetwork* network,
                       sta::Sta* sta,
                       acd::SynthesisProblem& problem,
                       const std::span<sta::Net*> roots,
                       const std::span<sta::Net*> leaves,
                       const std::unordered_set<sta::Instance*>& cone,
                       const std::unordered_set<const sta::Pin*>& kept_outputs)
{
  std::unordered_set<const sta::Instance*> staying;
  for (const sta::Pin* output : kept_outputs) {
    staying.insert(network->instance(output));
  }

  sta::Graph* graph = sta->graph();
  sta::Search* search = sta->search();
  sta::GraphDelayCalc* graph_dcalc = sta->graphDelayCalc();
  const sta::Scene* scene = sta->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();

  const CutOutputRequired output_required(
      network, sta, cone, staying, kept_outputs);

  std::unordered_map<sta::Vertex*, int> vertex_po_index;
  assert(roots.size() == problem.numOutputs());
  for (int i = 0; i < problem.numOutputs(); i++) {
    sta::PinSet* pin_set = network->drivers(roots[i]);
    if (pin_set->size() != 1) {
      continue;
    }

    const sta::Pin* pin = *pin_set->begin();
    assert(cone.contains(network->instance(pin)));
    vertex_po_index[graph->pinDrvrVertex(pin)] = i;

    float load = graph_dcalc->loadCap(pin, scene, max);
    float staying_load = 0;
    auto pin_iter = std::unique_ptr<sta::NetConnectedPinIterator>(
        network->connectedPinIterator(roots[i]));
    while (pin_iter->hasNext()) {
      sta::Pin* conntected_pin = const_cast<sta::Pin*>(pin_iter->next());
      sta::LibertyPort* port = network->libertyPort(conntected_pin);
      sta::Instance* instance = network->instance(conntected_pin);
      if (instance && cone.contains(instance) && port
          && port->direction()->isInput()) {
        const float pin_load = port->scenePort(scene, max)->capacitance();
        load -= pin_load;
        if (staying.contains(instance)) {
          staying_load += pin_load;
        }
      }
    }

    problem.output(i).external_load = load;
    problem.output(i).staying_load = staying_load;
  }

  // Up front, we build an index of out-edges contained in the cut.
  // Using this index is notably faster than `sta::VertexOutEdgeIterator`
  // combined with a `cone.contains(network->instance(edge->to(graph)))` query.
  struct Edge
  {
    sta::Edge* sta_edge;
    int po_index;  // -1 if edge->to() is not a root
  };
  // Iterate the cut's instances in a deterministic order so that the edge
  // lists below are built the same way on every run.
  std::vector<sta::Instance*> cone_insts(cone.begin(), cone.end());
  std::ranges::sort(cone_insts, [&](sta::Instance* a, sta::Instance* b) {
    return network->id(a) < network->id(b);
  });

  std::unordered_map<sta::Vertex*, std::vector<Edge>> vertex_out_edges;
  for (sta::Instance* inst : cone_insts) {
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network->pinIterator(inst));
    while (pin_iter->hasNext()) {
      sta::Pin* pin = pin_iter->next();
      sta::Vertex* vertex;

      // Cut can only contain unidirectional pins
      if (network->direction(pin)->isOutput()) {
        vertex = graph->pinDrvrVertex(pin);
      } else {
        vertex = graph->pinLoadVertex(pin);
      }

      auto po_it = vertex_po_index.find(vertex);
      int po_index = po_it != vertex_po_index.end() ? po_it->second : -1;

      sta::VertexInEdgeIterator iit(vertex, graph);
      while (iit.hasNext()) {
        sta::Edge* edge = iit.next();
        vertex_out_edges[edge->from(graph)].push_back(
            {.sta_edge = edge, .po_index = po_index});
      }
    }
  }

  assert(leaves.size() == problem.numInputs());
  for (size_t li = 0; li < problem.numInputs(); li++) {
    sta::PinSet* pin_set = network->drivers(leaves[li]);
    if (pin_set->size() != 1) {
      continue;
    }

    sta::Vertex* leaf = graph->pinDrvrVertex(*pin_set->begin());
    if (!leaf) {
      continue;
    }

    // Walk paths starting at leaf to obtain budget on individual
    // propagation arcs across the cut
    sta::VertexPathIterator pit(leaf, sta);
    while (pit.hasNext()) {
      sta::Path* p0 = pit.next();
      if (p0->minMax(sta) != max) {
        continue;
      }
      const sta::RiseFall* leaf_rf = p0->transition(sta);
      const float a0 = p0->arrival();
      acd::ArrivalSet& slot = problem.input(li).arrivals.atTransition(leaf_rf);

      std::vector<std::tuple<sta::Vertex*, sta::Tag*, const sta::RiseFall*>>
          stack;
      std::set<std::pair<sta::Vertex*, sta::Tag*>> visited;
      stack.emplace_back(leaf, p0->tag(sta), leaf_rf);
      visited.insert({leaf, p0->tag(sta)});

      while (!stack.empty()) {
        auto [v, tag, cur_rf] = stack.back();
        stack.pop_back();

        const auto out_edges_it = vertex_out_edges.find(v);
        if (out_edges_it == vertex_out_edges.end()) {
          continue;
        }

        for (const Edge& cut_edge : out_edges_it->second) {
          sta::Edge* edge = cut_edge.sta_edge;
          sta::Vertex* w = edge->to(graph);
          for (sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
            if (arc->fromEdge()->asRiseFall() != cur_rf) {
              continue;
            }
            const sta::RiseFall* to_rf = arc->toEdge()->asRiseFall();
            sta::Tag* to_tag = search->thruTag(tag, edge, to_rf, nullptr);
            if (!to_tag) {
              continue;
            }
            sta::Path* wp = sta::Path::vertexPath(w, to_tag, sta);
            if (!wp) {
              continue;
            }
            if (cut_edge.po_index != -1) {
              const float m = a0 - output_required.at(w, wp);
              float& entry = slot.atExit(cut_edge.po_index, to_rf);
              entry = std::max(entry, m);
            }
            if (cone.contains(network->instance(w->pin()))
                && visited.insert({w, to_tag}).second) {
              stack.emplace_back(w, to_tag, to_rf);
            }
          }
        }
      }
    }
  }
}

};  // namespace acd
};  // namespace syn
