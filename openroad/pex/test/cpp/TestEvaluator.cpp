// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include "fsv/Geometry.h"
#include "fsv/Stack.h"
#include "gtest/gtest.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "openroad/pex/Evaluator.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Patterns.h"
#include "openroad/pex/Surroundings.h"

namespace pex {
namespace {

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

// Two layers, m1 at [1, 2] and m2 at [3, 4], a via between them.
fsv::Stack twoLayers()
{
  fsv::Stack stack;
  stack.addDielectric({.name = "d", .bottom = 0, .top = 10, .eps = 1});
  stack.addConductor(conductorAt("m1", 1, 2));
  stack.addConductor(conductorAt("m2", 3, 4));
  fsv::Stack::Via via;
  via.name = "v1";
  via.upper = stack.layer("m2");
  via.lower = stack.layer("m1");
  stack.addVia(via);
  return stack;
}

// What an end keeps of its reach `length` to the side with another end
// `distance` along the wire from it.
double kept(const double length, const double distance)
{
  return 1 - std::exp(-distance / (2 * length));
}

// Tables with distinct constants per context, so each piece's lookup is
// recognizable: ground = base, left = 1, right = 2, below = 3, above = 4,
// with base 10 for m1 alone, 20 under m2, 30 for m2 alone, 40 over m1.
// With `one_sided` at least zero, an end with a neighbor at 0.3 on one side
// only couples that much to it.
Model constantModel(const double one_sided = -1)
{
  Model model;
  auto add = [&](const LateralKey& key, const double base) {
    LateralTable& lateral_table
        = model.addLateral(key, LateralTable({0.1, 1}, {0.1, 1}));
    const LateralCap cap{
        .ground = base,
        .left = 1,
        .right = 2,
        .below = key.below.empty() ? 0.0 : 3.0,
        .above = key.above.empty() ? 0.0 : 4.0,
    };
    for (int width_index = 0; width_index < 2; width_index++) {
      for (int left_index = 0; left_index < 3; left_index++) {
        for (int right_index = 0; right_index < 3; right_index++) {
          lateral_table.set(width_index, left_index, right_index, cap);
        }
      }
    }
    // An end adds a twentieth of the context's base, of which a fiftieth
    // goes to the plane below and a fortieth to the plane above. Neighbors
    // at 0.3 on both sides add 0.4 and take 0.6; a wire facing it at 0.2
    // adds 0.3 and takes all of it, at 0.6 0.1.
    const double below = key.below.empty() ? 0.0 : base / 50;
    const double above = key.above.empty() ? 0.0 : base / 40;
    EndTable& end_table
        = model.addEnd(key, EndTable({0.1, 1}, {0.3}, {0.2, 0.6}));
    for (int width_index = 0; width_index < 2; width_index++) {
      for (int spacing_index = 0; spacing_index < 2; spacing_index++) {
        for (int gap_index = 0; gap_index < 3; gap_index++) {
          const double lateral = spacing_index == 0 ? 0.6 : 0.0;
          const double facing = std::array{0.3, 0.1, 0.0}[gap_index];
          end_table.set(width_index,
                        spacing_index,
                        gap_index,
                        {
                            .total = (base / 20) + (lateral * 2 / 3) + facing,
                            .below = below,
                            .above = above,
                            .lateral = lateral,
                            .facing = facing,
                        });
        }
      }
      if (one_sided >= 0) {
        end_table.setSides(width_index,
                           0,
                           1,
                           {
                               .total = (base / 20) + (one_sided * 2 / 3),
                               .below = below,
                               .above = above,
                               .left = one_sided,
                           });
      }
    }
  };
  add({.layer = "m1", .below = "", .above = ""}, 10);
  add({.layer = "m1", .below = "", .above = "m2"}, 20);
  add({.layer = "m2", .below = "", .above = ""}, 30);
  add({.layer = "m2", .below = "m1", .above = ""}, 40);
  DiagonalTable& diagonal_table
      = model.addDiagonal({.layer = "m1", .other = "m2", .opposite = ""},
                          DiagonalTable({0.1, 1}, {0, 1}, {0.1, 1}, {0.1, 1}));
  for (int width_index = 0; width_index < 2; width_index++) {
    for (int gap_index = 0; gap_index < 2; gap_index++) {
      for (int spacing_index = 0; spacing_index < 3; spacing_index++) {
        for (int far_index = 0; far_index < 3; far_index++) {
          diagonal_table.set(
              width_index,
              gap_index,
              spacing_index,
              far_index,
              {.coupling = 7, .total_delta = 8, .lateral_delta = -1});
        }
      }
    }
  }
  model.addCrossing({.layer = "m1", .cover = "m2", .opposite = ""},
                    CrossingTable({1, 3},
                                  {
                                      {.total = 0.8, .cross = 0.7},
                                      {.total = 0.4, .cross = 0.3},
                                  }));
  return model;
}

TEST(Evaluator, PiecesEndsAndCovers)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int neighbor = geometry.addNet("b");
  const int crossing = geometry.addNet("c");
  // Wire `target` along x over [0, 10], width 0.2; `neighbor` beside it
  // over [2, 5] at a gap of 0.3; `crossing` crosses above over [7, 8].
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(neighbor, {.lo = {2, 0.5, 1}, .hi = {5, 0.7, 2}});
  geometry.addBox(crossing, {.lo = {7, -5, 3}, .hi = {8, 5, 4}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.wires, 1);
  EXPECT_EQ(est.ends, 2);
  EXPECT_EQ(est.vias, 0);
  // Pieces: [0,1.85] [1.85,5.15] [5.15,7] [7,8] [8,10], `neighbor`
  // reaching 0.15 past each of its ends.
  EXPECT_EQ(est.pieces, 5);
  // `neighbor` is on `target`'s right (larger y): coupling 2 per µm over
  // 3 µm, and over the 0.15 µm past each end that make up the end's 0.3,
  // less with `target`'s own end near.
  ASSERT_TRUE(est.couplings.contains(neighbor));
  EXPECT_NEAR(est.couplings.at(neighbor),
              2 * (3 + (0.15 * kept(0.15, 2)) + (0.15 * kept(0.15, 5))),
              1e-4);
  // Under `crossing`, the covered piece couples 4 per µm to it; the
  // pieces beside it take a share through the crossing table: over [5, 7]
  // the distance to `crossing` runs 2 down to 0, so gap × share integrates
  // 0.8 x 1 + the segment to 2: (0.8 + 1.2 x ...) — checked only for being
  // positive and below the full coupling.
  ASSERT_TRUE(est.couplings.contains(crossing));
  EXPECT_GT(est.couplings.at(crossing), 4);
  EXPECT_LT(est.couplings.at(crossing), 4 + 4 * 4);
  // The total counts every piece's table total plus the two ends.
  EXPECT_GT(est.total(), 10 * 10 + 1);
  EXPECT_GT(est.ground, 10 * 10 - 4 * 4);
}

// A crossing just past the wire's end takes a share of the end piece and
// of the end, which a crossing beyond it does not.
TEST(Evaluator, CrossingPastTheEnd)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int near_crossing = geometry.addNet("c");
  const int far_crossing = geometry.addNet("d");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(near_crossing, {.lo = {10.5, -5, 3}, .hi = {11, 5, 4}});
  geometry.addBox(far_crossing, {.lo = {12, -5, 3}, .hi = {12.5, 5, 4}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.pieces, 1);
  ASSERT_TRUE(est.couplings.contains(near_crossing));
  EXPECT_GT(est.couplings.at(near_crossing), 0);
  EXPECT_LT(est.couplings.at(near_crossing), 4 * 3);
  EXPECT_FALSE(est.couplings.contains(far_crossing));
}

// A cover starting within rounding of the wire's start leaves a zero-length
// first piece; the start's end excess still takes the covered context.
TEST(Evaluator, EndContextSurvivesAZeroLengthFirstPiece)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int cover = geometry.addNet("c");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(cover, {.lo = {1e-10, -5, 3}, .hi = {10, 5, 4}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.pieces, 1);
  EXPECT_EQ(est.ends, 2);
  // Under m2 the base is 20 per µm, the plane takes 4, and each end adds
  // 1 in that context; `cover` reaches no further than the wire, so the
  // ends' part to the plane stays ground.
  EXPECT_NEAR(est.couplings.at(cover), 40, 1e-6);
  EXPECT_NEAR(est.ground, 200 + 2 * 1.0, 1e-6);
}

// Under the net's own cover the plane's parts, the wire's and the ends',
// are no capacitance.
TEST(Evaluator, OwnCoverTakesNothing)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(target, {.lo = {-1, -5, 3}, .hi = {11, 5, 4}});
  const NetEstimate est
      = estimate(geometry, stack, model, target, {.diagonal_depth = 0});
  EXPECT_TRUE(est.couplings.empty());
  // m1 under m2: a ground of 20 per µm, its plane's 4 dropped, and per
  // end 1 less the plane's 0.5. m2, 10 wide, is not covered by the narrow
  // m1: a ground of 30 per µm over 12 µm and 1.5 per end.
  EXPECT_EQ(est.ends, 4);
  EXPECT_NEAR(est.ground, 10 * 20 + 2 * 0.5 + 12 * 30 + 2 * 1.5, 1e-6);
}

// An instance pin is of the net but not measured: a wire ending on one
// counts its whole length, though the pin is the wider, and keeps its end
// there.
TEST(Evaluator, PinIsContext)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int pins = geometry.addNet("a pins");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(pins, {.lo = {9.5, -0.4, 1}, .hi = {10.5, 0.6, 2}});
  const NetEstimate est = estimate(
      geometry, stack, model, target, EvaluatorOptions(), kEstimateDbu, pins);
  EXPECT_EQ(est.wires, 1);
  EXPECT_EQ(est.ends, 2);
  EXPECT_TRUE(est.couplings.empty());
  // 10 per µm over 10 µm and 0.5 per end.
  EXPECT_NEAR(est.ground, 10 * 10 + 1, 1e-9);
}

