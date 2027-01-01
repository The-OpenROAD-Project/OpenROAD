// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/pex/Model.h"

namespace pex {
namespace {

// The key every table of these tests is stored under.
LateralKey tableKey()
{
  return {.layer = "m2", .below = "m1", .above = ""};
}

// A table whose ground is linear in the width and in the logarithms of the
// spacings, and whose couplings are exponential in the logarithm of their
// own spacing, with the open column apart. Both sides follow the same
// formula, as the table's mirror symmetry requires.
Model logLinearModel()
{
  Model model;
  LateralTable& table = model.addLateral(
      tableKey(), LateralTable({0.1, 0.2, 0.4, 0.8}, {0.1, 0.3, 0.9}));
  const int open = static_cast<int>(table.spacings().size());
  for (int width_index = 0; width_index < 4; width_index++) {
    for (int left_index = 0; left_index <= open; left_index++) {
      for (int right_index = 0; right_index <= open; right_index++) {
        LateralCap cap;
        const double width = table.widths()[width_index];
        const double log_left
            = left_index == open ? 0 : std::log(table.spacings()[left_index]);
        const double log_right
            = right_index == open ? 0 : std::log(table.spacings()[right_index]);
        cap.ground = 1 + 0.5 * width + 0.1 * (log_left + log_right);
        cap.left = left_index == open
                       ? 0
                       : std::exp(0.2 - 0.3 * log_left) + 0.05 * width;
        cap.right = right_index == open
                        ? 0
                        : std::exp(0.2 - 0.3 * log_right) + 0.05 * width;
        table.set(width_index, left_index, right_index, cap);
      }
    }
  }
  return model;
}

TEST(Model, TableIndexingAndValidation)
{
  LateralTable table({1, 2}, {1, 2, 3});
  EXPECT_EQ(table.spacingCount(), 4);
  EXPECT_EQ(table.values().size(), 2u * 4 * 4);
  table.set(
      1, 3, 2, {.ground = 0, .left = 5, .right = 6, .below = 0, .above = 0});
  EXPECT_EQ(table.values()[16 + 12 + 2].left, 5);
  EXPECT_EQ(table.at(1, 3, 2).left, 5);
  // The mirror point holds the same value with the sides swapped.
  EXPECT_EQ(table.at(1, 2, 3).left, 6);
  EXPECT_EQ(table.at(1, 2, 3).right, 5);
  // Grids must be ascending and positive; values finite and on the grid.
  EXPECT_THROW(LateralTable({}, {1}), std::invalid_argument);
  EXPECT_THROW(LateralTable({2, 1}, {1}), std::invalid_argument);
  EXPECT_THROW(LateralTable({1}, {0, 1}), std::invalid_argument);
  EXPECT_THROW(table.set(2, 0, 0, {}), std::invalid_argument);
  EXPECT_THROW(table.set(0, 4, 0, {}), std::invalid_argument);
  EXPECT_THROW(table.set(0, 0, 0, {std::numeric_limits<double>::infinity()}),
               std::invalid_argument);
  EXPECT_THROW(CrossingTable({1, 1}, {{}, {}}), std::invalid_argument);
  EXPECT_THROW(CrossingTable({1}, {}), std::invalid_argument);
  EXPECT_THROW(CrossingTable({1}, {{std::nan(""), 0}}), std::invalid_argument);
  EXPECT_THROW(DiagonalTable({1}, {}, {1}, {1}), std::invalid_argument);
  EXPECT_NO_THROW(DiagonalTable({1}, {-1, 0}, {1}, {1}));
  EXPECT_THROW(EndTable({}), std::invalid_argument);
  EXPECT_THROW(EndTable({1}, {0.2, 0.1}), std::invalid_argument);
  EXPECT_THROW(EndTable({1}, {}, {-1}), std::invalid_argument);
  EndTable end_table({1}, {0.1}, {0.2});
  EXPECT_EQ(end_table.values().size(), 1u * 2 * 2);
  EXPECT_THROW(end_table.set(0, 2, 0, {}), std::invalid_argument);
  EXPECT_THROW(end_table.set(0, 0, 0, {std::nan("")}), std::invalid_argument);
}

TEST(Model, ExactAtGridPoints)
{
  const Model model = logLinearModel();
  const LateralTable& table = *model.lateral(tableKey());
  for (int width_index = 0; width_index < 4; width_index++) {
    for (int left_index = 0; left_index < 3; left_index++) {
      for (int right_index = 0; right_index < 3; right_index++) {
        const LateralCap actual = model.lateral(tableKey(),
                                                table.widths()[width_index],
                                                table.spacings()[left_index],
                                                table.spacings()[right_index]);
        const LateralCap& expected
            = table.at(width_index, left_index, right_index);
        EXPECT_DOUBLE_EQ(actual.ground, expected.ground);
        EXPECT_DOUBLE_EQ(actual.left, expected.left);
        EXPECT_DOUBLE_EQ(actual.right, expected.right);
      }
    }
  }
}

TEST(Model, InterpolatesWidthLinearlyAndSpacingsInTheLogarithms)
{
  const Model model = logLinearModel();
  // At a grid width, the spacings interpolate in their logarithms: the
  // ground linearly, a coupling geometrically along its own side.
  const double width = 0.2;
  const double spacing_left = std::sqrt(0.1 * 0.3);
  const double spacing_right = std::sqrt(0.3 * 0.9);
  const LateralCap between_spacings
      = model.lateral(tableKey(), width, spacing_left, spacing_right);
  EXPECT_NEAR(between_spacings.ground,
              1 + 0.5 * width
                  + 0.1 * (std::log(spacing_left) + std::log(spacing_right)),
              1e-12);
  const double left_lo = std::exp(0.2 - 0.3 * std::log(0.1)) + 0.05 * width;
  const double left_hi = std::exp(0.2 - 0.3 * std::log(0.3)) + 0.05 * width;
  EXPECT_NEAR(between_spacings.left, std::sqrt(left_lo * left_hi), 1e-12);
  const double right_lo = std::exp(0.2 - 0.3 * std::log(0.3)) + 0.05 * width;
  const double right_hi = std::exp(0.2 - 0.3 * std::log(0.9)) + 0.05 * width;
  EXPECT_NEAR(between_spacings.right, std::sqrt(right_lo * right_hi), 1e-12);
  // At grid spacings, the width interpolates linearly.
  const LateralCap between_widths = model.lateral(tableKey(), 0.3, 0.3, 0.9);
  EXPECT_NEAR(between_widths.ground,
              1 + 0.5 * 0.3 + 0.1 * (std::log(0.3) + std::log(0.9)),
              1e-12);
  EXPECT_NEAR(between_widths.left,
              std::exp(0.2 - 0.3 * std::log(0.3)) + 0.05 * 0.3,
              1e-12);
}

TEST(Model, OpenSidesAndClampedWidth)
{
  const Model model = logLinearModel();
  const LateralTable& table = *model.lateral(tableKey());
  const LateralCap open = model.lateral(tableKey(), 0.2, -1, 5);
  const LateralCap& expected = table.at(1, 3, 3);
  EXPECT_DOUBLE_EQ(open.ground, expected.ground);
  EXPECT_EQ(open.left, 0);
  EXPECT_EQ(open.right, 0);
  // Beyond the last spacing is open; the last spacing itself is not.
  EXPECT_EQ(model.lateral(tableKey(), 0.2, 0.9, 0.9).left,
            table.at(1, 2, 2).left);
  EXPECT_EQ(model.lateral(tableKey(), 0.2, 0.91, 0.9).left, 0);

  const LateralCap narrow = model.lateral(tableKey(), 0.01, 0.1, 0.1);
  EXPECT_DOUBLE_EQ(narrow.ground, table.at(0, 0, 0).ground);
  // Wider than the grid: the ground keeps growing with the width (here by
  // 0.5 per µm), the couplings stay at the widest wire's.
  const LateralCap wide = model.lateral(tableKey(), 10, 0.1, 0.1);
  EXPECT_NEAR(wide.ground, table.at(3, 0, 0).ground + 0.5 * (10 - 0.8), 1e-12);
  EXPECT_DOUBLE_EQ(wide.left, table.at(3, 0, 0).left);
}

TEST(Model, CrossingShareOverGaps)
{
  Model model;
  model.addCrossing({.layer = "m2", .cover = "m3", .opposite = ""},
                    CrossingTable({1, 3},
                                  {
                                      {.total = 0.8, .cross = 0.7},
                                      {.total = 0.4, .cross = 0.3},
                                  }));
  const CrossingKey key{.layer = "m2", .cover = "m3", .opposite = ""};
  EXPECT_EQ(model.crossing(key, 0).total, 1);
  EXPECT_EQ(model.crossing(key, 0).cross, 1);
  EXPECT_DOUBLE_EQ(model.crossing(key, 1).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossing(key, 3).cross, 0.3);
  // The kept amount gap × share is 0.8 at 1 and 1.2 at 3, linear between
  // (0, 0) and the points: 0.4 at 0.5 and 1.0 at 2.
  EXPECT_DOUBLE_EQ(model.crossingKept(key, 0.5).total, 0.4);
  EXPECT_DOUBLE_EQ(model.crossing(key, 0.5).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossingKept(key, 2).total, 1.0);
  EXPECT_DOUBLE_EQ(model.crossing(key, 2).total, 0.5);
  // Past the last gap the kept amount stays.
  EXPECT_DOUBLE_EQ(model.crossingKept(key, 6).total, 1.2);
  EXPECT_DOUBLE_EQ(model.crossing(key, 6).total, 0.2);
  // The one-sided share is the kept amount's slope: 0.8 up to the first
  // gap, 0.2 to the second, 0 beyond; under the crossing it is 1.
  EXPECT_EQ(model.crossingOneSided(key, 0).total, 1);
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 0.5).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 1).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 2).total, 0.2);
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 2.9).total, 0.2);
  EXPECT_EQ(model.crossingOneSided(key, 4).total, 0);
  // cross: 0.7 at 1 and 0.9 at 3, so slopes 0.7 and 0.1.
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 0.5).cross, 0.7);
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 2).cross, 0.1);
  // The two-sided share over a gap is the mean of the one-sided shares.
  for (const double gap : {0.3, 1.0, 1.7, 2.9, 3.0, 5.0}) {
    double sum = 0;
    const int samples = 10000;
    for (int i = 0; i < samples; i++) {
      sum += model.crossingOneSided(key, (i + 0.5) * gap / samples).total;
    }
    EXPECT_NEAR(model.crossing(key, gap).total, sum / samples, 1e-3);
  }
  EXPECT_THROW(model.crossing({"m2", "m4", ""}, 1), std::out_of_range);
}

