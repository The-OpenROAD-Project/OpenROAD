// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db/obj/frInst.h"
#include "db/obj/frInstTerm.h"
#include "gc/FixedShapeIndex.h"
#include "gc/FixedShapeSource.h"

namespace drt {
// Builds the FixedShapeSource and FixedShapeIndex of a standalone check_drc
// while the fixed shapes of the instances are added to the region query: an
// instance of a master and orientation seen before is expanded from its
// template.
template <class Shapes>
class FixedShapeSourceBuilder
{
 public:
  using Shape = FixedShapeSource::Shape;
  using Definition = FixedShapeSource::Definition;
  using Instance = FixedShapeSource::Instance;

  FixedShapeSourceBuilder(Shapes& output, const StandaloneLimits& limits = {})
      : output_(output),
        shared_(std::make_shared<FixedShapeIndex>()),
        expander_(output.size(), makeSource(output.size()), limits),
        limits_(limits)
  {
    // Any single template then fits in an empty batch, so starting a new
    // batch before the shape limit keeps every batch within it.
    requireInvariant(limits_.batch_instances > 0
                         && limits_.batch_shapes >= limits_.template_shapes,
                     "fixed template batch limits inconsistent");
  }

  // Adds a placed instance. add_shapes(instance, shapes) adds the fixed
  // shapes of the instance to shapes the way the region query does; it runs
  // once per master and orientation.
  template <class AddShapes>
  void add(frInst* instance, AddShapes add_shapes)
  {
    const auto transform = instance->getDBTransform();
    const auto offset = transform.getOffset();
    std::vector<frBlockObject*> owners;
    for (const auto& term : instance->getInstTerms()) {
      owners.push_back(term.get());
    }
    for (const auto& blockage : instance->getInstBlockages()) {
      owners.push_back(blockage.get());
    }
    const auto key
        = std::make_pair(instance->getMaster(), int(transform.getOrient()));
    auto found = templates_.find(key);
    uint32_t id;
    if (found == templates_.end()) {
      id = templates_.size();
      Shapes placed(output_.size());
      add_shapes(instance, placed);
      std::unordered_map<frBlockObject*, uint32_t> slots;
      for (uint32_t i = 0; i < owners.size(); ++i) {
        slots.emplace(owners[i], i);
      }
      Definition definition{
          .slots = static_cast<uint32_t>(owners.size()),
          .shapes = {},
      };
      for (uint32_t layer = 0; layer < placed.size(); ++layer) {
        for (const auto& [box, owner] : placed[layer]) {
          definition.shapes.push_back({
              layer,
              slots.at(owner),
              FixedShapeSource::coordinate(int64_t(box.xMin()) - offset.x()),
              FixedShapeSource::coordinate(int64_t(box.yMin()) - offset.y()),
              FixedShapeSource::coordinate(int64_t(box.xMax()) - offset.x()),
              FixedShapeSource::coordinate(int64_t(box.yMax()) - offset.y()),
          });
        }
      }
      template_shapes_.push_back(definition.shapes.size());
      expander_.define(id, std::move(definition));
      templates_.emplace(key, id);
    } else {
      id = found->second;
    }
    // Start a new batch before this instance would take the batch past its
    // shape limit. Batches only decide where expansion is cut; the shapes,
    // their owners and their order stay the same.
    const size_t shapes = template_shapes_.at(id);
    if (!pending_.empty() && pending_shapes_ + shapes > limits_.batch_shapes) {
      flush();
    }
    const size_t owner_base = shared_->owners.size();
    requireOwnerRoom(owners.size());
    pending_.push_back({
        .id = id,
        .x = offset.x(),
        .y = offset.y(),
        .owner_base = static_cast<uint32_t>(owner_base + owners_.size()),
    });
    owners_.insert(owners_.end(), owners.begin(), owners.end());
    pending_shapes_ += shapes;
    if (pending_.size() == limits_.batch_instances) {
      flush();
    }
  }

  // Expands the instances still pending. Instance shapes go only to the
  // fixed shape source; output_ then holds just the shapes added after this.
  void finish() { flush(); }

  // Adds the shapes in output_ to the source, seals it and builds the index.
  // finish() must have expanded every pending instance first.
  std::shared_ptr<FixedShapeIndex> completeShared(int threads)
  {
    requireInvariant(pending_.empty(),
                     "fixed shape source completed with instances pending");
    std::vector<Shape> batch;
    auto send = [&] {
      if (batch.empty()) {
        return;
      }
      expander_.append(batch);
      batch.clear();
    };
    for (uint32_t layer = 0; layer < output_.size(); ++layer) {
      for (const auto& [box, owner] : output_[layer]) {
        requireOwnerRoom(1);
        Shape shape{
            layer,
            static_cast<uint32_t>(shared_->owners.size()),
            box.xMin(),
            box.yMin(),
            box.xMax(),
            box.yMax(),
        };
        shared_->owners.push_back(owner);
        batch.push_back(shape);
        if (batch.size() == kAppendBatchShapes) {
          send();
        }
      }
    }
    send();
    expander_.seal();
    shared_->build(threads);
    return shared_;
  }

 private:
  // completeShared hands the remaining shapes to the expander in chunks of
  // this many, so the copy held here stays small.
  static constexpr size_t kAppendBatchShapes = 16384;
  std::shared_ptr<FixedShapeSource> makeSource(uint32_t layers)
  {
    shared_->source = std::make_shared<FixedShapeSource>(FixedShapeSource{
        .layers = layers,
        .sealed = false,
        .shapes = {},
    });
    return shared_->source;
  }

  // The only owner limit: owner numbers are 32-bit, so the owners in shared_,
  // those of the pending instances and added more may not exceed UINT32_MAX.
  void requireOwnerRoom(size_t added) const
  {
    requireWithinLimit(
        shared_->owners.size() + owners_.size() + added <= UINT32_MAX,
        StandaloneLimit::kOwners,
        "fixed shape owners exceed the 32-bit range");
  }

  void flush()
  {
    if (pending_.empty()) {
      return;
    }
    expander_.expand(pending_);
    shared_->owners.insert(
        shared_->owners.end(), owners_.begin(), owners_.end());
    owners_.clear();
    pending_.clear();
    pending_shapes_ = 0;
  }

  Shapes& output_;
  std::shared_ptr<FixedShapeIndex> shared_;
  FixedTemplateExpander expander_;
  StandaloneLimits limits_;
  std::map<std::pair<frMaster*, int>, uint32_t> templates_;
  std::vector<size_t> template_shapes_;
  std::vector<frBlockObject*> owners_;
  std::vector<Instance> pending_;
  size_t pending_shapes_ = 0;
};
}  // namespace drt
