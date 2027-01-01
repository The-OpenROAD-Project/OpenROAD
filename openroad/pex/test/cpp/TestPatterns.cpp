// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fsv/Geometry.h"
#include "fsv/Itf.h"
#include "fsv/Stack.h"
#include "gtest/gtest.h"
#include "openroad/pex/Patterns.h"

namespace pex {
namespace {

const fsv::Stack& sky130()
{
  static const fsv::Stack stack
      = fsv::readItfFile("openroad/fsv/test/sky130.itf");
  return stack;
}

// A conductor of a hand-built stack, by its name and z extent.
fsv::Stack::Conductor conductorAt(const char* name,
                                  const double bottom,
                                  const double top)
{
  fsv::Stack::Conductor conductor;
  conductor.name = name;
  conductor.bottom = bottom;
  conductor.top = top;
  return conductor;
}

// The names of layers, for comparisons.
std::vector<std::string> names(const fsv::Stack& stack,
                               const std::vector<Layer>& layers)
{
  std::vector<std::string> out;
  out.reserve(layers.size());
  for (const Layer layer : layers) {
    out.push_back(stack.name(layer));
  }
  return out;
}

TEST(Patterns, LayerExtentOfConductorsAndVias)
{
  const fsv::Stack& stack = sky130();
  const Layer met2 = stack.layer("met2");
  ASSERT_TRUE(stack.isConductor(met2));
  const fsv::Stack::ZExtent z_extent = layerExtent(stack, met2);
  EXPECT_EQ(z_extent.bottom, stack.conductor(met2).bottom);
  EXPECT_EQ(z_extent.top, stack.conductor(met2).top);

  const fsv::Stack::ZExtent via = layerExtent(stack, stack.layer("via"));
  EXPECT_EQ(via.bottom, stack.conductor(stack.layer("met1")).top);
  EXPECT_EQ(via.top, stack.conductor(met2).bottom);

  // A name the stack lacks gives no layer; a via to the ground plane has
  // no extent a pattern can use.
  EXPECT_THROW(layerExtent(stack, stack.layer("met9")), std::invalid_argument);
  fsv::Stack bare;
  bare.addDielectric({.name = "d", .bottom = 0, .top = 10, .eps = 1});
  bare.addConductor(conductorAt("m1", 1, 2));
  fsv::Stack::Via tie;
  tie.name = "tie";
  tie.upper = bare.layer("m1");
  bare.addVia(tie);
  EXPECT_THROW(layerExtent(bare, bare.layer("tie")), std::invalid_argument);
}

TEST(Patterns, LayersBelowAndAboveNearestFirst)
{
  const fsv::Stack& stack = sky130();
  const std::vector<std::string> below{"met1", "li1", "fieldpoly", "DIFF"};
  EXPECT_EQ(names(stack, layersBelow(stack, stack.layer("met2"))), below);
  const std::vector<std::string> above{"met3", "met4", "met5"};
  EXPECT_EQ(names(stack, layersAbove(stack, stack.layer("met2"))), above);
  EXPECT_TRUE(layersAbove(stack, stack.layer("met5")).empty());
  EXPECT_TRUE(layersBelow(stack, stack.layer("DIFF")).empty());
  EXPECT_THROW(layersBelow(stack, stack.layer("via")), std::invalid_argument);
}

TEST(Patterns, BuilderAddsBoxesWithTheLayerExtent)
{
  const fsv::Stack& stack = sky130();
  PatternBuilder builder(stack);
  const int net_a = builder.net("a");
  EXPECT_EQ(builder.net("a"), net_a);
  const int net_b = builder.net("b");
  EXPECT_NE(net_a, net_b);
  builder.add(stack.layer("met1"), net_a, 0, 1, 2, 3);
  builder.add(stack.layer("via"), net_b, 0.5, 1.5, 0.7, 1.7);
  const fsv::Geometry& geometry = builder.geometry();
  ASSERT_EQ(geometry.boxes().size(), 2u);
  const fsv::Stack::ZExtent m1 = layerExtent(stack, stack.layer("met1"));
  const fsv::Box& box = geometry.boxes()[0];
  EXPECT_EQ(box.lo[0], 0);
  EXPECT_EQ(box.lo[1], 1);
  EXPECT_EQ(box.lo[2], m1.bottom);
  EXPECT_EQ(box.hi[0], 2);
  EXPECT_EQ(box.hi[1], 3);
  EXPECT_EQ(box.hi[2], m1.top);
  EXPECT_EQ(geometry.boxNet(0), net_a);
  EXPECT_EQ(geometry.boxNet(1), net_b);
  EXPECT_EQ(geometry.boxes()[1].lo[2], m1.top);

  SectionBuilder section(stack);
  const int net_c = section.net("c");
  section.add(stack.layer("met3"), net_c, -1, 1);
  const fsv::Geometry2D& section_geometry = section.geometry();
  ASSERT_EQ(section_geometry.rects().size(), 1u);
  EXPECT_EQ(section_geometry.rects()[0].lo[0], -1);
  EXPECT_EQ(section_geometry.rects()[0].hi[0], 1);
  EXPECT_EQ(section_geometry.rects()[0].lo[1],
            layerExtent(stack, stack.layer("met3")).bottom);
  EXPECT_EQ(section_geometry.rects()[0].hi[1],
            layerExtent(stack, stack.layer("met3")).top);
}

// The golden structure three_wires of openroad/fsv/test/golden, built by layer.
TEST(Patterns, BuildsTheGoldenThreeWires)
{
  fsv::Stack stack;
  stack.setBackgroundEps(1.0);
  stack.addDielectric({.name = "a", .bottom = 0, .top = 0.3, .eps = 3.9});
  stack.addDielectric({.name = "b", .bottom = 0.3, .top = 1.0, .eps = 4.2});
  stack.addDielectric({.name = "c", .bottom = 1.0, .top = 1.05, .eps = 7.5});
  stack.addConductor(conductorAt("m", 0.5, 0.8));
  SectionBuilder builder(stack);
  builder.add(stack.layer("m"), builder.net("left"), 0, 0.2);
  builder.add(stack.layer("m"), builder.net("middle"), 0.4, 0.6);
  builder.add(stack.layer("m"), builder.net("right"), 0.8, 1.0);
  const fsv::Geometry2D& geometry = builder.geometry();
  ASSERT_EQ(geometry.rects().size(), 3u);
  for (const fsv::Rect& rect : geometry.rects()) {
    EXPECT_EQ(rect.lo[1], 0.5);
    EXPECT_EQ(rect.hi[1], 0.8);
  }
  EXPECT_EQ(geometry.rects()[1].lo[0], 0.4);
  EXPECT_EQ(geometry.netName(geometry.rectNet(2)), "right");
}

TEST(Patterns, LateralSectionPlacesTheParts)
{
  const fsv::Stack& stack = sky130();
  LateralPattern pattern;
  pattern.layer = stack.layer("met2");
  pattern.width = 0.2;
  pattern.left = 0.3;
  pattern.below = stack.layer("met1");
  pattern.extent = 4;
  const LateralPattern::Section left_section = pattern.build(stack);
  EXPECT_EQ(left_section.right, kNullNetIndex);
  EXPECT_EQ(left_section.above, kNullNetIndex);
  ASSERT_GE(left_section.wire, 0);
  ASSERT_GE(left_section.left, 0);
  ASSERT_GE(left_section.below, 0);
  const auto& rects = left_section.geometry.rects();
  ASSERT_EQ(rects.size(), 3u);
  const double min_width = stack.conductor(stack.layer("met2")).min_width;
  for (int i = 0; i < 3; i++) {
    const fsv::Rect& rect = rects[i];
    const int net = left_section.geometry.rectNet(i);
    if (net == left_section.wire) {
      EXPECT_DOUBLE_EQ(rect.lo[0], -0.1);
      EXPECT_DOUBLE_EQ(rect.hi[0], 0.1);
    } else if (net == left_section.left) {
      EXPECT_DOUBLE_EQ(rect.hi[0], -0.4);
      EXPECT_DOUBLE_EQ(rect.lo[0], -0.4 - min_width);
    } else {
      // The plane reaches the extent past the outermost wire on each side.
      EXPECT_EQ(net, left_section.below);
      EXPECT_DOUBLE_EQ(rect.lo[0], -0.4 - min_width - 4);
      EXPECT_DOUBLE_EQ(rect.hi[0], 0.1 + 4);
      EXPECT_EQ(rect.hi[1], layerExtent(stack, stack.layer("met1")).top);
    }
  }

  pattern.left = -1;
  pattern.right = 0.5;
  pattern.neighbor_width = 1;
  pattern.below = Layer();
  pattern.above = stack.layer("met3");
  const LateralPattern::Section right_section = pattern.build(stack);
  EXPECT_EQ(right_section.left, kNullNetIndex);
  EXPECT_EQ(right_section.below, kNullNetIndex);
  ASSERT_EQ(right_section.geometry.rects().size(), 3u);
  const fsv::Rect& right = right_section.geometry.rects()[1];
  EXPECT_EQ(right_section.geometry.rectNet(1), right_section.right);
  EXPECT_DOUBLE_EQ(right.lo[0], 0.6);
  EXPECT_DOUBLE_EQ(right.hi[0], 1.6);

  pattern.layer = stack.layer("nope");
  EXPECT_THROW(pattern.build(stack), std::invalid_argument);
}

TEST(Patterns, EndWirePlacesThePlanes)
{
  const fsv::Stack& stack = sky130();
  EndPattern pattern;
  pattern.layer = stack.layer("met2");
  pattern.width = 0.2;
  pattern.length = 3;
  pattern.below = stack.layer("met1");
  pattern.extent = 4;
  pattern.margin = 1;
  const EndPattern::Wire end_wire = pattern.build(stack);
  EXPECT_EQ(end_wire.above, kNullNetIndex);
  ASSERT_GE(end_wire.wire, 0);
  ASSERT_GE(end_wire.below, 0);
  const auto& boxes = end_wire.geometry.boxes();
  ASSERT_EQ(boxes.size(), 2u);
  for (int i = 0; i < 2; i++) {
    const fsv::Box& box = boxes[i];
    if (end_wire.geometry.boxNet(i) == end_wire.wire) {
      EXPECT_DOUBLE_EQ(box.lo[0], -0.1);
      EXPECT_DOUBLE_EQ(box.hi[0], 0.1);
      EXPECT_DOUBLE_EQ(box.lo[1], 0);
      EXPECT_DOUBLE_EQ(box.hi[1], 3);
      EXPECT_EQ(box.lo[2], layerExtent(stack, stack.layer("met2")).bottom);
    } else {
      // The plane reaches the extent sideways and the margin past the ends.
      EXPECT_EQ(end_wire.geometry.boxNet(i), end_wire.below);
      EXPECT_DOUBLE_EQ(box.lo[0], -4);
      EXPECT_DOUBLE_EQ(box.hi[0], 4);
      EXPECT_DOUBLE_EQ(box.lo[1], -1);
      EXPECT_DOUBLE_EQ(box.hi[1], 4);
      EXPECT_EQ(box.hi[2], layerExtent(stack, stack.layer("met1")).top);
    }
  }
  // Facing wires beyond both ends at the gap, as wide and as long; the
  // plane reaches past them.
  pattern.facing_gap = 0.5;
  const EndPattern::Wire with_facing = pattern.build(stack);
  ASSERT_GE(with_facing.facing, 0);
  const auto& faced = with_facing.geometry.boxes();
  ASSERT_EQ(faced.size(), 4u);
  std::vector<std::pair<double, double>> spans;
  for (int i = 0; i < 4; i++) {
    const fsv::Box& box = faced[i];
    if (with_facing.geometry.boxNet(i) == with_facing.facing) {
      EXPECT_DOUBLE_EQ(box.lo[0], -0.1);
      EXPECT_DOUBLE_EQ(box.hi[0], 0.1);
      spans.emplace_back(box.lo[1], box.hi[1]);
    } else if (with_facing.geometry.boxNet(i) == with_facing.below) {
      EXPECT_DOUBLE_EQ(box.lo[1], -3.5 - 1);
      EXPECT_DOUBLE_EQ(box.hi[1], 6.5 + 1);
    }
  }
  ASSERT_EQ(spans.size(), 2u);
  EXPECT_DOUBLE_EQ(spans[0].first, -3.5);
  EXPECT_DOUBLE_EQ(spans[0].second, -0.5);
  EXPECT_DOUBLE_EQ(spans[1].first, 3.5);
  EXPECT_DOUBLE_EQ(spans[1].second, 6.5);
  // A neighbor on the left alone, of minimum width, as far as the plane.
  pattern.facing_gap = -1;
  pattern.left_spacing = 0.2;
  const EndPattern::Wire with_neighbor = pattern.build(stack);
  ASSERT_GE(with_neighbor.left, 0);
  EXPECT_EQ(with_neighbor.right, kNullNetIndex);
  const double neighbor_width = stack.conductor(stack.layer("met2")).min_width;
  int found = 0;
  for (int i = 0; std::cmp_less(i, with_neighbor.geometry.boxes().size());
       i++) {
    if (with_neighbor.geometry.boxNet(i) == with_neighbor.left) {
      const fsv::Box& box = with_neighbor.geometry.boxes()[i];
      EXPECT_DOUBLE_EQ(box.hi[0], -0.3);
      EXPECT_DOUBLE_EQ(box.lo[0], -0.3 - neighbor_width);
      EXPECT_DOUBLE_EQ(box.lo[1], -1);
      EXPECT_DOUBLE_EQ(box.hi[1], 4);
      found++;
    }
  }
  EXPECT_EQ(found, 1);
  pattern.length = 0;
  EXPECT_THROW(pattern.build(stack), std::invalid_argument);
}

TEST(Patterns, CornerShapes)
{
  const fsv::Stack& stack = sky130();
  CornerPattern pattern;
  pattern.layer = stack.layer("met2");
  pattern.width = 0.2;
  pattern.length = 2;
  pattern.above = stack.layer("met3");
  pattern.extent = 1;
  const CornerPattern::Wire straight = pattern.build(stack);
  ASSERT_EQ(straight.geometry.boxes().size(), 2u);
  EXPECT_EQ(straight.below, kNullNetIndex);
  ASSERT_GE(straight.above, 0);
  // The plane reaches the extent past the wires every way.
  const fsv::Box& plane = straight.geometry.boxes()[1];
  EXPECT_DOUBLE_EQ(plane.lo[0], -3);
  EXPECT_DOUBLE_EQ(plane.hi[1], 3);
  pattern.shape = CornerPattern::Shape::kCross;
  const CornerPattern::Wire cross = pattern.build(stack);
  const fsv::Box& across = cross.geometry.boxes()[1];
  EXPECT_EQ(cross.geometry.boxNet(1), cross.wire);
  EXPECT_DOUBLE_EQ(across.lo[0], -1);
  EXPECT_DOUBLE_EQ(across.hi[0], 1);
  EXPECT_DOUBLE_EQ(across.lo[1], 0.9);
  EXPECT_DOUBLE_EQ(across.hi[1], 1.1);
  pattern.shape = CornerPattern::Shape::kBend;
  const CornerPattern::Wire bend = pattern.build(stack);
  const fsv::Box& turn = bend.geometry.boxes()[1];
  EXPECT_DOUBLE_EQ(turn.lo[0], -0.1);
  EXPECT_DOUBLE_EQ(turn.hi[0], 1.9);
  EXPECT_DOUBLE_EQ(turn.lo[1], 1.8);
  EXPECT_DOUBLE_EQ(turn.hi[1], 2);
  pattern.length = 0.2;
  EXPECT_THROW(pattern.build(stack), std::invalid_argument);
}

TEST(Patterns, ReachPattern)
{
  const fsv::Stack& stack = sky130();
  ReachPattern pattern;
  pattern.layer = stack.layer("met2");
  pattern.cover = stack.layer("met1");
  pattern.width = 0.14;
  pattern.crossing_width = 0.2;
  pattern.past = 1;
  pattern.extent = 0.5;
  const ReachPattern::Pair pair = pattern.build(stack);
  ASSERT_EQ(pair.geometry.boxes().size(), 2u);
  const fsv::Box& wire = pair.geometry.boxes()[0];
  EXPECT_EQ(pair.geometry.boxNet(0), pair.wire);
  EXPECT_DOUBLE_EQ(wire.lo[1], -1.1);
  EXPECT_DOUBLE_EQ(wire.hi[1], 1.1);
  const fsv::Box& cross = pair.geometry.boxes()[1];
  EXPECT_EQ(pair.geometry.boxNet(1), pair.cross);
  EXPECT_DOUBLE_EQ(cross.lo[0], -0.57);
  EXPECT_DOUBLE_EQ(cross.hi[0], 0.57);
  EXPECT_DOUBLE_EQ(cross.hi[1] - cross.lo[1], 0.2);
  pattern.extent = -1;
  const ReachPattern::Pair alone = pattern.build(stack);
  EXPECT_EQ(alone.geometry.boxes().size(), 1u);
  EXPECT_EQ(alone.cross, kNullNetIndex);
  pattern.past = -1;
  EXPECT_THROW(pattern.build(stack), std::invalid_argument);
}

TEST(Patterns, CrossingArrayRoundsToWholePitches)
{
  const fsv::Stack& stack = sky130();
  CrossingPattern pattern;
  pattern.layer = stack.layer("met2");
  pattern.cover = stack.layer("met3");
  pattern.width = 0.14;
  pattern.crossing_width = 0.3;
  pattern.pitch = 1.2;
  pattern.length = 10;
  pattern.spacing = 0.14;
  pattern.other = stack.layer("met1");
  pattern.extent = 5;
  pattern.margin = 2;
  const CrossingPattern::Array array = pattern.build(stack);
  EXPECT_NEAR(array.length, 8 * 1.2, 1e-9);
  ASSERT_GE(array.wire, 0);
  ASSERT_GE(array.cross, 0);
  ASSERT_GE(array.left, 0);
  ASSERT_GE(array.other, 0);
  const fsv::Geometry& geometry = array.geometry;
  int crossings = 0;
  for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
       box_index++) {
    const fsv::Box& box = geometry.boxes()[box_index];
    const int net = geometry.boxNet(box_index);
    if (net == array.cross) {
      crossings++;
      EXPECT_NEAR(box.hi[1] - box.lo[1], 0.3, 1e-9);
      EXPECT_EQ(box.lo[0], -5);
      EXPECT_EQ(box.lo[2], layerExtent(stack, stack.layer("met3")).bottom);
    } else if (net == array.wire) {
      EXPECT_EQ(box.lo[1], 0);
      EXPECT_NEAR(box.hi[1], array.length, 1e-9);
    } else if (net == array.other) {
      EXPECT_EQ(box.lo[1], -2);
      EXPECT_NEAR(box.hi[1], array.length + 2, 1e-9);
    }
  }
  // 8 pitches plus 2 µm of margin each way: two more each side.
  EXPECT_EQ(crossings, 8 + 2 * 2);
  // A length under one pitch still gives one.
  pattern.length = 0.1;
  EXPECT_NEAR(pattern.build(stack).length, 1.2, 1e-9);
  pattern.crossing_width = 2;
  EXPECT_THROW(pattern.build(stack), std::invalid_argument);
}

TEST(Patterns, DiagonalSectionPlacesTheParallelWire)
{
  const fsv::Stack& stack = sky130();
  DiagonalPattern pattern;
  pattern.layer = stack.layer("met2");
  pattern.other = stack.layer("met1");
  pattern.width = 0.2;
  pattern.other_width = 0.5;
  pattern.gap = -0.05;
  pattern.spacing = 0.3;
  pattern.far_spacing = 0.3;
  const DiagonalPattern::Section section = pattern.build(stack);
  ASSERT_GE(section.diagonal, 0);
  ASSERT_GE(section.left, 0);
  const auto& rects = section.geometry.rects();
  ASSERT_EQ(rects.size(), 4u);
  const fsv::Rect& diagonal_rect = rects[3];
  EXPECT_EQ(section.geometry.rectNet(3), section.diagonal);
  EXPECT_DOUBLE_EQ(diagonal_rect.lo[0], 0.1 - 0.05);
  EXPECT_DOUBLE_EQ(diagonal_rect.hi[0], 0.1 - 0.05 + 0.5);
  EXPECT_EQ(diagonal_rect.lo[1],
            layerExtent(stack, stack.layer("met1")).bottom);
  EXPECT_DOUBLE_EQ(rects[2].lo[0], 0.1 + 0.3);
  // A plane on the other side reaches the extent past both wires.
  pattern.opposite = stack.layer("met3");
  pattern.extent = 2;
  const DiagonalPattern::Section planed = pattern.build(stack);
  ASSERT_GE(planed.opposite, 0);
  const fsv::Rect& plane = planed.geometry.rects()[4];
  EXPECT_EQ(planed.geometry.rectNet(4), planed.opposite);
  EXPECT_DOUBLE_EQ(plane.lo[0], -2.1);
  EXPECT_DOUBLE_EQ(plane.hi[0], 0.1 + 0.5 + 2);
  pattern.opposite = Layer();
  pattern.other_width = 0;
  pattern.spacing = -1;
  pattern.far_spacing = -1;
  const DiagonalPattern::Section alone = pattern.build(stack);
  EXPECT_EQ(alone.diagonal, kNullNetIndex);
  EXPECT_EQ(alone.left, kNullNetIndex);
  EXPECT_EQ(alone.geometry.rects().size(), 1u);
}

}  // namespace
}  // namespace pex
