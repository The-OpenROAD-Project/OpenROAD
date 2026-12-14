// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "fsv/NetWindow.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "SpatialIndex.h"
#include "fsv/BlockShapes.h"
#include "fsv/Geometry.h"
#include "odb/db.h"
#include "odb/geom.h"

namespace fsv {

std::string pinsNetName(const std::string_view net)
{
  return std::string(net) + " pins";
}

namespace {

// Shapes of different nets may touch but not overlap.
void checkShorts(const Geometry& geometry)
{
  const std::vector<Box>& boxes = geometry.boxes();
  const SpatialIndex<3> index(boxes);
  for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
    index.forEachOverlapping(boxes[i], [&](const int j) {
      if (j <= i || geometry.boxNet(i) == geometry.boxNet(j)
          || !boxes[i].overlapsOpen(boxes[j])) {
        return;
      }
      const Vec3 corner = boxes[i].intersection(boxes[j]).lo;
      char where[96];
      std::snprintf(where,
                    sizeof(where),
                    "(%g, %g, %g)",
                    corner[0],
                    corner[1],
                    corner[2]);
      throw std::invalid_argument(
          "fsv: shapes of nets " + geometry.netName(geometry.boxNet(i))
          + " and " + geometry.netName(geometry.boxNet(j)) + " overlap at "
          + where + " um");
    });
  }
}

// Converts block shapes to boxes in µm, each over its layer's z extent.
class ShapeBoxes
{
 public:
  ShapeBoxes(double dbu, const LayerExtent& layer_extent);

  Box toBox(const BlockShape& shape);
  // The shape held as an obstruction over `box`.
  Obstruction obstructionOf(const BlockShape& shape, const Box& box) const;
  double dbu() const { return dbu_; }

 private:
  const double dbu_;
  const LayerExtent& layer_extent_;
  // By layer name: odb objects have no ordering.
  std::map<std::string, std::pair<double, double>> extents_;
};

ShapeBoxes::ShapeBoxes(const double dbu, const LayerExtent& layer_extent)
    : dbu_(dbu), layer_extent_(layer_extent)
{
}

Box ShapeBoxes::toBox(const BlockShape& shape)
{
  const std::string name = shape.layer->getName();
  auto it = extents_.find(name);
  if (it == extents_.end()) {
    it = extents_.emplace(name, layer_extent_(name)).first;
  }
  return Box{
      .lo
      = {shape.rect.xMin() / dbu_, shape.rect.yMin() / dbu_, it->second.first},
      .hi
      = {shape.rect.xMax() / dbu_, shape.rect.yMax() / dbu_, it->second.second},
  };
}

Obstruction ShapeBoxes::obstructionOf(const BlockShape& shape,
                                      const Box& box) const
{
  return obstruction(shape, box, dbu_);
}

// Clips the neighbors' shapes that reach the window at the window's margin.
class WindowClipper
{
 public:
  WindowClipper(ShapeBoxes& shape_boxes,
                const AlignedBox<2>& window,
                double margin);

  // False if the shape does not reach the window; otherwise sets `box` to
  // its box, clipped at the margin.
  bool clip(const BlockShape& shape, Box& box);
  // Shapes cut at the margin so far.
  int clipped() const { return clipped_; }

 private:
  // Whether a rectangle overlaps the window with positive area, in µm as
  // ShapeBoxes converts it: a shape that only touches it would clip to
  // nothing. Inside, its clipped box keeps a positive area, as the clip
  // area contains the window.
  bool inWindow(const odb::Rect& rect) const;

