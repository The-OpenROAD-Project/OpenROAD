// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "DensityFill.h"
#include "FillCheck.h"
#include "FillCommon.h"
#include "LPFill.h"
#include "fin/Finale.h"
#include "gtest/gtest.h"

namespace fin {
namespace {

template <typename Function>
void expectErrorId(Function&& function, const char* expected)
{
  try {
    function();
    FAIL() << "Expected " << expected;
  } catch (const std::runtime_error& error) {
    EXPECT_EQ(std::string(error.what()), expected);
  }
}

std::string writeGridRules(const char* width = "1.005",
                           const char* spacing = "0.3",
                           const char* offset = "[0.205,0]",
                           const char* mode = "ON")
{
  const auto path = ::testing::TempDir() + "fin_manufacturing_grid_rules.json";
  std::ofstream output(path);
  output
      << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
         R"("non-opc":{"datatype":0,"space_to_non_fill":0.101,"height":[0.505],"width":[)"
      << width << R"(],"space_to_fill":)" << spacing << R"(,"stagger":")"
      << mode << R"(","stagger_offset":)" << offset << "}}}}";
  return path;
}

void expectGridRectangles(const std::vector<Rectangle>& rectangles,
                          const odb::Rect& bounds,
                          const int width,
                          const int height,
                          const int spacing,
                          const int grid)
{
  ASSERT_FALSE(rectangles.empty());
  for (const auto& rectangle : rectangles) {
    EXPECT_EQ(xh(rectangle) - xl(rectangle), width);
    EXPECT_EQ(yh(rectangle) - yl(rectangle), height);
    EXPECT_TRUE(bounds.contains(
        odb::Rect(xl(rectangle), yl(rectangle), xh(rectangle), yh(rectangle))));
    for (const int coordinate :
         {xl(rectangle), yl(rectangle), xh(rectangle), yh(rectangle)}) {
      EXPECT_EQ(coordinate % grid, 0);
    }
  }
  for (size_t i = 0; i < rectangles.size(); ++i) {
    for (size_t j = i + 1; j < rectangles.size(); ++j) {
      const auto& a = rectangles[i];
      const auto& b = rectangles[j];
      const int dx = std::max(xl(a) - xh(b), xl(b) - xh(a));
      const int dy = std::max(yl(a) - yh(b), yl(b) - yh(a));
      EXPECT_TRUE(dx >= spacing || dy >= spacing);
    }
  }
}

TEST(FillPatternGridTest, StaggeredRectanglesFollowBothAxesOnGrid)
{
  const odb::Rect bounds(-100, -100, 4000, 4000);
  for (const bool stagger_x : {true, false}) {
    SCOPED_TRACE(stagger_x);
    FillShapesConfig config;
    config.manufacturing_grid = 5;
    config.pattern_origin = odb::Point(-10, -15);
    config.stagger = true;
    config.stagger_offset = stagger_x ? odb::Point(205, 0) : odb::Point(0, 205);
    std::vector<Rectangle> rectangles;
    makeFillPattern(
        Rectangle(-100, -100, 4000, 4000), 1005, 505, 300, 300, config)
        .get_rectangles(rectangles);
    expectGridRectangles(rectangles, bounds, 1005, 505, 300, 5);
    const Rectangle origin(-10, -15, 995, 490);
    EXPECT_NE(std::find(rectangles.begin(), rectangles.end(), origin),
              rectangles.end());
    const Rectangle shifted = stagger_x ? Rectangle(195, 790, 1200, 1295)
                                        : Rectangle(1295, 190, 2300, 695);
    EXPECT_NE(std::find(rectangles.begin(), rectangles.end(), shifted),
              rectangles.end());
  }
}

TEST(FillPatternGridTest, AlignsUnstaggeredCandidatesInsideOffGridBounds)
{
  FillShapesConfig config;
  config.manufacturing_grid = 5;
  std::vector<Rectangle> rectangles;
  makeFillPattern(
      Rectangle(-123, -117, 4003, 3002), 1005, 505, 300, 300, config)
      .get_rectangles(rectangles);
  expectGridRectangles(
      rectangles, odb::Rect(-123, -117, 4003, 3002), 1005, 505, 300, 5);
  EXPECT_NE(std::find(rectangles.begin(),
                      rectangles.end(),
                      Rectangle(-120, -115, 885, 390)),
            rectangles.end());
}

TEST(FillPatternGridTest, RejectsOffGridPatternInputs)
{
  FillShapesConfig config;
  config.manufacturing_grid = 5;
  const Rectangle bounds(0, 0, 4000, 4000);
  EXPECT_THROW(makeFillPattern(bounds, 1004, 505, 300, 300, config),
               std::invalid_argument);
  EXPECT_THROW(makeFillPattern(bounds, 1005, 505, 301, 300, config),
               std::invalid_argument);
  EXPECT_THROW(makeFillPattern(bounds, 1005, 505, 300, 301, config),
               std::invalid_argument);
  for (const odb::Point origin : {odb::Point(1, 0), odb::Point(0, -1)}) {
    config.pattern_origin = origin;
    EXPECT_THROW(makeFillPattern(bounds, 1005, 505, 300, 300, config),
                 std::invalid_argument);
  }
  config.pattern_origin = odb::Point(0, 0);
  config.stagger = true;
  for (const odb::Point offset : {odb::Point(1, 0), odb::Point(0, 1)}) {
    config.stagger_offset = offset;
    EXPECT_THROW(makeFillPattern(bounds, 1005, 505, 300, 300, config),
                 std::invalid_argument);
  }
}

TEST(FillLPBoundsTest, RelaxesWindowMinimumToTileDensityUpperBounds)
{
  const FillLPProblem problem{
      {100, 100}, {0, 0}, {80, 80}, {{odb::Rect(), {0, 1}}}};
  for (const std::string solver : {"glop", "pdlp"}) {
    for (const std::string objective : {"min_fill", "min_var"}) {
      LPFillOptions options;
      options.rules_file = "unused.json";
      options.solver = solver;
      options.objective = objective;
      options.num_threads = 2;
      options.min_density = 0.6;
      options.max_density = 0.8;
      options.max_tile_density = 0.4;
      const auto solution = solveFillLP(problem, options);
      ASSERT_TRUE(solution.solved) << solver << ": " << solution.status;
      EXPECT_EQ(solution.relaxed_windows, 1);
      ASSERT_EQ(solution.relaxed_minimums.size(), 1);
      EXPECT_DOUBLE_EQ(solution.relaxed_minimums[0].available_fill_area, 80);
      EXPECT_DOUBLE_EQ(solution.relaxed_minimums[0].effective_density, 0.4);
      ASSERT_EQ(solution.fill_areas.size(), 2);
      EXPECT_NEAR(solution.fill_areas[0], 40, 1e-3);
      EXPECT_NEAR(solution.fill_areas[1], 40, 1e-3);
    }
  }
}

TEST(FillLPBoundsTest, CombinesCandidateAndDensityLimitsWithExistingMetal)
{
  const FillLPProblem problem{
      {100, 200}, {10, 30}, {80, 20}, {{odb::Rect(), {0, 1}}}};
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = 0.5;
  options.max_density = 0.8;
  options.max_tile_density = 0.5;
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved) << solution.status;
  ASSERT_EQ(solution.relaxed_minimums.size(), 1);
  EXPECT_DOUBLE_EQ(solution.relaxed_minimums[0].requested_fill_area, 110);
  EXPECT_DOUBLE_EQ(solution.relaxed_minimums[0].available_fill_area, 60);
  EXPECT_DOUBLE_EQ(solution.relaxed_minimums[0].effective_density, 1.0 / 3.0);
  ASSERT_EQ(solution.fill_areas.size(), 2);
  EXPECT_NEAR(solution.fill_areas[0], 40, 1e-6);
  EXPECT_NEAR(solution.fill_areas[1], 20, 1e-6);
}

TEST(FillLPBoundsTest, AddsNoFillToWindowsAtOrAboveMaximum)
{
  for (const double metal : {70.0, 80.0}) {
    const FillLPProblem problem{
        {100, 100}, {metal, metal}, {20, 20}, {{odb::Rect(), {0, 1}}}};
    for (const std::string solver : {"glop", "pdlp"}) {
      for (const std::string objective : {"min_fill", "min_var"}) {
        SCOPED_TRACE(solver + " " + objective + " " + std::to_string(metal));
        LPFillOptions options;
        options.rules_file = "unused.json";
        options.solver = solver;
        options.objective = objective;
        options.min_density = 0.2;
        options.max_density = 0.7;
        const auto solution = solveFillLP(problem, options);
        ASSERT_TRUE(solution.solved) << solution.status;
        ASSERT_EQ(solution.fill_areas.size(), 2);
        EXPECT_NEAR(solution.fill_areas[0], 0, 1e-4);
        EXPECT_NEAR(solution.fill_areas[1], 0, 1e-4);
      }
    }
  }
}

TEST(FillLPBoundsTest, ProtectsOverfullWindowWhileFillingNeighbor)
{
  const FillLPProblem problem{{100, 100, 100},
                              {90, 70, 0},
                              {10, 30, 100},
                              {{odb::Rect(), {0, 1}}, {odb::Rect(), {1, 2}}}};
  for (const std::string solver : {"glop", "pdlp"}) {
    for (const std::string objective : {"min_fill", "min_var"}) {
      SCOPED_TRACE(solver + " " + objective);
      LPFillOptions options;
      options.rules_file = "unused.json";
      options.solver = solver;
      options.objective = objective;
      options.min_density = 0.5;
      options.max_density = 0.7;
      const auto solution = solveFillLP(problem, options);
      ASSERT_TRUE(solution.solved) << solution.status;
      ASSERT_EQ(solution.fill_areas.size(), 3);
      EXPECT_NEAR(solution.fill_areas[0], 0, 1e-3);
      EXPECT_NEAR(solution.fill_areas[1], 0, 1e-3);
      EXPECT_NEAR(
          solution.fill_areas[2], objective == "min_fill" ? 30 : 70, 1e-3);
    }
  }
}