// At a bend the boxes overlap in a corner square, which the longer box
// counts; the corner has no line end.
TEST(Evaluator, BendCountsTheCornerOnce)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(target, {.lo = {9.8, 0, 1}, .hi = {10, 5, 2}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.pieces, 2);
  EXPECT_EQ(est.ends, 2);
  EXPECT_EQ(est.bends, 1);
  // 10 per µm over 10 µm and 4.8 µm, and 0.5 per free end.
  EXPECT_NEAR(est.ground, (10 * 10) + (10 * 4.8) + 1, 1e-9);
}

// Each junction adds its corners once: a bend, overlapping or flush, an
// inner and an outer corner, a T two inner corners, a cross four.
TEST(Evaluator, JunctionCorners)
{
  const fsv::Stack stack = twoLayers();
  const Model plain = constantModel();
  Model model = plain;
  EndTable& end_table = model.addEnd(
      {.layer = "m1", .below = "", .above = ""},
      EndTable(*plain.end({.layer = "m1", .below = "", .above = ""})));
  for (int width_index = 0; width_index < 2; width_index++) {
    end_table.setCorners(width_index,
                         {
                             .inner = {.total = -0.3, .below = 0, .above = 0},
                             .outer = {.total = 0.2, .below = 0, .above = 0},
                         });
  }
  auto added = [&](const std::vector<fsv::Box>& boxes) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    for (const fsv::Box& box : boxes) {
      geometry.addBox(target, box);
    }
    return estimate(geometry, stack, model, target).total()
           - estimate(geometry, stack, plain, target).total();
  };
  const fsv::Box wire{.lo = {0, 0, 1}, .hi = {10, 0.2, 2}};
  EXPECT_NEAR(added({wire, {{9.8, 0, 1}, {10, 5, 2}}}), -0.1, 1e-9);
  EXPECT_NEAR(added({wire, {{9.8, 0.2, 1}, {10, 5, 2}}}), -0.1, 1e-9);
  EXPECT_NEAR(added({wire, {{4.9, 0, 1}, {5.1, 5, 2}}}), -0.6, 1e-9);
  EXPECT_NEAR(added({wire, {{4.9, -5, 1}, {5.1, 5, 2}}}), -1.2, 1e-9);
  EXPECT_NEAR(added({wire}), 0, 1e-9);
}

// A line end facing another net's wire takes the facing table's total and
// coupling, by the share of the face the wire overlaps.
TEST(Evaluator, FacingEnd)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  for (const double overlap : {1.0, 0.5}) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int facing = geometry.addNet("f");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(
        facing, {.lo = {10.2, 0.2 - (0.2 * overlap), 1}, .hi = {12, 0.2, 2}});
    const NetEstimate est = estimate(geometry, stack, model, target);
    EXPECT_EQ(est.ends, 2);
    EXPECT_EQ(est.facing_ends, 1);
    // The free end adds 0.5 (m1 alone); the facing one blends 0.8 with
    // the free 0.5 by the overlap, 0.3 of it to `facing`.
    const double faced = (overlap * 0.8) + ((1 - overlap) * 0.5);
    EXPECT_NEAR(est.couplings.at(facing), overlap * 0.3, 1e-9);
    EXPECT_NEAR(est.ground, 100 + 0.5 + faced - (overlap * 0.3), 1e-9);
  }
  // Past the widest gap the end is free.
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int facing = geometry.addNet("f");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(facing, {.lo = {10.7, 0, 1}, .hi = {12, 0.2, 2}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.facing_ends, 0);
  EXPECT_FALSE(est.couplings.contains(facing));
  EXPECT_NEAR(est.ground, 100 + 1, 1e-9);
}

