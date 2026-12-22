// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The repair_timing diagnostics: MoveTracker, whose reports the RSZ
// move_tracker debug group turns on, and DelayEstimatorReporter, behind
// report_delay_estimator_accuracy and its rebuffering variant.

#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "MoveTracker.hh"
#include "RszDesignFixture.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/NetworkClass.hh"
#include "tst/logger_checks.h"
#include "utl/Logger.h"

namespace rsz {
namespace {

using testing::HasSubstr;
using testing::Not;

class RepairReportsTest : public RszDesignFixture
{
 protected:
  void loadDesign(const std::string& def_file, const double period)
  {
    loadNangate45();
    readDefDesign(def_file);
    makeClock("clk", period);
    estimatePlacement();
  }
};

// === MoveTracker ===========================================================

class MoveTrackerTest : public RepairReportsTest
{
 protected:
  void SetUp() override
  {
    loadDesign("repair_setup1.def", 0.3);
    logger_.setDebugLevel(utl::RSZ, "move_tracker", 2);
  }

  template <typename Report>
  std::string textOf(const Report& report)
  {
    logger_.redirectStringBegin();
    report();
    return logger_.redirectStringEnd();
  }
};

TEST_F(MoveTrackerTest, ChargesMovesToTheirEndpoint)
{
  MoveTracker tracker(resizer_, /*report_enabled=*/true);
  tracker.captureOriginalEndpointSlack();
  tracker.capturePrePhaseSlack();
  tracker.setCurrentEndpoint(pin("r2/D"));
  tracker.trackViolatorWithInfo(
      pin("u1/Z"), "BUF_X1", 30e-12, 20e-12, -0.3e-9, -0.3e-9);
  tracker.trackViolator(pin("u2/Z"));
  tracker.trackViolator(pin("u2/Z"));
  EXPECT_EQ(tracker.getVisitCount(pin("u1/Z")), 1);
  EXPECT_EQ(tracker.getVisitCount(pin("u2/Z")), 2);
  EXPECT_EQ(tracker.getVisitCount(pin("u3/Z")), 0);

  tracker.trackMove(pin("u1/Z"), "SizeUpMove", MoveStateType::ATTEMPT);
  tracker.commitMoves();
  tracker.trackMove(pin("u2/Z"), "BufferMove", MoveStateType::ATTEMPT);
  tracker.rejectMoves();
  ASSERT_EQ(tracker.moveLog().size(), 2);
  EXPECT_EQ(tracker.moveLog()[0].state, MoveStateType::ATTEMPT_COMMIT);
  EXPECT_EQ(tracker.moveLog()[1].state, MoveStateType::ATTEMPT_REJECT);

  const std::string endpoints
      = textOf([&] { tracker.printEndpointSummary("Endpoints"); });
  EXPECT_THAT(endpoints, HasSubstr("r2/D"));

  const std::string moves = textOf([&] { tracker.printMoveSummary("Moves"); });
  EXPECT_THAT(moves, HasSubstr("SizeUpMove"));
  EXPECT_THAT(moves, HasSubstr("BufferMove"));
  EXPECT_EQ(tracker.getTotalAttempts(), 2);
  EXPECT_EQ(tracker.getTotalCommits(), 1);
  EXPECT_EQ(tracker.getTotalRejects(), 1);
}

TEST_F(MoveTrackerTest, FinalReportsSortPinsByOutcome)
{
  MoveTracker tracker(resizer_, /*report_enabled=*/true);
  tracker.setCurrentEndpoint(pin("r2/D"));
  for (const char* name : {"u1/Z", "u2/Z", "u3/Z"}) {
    tracker.trackViolatorWithInfo(
        pin(name), "BUF_X1", 30e-12, 20e-12, -0.3e-9, -0.3e-9);
  }
  // u1 is repaired, u2 only fails and u4 is critical but never visited.
  tracker.trackMove(pin("u1/Z"), "SizeUpMove", MoveStateType::ATTEMPT);
  tracker.commitMoves();
  tracker.trackMove(pin("u2/Z"), "BufferMove", MoveStateType::ATTEMPT);
  tracker.rejectMoves();
  tracker.trackCriticalPins({});

  const std::string success
      = textOf([&] { tracker.printSuccessReport("Success"); });
  EXPECT_THAT(success, HasSubstr("u1/Z"));
  EXPECT_THAT(success, Not(HasSubstr("u2/Z")));

  const std::string failure
      = textOf([&] { tracker.printFailureReport("Failure"); });
  EXPECT_THAT(failure, HasSubstr("u2/Z"));
  EXPECT_THAT(failure, Not(HasSubstr("u1/Z")));

  const std::string missed
      = textOf([&] { tracker.printMissedOpportunitiesReport("Missed"); });
  EXPECT_THAT(missed, HasSubstr("u4/Z"));
  EXPECT_THAT(missed, Not(HasSubstr("u1/Z")));
}

TEST_F(MoveTrackerTest, SlackReportsShowViolatingEndpoints)
{
  MoveTracker tracker(resizer_, /*report_enabled=*/true);
  tracker.captureInitialSlackDistribution();
  const std::string distribution
      = textOf([&] { tracker.printSlackDistribution("Slack"); });
  EXPECT_THAT(distribution, HasSubstr("Pre-Optimization"));
  EXPECT_THAT(distribution, HasSubstr("Post-Optimization"));

  const std::string endpoints
      = textOf([&] { tracker.printTopBinEndpoints("Endpoints", 5); });
  EXPECT_THAT(endpoints, HasSubstr("r2/D"));

  const std::string paths = textOf(
      [&] { tracker.printCriticalEndpointPathHistogram("Critical paths"); });
  EXPECT_THAT(paths, HasSubstr("r2/D"));
}

// A destroyed pin leaves the distribution and comes back when the ECO that
// destroyed it is undone.
TEST_F(MoveTrackerTest, DestroyedPinLeavesDistribution)
{
  MoveTracker tracker(resizer_, /*report_enabled=*/true);
  tracker.captureInitialSlackDistribution();
  const std::string intact
      = textOf([&] { tracker.printSlackDistribution("Slack"); });
  EXPECT_THAT(intact, HasSubstr("(0 destroyed)"));
  sta::Instance* buffer = staInst("u3");
  resizer_.removeBuffers({buffer});
  ASSERT_EQ(block_->findInst("u3"), nullptr);
  const std::string removed
      = textOf([&] { tracker.printSlackDistribution("Slack"); });
  EXPECT_THAT(removed, HasSubstr("(1 destroyed)"));
}

TEST_F(MoveTrackerTest, ReportsWhenAllEndpointsMeetTiming)
{
  sta::Clock* clock = makeClock("clk", 10.0);
  ASSERT_NE(clock, nullptr);
  ASSERT_GT(wns(), 0.0);
  MoveTracker tracker(resizer_, /*report_enabled=*/true);
  EXPECT_THAT(textOf([&] { tracker.printTopBinEndpoints("Endpoints"); }),
              HasSubstr("all meet timing"));
  EXPECT_THAT(
      textOf([&] { tracker.printCriticalEndpointPathHistogram("Paths"); }),
      HasSubstr("No violating endpoints"));
}

TEST_F(MoveTrackerTest, RepairReportsWithoutChangingTiming)
{
  const std::string report = textOf([&] {
    repairSetup({.phases = "WNS LEGACY LAST_GASP", .max_passes = 20});
  });
  EXPECT_THAT(report, HasSubstr("Optimization Analysis Reports"));
  EXPECT_THAT(report, HasSubstr("WNS_PATH Phase Summary"));
  EXPECT_THAT(report, HasSubstr("Successful Optimizations Report"));
  EXPECT_GT(wns(), 0.0);
}

TEST_F(RepairReportsTest, TrackerReportsEveryPhaseOfLargerDesign)
{
  loadDesign("gcd_nangate45_placed.def", 0.35);
  logger_.setDebugLevel(utl::RSZ, "move_tracker", 3);
  logger_.redirectStringBegin();
  repairSetup({
      .phases = "WNS_CONE TNS ENDPOINT_FANIN LEGACY",
      .repair_tns = 0.1,
      .max_passes = 5,
  });
  const std::string report = logger_.redirectStringEnd();
  // The registers still violate, so the reports list endpoints and paths.
  ASSERT_LT(wns(), 0.0);
  EXPECT_THAT(report, HasSubstr("TNS Phase"));
  EXPECT_THAT(report, HasSubstr("Critical Endpoint Path Distribution"));
  EXPECT_THAT(report, HasSubstr("Unsuccessful Optimizations Report"));
}

// === DelayEstimatorReporter ================================================

class DelayEstimatorReporterTest : public RepairReportsTest
{
 protected:
  // The report tries its edits on the design and must undo all of them.
  std::string rebufferReport(const char* inst_name,
                             const char* driver_pin,
                             const int delay_levels = 1)
  {
    const std::map<std::string, std::string> cells = cellUsage();
    const float wns_before = wns();
    logger_.redirectStringBegin();
    resizer_.reportDelayEstimatorAccuracyForRebufferTree(
        staInst(inst_name), pin(driver_pin), delay_levels);
    std::string report = logger_.redirectStringEnd();
    EXPECT_EQ(cellUsage(), cells);
    EXPECT_NEAR(wns(), wns_before, 1e-13);
    return report;
  }

