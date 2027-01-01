// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Compare.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fsv/NetWindow.h"
#include "fsv/Scene.h"
#include "fsv/Solver.h"
#include "fsv/Stack.h"
#include "odb/db.h"

namespace pex {

namespace {

// The total and the couplings by net name that extraction left on a net.
struct Extracted
{
  double total = 0;
  std::map<std::string, double> couplings;
};

Extracted extracted(odb::dbNet* net)
{
  Extracted result;
  for (odb::dbCapNode* node : net->getCapNodes()) {
    result.total += node->getCapacitance(0);
    for (odb::dbCCSeg* coupling_seg : node->getCCSegs()) {
      uint32_t unused;
      odb::dbNet* other = coupling_seg->getTheOtherCapn(node, unused)->getNet();
      result.total += coupling_seg->getCapacitance(0);
      result.couplings[other->getName()] += coupling_seg->getCapacitance(0);
    }
  }
  return result;
}

}  // namespace

CompareScore score(const std::vector<NetComparison>& nets, const double floor)
{
  assert(!nets.empty());
  CompareScore result;
  std::vector<double> errors;
  for (const NetComparison& comparison : nets) {
    assert(comparison.fsv_total > 0);
    const double off = std::abs(comparison.pex_total - comparison.fsv_total);
    const double error = std::abs((comparison.pex_total - comparison.fsv_total)
                                  / comparison.fsv_total);
    errors.push_back(error);
    result.totals++;
    result.totals_relative += error <= 0.05 ? 1 : 0;
    result.totals_accurate += error <= 0.05 || off <= floor ? 1 : 0;
    for (const NetComparison::Coupling& coupling : comparison.couplings) {
      const double coupling_off = std::abs(coupling.pex - coupling.fsv);
      const bool close = coupling_off <= 0.2 * coupling.fsv;
      result.couplings++;
      result.couplings_relative += close ? 1 : 0;
      result.couplings_accurate += close || coupling_off <= floor ? 1 : 0;
    }
  }
  std::ranges::sort(errors);
  result.p90 = errors[std::max(
      0, static_cast<int>(std::ceil(0.9 * errors.size())) - 1)];
  return result;
}

std::vector<odb::dbNet*> sampleNets(odb::dbBlock* block, const int count)
{
  std::vector<odb::dbNet*> extracted;
  for (odb::dbNet* net : block->getNets()) {
    if (net->isRCgraph()) {
      extracted.push_back(net);
    }
  }
  if (std::cmp_greater_equal(count, extracted.size())) {
    return extracted;
  }
  std::vector<odb::dbNet*> result;
  result.reserve(count);
  for (int i = 0; i < count; i++) {
    result.push_back(extracted[(i * extracted.size()) / count]);
  }
  return result;
}

std::vector<NetComparison> compareWithFsv(odb::dbBlock* block,
                                          const fsv::Stack& stack,
                                          const std::vector<odb::dbNet*>& nets,
                                          const CompareOptions& options)
{
  const fsv::LayerExtent extent = [&](const std::string_view layer) {
    const fsv::Stack::Layer stack_layer = stack.layer(layer);
    if (!stack_layer.valid()) {
      throw std::invalid_argument("the stack has no layer "
                                  + std::string(layer));
    }
    const fsv::Stack::ZExtent z_extent = stack.zExtent(stack_layer);
    return std::make_pair(z_extent.bottom, z_extent.top);
  };
  fsv::SolverOptions solver_options;
  solver_options.threads = options.threads;
  fsv::Solver solver(solver_options);
  fsv::SolveOptions solve_options;
  solve_options.tol_total = options.tol;
  std::vector<NetComparison> result;
  for (odb::dbNet* net : nets) {
    if (!net->isRCgraph()) {
      throw std::invalid_argument("net " + net->getName()
                                  + " has no parasitics");
    }
    const fsv::NetWindow window = fsv::readNetWindow(
        block,
        {net},
        extent,
        {.halo = options.halo, .margin = -1, .pins_as_context = true});
    const fsv::Scene scene(window.geometry, stack);
    const int master = window.targets.front();
    const int pins = window.pins.front();
    const fsv::CapRow row = solver.solve(scene, master, solve_options);
    const Extracted pex = extracted(net);
    NetComparison comparison;
    comparison.net = net->getName();
    // The pins are at the net's potential: what couples to them is not
    // the routing's.
    comparison.fsv_total = row.total() - (pins < 0 ? 0 : row.coupling(pins));
    comparison.fsv_sigma = row.sigma[master];
    comparison.pex_total = pex.total;
    for (int window_net = 0; window_net < window.geometry.netCount();
         window_net++) {
      if (window_net == master || window_net == pins
          || window.geometry.grounded(window_net)
          || row.coupling(window_net) < 0.05 * comparison.fsv_total) {
        continue;
      }
      const std::string& name = window.geometry.netName(window_net);
      odb::dbNet* other = block->findNet(name.c_str());
      if (other == nullptr || other->getSigType().isSupply()) {
        continue;
      }
      const auto it = pex.couplings.find(name);
      comparison.couplings.push_back({
          .net = name,
          .fsv = row.coupling(window_net),
          .pex = it == pex.couplings.end() ? 0 : it->second,
      });
    }
    result.push_back(std::move(comparison));
  }
  return result;
}

}  // namespace pex