// A neighbor at a line end takes the end with that neighbor, however far
// it runs past: the end with a neighbor ending there is nearer that than
// the end with none.
TEST(Evaluator, NeighborAtTheEnd)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  for (const double past : {1.0, 0.15, 0.0}) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int neighbor = geometry.addNet("b");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(neighbor,
                    {.lo = {-past, 0.5, 1}, .hi = {10 + past, 0.7, 2}});
    const NetEstimate est
        = estimate(geometry, stack, model, target, {.diagonal_depth = 0});
    // 2 per µm on the right, and per end half of the 0.6 the neighbors
    // take, of half of the 0.4 they add: all of it from a neighbor
    // running far past the end, none from one ending with the wire, and
    // the rest to ground.
    const double side = 0.3 * kept(0.15, past);
    EXPECT_NEAR(est.couplings.at(neighbor), 20 + (2 * side), 1e-9);
    EXPECT_NEAR(est.ground, 100 + (2 * (0.5 + 0.2 - side)), 1e-9);
  }
}

// A wire running past a neighbor's ends couples to them as the neighbor's
// ends do to it: each end's lateral part, the same seen from either net.
// The wire takes it as the neighbor running on past its end.
TEST(Evaluator, NeighborEndsBeside)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int neighbor = geometry.addNet("b");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(neighbor, {.lo = {4, 0.5, 1}, .hi = {6, 0.7, 2}});
  const EvaluatorOptions options{.diagonal_depth = 0};
  // Per end, half of the 0.6 the neighbors at 0.3 take: 0.15 µm at 2 per
  // µm.
  const NetEstimate from_target
      = estimate(geometry, stack, model, target, options);
  EXPECT_EQ(from_target.ends, 2);
  EXPECT_EQ(from_target.pieces, 3);
  EXPECT_NEAR(from_target.couplings.at(neighbor), (2 * 2) + (2 * 0.3), 1e-5);
  // The pieces there take the table's ground with the neighbor, here the
  // same as without.
  EXPECT_NEAR(from_target.ground, 100 + 1, 1e-9);
  const NetEstimate from_neighbor
      = estimate(geometry, stack, model, neighbor, options);
  EXPECT_NEAR(from_neighbor.couplings.at(target),
              from_target.couplings.at(neighbor),
              1e-5);
  // An end where the neighbor's net turns away is still an end.
  fsv::Geometry bend = geometry;
  bend.addBox(neighbor, {.lo = {5.8, 0.5, 1}, .hi = {6, 3, 2}});
  EXPECT_NEAR(
      estimate(bend, stack, model, target, options).couplings.at(neighbor),
      (2 * 2) + (2 * 0.3),
      1e-5);
  // The net that turns couples the same from its side: its other wire is
  // the longer and counts the corner, but not toward `target`.
  const NetEstimate turned = estimate(bend, stack, model, neighbor, options);
  EXPECT_NEAR(turned.couplings.at(target), (2 * 2) + (2 * 0.3), 1e-5);
  // Past the corner the coupling comes out of the ground. The 0.2 µm of
  // the corner beside `target` takes the table's ground with the neighbor,
  // here the same as without, so its coupling adds to the total: 1.8 µm
  // beside `target` at 10 and 2, the end at 4 with `target` on one side,
  // the other wire's 2.5 µm and its end, and the corner's 0.2 µm at 2.
  EXPECT_NEAR(turned.total(),
              (1.8 * 12) + (0.5 + 0.2) + (2.5 * 10) + 0.5 + (0.2 * 2),
              1e-5);
  // One where the net runs on is none: the end is where that stops.
  fsv::Geometry longer = geometry;
  longer.addBox(neighbor, {.lo = {6, 0.5, 1}, .hi = {8, 0.7, 2}});
  const NetEstimate joined = estimate(longer, stack, model, target, options);
  EXPECT_EQ(joined.pieces, 4);
  EXPECT_NEAR(joined.couplings.at(neighbor), (2 * 4) + (2 * 0.3), 1e-3);
}

// Ends near each other reach less far: two neighbors facing across a gap
// close part of it, and none of it adds up to more than the wire has.
TEST(Evaluator, NeighborEndsNearEachOther)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  const EvaluatorOptions options{.diagonal_depth = 0};
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int neighbor_lo = geometry.addNet("b");
  const int neighbor_hi = geometry.addNet("c");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(neighbor_lo, {.lo = {1, 0.5, 1}, .hi = {4.9, 0.7, 2}});
  geometry.addBox(neighbor_hi, {.lo = {5.1, 0.5, 1}, .hi = {9, 0.7, 2}});
  const NetEstimate est = estimate(geometry, stack, model, target, options);
  // Each over its 3.9 µm, past its outer end, and into the gap of 0.2.
  const double each
      = 2 * (3.9 + (0.15 * kept(0.15, 1)) + (0.15 * kept(0.15, 0.2)));
  EXPECT_NEAR(est.couplings.at(neighbor_lo), each, 1e-4);
  EXPECT_NEAR(est.couplings.at(neighbor_hi), each, 1e-4);
  EXPECT_LT(0.15 * kept(0.15, 0.2), 0.1);
  // Each sees the same from its side: the other, facing its end, leaves
  // the wire as much of the end's part.
  EXPECT_NEAR(estimate(geometry, stack, model, neighbor_lo, options)
                  .couplings.at(target),
              each,
              1e-4);
  EXPECT_NEAR(estimate(geometry, stack, model, neighbor_hi, options)
                  .couplings.at(target),
              each,
              1e-4);
  // The same when the two are boxes of one net that do not touch.
  fsv::Geometry one;
  const int wire = one.addNet("a");
  const int both = one.addNet("b");
  one.addBox(wire, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  one.addBox(both, {.lo = {1, 0.5, 1}, .hi = {4.9, 0.7, 2}});
  one.addBox(both, {.lo = {5.1, 0.5, 1}, .hi = {9, 0.7, 2}});
  EXPECT_NEAR(estimate(one, stack, model, wire, options).couplings.at(both),
              2 * each,
              1e-4);
  // A short wire between many short neighbors keeps its ground.
  fsv::Geometry pads;
  const int short_wire = pads.addNet("w");
  const int short_neighbors = pads.addNet("n");
  pads.addBox(short_wire, {.lo = {0, 0, 1}, .hi = {0.1, 0.05, 2}});
  for (const double x : {0.01, 0.04, 0.07}) {
    pads.addBox(short_neighbors,
                {.lo = {x, 0.35, 1}, .hi = {x + 0.02, 0.36, 2}});
    pads.addBox(short_neighbors,
                {.lo = {x, -0.31, 1}, .hi = {x + 0.02, -0.3, 2}});
  }
  const NetEstimate small = estimate(pads, stack, model, short_wire, options);
  // 10 per µm over 0.1 µm and 0.5 per end.
  EXPECT_NEAR(small.ground, 2, 1e-9);
  EXPECT_GT(small.couplings.at(short_neighbors), 0);
  // No more than a neighbor on each side all along: 3 per µm.
  EXPECT_LE(small.couplings.at(short_neighbors), 0.3 + 1e-9);
}