// With neighbors, each side takes half from its spacing's column.
TEST(Model, CrossingShareWithNeighbors)
{
  EXPECT_THROW(CrossingTable({1}, {{0.5, 0.5}}, {0.1}), std::invalid_argument);
  Model model;
  const CrossingKey key{.layer = "m2", .cover = "m3", .opposite = ""};
  // At 0.1 the share over a gap of 1 is 0.4, at 0.4 0.6, with no neighbor
  // 0.8.
  model.addCrossing(key,
                    CrossingTable({1},
                                  {
                                      {.total = 0.4, .cross = 0.3},
                                      {.total = 0.6, .cross = 0.5},
                                      {.total = 0.8, .cross = 0.7},
                                  },
                                  {0.1, 0.4}));
  EXPECT_DOUBLE_EQ(model.crossing(key, 1).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossing(key, 1, 0.1, 0.1).total, 0.4);
  EXPECT_DOUBLE_EQ(model.crossing(key, 1, 0.1, -1).total, 0.6);
  // Halfway in the spacing's logarithm; past the last, none.
  EXPECT_DOUBLE_EQ(model.crossing(key, 1, 0.2, 0.2).cross, 0.4);
  EXPECT_DOUBLE_EQ(model.crossing(key, 1, 0.5, 0.5).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossingKept(key, 0.5, 0.4, 0.4).total, 0.3);
  EXPECT_DOUBLE_EQ(model.crossingOneSided(key, 0.5, 0.1, 0.4).total, 0.5);
  // The spacings placed on the table's columns once give the same kept
  // amounts at every distance.
  const CrossingTable& table = *model.crossing(key);
  for (const auto& [left, right] : {
           std::pair{0.1, 0.1},
           std::pair{0.1, 0.4},
           std::pair{0.2, -1.0},
           std::pair{-1.0, -1.0},
           std::pair{0.3, 0.7},
       }) {
    const CrossingSides sides = Model::crossingSides(table, left, right);
    EXPECT_EQ(sides.same, left == right);
    for (const double distance : {-1.0, 0.0, 0.3, 1.0, 2.5}) {
      const CrossingShare placed = Model::crossingKept(table, distance, sides);
      const CrossingShare direct
          = Model::crossingKept(table, distance, left, right);
      EXPECT_EQ(placed.total, direct.total);
      EXPECT_EQ(placed.cross, direct.cross);
    }
  }
  EXPECT_DOUBLE_EQ(
      Model::crossingKept(table, 1, Model::crossingSides(table, 0.1, -1)).total,
      0.6);
}

