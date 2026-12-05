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

#include "gtest/gtest.h"
#include "openroad/fin/src/FillCheck.h"
#include "openroad/fin/src/FillCommon.h"

namespace fin {
namespace {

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

TEST(FillGridTest, NegativeOriginAndClippedBoundaryPreserveWindowTiles)
{
  const FillGrid grid(
      odb::Rect(-13, -7, 98, 104), odb::Point(100, 100), odb::Point(25, 25));
  ASSERT_EQ(grid.windows().size(), 1);
  EXPECT_EQ(grid.windows().front().tiles.size(), 16);
  ASSERT_EQ(grid.tiles().size(), 25);
  EXPECT_EQ(grid.tiles().back().dx(), 11);
  EXPECT_EQ(grid.tiles().back().dy(), 11);
  for (const size_t index : grid.windows().front().tiles) {
    EXPECT_EQ(grid.tiles()[index].area(), 625);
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

  std::unique_ptr<odb::dbDatabase, decltype(&odb::dbDatabase::destroy)> db_{
      nullptr,
      &odb::dbDatabase::destroy};
  odb::dbBlock* block_ = nullptr;
  odb::dbTechLayer* layer_ = nullptr;
  utl::Logger logger_;
  DiscreteDensityCheckOptions options_;
};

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

TEST_F(DiscreteDensityCheckTest, FillRulesRejectNegativeStaggerOffsets)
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
      EXPECT_THROW(loadFillRules(path.c_str(), db_->getTech(), &logger_),
                   std::invalid_argument);
    }
    for (const auto* offset : {"[0.5,0]", "[0,0.5]", "[0,0]"}) {
      SCOPED_TRACE(std::string(mode) + " " + offset);
      write_rules(mode, offset);
      EXPECT_NO_THROW(loadFillRules(path.c_str(), db_->getTech(), &logger_));
    }
  }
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