  std::string sizingReport(const char* inst_name,
                           const char* lib_cell,
                           const std::string& estimator,
                           const int delay_levels)
  {
    const std::map<std::string, std::string> cells = cellUsage();
    const float wns_before = wns();
    logger_.redirectStringBegin();
    resizer_.reportDelayEstimatorAccuracy(staInst(inst_name),
                                          network_->findLibertyCell(lib_cell),
                                          estimator,
                                          delay_levels);
    std::string report = logger_.redirectStringEnd();
    EXPECT_EQ(cellUsage(), cells);
    EXPECT_NEAR(wns(), wns_before, 1e-13);
    return report;
  }
};

class RebufferReportTest : public DelayEstimatorReporterTest,
                           public testing::WithParamInterface<const char*>
{
};

TEST_P(RebufferReportTest, ComparesTreeWithStaAndRestoresDesign)
{
  loadDesign(
      std::string("report_delay_estimator_rebuffer_") + GetParam() + ".def",
      0.3);
  const std::string report = rebufferReport("r1", "r1/Q");
  EXPECT_THAT(report, HasSubstr("r1/Q"));
  EXPECT_THAT(report, HasSubstr("estimated"));
  EXPECT_THAT(report, HasSubstr("golden"));
}

INSTANTIATE_TEST_SUITE_P(Trees,
                         RebufferReportTest,
                         testing::Values("fanout8",
                                         "minimal",
                                         "prebuffered",
                                         "side_paths",
                                         "steiner"));

TEST_F(DelayEstimatorReporterTest, RebufferReportsCoverMultiFanoutGates)
{
  loadDesign("gcd_nangate45_placed.def", 0.4);
  int reports = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    odb::dbITerm* output = inst->getFirstOutput();
    if (reports == 8 || output == nullptr || output->getNet() == nullptr
        || output->getNet()->getITermCount() < 4) {
      continue;
    }
    odb::dbITerm* load = output->getNet()->get1stSignalInput(false);
    if (load == nullptr || slack(load->getName().c_str()) > 0.0) {
      continue;
    }
    const std::string name = inst->getName();
    const std::string driver = output->getName();
    EXPECT_THAT(
        rebufferReport(name.c_str(), driver.c_str(), /*delay_levels=*/2),
        HasSubstr(driver));
    ++reports;
  }
  EXPECT_EQ(reports, 8);
}

TEST_F(DelayEstimatorReporterTest, RebufferReportRejectsForeignDriverPin)
{
  loadDesign("report_delay_estimator_rebuffer_minimal.def", 0.3);
  EXPECT_LOGGER_ERROR(resizer_.reportDelayEstimatorAccuracyForRebufferTree(
                          staInst("r2"), pin("r1/Q"), 1),
                      "RSZ-3211");
  EXPECT_LOGGER_ERROR(resizer_.reportDelayEstimatorAccuracyForRebufferTree(
                          staInst("r1"), pin("r1/D"), 1),
                      "RSZ-3211");
}

TEST_F(DelayEstimatorReporterTest, SizingReportCoversTheStageWindow)
{
  loadDesign("repair_setup1.def", 0.3);
  const std::string window = sizingReport("u2", "BUF_X4", "stage_window", 1);
  EXPECT_THAT(window, HasSubstr("pre=BUF_X1  post=BUF_X4"));
  EXPECT_THAT(window, HasSubstr("pin=u1/Z"));
  EXPECT_THAT(window, HasSubstr("pin=u3/Z"));
  // Without neighbor levels the window is the resized stage alone.
  const std::string single = sizingReport("u2", "BUF_X4", "stage_window", 0);
  EXPECT_THAT(single, HasSubstr("u2/Z"));
  EXPECT_THAT(single, Not(HasSubstr("pin=u3/Z")));
}

// Complex gates have several inputs and arcs per stage to choose from.
TEST_F(DelayEstimatorReporterTest, ReportsCoverComplexGates)
{
  loadDesign("gcd_nangate45_placed.def", 0.4);
  int reports = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    const std::string master = inst->getMaster()->getName();
    odb::dbITerm* output = inst->getFirstOutput();
    if (reports == 12 || output == nullptr || !master.ends_with("_X1")
        || master.starts_with("DFF")) {
      continue;
    }
    // Resize violating gates to the next drive strength.
    std::string larger = master;
    larger.back() = '2';
    odb::dbITerm* load = output->getNet()->get1stSignalInput(false);
    if (network_->findLibertyCell(larger) == nullptr || load == nullptr
        || slack(load->getName().c_str()) > 0.0) {
      continue;
    }
    std::string cells = "pre=";
    cells.append(master).append("  post=").append(larger);
    const std::string name = inst->getName();
    EXPECT_THAT(sizingReport(name.c_str(), larger.c_str(), "stage_window", 2),
                HasSubstr(cells));
    ++reports;
  }
  EXPECT_EQ(reports, 12);
}