// A table whose kept amount dips between gaps (noise at a saturated gap)
// never takes capacitance away: the share is held, not reduced.
TEST(Model, CrossingShareNeverNegative)
{
  Model model;
  model.addCrossing({.layer = "m2", .cover = "m3", .opposite = ""},
                    CrossingTable({1, 2},
                                  {
                                      {.total = 0.8, .cross = 0.7},
                                      {.total = 0.3, .cross = 0.3},
                                  }));
  const CrossingKey key{.layer = "m2", .cover = "m3", .opposite = ""};
  // Kept 0.8 at 1 but 0.6 at 2: the slope would be -0.2.
  EXPECT_EQ(model.crossingOneSided(key, 1.5).total, 0);
  EXPECT_DOUBLE_EQ(model.crossingKept(key, 2).total, 0.8);
  EXPECT_DOUBLE_EQ(model.crossing(key, 2).total, 0.4);
  for (int step = 0; step < 300; step++) {
    const double distance = step * 0.01;
    EXPECT_GE(model.crossingOneSided(key, distance).total, 0);
    EXPECT_LE(model.crossingOneSided(key, distance).cross, 1);
    EXPECT_GE(model.crossingKept(key, distance).cross, 0);
  }
}

// A single crossing keeps as much of its effect as it runs past the
// wire, and the wire past it.
TEST(Model, CrossingReach)
{
  Model model;
  const CrossingKey key{.layer = "m2", .cover = "m3", .opposite = ""};
  CrossingTable table(
      {1, 3}, {{.total = 0.8, .cross = 0.7}, {.total = 0.4, .cross = 0.3}});
  model.addCrossing(key, table);
  EXPECT_EQ(model.crossingReach(key, 0, 1, 0, 0).total, 1);
  CrossingReach reach;
  reach.width = 0.2;
  reach.past = {0, 1};
  reach.extents = {0, 1, 4};
  reach.values = {
      {.total = 0.5, .cross = 0.4},
      {.total = 0.8, .cross = 0.7},
      {.total = 1, .cross = 1},
      {.total = 0.3, .cross = 0.2},
      {.total = 0.6, .cross = 0.5},
      {.total = 1, .cross = 1},
  };
  table.setReach(reach);
  model.addCrossing(key, table);
  // Under the crossing: the ratio at no past, each side of the crossing
  // half; running on past the last extent keeps all.
  EXPECT_DOUBLE_EQ(model.crossingReach(key, 0, 0, 0, 0).total, 0.5);
  EXPECT_DOUBLE_EQ(model.crossingReach(key, 0, 0, 0, 10).total, 0.75);
  EXPECT_DOUBLE_EQ(model.crossingReach(key, 0, 0, 0.5, 0.5).cross, 0.55);
  EXPECT_EQ(model.crossingReach(key, 0, 0, 4, 5).cross, 1);
  // Beside it, the difference of the kept effect: (width + kept) / 2
  // times the ratio, 0.1 x 0.5 at 0 and 0.5 x 0.3 at 1 for the total,
  // over the 0.4 a crossing running on keeps.
  EXPECT_DOUBLE_EQ(model.crossingReach(key, 0, 1, 0, 0).total, 0.25);
  EXPECT_DOUBLE_EQ(model.crossingReach(key, 0, 1, 0, 0).cross,
                   (0.45 * 0.2 - 0.1 * 0.4) / 0.35);
  // Past the last gap nothing more is kept: the ratio there, held past
  // the last past.
  EXPECT_DOUBLE_EQ(model.crossingReach(key, 3, 5, 0, 0).total, 0.3);
  // A table with a plane opposite and no reach takes the reach of the
  // table without the plane.
  const CrossingKey planed{.layer = "m2", .cover = "m3", .opposite = "m1"};
  model.addCrossing(planed,
                    CrossingTable({1, 3},
                                  {
                                      {.total = 0.8, .cross = 0.7},
                                      {.total = 0.4, .cross = 0.3},
                                  }));
  EXPECT_DOUBLE_EQ(model.crossingReach(planed, 0, 0, 0, 0).total, 0.5);
  CrossingReach bad = reach;
  bad.past = {0.1, 1};
  EXPECT_THROW(table.setReach(bad), std::invalid_argument);
  bad = reach;
  bad.values.pop_back();
  EXPECT_THROW(table.setReach(bad), std::invalid_argument);
  bad = reach;
  bad.width = 0;
  EXPECT_THROW(table.setReach(bad), std::invalid_argument);
  bad.width = std::numeric_limits<double>::infinity();
  EXPECT_THROW(table.setReach(bad), std::invalid_argument);
}

