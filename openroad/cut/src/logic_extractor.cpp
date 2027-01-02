// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include "cut/logic_extractor.h"

#include <cstddef>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cut/abc_library_factory.h"
#include "cut/logic_cut.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "sta/Bfs.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/SearchPred.hh"
#include "sta/TimingRole.hh"
#include "utl/Logger.h"

namespace cut {

bool SearchPredCombAbcSupport::searchThru(sta::Edge* edge,
                                          const sta::Mode* mode) const
{
  const sta::TimingRole* role = edge->role();
  if (role->genericRole() == sta::TimingRole::regClkToQ()
      || role->genericRole() == sta::TimingRole::latchDtoQ()) {
    return false;
  }

  sta::Vertex* to_vertex = edge->from(graph_);
  sta::Network* network = sta_->network();
  sta::Instance* to_instance = network->instance(to_vertex->pin());
  if (to_instance == nullptr) {
    return false;
  }
  sta::LibertyCell* cell = network->libertyCell(to_instance);
  if (cell == nullptr) {
    return false;
  }

  if (!abc_library_->IsSupportedCell(cell->name())) {
    return false;
  }

  return sta::SearchPred1::searchThru(edge, mode);
}

LogicExtractorFactory& LogicExtractorFactory::AppendEndpoint(
    sta::Vertex* vertex)
{
  endpoints_.push_back(vertex);
  return *this;
}

std::vector<sta::Vertex*> LogicExtractorFactory::GetCutVertices(
    AbcLibrary& abc_network)
{
  cut::SearchPredCombAbcSupport pred(
      open_sta_, &abc_network, open_sta_->graph());
  sta::BfsBkwdIterator iter(sta::BfsIndex::other, &pred, open_sta_);
  for (const auto& end_point : endpoints_) {
    iter.enqueue(end_point);
  }

  std::vector<sta::Vertex*> cut_vertices;
  while (iter.hasNext()) {
    sta::Vertex* vertex = iter.next();
    iter.enqueueAdjacentVertices(vertex);
    cut_vertices.push_back(vertex);
  }
  return cut_vertices;
}

std::vector<sta::Pin*> LogicExtractorFactory::GetPrimaryInputs(
    std::vector<sta::Vertex*>& cut_vertices,
    const std::unordered_set<sta::Vertex*>& endpoint_set)
{
  sta::dbNetwork* network = open_sta_->getDbNetwork();
  std::unordered_set<const sta::Pin*> pins;
  for (sta::Vertex* vertex : cut_vertices) {
    pins.insert(vertex->pin());
  }

  std::vector<sta::Pin*> primary_inputs;
  for (sta::Vertex* vertex : cut_vertices) {
    // If the pins in the cutset are primary outputs don't call it
    // a primary input
    if (endpoint_set.contains(vertex)) {
      continue;
    }

    bool is_primary_input = true;
    sta::PinSet* pin_set = network->drivers(vertex->pin());
    if (pin_set->empty()) {
      continue;
    }

    // With hierarchy a driver in the cut that is on another net of the
    // module reaches the pin through a port of the module, outside the cut.
    const sta::Net* net
        = network->hasHierarchy() ? network->net(vertex->pin()) : nullptr;
    for (const sta::Pin* pin : *pin_set) {
      // If a driver pin of the pin under consideration is not in the cut
      // vertices, then it is a primary input.
      if (pins.contains(pin) && (net == nullptr || network->net(pin) == net)) {
        is_primary_input = false;
        break;
      }
    }

    if (is_primary_input) {
      primary_inputs.push_back(vertex->pin());
    }
  }

  return primary_inputs;
}

namespace {

// Returns the vertex of a constant 1 or 0 cell if the driver of the input
// pin is a constant 0 or 1 port. Otherwise return nullptr.
sta::Vertex* GetConstantVertexIfExists(sta::dbNetwork* network,
                                       sta::Vertex* input_vertex,
                                       AbcLibrary& abc_library,
                                       utl::Logger* logger)
{
  sta::Graph* graph = network->graph();
  // If it's constant add the driving pin. If we have multiple drivers
  // bad things are happening.
  sta::PinSet* constant_driver = network->drivers(input_vertex->pin());
  if (constant_driver->size() != 1) {
    logger->error(
        utl::CUT,
        47,
        "constant vertex: {} should have exactly one constant driver. "
        "Has {}, please report this internal error.",
        input_vertex->name(network),
        constant_driver->size());
  }

  const sta::Pin* constant_pin = *constant_driver->begin();
  sta::Instance* instance = network->instance(constant_pin);
  if (!instance) {
    return nullptr;
  }
  // Okay if the port we're looking for is actually a const port add it.
  sta::LibertyCell* liberty_cell = network->libertyCell(instance);
  sta::LibertyPort* liberty_port = network->libertyPort(constant_pin);
  if (!abc_library.IsConst1Port(liberty_cell->name(), liberty_port->name())
      && !abc_library.IsConst0Port(liberty_cell->name(),
                                   liberty_port->name())) {
    return nullptr;
  }
  sta::Vertex* constant_vertex = graph->vertex(network->vertexId(constant_pin));

  return constant_vertex;
}

}  // namespace

// Annoyingly STA does not include input pins that are filtered out in the
// search. for example constant inputs, or disabled timing paths. We need to
// loop through all the instances attached to the vertices to make sure we
// grabbed all the input pins.
//
// Some vertices can be const even if they're not constant cells themselves
// for example an AND gate with one of its inputs set to 0. The output will
// be marked as constant, and thus not included.
//
// If OpenSTA offers a search predicate that allows constant cells to be
// included remove the while loop below.
std::vector<sta::Vertex*> LogicExtractorFactory::AddMissingVertices(
    std::vector<sta::Vertex*>& cut_vertices,
    AbcLibrary& abc_library)
{
  std::vector<sta::Vertex*> result(cut_vertices.begin(), cut_vertices.end());
  sta::dbNetwork* network = open_sta_->getDbNetwork();
  std::unordered_set<sta::Vertex*> endpoint_set(endpoints_.begin(),
                                                endpoints_.end());
  std::unordered_set<sta::Vertex*> cut_vertex_set(cut_vertices.begin(),
                                                  cut_vertices.end());

  for (sta::Vertex* vertex : cut_vertices) {
    // Skip over DFFs and other primary outs. We don't actually
    // want to add vertices from these cells. We really just
    // want the ones in the fan-in set who are filtered by STA
    // for one reason or another.
    if (endpoint_set.contains(vertex)) {
      continue;
    }

    sta::Instance* instance = network->instance(vertex->pin());
    std::unique_ptr<sta::InstancePinIterator> iter(
        network->pinIterator(instance));
    sta::Graph* graph = network->graph();
    while (iter->hasNext()) {
      sta::Pin* pin = iter->next();
      sta::Vertex* vertex = graph->vertex(network->vertexId(pin));
      // Don't want any duplicate entries
      if (cut_vertex_set.contains(vertex)) {
        continue;
      }
      // Don't want any non-inputs.
      const sta::PortDirection* direction = network->direction(pin);
      if (!direction->isInput()) {
        continue;
      }
      // Found a vertex who should be in the cut set, but isn't;
      // add it. The output of this instance is not constant( or is disabled for
      // some reason), but one of its inputs is. We need to add this pin, and
      // possibly its driver.
      result.push_back(vertex);
      cut_vertex_set.insert(vertex);

      // Figure out if we should add the driver.
      if (!open_sta_->isConstant(pin, open_sta_->cmdMode())) {
        continue;
      }

      sta::Vertex* constant_vertex
          = GetConstantVertexIfExists(network, vertex, abc_library, logger_);
      if (!constant_vertex) {
        continue;
      }

      result.push_back(constant_vertex);
      cut_vertex_set.insert(constant_vertex);
    }
  }
  return result;
}

std::vector<sta::Pin*> LogicExtractorFactory::GetPrimaryOutputs(
    std::vector<sta::Vertex*>& cut_vertices,
    const std::vector<sta::Vertex*>& endpoints)
{
  sta::dbNetwork* network = open_sta_->getDbNetwork();

  std::unordered_set<const sta::Pin*> cut_set_vertices;
  for (sta::Vertex* vertex : cut_vertices) {
    cut_set_vertices.insert(vertex->pin());
  }

  std::vector<sta::Pin*> primary_outputs;
  primary_outputs.reserve(endpoints.size());
  // Append any and all endpoints to the primary outputs.
  for (sta::Vertex* vertex : endpoints) {
    primary_outputs.push_back(vertex->pin());
  }

  for (sta::Vertex* vertex : cut_vertices) {
    sta::Pin* pin = vertex->pin();
    const sta::PortDirection* direction = network->direction(pin);
    if (!direction->isOutput()) {
      continue;
    }
    auto pin_iterator = std::unique_ptr<sta::PinConnectedPinIterator>(
        network->connectedPinIterator(pin));
    while (pin_iterator->hasNext()) {
      const sta::Pin* connected_pin = pin_iterator->next();
      // Pin is not in our cutset, and therefore is a primary output.  A
      // pin of a module counts too: the net leaves the module of the cut.
      if (!cut_set_vertices.contains(connected_pin)) {
        primary_outputs.push_back(const_cast<sta::Pin*>(connected_pin));
      }
    }
  }

  return primary_outputs;
}

sta::InstanceSet LogicExtractorFactory::GetCutInstances(
    std::vector<sta::Vertex*>& cut_vertices)
{
  // Loop through all the verticies in the cut set, and then turn their pins
  // into instances. Verticies are pretty much pins which means for any given
  // instance we should see two pins an input and output. Example:
  //    Cut Vertex: output_flop/D(DFF_X1)
  //    Cut Vertex: _403_/ZN(AND2_X1)
  //    Cut Vertex: _403_/A1(AND2_X1)
  //    Cut Vertex: _403_/A2(AND2_X1)
  //    Primary Input: _403_/A1
  //    Primary Input: _403_/A2
  sta::dbNetwork* network = open_sta_->getDbNetwork();
  sta::InstanceSet cut_instances(network);
  for (sta::Vertex* vertex : cut_vertices) {
    sta::Instance* instance = network->instance(vertex->pin());
    if (instance) {
      cut_instances.insert(instance);
    }
  }

  return cut_instances;
}

std::vector<sta::Pin*> LogicExtractorFactory::FilterUndrivenOutputs(
    std::vector<sta::Pin*>& primary_outputs,
    sta::InstanceSet& cut_instances)
{
  sta::dbNetwork* network = open_sta_->getDbNetwork();
  sta::PinSet filtered_pin_set(network);

  for (sta::Pin* pin : primary_outputs) {
    auto pin_iterator = std::unique_ptr<sta::PinConnectedPinIterator>(
        network->connectedPinIterator(pin));
    while (pin_iterator->hasNext()) {
      const sta::Pin* connected_pin = pin_iterator->next();
      sta::Instance* connected_instance = network->instance(connected_pin);

      if (!network->direction(connected_pin)->isOutput()) {
        continue;
      }

      if (!connected_instance) {
        continue;
      }
      // Output pin is driven by something in the cutset. Keep it.  With
      // hierarchy keep its driver in place of it: the net of the driver is
      // the one in the module of the cut.
      if (cut_instances.contains(connected_instance)) {
        filtered_pin_set.insert(network->hasHierarchy() ? connected_pin : pin);
      }
    }
  }

  std::vector<sta::Pin*> filtered_output_pins;
  filtered_output_pins.reserve(filtered_pin_set.size());
  for (const sta::Pin* pin : filtered_pin_set) {
    filtered_output_pins.push_back(const_cast<sta::Pin*>(pin));
  }

  return filtered_output_pins;
}

std::vector<sta::Vertex*> LogicExtractorFactory::FilterVerticesOnEndpointCells(
    const std::vector<sta::Vertex*>& cut_vertices)
{
  sta::dbNetwork* network = open_sta_->getDbNetwork();
  std::unordered_set<sta::Instance*> endpoint_intances;
  for (sta::Vertex* vertex : endpoints_) {
    sta::Instance* instance = network->instance(vertex->pin());
    if (instance) {
      endpoint_intances.insert(instance);
    }
  }

  std::vector<sta::Vertex*> result;
  for (sta::Vertex* vertex : cut_vertices) {
    if (!endpoint_intances.contains(network->instance(vertex->pin()))) {
      result.push_back(vertex);
    }
  }
  return result;
}

std::vector<sta::Net*> LogicExtractorFactory::ConvertIoPinsToNets(
    std::vector<sta::Pin*>& primary_io_pins)
{
  sta::dbNetwork* network = open_sta_->getDbNetwork();

  std::unordered_set<sta::Net*> primary_input_nets;
  primary_input_nets.reserve(primary_io_pins.size());
  for (sta::Pin* pin : primary_io_pins) {
    sta::Net* net = nullptr;
    // check if this pin is a terminal
    sta::Term* term = network->term(pin);
    if (term) {
      net = network->net(term);
    } else {
      net = network->net(pin);
    }

    if (!net) {
      logger_->error(utl::CUT,
                     48,
                     "primary input pin {} connected to null net",
                     network->name(pin));
    }

    primary_input_nets.insert(net);
  }

  std::vector<sta::Net*> result;
  result.insert(
      result.end(), primary_input_nets.begin(), primary_input_nets.end());
  return result;
}

std::vector<sta::Vertex*> LogicExtractorFactory::CollectCutVertices(
    AbcLibrary& abc_library)
{
  open_sta_->ensureGraph();
  open_sta_->ensureLevelized();

  std::vector<sta::Vertex*> cut_vertices = GetCutVertices(abc_library);
  // Dealing with constant cells 1/0 and disabled timing paths.
  cut_vertices = AddMissingVertices(cut_vertices, abc_library);
  return FilterVerticesOnEndpointCells(cut_vertices);
}

LogicCut LogicExtractorFactory::BuildCutOfVertices(
    std::vector<sta::Vertex*>& cut_vertices,
    const std::vector<sta::Vertex*>& endpoints,
    const std::unordered_set<sta::Vertex*>& endpoint_set)
{
  std::vector<sta::Pin*> primary_inputs
      = GetPrimaryInputs(cut_vertices, endpoint_set);
  std::vector<sta::Pin*> primary_outputs
      = GetPrimaryOutputs(cut_vertices, endpoints);
  sta::InstanceSet cut_instances = GetCutInstances(cut_vertices);

  // Remove primary outputs who are undriven. This can happen when a flop feeds
  // into another flop where the logic cone is essentially just a wire. Just
  // remove them.
  std::vector<sta::Pin*> filtered_primary_outputs
      = FilterUndrivenOutputs(primary_outputs, cut_instances);

  std::vector<sta::Net*> primary_input_nets
      = ConvertIoPinsToNets(primary_inputs);
  std::vector<sta::Net*> primary_output_nets
      = ConvertIoPinsToNets(filtered_primary_outputs);

  return LogicCut(std::move(primary_input_nets),
                  std::move(primary_output_nets),
                  std::move(cut_instances));
}

LogicCut LogicExtractorFactory::BuildLogicCut(AbcLibrary& abc_network)
{
  std::vector<sta::Vertex*> cut_vertices = CollectCutVertices(abc_network);
  const std::unordered_set<sta::Vertex*> endpoint_set(endpoints_.begin(),
                                                      endpoints_.end());
  return BuildCutOfVertices(cut_vertices, endpoints_, endpoint_set);
}

std::vector<LogicCut> LogicExtractorFactory::BuildLogicCuts(
    AbcLibrary& abc_library)
{
  std::vector<sta::Vertex*> cut_vertices = CollectCutVertices(abc_library);
  const std::unordered_set<sta::Vertex*> endpoint_set(endpoints_.begin(),
                                                      endpoints_.end());

  sta::dbNetwork* network = open_sta_->getDbNetwork();
  std::vector<LogicCut> cuts;
  if (!network->hasHierarchy() || cut_vertices.empty()) {
    cuts.push_back(BuildCutOfVertices(cut_vertices, endpoints_, endpoint_set));
    return cuts;
  }

  // The vertices of each module, with the modules in the order that the
  // search reached them.
  std::vector<std::vector<sta::Vertex*>> module_vertices;
  std::unordered_map<const sta::Instance*, size_t> module_index;
  for (sta::Vertex* vertex : cut_vertices) {
    const sta::Instance* parent
        = network->parent(network->instance(vertex->pin()));
    const auto [it, inserted]
        = module_index.try_emplace(parent, module_vertices.size());
    if (inserted) {
      module_vertices.emplace_back();
    }
    module_vertices[it->second].push_back(vertex);
  }

  // The endpoints that each module may drive: a cut looks at the net of
  // each of its endpoints.
  std::vector<std::vector<sta::Vertex*>> module_endpoints(
      module_vertices.size());
  for (sta::Vertex* endpoint : endpoints_) {
    // An endpoint with no net has no drivers.
    const sta::PinSet* drivers = network->drivers(endpoint->pin());
    if (drivers == nullptr) {
      continue;
    }
    std::unordered_set<size_t> driving_modules;
    for (const sta::Pin* driver : *drivers) {
      const sta::Instance* instance = network->instance(driver);
      if (instance == nullptr) {
        continue;
      }
      const auto module = module_index.find(network->parent(instance));
      if (module != module_index.end()
          && driving_modules.insert(module->second).second) {
        module_endpoints[module->second].push_back(endpoint);
      }
    }
  }

  cuts.reserve(module_vertices.size());
  for (size_t i = 0; i < module_vertices.size(); i++) {
    cuts.push_back(BuildCutOfVertices(
        module_vertices[i], module_endpoints[i], endpoint_set));
  }
  return cuts;
}

}  // namespace cut
