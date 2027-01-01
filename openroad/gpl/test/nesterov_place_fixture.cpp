// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "nesterov_place_fixture.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ostream>
#include <random>
#include <regex>
#include <string>
#include <vector>

#include "gpl/Replace.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "odb/util.h"

namespace gpl {

namespace {

// Ordinary gpl changes move recorded HPWLs by under 0.5%.
constexpr double kHpwlTolerance = 0.01;
constexpr double kIterationTolerance = 0.2;

}  // namespace

std::ostream& operator<<(std::ostream& os, const CellState& cell)
{
  return os << cell.inst->getName() << " at (" << cell.location.x() << ", "
            << cell.location.y() << ")";
}

void NesterovPlaceTest::load(const Design& design)
{
  const std::string dir = "_main/openroad/gpl/test/";
  odb::dbLib* lib = nullptr;
  if (design.lib_lef) {
    odb::dbTech* tech = loadTechLef("tech", dir + design.tech_lef);
    lib = loadLibaryLef(tech, "lib", dir + design.lib_lef);
  } else {
    lib = loadTechAndLib("tech", "lib", dir + design.tech_lef);
  }
  ASSERT_NE(lib, nullptr);
  std::vector<odb::dbLib*> libs{lib};
  if (design.macro_lef) {
    odb::dbLib* macros
        = loadLibaryLef(lib->getTech(), "macros", dir + design.macro_lef);
    ASSERT_NE(macros, nullptr);
    libs.push_back(macros);
  }
  odb::dbChip* chip = odb::dbChip::create(db_.get(), lib->getTech());
  odb::defin reader(db_.get(), &logger_);
  const std::string def = getFilePath(dir + design.def);
  ASSERT_TRUE(reader.readChip(libs, def.c_str(), chip));
  block_ = chip->getBlock();
}

Replace NesterovPlaceTest::placer()
{
  return Replace{
      db_.get(), sta_.get(), nullptr, nullptr, nullptr, nullptr, &logger_};
}

std::string NesterovPlaceTest::placeAndLog(const PlaceOptions& options,
                                           PlaceResult* result)
{
  logger_.redirectStringBegin();
  const PlaceResult r = placer().doPlace(1, options);
  if (result) {
    *result = r;
  }
  return logger_.redirectStringEnd();
}

int64_t NesterovPlaceTest::hpwl() const
{
  return odb::WireLengthEvaluator(block_).hpwl();
}

std::vector<CellState> NesterovPlaceTest::cells() const
{
  std::vector<CellState> result;
  for (odb::dbInst* inst : block_->getInsts()) {
    result.push_back({
        .inst = inst,
        .location = inst->getLocation(),
        .status = inst->getPlacementStatus(),
    });
  }
  return result;
}

void NesterovPlaceTest::restore(const std::vector<CellState>& saved)
{
  for (const CellState& cell : saved) {
    cell.inst->setLocation(cell.location.x(), cell.location.y());
    cell.inst->setPlacementStatus(cell.status);
  }
}

int64_t NesterovPlaceTest::randomSpreadHpwl()
{
  const std::vector<CellState> saved = cells();
  const odb::Rect core = block_->getCoreArea();
  // A fixed seed keeps the bound the same from run to run.
  std::mt19937 rng(1);  // NOLINT(bugprone-random-generator-seed)
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->isFixed()) {
      continue;
    }
    const odb::Rect box = inst->getBBox()->getBox();
    std::uniform_int_distribution<int> x(core.xMin(), core.xMax() - box.dx());
    std::uniform_int_distribution<int> y(core.yMin(), core.yMax() - box.dy());
    inst->setLocation(x(rng), y(rng));
  }
  const int64_t result = hpwl();
  restore(saved);
  return result;
}

int64_t NesterovPlaceTest::coveredArea(const odb::Rect& area) const
{
  int64_t covered = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    const odb::Rect box = inst->getBBox()->getBox();
    if (area.overlaps(box)) {
      covered += area.intersect(box).area();
    }
  }
  return covered;
}

int NesterovPlaceTest::movableCount() const
{
  int count = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    count += !inst->isFixed();
  }
  return count;
}

std::optional<float> NesterovPlaceTest::targetDensity(const std::string& log)
{
  const std::regex re(R"(Placement target density:\s+([0-9.]+))");
  std::smatch m;
  if (!std::regex_search(log, m, re)) {
    return std::nullopt;
  }
  return std::stof(m[1]);
}

void NesterovPlaceTest::expectInvariants(
    const std::vector<CellState>& before) const
{
  const odb::Rect core = block_->getCoreArea();
  for (const CellState& cell : before) {
    odb::dbInst* inst = cell.inst;
    if (cell.status.isFixed()) {
      EXPECT_EQ(inst->getPlacementStatus(), cell.status) << inst->getName();
      EXPECT_EQ(inst->getLocation(), cell.location)
          << inst->getName() << " is fixed";
      continue;
    }
    EXPECT_TRUE(inst->isPlaced()) << inst->getName();
    // Global placement keeps a cell's density footprint in the core. For
    // wide cells that is a little narrower than the cell, so only the
    // center is sure to be inside.
    const odb::Point center = inst->getBBox()->getBox().center();
    EXPECT_TRUE(core.intersects(center))
        << inst->getName() << " center (" << center.x() << ", " << center.y()
        << ") outside the core";
  }
}

void NesterovPlaceTest::expectConvergencePath(const PlaceResult& result)
{
  const std::vector<PlaceIteration>& trace = result.trace;
  ASSERT_EQ(std::ssize(trace), result.final_iteration + 1);
  // Rows are the look-ahead's overflow, except the last row of a converged
  // run: that one is the iterate the run settled on and wrote, a different
  // point from the look-ahead before it, so its step is not a rise in the
  // descent.
  const int64_t checked_rows = result.stop == PlaceStop::kConverged
                                   ? std::ssize(trace) - 1
                                   : std::ssize(trace);
  int upticks = 0;
  for (int i = 1; i < checked_rows; ++i) {
    const float rise = trace[i].overflow - trace[i - 1].overflow;
    if (rise > 0) {
      ++upticks;
      EXPECT_LT(rise, 0.005f) << "iteration " << trace[i].iteration;
    }
  }
  EXPECT_LE(upticks, std::ssize(trace) / 4);
  EXPECT_GT(trace.back().density_penalty, trace.front().density_penalty);
}

void NesterovPlaceTest::expectRecordedResult(
    const PlaceResult& result,
    const PlaceOptions& options,
    const int64_t recorded_hpwl,
    const int recorded_iterations) const
{
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
  EXPECT_EQ(result.hpwl, hpwl());
  const std::string record = "Record " + std::to_string(result.hpwl) + ", "
                             + std::to_string(result.final_iteration)
                             + " as this case's HPWL and iterations.";
  EXPECT_LE(result.hpwl, recorded_hpwl * (1 + kHpwlTolerance)) << record;
  EXPECT_GE(result.hpwl, recorded_hpwl * (1 - kHpwlTolerance)) << record;
  EXPECT_LE(result.final_iteration,
            std::max(recorded_iterations * (1 + kIterationTolerance),
                     recorded_iterations + 5.0))
      << record;
  EXPECT_GE(result.final_iteration,
            std::min(recorded_iterations * (1 - kIterationTolerance),
                     recorded_iterations - 5.0))
      << record;
}

}  // namespace gpl
