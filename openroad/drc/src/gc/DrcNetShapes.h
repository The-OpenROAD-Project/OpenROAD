// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "gc/FixedShapeSource.h"

namespace drt {
// Fixed membership of one pin's geometry on a classified layer, as the
// DrcGeometryIndex returns it.
struct DrcFixedMembership
{
  // Bits of a rings entry.
  enum : uint32_t
  {
    kFixedPoint = 1,
    kFixedEdge = 2,
  };
  // Per ring vertex: kFixedPoint if the vertex is a point of the fixed
  // shapes, kFixedEdge if the edge that starts there is a fixed edge.
  std::vector<std::vector<uint32_t>> rings;
  // Per maximal rectangle: whether it is also a fixed maximal rectangle.
  std::vector<uint32_t> rectangles;
};

// What a shape recorded for a gcNet is, as the index reads it.
enum class NetShapeOp : uint32_t
{
  kRoute = 0,
  kFixed = 1,
  kRouteCut = 2,
  kFixedCut = 3,
  kTaperedPatch = 4,
  kNonTaperedPatch = 5,
};
inline bool isFixed(NetShapeOp op)
{
  return op == NetShapeOp::kFixed || op == NetShapeOp::kFixedCut;
}
inline bool isCut(NetShapeOp op)
{
  return op == NetShapeOp::kRouteCut || op == NetShapeOp::kFixedCut;
}
// The shapes a gcNet of a standalone check worker adds, in order, for the
// DrcGeometryIndex of its tile.
struct DrcNetShapes
{
  struct Shape
  {
    uint32_t layer;
    NetShapeOp op;
    int32_t xl, yl, xh, yh;
  };
  std::vector<Shape> shapes;
  std::vector<uint32_t> source_ids;
  std::shared_ptr<const FixedShapeSource> source;
  // Set only for nets of a standalone check worker.
  bool enabled = false;
  void add(Shape shape)
  {
    if (enabled) {
      shapes.push_back(shape);
      source_ids.push_back(UINT32_MAX);
    }
  }
  // Tags the shape most recently recorded by add() as entry id of snapshot.
  // All fixed shapes of a worker come from one source; the first reference
  // sets it.
  void reference(const std::shared_ptr<FixedShapeSource>& snapshot, uint32_t id)
  {
    if (!enabled) {
      return;
    }
    if (!source) {
      source = snapshot;
    }
    source_ids.back() = id;
  }
  void clearRoute()
  {
    if (!enabled) {
      return;
    }
    size_t out = 0;
    for (size_t i = 0; i < shapes.size(); ++i) {
      if (isFixed(shapes[i].op)) {
        shapes[out] = shapes[i];
        source_ids[out++] = source_ids[i];
      }
    }
    shapes.resize(out);
    source_ids.resize(out);
  }
};
}  // namespace drt
