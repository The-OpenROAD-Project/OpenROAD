// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Routability-driven global placement, with congestion from RUDY and from the
// global router:
//  - A congestion target already met inflates nothing and leaves the placement
//    exactly as a plain run makes it. GRT mode routes the design to populate
//    the congestion grid and clears those routes afterward; RUDY mode doesn't.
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

#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "gpl/Replace.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Scene.hh"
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

  static bool hasCongestionMap(odb::dbBlock* block)
  {
    odb::dbGCellGrid* grid = block->getGCellGrid();
    return grid != nullptr
           && grid->getDirectionCongestionMap(odb::dbTechLayerDir::HORIZONTAL)
                      .numElems()
                  > 0;
  }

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
  ASSERT_FALSE(hasCongestionMap(block_));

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
  EXPECT_EQ(hasCongestionMap(block_), GetParam().use_grt);
  EXPECT_FALSE(routed());
  EXPECT_FALSE(ep_.canEstimateFromGlobalRoutes());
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

TEST_P(RoutabilityDrivenTest, PostPlacementParasiticsDoNotUseStaleRoutes)
{
  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  odb::dbTech* tech = db_->getTech();
  const sta::Scene* scene = sta_->cmdScene();
  double res = 0;
  double cap = 0;
  ep_.layerRC(tech->findLayer("metal3"), res, cap);
  ep_.setHWireSignalRC(tech, scene, res, cap);
  ep_.setVWireSignalRC(tech, scene, res, cap);
  ep_.layerRC(tech->findLayer("metal5"), res, cap);
  ep_.setHWireClkRC(tech, scene, res, cap);
  ep_.setVWireClkRC(tech, scene, res, cap);

  PlaceOptions options = routabilityDriven();
  options.routabilityTargetRcMetric = GetParam().target_rc;
  options.routabilityMinCongestionForInflation
      = GetParam().min_congestion_for_inflation;
  place(options);

  EXPECT_EQ(hasCongestionMap(block_), GetParam().use_grt);
  EXPECT_FALSE(routed());
  EXPECT_FALSE(ep_.canEstimateFromGlobalRoutes());

  dp_.detailedPlacement(0, 0);
  EXPECT_EQ(ep_.designParasiticsSrc(), est::ParasiticsSrc::kPlacement);
  logger_.redirectStringBegin();
  ep_.estimateParasitics(ep_.designParasiticsSrc());
  const std::string est_log = logger_.redirectStringEnd();
  EXPECT_EQ(est_log.find("EST-0026"), std::string::npos) << est_log;
}

class RoutingCongestionHeatmapTest : public tst::IntegratedFixture
{
 protected:
  RoutingCongestionHeatmapTest() : IntegratedFixture(Technology::kNangate45, "")
  {
  }
};