// A crossing between the wire and a farther plane keeps its coupling: the
// plane stands for the uncovered rest of the pieces beside it.
// A neighbor's end is looked up with what lies on its other side from the
// wire, of whatever net.
TEST(Evaluator, NeighborEndsBesideAnother)
{
  const fsv::Stack stack = twoLayers();
  // An end with a neighbor on one side only couples 0.5 to it, 0.25 µm at
  // 2 per µm; between two, 0.3 to each.
  const Model model = constantModel(0.5);
  const EvaluatorOptions options{.diagonal_depth = 0};
  auto pattern = [](const bool behind, const bool own) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int neighbor = geometry.addNet("b");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(neighbor, {.lo = {2, 0.5, 1}, .hi = {6, 0.7, 2}});
    if (behind) {
      geometry.addBox(own ? target : geometry.addNet("c"),
                      {.lo = {0, 1, 1}, .hi = {10, 1.2, 2}});
    }
    return geometry;
  };
  // The one neighbor of a wire takes 2 per µm.
  auto beside = [](const double length) {
    return 2 * (4 + (length * kept(length, 2)) + (length * kept(length, 4)));
  };
  EXPECT_NEAR(
      estimate(pattern(false, false), stack, model, 0, options).couplings.at(1),
      beside(0.25),
      1e-4);
  EXPECT_NEAR(
      estimate(pattern(true, false), stack, model, 0, options).couplings.at(1),
      beside(0.15),
      1e-4);
  // The net's other wire behind `neighbor` does the same, and sees the
  // first behind `neighbor` in turn.
  EXPECT_NEAR(
      estimate(pattern(true, true), stack, model, 0, options).couplings.at(1),
      2 * beside(0.15),
      1e-4);
}

// A piece's covers take the neighbors as extended. The wire's first
// nanometer has `neighbor` beside it and, once `opposite_neighbor`'s end
// is extended along the wire that runs on past its own end,
// `opposite_neighbor` on the other side; the crossing ahead reaches it
// less between two neighbors. The order of the boxes, which is the order
// the ends are extended in, changes nothing.
TEST(Evaluator, CoversFollowExtendedNeighbors)
{
  const fsv::Stack stack = twoLayers();
  Model model = constantModel();
  // Between neighbors at 0.3 the crossing keeps a quarter of its share.
  model.addCrossing({.layer = "m1", .cover = "m2", .opposite = ""},
                    CrossingTable({1, 3},
                                  {
                                      {.total = 0.2, .cross = 0.175},
                                      {.total = 0.1, .cross = 0.075},
                                      {.total = 0.8, .cross = 0.7},
                                      {.total = 0.4, .cross = 0.3},
                                  },
                                  {0.3}));
  auto pattern = [](const bool neighbor_first) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int neighbor = geometry.addNet("b");
    const int opposite_neighbor = geometry.addNet("c");
    const int farther_neighbor = geometry.addNet("d");
    const int over = geometry.addNet("over");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(target, {.lo = {-1, 0, 1}, .hi = {0, 0.2, 2}});
    geometry.addBox(opposite_neighbor,
                    {.lo = {0.002, -0.5, 1}, .hi = {3, -0.3, 2}});
    const fsv::Box beside{.lo = {-0.5, 0.5, 1}, .hi = {0.001, 0.7, 2}};
    const fsv::Box farther{.lo = {6, 0.5, 1}, .hi = {8, 0.7, 2}};
    if (neighbor_first) {
      geometry.addBox(neighbor, beside);
      geometry.addBox(farther_neighbor, farther);
    } else {
      geometry.addBox(farther_neighbor, farther);
      geometry.addBox(neighbor, beside);
    }
    geometry.addBox(over, {.lo = {0.001, -5, 3}, .hi = {2, 5, 4}});
    return geometry;
  };
  const EvaluatorOptions options{.diagonal_depth = 0};
  const NetEstimate first = estimate(pattern(true), stack, model, 0, options);
  const NetEstimate last = estimate(pattern(false), stack, model, 0, options);
  EXPECT_NEAR(first.total(), last.total(), 1e-9);
  EXPECT_NEAR(first.ground, last.ground, 1e-9);
  EXPECT_NEAR(first.couplings.at(4), last.couplings.at(4), 1e-9);
}

TEST(Evaluator, CrossingInFrontOfAPlane)
{
  fsv::Stack stack;
  stack.addDielectric({.name = "d", .bottom = 0, .top = 10, .eps = 1});
  stack.addConductor(conductorAt("m1", 1, 2));
  stack.addConductor(conductorAt("m2", 3, 4));
  stack.addConductor(conductorAt("m3", 5, 6));
  Model model = constantModel();
  const Model& base = model;
  LateralTable& lateral_table
      = model.addLateral({.layer = "m1", .below = "", .above = "m3"},
                         LateralTable({0.1, 1}, {0.1, 1}));
  for (int width_index = 0; width_index < 2; width_index++) {
    for (int left_index = 0; left_index < 3; left_index++) {
      for (int right_index = 0; right_index < 3; right_index++) {
        lateral_table.set(
            width_index,
            left_index,
            right_index,
            {.ground = 15, .left = 1, .right = 2, .below = 0, .above = 2});
      }
    }
  }
  model.addEnd({.layer = "m1", .below = "", .above = "m3"},
               EndTable(*base.end({.layer = "m1", .below = "", .above = ""})));
  auto couplings = [&](const bool plane) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int crossing_net = geometry.addNet("c");
    const int plane_net = geometry.addNet("p");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(crossing_net, {.lo = {4, -5, 3}, .hi = {5, 5, 4}});
    if (plane) {
      geometry.addBox(plane_net, {.lo = {-20, -20, 5}, .hi = {30, 20, 6}});
    }
    const NetEstimate est
        = estimate(geometry, stack, model, target, {.diagonal_depth = 0});
    const auto at = [&](const int net) {
      return est.couplings.contains(net) ? est.couplings.at(net) : 0.0;
    };
    return std::pair{at(crossing_net), at(plane_net)};
  };
  const auto [alone, none] = couplings(false);
  const auto [crossing, plane] = couplings(true);
  EXPECT_EQ(none, 0);
  // Under the crossing 4 per µm, beside it a share.
  EXPECT_GT(alone, 4);
  EXPECT_NEAR(crossing, alone, 1e-9);
  // The plane takes 2 per µm where the crossing does not cover, less than
  // over the whole 10 µm.
  EXPECT_GT(plane, 0);
  EXPECT_LT(plane, 2 * 10);
}

