// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "gc/StandaloneLimits.h"

namespace drt {
// The fixed shapes of one standalone check_drc, expanded from instance
// templates and sealed before the tile workers start. Immutable once sealed.
struct FixedShapeSource
{
  struct Shape
  {
    uint32_t layer;
    uint32_t slot;
    int32_t xl, yl, xh, yh;
    bool operator==(const Shape&) const = default;
  };

  struct Definition
  {
    uint32_t slots;
    std::vector<Shape> shapes;
  };

  // One placed copy of a template: the template id, the instance offset and the
  // owner number of the first term or blockage of the instance.
  struct Instance
  {
    uint32_t id;
    int32_t x, y;
    uint32_t owner_base;
  };

  // The value as a 32-bit coordinate; throws past the 32-bit range.
  static int32_t coordinate(int64_t value);

  uint32_t layers;
  bool sealed = false;
  std::vector<Shape> shapes;
  const Shape& at(uint32_t id) const
  {
    requireInvariant(
        sealed && id < shapes.size(),
        "fixed shape source reference unknown or source not sealed");
    return shapes[id];
  }
};

// Holds the instance templates of a FixedShapeSource and expands placed
// instances into its shapes. One per FixedShapeSource.
class FixedTemplateExpander
{
 public:
  using Shape = FixedShapeSource::Shape;
  using Definition = FixedShapeSource::Definition;
  using Instance = FixedShapeSource::Instance;

  explicit FixedTemplateExpander(uint32_t layers,
                                 std::shared_ptr<FixedShapeSource> source = {},
                                 const StandaloneLimits& limits = {});

  void define(uint32_t id, Definition definition);

  void append(const std::vector<Shape>& shapes);

  void seal();

  std::vector<Shape> expand(const std::vector<Instance>& batch);

 private:
  void retain(const std::vector<Shape>& pending);

  uint32_t layers_;
  std::map<uint32_t, Definition> definitions_;
  std::shared_ptr<FixedShapeSource> source_;
  StandaloneLimits limits_;
};
}  // namespace drt