TEST(Model, DiagonalLookup)
{
  Model model;
  DiagonalTable& table = model.addDiagonal(
      {.layer = "m2", .other = "m1", .opposite = ""},
      DiagonalTable({0.1, 1}, {-0.05, 0, 1}, {0.1, 0.4}, {0.2}));
  const int open = 2;
  for (int width_index = 0; width_index < 2; width_index++) {
    for (int gap_index = 0; gap_index < 3; gap_index++) {
      for (int spacing_index = 0; spacing_index <= open; spacing_index++) {
        for (int far_index = 0; far_index <= 1; far_index++) {
          // Coupling falls with the gap, grows with the width, is
          // shielded by a near neighbor, and more by one on the far side.
          const double coupling
              = (3 - gap_index) * (1 + width_index)
                * (spacing_index == open ? 1.0 : 0.5 + 0.2 * spacing_index)
                * (far_index == 1 ? 1.0 : 0.8);
          table.set(width_index,
                    gap_index,
                    spacing_index,
                    far_index,
                    {
                        .coupling = coupling,
                        .total_delta = 1.2 * coupling,
                        .lateral_delta = -0.1 * coupling,
                    });
        }
      }
    }
  }
  const DiagonalKey key{.layer = "m2", .other = "m1", .opposite = ""};
  EXPECT_DOUBLE_EQ(model.diagonal(key, 0.1, 0, 0.1, -1).coupling, 2 * 0.5);
  EXPECT_DOUBLE_EQ(model.diagonal(key, 0.1, 0, 0.1, 0.2).coupling,
                   2 * 0.5 * 0.8);
  EXPECT_DOUBLE_EQ(model.diagonal(key, 1, 1, -1, -1).coupling, 1 * 2);
  EXPECT_DOUBLE_EQ(model.diagonal(key, 1, 1, 5, 5).total_delta, 1.2 * 2);
  // Linear in the gap, in the logarithm of the width.
  EXPECT_DOUBLE_EQ(model.diagonal(key, 0.1, 0.5, -1, -1).coupling, 1.5);
  EXPECT_DOUBLE_EQ(model.diagonal(key, std::sqrt(0.1), 0, -1, -1).coupling,
                   2 * 1.5);
  // Past the last gap the parallel wire adds nothing.
  EXPECT_EQ(model.diagonal(key, 0.1, 4, -1, -1).coupling, 0);
  EXPECT_EQ(model.diagonal(key, 0.1, 4, -1, -1).lateral_delta, 0);
  // Before the first gap the values are the first point's.
  EXPECT_DOUBLE_EQ(model.diagonal(key, 0.1, -0.5, -1, -1).coupling, 3);
  EXPECT_THROW(model.diagonal({"m2", "m3", ""}, 0.1, 0, 0.1, 0.1),
               std::out_of_range);
}