// A parallel wire takes from ground in proportion to what the piece's
// cover on that side leaves of it: under an m3 plane whose ground is half
// the open one, the m2 wire beside takes half its open part.
TEST(Evaluator, ParallelWireUnderACover)
{
  fsv::Stack stack;
  stack.addDielectric({.name = "d", .bottom = 0, .top = 10, .eps = 1});
  stack.addConductor(conductorAt("m1", 1, 2));
  stack.addConductor(conductorAt("m2", 3, 4));
  stack.addConductor(conductorAt("m3", 5, 6));
  auto ground = [&](const double covered_ground) {
    Model model = constantModel();
    LateralTable& lateral_table
        = model.addLateral({.layer = "m1", .below = "", .above = "m3"},
                           LateralTable({0.1, 1}, {0.1, 1}));
    for (int width_index = 0; width_index < 2; width_index++) {
      for (int left_index = 0; left_index < 3; left_index++) {
        for (int right_index = 0; right_index < 3; right_index++) {
          lateral_table.set(width_index,
                            left_index,
                            right_index,
                            {
                                .ground = covered_ground,
                                .left = 0,
                                .right = 0,
                                .below = 0,
                                .above = 1,
                            });
        }
      }
    }
    model.addEnd(
        {.layer = "m1", .below = "", .above = "m3"},
        EndTable(*model.end({.layer = "m1", .below = "", .above = ""})));
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int parallel = geometry.addNet("d");
    const int plane = geometry.addNet("p");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {4, 0.2, 2}});
    geometry.addBox(parallel, {.lo = {-1, 0.4, 3}, .hi = {5, 0.6, 4}});
    geometry.addBox(plane, {.lo = {-20, -20, 5}, .hi = {30, 20, 6}});
    return estimate(geometry, stack, model, target, {.diagonal_depth = 1})
        .ground;
  };
  // The diagonal takes 8 - 7 + 1 = 2 per µm from ground in the open; with
  // the covered ground 5 against the open 10 it takes 1. The pieces' own
  // ground differs by 5 per µm; over 4 µm, 24 in all.
  EXPECT_NEAR(ground(10) - ground(5), (4 * 5) + (4 * 1), 1e-9);
}

// Between two crossings of different nets, each takes the coupling its
// own crossing keeps over the piece.
TEST(Evaluator, CrossingCouplingSplitsByNet)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int neighbor = geometry.addNet("b");
  const int crossing_lo = geometry.addNet("x");
  const int crossing_hi = geometry.addNet("y");
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
  geometry.addBox(crossing_lo, {.lo = {2, -5, 3}, .hi = {3, 5, 4}});
  geometry.addBox(crossing_hi, {.lo = {8, -5, 3}, .hi = {9, 5, 4}});
  // A neighbor over [3, 4] cuts the gap between the crossings unevenly.
  geometry.addBox(neighbor, {.lo = {3, 0.5, 1}, .hi = {4, 0.7, 2}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  // The crossing table's kept coupling, d × share, is 0.7 at 1, 0.9 at 3
  // and beyond, and linear between: 0.8 at 2. The plane couples 4 per µm.
  // Over [0, 2], `crossing_lo` keeps 0.8 one-sided, so 1.6; over [4, 8],
  // `crossing_lo` (1 to 4 away) keeps 0.2 and `crossing_hi` (0 to 4 away)
  // 0.9, of the 2.2 the piece couples to the crossings. The ends take the
  // plane's 0.5 at the share kept at the end itself: the kept coupling
  // grows 0.1 per µm at 2 from `crossing_lo` and 0.7 per µm at 1 from
  // `crossing_hi`, half of it on one side.
  EXPECT_NEAR(est.couplings.at(crossing_lo),
              1.6 + 4 + 1.4 + 2.2 * 0.2 / 1.1 + 0.05 * 0.5,
              1e-9);
  EXPECT_NEAR(est.couplings.at(crossing_hi),
              2.2 * 0.9 / 1.1 + 4 + 1.4 + 0.35 * 0.5,
              1e-9);
  // On the right: 2 per µm over `neighbor` and the 0.15 µm past each of
  // its ends.
  EXPECT_NEAR(est.couplings.at(neighbor),
              2 * (1 + (0.15 * kept(0.15, 3)) + (0.15 * kept(0.15, 6))),
              1e-4);
}

TEST(Evaluator, DiagonalWires)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  const int neighbor = geometry.addNet("b");
  const int diagonal = geometry.addNet("d");
  // Wire `target` along x over [0, 4]; `neighbor` beside it on its layer
  // over [0, 4]; `diagonal` on m2 beside it (not over it) over [1, 3],
  // beyond `neighbor`.
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {4, 0.2, 2}});
  geometry.addBox(neighbor, {.lo = {0, 0.5, 1}, .hi = {4, 0.7, 2}});
  geometry.addBox(diagonal, {.lo = {1, 0.9, 3}, .hi = {3, 1.1, 4}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.pieces, 3);
  // `diagonal` couples 7 per µm over its 2 µm, and takes 1 per µm from
  // `neighbor` there.
  ASSERT_TRUE(est.couplings.contains(diagonal));
  EXPECT_DOUBLE_EQ(est.couplings.at(diagonal), 14);
  // `neighbor` at both ends: each adds 0.2, and gives `neighbor` none of
  // it, since `neighbor` ends there too.
  EXPECT_NEAR(est.couplings.at(neighbor), 2 * 4 - 2, 1e-12);
  // The rest of `diagonal`'s total delta (8 - 7 + 1 = 2 per µm) lands on
  // the ground.
  EXPECT_NEAR(est.ground, 10 * 4 + 2 * 2 + 2 * (0.5 + 0.2), 1e-12);

  // The same wire of the net's own on m2 shields like any other but adds
  // no coupling: the m1 wire's 40 + 4 of shielding + 1 of ends, plus the
  // m2 wire's own 60 + 3 of ends.
  fsv::Geometry own;
  const int own_net = own.addNet("n");
  own.addBox(own_net, {.lo = {0, 0, 1}, .hi = {4, 0.2, 2}});
  own.addBox(own_net, {.lo = {1, 0.9, 3}, .hi = {3, 1.1, 4}});
  const NetEstimate self = estimate(own, stack, model, own_net);
  EXPECT_TRUE(self.couplings.empty());
  EXPECT_DOUBLE_EQ(self.ground, 40 + 4 + 1 + 60 + 3);
}

