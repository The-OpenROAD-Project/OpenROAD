// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "policy/hold/HoldSetupGuard.hh"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "move/HoldBufferCandidate.hh"
#include "move/MoveCandidate.hh"
#include "odb/db.h"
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
#include "sta/Scene.hh"

namespace rsz {

namespace {

// Floating-point slack comparison noise floor (~1 fs).
constexpr float kSlackNoise = 1.0e-15f;

}  // namespace

void HoldSetupGuard::init(Resizer& resizer,
                          const float setup_margin,
                          const bool enabled)
{
  resizer_ = &resizer;
  setup_margin_ = setup_margin;
  enabled_ = enabled;
  senses_.clear();
  if (!enabled_) {
    return;
  }
  senses_.push_back({.scene = nullptr});
  const sta::SceneSeq& scenes = resizer_->sta()->scenes();
  if (scenes.size() > 1) {
    senses_.reserve(1 + scenes.size());
    for (sta::Scene* scene : scenes) {
      senses_.push_back({.scene = scene});
    }
  }
}

bool HoldSetupGuard::wnsKept(const sta::Slack now_ws,
                             const sta::Slack base_ws,
                             const float margin)
{
  const float floor = std::min(sta::delayAsFloat(base_ws), margin);
  return !sta::fuzzyLess(sta::delayAsFloat(now_ws) + kSlackNoise, floor);
}

bool HoldSetupGuard::tnsKept(const sta::Slack now_tns,
                             const sta::Slack base_tns)
{
  return !sta::fuzzyLess(sta::delayAsFloat(now_tns) + kSlackNoise,
                         sta::delayAsFloat(base_tns));
}

HoldSetupGuard::SenseQor HoldSetupGuard::measureSense(
    const sta::Scene* scene) const
{
  sta::dbSta* sta = resizer_->sta();
  const sta::MinMax* max_mm = sta::MinMax::max();
  if (scene == nullptr) {
    return {
        .wns = sta->worstSlack(max_mm),
        .tns = sta->totalNegativeSlack(max_mm),
    };
  }
  sta::Slack ws = 0.0f;
  sta::Vertex* worst_vertex = nullptr;
  sta->worstSlack(const_cast<sta::Scene*>(scene), max_mm, ws, worst_vertex);
  return {
      .wns = ws,
      .tns = sta->totalNegativeSlack(const_cast<sta::Scene*>(scene), max_mm),
  };
}

std::vector<HoldSetupGuard::SenseQor> HoldSetupGuard::measureAll() const
{
  std::vector<SenseQor> now;
  now.reserve(senses_.size());
  for (const SenseState& sense : senses_) {
    now.push_back(measureSense(sense.scene));
  }
  return now;
}

bool HoldSetupGuard::allKept(const std::vector<SenseQor>& now) const
{
  for (size_t i = 0; i < senses_.size(); ++i) {
    if (!wnsKept(now[i].wns, senses_[i].base_wns, setup_margin_)
        || !tnsKept(now[i].tns, senses_[i].base_tns)) {
      return false;
    }
  }
  return true;
}

void HoldSetupGuard::captureBaseline()
{
  if (!enabled_) {
    return;
  }
  resizer_->sta()->findRequireds();
  for (SenseState& sense : senses_) {
    const SenseQor qor = measureSense(sense.scene);
    sense.base_wns = qor.wns;
    sense.base_tns = qor.tns;
  }
  savePreBatchEndpoints();
}

sta::Slack HoldSetupGuard::vertexSetupSlack(sta::Vertex* vertex,
                                            const SenseState& sense) const
{
  return vertexCachedSlack(
      vertex, sense.scene, sta::MinMax::max(), nullptr, resizer_->staState());
}

const sta::Path* HoldSetupGuard::worstSetupPath(sta::Vertex* endpoint,
                                                const sta::Scene* scene) const
{
  sta::dbSta* sta = resizer_->sta();
  const sta::MinMax* max_mm = sta::MinMax::max();
  if (scene == nullptr) {
    return sta->vertexWorstSlackPath(endpoint, max_mm);
  }
  const sta::StaState* state = resizer_->staState();
  const sta::Path* worst_path = nullptr;
  sta::Slack worst_slack = sta::INF;
  sta::VertexPathIterator path_iter(endpoint, scene, max_mm, nullptr, state);
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    const sta::Slack slack = path->slack(state);
    if (worst_path == nullptr || sta::delayLess(slack, worst_slack, state)) {
      worst_slack = slack;
      worst_path = path;
    }
  }
  return worst_path;
}

