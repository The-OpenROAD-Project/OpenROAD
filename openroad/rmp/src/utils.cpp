// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-2026, The OpenROAD Authors

#include "utils.h"

#include <fcntl.h>

#include <map>
#include <memory>
#include <vector>

#include "aig/aig/aig.h"
#include "aig/gia/gia.h"
#include "base/abc/abc.h"
#include "cut/abc_library_factory.h"
#include "cut/logic_cut.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "utl/deleter.h"

namespace rmp {

utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> WrapUnique(abc::Abc_Ntk_t* ntk)
{
  return {ntk, &abc::Abc_NtkDelete};
}
utl::UniquePtrWithDeleter<abc::Aig_Man_t> WrapUnique(abc::Aig_Man_t* aig)
{
  return {aig, &abc::Aig_ManStop};
}
utl::UniquePtrWithDeleter<abc::Gia_Man_t> WrapUnique(abc::Gia_Man_t* gia)
{
  return {gia, &abc::Gia_ManStop};
}

// Adds input vertices of cells along the output edge of the module (i.e
// inputs of cells whose outputs drive module outputs), omitting clock inputs
static void AppendModuleCellInputsOnOutputEdge(sta::VertexSet& endpoints,
                                               sta::dbSta* sta,
                                               odb::dbModule* module)
{
  sta::dbNetwork* network = sta->getDbNetwork();

  // get output nets and pick input vertices of cells driving them
  for (odb::dbModBTerm* port : module->getModBTerms()) {
    if (port->getIoType() == odb::dbIoType::OUTPUT && port->getModNet()) {
      if (odb::dbNet* net = port->getModNet()->findRelatedNet()) {
        for (odb::dbITerm* iterm : net->getITerms()) {
          if (iterm->getInst()->getModule() == module
              && iterm->isOutputSignal()) {
            std::unique_ptr<sta::InstancePinIterator> pin_iter(
                network->pinIterator(network->dbToSta(iterm->getInst())));
            while (pin_iter->hasNext()) {
              sta::Pin* pin = pin_iter->next();
              if (network->direction(pin)->isInput()
                  && network->vertexId(pin)) {
                sta::Vertex* vertex
                    = network->graph()->vertex(network->vertexId(pin));
                if (!vertex->isRegClk()) {
                  endpoints.insert(vertex);
                }
              }
            }
          }
        }
      }
    }
  }
}

std::vector<sta::Vertex*> GetEndpoints(sta::dbSta* sta,
                                       rsz::Resizer* resizer,
                                       sta::Slack slack_threshold)
{
  std::vector<sta::Vertex*> result;

  sta::dbNetwork* network = sta->getDbNetwork();
  sta::VertexSet candidate_endpoints = sta->endpoints();
  // In hierarchical mode module ports have no endpoints; instead use inputs
  // of cells along the output edge of the module as endpoints.
  // This allows pulling more cells into the cut (without this in some
  // cases, e.g. module without DFFs, the cut would've been completely empty)
  if (network->hasHierarchy()) {
    for (odb::dbModule* module : network->block()->getModules()) {
      AppendModuleCellInputsOnOutputEdge(candidate_endpoints, sta, module);
    }
  }
  for (sta::Vertex* vertex : candidate_endpoints) {
    sta::Pin* pin = vertex->pin();
    const sta::PortDirection* direction = network->direction(vertex->pin());
    if (!direction->isInput()) {
      continue;
    }

    if (resizer != nullptr) {
      if (resizer->dontTouch(pin) || resizer->dontTouch(network->net(pin))
          || resizer->dontTouch(network->instance(pin))) {
        continue;
      }
    }

    const sta::Slack slack = sta->slack(vertex, sta::MinMax::max());

    if (slack < slack_threshold) {
      result.push_back(vertex);
    }
  }

  return result;
}

std::map<odb::dbModule*, std::vector<sta::Vertex*>, odb::ODBPtrLess>
AssignVerticesToModules(sta::dbNetwork* network,
                        const std::vector<sta::Vertex*>& vertices)
{
  std::map<odb::dbModule*, std::vector<sta::Vertex*>, odb::ODBPtrLess> result;

  for (auto vertex : vertices) {
    auto pin = vertex->pin();
    odb::dbITerm* iterm = nullptr;
    odb::dbBTerm* bterm = nullptr;
    odb::dbModITerm* moditerm = nullptr;
    network->staToDb(pin, iterm, bterm, moditerm);
    if (iterm) {
      result[iterm->getInst()->getModule()].push_back(vertex);
    }
  }

  return result;
}

}  // namespace rmp