TEST(Evaluator, ContinuationsAndVias)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  fsv::Geometry geometry;
  const int target = geometry.addNet("a");
  // An L: a wire along x then along y, with a via to m2 at the far end.
  geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {5, 0.2, 2}});
  geometry.addBox(target, {.lo = {4.8, 0, 1}, .hi = {5, 6, 2}});
  geometry.addBox(target, {.lo = {4.8, 5.8, 2}, .hi = {5, 6, 3}});
  geometry.addBox(target, {.lo = {4.8, 5.8, 3}, .hi = {5, 6, 4}});
  const NetEstimate est = estimate(geometry, stack, model, target);
  EXPECT_EQ(est.wires, 3);
  EXPECT_EQ(est.vias, 1);
  // The corner joins the two wires: one line end each at the free ends,
  // and the m2 pad has two.
  EXPECT_EQ(est.ends, 4);
  EXPECT_TRUE(est.couplings.empty());
  EXPECT_GT(est.ground, 0);

  fsv::Geometry bad;
  const int bad_net = bad.addNet("z");
  bad.addBox(bad_net, {.lo = {0, 0, 2.5}, .hi = {1, 1, 2.7}});
  EXPECT_THROW(estimate(bad, stack, model, bad_net), std::invalid_argument);
}

}  // namespace
}  // namespace pex

namespace pex {
namespace {

// Boxes past a layer's reaches change nothing: the result from only the
// boxes within the radius equals the one from every box, bit for bit, and
// each part names the boxes it joins.
TEST(Evaluator, RadiusAndAttribution)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  const Evaluator evaluator(stack, model, 1000);
  ASSERT_EQ(evaluator.layerCount(), 2);
  EXPECT_EQ(evaluator.layerName(0), "m1");
  // The farthest of the lateral spacing (1), the crossing gap (3), the
  // facing gap (0.6) and the diagonal gap (1), in database units.
  EXPECT_EQ(evaluator.radius(0), 3000);
  enum : NetIndex
  {
    kTarget,
    kNeighbor,
    kFarNeighbor,
    kCrossing,
    kFarCrossing,
    kDiagonal,
    kFarDiagonal,
  };
  const std::vector<EvalBox> boxes{
      // The target, along x.
      {.net = kTarget, .layer = 0, .rect = odb::Rect(0, 0, 4000, 200)},
      // A neighbor 0.3 away.
      {.net = kNeighbor, .layer = 0, .rect = odb::Rect(0, 500, 4000, 700)},
      // Past the lateral reach.
      {.net = kFarNeighbor, .layer = 0, .rect = odb::Rect(0, 2200, 4000, 2400)},
      // A crossing over the wire.
      {
          .net = kCrossing,
          .layer = 1,
          .rect = odb::Rect(2000, -5000, 3000, 5000),
      },
      // A crossing 5 past the end.
      {
          .net = kFarCrossing,
          .layer = 1,
          .rect = odb::Rect(9000, -5000, 10000, 5000),
      },
      // A parallel wire 0.5 beside.
      {.net = kDiagonal, .layer = 1, .rect = odb::Rect(0, -700, 4000, -500)},
      // One past the diagonal reach.
      {
          .net = kFarDiagonal,
          .layer = 1,
          .rect = odb::Rect(0, -2700, 4000, -2500),
      },
  };
  auto all = [&](int, std::vector<int>& out) {
    for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
      out.push_back(i);
    }
  };
  // Within the radius of the target box in x-y.
  auto near = [&](const int box, std::vector<int>& out) {
    const odb::Rect reach
        = boxes[box].rect.bloat(evaluator.radius(boxes[box].layer));
    for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
      if (boxes[i].rect.intersects(reach)) {
        out.push_back(i);
      }
    }
  };
  std::vector<Contribution> from_all;
  std::vector<Contribution> from_near;
  evaluator.evaluate(boxes, {kTarget}, all, from_all);
  evaluator.evaluate(boxes, {kTarget}, near, from_near);
  ASSERT_EQ(from_all.size(), from_near.size());
  for (size_t i = 0; i < from_all.size(); i++) {
    EXPECT_EQ(from_all[i].box, from_near[i].box);
    EXPECT_EQ(from_all[i].other, from_near[i].other);
    EXPECT_EQ(from_all[i].source, from_near[i].source);
    EXPECT_EQ(from_all[i].ground, from_near[i].ground);
    EXPECT_EQ(from_all[i].value, from_near[i].value);
    EXPECT_EQ(from_all[i].at, from_near[i].at);
  }
  std::map<int, double> by_box;
  for (const Contribution& contribution : from_all) {
    EXPECT_EQ(contribution.box, kTarget);
    EXPECT_GE(contribution.at, 0);
    EXPECT_LE(contribution.at, 4000);
    if (contribution.other >= 0) {
      by_box[contribution.other] += contribution.value;
    }
  }
  EXPECT_GT(by_box[kNeighbor], 0);
  EXPECT_GT(by_box[kCrossing], 0);
  EXPECT_GT(by_box[kDiagonal], 0);
  EXPECT_FALSE(by_box.contains(kFarNeighbor));
  EXPECT_FALSE(by_box.contains(kFarCrossing));
  EXPECT_FALSE(by_box.contains(kFarDiagonal));
}

// Answers each question from every box by the conditions of its
// definition, giving every box that meets them, not the nearest alone.
class EveryBox : public Surroundings
{
 public:
  explicit EveryBox(const std::vector<EvalBox>& boxes) : boxes_(boxes) {}

  void overlapping(const int layer,
                   const odb::Rect& rect,
                   std::vector<int>& out) override
  {
    give(layer, out, [&](const odb::Rect& candidate) {
      return rect.intersects(candidate);
    });
  }