// An end table with no neighbors and no facing wire.
EndTable freeEnds(const std::vector<double>& widths,
                  const std::vector<double>& totals,
                  const std::vector<double>& below = {},
                  const std::vector<double>& above = {})
{
  EndTable table(widths);
  for (size_t width_index = 0; width_index < widths.size(); width_index++) {
    table.set(width_index,
              0,
              0,
              {
                  .total = totals[width_index],
                  .below = below.empty() ? 0 : below[width_index],
                  .above = above.empty() ? 0 : above[width_index],
              });
  }
  return table;
}

TEST(Model, EndExcessLinearInWidth)
{
  Model model;
  model.addEnd({.layer = "m2", .below = "m1", .above = ""},
               freeEnds({0.1, 0.3}, {0.02, 0.06}));
  const LateralKey key{.layer = "m2", .below = "m1", .above = ""};
  EXPECT_DOUBLE_EQ(model.endExcess(key, 0.1), 0.02);
  EXPECT_DOUBLE_EQ(model.endExcess(key, 0.2), 0.04);
  EXPECT_DOUBLE_EQ(model.endExcess(key, 0.05), 0.02);
  EXPECT_DOUBLE_EQ(model.endExcess(key, 1), 0.06);
  EXPECT_THROW(model.endExcess({"m2", "", ""}, 0.1), std::out_of_range);
  model.addEnd({.layer = "m2", .below = "m1", .above = "m3"},
               freeEnds({0.1, 0.3}, {0.02, 0.06}, {0.01, 0.03}, {0, 0.02}));
  const EndCap cap
      = model.end({.layer = "m2", .below = "m1", .above = "m3"}, 0.2);
  EXPECT_DOUBLE_EQ(cap.total, 0.04);
  EXPECT_DOUBLE_EQ(cap.below, 0.02);
  EXPECT_DOUBLE_EQ(cap.above, 0.01);
}

