// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Routability-driven global placement, with congestion from RUDY and from the
// global router:
//  - A congestion target already met inflates nothing and leaves the placement
//    exactly as a plain run makes it. GRT mode routes the design to measure
//    congestion; RUDY mode doesn't.
//  - Congestion above the target inflates cells in congested tiles, and the
//    placement still converges, with lower final RUDY congestion than without
//    inflation.
//  - Inflation stays within its budget.

#include <algorithm>
#include <optional>
#include <ostream>
#include <regex>
#include <string>
#include <vector>

#include "gpl/Replace.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/IntegratedFixture.h"
#include "tst/logger_checks.h"
#include "utl/Logger.h"

namespace gpl {
namespace {

// Settings under which each congestion source inflates cells. gcd isn't
// congested, so the per-tile threshold for inflating is lowered below what its
// busiest tiles reach, and the target is one the loop can't meet.
struct CongestionSource
{
  const char* name;
  bool use_grt;
  float target_rc;
  float min_congestion_for_inflation;
};

std::ostream& operator<<(std::ostream& os, const CongestionSource& source)
{
  return os << source.name;
}

// gcd.def: nangate45 gcd, 294 cells at 65% utilization.
class RoutabilityDrivenTest
    : public tst::IntegratedFixture,
      public ::testing::WithParamInterface<CongestionSource>
{
 protected:
  RoutabilityDrivenTest() : IntegratedFixture(Technology::kNangate45, "") {}

  void SetUp() override
  {
    block_ = readDef(getFilePath("_main/openroad/gpl/test/gcd.def"), {lib_});
    ASSERT_NE(block_, nullptr);
    input_ = cells();
  }

  PlaceOptions routabilityDriven() const
  {
    PlaceOptions options;
    options.routabilityDrivenMode = true;
    options.routabilityUseRudy = !GetParam().use_grt;
    return options;
  }

  // Runs global placement from the input placement and returns what it
  // logged.
  std::string place(const PlaceOptions& options, PlaceResult* result = nullptr)
  {
    restore(input_);
    Replace replace(
        db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
    logger_.redirectStringBegin();
    const PlaceResult r = replace.doPlace(1, options);
    if (result) {
      *result = r;
    }
    return logger_.redirectStringEnd();
  }

  float metric(tst::MetricsCapture& metrics, const std::string& name)
  {
    const std::optional<std::string> value = metrics.value(name);
    EXPECT_TRUE(value.has_value()) << name;
    return value ? std::stof(*value) : 0;
  }

  // A placed cell, to compare placements and restore the input between runs.
  struct CellState
  {
    odb::dbInst* inst;
    odb::Point location;
    odb::dbPlacementStatus status;
    bool operator==(const CellState& other) const = default;
  };

  std::vector<CellState> cells() const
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

  static void restore(const std::vector<CellState>& saved)
  {
    for (const CellState& cell : saved) {
      cell.inst->setLocation(cell.location.x(), cell.location.y());
      cell.inst->setPlacementStatus(cell.status);
    }
  }

  bool routed() { return grt_.haveRoutes() || grt_.haveCongestedRoutes(); }

  std::vector<CellState> input_;
};

INSTANTIATE_TEST_SUITE_P(
    Sources,
    RoutabilityDrivenTest,
    ::testing::Values(CongestionSource{"Rudy", false, 0.1, 0.2},
                      CongestionSource{"Grt", true, 0.1, 0.6}),
    [](const auto& info) { return std::string(info.param.name); });

TEST_P(RoutabilityDrivenTest, MetTargetLeavesThePlacementUnchanged)
{
  place(PlaceOptions{});
  const std::vector<CellState> plain = cells();
  ASSERT_FALSE(routed());

  PlaceOptions options = routabilityDriven();
  options.routabilityTargetRcMetric = 1.25;
  tst::MetricsCapture metrics(logger_);
  PlaceResult result;
  const std::string log = place(options, &result);

  // Congestion is measured (GPL-0041), but nothing inflates (GPL-0042).
  EXPECT_NE(log.find("GPL-0041"), std::string::npos) << log;
  EXPECT_EQ(log.find("GPL-0042"), std::string::npos) << log;
  EXPECT_EQ(metric(metrics, "gpl__area__routability_inflation"), 0);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_TRUE(cells() == plain);
  EXPECT_EQ(routed(), GetParam().use_grt);
}

TEST_P(RoutabilityDrivenTest, InflatesCellsWhenCongestionIsAboveTarget)
{
  // A met target leaves the plain placement, whose final RUDY congestion is
  // the baseline.
  PlaceOptions options = routabilityDriven();
  options.routabilityTargetRcMetric = 1.25;
  float plain_congestion = 0;
  {
    tst::MetricsCapture metrics(logger_);
    place(options);
    plain_congestion = metric(metrics, "gpl__routability__congestion");
  }

  options.routabilityTargetRcMetric = GetParam().target_rc;
  options.routabilityMinCongestionForInflation
      = GetParam().min_congestion_for_inflation;
  tst::MetricsCapture metrics(logger_);
  PlaceResult result;
  const std::string log = place(options, &result);

  EXPECT_GT(metric(metrics, "gpl__area__routability_inflation"), 0) << log;
  // The final congestion metric is RUDY's, so it only judges RUDY mode; GRT
  // mode inflates for the router's congestion instead.
  if (!GetParam().use_grt) {
    EXPECT_LT(metric(metrics, "gpl__routability__congestion"), plain_congestion)
        << log;
  }
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
}

TEST_P(RoutabilityDrivenTest, EmptyScheduleInflatesNothing)
{
  // Settings that inflate with the default schedule.
  PlaceOptions options = routabilityDriven();
  options.routabilityTargetRcMetric = GetParam().target_rc;
  options.routabilityMinCongestionForInflation
      = GetParam().min_congestion_for_inflation;
  options.routabilityInflationOverflows.clear();
  PlaceResult result;
  const std::string log = place(options, &result);

  EXPECT_EQ(log.find("GPL-0041"), std::string::npos) << log;
  EXPECT_EQ(log.find("GPL-0042"), std::string::npos) << log;
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
}

TEST_P(RoutabilityDrivenTest, InflationStaysWithinTheBudget)
{
  // Uncapped, the first pass alone inflates about 5% of the movable area.
  PlaceOptions options = routabilityDriven();
  options.routabilityTargetRcMetric = GetParam().target_rc;
  options.routabilityMinCongestionForInflation
      = GetParam().min_congestion_for_inflation;
  options.routabilityMaxInflationTotal = 0.02;
  const float budget = 100 * options.routabilityMaxInflationTotal;
  tst::MetricsCapture metrics(logger_);
  PlaceResult result;
  const std::string log = place(options, &result);

  // Each step logs the share of the movable area inflated so far (GPL-0042).
  const std::regex re(R"(GPL-0042\].*, ([0-9.]+)% of the [0-9.]+% budget)");
  float most = 0;
  for (auto it = std::sregex_iterator(log.begin(), log.end(), re);
       it != std::sregex_iterator();
       ++it) {
    const float spent = std::stof((*it)[1]);
    EXPECT_LE(spent, budget + 0.01) << log;
    most = std::max(most, spent);
  }
  EXPECT_GT(most, 0) << log;
  EXPECT_LE(metric(metrics, "gpl__area__routability_inflation__percent"),
            budget + 0.01);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
}

}  // namespace
}  // namespace gpl