TEST_F(RoutingCongestionHeatmapTest, PopulatesGridWithoutLeavingRoutes)
{
  block_ = readDef(getFilePath("_main/openroad/gpl/test/gcd.def"), {lib_});
  ASSERT_NE(block_, nullptr);
  ASSERT_FALSE(
      block_->getGCellGrid() != nullptr
      && block_->getGCellGrid()
                 ->getDirectionCongestionMap(odb::dbTechLayerDir::HORIZONTAL)
                 .numElems()
             > 0);

  PlaceOptions options;
  options.enable_routing_congestion = true;
  Replace replace(
      db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
  logger_.redirectStringBegin();
  replace.doPlace(1, options);
  logger_.redirectStringEnd();

  odb::dbGCellGrid* grid = block_->getGCellGrid();
  ASSERT_NE(grid, nullptr);
  EXPECT_GT(grid->getDirectionCongestionMap(odb::dbTechLayerDir::HORIZONTAL)
                .numElems(),
            0);
  EXPECT_FALSE(grt_.haveRoutes());
  EXPECT_FALSE(grt_.haveCongestedRoutes());
  EXPECT_FALSE(ep_.canEstimateFromGlobalRoutes());
}

TEST_F(RoutingCongestionHeatmapTest, ClearsCongestedStateAfterOverflow)
{
  block_ = readDef(getFilePath("_main/openroad/gpl/test/gcd.def"), {lib_});
  ASSERT_NE(block_, nullptr);

  // Force overflow during the 0-iteration congestion estimate so GlobalRouter
  // marks the temporary route congested before clear() runs.
  grt_.setAdjustment(0.95F);
  PlaceOptions options;
  options.enable_routing_congestion = true;
  Replace replace(
      db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
  logger_.redirectStringBegin();
  replace.doPlace(1, options);
  const std::string log = logger_.redirectStringEnd();
  ASSERT_NE(log.find("GRT-0115"), std::string::npos) << log;

  EXPECT_FALSE(grt_.isCongested());
  EXPECT_FALSE(grt_.haveRoutes());
  EXPECT_FALSE(grt_.haveCongestedRoutes());

  // Loading clean guides later must not inherit stale congestion from gpl.
  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  odb::dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
  ASSERT_NE(metal2, nullptr);
  ASSERT_NE(metal3, nullptr);
  for (odb::dbNet* net : block_->getNets()) {
    if (!net->isSpecial()
        && net->getITerms().size() + net->getBTerms().size() >= 2) {
      odb::dbGuide::create(
          net, metal2, metal3, odb::Rect(0, 0, 5000, 5000), false);
    }
  }
  EXPECT_TRUE(grt_.haveRoutes());
  EXPECT_FALSE(grt_.haveCongestedRoutes());
}

TEST_F(RoutingCongestionHeatmapTest, CugrIncrementalSurvivesCongestionClear)
{
  block_ = readDef(getFilePath("_main/openroad/gpl/test/gcd.def"), {lib_});
  ASSERT_NE(block_, nullptr);

  Replace replace(
      db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
  PlaceOptions options;
  options.density = 0.72F;
  logger_.redirectStringBegin();
  replace.doPlace(1, options);
  replace.reset();
  grt_.setUseCUGR(true);
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(6);
  grt_.globalRoute(/*save_guides=*/true);
  grt_.startIncremental();
  options.density = 0.74F;
  options.enable_routing_congestion = true;
  replace.doPlace(1, options);
  grt_.endIncremental(/*save_guides=*/true);
  logger_.redirectStringEnd();

  EXPECT_TRUE(grt_.haveRoutes());
  EXPECT_FALSE(grt_.getRoutes().empty());
}

TEST_F(RoutingCongestionHeatmapTest,
       ResetsGlobalRoutingParasiticsSourceAfterClear)
{
  block_ = readDef(getFilePath("_main/openroad/gpl/test/gcd.def"), {lib_});
  ASSERT_NE(block_, nullptr);
  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);

  Replace replace(
      db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
  PlaceOptions options;
  options.density = 0.72F;
  logger_.redirectStringBegin();
  replace.doPlace(1, options);
  replace.reset();
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(6);
  grt_.globalRoute(/*save_guides=*/true);
  ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting);
  ASSERT_EQ(ep_.getParasiticsSrc(), est::ParasiticsSrc::kGlobalRouting);

  options.density = 0.74F;
  options.enable_routing_congestion = true;
  replace.doPlace(1, options);
  replace.reset();
  EXPECT_EQ(ep_.getParasiticsSrc(), est::ParasiticsSrc::kPlacement);

  grt_.globalRoute(/*save_guides=*/true);
  ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting);
  ASSERT_EQ(ep_.getParasiticsSrc(), est::ParasiticsSrc::kGlobalRouting);

  PlaceOptions rd_options;
  rd_options.density = 0.74F;
  rd_options.routabilityDrivenMode = true;
  rd_options.routabilityUseRudy = false;
  replace.doPlace(1, rd_options);
  logger_.redirectStringEnd();
  EXPECT_EQ(ep_.getParasiticsSrc(), est::ParasiticsSrc::kPlacement);
}

TEST_F(RoutingCongestionHeatmapTest, ClearsStaleGuidesFromPriorGlobalRoute)
{
  block_ = readDef(getFilePath("_main/openroad/gpl/test/gcd.def"), {lib_});
  ASSERT_NE(block_, nullptr);
  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  odb::dbTech* tech = db_->getTech();
  const sta::Scene* scene = sta_->cmdScene();
  double res = 0;
  double cap = 0;
  ep_.layerRC(tech->findLayer("metal3"), res, cap);
  ep_.setHWireSignalRC(tech, scene, res, cap);
  ep_.setVWireSignalRC(tech, scene, res, cap);
  ep_.layerRC(tech->findLayer("metal5"), res, cap);
  ep_.setHWireClkRC(tech, scene, res, cap);
  ep_.setVWireClkRC(tech, scene, res, cap);

  Replace replace(
      db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
  PlaceOptions options;
  options.density = 0.72F;
  logger_.redirectStringBegin();
  replace.doPlace(1, options);
  replace.reset();
  grt_.setAllowCongestion(true);
  grt_.setMinRoutingLayer(2);
  grt_.setMaxRoutingLayer(6);
  grt_.globalRoute(/*save_guides=*/true);
  ASSERT_TRUE(grt_.haveRoutes());

  // Path B: -enable_routing_congestion must not leave stale pre-placement
  // guides for designParasiticsSrc() to reload after detailed placement.
  options.density = 0.74F;
  options.enable_routing_congestion = true;
  replace.doPlace(1, options);
  replace.reset();
  dp_.detailedPlacement(0, 0);
  EXPECT_FALSE(grt_.haveRoutes());
  EXPECT_EQ(ep_.designParasiticsSrc(), est::ParasiticsSrc::kPlacement);

  // Path A: timing-driven reweight after a GRT routability step must not
  // reload stale pre-placement guides inside doNesterovPlace().
  grt_.globalRoute(/*save_guides=*/true);
  ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting);
  PlaceOptions td_rd_options;
  td_rd_options.density = 0.74F;
  td_rd_options.timingDrivenMode = true;
  td_rd_options.timingNetWeightOverflows = {12};
  td_rd_options.routabilityDrivenMode = true;
  td_rd_options.routabilityUseRudy = false;
  const PlaceResult td_result = replace.doPlace(1, td_rd_options);
  logger_.redirectStringEnd();
  EXPECT_EQ(td_result.stop, PlaceStop::kConverged);
  EXPECT_FALSE(grt_.haveRoutes());
  EXPECT_EQ(ep_.designParasiticsSrc(), est::ParasiticsSrc::kPlacement);
}

}  // namespace
}  // namespace gpl