TEST(FillLPBoundsTest, DiagnosesForcedTileFillInsideAlreadyOverfullWindow)
{
  const FillLPProblem problem{
      {100, 100}, {100, 50}, {0, 50}, {{odb::Rect(), {0, 1}}}};
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = 0.2;
  options.max_density = 0.7;
  options.min_tile_density = 0.6;
  const auto solution = solveFillLP(problem, options);
  EXPECT_FALSE(solution.solved);
  EXPECT_TRUE(solution.fill_areas.empty());
  EXPECT_NE(solution.status.find("window 0"), std::string::npos);
  EXPECT_NE(solution.status.find("permits only 0 DBU^2"), std::string::npos);
}

TEST(FillLPBoundsTest, DiagnosesTileMinimumConflictingWithWindowMaximum)
{
  const FillLPProblem problem{
      {100, 100}, {0, 0}, {100, 100}, {{odb::Rect(), {0, 1}}}};
  for (const std::string solver : {"glop", "pdlp"}) {
    LPFillOptions options;
    options.rules_file = "unused.json";
    options.solver = solver;
    options.min_density = 0.2;
    options.max_density = 0.5;
    options.min_tile_density = 0.6;
    const auto solution = solveFillLP(problem, options);
    EXPECT_FALSE(solution.solved);
    EXPECT_TRUE(solution.fill_areas.empty());
    EXPECT_NE(solution.status.find("window 0"), std::string::npos);
    EXPECT_NE(solution.status.find("120 DBU^2"), std::string::npos);
    EXPECT_NE(solution.status.find("100 DBU^2"), std::string::npos);
    EXPECT_NE(solution.status.find("-min_tile_density"), std::string::npos);
    EXPECT_NE(solution.status.find("-max_density"), std::string::npos);
  }
}

TEST(FillLPBoundsTest, AcceptsTileMinimumEqualToWindowMaximum)
{
  const FillLPProblem problem{
      {100, 100}, {0, 0}, {100, 100}, {{odb::Rect(), {0, 1}}}};
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = 0.2;
  options.max_density = 0.5;
  options.min_tile_density = 0.5;
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved) << solution.status;
  EXPECT_EQ(solution.relaxed_windows, 0);
  ASSERT_EQ(solution.fill_areas.size(), 2);
  EXPECT_NEAR(solution.fill_areas[0], 50, 1e-6);
  EXPECT_NEAR(solution.fill_areas[1], 50, 1e-6);
}

TEST(FillLPBoundsTest, UsesCapacityRelaxedTileMinimumForConflictCheck)
{
  const FillLPProblem problem{
      {100, 100}, {0, 0}, {10, 100}, {{odb::Rect(), {0, 1}}}};
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = 0.2;
  options.max_density = 0.5;
  options.min_tile_density = 0.6;
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved) << solution.status;
  EXPECT_EQ(solution.relaxed_tiles, 1);
  ASSERT_EQ(solution.fill_areas.size(), 2);
  EXPECT_NEAR(solution.fill_areas[0], 10, 1e-6);
  EXPECT_NEAR(solution.fill_areas[1], 60, 1e-6);
}

TEST(LPFillSelectionTest, RepairsFractionalTargetsWithoutFillingToCapacity)
{
  const FillLPProblem problem{
      {100, 100}, {0, 0}, {18, 18}, {{odb::Rect(), {0, 1}}}};
  const std::vector<std::vector<Rectangle>> candidates{
      {Rectangle(0, 0, 3, 2), Rectangle(3, 0, 6, 2), Rectangle(6, 0, 9, 2)},
      {Rectangle(0, 2, 3, 4), Rectangle(3, 2, 6, 4), Rectangle(6, 2, 9, 4)}};
  LPFillOptions options;
  options.min_density = 0.05;
  options.max_density = 0.10;
  options.min_tile_density = 0.05;
  options.rules_file = "unused.json";
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved);
  for (const int threads : {1, 4}) {
    options.num_threads = threads;
    const auto selected = selectLPFillCandidates(
        problem, candidates, solution.fill_areas, options);
    ASSERT_EQ(selected.size(), 2);
    EXPECT_EQ(selected[0].size(), 1);
    EXPECT_EQ(selected[1].size(), 1);
  }
}

TEST(LPFillSelectionTest, RepairsOverlappingWindowsWithoutTileMinimums)
{
  const FillLPProblem problem{{100, 100, 100},
                              {0, 0, 0},
                              {6, 6, 6},
                              {{odb::Rect(), {0, 1}}, {odb::Rect(), {1, 2}}}};
  const std::vector<std::vector<Rectangle>> candidates{{Rectangle(0, 0, 3, 2)},
                                                       {Rectangle(3, 0, 6, 2)},
                                                       {Rectangle(6, 0, 9, 2)}};
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = 0.05;
  options.max_density = 0.07;
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved);
  const auto selected = selectLPFillCandidates(
      problem, candidates, solution.fill_areas, options);
  for (const auto& tile : selected) {
    ASSERT_EQ(tile.size(), 1);
    EXPECT_DOUBLE_EQ(rectangleArea(tile.front()), 6);
  }
}

TEST(LPFillSelectionTest, ChecksEveryOverlappingWindowAndTriesSmallerShapes)
{
  const FillLPProblem problem{{100, 100, 100},
                              {0, 0, 10},
                              {0, 8, 0},
                              {{odb::Rect(), {0, 1}}, {odb::Rect(), {1, 2}}}};
  const std::vector<std::vector<Rectangle>> candidates{
      {}, {Rectangle(0, 0, 3, 2), Rectangle(3, 0, 4, 2)}, {}};
  LPFillOptions options;
  options.min_density = 0.05;
  options.max_density = 0.06;
  bool generated = false;
  const auto selected = selectLPFillCandidates(
      problem,
      candidates,
      {0, 0, 0},
      options,
      [&](size_t, const auto&, double, double) {
        generated = true;
        return std::vector<Rectangle>{Rectangle(4, 0, 5, 1)};
      });
  ASSERT_EQ(selected[1].size(), 1);
  EXPECT_DOUBLE_EQ(rectangleArea(selected[1][0]), 2);
  EXPECT_FALSE(generated);
}

TEST(LPFillSelectionTest, RespectsTileMaximumWhenRepairIsImpossible)
{
  const FillLPProblem problem{{100}, {0}, {6}, {{odb::Rect(), {0}}}};
  const std::vector<std::vector<Rectangle>> candidates{{Rectangle(0, 0, 3, 2)}};
  LPFillOptions options;
  options.min_density = 0.05;
  options.max_density = 0.10;
  options.max_tile_density = 0.05;
  const auto selected
      = selectLPFillCandidates(problem, candidates, {5}, options);
  EXPECT_TRUE(selected[0].empty());
}

TEST(LPFillSelectionTest, DoesNotIncreaseAnExistingWindowMaximumViolation)
{
  const FillLPProblem problem{{100}, {80}, {6}, {{odb::Rect(), {0}}}};
  const std::vector<std::vector<Rectangle>> candidates{{Rectangle(0, 0, 3, 2)}};
  LPFillOptions options;
  options.min_density = 0.6;
  options.max_density = 0.7;
  options.min_tile_density = 0.9;
  bool generated = false;
  const auto selected = selectLPFillCandidates(
      problem,
      candidates,
      {0},
      options,
      [&](size_t, const auto&, double, double) {
        generated = true;
        return std::vector<Rectangle>{Rectangle(0, 0, 1, 1)};
      });
  EXPECT_TRUE(selected[0].empty());
  EXPECT_FALSE(generated);
}

TEST(LPFillSelectionTest, AlternativeRepairChecksSelectedShapeSpacing)
{
  FillLPProblem problem{{100}, {0}, {20}, {{odb::Rect(), {0}}}};
  problem.fill_spacing = odb::Point(1, 1);
  LPFillOptions options;
  options.min_density = options.min_tile_density = 0.20;
  options.max_density = options.max_tile_density = 0.40;
  const auto selected = selectLPFillCandidates(
      problem,
      {{Rectangle(0, 0, 4, 4)}},
      {16},
      options,
      [](size_t, const auto&, double, double) {
        return std::vector<Rectangle>{Rectangle(1, 1, 3, 3),
                                      Rectangle(4, 0, 6, 2),
                                      Rectangle(0, 4, 2, 6),
                                      Rectangle(5, 0, 7, 2)};
      });
  ASSERT_EQ(selected[0].size(), 2);
  EXPECT_EQ(selected[0][1], Rectangle(5, 0, 7, 2));
}