TEST_F(DelayEstimatorReporterTest, SizingReportSupportsLegacyEstimator)
{
  loadDesign("repair_setup1.def", 0.3);
  const std::string report = sizingReport("u2", "BUF_X4", "legacy", 1);
  EXPECT_THAT(report, HasSubstr("legacy"));
  EXPECT_THAT(report, HasSubstr("BUF_X4"));
}

TEST_F(DelayEstimatorReporterTest, SizingReportRejectsBadArguments)
{
  loadDesign("repair_setup1.def", 0.3);
  EXPECT_TRUE(Resizer::isValidDelayEstimatorName("stage_window"));
  EXPECT_TRUE(Resizer::isValidDelayEstimatorName("legacy"));
  EXPECT_FALSE(Resizer::isValidDelayEstimatorName("spice"));
  EXPECT_THAT(Resizer::delayEstimatorNames(), HasSubstr("stage_window"));
  EXPECT_LOGGER_ERROR(
      resizer_.reportDelayEstimatorAccuracy(
          staInst("u2"), network_->findLibertyCell("BUF_X4"), "spice", 1),
      "RSZ-3200");
  // A register that drives no setup path has no stage to report.
  EXPECT_THROW(
      resizer_.reportDelayEstimatorAccuracy(staInst("r12"),
                                            network_->findLibertyCell("DFF_X2"),
                                            "stage_window",
                                            1),
      std::runtime_error);
  // A cell without the driver port cannot replace the instance.
  EXPECT_THROW(
      resizer_.reportDelayEstimatorAccuracy(staInst("u2"),
                                            network_->findLibertyCell("INV_X1"),
                                            "stage_window",
                                            1),
      std::runtime_error);
}

}  // namespace
}  // namespace rsz