  ShapeBoxes& shape_boxes_;
  const AlignedBox<2> window_;
  const AlignedBox<2> clip_;
  int clipped_ = 0;
};

WindowClipper::WindowClipper(ShapeBoxes& shape_boxes,
                             const AlignedBox<2>& window,
                             const double margin)
    : shape_boxes_(shape_boxes), window_(window), clip_(window.grown(margin))
{
}

bool WindowClipper::inWindow(const odb::Rect& rect) const
{
  const double dbu = shape_boxes_.dbu();
  return rect.xMax() / dbu > window_.lo[0] && rect.xMin() / dbu < window_.hi[0]
         && rect.yMax() / dbu > window_.lo[1]
         && rect.yMin() / dbu < window_.hi[1];
}

bool WindowClipper::clip(const BlockShape& shape, Box& box)
{
  if (!inWindow(shape.rect)) {
    return false;
  }
  box = shape_boxes_.toBox(shape);
  bool cut = false;
  for (int k = 0; k < 2; k++) {
    if (box.lo[k] < clip_.lo[k] || box.hi[k] > clip_.hi[k]) {
      box.lo[k] = std::max(box.lo[k], clip_.lo[k]);
      box.hi[k] = std::min(box.hi[k], clip_.hi[k]);
      cut = true;
    }
  }
  clipped_ += cut ? 1 : 0;
  return true;
}

// Whether a shape is an instance pin held as context.
bool heldAsContext(const BlockShape& shape, const bool pins_as_context)
{
  return pins_as_context && shape.source == BlockShape::Source::kITermPin;
}

// The targets as addTargets read them.
struct Targets
{
  // Their x-y bounds.
  AlignedBox<2> bounds = AlignedBox<2>::empty();
  // Their odb net ids.
  std::set<int> ids;
  // Per target, its instance pins when they are context.
  std::vector<std::vector<Obstruction>> own_pins;
};

// Adds the target nets to the window's geometry, whole, but for the
// instance pins held as context, which go to Targets::own_pins as
// obstructions. Notes the targets' indices and height.
Targets addTargets(const std::vector<odb::dbNet*>& nets,
                   ShapeBoxes& shape_boxes,
                   const bool pins_as_context,
                   NetWindow& result)
{
  Targets targets;
  auto context = [&](const BlockShape& shape) {
    return heldAsContext(shape, pins_as_context);
  };
  for (odb::dbNet* net : nets) {
    if (!targets.ids.insert(net->getId()).second) {
      continue;  // named twice
    }
    const std::vector<BlockShape> shapes = netShapes(net);
    if (std::ranges::all_of(shapes, context)) {
      throw std::invalid_argument("fsv: net " + net->getName()
                                  + " has no shapes on conductor layers"
                                  + (shapes.empty() ? "" : " but its pins"));
    }
    const int index = result.geometry.addNet(net->getName());
    result.targets.push_back(index);
    targets.own_pins.emplace_back();
    for (const BlockShape& shape : shapes) {
      const Box box = shape_boxes.toBox(shape);
      if (context(shape)) {
        targets.own_pins.back().push_back(
            shape_boxes.obstructionOf(shape, box));
      } else {
        result.geometry.addBox(index, box);
      }
      for (int k = 0; k < 2; k++) {
        targets.bounds.lo[k] = std::min(targets.bounds.lo[k], box.lo[k]);
        targets.bounds.hi[k] = std::max(targets.bounds.hi[k], box.hi[k]);
      }
      result.height = std::max(result.height, box.hi[2]);
    }
  }
  return targets;
}

// Adds the other nets' shapes that reach the window, clipped, each net
// that has some as a neighbor. Returns their instance pins held as
// context, as obstructions.
std::vector<Obstruction> addNeighbors(odb::dbBlock* block,
                                      const std::set<int>& target_ids,
                                      WindowClipper& clipper,
                                      const ShapeBoxes& shape_boxes,
                                      const bool pins_as_context,
                                      NetWindow& result)
{
  std::vector<Obstruction> pin_obstructions;
  for (odb::dbNet* net : block->getNets()) {
    if (target_ids.contains(net->getId())) {
      continue;
    }
    int index = -1;
    for (const BlockShape& shape : netShapes(net)) {
      Box box;
      if (!clipper.clip(shape, box)) {
        continue;
      }
      if (heldAsContext(shape, pins_as_context)) {
        pin_obstructions.push_back(shape_boxes.obstructionOf(shape, box));
        continue;
      }
      if (index < 0) {
        index = result.geometry.addNet(net->getName());
        result.neighbours++;
      }
      result.geometry.addBox(index, box);
    }
  }
  return pin_obstructions;
}

// Nothing lies beyond the die, so the window is open on any side that
// reaches past it. Empty if every side does.
std::optional<AlignedBox<2>> openPastDie(AlignedBox<2> window,
                                         const odb::Rect& die,
                                         const double dbu)
{
  const double die_lo[2] = {die.xMin() / dbu, die.yMin() / dbu};
  const double die_hi[2] = {die.xMax() / dbu, die.yMax() / dbu};
  bool closed = false;
  for (int k = 0; k < 2; k++) {
    if (window.lo[k] <= die_lo[k]) {
      window.lo[k] = -std::numeric_limits<double>::infinity();
    } else {
      closed = true;
    }
    if (window.hi[k] >= die_hi[k]) {
      window.hi[k] = std::numeric_limits<double>::infinity();
    } else {
      closed = true;
    }
  }
  if (!closed) {
    return std::nullopt;
  }
  return window;
}

// Adds each target's instance pins to the window's geometry as a net of
// their own, trimmed clear of every net's shapes as obstructions are, and
// to `net_boxes`; notes each target's pin net in the window, -1 where
// nothing of the pins is left.
void addOwnPins(const std::vector<std::vector<Obstruction>>& own_pins,
                NetWindow& result,
                std::vector<Box>& net_boxes)
{
  Geometry& geometry = result.geometry;
  for (size_t t = 0; t < own_pins.size(); t++) {
    if (own_pins[t].empty()) {
      result.pins.push_back(-1);
      continue;
    }
    // A via landing on a pin touches it from above or below: it trims the
    // pin as if on the pin's layer.
    std::set<std::pair<double, double>> pin_layers;
    for (const Obstruction& pin : own_pins[t]) {
      pin_layers.emplace(pin.box.lo[2], pin.box.hi[2]);
    }
    std::vector<Box> cutting = geometry.boxes();
    for (int b = 0; std::cmp_less(b, geometry.boxes().size()); b++) {
      if (geometry.boxNet(b) != result.targets[t]) {
        continue;
      }
      const Box& box = geometry.boxes()[b];
      for (const auto& [lo, hi] : pin_layers) {
        if (box.lo[2] == hi || box.hi[2] == lo) {
          Box flat = box;
          flat.lo[2] = lo;
          flat.hi[2] = hi;
          cutting.push_back(flat);
        }
      }
    }
    const std::vector<Box> pins
        = trimObstructions(cutting, own_pins[t], result.trimmed);
    if (pins.empty()) {
      result.pins.push_back(-1);
      continue;
    }
    const int index
        = geometry.addNet(pinsNetName(geometry.netName(result.targets[t])));
    result.pins.push_back(index);
    for (const Box& pin : pins) {
      geometry.addBox(index, pin);
      net_boxes.push_back(pin);
    }
  }
}

}  // namespace

