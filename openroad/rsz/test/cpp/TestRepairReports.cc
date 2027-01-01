// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The repair_timing diagnostics: MoveTracker, whose reports the RSZ
// move_tracker debug group turns on, and TimingEstimatorReporter, behind
// report_delay_estimator_accuracy and its rebuffering variant.

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "RszDesignFixture.hh"
#include "engine/MoveCommitter.hh"
#include "engine/MoveTracker.hh"
#include "engine/OptimizationContext.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/ProgressReporter.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "move/MoveCandidate.hh"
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

  // Checks the numbers in the table row that starts with `label`: `counts`,
  // printed with one decimal, then `slacks_ns`, printed with three.
  static void expectRow(const std::string& table,
                        const std::string& label,
                        const std::vector<double>& counts,
                        const std::vector<double>& slacks_ns)
  {
    SCOPED_TRACE(label);
    const size_t start = table.find(label + " ");
    ASSERT_NE(start, std::string::npos) << table;
    std::string row = table.substr(
        start + label.size(), table.find('\n', start) - start - label.size());
    std::ranges::replace(row, '|', ' ');
    std::ranges::replace(row, '%', ' ');
    std::istringstream stream(row);
    const std::vector<double> numbers{std::istream_iterator<double>(stream),
                                      std::istream_iterator<double>()};
    ASSERT_EQ(numbers.size(), counts.size() + slacks_ns.size()) << row;
    for (size_t i = 0; i < counts.size(); ++i) {
      EXPECT_NEAR(numbers[i], counts[i], 0.051) << "column " << i;
    }
    for (size_t i = 0; i < slacks_ns.size(); ++i) {
      EXPECT_NEAR(numbers[counts.size() + i], slacks_ns[i], 0.0011)
          << "slack column " << i;
    }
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

// Uneven commit and reject counts tell every share of the reports apart, and
// a tighter clock separates the slacks before and after the phase.
TEST_F(MoveTrackerTest, SummariesShowRatesSharesAndSlacks)
{
  MoveTracker tracker(resizer_, /*report_enabled=*/true);
  makeClock("clk", 0.2);
  tracker.captureOriginalEndpointSlack();
  makeClock("clk", 0.18);
  tracker.capturePrePhaseSlack();
  const auto move = [&](const char* type, const bool commit) {
    tracker.trackMove(pin("u1/Z"), type, MoveStateType::ATTEMPT);
    commit ? tracker.commitMoves() : tracker.rejectMoves();
  };
  tracker.setCurrentEndpoint(pin("r2/D"));
  move("SizeUpMove", true);
  move("SizeUpMove", true);
  move("SizeUpMove", true);
  move("BufferMove", false);
  tracker.setCurrentEndpoint(pin("r3/D"));
  move("SizeUpMove", true);
  move("BufferMove", false);
  makeClock("clk", 0.1);

  // Slacks in ns: the clock loses 0.02 ns before and 0.08 ns in the phase.
  const auto slacks = [](const double post) {
    return std::vector<double>{post + 0.1, post + 0.08, post, -0.08};
  };
  const double r2_slack = slack("r2/D") * 1e9;
  const double r3_slack = slack("r3/D") * 1e9;
  ASSERT_LT(r2_slack + 0.1, 0.0);
  ASSERT_LT(r3_slack + 0.1, 0.0);
  const std::string endpoints
      = textOf([&] { tracker.printEndpointSummary("Endpoints"); });
  // Count and share of attempts, rejects and commits, then the commit rate.
  expectRow(endpoints, "r2/D", {4, 66.7, 1, 50, 3, 75, 75}, slacks(r2_slack));
  expectRow(endpoints, "r3/D", {2, 33.3, 1, 50, 1, 25, 50}, slacks(r3_slack));
  expectRow(endpoints, "Total (shown)", {6, 100, 2, 100, 4, 100, 66.7}, {});
  expectRow(
      endpoints, "Maximum (WNS)", {}, slacks(std::min(r2_slack, r3_slack)));
  const double tns = r2_slack + r3_slack;
  expectRow(endpoints,
            "Total (TNS)",
            {},
            {tns + 2 * 0.1, tns + 2 * 0.08, tns, -2 * 0.08});

  const std::string moves = textOf([&] { tracker.printMoveSummary("Moves"); });
  EXPECT_THAT(moves,
              HasSubstr("Overall attempt_rate: 100.00% (6) reject_rate: "
                        "33.33% (2) commit_rate: 66.67% (4)"));
  EXPECT_THAT(moves,
              HasSubstr("SizeUpMove attempt_rate: 66.67% (4) reject_rate: "
                        "0.00% (0)  commit_rate: 66.67% (4)"));
  EXPECT_THAT(moves,
              HasSubstr("BufferMove attempt_rate: 33.33% (2) reject_rate: "
                        "33.33% (2)  commit_rate: 0.00% (0)"));

  // The totals add the next phase, here two more rejected moves.
  move("BufferMove", false);
  move("BufferMove", false);
  const std::string more = textOf([&] { tracker.printMoveSummary("More"); });
  const std::string total = more.substr(more.find("Total Summary"));
  EXPECT_THAT(total, HasSubstr("Attempts: 8 Rejects: 4 Commits: 4"));
  EXPECT_THAT(total,
              HasSubstr("Overall attempt_rate: 100.00% (8) reject_rate: "
                        "50.00% (4) commit_rate: 50.00% (4)"));
  EXPECT_THAT(total,
              HasSubstr("SizeUpMove attempt_rate: 50.00% (4) reject_rate: "
                        "0.00% (0)  commit_rate: 50.00% (4)"));
  EXPECT_THAT(total,
              HasSubstr("BufferMove attempt_rate: 50.00% (4) reject_rate: "
                        "50.00% (4)  commit_rate: 0.00% (0)"));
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

// === TimingEstimatorReporter ================================================

class TimingEstimatorReporterTest : public RepairReportsTest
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

class RebufferReportTest : public TimingEstimatorReporterTest,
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

TEST_F(TimingEstimatorReporterTest, RebufferReportsCoverMultiFanoutGates)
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

TEST_F(TimingEstimatorReporterTest, RebufferReportRejectsForeignDriverPin)
{
  loadDesign("report_delay_estimator_rebuffer_minimal.def", 0.3);
  EXPECT_LOGGER_ERROR(resizer_.reportDelayEstimatorAccuracyForRebufferTree(
                          staInst("r2"), pin("r1/Q"), 1),
                      "RSZ-3211");
  EXPECT_LOGGER_ERROR(resizer_.reportDelayEstimatorAccuracyForRebufferTree(
                          staInst("r1"), pin("r1/D"), 1),
                      "RSZ-3211");
}

TEST_F(TimingEstimatorReporterTest, SizingReportCoversTheStageWindow)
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
TEST_F(TimingEstimatorReporterTest, ReportsCoverComplexGates)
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

TEST_F(TimingEstimatorReporterTest, SizingReportSupportsLegacyEstimator)
{
  loadDesign("repair_setup1.def", 0.3);
  const std::string report = sizingReport("u2", "BUF_X4", "legacy", 1);
  EXPECT_THAT(report, HasSubstr("legacy"));
  EXPECT_THAT(report, HasSubstr("BUF_X4"));
}

TEST_F(TimingEstimatorReporterTest, SizingReportRejectsBadArguments)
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

// === ProgressReporter ======================================================

// An accepted move of the given type that leaves the netlist alone.
class CountedCandidate : public MoveCandidate
{
 public:
  CountedCandidate(Resizer& resizer, const MoveType type)
      : MoveCandidate(resizer, Target{}), type_(type)
  {
  }
  MoveResult apply() override
  {
    return {
        .accepted = true,
        .type = type_,
        .move_count = 1,
        .touched_instances = {},
    };
  }
  MoveType type() const override { return type_; }

 private:
  const MoveType type_;
};

class ProgressReporterTest : public RepairReportsTest
{
 protected:
  void SetUp() override
  {
    loadDesign("repair_setup1.def", 0.3);
    context_ = std::make_unique<OptimizationContext>(resizer_);
    context_->target_collector.init(0.0f);
    context_->target_collector.collectViolatingEndpoints();
    reporter_
        = std::make_unique<ProgressReporter>(resizer_, committer_, *context_);
  }

  std::string header(const bool show_startpoint_metrics)
  {
    logger_.redirectStringBegin();
    reporter_->printHeader(show_startpoint_metrics);
    return logger_.redirectStringEnd();
  }

  // The cells of a progress row without their padding.
  std::vector<std::string> row()
  {
    logger_.redirectStringBegin();
    reporter_->printRow("7",
                        context_->target_collector,
                        /*profile_point=*/nullptr,
                        /*show_startpoint_metrics=*/false,
                        /*worst_by_startpoint=*/false);
    std::istringstream stream(logger_.redirectStringEnd());
    std::vector<std::string> cells;
    std::string cell;
    while (std::getline(stream, cell, '|')) {
      const size_t first = cell.find_first_not_of(" \n");
      const size_t last = cell.find_last_not_of(" \n");
      cells.push_back(first == std::string::npos
                          ? ""
                          : cell.substr(first, last - first + 1));
    }
    return cells;
  }

  MoveCommitter committer_{resizer_};
  std::unique_ptr<OptimizationContext> context_;
  std::unique_ptr<ProgressReporter> reporter_;
};

TEST_F(ProgressReporterTest, HeaderRepeatsOnlyForANewLayout)
{
  EXPECT_THAT(header(false), Not(HasSubstr("StTNS")));
  EXPECT_EQ(header(false), "");
  EXPECT_THAT(header(true), HasSubstr("StTNS"));
  EXPECT_EQ(header(true), "");
  EXPECT_THAT(header(false), HasSubstr("TNS"));
}

// Different counts per move type show which types each column adds up.
TEST_F(ProgressReporterTest, RowAddsUpMovesAndArea)
{
  const std::vector<std::pair<MoveType, int>> moves = {
      {MoveType::kUnbuffer, 3},
      {MoveType::kSizeUp, 1},
      {MoveType::kSizeDownFanout, 2},
      {MoveType::kSizeUpMatch, 4},
      {MoveType::kVtSwap, 8},
      {MoveType::kBuffer, 5},
      {MoveType::kSplitLoad, 2},
      {MoveType::kClone, 6},
      {MoveType::kSwapPins, 9},
  };
  for (const std::pair<MoveType, int>& move : moves) {
    CountedCandidate candidate(resizer_, move.first);
    for (int i = 0; i < move.second; ++i) {
      ASSERT_TRUE(committer_.commit(candidate).accepted);
    }
  }
  context_->initial_design_area = 0.8 * resizer_.computeDesignArea();
  const std::vector<std::string> cells = row();
  ASSERT_EQ(cells.size(), 11);
  EXPECT_EQ(cells[0], "7");
  EXPECT_EQ(cells[1], "3");
  EXPECT_EQ(cells[2], "15");
  EXPECT_EQ(cells[3], "7");
  EXPECT_EQ(cells[4], "6");
  EXPECT_EQ(cells[5], "9");
  EXPECT_EQ(cells[6], "+25.0%");
  EXPECT_NEAR(std::stod(cells[7]), wns() / userTime(1.0), 0.0011);
  EXPECT_NEAR(std::stod(cells[8]), tns() / userTime(1.0), 0.051);
  EXPECT_EQ(std::stoi(cells[9]),
            context_->target_collector.getNumViolatingEndpoints());
  EXPECT_FLOAT_EQ(slack(cells[10].c_str()), wns());
}

// The area is computed again only after an edit through the committer.
TEST_F(ProgressReporterTest, DesignAreaFollowsTheEdits)
{
  const double area = reporter_->designArea();
  EXPECT_DOUBLE_EQ(area, resizer_.computeDesignArea());
  ASSERT_TRUE(
      resizer_.replaceCell(staInst("u1"), network_->findLibertyCell("BUF_X8")));
  const double new_area = resizer_.computeDesignArea();
  ASSERT_GT(new_area, area);
  EXPECT_DOUBLE_EQ(reporter_->designArea(), area);
  CountedCandidate candidate(resizer_, MoveType::kSizeUp);
  committer_.commit(candidate);
  EXPECT_DOUBLE_EQ(reporter_->designArea(), new_area);
}

}  // namespace
}  // namespace rsz