TEST(Model, EndNeighborsAndFacing)
{
  Model model;
  const LateralKey key{.layer = "m2", .below = "", .above = ""};
  EndTable& table = model.addEnd(key, EndTable({0.1}, {0.1, 0.4}, {0.2}));
  // [spacing][gap], the open spacing and no facing wire last.
  table.set(
      0,
      0,
      0,
      {.total = 0.06, .below = 0, .above = 0, .lateral = 0.04, .facing = 0.02});
  table.set(
      0,
      0,
      1,
      {.total = 0.05, .below = 0, .above = 0, .lateral = 0.04, .facing = 0});
  table.set(
      0,
      1,
      0,
      {.total = 0.05, .below = 0, .above = 0, .lateral = 0.01, .facing = 0.03});
  table.set(
      0,
      1,
      1,
      {.total = 0.04, .below = 0, .above = 0, .lateral = 0.01, .facing = 0});
  table.set(
      0,
      2,
      0,
      {.total = 0.045, .below = 0, .above = 0, .lateral = 0, .facing = 0.035});
  table.set(0,
            2,
            1,
            {.total = 0.03, .below = 0, .above = 0, .lateral = 0, .facing = 0});
  EXPECT_DOUBLE_EQ(model.end(key, 0.1).total, 0.03);
  // Each side takes half of the end with its spacing on both.
  const EndCap both = model.end(key, 0.1, 0.1, 0.1);
  EXPECT_DOUBLE_EQ(both.total, 0.05);
  EXPECT_DOUBLE_EQ(both.left, 0.02);
  EXPECT_DOUBLE_EQ(both.right, 0.02);
  const EndCap one = model.end(key, 0.1, 0.1, -1);
  EXPECT_DOUBLE_EQ(one.total, 0.04);
  EXPECT_DOUBLE_EQ(one.left, 0.02);
  EXPECT_DOUBLE_EQ(one.right, 0);
  // Halfway in the spacing's logarithm, the coupling geometric.
  const EndCap mid = model.end(key, 0.1, 0.2, 0.2);
  EXPECT_DOUBLE_EQ(mid.total, 0.045);
  EXPECT_NEAR(mid.left, 0.01, 1e-12);
  // Facing a wire; past the last gap, none.
  const EndCap faced = model.end(key, 0.1, -1, -1, 0.2);
  EXPECT_DOUBLE_EQ(faced.total, 0.045);
  EXPECT_DOUBLE_EQ(faced.facing, 0.035);
  EXPECT_DOUBLE_EQ(model.end(key, 0.1, -1, -1, 0.3).total, 0.03);
  EXPECT_DOUBLE_EQ(model.end(key, 0.1, 0.1, 0.1, 0.1).facing, 0.02);
}

