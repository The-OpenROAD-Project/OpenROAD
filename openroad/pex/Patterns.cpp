// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Patterns.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fsv/Geometry.h"
#include "fsv/Stack.h"

namespace pex {

fsv::Stack::ZExtent layerExtent(const fsv::Stack& stack, const Layer layer)
{
  if (!layer.valid()) {
    throw std::invalid_argument("no layer given");
  }
  if (stack.isVia(layer) && !stack.via(layer).lower.valid()) {
    throw std::invalid_argument("via " + stack.name(layer)
                                + " lands on the ground plane");
  }
  return stack.zExtent(layer);
}

namespace {

std::vector<Layer> layersBeside(const fsv::Stack& stack,
                                const Layer layer,
                                const bool below)
{
  const fsv::Stack::Conductor& conductor = stack.conductor(layer);
  std::vector<Layer> others;
  for (const Layer other : stack.conductorLayers()) {
    const fsv::Stack::Conductor& other_conductor = stack.conductor(other);
    if (other != layer
        && (below ? other_conductor.top <= conductor.bottom
                  : other_conductor.bottom >= conductor.top)) {
      others.push_back(other);
    }
  }
  std::ranges::stable_sort(others, [&](const Layer a, const Layer b) {
    const fsv::Stack::Conductor& conductor_a = stack.conductor(a);
    const fsv::Stack::Conductor& conductor_b = stack.conductor(b);
    return below ? conductor_a.top > conductor_b.top
                 : conductor_a.bottom < conductor_b.bottom;
  });
  return others;
}

template <class Geometry>
int findOrAddNet(Geometry& geometry, const std::string_view name)
{
  for (NetIndex net = 0; net < geometry.netCount(); net++) {
    if (geometry.netName(net) == name) {
      return net;
    }
  }
  return geometry.addNet(name);
}

}  // namespace

std::vector<Layer> layersBelow(const fsv::Stack& stack, const Layer layer)
{
  return layersBeside(stack, layer, true);
}

std::vector<Layer> layersAbove(const fsv::Stack& stack, const Layer layer)
{
  return layersBeside(stack, layer, false);
}

double coverDistance(const fsv::Stack& stack,
                     const Layer layer,
                     const Layer cover)
{
  const fsv::Stack::Conductor& wire = stack.conductor(layer);
  const fsv::Stack::Conductor& cover_conductor = stack.conductor(cover);
  return std::max(cover_conductor.bottom - wire.top,
                  wire.bottom - cover_conductor.top);
}

double logCoverDistance(const double distance)
{
  return std::log(std::max(distance, kMinCoverDistance));
}

NetIndex PatternBuilder::net(const std::string_view name)
{
  return findOrAddNet(geometry_, name);
}

void PatternBuilder::add(const Layer layer,
                         const NetIndex net,
                         const double x_lo,
                         const double y_lo,
                         const double x_hi,
                         const double y_hi)
{
  const fsv::Stack::ZExtent z_extent = layerExtent(stack_, layer);
  geometry_.addBox(
      net,
      {.lo = {x_lo, y_lo, z_extent.bottom}, .hi = {x_hi, y_hi, z_extent.top}});
}

NetIndex SectionBuilder::net(const std::string_view name)
{
  return findOrAddNet(geometry_, name);
}

void SectionBuilder::add(const Layer layer,
                         const NetIndex net,
                         const double x_lo,
                         const double x_hi)
{
  const fsv::Stack::ZExtent z_extent = layerExtent(stack_, layer);
  geometry_.addRect(
      net, {.lo = {x_lo, z_extent.bottom}, .hi = {x_hi, z_extent.top}});
}

LateralPattern::Section LateralPattern::build(const fsv::Stack& stack) const
{
  const fsv::Stack::Conductor& conductor = stack.conductor(layer);
  if (width <= 0) {
    throw std::invalid_argument("the wire needs a positive width");
  }
  const double neighbor_wire_width
      = neighbor_width > 0 ? neighbor_width : conductor.min_width;
  if (neighbor_wire_width <= 0) {
    throw std::invalid_argument("the neighbors need a positive width");
  }
  SectionBuilder builder(stack);
  Section section;
  const double half = width / 2;
  double outer_left = -half;
  double outer_right = half;
  section.wire = builder.net("wire");
  builder.add(layer, section.wire, -half, half);
  if (left >= 0) {
    section.left = builder.net("left");
    const double neighbor_x_hi = -half - left;
    builder.add(layer,
                section.left,
                neighbor_x_hi - neighbor_wire_width,
                neighbor_x_hi);
    outer_left = neighbor_x_hi - neighbor_wire_width;
  }
  if (right >= 0) {
    section.right = builder.net("right");
    const double neighbor_x_lo = half + right;
    builder.add(layer,
                section.right,
                neighbor_x_lo,
                neighbor_x_lo + neighbor_wire_width);
    outer_right = neighbor_x_lo + neighbor_wire_width;
  }
  const double plane_left = outer_left - extent;
  const double plane_right = outer_right + extent;
  if (below.valid()) {
    section.below = builder.net("below");
    builder.add(below, section.below, plane_left, plane_right);
  }
  if (above.valid()) {
    section.above = builder.net("above");
    builder.add(above, section.above, plane_left, plane_right);
  }
  section.geometry = std::move(builder.geometry());
  return section;
}

EndPattern::Wire EndPattern::build(const fsv::Stack& stack) const
{
  if (width <= 0 || length <= 0) {
    throw std::invalid_argument("the wire needs a positive width and length");
  }
  PatternBuilder builder(stack);
  Wire result;
  result.wire = builder.net("wire");
  builder.add(layer, result.wire, -width / 2, 0, width / 2, length);
  double y_lo = 0;
  double y_hi = length;
  if (facing_gap >= 0) {
    result.facing = builder.net("facing");
    y_lo = -facing_gap - length;
    y_hi = 2 * length + facing_gap;
    builder.add(layer, result.facing, -width / 2, y_lo, width / 2, -facing_gap);
    builder.add(
        layer, result.facing, -width / 2, length + facing_gap, width / 2, y_hi);
  }
  if (left_spacing >= 0 || right_spacing >= 0) {
    const double neighbor_width = stack.conductor(layer).min_width;
    if (neighbor_width <= 0) {
      throw std::invalid_argument("the neighbors need a positive width");
    }
    if (left_spacing >= 0) {
      result.left = builder.net("left");
      const double neighbor_edge = width / 2 + left_spacing;
      builder.add(layer,
                  result.left,
                  -neighbor_edge - neighbor_width,
                  y_lo - margin,
                  -neighbor_edge,
                  y_hi + margin);
    }
    if (right_spacing >= 0) {
      result.right = builder.net("right");
      const double neighbor_edge = width / 2 + right_spacing;
      builder.add(layer,
                  result.right,
                  neighbor_edge,
                  y_lo - margin,
                  neighbor_edge + neighbor_width,
                  y_hi + margin);
    }
  }
  if (below.valid()) {
    result.below = builder.net("below");
    builder.add(
        below, result.below, -extent, y_lo - margin, extent, y_hi + margin);
  }
  if (above.valid()) {
    result.above = builder.net("above");
    builder.add(
        above, result.above, -extent, y_lo - margin, extent, y_hi + margin);
  }
  result.geometry = std::move(builder.geometry());
  return result;
}

CornerPattern::Wire CornerPattern::build(const fsv::Stack& stack) const
{
  if (width <= 0 || length <= width) {
    throw std::invalid_argument(
        "the corner pattern needs a positive width and a longer length");
  }
  PatternBuilder builder(stack);
  Wire result;
  result.wire = builder.net("wire");
  const double half = width / 2;
  builder.add(layer, result.wire, -half, 0, half, length);
  if (shape == Shape::kCross) {
    builder.add(layer,
                result.wire,
                -length / 2,
                (length / 2) - half,
                length / 2,
                (length / 2) + half);
  } else if (shape == Shape::kBend) {
    builder.add(
        layer, result.wire, -half, length - width, length - half, length);
  }
  const double plane_reach = length + extent;
  if (below.valid()) {
    result.below = builder.net("below");
    builder.add(below,
                result.below,
                -plane_reach,
                -plane_reach,
                plane_reach,
                plane_reach);
  }
  if (above.valid()) {
    result.above = builder.net("above");
    builder.add(above,
                result.above,
                -plane_reach,
                -plane_reach,
                plane_reach,
                plane_reach);
  }
  result.geometry = std::move(builder.geometry());
  return result;
}

CrossingPattern::Array CrossingPattern::build(const fsv::Stack& stack) const
{
  if (width <= 0 || crossing_width <= 0 || pitch <= 0 || length <= 0) {
    throw std::invalid_argument(
        "the crossing pattern needs positive width, pitch and length");
  }
  if (crossing_width > pitch) {
    throw std::invalid_argument("the crossings are wider than their pitch");
  }
  PatternBuilder builder(stack);
  Array array;
  const int pitch_count
      = std::max(1, static_cast<int>(std::lround(length / pitch)));
  array.length = pitch_count * pitch;
  const double wire_width = width;
  const double y_lo = -margin;
  const double y_hi = array.length + margin;
  array.wire = builder.net("wire");
  builder.add(
      layer, array.wire, -wire_width / 2, 0, wire_width / 2, array.length);
  array.cross = builder.net("cross");
  const int extra = static_cast<int>(std::ceil(margin / pitch));
  // Each crossing is centered in its pitch cell, so the wire's ends at 0
  // and at `pitch_count` pitches both fall in the middle of a gap: the two
  // lengths then have the same end surroundings, and the coverage is exact.
  for (int k = -extra; k < pitch_count + extra; k++) {
    const double crossing_y_lo = (k + 0.5) * pitch - crossing_width / 2;
    builder.add(cover,
                array.cross,
                -extent,
                crossing_y_lo,
                extent,
                crossing_y_lo + crossing_width);
  }
  if (spacing >= 0) {
    const double neighbor_spacing = spacing;
    array.left = builder.net("left");
    builder.add(layer,
                array.left,
                -wire_width / 2 - neighbor_spacing - wire_width,
                y_lo,
                -wire_width / 2 - neighbor_spacing,
                y_hi);
    array.right = builder.net("right");
    builder.add(layer,
                array.right,
                wire_width / 2 + neighbor_spacing,
                y_lo,
                wire_width / 2 + neighbor_spacing + wire_width,
                y_hi);
  }
  if (other.valid()) {
    array.other = builder.net("other");
    builder.add(other, array.other, -extent, y_lo, extent, y_hi);
  }
  array.geometry = std::move(builder.geometry());
  return array;
}

ReachPattern::Pair ReachPattern::build(const fsv::Stack& stack) const
{
  if (width <= 0 || crossing_width <= 0 || past < 0) {
    throw std::invalid_argument(
        "the reach pattern needs positive widths and a past of at least 0");
  }
  PatternBuilder builder(stack);
  Pair pair;
  const double wire_width = width;
  const double half = (crossing_width / 2) + past;
  pair.wire = builder.net("wire");
  builder.add(layer, pair.wire, -wire_width / 2, -half, wire_width / 2, half);
  if (extent >= 0) {
    pair.cross = builder.net("cross");
    builder.add(cover,
                pair.cross,
                -wire_width / 2 - extent,
                -crossing_width / 2,
                wire_width / 2 + extent,
                crossing_width / 2);
  }
  pair.geometry = std::move(builder.geometry());
  return pair;
}

DiagonalPattern::Section DiagonalPattern::build(const fsv::Stack& stack) const
{
  if (width <= 0) {
    throw std::invalid_argument("the wire needs a positive width");
  }
  SectionBuilder builder(stack);
  Section section;
  const double wire_width = width;
  section.wire = builder.net("wire");
  builder.add(layer, section.wire, -wire_width / 2, wire_width / 2);
  if (far_spacing >= 0) {
    const double far = far_spacing;
    section.left = builder.net("left");
    builder.add(layer,
                section.left,
                -wire_width / 2 - far - wire_width,
                -wire_width / 2 - far);
  }
  if (spacing >= 0) {
    const double neighbor_spacing = spacing;
    section.right = builder.net("right");
    builder.add(layer,
                section.right,
                wire_width / 2 + neighbor_spacing,
                wire_width / 2 + neighbor_spacing + wire_width);
  }
  if (other_width > 0) {
    section.diagonal = builder.net("diagonal");
    const double diagonal_x_lo = wire_width / 2 + gap;
    builder.add(
        other, section.diagonal, diagonal_x_lo, diagonal_x_lo + other_width);
  }
  if (opposite.valid()) {
    section.opposite = builder.net("opposite");
    builder.add(opposite,
                section.opposite,
                -wire_width / 2 - extent,
                wire_width / 2 + std::max(gap, 0.0) + other_width + extent);
  }
  section.geometry = std::move(builder.geometry());
  return section;
}

}  // namespace pex