TEST(FillGridTest, ResolutionIsPreservedWhenWindowIsCloseToCoreSize)
{
  for (const int core_size : {100, 150, 200}) {
    const FillGrid grid(odb::Rect(0, 0, core_size, core_size),
                        odb::Point(100, 100),
                        odb::Point(25, 25));
    const size_t tiles_per_side = core_size / 25;
    const size_t windows_per_side = (core_size - 100) / 25 + 1;
    EXPECT_EQ(grid.tiles().size(), tiles_per_side * tiles_per_side);
    EXPECT_EQ(grid.windows().size(), windows_per_side * windows_per_side);
    for (const auto& window : grid.windows()) {
      ASSERT_EQ(window.tiles.size(), 16);
      int64_t area = 0;
      for (const size_t index : window.tiles) {
        const auto& tile = grid.tiles()[index];
        EXPECT_EQ(tile.dx(), 25);
        EXPECT_EQ(tile.dy(), 25);
        EXPECT_TRUE(window.bounds.contains(tile));
        area += tile.area();
      }
      EXPECT_EQ(area, window.bounds.area());
    }
    const std::vector<double> metal_areas(grid.tiles().size(), 312.5);
    for (const double density : grid.windowDensities(metal_areas)) {
      EXPECT_DOUBLE_EQ(density, 0.5);
    }
  }
}

TEST(FillGridTest, OneAxisCanHaveOnlyOneWindow)
{
  const FillGrid grid(
      odb::Rect(0, 0, 100, 200), odb::Point(100, 100), odb::Point(25, 25));
  EXPECT_EQ(grid.tiles().size(), 32);
  EXPECT_EQ(grid.windows().size(), 5);
  for (const auto& window : grid.windows()) {
    EXPECT_EQ(window.tiles.size(), 16);
  }
}

TEST(FillGridTest, TerminalWindowsCoverNegativeOriginAndClippedBoundary)
{
  const odb::Rect area(-13, -7, 98, 104);
  const FillGrid grid(area, odb::Point(100, 100), odb::Point(25, 25));
  ASSERT_EQ(grid.windows().size(), 4);
  ASSERT_EQ(grid.tiles().size(), 36);
  EXPECT_EQ(grid.windows().back().bounds, odb::Rect(-2, 4, 98, 104));
  std::vector<bool> covered(grid.tiles().size(), false);
  for (const auto& window : grid.windows()) {
    int64_t tile_area = 0;
    for (const size_t tile : window.tiles) {
      EXPECT_TRUE(window.bounds.contains(grid.tiles()[tile]));
      tile_area += grid.tiles()[tile].area();
      covered[tile] = true;
    }
    EXPECT_EQ(tile_area, window.bounds.area());
  }
  EXPECT_TRUE(std::all_of(
      covered.begin(), covered.end(), [](const bool value) { return value; }));
  const auto metal = grid.metalAreas({Rectangle(87, 93, 98, 104)}, 1);
  const auto densities = grid.windowDensities(metal);
  EXPECT_DOUBLE_EQ(densities.front(), 0.0);
  EXPECT_DOUBLE_EQ(densities.back(), 121.0 / 10000.0);
}

TEST(FillGridTest, TerminalWindowsPreserveExactMetalAreasAndLPConstraints)
{
  const odb::Rect area(0, 0, 113, 129);
  const FillGrid grid(area, odb::Point(100, 100), odb::Point(25, 25));
  ASSERT_EQ(grid.windows().size(), 6);
  const std::vector<Rectangle> rectangles{Rectangle(90, 90, 113, 129),
                                          Rectangle(80, 115, 110, 129)};
  const auto metal = grid.metalAreas(rectangles, 2);
  const auto densities = grid.windowDensities(metal);
  for (size_t w = 0; w < grid.windows().size(); ++w) {
    const auto& bounds = grid.windows()[w].bounds;
    Polygon90Set clipped;
    for (const auto& rectangle : rectangles) {
      clipped.insert(rectangle);
    }
    Polygon90Set window;
    window.insert(
        Rectangle(bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax()));
    clipped = clipped & window;
    EXPECT_DOUBLE_EQ(densities[w], boost::polygon::area(clipped) / 10000.0);
  }
  FillLPProblem problem;
  problem.windows = grid.windows();
  problem.metal_areas.resize(grid.tiles().size(), 0);
  for (const auto& tile : grid.tiles()) {
    problem.tile_areas.push_back(tile.area());
    problem.capacities.push_back(tile.area());
  }
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = 0.1;
  options.max_density = 0.5;
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved) << solution.status;
  for (const double density : grid.windowDensities(solution.fill_areas)) {
    EXPECT_GE(density, 0.1 - 1e-8);
    EXPECT_LE(density, 0.5 + 1e-8);
  }
}

TEST(FillGridTest, InvalidGridDimensionsAreRejected)
{
  const odb::Rect core(0, 0, 100, 100);
  const odb::Point window(100, 100);
  EXPECT_THROW(FillGrid(core, window, odb::Point(0, 25)),
               std::invalid_argument);
  EXPECT_THROW(FillGrid(core, window, odb::Point(30, 25)),
               std::invalid_argument);
  EXPECT_THROW(FillGrid(core, odb::Point(125, 100), odb::Point(25, 25)),
               std::invalid_argument);
}

class DiscreteDensityCheckTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    db_.reset(odb::dbDatabase::create());
    auto* tech = odb::dbTech::create(db_.get(), "tech");
    db_->setDbuPerMicron(1000);
    tech->setManufacturingGrid(5);
    layer_
        = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
    odb::dbTechLayer::create(tech, "M3", odb::dbTechLayerType::ROUTING);
    odb::dbTechLayer::create(tech, "VIA2", odb::dbTechLayerType::CUT);
    auto* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "density_test");
    odb::dbFill::create(block_, false, 0, layer_, 0, 0, 20000, 20000);
    odb::dbFill::create(block_, false, 0, layer_, 10000, 0, 30000, 20000);
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
    block_->setDieArea(odb::Rect(-10000, -10000, 120000, 120000));
    options_.window_size = 50;
    options_.resolution = 5;
    options_.num_threads = 2;
  }

  std::string checkLog()
  {
    ::testing::internal::CaptureStdout();
    checkDiscreteDensity(db_.get(), &logger_, options_);
    return ::testing::internal::GetCapturedStdout();
  }

  odb::dbInst* addAbstractMacro()
  {
    auto* lib
        = odb::dbLib::create(db_.get(), "abstract_lib", db_->getTech(), ',');
    auto* master = odb::dbMaster::create(lib, "abstract_macro");
    master->setType(odb::dbMasterType::BLOCK);
    master->setWidth(20000);
    master->setHeight(20000);
    odb::dbBox::create(master, layer_, 0, 0, 20000, 20000);
    auto* term = odb::dbMTerm::create(
        master, "P", odb::dbIoType::INOUT, odb::dbSigType::SIGNAL);
    auto* pin = odb::dbMPin::create(term);
    odb::dbBox::create(pin, layer_, 0, 0, 1000, 1000);
    master->setFrozen();
    auto* inst = odb::dbInst::create(block_, master, "macro");
    inst->setOrigin(40000, 40000);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  std::unique_ptr<odb::dbDatabase, decltype(&odb::dbDatabase::destroy)> db_{
      nullptr,
      &odb::dbDatabase::destroy};
  odb::dbBlock* block_ = nullptr;
  odb::dbTechLayer* layer_ = nullptr;
  utl::Logger logger_;
  DiscreteDensityCheckOptions options_;
};

TEST_F(DiscreteDensityCheckTest, MasterObstructionsAreNotMeasuredMetal)
{
  auto* inst = addAbstractMacro();
  auto* rotated = odb::dbInst::create(block_, inst->getMaster(), "rotated");
  rotated->setOrient(odb::dbOrientType::R90);
  rotated->setOrigin(90000, 40000);
  rotated->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  const auto metal = collectLayerMetal(block_, layer_);
  EXPECT_DOUBLE_EQ(boost::polygon::area(metal), 602000000);
  const auto blocked = collectNonFillShapes(block_, layer_);
  EXPECT_DOUBLE_EQ(boost::polygon::area(blocked), 800000000);
  EXPECT_DOUBLE_EQ(
      boost::polygon::area(collectLayerObstructions(block_, layer_)),
      800000000);
  const auto interior = analyzeContinuousDensity(
      metal, odb::Rect(45000, 45000, 50000, 50000), 5000);
  EXPECT_DOUBLE_EQ(interior.min_density, 0);
  EXPECT_DOUBLE_EQ(interior.max_density, 0);
  const auto pin = analyzeContinuousDensity(
      metal, odb::Rect(89000, 40000, 90000, 41000), 1000);
  EXPECT_DOUBLE_EQ(pin.min_density, 1);
  EXPECT_DOUBLE_EQ(pin.max_density, 1);
}

TEST_F(DiscreteDensityCheckTest, DensityChecksFlagUncharacterizedWindows)
{
  addAbstractMacro();
  options_.layers = {"M2"};
  options_.window_size = 10;
  options_.resolution = 2;
  options_.area = {40, 40, 60, 60};
  const auto discrete = checkLog();
  EXPECT_NE(discrete.find("FIN-0042"), std::string::npos);
  EXPECT_NE(discrete.find("9 of 9 windows"), std::string::npos);
  EXPECT_NE(discrete.find("lower bounds"), std::string::npos);
  EXPECT_NE(discrete.find("max=1.0000%"), std::string::npos);
  EXPECT_NE(discrete.find("below_minimum=9"), std::string::npos);
  ContinuousDensityCheckOptions continuous;
  continuous.window_size = 10;
  continuous.area = options_.area;
  continuous.layers = {"M2"};
  ::testing::internal::CaptureStdout();
  checkContinuousDensity(db_.get(), &logger_, continuous);
  const auto log = ::testing::internal::GetCapturedStdout();
  EXPECT_NE(log.find("FIN-0043"), std::string::npos);
  EXPECT_NE(log.find("lower bounds on the true extrema"), std::string::npos);
  EXPECT_NE(log.find("max=1.0000%"), std::string::npos);
  EXPECT_EQ(block_->getFills().size(), 2);

  options_.area = {70, 70, 90, 90};
  EXPECT_EQ(checkLog().find("FIN-0042"), std::string::npos);
  continuous.area = options_.area;
  ::testing::internal::CaptureStdout();
  checkContinuousDensity(db_.get(), &logger_, continuous);
  EXPECT_EQ(::testing::internal::GetCapturedStdout().find("FIN-0043"),
            std::string::npos);
}