  void beside(const int layer,
              const BesideQuery& query,
              std::vector<int>& out) override
  {
    const odb::Orientation2D axis = query.axis;
    const odb::Orientation2D across = axis.turn_90();
    give(layer, out, [&](const odb::Rect& candidate) {
      const int64_t gap
          = query.high
                ? int64_t{candidate.low(across)} - query.rect.high(across)
                : int64_t{query.rect.low(across)} - candidate.high(across);
      return gap >= query.min_gap && gap <= query.reach
             && std::min(query.rect.high(axis), candidate.high(axis))
                    > std::max(query.rect.low(axis), candidate.low(axis))
             && query.within.intersects(candidate);
    });
  }

  void past(const int layer,
            const PastQuery& query,
            std::vector<int>& out) override
  {
    const odb::Orientation2D axis = query.axis;
    const odb::Orientation2D across = axis.turn_90();
    give(layer, out, [&](const odb::Rect& candidate) {
      const int64_t gap
          = query.high ? int64_t{candidate.low(axis)} - query.rect.high(axis)
                       : int64_t{query.rect.low(axis)} - candidate.high(axis);
      const int overlap
          = std::min(query.rect.high(across), candidate.high(across))
            - std::max(query.rect.low(across), candidate.low(across));
      return gap >= 0 && gap <= query.reach && overlap >= query.overlap;
    });
  }

 private:
  // Appends the boxes of `layer` that `meets` holds for.
  template <class F>
  void give(const int layer, std::vector<int>& out, const F& meets) const
  {
    for (int i = 0; std::cmp_less(i, boxes_.size()); i++) {
      if (boxes_[i].layer == layer && meets(boxes_[i].rect)) {
        out.push_back(i);
      }
    }
  }

  const std::vector<EvalBox>& boxes_;
};

// A box gathers every box that counts for it: a wire's and a square's
// results from the boxes gathered equal those from every box, bit for
// bit. Past an end only boxes over the box's line are asked for, and the
// nearest of them counts.
TEST(Evaluator, GatherHoldsWhatCounts)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  const Evaluator evaluator(stack, model, 1000);
  enum
  {
    kWire,
    kSquare,
    kPastOnLine,
    kPastOffLine,
  };
  const std::vector<EvalBox> boxes{
      // A wire along x, with a crossing 2 past its end over its line and
      // one as far past it beside the line.
      {.net = 0, .layer = 0, .rect = odb::Rect(0, 0, 4000, 200)},
      {.net = 1, .layer = 0, .rect = odb::Rect(20000, 0, 20200, 200)},
      {.net = 2, .layer = 1, .rect = odb::Rect(6000, -5000, 7000, 5000)},
      {.net = 3, .layer = 1, .rect = odb::Rect(6000, 400, 7000, 900)},
      // Beside the wire on its layer and the next, and over it.
      {.net = 4, .layer = 0, .rect = odb::Rect(0, 500, 4000, 700)},
      {.net = 5, .layer = 1, .rect = odb::Rect(0, -700, 4000, -500)},
      {.net = 6, .layer = 1, .rect = odb::Rect(2000, -5000, 3000, 5000)},
      // Around the square: beside it along each axis on its layer, past
      // it along each axis on the next, and a wire beside it there.
      {.net = 7, .layer = 0, .rect = odb::Rect(20000, 500, 20200, 700)},
      {.net = 8, .layer = 0, .rect = odb::Rect(20500, 0, 20700, 200)},
      {.net = 9, .layer = 1, .rect = odb::Rect(22000, -100, 22300, 300)},
      {.net = 10, .layer = 1, .rect = odb::Rect(19900, 2000, 20300, 2300)},
      {.net = 11, .layer = 1, .rect = odb::Rect(19000, -700, 21000, -500)},
  };
  auto all = [&](int, std::vector<int>& out) {
    for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
      out.push_back(i);
    }
  };
  EveryBox around(boxes);
  auto gathered = [&](const int box, std::vector<int>& out) {
    evaluator.gather(boxes, box, around, out);
  };
  for (const int target : {kWire, kSquare}) {
    std::vector<Contribution> from_all;
    std::vector<Contribution> from_gathered;
    evaluator.evaluate(boxes, {target}, all, from_all);
    evaluator.evaluate(boxes, {target}, gathered, from_gathered);
    ASSERT_EQ(from_all.size(), from_gathered.size());
    for (size_t i = 0; i < from_all.size(); i++) {
      EXPECT_EQ(from_all[i].other, from_gathered[i].other);
      EXPECT_EQ(from_all[i].source, from_gathered[i].source);
      EXPECT_EQ(from_all[i].ground, from_gathered[i].ground);
      EXPECT_EQ(from_all[i].value, from_gathered[i].value);
      EXPECT_EQ(from_all[i].at, from_gathered[i].at);
    }
    std::map<int, double> by_box;
    for (const Contribution& contribution : from_all) {
      if (contribution.other >= 0) {
        by_box[contribution.other] += contribution.value;
      }
    }
    if (target == kWire) {
      EXPECT_GT(by_box[kPastOnLine], 0);
      EXPECT_FALSE(by_box.contains(kPastOffLine));
    } else {
      // Every box around the square counts.
      for (int i = 7; std::cmp_less(i, boxes.size()); i++) {
        EXPECT_GT(by_box[i], 0) << i;
      }
    }
  }
  // The box beside the line past the wire's end is not gathered.
  std::vector<int> near;
  gathered(kWire, near);
  EXPECT_TRUE(std::ranges::find(near, kPastOnLine) != near.end());
  EXPECT_TRUE(std::ranges::find(near, kPastOffLine) == near.end());
}

