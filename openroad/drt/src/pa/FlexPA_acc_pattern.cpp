// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "db/infra/frTime.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frFig.h"
#include "db/obj/frInst.h"
#include "db/obj/frInstTerm.h"
#include "db/obj/frMPin.h"
#include "db/obj/frVia.h"
#include "distributed/PinAccessJobDescription.h"
#include "distributed/frArchive.h"
#include "frBaseTypes.h"
#include "frProfileTask.h"
#include "gc/FlexGC.h"
#include "makeGCOptions.h"
#include "odb/dbTransform.h"
#include "odb/geom.h"
#include "omp.h"
#include "openroad/dst/Distributed.h"
#include "pa/AbstractPAGraphics.h"
#include "pa/FlexPA.h"
#include "serialization.h"
#include "utl/exception.h"

namespace drt {

using utl::ThreadException;

namespace {

bool needsUpVia(const frAccessPoint* ap, const bool allow_planar)
{
  return ap->hasAccess(frDirEnum::U)
         && !(allow_planar && ap->hasPlanarAccess());
}

}  // namespace

void FlexPA::buildInstsSet()
{
  insts_set_.clear();
  std::set<frInst*> target_frinsts;
  for (auto inst : target_insts_) {
    target_frinsts.insert(design_->getTopBlock()->findInst(inst));
  }
  for (auto& inst : design_->getTopBlock()->getInsts()) {
    if (!target_insts_.empty()
        && target_frinsts.find(inst.get()) == target_frinsts.end()) {
      continue;
    }
    addToInstsSet(inst.get());
  }
}

void FlexPA::removeFromInstsSet(frInst* inst)
{
  // find then erase
  auto it = insts_set_.find(inst);
  bool found = it != insts_set_.end() && (*it) == inst;
  if (found) {
    insts_set_.erase(it);
  }
}

void FlexPA::addToInstsSet(frInst* inst)
{
  if (insts_set_.contains(inst)) {
    return;
  }
  if (!unique_insts_.hasUnique(inst)) {
    return;
  }
  if (!isStdCell(inst)) {
    return;
  }
  if (isSkipInst(inst)) {
    return;
  }
  insts_set_.insert(inst);
}

void FlexPA::prepPatternInst(frInst* unique_inst)
{
  // Try all-via access first; if no valid pattern exists, retry allowing
  // planar-capable access points to escape without an up-via. An access point
  // on every port of a term is preferred but not required, so the last
  // retries take one access point per term.
  for (const bool one_ap_per_term : {false, true}) {
    if (one_ap_per_term && !hasMultiPortTerm(unique_inst)) {
      break;
    }
    for (const bool allow_planar : {false, true}) {
      if (prepPatternInstHelper(
              unique_inst, true, allow_planar, one_ap_per_term)
          != 0) {
        return;
      }
      if (prepPatternInstHelper(
              unique_inst, false, allow_planar, one_ap_per_term)
          != 0) {
        return;
      }
    }
  }

  logger_->warn(DRT,
                87,
                "No valid pattern for unique instance {}, master is {}.",
                unique_inst->getName(),
                unique_inst->getMaster()->getName());
}

bool FlexPA::hasMultiPortTerm(frInst* unique_inst)
{
  const int pin_access_idx = unique_inst->getPinAccessIdx();
  for (auto& inst_term : unique_inst->getInstTerms()) {
    if (isSkipInstTerm(inst_term.get())) {
      continue;
    }
    int ports_with_aps = 0;
    for (auto& pin : inst_term->getTerm()->getPins()) {
      if (pin->getPinAccess(pin_access_idx)->getNumAccessPoints() > 0) {
        ports_with_aps++;
      }
    }
    if (ports_with_aps > 1) {
      return true;
    }
  }
  return false;
}

// the input inst must be unique instance
int FlexPA::prepPatternInstHelper(frInst* unique_inst,
                                  const bool use_x,
                                  const bool allow_planar,
                                  const bool one_ap_per_term)
{
  // Sorts steps by the average x or y of their access points.
  std::vector<std::pair<frCoord, PatternStep>> sorted_steps;
  auto add_step = [&](PatternStep&& step) {
    if (step.aps.empty()) {
      return;
    }
    double sum_coord = 0;
    for (const auto& [pin, access_point] : step.aps) {
      sum_coord += use_x ? access_point->getPoint().x()
                         : access_point->getPoint().y();
    }
    const int coord = static_cast<int>(std::round(sum_coord / step.aps.size()));
    sorted_steps.emplace_back(coord, std::move(step));
  };

  // TODO: add assert in case input inst is not unique inst
  int pin_access_idx = unique_inst->getPinAccessIdx();
  for (auto& inst_term : unique_inst->getInstTerms()) {
    if (isSkipInstTerm(inst_term.get())) {
      continue;
    }
    int n_aps = 0;
    PatternStep term_step{.inst_term = inst_term.get(), .aps = {}};
    for (auto& pin : inst_term->getTerm()->getPins()) {
      // container of access points
      PatternStep pin_step{.inst_term = inst_term.get(), .aps = {}};
      for (auto& access_point :
           pin->getPinAccess(pin_access_idx)->getAccessPoints()) {
        pin_step.aps.emplace_back(pin.get(), access_point.get());
      }
      n_aps += pin_step.aps.size();
      if (one_ap_per_term) {
        term_step.aps.insert(
            term_step.aps.end(), pin_step.aps.begin(), pin_step.aps.end());
      } else {
        add_step(std::move(pin_step));
      }
    }
    if (n_aps == 0 && !inst_term->getTerm()->getPins().empty()) {
      logger_->error(DRT,
                     86,
                     "Term {} ({}) does not have any access point.",
                     inst_term->getName(),
                     unique_inst->getMaster()->getName());
    }
    add_step(std::move(term_step));
  }
  std::ranges::sort(sorted_steps, [](const auto& lhs, const auto& rhs) {
    if (lhs.first != rhs.first) {
      return lhs.first < rhs.first;
    }
    const frMPin* lhs_pin = lhs.second.aps.front().first;
    const frMPin* rhs_pin = rhs.second.aps.front().first;
    if (lhs_pin->getId() != rhs_pin->getId()) {
      return lhs_pin->getId() < rhs_pin->getId();
    }
    return lhs.second.inst_term->getId() < rhs.second.inst_term->getId();
  });

  std::vector<PatternStep> steps;
  steps.reserve(sorted_steps.size());
  for (auto& [coord, step] : sorted_steps) {
    steps.push_back(std::move(step));
  }

  return genPatterns(unique_inst, steps, allow_planar);
}

int FlexPA::genPatterns(frInst* unique_inst,
                        const std::vector<PatternStep>& steps,
                        const bool allow_planar)
{
  if (steps.empty()) {
    return -1;
  }

  int max_access_point_size = 0;
  for (const PatternStep& step : steps) {
    max_access_point_size
        = std::max(max_access_point_size, static_cast<int>(step.aps.size()));
  }
  if (max_access_point_size == 0) {
    return 0;
  }

  // moved for mt
  std::set<std::vector<int>> inst_access_patterns;
  std::set<std::pair<int, int>> used_access_points;
  std::set<std::pair<int, int>> viol_access_points;
  int num_valid_pattern = 0;

  num_valid_pattern += FlexPA::genPatternsHelper(unique_inst,
                                                 steps,
                                                 inst_access_patterns,
                                                 used_access_points,
                                                 viol_access_points,
                                                 max_access_point_size,
                                                 allow_planar);
  // try reverse order if no valid pattern
  if (num_valid_pattern == 0) {
    auto reversed_steps = steps;
    std::ranges::reverse(reversed_steps);

    num_valid_pattern += FlexPA::genPatternsHelper(unique_inst,
                                                   reversed_steps,
                                                   inst_access_patterns,
                                                   used_access_points,
                                                   viol_access_points,
                                                   max_access_point_size,
                                                   allow_planar);
  }

  return num_valid_pattern;
}

int FlexPA::genPatternsHelper(frInst* unique_inst,
                              const std::vector<PatternStep>& steps,
                              std::set<std::vector<int>>& inst_access_patterns,
                              std::set<std::pair<int, int>>& used_access_points,
                              std::set<std::pair<int, int>>& viol_access_points,
                              const int max_access_point_size,
                              const bool allow_planar)
{
  int num_node = (steps.size() + 2) * max_access_point_size;
  int num_edge = num_node * max_access_point_size;
  int num_valid_pattern = 0;

  std::vector<std::vector<std::unique_ptr<FlexDPNode>>> nodes(steps.size() + 2);
  std::vector<int> vio_edge(num_edge, -1);

  genPatternsInit(nodes,
                  steps,
                  inst_access_patterns,
                  used_access_points,
                  viol_access_points);

  for (int i = 0; i < router_cfg_->ACCESS_PATTERN_END_ITERATION_NUM; i++) {
    genPatternsReset(nodes, steps);
    genPatternsPerform(unique_inst,
                       nodes,
                       steps,
                       vio_edge,
                       used_access_points,
                       viol_access_points,
                       max_access_point_size,
                       allow_planar);
    bool is_valid = false;
    if (genPatternsCommit(unique_inst,
                          nodes,
                          steps,
                          is_valid,
                          inst_access_patterns,
                          used_access_points,
                          viol_access_points,
                          max_access_point_size,
                          allow_planar)) {
      if (is_valid) {
        num_valid_pattern++;
      } else {
      }
    } else {
      break;
    }
  }
  return num_valid_pattern;
}

// init dp node array for valid access points
void FlexPA::genPatternsInit(
    std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps,
    std::set<std::vector<int>>& inst_access_patterns,
    std::set<std::pair<int, int>>& used_access_points,
    std::set<std::pair<int, int>>& viol_access_points)
{
  // clear temp storage and flag
  inst_access_patterns.clear();
  used_access_points.clear();
  viol_access_points.clear();

  // init virtual nodes
  const int source_node_idx = steps.size() + 1;
  nodes[source_node_idx] = std::vector<std::unique_ptr<FlexDPNode>>(1);
  nodes[source_node_idx][0] = std::make_unique<FlexDPNode>();
  FlexDPNode* source_node = nodes[source_node_idx][0].get();
  source_node->setNodeCost(0);
  source_node->setIdx({steps.size() + 1, 0});
  source_node->setPathCost(0);
  source_node->setAsSource();

  const int sink_node_idx = steps.size();
  nodes[sink_node_idx] = std::vector<std::unique_ptr<FlexDPNode>>(1);
  nodes[sink_node_idx][0] = std::make_unique<FlexDPNode>();
  FlexDPNode* sink_node = nodes[sink_node_idx][0].get();
  sink_node->setNodeCost(0);
  sink_node->setIdx({steps.size(), 0});
  sink_node->setAsSink();
  // init pin nodes
  int pin_idx = 0;
  int ap_idx = 0;
  for (const PatternStep& step : steps) {
    ap_idx = 0;
    nodes[pin_idx] = std::vector<std::unique_ptr<FlexDPNode>>(step.aps.size());
    for (const auto& candidate : step.aps) {
      nodes[pin_idx][ap_idx] = std::make_unique<FlexDPNode>();
      nodes[pin_idx][ap_idx]->setIdx({pin_idx, ap_idx});
      nodes[pin_idx][ap_idx]->setNodeCost(candidate.second->getCost());
      ap_idx++;
    }
    pin_idx++;
  }
}

void FlexPA::genPatternsReset(
    std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps)
{
  for (auto& pin_nodes : nodes) {
    for (auto& node : pin_nodes) {
      node->setPathCost(std::numeric_limits<int>::max());
      node->setPrevNode(nullptr);
    }
  }

  FlexDPNode* source_node = nodes[steps.size() + 1][0].get();
  source_node->setNodeCost(0);
  source_node->setPathCost(0);

  FlexDPNode* sink_node = nodes[steps.size()][0].get();
  sink_node->setNodeCost(0);
}

bool FlexPA::genPatternsGC(
    const std::set<frBlockObject*>& target_objs,
    const std::vector<std::pair<frConnFig*, frBlockObject*>>& objs,
    const PatternType pattern_type,
    // NOLINTNEXTLINE(readability-non-const-parameter)
    std::set<frBlockObject*>* owners)
{
  if (objs.empty()) {
    if (router_cfg_->VERBOSE > 1) {
      logger_->warn(DRT, 89, "genPattern_gc objs empty.");
    }
    return true;
  }

  drc::FlexGCWorker design_rule_checker(
      getTech(), logger_, makeGCOptions(*router_cfg_));
  design_rule_checker.setIgnoreMinArea();
  design_rule_checker.setIgnoreRectMinStep();
  design_rule_checker.setIgnoreLongSideEOL();
  design_rule_checker.setIgnoreCornerSpacing();

  frCoord llx = std::numeric_limits<frCoord>::max();
  frCoord lly = std::numeric_limits<frCoord>::max();
  frCoord urx = std::numeric_limits<frCoord>::min();
  frCoord ury = std::numeric_limits<frCoord>::min();
  for (auto& [connFig, owner] : objs) {
    odb::Rect bbox = connFig->getBBox();
    llx = std::min(llx, bbox.xMin());
    lly = std::min(lly, bbox.yMin());
    urx = std::max(urx, bbox.xMax());
    ury = std::max(ury, bbox.yMax());
  }
  const odb::Rect ext_box(llx - 3000, lly - 3000, urx + 3000, ury + 3000);
  design_rule_checker.setExtBox(ext_box);
  design_rule_checker.setDrcBox(ext_box);

  design_rule_checker.setTargetObjs(target_objs);
  if (target_objs.empty()) {
    design_rule_checker.setIgnoreDB();
  }
  design_rule_checker.initPA0(getDesign());
  for (auto& [connFig, owner] : objs) {
    design_rule_checker.addPAObj(connFig, owner);
  }
  design_rule_checker.initPA1();
  design_rule_checker.main();

  const bool no_drv = design_rule_checker.getMarkers().empty();
  if (owners) {
    for (auto& marker : design_rule_checker.getMarkers()) {
      for (auto& src : marker->getSrcs()) {
        owners->insert(src);
      }
    }
  }
  if (graphics_) {
    graphics_->setObjsAndMakers(
        objs, design_rule_checker.getMarkers(), pattern_type);
  }
  return no_drv;
}

void FlexPA::genPatternsPerform(
    frInst* unique_inst,
    std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps,
    std::vector<int>& vio_edges,
    const std::set<std::pair<int, int>>& used_access_points,
    const std::set<std::pair<int, int>>& viol_access_points,
    const int max_access_point_size,
    const bool allow_planar)
{
  const int source_node_idx = steps.size() + 1;
  for (int curr_pin_idx = 0; curr_pin_idx <= std::ssize(steps);
       curr_pin_idx++) {
    const int prev_pin_idx
        = curr_pin_idx > 0 ? curr_pin_idx - 1 : source_node_idx;
    const int num_curr_nodes = static_cast<int>(nodes[curr_pin_idx].size());
    for (int curr_acc_point_idx = 0; curr_acc_point_idx < num_curr_nodes;
         curr_acc_point_idx++) {
      FlexDPNode* curr_node = nodes[curr_pin_idx][curr_acc_point_idx].get();
      if (curr_node->getNodeCost() == std::numeric_limits<int>::max()) {
        continue;
      }
      relaxDPNodeWithLowerBound(
          nodes[prev_pin_idx],
          curr_node,
          [&](int /*prev_idx*/, FlexDPNode* prev_node) {
            return getEdgeCost(unique_inst,
                               prev_node,
                               curr_node,
                               steps,
                               vio_edges,
                               used_access_points,
                               viol_access_points,
                               max_access_point_size,
                               allow_planar,
                               /*lower_bound=*/true);
          },
          [&](FlexDPNode* prev_node) {
            return getEdgeCost(unique_inst,
                               prev_node,
                               curr_node,
                               steps,
                               vio_edges,
                               used_access_points,
                               viol_access_points,
                               max_access_point_size,
                               allow_planar,
                               /*lower_bound=*/false);
          });
    }
  }
}

int FlexPA::getEdgeCost(frInst* unique_inst,
                        FlexDPNode* prev_node,
                        FlexDPNode* curr_node,
                        const std::vector<PatternStep>& steps,
                        std::vector<int>& vio_edges,
                        const std::set<std::pair<int, int>>& used_access_points,
                        const std::set<std::pair<int, int>>& viol_access_points,
                        const int max_access_point_size,
                        const bool allow_planar,
                        const bool lower_bound)
{
  auto [prev_pin_idx, prev_acc_point_idx] = prev_node->getIdx();
  auto [curr_pin_idx, curr_acc_point_idx] = curr_node->getIdx();

  if (viol_access_points.contains(prev_node->getIdx())
      || viol_access_points.contains(curr_node->getIdx())) {
    return kViolationCost;
  }

  if (prev_node->isSource() || curr_node->isSink()) {
    return 0;
  }

  bool has_vio = false;
  // check if the edge has been calculated
  int edge_idx = getFlatEdgeIdx(prev_pin_idx,
                                prev_acc_point_idx,
                                curr_acc_point_idx,
                                max_access_point_size);

  // vio_edges caches whether a pair of aps have violations between themselves.
  // -1: No cache exists
  // 0: Already cached as no violation
  // 1: Already caches as having a violation

  // Edge cached as having a violation
  if (vio_edges[edge_idx] == 1) {
    return kViolationCost;
  }

  // Violation status of the edge is not cached, has to be calculated
  if (!lower_bound && vio_edges[edge_idx] == -1) {
    odb::dbTransform xform = unique_inst->getNoRotationTransform();
    // check DRC
    std::vector<std::pair<frConnFig*, frBlockObject*>> objs;
    frInstTerm* inst_term_1 = steps[prev_pin_idx].inst_term;
    const auto target_obj = inst_term_1->getInst();
    const frAccessPoint* ap_1
        = steps[prev_pin_idx].aps[prev_acc_point_idx].second;
    std::unique_ptr<frVia> via1;
    if (needsUpVia(ap_1, allow_planar)) {
      odb::Point pt1(ap_1->getPoint());
      xform.apply(pt1);
      via1 = std::make_unique<frVia>(ap_1->getViaDef(), pt1);
      via1->setOrigin(pt1);
      if (inst_term_1->hasNet()) {
        objs.emplace_back(via1.get(), inst_term_1->getNet());
      } else {
        objs.emplace_back(via1.get(), inst_term_1);
      }
    }

    frInstTerm* inst_term_2 = steps[curr_pin_idx].inst_term;
    const frAccessPoint* ap_2
        = steps[curr_pin_idx].aps[curr_acc_point_idx].second;
    std::unique_ptr<frVia> via2;
    if (needsUpVia(ap_2, allow_planar)) {
      odb::Point pt2(ap_2->getPoint());
      xform.apply(pt2);
      via2 = std::make_unique<frVia>(ap_2->getViaDef(), pt2);
      if (inst_term_2->hasNet()) {
        objs.emplace_back(via2.get(), inst_term_2->getNet());
      } else {
        objs.emplace_back(via2.get(), inst_term_2);
      }
    }

    has_vio = !genPatternsGC({target_obj}, objs, Edge);
    vio_edges[edge_idx] = has_vio;
    if (has_vio) {
      return kViolationCost;
    }

    // check one more back
    if (prev_node->hasPrevNode()) {
      auto prev_prev_node = prev_node->getPrevNode();
      auto [prev_prev_pin_idx, prev_prev_acc_point_idx]
          = prev_prev_node->getIdx();
      if (!prev_prev_node->isSource()) {
        frInstTerm* inst_term_3 = steps[prev_prev_pin_idx].inst_term;
        const frAccessPoint* ap_3
            = steps[prev_prev_pin_idx].aps[prev_prev_acc_point_idx].second;
        std::unique_ptr<frVia> via3;
        if (needsUpVia(ap_3, allow_planar)) {
          odb::Point pt3(ap_3->getPoint());
          xform.apply(pt3);
          via3 = std::make_unique<frVia>(ap_3->getViaDef(), pt3);
          if (inst_term_3->hasNet()) {
            objs.emplace_back(via3.get(), inst_term_3->getNet());
          } else {
            objs.emplace_back(via3.get(), inst_term_3);
          }
        }

        if (!genPatternsGC({target_obj}, objs, Edge)) {
          return kViolationCost;
        }
      }
    }
  }

  if ((prev_pin_idx == 0 && used_access_points.contains(prev_node->getIdx()))
      || (curr_pin_idx == std::ssize(steps) - 1
          && used_access_points.contains(curr_node->getIdx()))) {
    return lower_bound ? std::min(kRepeatedApCost, kViolationCost)
                       : kRepeatedApCost;
  }

  const int prev_node_cost = prev_node->getNodeCost();
  const int curr_node_cost = curr_node->getNodeCost();
  const int edge_cost = prev_node_cost + curr_node_cost;
  return lower_bound ? std::min(edge_cost, kViolationCost) : edge_cost;
}

std::vector<int> FlexPA::extractAccessPatternFromNodes(
    frInst* inst,
    const std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps,
    std::set<std::pair<int, int>>& used_access_points)
{
  std::vector<int> access_pattern(steps.size(), -1);

  const FlexDPNode* source_node = nodes[steps.size() + 1][0].get();
  const FlexDPNode* sink_node = nodes[steps.size()][0].get();

  FlexDPNode* curr_node = sink_node->getPrevNode();

  while (curr_node != source_node) {
    if (!curr_node) {
      logger_->error(DRT,
                     90,
                     "Valid access pattern not found for inst {}({}).",
                     inst->getName(),
                     inst->getMaster()->getName());
    }

    auto [curr_pin_idx, curr_acc_point_idx] = curr_node->getIdx();
    access_pattern[curr_pin_idx] = curr_acc_point_idx;
    used_access_points.insert({curr_pin_idx, curr_acc_point_idx});

    curr_node = curr_node->getPrevNode();
  }
  return access_pattern;
}

bool FlexPA::genPatternsCommit(
    frInst* unique_inst,
    const std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps,
    bool& is_valid,
    std::set<std::vector<int>>& inst_access_patterns,
    std::set<std::pair<int, int>>& used_access_points,
    std::set<std::pair<int, int>>& viol_access_points,
    const int max_access_point_size,
    const bool allow_planar)
{
  std::vector<int> access_pattern = extractAccessPatternFromNodes(
      unique_inst, nodes, steps, used_access_points);
  // not a new access pattern
  if (inst_access_patterns.contains(access_pattern)) {
    return false;
  }

  inst_access_patterns.insert(access_pattern);
  // create new access pattern and push to uniqueInstances
  auto pin_access_pattern = std::make_unique<FlexPinAccessPattern>();
  std::map<frMPin*, frAccessPoint*> pin_to_access_point;
  // check DRC for the whole pattern
  std::vector<std::pair<frConnFig*, frBlockObject*>> objs;
  std::vector<std::unique_ptr<frVia>> temp_vias;
  frInst* target_obj = nullptr;
  for (int pin_idx = 0; pin_idx < std::ssize(steps); pin_idx++) {
    auto acc_point_idx = access_pattern[pin_idx];
    frInstTerm* inst_term = steps[pin_idx].inst_term;
    const auto& [pin, access_point] = steps[pin_idx].aps[acc_point_idx];
    target_obj = unique_inst;
    pin_to_access_point[pin] = access_point;

    // add objs
    std::unique_ptr<frVia> via;
    if (needsUpVia(access_point, allow_planar)) {
      via = std::make_unique<frVia>(access_point->getViaDef());
      auto rvia = via.get();
      temp_vias.push_back(std::move(via));

      odb::dbTransform xform = unique_inst->getNoRotationTransform();
      odb::Point pt(access_point->getPoint());
      xform.apply(pt);
      rvia->setOrigin(pt);
      if (inst_term->hasNet()) {
        objs.emplace_back(rvia, inst_term->getNet());
      } else {
        objs.emplace_back(rvia, inst_term);
      }
    }
  }

  frAccessPoint* left_access_point = nullptr;
  frAccessPoint* right_access_point = nullptr;
  frCoord left_pt = std::numeric_limits<frCoord>::max();
  frCoord right_pt = std::numeric_limits<frCoord>::min();

  for (auto& inst_term : unique_inst->getInstTerms()) {
    if (isSkipInstTerm(inst_term.get())) {
      continue;
    }
    uint64_t n_no_ap_pins = 0;
    for (auto& pin : inst_term->getTerm()->getPins()) {
      if (!pin_to_access_point.contains(pin.get())) {
        n_no_ap_pins++;
        pin_access_pattern->addAccessPoint(nullptr);
      } else {
        const auto& ap = pin_to_access_point[pin.get()];
        const odb::Point tmpPt = ap->getPoint();
        if (tmpPt.x() < left_pt) {
          left_access_point = ap;
          left_pt = tmpPt.x();
        }
        if (tmpPt.x() > right_pt) {
          right_access_point = ap;
          right_pt = tmpPt.x();
        }
        pin_access_pattern->addAccessPoint(ap);
      }
    }
    if (n_no_ap_pins == inst_term->getTerm()->getPins().size()) {
      logger_->error(DRT,
                     91,
                     "{} does not have valid access points.",
                     inst_term->getName());
    }
  }
  pin_access_pattern->setBoundaryAP(true, left_access_point);
  pin_access_pattern->setBoundaryAP(false, right_access_point);

  std::set<frBlockObject*> owners;
  if (target_obj != nullptr
      && genPatternsGC({target_obj}, objs, Commit, &owners)) {
    pin_access_pattern->updateCost();
    unique_inst_patterns_.at(unique_insts_.getUniqueClass(unique_inst))
        .push_back(std::move(pin_access_pattern));
    // genPatternsPrint(nodes, steps);
    is_valid = true;
  } else {
    for (int pin_idx = 0; pin_idx < std::ssize(steps); pin_idx++) {
      auto acc_pattern_idx = access_pattern[pin_idx];
      auto inst_term = steps[pin_idx].inst_term;
      frBlockObject* owner = inst_term;
      if (inst_term->hasNet()) {
        owner = inst_term->getNet();
      }
      if (owners.contains(owner)) {
        viol_access_points.insert({pin_idx, acc_pattern_idx});  // idx ;
      }
    }
  }

  // new access pattern
  return true;
}

void FlexPA::genPatternsPrintDebug(
    std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps)
{
  FlexDPNode* sink_node = nodes[steps.size() + 1][0].get();
  FlexDPNode* curr_node = sink_node;
  int pin_cnt = steps.size();

  odb::dbTransform xform;
  frInstTerm* inst_term = steps[0].inst_term;
  if (inst_term) {
    frInst* unique_inst = inst_term->getInst();
    xform = unique_inst->getNoRotationTransform();
  }

  std::cout << "failed pattern:";

  double dbu = getDesign()->getTopBlock()->getDBUPerUU();
  while (curr_node->hasPrevNode()) {
    // non-virtual node
    if (pin_cnt != std::ssize(steps)) {
      frInstTerm* inst_term = steps[pin_cnt].inst_term;
      std::cout << " " << inst_term->getTerm()->getName();
      auto [curr_pin_idx, curr_acc_point_idx] = curr_node->getIdx();
      odb::Point pt(steps[pin_cnt].aps[curr_acc_point_idx].second->getPoint());
      xform.apply(pt);
      std::cout << " (" << pt.x() / dbu << ", " << pt.y() / dbu << ")";
    }

    curr_node = curr_node->getPrevNode();
    pin_cnt--;
  }
  std::cout << std::endl;
  if (pin_cnt != -1) {
    logger_->error(DRT, 277, "Valid access pattern not found.");
  }
}

void FlexPA::genPatternsPrint(
    std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
    const std::vector<PatternStep>& steps)
{
  FlexDPNode* sink_node = nodes[steps.size() + 1][0].get();
  FlexDPNode* curr_node = sink_node;
  int pin_cnt = steps.size();

  std::cout << "new pattern\n";

  while (curr_node->hasPrevNode()) {
    // non-virtual node
    if (pin_cnt != std::ssize(steps)) {
      frInstTerm* inst_term = steps[pin_cnt].inst_term;
      auto unique_inst = inst_term->getInst();
      auto [curr_pin_idx, curr_acc_point_idx] = curr_node->getIdx();
      const frAccessPoint* access_point
          = steps[pin_cnt].aps[curr_acc_point_idx].second;
      std::unique_ptr<frVia> via
          = std::make_unique<frVia>(access_point->getViaDef());
      odb::Point pt(access_point->getPoint());
      std::cout << " gccleanvia " << unique_inst->getMaster()->getName() << " "
                << inst_term->getTerm()->getName() << " "
                << via->getViaDef()->getName() << " " << pt.x() << " " << pt.y()
                << " " << unique_inst->getOrient().getString() << "\n";
    }

    curr_node = curr_node->getPrevNode();
    pin_cnt--;
  }
  if (pin_cnt != -1) {
    logger_->error(DRT, 278, "Valid access pattern not found.");
  }
}

// get flat edge index
int FlexPA::getFlatEdgeIdx(const int prev_idx_1,
                           const int prev_idx_2,
                           const int curr_idx_2,
                           const int idx_2_dim)
{
  return ((prev_idx_1 + 1) * idx_2_dim + prev_idx_2) * idx_2_dim + curr_idx_2;
}

}  // namespace drt
