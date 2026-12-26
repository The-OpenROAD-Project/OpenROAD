// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/FixedShapeSource.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "gc/StandaloneLimits.h"

namespace drt {

int32_t FixedShapeSource::coordinate(int64_t value)
{
  requireWithinLimit(value >= std::numeric_limits<int32_t>::min()
                         && value <= std::numeric_limits<int32_t>::max(),
                     StandaloneLimit::kTemplateCoordinate,
                     "fixed shape coordinate exceeds the 32-bit range");
  return static_cast<int32_t>(value);
}

FixedTemplateExpander::FixedTemplateExpander(
    uint32_t layers,
    std::shared_ptr<FixedShapeSource> source,
    const StandaloneLimits& limits)
    : layers_(layers), source_(std::move(source)), limits_(limits)
{
}

void FixedTemplateExpander::define(uint32_t id, Definition definition)
{
  requireWithinLimit(
      definition.shapes.size() <= limits_.template_shapes,
      StandaloneLimit::kTemplateShapes,
      "a master in one orientation has more fixed shapes than one template "
      "holds");
  requireInvariant(!definitions_.contains(id), "fixed template defined twice");
  for (const auto& shape : definition.shapes) {
    requireWithinLimit(shape.layer < layers_ && shape.slot < definition.slots
                           && shape.xl <= shape.xh && shape.yl <= shape.yh,
                       StandaloneLimit::kInputRange,
                       "invalid fixed template shape");
  }
  definitions_.emplace(id, std::move(definition));
}

void FixedTemplateExpander::append(const std::vector<Shape>& shapes)
{
  for (const auto& s : shapes) {
    requireWithinLimit(s.layer < layers_ && s.xl <= s.xh && s.yl <= s.yh,
                       StandaloneLimit::kInputRange,
                       "invalid appended source shape");
  }
  retain(shapes);
}

void FixedTemplateExpander::seal()
{
  requireInvariant(
      static_cast<bool>(source_),
      "fixed template expander sealed without a fixed shape source");
  source_->sealed = true;
}

std::vector<FixedTemplateExpander::Shape> FixedTemplateExpander::expand(
    const std::vector<Instance>& batch)
{
  requireInvariant(batch.size() <= limits_.batch_instances,
                   "fixed template batch with too many instances");
  size_t shapes = 0;
  for (const auto& instance : batch) {
    auto it = definitions_.find(instance.id);
    requireInvariant(it != definitions_.end(), "fixed template not defined");
    // FixedShapeSourceBuilder::add checked the owner limit.
    requireInvariant(
        static_cast<uint64_t>(instance.owner_base) + it->second.slots
            <= UINT32_MAX,
        "fixed template instance owners exceed the 32-bit range");
    shapes += it->second.shapes.size();
    requireInvariant(shapes <= limits_.batch_shapes,
                     "fixed template batch with too many shapes");
  }
  std::vector<Shape> result;
  result.reserve(shapes);
  for (const auto& instance : batch) {
    for (const auto& local : definitions_.at(instance.id).shapes) {
      result.push_back({
          .layer = local.layer,
          .slot = instance.owner_base + local.slot,
          .xl = FixedShapeSource::coordinate(static_cast<int64_t>(local.xl)
                                             + instance.x),
          .yl = FixedShapeSource::coordinate(static_cast<int64_t>(local.yl)
                                             + instance.y),
          .xh = FixedShapeSource::coordinate(static_cast<int64_t>(local.xh)
                                             + instance.x),
          .yh = FixedShapeSource::coordinate(static_cast<int64_t>(local.yh)
                                             + instance.y),
      });
    }
  }
  if (source_) {
    retain(result);
  }
  return result;
}

void FixedTemplateExpander::retain(const std::vector<Shape>& pending)
{
  requireInvariant(static_cast<bool>(source_),
                   "fixed shapes retained without a fixed shape source");
  requireWithinLimit(source_->shapes.size() + pending.size()
                         < (static_cast<uint64_t>(1) << 31),
                     StandaloneLimit::kSourceShapes,
                     "fixed shape source exceeds 2,147,483,647 shapes");
  source_->shapes.insert(source_->shapes.end(), pending.begin(), pending.end());
}

}  // namespace drt