// A pad on a wire of its net is estimated along the wire, whichever way the
// pad is longer: its parts beside the wire widen the wire there, and only an
// end of it past the wire's is a line end. The constant model gives 10 per µm
// of wire at any width and 0.5 per line end.
TEST(Evaluator, PadTakesItsWiresAxis)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  {
    // A pad 0.26 along a wire and 0.4 across it, in the middle: the wire's
    // two ends are the only ones, and the pad counts its 0.26 of the wire.
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(target, {.lo = {4.87, -0.1, 1}, .hi = {5.13, 0.3, 2}});
    const NetEstimate est = estimate(geometry, stack, model, target);
    EXPECT_EQ(est.wires, 2);
    EXPECT_EQ(est.ends, 2);
    EXPECT_NEAR(est.ground, (10 * 10) + (2 * 0.5), 1e-9);
  }
  {
    // The same with the pad as long along the wire as the wire is wide: the
    // pad, wider across the wire, still counts their overlap, once.
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(target, {.lo = {4.9, -0.08, 1}, .hi = {5.1, 0.28, 2}});
    const NetEstimate est = estimate(geometry, stack, model, target);
    EXPECT_EQ(est.ends, 2);
    EXPECT_NEAR(est.ground, (10 * 10) + (2 * 0.5), 1e-9);
  }
  {
    // A square pad over a wire's end and 0.05 past it: the pad's far end is
    // the one line end there.
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(target, {.lo = {9.75, -0.05, 1}, .hi = {10.05, 0.25, 2}});
    const NetEstimate est = estimate(geometry, stack, model, target);
    EXPECT_EQ(est.ends, 2);
    EXPECT_NEAR(est.ground, (10 * 10.05) + (2 * 0.5), 1e-9);
  }
  {
    // With a second wire of the net leaving the pad the other way, the pad
    // keeps its own long axis, and its end away from that wire is a line
    // end: the wires' three and the pad's one.
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(target, {.lo = {4.9, 0, 1}, .hi = {5.1, 5, 2}});
    geometry.addBox(target, {.lo = {4.87, -0.1, 1}, .hi = {5.13, 0.3, 2}});
    const NetEstimate est = estimate(geometry, stack, model, target);
    EXPECT_EQ(est.ends, 4);
  }
  {
    // A pin is not a wire: a pad on its net's pin alone keeps its own long
    // axis and both its ends.
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    const int pins = geometry.addNet("a pins");
    geometry.addBox(pins, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    geometry.addBox(target, {.lo = {4.87, -0.1, 1}, .hi = {5.13, 0.3, 2}});
    const NetEstimate est
        = estimate(geometry, stack, model, target, {}, kEstimateDbu, pins);
    EXPECT_EQ(est.wires, 1);
    EXPECT_EQ(est.ends, 2);
  }
}

// A pad and a wire of a net that end together have one line end between
// them: the pad's when it is wider than the wire, else the wire's.
TEST(Evaluator, PadAndWireEndingTogetherKeepOneEnd)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  for (const double pad_side : {-0.03, 0.0}) {
    fsv::Geometry geometry;
    const int target = geometry.addNet("a");
    geometry.addBox(target, {.lo = {0, 0, 1}, .hi = {10, 0.2, 2}});
    // 0.3 along the wire up to its end, and 0.26 or 0.2 across it.
    geometry.addBox(target,
                    {.lo = {9.7, pad_side, 1}, .hi = {10, 0.2 - pad_side, 2}});
    const NetEstimate est = estimate(geometry, stack, model, target);
    EXPECT_EQ(est.ends, 2) << pad_side;
    EXPECT_NEAR(est.ground, (10 * 10) + (2 * 0.5), 1e-9) << pad_side;
  }
}

// A pad estimated along its wire gathers along the wire too: a crossing
// past the pad's end over the wire's line counts for it, from the boxes
// gathered as from every box.
TEST(Evaluator, GatherFollowsAPadsAxis)
{
  const fsv::Stack stack = twoLayers();
  const Model model = constantModel();
  const Evaluator evaluator(stack, model, 1000);
  enum
  {
    kWire,
    kPad,
    kPastOnLine,
    kFacing,
  };
  const std::vector<EvalBox> boxes{
      // A wire along x and a pad over its end, longer across the wire.
      {.net = 0, .layer = 0, .rect = odb::Rect(0, 0, 4000, 200)},
      {.net = 0, .layer = 0, .rect = odb::Rect(3900, -100, 4160, 300)},
      // Past the pad along the wire: a crossing on the next layer, and a
      // wire facing the pad's end.
      {.net = 1, .layer = 1, .rect = odb::Rect(6000, -5000, 7000, 5000)},
      {.net = 2, .layer = 0, .rect = odb::Rect(4500, 0, 8000, 200)},
  };
  auto all = [&](int, std::vector<int>& out) {
    for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
      out.push_back(i);
    }
  };
  EveryBox around(boxes);
  auto gathered = [&](const int box, std::vector<int>& out) {
    evaluator.gather(boxes, box, around, out);
  };
  std::vector<Contribution> from_all;
  std::vector<Contribution> from_gathered;
  evaluator.evaluate(boxes, {kPad}, all, from_all);
  evaluator.evaluate(boxes, {kPad}, gathered, from_gathered);
  ASSERT_EQ(from_all.size(), from_gathered.size());
  std::map<int, double> by_box;
  for (size_t i = 0; i < from_all.size(); i++) {
    EXPECT_EQ(from_all[i].other, from_gathered[i].other);
    EXPECT_EQ(from_all[i].source, from_gathered[i].source);
    EXPECT_EQ(from_all[i].value, from_gathered[i].value);
    // A part of the pad lies at the pad's center along its own long axis.
    EXPECT_EQ(from_all[i].at, 100);
    if (from_all[i].other >= 0) {
      by_box[from_all[i].other] += from_all[i].value;
    }
  }
  EXPECT_GT(by_box[kPastOnLine], 0);
  EXPECT_GT(by_box[kFacing], 0);
}

// A via stack's overlapping pads become their bounding box; a wire, a pad
// of another net or layer, and a pad that would leave much of the box
// empty stay as they are.
TEST(Evaluator, MergePads)
{
  std::vector<EvalBox> boxes{
      {.net = 0, .layer = 0, .rect = odb::Rect(0, 0, 1000, 140)},  // wire
      {.net = 0, .layer = 1, .rect = odb::Rect(0, 0, 330, 330)},
      {.net = 0, .layer = 1, .rect = odb::Rect(5, -25, 325, 355)},
      {.net = 1, .layer = 1, .rect = odb::Rect(0, 0, 330, 330)},
      {.net = 0, .layer = 2, .rect = odb::Rect(0, 0, 330, 330)},
      {.net = 0, .layer = 2, .rect = odb::Rect(300, 300, 630, 630)},
  };
  const std::vector<int> from = mergePads(boxes, 1);
  EXPECT_EQ(from, (std::vector<int>{1, 3, 4, 5}));
  ASSERT_EQ(boxes.size(), 5);
  EXPECT_EQ(boxes[0].rect, odb::Rect(0, 0, 1000, 140));
  EXPECT_EQ(boxes[1].rect, odb::Rect(0, -25, 330, 355));
  EXPECT_EQ(boxes[2].rect, odb::Rect(0, 0, 330, 330));
  EXPECT_EQ(boxes[3].rect, odb::Rect(0, 0, 330, 330));
  EXPECT_EQ(boxes[4].rect, odb::Rect(300, 300, 630, 630));
}

}  // namespace
}  // namespace pex