NetWindow readNetWindow(odb::dbBlock* block,
                        const std::vector<odb::dbNet*>& targets,
                        const LayerExtent& layer_extent,
                        const NetWindowOptions& options)
{
  if (targets.empty()) {
    throw std::invalid_argument("fsv: no target nets");
  }
  const double dbu = block->getDbUnitsPerMicron();
  ShapeBoxes shape_boxes(dbu, layer_extent);
  NetWindow result;
  Geometry& geometry = result.geometry;
  const Targets read
      = addTargets(targets, shape_boxes, options.pins_as_context, result);
  result.halo = options.halo >= 0 ? options.halo : 3 * result.height;
  result.margin = options.margin >= 0 ? options.margin : 0.5 * result.height;
  const AlignedBox<2> window = read.bounds.grown(result.halo);
  WindowClipper clipper(shape_boxes, window, result.margin);

  std::vector<Obstruction> obstructions = addNeighbors(
      block, read.ids, clipper, shape_boxes, options.pins_as_context, result);
  // The targets' own pins, trimmed clear of every net's shapes, then the
  // obstructions clear of those as well.
  std::vector<Box> net_boxes = geometry.boxes();
  addOwnPins(read.own_pins, result, net_boxes);
  for (const BlockShape& shape : unconnectedShapes(block)) {
    Box box;
    if (clipper.clip(shape, box)) {
      obstructions.push_back(shape_boxes.obstructionOf(shape, box));
    }
  }
  result.clipped = clipper.clipped();
  const std::vector<Box> pieces
      = trimObstructions(net_boxes, obstructions, result.trimmed);
  if (!pieces.empty()) {
    const int index = geometry.addNet(kObstructionNet);
    geometry.setGrounded(index);
    for (const Box& piece : pieces) {
      geometry.addBox(index, piece);
    }
  }
  if (const std::optional<AlignedBox<2>> open
      = openPastDie(window, block->getDieArea(), dbu)) {
    geometry.setWindow(*open);
  }
  checkShorts(geometry);
  return result;
}

}  // namespace fsv
