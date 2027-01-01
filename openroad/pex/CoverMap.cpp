// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/CoverMap.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "fsv/Stack.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Patterns.h"

namespace pex {

CoverMap::CoverMap(const fsv::Stack& stack,
                   const Model& model,
                   const Layer layer)
    : stack_(stack), layer_(layer)
{
  const fsv::Stack::Conductor& wire = stack.conductor(layer);
  // The covers the model tabulates for this layer, each side.
  std::set<std::string> below;
  std::set<std::string> above;
  for (const auto& [key, table] : model.laterals()) {
    if (key.layer != wire.name) {
      continue;
    }
    if (!key.below.empty()) {
      below.insert(key.below);
    }
    if (!key.above.empty()) {
      above.insert(key.above);
    }
  }
  for (const bool is_above : {false, true}) {
    std::vector<Tabulated>& side = is_above ? above_ : below_;
    for (const std::string& name : is_above ? above : below) {
      const Layer cover = stack.layer(name);
      if (!stack.isConductor(cover)) {
        continue;  // a context the stack cannot place
      }
      side.push_back({
          .name = name,
          .distance = distance(cover),
          .crossing
          = model.crossing({.layer = wire.name, .cover = name, .opposite = ""})
            != nullptr,
      });
    }
    std::ranges::sort(side, [](const Tabulated& a, const Tabulated& b) {
      return a.distance < b.distance;
    });
  }
}

double CoverMap::distance(const Layer cover) const
{
  return coverDistance(stack_, layer_, cover);
}

const std::vector<CoverMap::Tabulated>* CoverMap::side(const Layer cover,
                                                       double& distance) const
{
  distance = this->distance(cover);
  if (distance < 0) {
    return nullptr;
  }
  const bool above
      = stack_.conductor(cover).bottom >= stack_.conductor(layer_).top;
  return above ? &above_ : &below_;
}

std::vector<CoverMap::Part> CoverMap::resolve(const Layer cover) const
{
  if (!cover.valid()) {
    return {{.key = "", .weight = 1}};
  }
  double cover_distance = 0;
  const std::vector<Tabulated>* tabulated = side(cover, cover_distance);
  if (tabulated == nullptr || tabulated->empty()) {
    return {{.key = "", .weight = 1}};
  }
  const std::string& name = stack_.name(cover);
  for (const Tabulated& entry : *tabulated) {
    if (entry.name == name) {
      return {{.key = name, .weight = 1}};
    }
  }
  if (cover_distance <= tabulated->front().distance) {
    return {{.key = tabulated->front().name, .weight = 1}};
  }
  if (cover_distance >= tabulated->back().distance) {
    return {{.key = tabulated->back().name, .weight = 1}};
  }
  for (size_t i = 0; i + 1 < tabulated->size(); i++) {
    const Tabulated& nearer = (*tabulated)[i];
    const Tabulated& farther = (*tabulated)[i + 1];
    if (cover_distance <= farther.distance) {
      const double log_nearer = logCoverDistance(nearer.distance);
      const double log_farther = logCoverDistance(farther.distance);
      const double mix = log_farther > log_nearer
                             ? (logCoverDistance(cover_distance) - log_nearer)
                                   / (log_farther - log_nearer)
                             : 0;
      return {
          {.key = nearer.name, .weight = 1 - mix},
          {.key = farther.name, .weight = mix},
      };
    }
  }
  return {{.key = tabulated->back().name, .weight = 1}};
}

std::string CoverMap::crossingCover(const Layer cover) const
{
  if (!cover.valid()) {
    return "";
  }
  double cover_distance = 0;
  const std::vector<Tabulated>* tabulated = side(cover, cover_distance);
  if (tabulated == nullptr) {
    return "";
  }
  const std::string& name = stack_.name(cover);
  const Tabulated* best = nullptr;
  double best_error = 0;
  for (const Tabulated& entry : *tabulated) {
    if (!entry.crossing) {
      continue;
    }
    if (entry.name == name) {
      return name;
    }
    const double error = std::abs(logCoverDistance(cover_distance)
                                  - logCoverDistance(entry.distance));
    if (best == nullptr || error < best_error) {
      best = &entry;
      best_error = error;
    }
  }
  return best == nullptr ? "" : best->name;
}

}  // namespace pex
