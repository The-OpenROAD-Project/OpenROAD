// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include "frRTree.h"
#include "gc/FixedShapeSource.h"
#include "gc/PerLayerBuild.h"

namespace drt {
// One R-tree per layer over the shapes of a FixedShapeSource, with the owner
// of each shape: the region query of a standalone check_drc answers fixed
// shape queries from it. A shape id is its position in source->shapes.
struct FixedShapeIndex
{
  std::shared_ptr<FixedShapeSource> source;
  std::vector<frBlockObject*> owners;
  std::vector<RTree<uint32_t>> trees;
  bool valid = false;

  // Builds one tree per layer, on up to threads threads.
  void build(int threads)
  {
    std::vector<std::vector<std::pair<odb::Rect, uint32_t>>> items(
        source->layers);
    const auto& shapes = source->shapes;
    for (uint32_t id = 0; id < shapes.size(); ++id) {
      const auto& s = shapes[id];
      items.at(s.layer).emplace_back(odb::Rect(s.xl, s.yl, s.xh, s.yh), id);
    }
    trees.resize(source->layers);
    buildPerLayer(items.size(), threads, shapes.size(), [&](int layer) {
      trees[layer] = RTree<uint32_t>(items[layer]);
    });
    valid = true;
  }

  template <class Box>
  std::vector<uint32_t> query(const Box& box, uint32_t layer) const
  {
    std::vector<std::pair<odb::Rect, uint32_t>> items;
    trees.at(layer).query(bgi::intersects(box), std::back_inserter(items));
    std::vector<uint32_t> ids;
    ids.reserve(items.size());
    for (const auto& item : items) {
      ids.push_back(item.second);
    }
    return ids;
  }

  template <class Result>
  void decode(const std::vector<uint32_t>& ids, Result& result) const
  {
    for (auto id : ids) {
      const auto& s = source->shapes.at(id);
      result.emplace_back(odb::Rect(s.xl, s.yl, s.xh, s.yh), owners.at(s.slot));
    }
  }

  // Rebuilds the region query's per-layer object trees from the source.
  template <class Trees>
  void restore(Trees& object_trees)
  {
    if (!valid) {
      return;
    }
    std::vector<std::vector<std::pair<odb::Rect, frBlockObject*>>> items(
        trees.size());
    for (const auto& s : source->shapes) {
      items.at(s.layer).emplace_back(odb::Rect(s.xl, s.yl, s.xh, s.yh),
                                     owners.at(s.slot));
    }
    for (size_t layer = 0; layer < items.size(); ++layer) {
      object_trees[layer] = RTree<frBlockObject*>(items[layer]);
    }
    valid = false;
  }
};
}  // namespace drt