std::vector<sta::Vertex*> HoldSetupGuard::sortedEndpoints() const
{
  sta::dbSta* sta = resizer_->sta();
  sta::Graph* graph = resizer_->graph();
  std::vector<sta::Vertex*> ordered(sta->endpoints().begin(),
                                    sta->endpoints().end());
  std::ranges::sort(ordered, [graph](sta::Vertex* a, sta::Vertex* b) {
    return graph->id(a) < graph->id(b);
  });
  return ordered;
}

void HoldSetupGuard::savePreBatchEndpoints()
{
  for (SenseState& sense : senses_) {
    sense.pre_batch_slacks.clear();
  }
  if (!enabled_ || senses_.empty()) {
    return;
  }
  sta::dbSta* sta = resizer_->sta();
  const sta::MinMax* max_mm = sta::MinMax::max();
  if (sta::delayAsFloat(sta->totalNegativeSlack(max_mm)) >= 0.0f) {
    return;
  }

  sta->findRequireds();
  // senses_[0] is the global sense (min across all scenes): evaluate it first
  // so setup-clean endpoints skip per-scene scans, then collect all negative
  // per-scene slacks in one VertexPathIterator pass.
  std::vector<size_t> scene_to_sense;
  bool has_neg_scenes = false;
  for (size_t i = 1; i < senses_.size(); ++i) {
    if (sta::delayAsFloat(measureSense(senses_[i].scene).tns) < 0.0f) {
      const size_t scene_idx = senses_[i].scene->index();
      if (scene_idx >= scene_to_sense.size()) {
        scene_to_sense.resize(scene_idx + 1, 0);
      }
      scene_to_sense[scene_idx] = i;
      has_neg_scenes = true;
    }
  }

  const sta::StaState* state = resizer_->staState();
  std::vector<sta::Slack> scene_min(senses_.size(), sta::INF);
  std::vector<size_t> touched_senses;
  for (sta::Vertex* ep : sta->endpoints()) {
    const sta::Slack global_slack = vertexSetupSlack(ep, senses_[0]);
    const float global_f = sta::delayAsFloat(global_slack);
    if (sta::delayInf(global_slack, sta) || global_f >= 0.0f) {
      continue;
    }
    const sta::Pin* pin = ep->pin();
    senses_[0].pre_batch_slacks[pin] = global_f;
    if (!has_neg_scenes) {
      continue;
    }
    touched_senses.clear();
    sta::VertexPathIterator path_iter(ep, nullptr, max_mm, nullptr, state);
    while (path_iter.hasNext()) {
      const sta::Path* path = path_iter.next();
      const size_t sidx = path->scene(state)->index();
      if (sidx >= scene_to_sense.size() || scene_to_sense[sidx] == 0) {
        continue;
      }
      const sta::Slack slack = path->slack(state);
      if (sta::delayInf(slack, sta) || sta::delayAsFloat(slack) >= 0.0f) {
        continue;
      }
      const size_t sense_idx = scene_to_sense[sidx];
      if (sta::delayInf(scene_min[sense_idx], sta)) {
        touched_senses.push_back(sense_idx);
      }
      if (sta::delayLess(slack, scene_min[sense_idx], state)) {
        scene_min[sense_idx] = slack;
      }
    }
    for (const size_t sense_idx : touched_senses) {
      senses_[sense_idx].pre_batch_slacks[pin]
          = sta::delayAsFloat(scene_min[sense_idx]);
      scene_min[sense_idx] = sta::INF;
    }
  }
}

bool HoldSetupGuard::isKept() const
{
  return !enabled_ || allKept(measureAll());
}