TEST_F(DiscreteDensityCheckTest, BothFillCommandsPreserveMacroExclusions)
{
  addAbstractMacro();
  const auto path = writeGridRules();
  std::vector<odb::dbFill*> original;
  for (auto* fill : block_->getFills()) {
    original.push_back(fill);
  }
  const odb::Rect area(40000, 40000, 80000, 80000);
  for (const bool use_lp : {false, true}) {
    SCOPED_TRACE(use_lp);
    Finale finale(db_.get(), &logger_);
    ::testing::internal::CaptureStdout();
    if (use_lp) {
      LPFillOptions options;
      options.rules_file = path;
      options.area = {40, 40, 80, 80};
      options.window_size = 20;
      options.resolution = 2;
      options.min_density = 0.1;
      options.max_density = 0.7;
      finale.lpFill(options);
    } else {
      finale.densityFill(path.c_str(), area);
    }
    const auto log = ::testing::internal::GetCapturedStdout();
    if (use_lp) {
      EXPECT_NE(log.find("lp_fill: layer M2 has 4 of 9 windows"),
                std::string::npos);
      EXPECT_NE(log.find("FIN-0042"), std::string::npos);
    }
    std::vector<odb::dbFill*> added;
    Polygon90Set metal;
    for (auto* fill : block_->getFills()) {
      if (std::find(original.begin(), original.end(), fill) != original.end()) {
        continue;
      }
      odb::Rect bounds;
      fill->getRect(bounds);
      EXPECT_TRUE(area.contains(bounds));
      metal.insert(
          makeRect(bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax()));
      added.push_back(fill);
    }
    EXPECT_FALSE(added.empty());
    Polygon90Set keepout;
    keepout.insert(Rectangle(39899, 39899, 60101, 60101));
    const Polygon90Set overlap = metal & keepout;
    EXPECT_DOUBLE_EQ(boost::polygon::area(overlap), 0);
    for (auto* fill : added) {
      odb::dbFill::destroy(fill);
    }
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, RejectedLargeCandidateAllowsSmallerAlternative)
{
  FillShapesConfig config;
  config.shapes = {{4000, 4000}, {2000, 2000}};
  config.space_to_fill = 1000;
  config.manufacturing_grid = 5;
  Polygon90Set area;
  area.insert(Rectangle(0, 0, 5000, 5000));
  const auto candidates = makeFillCandidates(area, layer_, config);
  ASSERT_EQ(candidates.size(), 1);
  EXPECT_DOUBLE_EQ(rectangleArea(candidates[0]), 16000000);
  const auto alternatives
      = makeFillAlternatives(area, layer_, config, {}, 16000000, 16000000);
  ASSERT_EQ(alternatives.size(), 5);
  EXPECT_NE(std::find(alternatives.begin(),
                      alternatives.end(),
                      Rectangle(0, 0, 4000, 4000)),
            alternatives.end());
  EXPECT_NE(std::find(alternatives.begin(),
                      alternatives.end(),
                      Rectangle(0, 0, 2000, 2000)),
            alternatives.end());
  FillLPProblem problem{
      {25000000}, {0}, {16000000}, {{odb::Rect(0, 0, 5000, 5000), {0}}}};
  problem.fill_spacing = odb::Point(1000, 1000);
  LPFillOptions options;
  options.rules_file = "unused.json";
  options.min_density = options.min_tile_density = 0.15;
  options.max_density = options.max_tile_density = 0.20;
  const auto solution = solveFillLP(problem, options);
  ASSERT_TRUE(solution.solved) << solution.status;
  EXPECT_NEAR(solution.fill_areas[0], 3750000, 1e-6);
  const auto selected = selectLPFillCandidates(
      problem,
      {candidates},
      solution.fill_areas,
      options,
      [&](size_t,
          const auto& placed,
          const double required,
          const double maximum) {
        return makeFillAlternatives(
            area, layer_, config, placed, required, maximum);
      });
  ASSERT_EQ(selected[0].size(), 1);
  EXPECT_DOUBLE_EQ(rectangleArea(selected[0][0]) / 25000000, 0.16);
}

TEST_F(DiscreteDensityCheckTest, AlternativeCanCoverDeficitWithBoundedOvershoot)
{
  FillShapesConfig config;
  config.shapes = {{4000, 4000}, {2000, 600}, {1000, 1000}};
  config.space_to_fill = 100;
  config.manufacturing_grid = 5;
  Polygon90Set area;
  area.insert(Rectangle(500, 500, 4500, 4500));
  FillLPProblem problem{{25000000}, {0}, {16000000}, {{odb::Rect(), {0}}}};
  problem.fill_spacing = odb::Point(100, 100);
  LPFillOptions options;
  options.min_density = options.min_tile_density = 1.01 / 25;
  options.max_density = options.max_tile_density = 1.5 / 25;
  int generations = 0;
  const auto selected = selectLPFillCandidates(
      problem,
      {makeFillCandidates(area, layer_, config)},
      {1010000},
      options,
      [&](size_t,
          const auto& placed,
          const double required,
          const double maximum) {
        ++generations;
        return makeFillAlternatives(
            area, layer_, config, placed, required, maximum);
      });
  ASSERT_EQ(selected[0].size(), 1);
  EXPECT_EQ(generations, 1);
  EXPECT_DOUBLE_EQ(rectangleArea(selected[0][0]), 1200000);
}

TEST_F(DiscreteDensityCheckTest, AlternativesRespectShrinkingDensityHeadroom)
{
  FillShapesConfig config;
  config.shapes = {{4000, 4000}, {2000, 2000}, {1000, 1000}};
  config.space_to_fill = 1000;
  config.manufacturing_grid = 5;
  Polygon90Set area;
  area.insert(Rectangle(0, 0, 9000, 9000));
  const auto candidates = makeFillCandidates(area, layer_, config);
  double capacity = 0;
  for (const auto& rectangle : candidates) {
    capacity += rectangleArea(rectangle);
  }
  FillLPProblem problem{{81000000}, {0}, {capacity}, {{odb::Rect(), {0}}}};
  problem.fill_spacing = odb::Point(1000, 1000);
  LPFillOptions options;
  options.min_density = options.min_tile_density = 6.0 / 81;
  options.max_density = options.max_tile_density = 7.0 / 81;
  int generations = 0;
  const auto selected = selectLPFillCandidates(
      problem,
      {candidates},
      {6000000},
      options,
      [&](size_t,
          const auto& placed,
          const double required,
          const double maximum) {
        ++generations;
        return makeFillAlternatives(
            area, layer_, config, placed, required, maximum);
      });
  EXPECT_GE(generations, 1);
  ASSERT_EQ(selected[0].size(), 3);
  EXPECT_DOUBLE_EQ(rectangleArea(selected[0][0]), 4000000);
  for (size_t i = 0; i < selected[0].size(); ++i) {
    const auto& a = selected[0][i];
    for (size_t j = i + 1; j < selected[0].size(); ++j) {
      const auto& b = selected[0][j];
      EXPECT_TRUE(xl(a) - xh(b) >= 1000 || xl(b) - xh(a) >= 1000
                  || yl(a) - yh(b) >= 1000 || yl(b) - yh(a) >= 1000);
    }
  }
  double placed = 0;
  for (const auto& rectangle : selected[0]) {
    placed += rectangleArea(rectangle);
  }
  EXPECT_DOUBLE_EQ(placed, 6000000);
}

TEST_F(DiscreteDensityCheckTest,
       LPInsertsSmallerFillWhenLargerSizeExceedsMaximum)
{
  const auto path = ::testing::TempDir() + "fin_smaller_alternative_rules.json";
  {
    std::ofstream output(path);
    output
        << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
           R"("non-opc":{"datatype":0,"space_to_fill":1,"space_to_non_fill":0,)"
           R"("width":[4,2],"height":[4,2]}}}})";
  }
  LPFillOptions options;
  options.rules_file = path;
  options.area = {40, 40, 60, 60};
  options.window_size = 10;
  options.resolution = 2;
  options.min_density = options.min_tile_density = 0.15;
  options.max_density = options.max_tile_density = 0.20;
  const odb::Rect region(40000, 40000, 60000, 60000);
  const FillGrid grid(region, odb::Point(10000, 10000), odb::Point(5000, 5000));
  for (const auto* solver : {"glop", "pdlp"}) {
    SCOPED_TRACE(solver);
    options.solver = solver;
    Finale finale(db_.get(), &logger_);
    finale.lpFill(options);
    std::vector<odb::dbFill*> added;
    std::vector<Rectangle> rectangles;
    for (auto* fill : block_->getFills()) {
      odb::Rect bounds;
      fill->getRect(bounds);
      if (region.contains(bounds)) {
        added.push_back(fill);
        rectangles.emplace_back(
            bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax());
      }
    }
    ASSERT_EQ(added.size(), 16);
    expectGridRectangles(rectangles, region, 2000, 2000, 1000, 5);
    const auto tile_areas = grid.metalAreas(rectangles, 2);
    for (const double metal : tile_areas) {
      EXPECT_DOUBLE_EQ(metal / 25000000, 0.16);
    }
    for (const double density : grid.windowDensities(tile_areas)) {
      EXPECT_DOUBLE_EQ(density, 0.16);
    }
    for (auto* fill : added) {
      odb::dbFill::destroy(fill);
    }
    EXPECT_EQ(block_->getFills().size(), 2);
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, SharedGeometryIncludesAllTopLevelPinBoxes)
{
  auto* net = odb::dbNet::create(block_, "port_net");
  auto* term = odb::dbBTerm::create(net, "port");
  auto* first = odb::dbBPin::create(term);
  auto* second = odb::dbBPin::create(term);
  odb::dbBox::create(first, layer_, 40000, 40000, 50000, 50000);
  odb::dbBox::create(second, layer_, 45000, 45000, 55000, 55000);
  auto* other_layer = db_->getTech()->findLayer("M3");
  odb::dbBox::create(first, other_layer, 60000, 60000, 70000, 70000);
  EXPECT_EQ(net->getWire(), nullptr);
  EXPECT_DOUBLE_EQ(boost::polygon::area(collectNonFillShapes(block_, layer_)),
                   175000000);
  EXPECT_DOUBLE_EQ(
      boost::polygon::area(collectNonFillShapes(block_, layer_, false)),
      175000000);
  EXPECT_DOUBLE_EQ(
      boost::polygon::area(collectNonFillShapes(block_, other_layer)),
      100000000);
  EXPECT_DOUBLE_EQ(boost::polygon::area(collectLayerMetal(block_, layer_)),
                   775000000);
}

TEST_F(DiscreteDensityCheckTest, BothFillCommandsRespectTopLevelPinSpacing)
{
  auto* net = odb::dbNet::create(block_, "port_net");
  auto* term = odb::dbBTerm::create(net, "port");
  auto* pin = odb::dbBPin::create(term);
  odb::dbBox::create(pin, layer_, 45000, 45000, 55000, 55000);
  const auto path = ::testing::TempDir() + "fin_pin_rules.json";
  {
    std::ofstream output(path);
    output
        << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
           R"("non-opc":{"datatype":0,"space_to_fill":0.1,"space_to_non_fill":0.1,)"
           R"("width":[1],"height":[1]}}}})";
  }
  const odb::Rect region(40000, 40000, 60000, 60000);
  for (const bool use_lp : {false, true}) {
    if (use_lp) {
      LPFillOptions options;
      options.rules_file = path;
      options.area = {40, 40, 60, 60};
      options.window_size = 10;
      options.resolution = 2;
      options.min_density = 0.1;
      options.max_density = 0.7;
      options.min_tile_density = 0.1;
      LPFill fill(db_.get(), &logger_);
      fill.fill(options);
    } else {
      DensityFill fill(db_.get(), &logger_, false);
      fill.fill(path.c_str(), region);
    }
    std::vector<odb::dbFill*> added;
    Polygon90Set metal;
    for (auto* shape : block_->getFills()) {
      odb::Rect bounds;
      shape->getRect(bounds);
      if (region.contains(bounds)) {
        added.push_back(shape);
        metal.insert(Rectangle(
            bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax()));
      }
    }
    EXPECT_FALSE(added.empty());
    Polygon90Set keepout;
    keepout.insert(Rectangle(44900, 44900, 55100, 55100));
    EXPECT_DOUBLE_EQ(boost::polygon::area(metal & keepout), 0);
    for (auto* shape : added) {
      odb::dbFill::destroy(shape);
    }
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, LPUsesSeparateExistingFillAndNonFillClearances)
{
  const odb::Rect region(40000, 40000, 60000, 60000);
  const odb::Rect existing_bounds(45000, 45000, 47000, 47000);
  const odb::Rect pin_bounds(54000, 45000, 56000, 47000);
  auto* existing = odb::dbFill::create(block_,
                                       false,
                                       0,
                                       layer_,
                                       existing_bounds.xMin(),
                                       existing_bounds.yMin(),
                                       existing_bounds.xMax(),
                                       existing_bounds.yMax());
  auto* net = odb::dbNet::create(block_, "clearance_net");
  auto* term = odb::dbBTerm::create(net, "clearance_pin");
  auto* pin = odb::dbBPin::create(term);
  odb::dbBox::create(pin, layer_, pin_bounds);
  std::vector<odb::dbFill*> original;
  for (auto* fill : block_->getFills()) {
    original.push_back(fill);
  }
  const auto gap = [](const odb::Rect& a, const odb::Rect& b) {
    return std::max({a.xMin() - b.xMax(),
                     b.xMin() - a.xMax(),
                     a.yMin() - b.yMax(),
                     b.yMin() - a.yMax()});
  };
  const auto path = ::testing::TempDir() + "fin_existing_fill_clearance.json";
  for (const auto& [fill_spacing, non_fill_spacing] :
       {std::pair{300, 3000}, std::pair{3000, 300}}) {
    SCOPED_TRACE("fill=" + std::to_string(fill_spacing)
                 + ", non-fill=" + std::to_string(non_fill_spacing));
    {
      std::ofstream output(path);
      output
          << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
             R"("non-opc":{"datatype":0,"width":[1],"height":[1],"space_to_fill":)"
          << fill_spacing / 1000.0 << R"(,"space_to_non_fill":)"
          << non_fill_spacing / 1000.0 << "}}}}";
    }
    for (const auto* solver : {"glop", "pdlp"}) {
      SCOPED_TRACE(solver);
      LPFillOptions options;
      options.rules_file = path;
      options.solver = solver;
      options.area = {40, 40, 60, 60};
      options.window_size = 10;
      options.resolution = 2;
      options.min_density = 0;
      options.max_density = 1;
      options.min_tile_density = 1;
      Finale finale(db_.get(), &logger_);
      finale.lpFill(options);
      std::vector<odb::dbFill*> added;
      std::vector<Rectangle> rectangles;
      int nearest_fill = std::numeric_limits<int>::max();
      int nearest_pin = std::numeric_limits<int>::max();
      for (auto* fill : block_->getFills()) {
        if (std::find(original.begin(), original.end(), fill)
            != original.end()) {
          continue;
        }
        odb::Rect bounds;
        fill->getRect(bounds);
        const int fill_gap = gap(bounds, existing_bounds);
        const int pin_gap = gap(bounds, pin_bounds);
        EXPECT_GE(fill_gap, fill_spacing);
        EXPECT_GE(pin_gap, non_fill_spacing);
        nearest_fill = std::min(nearest_fill, fill_gap);
        nearest_pin = std::min(nearest_pin, pin_gap);
        rectangles.emplace_back(
            bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax());
        added.push_back(fill);
      }
      expectGridRectangles(rectangles, region, 1000, 1000, fill_spacing, 5);
      if (fill_spacing < non_fill_spacing) {
        EXPECT_LT(nearest_fill, non_fill_spacing);
      } else {
        EXPECT_LT(nearest_pin, fill_spacing);
      }
      odb::Rect retained;
      existing->getRect(retained);
      EXPECT_EQ(retained, existing_bounds);
      for (auto* fill : added) {
        odb::dbFill::destroy(fill);
      }
      EXPECT_EQ(block_->getFills().size(), original.size());
    }
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, FillAndNonFillOverlapIsNotDoubleCounted)
{
  auto* net = odb::dbNet::create(block_, "overlapping_metal_net");
  auto* term = odb::dbBTerm::create(net, "overlapping_metal_pin");
  auto* pin = odb::dbBPin::create(term);
  odb::dbBox::create(pin, layer_, 15000, 10000, 25000, 20000);
  EXPECT_DOUBLE_EQ(boost::polygon::area(collectFillShapes(block_, layer_)),
                   600000000);
  EXPECT_DOUBLE_EQ(
      boost::polygon::area(collectNonFillShapes(block_, layer_, false)),
      100000000);
  EXPECT_DOUBLE_EQ(boost::polygon::area(collectLayerMetal(block_, layer_)),
                   600000000);
  EXPECT_TRUE(
      collectFillShapes(block_, db_->getTech()->findLayer("M3")).empty());
  options_.layers = {"M2"};
  EXPECT_NE(checkLog().find("max=24.0000%"), std::string::npos);
}

TEST_F(DiscreteDensityCheckTest, LogsUnionDensityAndDoesNotModifyFills)
{
  options_.layers = {"M2", "M2"};
  const auto before = block_->getFills().size();
  const auto log = checkLog();
  EXPECT_EQ(block_->getFills().size(), before);
  const std::string expected = "layer=M2, min=0.0000%, max=24.0000%";
  const auto first = log.find(expected);
  ASSERT_NE(first, std::string::npos);
  EXPECT_EQ(log.find(expected, first + 1), std::string::npos);
  EXPECT_EQ(log.find("layer=M3"), std::string::npos);
  EXPECT_NE(log.find("range=24.0000 pp"), std::string::npos);
  EXPECT_NE(log.find("windows=36"), std::string::npos);
}

TEST_F(DiscreteDensityCheckTest, DefaultsToRoutingLayersAndUsesCoreArea)
{
  const auto log = checkLog();
  EXPECT_NE(log.find("layer=M2, min=0.0000%, max=24.0000%"), std::string::npos);
  EXPECT_NE(log.find("layer=M3, min=0.0000%, max=0.0000%"), std::string::npos);
  EXPECT_EQ(log.find("layer=VIA2"), std::string::npos);
  EXPECT_NE(log.find("windows=36"), std::string::npos);
}

TEST_F(DiscreteDensityCheckTest, ExplicitAreaIncludesMetalOutsideCore)
{
  odb::dbFill::create(block_, false, 0, layer_, 105000, 105000, 120000, 120000);
  const std::vector<double> die{-10, -10, 120, 120};
  EXPECT_EQ(resolveFillArea(block_, die), block_->getDieArea());
  const auto core_metal = collectLayerMetal(block_, layer_);
  const auto core
      = analyzeContinuousDensity(core_metal, block_->getCoreArea(), 50000);
  const auto full_die = analyzeContinuousDensity(
      core_metal, resolveFillArea(block_, die), 50000);
  EXPECT_DOUBLE_EQ(core.max_density, 0.24);
  EXPECT_DOUBLE_EQ(full_die.max_density, 0.24);
  options_.area = {100, 100, 120, 120};
  options_.window_size = 10;
  options_.resolution = 2;
  options_.layers = {"M2"};
  const auto log = checkLog();
  EXPECT_NE(log.find("max=100.0000%"), std::string::npos);
  ContinuousDensityCheckOptions continuous;
  continuous.area = options_.area;
  continuous.window_size = 10;
  continuous.layers = {"M2"};
  ::testing::internal::CaptureStdout();
  checkContinuousDensity(db_.get(), &logger_, continuous);
  const auto continuous_log = ::testing::internal::GetCapturedStdout();
  EXPECT_NE(continuous_log.find("max=100.0000%"), std::string::npos);
  EXPECT_EQ(block_->getFills().size(), 3);
}

TEST_F(DiscreteDensityCheckTest, LPHalfTileMarginsPreserveSpacingAndGrid)
{
  struct Sample
  {
    int spacing;
    int tile_size;
    int boundary_gap;
  };
  const auto path = ::testing::TempDir() + "fin_tile_margin_rules.json";
  for (const auto sample :
       {Sample{300, 2600, 300}, Sample{305, 2615, 310}, Sample{5, 2015, 10}}) {
    SCOPED_TRACE(sample.spacing);
    {
      std::ofstream output(path);
      output << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
                R"("non-opc":{"datatype":0,"space_to_fill":)"
             << sample.spacing / 1000.0
             << R"(,"space_to_non_fill":0.1,"width":[1],"height":[1]}}}})";
    }
    const int high = 40000 + 4 * sample.tile_size;
    const odb::Rect region(40000, 40000, high, high);
    LPFillOptions options;
    options.rules_file = path;
    options.area = {40, 40, high / 1000.0, high / 1000.0};
    options.window_size = 2 * sample.tile_size / 1000.0;
    options.resolution = 2;
    options.min_tile_density = 1;
    options.max_density = 1;
    LPFill fill(db_.get(), &logger_);
    fill.fill(options);
    std::vector<odb::dbFill*> added;
    std::vector<odb::Rect> rectangles;
    const int boundary = 40000 + sample.tile_size;
    int max_left = 40000;
    int min_right = high;
    int max_bottom = 40000;
    int min_top = high;
    for (auto* shape : block_->getFills()) {
      odb::Rect bounds;
      shape->getRect(bounds);
      if (!region.contains(bounds)) {
        continue;
      }
      added.push_back(shape);
      rectangles.push_back(bounds);
      for (const int coordinate :
           {bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax()}) {
        EXPECT_EQ(coordinate % 5, 0);
      }
      if (bounds.xMax() <= boundary) {
        max_left = std::max(max_left, bounds.xMax());
      } else if (bounds.xMin() >= boundary) {
        min_right = std::min(min_right, bounds.xMin());
      }
      if (bounds.yMax() <= boundary) {
        max_bottom = std::max(max_bottom, bounds.yMax());
      } else if (bounds.yMin() >= boundary) {
        min_top = std::min(min_top, bounds.yMin());
      }
    }
    EXPECT_EQ(added.size(), 64);
    EXPECT_EQ(min_right - max_left, sample.boundary_gap);
    EXPECT_EQ(min_top - max_bottom, sample.boundary_gap);
    for (size_t i = 0; i < rectangles.size(); ++i) {
      for (size_t j = i + 1; j < rectangles.size(); ++j) {
        const auto& a = rectangles[i];
        const auto& b = rectangles[j];
        const int gap_x = std::max(a.xMin() - b.xMax(), b.xMin() - a.xMax());
        const int gap_y = std::max(a.yMin() - b.yMax(), b.yMin() - a.yMax());
        EXPECT_TRUE(gap_x >= sample.spacing || gap_y >= sample.spacing);
      }
    }
    for (auto* shape : added) {
      odb::dbFill::destroy(shape);
    }
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, LPFillPlacesOnlyInsideExplicitAreaOutsideCore)
{
  const auto path = ::testing::TempDir() + "fin_area_rules.json";
  {
    std::ofstream output(path);
    output
        << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
           R"("non-opc":{"datatype":0,"space_to_fill":0.1,"space_to_non_fill":0.1,)"
           R"("width":[1],"height":[1]}}}})";
  }
  LPFillOptions options;
  options.rules_file = path;
  options.area = {100, 100, 120, 120};
  options.window_size = 10;
  options.resolution = 2;
  options.min_density = 0.2;
  options.max_density = 0.7;
  options.min_tile_density = 0.2;
  LPFill fill(db_.get(), &logger_);
  fill.fill(options);
  EXPECT_GT(block_->getFills().size(), 2);
  const auto area = resolveFillArea(block_, options.area);
  for (auto* shape : block_->getFills()) {
    odb::Rect bounds;
    shape->getRect(bounds);
    if (!block_->getCoreArea().contains(bounds)) {
      EXPECT_TRUE(area.contains(bounds));
    }
  }
  const FillGrid grid(area, odb::Point(10000, 10000), odb::Point(5000, 5000));
  std::vector<Rectangle> rectangles;
  collectLayerMetal(block_, layer_).get_rectangles(rectangles);
  for (const double density :
       grid.windowDensities(grid.metalAreas(rectangles, 1))) {
    EXPECT_GE(density, options.min_density);
    EXPECT_LE(density, options.max_density);
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, RejectsInvalidExplicitAreas)
{
  for (const std::vector<double>& area : std::vector<std::vector<double>>{
           {0, 0, 10},
           {10, 0, 0, 10},
           {0, 0, 0, 10},
           {-20, 0, 100, 100},
           {0, 0, 1e100, 100},
           {0, 0, std::numeric_limits<double>::quiet_NaN(), 100}}) {
    EXPECT_THROW(resolveFillArea(block_, area), std::invalid_argument);
  }
}

TEST_F(DiscreteDensityCheckTest, PolygonContainmentRejectsCutoutsAndCrossings)
{
  std::vector<odb::Point> points{{0, 0},
                                 {40000, 0},
                                 {40000, 20000},
                                 {20000, 20000},
                                 {20000, 40000},
                                 {0, 40000}};
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    if (reverse) {
      std::reverse(points.begin(), points.end());
    }
    block_->setDieArea(odb::Polygon(points));
    block_->setCoreArea(odb::Polygon(points));
    for (const auto& area : std::vector<std::vector<double>>{
             {25, 25, 35, 35}, {15, 15, 25, 25}, {0, 0, 40, 40}}) {
      EXPECT_THROW(resolveFillArea(block_, area), std::invalid_argument);
    }
    EXPECT_THROW(resolveFillArea(block_, {}), std::invalid_argument);
    EXPECT_EQ(resolveFillArea(block_, {0, 0, 40, 20}),
              odb::Rect(0, 0, 40000, 20000));
    EXPECT_EQ(resolveFillArea(block_, {0, 0, 20, 40}),
              odb::Rect(0, 0, 20000, 40000));
    block_->setCoreArea(odb::Rect(0, 0, 20000, 40000));
    EXPECT_EQ(resolveFillArea(block_, {}), block_->getCoreArea());
    block_->setCoreArea(odb::Rect(0, 0, 40000, 40000));
    EXPECT_THROW(resolveFillArea(block_, {}), std::invalid_argument);
  }

  // All four corners are inside the U, but the rectangle crosses its notch.
  block_->setDieArea(odb::Polygon(std::vector<odb::Point>{{0, 0},
                                                          {40000, 0},
                                                          {40000, 40000},
                                                          {30000, 40000},
                                                          {30000, 10000},
                                                          {10000, 10000},
                                                          {10000, 40000},
                                                          {0, 40000}}));
  EXPECT_THROW(resolveFillArea(block_, {5, 20, 35, 30}), std::invalid_argument);
  EXPECT_EQ(resolveFillArea(block_, {0, 0, 40, 10}),
            odb::Rect(0, 0, 40000, 10000));
}

TEST_F(DiscreteDensityCheckTest, PolygonalCoreRequiresExplicitRectangle)
{
  block_->setCoreArea(odb::Polygon(std::vector<odb::Point>{{0, 0},
                                                           {40000, 0},
                                                           {40000, 20000},
                                                           {20000, 20000},
                                                           {20000, 40000},
                                                           {0, 40000}}));
  EXPECT_THROW(resolveFillArea(block_, {}), std::invalid_argument);
  EXPECT_EQ(resolveFillArea(block_, {0, 0, 40, 20}),
            odb::Rect(0, 0, 40000, 20000));
}

TEST_F(DiscreteDensityCheckTest, SystemCutoutsAreExcludedAndNotMeasured)
{
  auto* obstruction = odb::dbObstruction::create(
      block_, layer_, odb::Rect(50000, 50000, 60000, 60000));
  obstruction->setIsSystemReserved(true);
  EXPECT_FALSE(obstruction->isFillObstruction());
  EXPECT_THROW(resolveFillArea(block_, {40, 40, 70, 70}),
               std::invalid_argument);
  EXPECT_DOUBLE_EQ(boost::polygon::area(collectNonFillShapes(block_, layer_)),
                   100000000);
  EXPECT_DOUBLE_EQ(boost::polygon::area(collectLayerMetal(block_, layer_)),
                   600000000);
  EXPECT_EQ(resolveFillArea(block_, {40, 40, 50, 50}),
            odb::Rect(40000, 40000, 50000, 50000));
  obstruction->setIsSystemReserved(false);
  auto* blockage
      = odb::dbBlockage::create(block_, odb::Rect(50000, 50000, 60000, 60000));
  blockage->setIsSystemReserved(true);
  EXPECT_THROW(resolveFillArea(block_, {40, 40, 70, 70}),
               std::invalid_argument);
}

TEST_F(DiscreteDensityCheckTest, PolygonAreasAreValidatedBeforeBothChecksAndLP)
{
  const odb::Polygon die(std::vector<odb::Point>{{0, 0},
                                                 {40000, 0},
                                                 {40000, 20000},
                                                 {20000, 20000},
                                                 {20000, 40000},
                                                 {0, 40000}});
  block_->setDieArea(die);
  block_->setCoreArea(die);
  const auto path = writeGridRules();
  Finale finale(db_.get(), &logger_);
  LPFillOptions lp;
  lp.rules_file = path;
  lp.window_size = 10;
  lp.resolution = 2;
  options_.window_size = 10;
  options_.resolution = 2;
  options_.layers = {"M2"};
  ContinuousDensityCheckOptions continuous;
  continuous.window_size = 10;
  continuous.layers = {"M2"};
  for (const auto& area : std::vector<std::vector<double>>{
           {}, {25, 25, 35, 35}, {15, 15, 35, 35}, {0, 0, 40, 40}}) {
    lp.area = options_.area = continuous.area = area;
    expectErrorId([&] { finale.lpFill(lp); }, "FIN-0036");
    expectErrorId([&] { finale.discreteDensityCheck(options_); }, "FIN-0037");
    expectErrorId([&] { finale.continuousDensityCheck(continuous); },
                  "FIN-0038");
    EXPECT_EQ(block_->getFills().size(), 2);
  }
  lp.area = options_.area = continuous.area = {0, 20, 20, 40};
  finale.discreteDensityCheck(options_);
  finale.continuousDensityCheck(continuous);
  EXPECT_EQ(block_->getFills().size(), 2);
  finale.lpFill(lp);
  EXPECT_GT(block_->getFills().size(), 2);
  const odb::Rect selected(0, 20000, 20000, 40000);
  for (auto* fill : block_->getFills()) {
    odb::Rect bounds;
    fill->getRect(bounds);
    if (bounds.yMax() > 20000) {
      EXPECT_TRUE(selected.contains(bounds));
    }
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, UsesManufacturingGridWindowAdjustment)
{
  options_.layers = {"M3"};
  options_.resolution = 3;
  const auto log = checkLog();
  EXPECT_NE(log.find("49.995 um (49995 DBU)"), std::string::npos);
  EXPECT_NE(log.find("16.665 um (16665 DBU)"), std::string::npos);
}

TEST_F(DiscreteDensityCheckTest, RejectsInvalidLayersAndDensityBounds)
{
  for (const auto* layer : {"unknown", "VIA2"}) {
    options_.layers = {layer};
    EXPECT_ANY_THROW(checkDiscreteDensity(db_.get(), &logger_, options_));
  }
  options_.layers = {"M2"};
  options_.min_density = 0.8;
  options_.max_density = 0.2;
  EXPECT_THROW(checkDiscreteDensity(db_.get(), &logger_, options_),
               std::invalid_argument);
  EXPECT_EQ(block_->getFills().size(), 2);
}

TEST_F(DiscreteDensityCheckTest, LPFailureReportsFinIdAndRollsBackEarlierLayers)
{
  auto* upper_layer = db_->getTech()->findLayer("M3");
  odb::dbFill::create(
      block_, false, 0, upper_layer, 100000, 100000, 120000, 115000);
  std::vector<odb::dbFill*> original;
  for (auto* fill : block_->getFills()) {
    original.push_back(fill);
  }
  const auto path = ::testing::TempDir() + "fin_solver_failure_rules.json";
  const auto write_rules = [&](const bool include_second_layer) {
    std::ofstream output(path);
    output << R"({"layers":{)";
    for (const auto* name : {"M2", "M3"}) {
      if (std::string(name) == "M3") {
        if (!include_second_layer) {
          break;
        }
        output << ",";
      }
      output << '"' << name << R"(":{"name":")" << name
             << R"(","space_to_outline":0,"non-opc":{"datatype":0,)"
                R"("space_to_fill":0.1,"space_to_non_fill":0.1,)"
                R"("width":[1],"height":[1]}})";
    }
    output << "}}";
  };
  LPFillOptions options;
  options.rules_file = path;
  options.area = {100, 100, 120, 120};
  options.window_size = 10;
  options.resolution = 2;
  options.min_density = 0.2;
  options.max_density = 0.5;
  options.min_tile_density = 0.4;
  Finale finale(db_.get(), &logger_);
  write_rules(false);
  finale.lpFill(options);
  EXPECT_GT(block_->getFills().size(), original.size());
  std::vector<odb::dbFill*> added;
  for (auto* fill : block_->getFills()) {
    if (std::find(original.begin(), original.end(), fill) == original.end()) {
      added.push_back(fill);
    }
  }
  for (auto* fill : added) {
    odb::dbFill::destroy(fill);
  }
  write_rules(true);
  expectErrorId([&] { finale.lpFill(options); }, "FIN-0014");
  EXPECT_EQ(block_->getFills().size(), original.size());
  for (auto* fill : block_->getFills()) {
    EXPECT_NE(std::find(original.begin(), original.end(), fill),
              original.end());
  }
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, PublicCommandsReportNumberedInputErrors)
{
  Finale finale(db_.get(), &logger_);
  LPFillOptions lp;
  lp.rules_file = "unused.json";
  lp.window_size = 0;
  expectErrorId([&] { finale.lpFill(lp); }, "FIN-0036");
  lp.window_size = 50;
  lp.resolution = 0;
  expectErrorId([&] { finale.lpFill(lp); }, "FIN-0036");
  lp.resolution = 4;
  lp.num_threads = 0;
  expectErrorId([&] { finale.lpFill(lp); }, "FIN-0036");
  lp.num_threads = 1;
  lp.min_density = 0.8;
  expectErrorId([&] { finale.lpFill(lp); }, "FIN-0036");
  lp.min_density = 0.2;
  lp.max_tile_density = -1;
  expectErrorId([&] { finale.lpFill(lp); }, "FIN-0036");

  options_.window_size = 0;
  expectErrorId([&] { finale.discreteDensityCheck(options_); }, "FIN-0037");
  options_.window_size = 50;
  options_.num_threads = 0;
  expectErrorId([&] { finale.discreteDensityCheck(options_); }, "FIN-0037");
  options_.num_threads = 1;
  options_.resolution = 0;
  expectErrorId([&] { finale.discreteDensityCheck(options_); }, "FIN-0037");
  options_.resolution = 4;
  options_.max_density = -1;
  expectErrorId([&] { finale.discreteDensityCheck(options_); }, "FIN-0037");
  options_.max_density = 0.7;
  options_.area = {0, 0, 10};
  expectErrorId([&] { finale.discreteDensityCheck(options_); }, "FIN-0037");

  ContinuousDensityCheckOptions continuous;
  continuous.window_size = 0;
  expectErrorId([&] { finale.continuousDensityCheck(continuous); }, "FIN-0038");
  continuous.window_size = 50;
  continuous.area = {0, 0, 10};
  expectErrorId([&] { finale.continuousDensityCheck(continuous); }, "FIN-0038");
  EXPECT_EQ(block_->getFills().size(), 2);
}

TEST_F(DiscreteDensityCheckTest, FillRulesRoundDimensionsAndValidateGrid)
{
  auto path = writeGridRules();
  auto config = loadFillRules(path.c_str(), db_->getTech(), &logger_)
                    .at(layer_)
                    .non_opc;
  ASSERT_EQ(config.shapes.size(), 1);
  EXPECT_EQ(config.shapes[0], std::make_pair(1005, 505));
  EXPECT_EQ(config.manufacturing_grid, 5);
  EXPECT_EQ(config.stagger_offset, odb::Point(205, 0));

  for (const auto& invalid :
       {std::vector<const char*>{"1.004", "0.3", "[0.205,0]"},
        std::vector<const char*>{"1.005", "0.301", "[0.205,0]"},
        std::vector<const char*>{"1.005", "0.3", "[0.001,0]"},
        std::vector<const char*>{"1.005", "0.3", "[0,0.001]"}}) {
    path = writeGridRules(invalid[0], invalid[1], invalid[2]);
    expectErrorId(
        [&] { loadFillRules(path.c_str(), db_->getTech(), &logger_); },
        "FIN-0039");
  }
  path = writeGridRules("1.005", "0.3", "[0.001,0]", "OFF");
  EXPECT_NO_THROW(loadFillRules(path.c_str(), db_->getTech(), &logger_));
  db_->getTech()->setManufacturingGrid(0);
  path = writeGridRules("1.004", "0.301", "[0.001,0]");
  config = loadFillRules(path.c_str(), db_->getTech(), &logger_)
               .at(layer_)
               .non_opc;
  EXPECT_EQ(config.manufacturing_grid, 1);
  EXPECT_EQ(config.shapes[0].first, 1004);
  EXPECT_EQ(config.stagger_offset, odb::Point(1, 0));
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest,
       BothStaggerAxesProduceOnGridFillForBothCommands)
{
  layer_->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  auto* net = odb::dbNet::create(block_, "off_grid_pin_net");
  auto* term = odb::dbBTerm::create(net, "off_grid_pin");
  auto* pin = odb::dbBPin::create(term);
  odb::dbBox::create(pin, layer_, 46001, 47002, 48004, 49003);
  std::vector<odb::dbFill*> original;
  for (auto* fill : block_->getFills()) {
    original.push_back(fill);
  }
  const odb::Rect area(40000, 40000, 60000, 60000);
  for (const auto* offset : {"[0.205,0]", "[0,0.205]"}) {
    const auto path = writeGridRules("1.005", "0.3", offset);
    for (const bool use_lp : {false, true}) {
      SCOPED_TRACE(std::string(offset) + (use_lp ? " LP" : " density"));
      Finale finale(db_.get(), &logger_);
      if (use_lp) {
        LPFillOptions options;
        options.rules_file = path;
        options.area = {40, 40, 60, 60};
        options.window_size = 10;
        options.resolution = 2;
        options.min_density = 0.2;
        options.max_density = 0.7;
        options.num_threads = 2;
        finale.lpFill(options);
      } else {
        finale.densityFill(path.c_str(), area);
      }
      std::vector<odb::dbFill*> added;
      std::vector<Rectangle> rectangles;
      Polygon90Set metal;
      for (auto* fill : block_->getFills()) {
        if (std::find(original.begin(), original.end(), fill)
            != original.end()) {
          continue;
        }
        odb::Rect bounds;
        fill->getRect(bounds);
        added.push_back(fill);
        rectangles.emplace_back(
            bounds.xMin(), bounds.yMin(), bounds.xMax(), bounds.yMax());
        metal.insert(rectangles.back());
      }
      expectGridRectangles(rectangles, area, 1005, 505, 300, 5);
      Polygon90Set keepout;
      keepout.insert(Rectangle(45900, 46901, 48105, 49104));
      const Polygon90Set overlap = metal & keepout;
      EXPECT_DOUBLE_EQ(boost::polygon::area(overlap), 0);
      for (auto* fill : added) {
        odb::dbFill::destroy(fill);
      }
    }
    std::filesystem::remove(path);
  }
}

TEST_F(DiscreteDensityCheckTest, RejectsOffGridOriginsBeforeInsertion)
{
  const auto path = writeGridRules();
  Finale finale(db_.get(), &logger_);
  expectErrorId(
      [&] {
        finale.densityFill(path.c_str(), odb::Rect(40001, 40000, 60000, 60000));
      },
      "FIN-0041");
  EXPECT_EQ(block_->getFills().size(), 2);
  LPFillOptions options;
  options.rules_file = path;
  options.area = {40.001, 40, 60, 60};
  options.window_size = 10;
  options.resolution = 2;
  expectErrorId([&] { finale.lpFill(options); }, "FIN-0036");
  EXPECT_EQ(block_->getFills().size(), 2);
  std::filesystem::remove(path);
}

TEST_F(DiscreteDensityCheckTest, FillRulesValidateStaggerOffsets)
{
  const auto path = ::testing::TempDir() + "fin_stagger_rules.json";
  const auto write_rules = [&](const char* mode, const char* offset) {
    std::ofstream output(path);
    output
        << R"({"layers":{"M2":{"name":"M2","space_to_outline":0,)"
        << R"("non-opc":{"datatype":0,"space_to_fill":0,"space_to_non_fill":0,)"
        << R"("width":[2],"height":[2],"stagger":")" << mode
        << R"(","stagger_offset":)" << offset << "}}}}";
  };
  for (const auto* mode : {"ON", "OFF"}) {
    for (const auto* offset :
         {"[-0.5,0]", "[0,-0.5]", "[-0.0001,0]", "[0,-0.0001]"}) {
      SCOPED_TRACE(std::string(mode) + " " + offset);
      write_rules(mode, offset);
      expectErrorId(
          [&] { loadFillRules(path.c_str(), db_->getTech(), &logger_); },
          "FIN-0039");
    }
    for (const auto* offset :
         {"[0.5,0]", "[0,0.5]", "[0.005,0]", "[0,0.005]"}) {
      SCOPED_TRACE(std::string(mode) + " " + offset);
      write_rules(mode, offset);
      EXPECT_NO_THROW(loadFillRules(path.c_str(), db_->getTech(), &logger_));
    }
  }
  for (const auto* offset :
       {"[0,0]", "[0.0001,0]", "[0,0.0001]", "[0.001,0]", "[0,0.001]"}) {
    write_rules("ON", offset);
    expectErrorId(
        [&] { loadFillRules(path.c_str(), db_->getTech(), &logger_); },
        "FIN-0039");
    write_rules("OFF", offset);
    EXPECT_NO_THROW(loadFillRules(path.c_str(), db_->getTech(), &logger_));
  }
  for (const auto* offset : {"[0.5,0.5]", "[0]", "[0,0,0]", "null"}) {
    write_rules("ON", offset);
    expectErrorId(
        [&] { loadFillRules(path.c_str(), db_->getTech(), &logger_); },
        "FIN-0039");
  }
  write_rules("INVALID", "[0,0]");
  expectErrorId([&] { loadFillRules(path.c_str(), db_->getTech(), &logger_); },
                "FIN-0039");
  {
    std::ofstream output(path);
    output << "{";
  }
  expectErrorId([&] { loadFillRules(path.c_str(), db_->getTech(), &logger_); },
                "FIN-0040");
  std::filesystem::remove(path);
}

double densityAtWindow(const Polygon90Set& metal, const odb::Rect& window)
{
  Polygon90Set bounds;
  bounds.insert(
      Rectangle(window.xMin(), window.yMin(), window.xMax(), window.yMax()));
  const Polygon90Set overlap = metal & bounds;
  return static_cast<double>(boost::polygon::area(overlap)) / window.area();
}

void expectContinuousMatchesBruteForce(const Polygon90Set& metal,
                                       const odb::Rect& area,
                                       const int window_size)
{
  double expected_minimum = 1.0;
  double expected_maximum = 0.0;
  for (int y = area.yMin(); y <= area.yMax() - window_size; ++y) {
    for (int x = area.xMin(); x <= area.xMax() - window_size; ++x) {
      const double density = densityAtWindow(
          metal, odb::Rect(x, y, x + window_size, y + window_size));
      expected_minimum = std::min(expected_minimum, density);
      expected_maximum = std::max(expected_maximum, density);
    }
  }
  const auto result = analyzeContinuousDensity(metal, area, window_size);
  EXPECT_DOUBLE_EQ(result.min_density, expected_minimum);
  EXPECT_DOUBLE_EQ(result.max_density, expected_maximum);
}

TEST(ContinuousDensityTest, MatchesBruteForceForEmptyFullAndOverlappingGeometry)
{
  const odb::Rect area(-5, -7, 7, 5);
  Polygon90Set metal;
  expectContinuousMatchesBruteForce(metal, area, 4);
  metal.insert(Rectangle(-100, -100, 100, 100));
  expectContinuousMatchesBruteForce(metal, area, 4);
  metal.clear();
  for (const Rectangle& rectangle : {Rectangle(-8, -8, -1, 1),
                                     Rectangle(-3, -4, 4, 3),
                                     Rectangle(5, -7, 9, -2)}) {
    metal.insert(rectangle);
  }
  expectContinuousMatchesBruteForce(metal, area, 4);
}

TEST(ContinuousDensityTest, MatchesBruteForceForDeterministicRandomRectangles)
{
  std::mt19937 generator(12345);
  for (int trial = 0; trial < 20; ++trial) {
    Polygon90Set metal;
    for (int i = 0; i < 10; ++i) {
      const int x = static_cast<int>(generator() % 20) - 8;
      const int y = static_cast<int>(generator() % 20) - 8;
      const int width = 1 + static_cast<int>(generator() % 6);
      const int height = 1 + static_cast<int>(generator() % 6);
      metal.insert(Rectangle(x, y, x + width, y + height));
    }
    expectContinuousMatchesBruteForce(metal, odb::Rect(-4, -3, 8, 9), 4);
  }
}

TEST(ContinuousDensityTest, HandlesCoordinateLimitsWithoutEventOverflow)
{
  for (const int origin : {std::numeric_limits<int>::min() + 1,
                           std::numeric_limits<int>::max() - 13}) {
    Polygon90Set metal;
    metal.insert(Rectangle(origin, origin, origin + 3, origin + 8));
    expectContinuousMatchesBruteForce(
        metal, odb::Rect(origin, origin, origin + 12, origin + 12), 4);
  }
}

TEST(ContinuousDensityTest,
     AllowsSinglePositionInNumericKernelAndRejectsInvalidInputs)
{
  Polygon90Set metal;
  metal.insert(Rectangle(0, 0, 2, 4));
  const odb::Rect area(0, 0, 4, 4);
  const auto result = analyzeContinuousDensity(metal, area, 4);
  EXPECT_DOUBLE_EQ(result.min_density, 0.5);
  EXPECT_DOUBLE_EQ(result.max_density, 0.5);
  EXPECT_THROW(analyzeContinuousDensity(metal, area, 0), std::invalid_argument);
  EXPECT_THROW(analyzeContinuousDensity(metal, area, 5), std::invalid_argument);
}

TEST_F(DiscreteDensityCheckTest, ContinuousCheckDoesNotModifyDesign)
{
  ContinuousDensityCheckOptions options;
  options.window_size = 50;
  options.layers = {"M2"};
  checkContinuousDensity(db_.get(), &logger_, options);
  EXPECT_EQ(block_->getFills().size(), 2);
}

}  // namespace
}  // namespace fin