TEST(Model, EndDifferentSides)
{
  Model model;
  const LateralKey key{.layer = "m2", .below = "", .above = ""};
  EndTable& table = model.addEnd(key, EndTable({0.1}, {0.1, 0.4}, {0.2}));
  table.set(
      0,
      0,
      0,
      {.total = 0.06, .below = 0, .above = 0, .lateral = 0.04, .facing = 0.02});
  table.set(
      0,
      0,
      1,
      {.total = 0.05, .below = 0, .above = 0, .lateral = 0.04, .facing = 0});
  table.set(
      0,
      1,
      0,
      {.total = 0.05, .below = 0, .above = 0, .lateral = 0.01, .facing = 0.03});
  table.set(
      0,
      1,
      1,
      {.total = 0.04, .below = 0, .above = 0, .lateral = 0.01, .facing = 0});
  table.set(
      0,
      2,
      0,
      {.total = 0.045, .below = 0, .above = 0, .lateral = 0, .facing = 0.035});
  table.set(0,
            2,
            1,
            {.total = 0.03, .below = 0, .above = 0, .lateral = 0, .facing = 0});
  EXPECT_FALSE(table.hasSides());
  table.setSides(
      0,
      0,
      1,
      {.total = 0.047, .below = 0, .above = 0, .left = 0.03, .right = 0.008});
  table.setSides(0,
                 0,
                 2,
                 {
                     .total = 0.045,
                     .below = 0.001,
                     .above = 0.002,
                     .left = 0.035,
                     .right = 0,
                 });
  table.setSides(
      0,
      1,
      2,
      {.total = 0.036, .below = 0, .above = 0, .left = 0.009, .right = 0});
  EXPECT_TRUE(table.hasSides());
  EXPECT_THROW(table.setSides(0, 1, 1, {}), std::invalid_argument);
  // A lone neighbor takes the held end, mirrored on the other side.
  const EndCap one = model.end(key, 0.1, 0.1, -1);
  EXPECT_DOUBLE_EQ(one.total, 0.045);
  EXPECT_DOUBLE_EQ(one.below, 0.001);
  EXPECT_DOUBLE_EQ(one.above, 0.002);
  EXPECT_DOUBLE_EQ(one.left, 0.035);
  EXPECT_DOUBLE_EQ(one.right, 0);
  const EndCap mirrored = model.end(key, 0.1, -1, 0.1);
  EXPECT_DOUBLE_EQ(mirrored.left, 0);
  EXPECT_DOUBLE_EQ(mirrored.right, 0.035);
  EXPECT_DOUBLE_EQ(model.end(key, 0.1, 0.4, 0.1).left, 0.008);
  // Like sides read the like-sided end.
  const EndCap both = model.end(key, 0.1, 0.1, 0.1);
  EXPECT_DOUBLE_EQ(both.total, 0.05);
  EXPECT_DOUBLE_EQ(both.left, 0.02);
  // A facing wire adds what it adds to the like-sided ends: the halves at
  // the gap (total 0.0525, left 0.02) less those with none (0.04, 0.02).
  const EndCap faced = model.end(key, 0.1, 0.1, -1, 0.2);
  EXPECT_DOUBLE_EQ(faced.total, 0.045 + 0.0525 - 0.04);
  EXPECT_DOUBLE_EQ(faced.left, 0.035);
  EXPECT_DOUBLE_EQ(faced.facing, 0.0275);
}

TEST(Model, Corners)
{
  Model model;
  const LateralKey key{.layer = "m2", .below = "", .above = ""};
  EndTable& table = model.addEnd(key, EndTable({0.1, 0.3}));
  EXPECT_FALSE(table.hasCorners());
  EXPECT_EQ(model.corners(key, 0.1).inner.total, 0);
  table.setCorners(0,
                   {
                       .inner = {.total = -0.02, .below = -0.004, .above = 0},
                       .outer = {.total = 0.01, .below = 0.002, .above = 0},
                   });
  table.setCorners(1,
                   {
                       .inner = {.total = -0.04, .below = -0.008, .above = 0},
                       .outer = {.total = 0.03, .below = 0.006, .above = 0},
                   });
  EXPECT_TRUE(table.hasCorners());
  const Corners mid = model.corners(key, 0.2);
  EXPECT_DOUBLE_EQ(mid.inner.total, -0.03);
  EXPECT_DOUBLE_EQ(mid.inner.below, -0.006);
  EXPECT_DOUBLE_EQ(mid.outer.total, 0.02);
  EXPECT_DOUBLE_EQ(model.corners(key, 1).outer.total, 0.03);
  EXPECT_THROW(table.setCorners(2, {}), std::invalid_argument);
  EXPECT_THROW(model.corners({"m3", "", ""}, 0.1), std::out_of_range);
}

TEST(Model, MissingContextThrows)
{
  const Model model = logLinearModel();
  EXPECT_THROW(model.lateral({"m3", "", ""}, 0.2, 0.1, 0.1), std::out_of_range);
  EXPECT_EQ(model.lateral({"m3", "", ""}), nullptr);
}

}  // namespace
}  // namespace pex