void HoldSetupGuard::collectBrokenForSense(
    const std::vector<sta::Vertex*>& endpoints,
    const SenseState& sense,
    const SenseQor& now,
    std::vector<BrokenEndpoint>& broken) const
{
  const bool ws_broken = !wnsKept(now.wns, sense.base_wns, setup_margin_);
  const bool tns_broken = !tnsKept(now.tns, sense.base_tns);
  if (!ws_broken && !tns_broken) {
    return;
  }
  sta::dbSta* sta = resizer_->sta();
  const float wns_floor
      = std::min(sta::delayAsFloat(sense.base_wns), setup_margin_);
  std::vector<std::pair<float, sta::Vertex*>> drops;

  for (sta::Vertex* ep : endpoints) {
    const sta::Slack slack = vertexSetupSlack(ep, sense);
    if (sta::delayInf(slack, sta)) {
      continue;
    }
    const float after_f = sta::delayAsFloat(slack);
    const auto pre_it = sense.pre_batch_slacks.find(ep->pin());
    const float before_f
        = pre_it != sense.pre_batch_slacks.end() ? pre_it->second : 0.0f;
    const float drop = std::min(before_f, 0.0f) - std::min(after_f, 0.0f);
    if (ws_broken && sta::fuzzyLess(after_f + kSlackNoise, wns_floor)) {
      broken.push_back({.vertex = ep, .scene = sense.scene});
    } else if (tns_broken && drop > kSlackNoise) {
      drops.emplace_back(drop, ep);
    }
  }

  if (tns_broken && !drops.empty()) {
    // Attribute all endpoints whose setup slack dropped rather than stopping
    // once cumulative drops match net TNS excess: other moves in the batch may
    // have improved unrelated endpoints, masking additional TNS culprits.
    std::ranges::stable_sort(
        drops, std::greater{}, [](const auto& d) { return d.first; });
    for (const auto& [drop, ep] : drops) {
      broken.push_back({.vertex = ep, .scene = sense.scene});
    }
  }
}

HoldSetupGuard::InstCandidateMap HoldSetupGuard::buildInstanceMap(
    const std::vector<MoveCandidate*>& candidates) const
{
  const sta::Network* network = resizer_->network();
  InstCandidateMap inst_to_indices;
  inst_to_indices.reserve(candidates.size());
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (const auto* buf_cand
        = dynamic_cast<const HoldBufferCandidate*>(candidates[i])) {
      for (sta::Instance* buf : buf_cand->createdBuffers()) {
        if (buf != nullptr) {
          inst_to_indices[buf].push_back(i);
        }
      }
      continue;
    }
    sta::Instance* inst = candidates[i]->target().inst(*resizer_);
    if (inst != nullptr && !network->isTopInstance(inst)) {
      inst_to_indices[inst].push_back(i);
    }
  }
  return inst_to_indices;
}

void HoldSetupGuard::collectDirectCulprits(
    const std::vector<MoveCandidate*>& candidates,
    const std::vector<SenseQor>& now,
    std::vector<size_t>& culprits) const
{
  std::vector<std::pair<const SenseState*, float>> broken_wns_floors;
  for (size_t i = 0; i < senses_.size(); ++i) {
    if (!wnsKept(now[i].wns, senses_[i].base_wns, setup_margin_)) {
      broken_wns_floors.emplace_back(
          &senses_[i],
          std::min(sta::delayAsFloat(senses_[i].base_wns), setup_margin_));
    }
  }
  if (broken_wns_floors.empty()) {
    return;
  }

  sta::dbSta* sta = resizer_->sta();
  sta::Graph* graph = resizer_->graph();
  const auto vertex_breaks_floor = [&](sta::Vertex* v) {
    if (v == nullptr) {
      return false;
    }
    for (const auto& [sense, floor] : broken_wns_floors) {
      const sta::Slack slack = vertexSetupSlack(v, *sense);
      if (!sta::delayInf(slack, sta)
          && sta::fuzzyLess(sta::delayAsFloat(slack) + kSlackNoise, floor)) {
        return true;
      }
    }
    return false;
  };

  for (size_t i = 0; i < candidates.size(); ++i) {
    if (const auto* buf_cand
        = dynamic_cast<const HoldBufferCandidate*>(candidates[i])) {
      for (sta::Instance* buf : buf_cand->createdBuffers()) {
        if (buf == nullptr) {
          continue;
        }
        sta::Pin* in_pin = nullptr;
        sta::Pin* out_pin = nullptr;
        resizer_->getBufferPins(buf, in_pin, out_pin);
        if (out_pin != nullptr
            && vertex_breaks_floor(graph->pinDrvrVertex(out_pin))) {
          culprits.push_back(i);
          break;
        }
      }
      continue;
    }
    if (vertex_breaks_floor(candidates[i]->target().vertex(*resizer_))) {
      culprits.push_back(i);
    }
  }
}

void HoldSetupGuard::collectPathCulprits(
    const InstCandidateMap& inst_to_indices,
    const std::vector<BrokenEndpoint>& broken,
    std::vector<size_t>& culprits) const
{
  sta::dbSta* sta = resizer_->sta();
  const sta::Network* network = resizer_->network();
  const sta::dbNetwork* db_network = resizer_->dbNetwork();
  for (const BrokenEndpoint& ep : broken) {
    const sta::Path* path = worstSetupPath(ep.vertex, ep.scene);
    if (path == nullptr) {
      continue;
    }
    const sta::PathExpanded expanded(path, sta);
    bool found_direct = false;
    for (size_t idx = expanded.startIndex(); idx < expanded.size(); ++idx) {
      const sta::Pin* pin = expanded.path(idx)->pin(sta);
      const sta::Instance* inst = network->instance(pin);
      if (inst != nullptr && !network->isTopInstance(inst)) {
        if (const auto it = inst_to_indices.find(inst);
            it != inst_to_indices.end()) {
          culprits.insert(culprits.end(), it->second.begin(), it->second.end());
          found_direct = true;
        }
      }
    }
    if (found_direct) {
      continue;
    }
    // Attribute to sibling loads on nets along the broken path (e.g. a hold
    // buffer or swap whose input cap slowed a shared driver) and to drivers of
    // side inputs on combinational gates along the broken path (whose worsened
    // output slew can raise the gate's merged worst max slew).
    for (size_t idx = expanded.startIndex(); idx < expanded.size(); ++idx) {
      const sta::Pin* pin = expanded.path(idx)->pin(sta);
      if (network->isDriver(pin)) {
        odb::dbNet* db_net = db_network->findFlatDbNet(pin);
        if (db_net != nullptr) {
          for (odb::dbITerm* iterm : db_net->getITerms()) {
            const sta::Pin* conn_pin = db_network->dbToSta(iterm);
            if (conn_pin == pin || !network->isLoad(conn_pin)) {
              continue;
            }
            const sta::Instance* load_inst = network->instance(conn_pin);
            if (const auto it = inst_to_indices.find(load_inst);
                it != inst_to_indices.end()) {
              culprits.insert(
                  culprits.end(), it->second.begin(), it->second.end());
            }
          }
        }
      }
      if (network->isLoad(pin)) {
        const sta::Instance* gate_inst = network->instance(pin);
        if (gate_inst == nullptr || network->isTopInstance(gate_inst)) {
          continue;
        }
        const sta::LibertyCell* gate_cell = network->libertyCell(gate_inst);
        if (gate_cell == nullptr || gate_cell->isSequential()) {
          continue;
        }
        std::unique_ptr<sta::InstancePinIterator> pin_iter(
            network->pinIterator(gate_inst));
        while (pin_iter->hasNext()) {
          const sta::Pin* gate_pin = pin_iter->next();
          if (gate_pin == pin || !network->isLoad(gate_pin)) {
            continue;
          }
          odb::dbNet* side_net = db_network->findFlatDbNet(gate_pin);
          if (side_net == nullptr) {
            continue;
          }
          for (odb::dbITerm* iterm : side_net->getITerms()) {
            const sta::Pin* side_drvr = db_network->dbToSta(iterm);
            if (!network->isDriver(side_drvr)) {
              continue;
            }
            const sta::Instance* side_inst = network->instance(side_drvr);
            if (const auto it = inst_to_indices.find(side_inst);
                it != inst_to_indices.end()) {
              culprits.insert(
                  culprits.end(), it->second.begin(), it->second.end());
            }
          }
        }
      }
    }
  }
}

std::vector<size_t> HoldSetupGuard::findCulprits(
    const std::vector<MoveCandidate*>& candidates) const
{
  std::vector<size_t> culprits;
  if (!enabled_ || candidates.empty()) {
    return culprits;
  }
  const std::vector<SenseQor> now = measureAll();
  if (allKept(now)) {
    return culprits;
  }

  resizer_->sta()->findRequireds();
  collectDirectCulprits(candidates, now, culprits);
  const InstCandidateMap inst_to_indices = buildInstanceMap(candidates);
  const std::vector<sta::Vertex*> endpoints = sortedEndpoints();
  std::vector<BrokenEndpoint> broken;
  for (size_t i = 0; i < senses_.size(); ++i) {
    collectBrokenForSense(endpoints, senses_[i], now[i], broken);
  }
  collectPathCulprits(inst_to_indices, broken, culprits);

  std::ranges::sort(culprits);
  culprits.erase(std::ranges::unique(culprits).begin(), culprits.end());
  return culprits;
}

}  // namespace rsz
