// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Timing-driven global placement with real timing analysis, resizer and
// placement parasitics, checked by what it must do instead of by diffing the
// placed DEF:
//  - Net reweighting runs once at each configured overflow, right after the
//    placement's overflow first drops below it, and weights the worst nets
//    most.
//  - Worst slack ends better than with wirelength-only placement.
//  - Options reach the placer: the share of nets weighted and repair_timing.
//  - Resizer changes: the placement still converges after a large
//    repair_design, and scan nets are left unbuffered.
//  - Virtual CTS annotates every register clock pin, keeps the user's own
//    latencies, and leaves no annotation behind.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <regex>
#include <string>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "gpl/Replace.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/util.h"
#include "openroad/gpl/src/clockBase.h"
#include "sta/Clock.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "tst/IntegratedFixture.h"
#include "utl/Logger.h"

namespace gpl {
namespace {

// A timing-driven reweight: the iteration it ran at and the overflow there.
struct Reweight
{
  int iteration;
  float overflow;
};

// simple01-td: nangate45 gcd, 286 cells with 34 registers clocked by clk.
class TimingDrivenTest : public tst::IntegratedFixture
{
 protected:
  TimingDrivenTest() : IntegratedFixture(Technology::kNangate45, "") {}

  void SetUp() override
  {
    block_ = readDef(getFilePath("_main/openroad/gpl/test/simple01-td.def"),
                     {lib_});
    ASSERT_NE(block_, nullptr);
    sta_->postReadDb(db_.get());
    sta_->postReadDef(block_);
    // set_wire_rc -signal -layer metal3; set_wire_rc -clock -layer metal5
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
  }

  sta::Sdc* sdc() const { return sta_->cmdMode()->sdc(); }

  // create_clock -period <period_ns> clk
  sta::Clock* makeClock(const float period_ns)
  {
    const float period = period_ns * 1e-9f;
    sta::PinSet pins(db_network_);
    pins.insert(db_network_->dbToSta(block_->findBTerm("clk")));
    sta_->makeClock("core_clock",
                    pins,
                    false,
                    period,
                    {0, period / 2},
                    "",
                    sta_->cmdMode());
    return sdc()->findClock("core_clock");
  }

  // set_max_fanout <fanout> [current_design]
  void setMaxFanout(const float fanout)
  {
    sta::Cell* top = db_network_->cell(db_network_->topInstance());
    sta_->setFanoutLimit(top, sta::MinMax::max(), fanout, sdc());
  }

  // Runs global placement and returns what it logged.
  std::string place(const PlaceOptions& options, PlaceResult* result = nullptr)
  {
    Replace replace(
        db_.get(), sta_.get(), &resizer_, &grt_, nullptr, nullptr, &logger_);
    logger_.redirectStringBegin();
    const PlaceResult r = replace.doPlace(1, options);
    if (result) {
      *result = r;
    }
    return logger_.redirectStringEnd();
  }

  // Worst setup slack on placement parasitics, in seconds.
  float worstSlack()
  {
    ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
    return sta_->worstSlack(sta::MinMax::max());
  }

  // The register clock pins: every load of the clk net.
  std::vector<const sta::Pin*> clockSinks() const
  {
    std::vector<const sta::Pin*> sinks;
    for (odb::dbITerm* iterm : block_->findNet("clk")->getITerms()) {
      sinks.push_back(db_network_->dbToSta(iterm));
    }
    return sinks;
  }

  bool hasLatency(const sta::Clock* clk,
                  const sta::Pin* pin,
                  float* latency = nullptr) const
  {
    float value = 0;
    bool exists = false;
    sdc()->clockLatency(
        clk, pin, sta::RiseFall::rise(), sta::MinMax::max(), value, exists);
    if (latency) {
      *latency = value;
    }
    return exists;
  }

  // A placed cell, to restore the input between runs.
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

  int64_t hpwl() const { return odb::WireLengthEvaluator(block_).hpwl(); }

  static int count(const std::string& log, const std::string& text)
  {
    int n = 0;
    for (size_t at = log.find(text); at != std::string::npos;
         at = log.find(text, at + 1)) {
      ++n;
    }
    return n;
  }

  // Iteration and overflow of each timing-driven reweight (GPL-0101).
  static std::vector<Reweight> reweights(const std::string& log)
  {
    const std::regex re(R"(GPL-0101\]\s+Iter: (\d+), overflow: ([0-9.]+))");
    std::vector<Reweight> result;
    for (auto it = std::sregex_iterator(log.begin(), log.end(), re);
         it != std::sregex_iterator();
         ++it) {
      result.push_back({
          .iteration = std::stoi((*it)[1]),
          .overflow = std::stof((*it)[2]),
      });
    }
    return result;
  }
};

PlaceOptions timingDriven()
{
  PlaceOptions options;
  options.timingDrivenMode = true;
  return options;
}

// Overflow as the reweight schedule sees it, in whole percent.
int percent(const float overflow)
{
  return static_cast<int>(std::lround(overflow * 100));
}

// Nets are reweighted once per configured overflow, at the iteration after
// the first one whose overflow drops below it.
void expectReweightsAt(const std::vector<int>& overflows,
                       const std::vector<Reweight>& reweights,
                       const PlaceResult& result)
{
  ASSERT_EQ(reweights.size(), overflows.size());
  for (size_t i = 0; i < overflows.size(); ++i) {
    SCOPED_TRACE("overflow " + std::to_string(overflows[i]));
    const int at = reweights[i].iteration;
    ASSERT_GE(at, 2);
    EXPECT_LT(percent(result.trace[at - 1].overflow), overflows[i]);
    EXPECT_GE(percent(result.trace[at - 2].overflow), overflows[i]);
  }
}

TEST_F(TimingDrivenTest, ReweightsAtTheDefaultOverflows)
{
  makeClock(2);
  const PlaceOptions options = timingDriven();
  PlaceResult result;
  const std::string log = place(options, &result);

  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
  EXPECT_EQ(count(log, "Timing-driven iteration"), 2);
  expectReweightsAt(options.timingNetWeightOverflows, reweights(log), result);
}

TEST_F(TimingDrivenTest, ReweightsAtTheConfiguredOverflows)
{
  makeClock(2);
  PlaceOptions options = timingDriven();
  options.timingNetWeightOverflows = {80, 70, 60, 50, 40, 30, 20};
  PlaceResult result;
  const std::string log = place(options, &result);

  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_EQ(count(log, "Timing-driven iteration"), 7);
  EXPECT_NE(log.find("Timing-driven iteration 7/7"), std::string::npos);
  expectReweightsAt(options.timingNetWeightOverflows, reweights(log), result);
}

// With a 0.5 ns clock the design misses timing. Timing-driven placement
// leaves the worst slack about 100 ps better than wirelength-only placement
// of the same cells. repair_timing runs only when asked for.
TEST_F(TimingDrivenTest, ImprovesWorstSlack)
{
  makeClock(0.5);
  const std::vector<CellState> input = cells();
  place(PlaceOptions{});
  const float wirelength_only = worstSlack();
  ASSERT_LT(wirelength_only, 0);
  restore(input);

  const std::string log = place(timingDriven());
  const float timing_driven = worstSlack();

  EXPECT_GT(timing_driven, wirelength_only + 50e-12f);
  EXPECT_EQ(log.find("RSZ-0094"), std::string::npos);
}

TEST_F(TimingDrivenTest, RepairTimingRunsWhenAsked)
{
  makeClock(0.5);
  PlaceOptions options = timingDriven();
  options.timingDrivenRepairTiming = true;
  PlaceResult result;
  const std::string log = place(options, &result);

  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  // repair_timing reports the endpoints it found violating.
  EXPECT_NE(log.find("RSZ-0094"), std::string::npos);
}

// Each net's slack and weight at the first reweight, from the GPL timing
// debug output.
struct NetWeight
{
  float slack;
  float weight;
};

std::vector<NetWeight> firstReweight(const std::string& log)
{
  const size_t start = log.find("Timing-driven iteration 1/");
  const size_t end = log.find("Timing-driven iteration 2/");
  const std::string first = log.substr(start, end - start);
  const std::regex re(R"(net:\S+ slack:(\S+) weight:(\S+))");
  std::vector<NetWeight> result;
  for (auto it = std::sregex_iterator(first.begin(), first.end(), re);
       it != std::sregex_iterator();
       ++it) {
    result.push_back({
        .slack = std::stof((*it)[1]),
        .weight = std::stof((*it)[2]),
    });
  }
  return result;
}

// The worst nets get the most weight, and the weight never rises with
// slack. By default about the worst 10% of nets are weighted; at 100% nearly
// all are.
TEST_F(TimingDrivenTest, ReweightingFavorsTheCriticalNets)
{
  makeClock(2);
  logger_.setDebugLevel(utl::GPL, "timing", 1);
  const std::vector<CellState> input = cells();
  for (const float percentage : {10.0f, 100.0f}) {
    SCOPED_TRACE("nets percentage " + std::to_string(percentage));
    restore(input);
    PlaceOptions options = timingDriven();
    options.timingDrivenNetsPercentage = percentage;
    // Discard the resizer's changes so each run starts from the same netlist.
    options.keepResizeBelowOverflow = 0;
    std::vector<NetWeight> nets = firstReweight(place(options));

    ASSERT_GT(nets.size(), 100);
    std::ranges::sort(nets, {}, &NetWeight::slack);
    EXPECT_FLOAT_EQ(nets.front().weight, options.timingNetWeightMax);
    int weighted = 0;
    for (size_t i = 0; i < nets.size(); ++i) {
      weighted += nets[i].weight > 1;
      if (i > 0) {
        EXPECT_LE(nets[i].weight, nets[i - 1].weight)
            << "slack " << nets[i].slack;
      }
    }
    const double share = 100.0 * weighted / nets.size();
    EXPECT_NEAR(share, percentage, 5);
  }
}

// A fanout limit of 2 makes repair_design rebuild most of the netlist at both
// reweights. Momentum restarts after each, and the placement still converges
// with wirelength near that of the unrepaired netlist.
TEST_F(TimingDrivenTest, ConvergesAfterALargeRepair)
{
  makeClock(2);
  const std::vector<CellState> input = cells();
  place(PlaceOptions{});
  const int64_t unrepaired_hpwl = hpwl();
  restore(input);
  setMaxFanout(2);

  const PlaceOptions options = timingDriven();
  PlaceResult result;
  const std::string log = place(options, &result);

  const std::regex re(R"(gcells created: (\d+), deleted: (\d+))");
  int repairs = 0;
  for (auto it = std::sregex_iterator(log.begin(), log.end(), re);
       it != std::sregex_iterator();
       ++it) {
    EXPECT_GT(std::stoi((*it)[1]), 100);
    ++repairs;
  }
  EXPECT_EQ(repairs, 2);
  EXPECT_EQ(count(log, "restarting Nesterov momentum"), 2);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
  EXPECT_LT(hpwl(), 1.5 * unrepaired_hpwl);
}

// repair_design leaves a SCAN net unbuffered, since scan chains are
// reordered after placement, while it buffers the other high-fanout nets.
TEST_F(TimingDrivenTest, RepairLeavesScanNetsUnbuffered)
{
  makeClock(0.5);
  odb::dbNet* scan = block_->findNet(R"(ctrl.state.out_reg\[1\].qi)");
  ASSERT_NE(scan, nullptr);
  scan->setSigType(odb::dbSigType::SCAN);
  const int scan_loads = scan->getITermCount();
  constexpr int kMaxFanout = 4;
  setMaxFanout(kMaxFanout);
  // Signal nets with more loads than the limit; the clock net is not
  // repaired.
  const odb::dbNet* clk = block_->findNet("clk");
  auto over_limit = [&] {
    int count = 0;
    for (odb::dbNet* net : block_->getNets()) {
      if (net != scan && net != clk && net->getITermCount() > kMaxFanout + 1) {
        ++count;
      }
    }
    return count;
  };
  ASSERT_GT(scan_loads, kMaxFanout + 1);
  ASSERT_GT(over_limit(), 0);

  place(timingDriven());

  EXPECT_EQ(scan->getITermCount(), scan_loads);
  EXPECT_EQ(over_limit(), 0);
}

// Virtual CTS gives every register clock pin an insertion delay before each
// reweight and removes them all when placement ends.
TEST_F(TimingDrivenTest, VirtualCtsAnnotatesEveryRegisterAndCleansUp)
{
  const sta::Clock* clk = makeClock(2);
  PlaceOptions options = timingDriven();
  options.virtualCtsMode = true;
  PlaceResult result;
  const std::string log = place(options, &result);

  const std::string set_all = "set " + std::to_string(clockSinks().size())
                              + " virtual clock insertion delays";
  EXPECT_EQ(count(log, set_all), 2);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  for (const sta::Pin* pin : clockSinks()) {
    EXPECT_FALSE(hasLatency(clk, pin)) << db_network_->pathName(pin);
  }
}

// Virtual CTS leaves a register pin with a user latency alone, so the user's
// latency survives the cleanup.
TEST_F(TimingDrivenTest, VirtualCtsKeepsUserLatency)
{
  sta::Clock* clk = makeClock(2);
  const sta::Pin* user_pin
      = db_network_->dbToSta(block_->findInst("_569_")->findITerm("CK"));
  constexpr float kLatency = 0.5e-9f;
  sta_->setClockLatency(clk,
                        const_cast<sta::Pin*>(user_pin),
                        sta::RiseFallBoth::riseFall(),
                        sta::MinMaxAll::all(),
                        kLatency,
                        sdc());
  PlaceOptions options = timingDriven();
  options.virtualCtsMode = true;
  const std::string log = place(options);

  const std::string set_others = "set "
                                 + std::to_string(clockSinks().size() - 1)
                                 + " virtual clock insertion delays";
  EXPECT_EQ(count(log, set_others), 2);
  float latency = 0;
  EXPECT_TRUE(hasLatency(clk, user_pin, &latency));
  EXPECT_FLOAT_EQ(latency, kLatency);
  for (const sta::Pin* pin : clockSinks()) {
    if (pin != user_pin) {
      EXPECT_FALSE(hasLatency(clk, pin)) << db_network_->pathName(pin);
    }
  }
}

// A skew fraction above 1 is clamped to 1, with a warning: the first
// reweight sees the worst slack it sees with a fraction of exactly 1.
TEST_F(TimingDrivenTest, VirtualCtsClampsTheSkewFraction)
{
  makeClock(2);
  const std::vector<CellState> input = cells();
  PlaceOptions options = timingDriven();
  options.virtualCtsMode = true;
  // Discard the resizer's changes so both runs start from the same netlist.
  options.keepResizeBelowOverflow = 0;
  const std::regex re(R"(Timing-driven: worst slack (\S+))");
  std::smatch m;

  options.virtualCtsMaxSkewFraction = 1.0f;
  const std::string at_one = place(options);
  ASSERT_TRUE(std::regex_search(at_one, m, re));
  const float slack_at_one = std::stof(m[1]);
  restore(input);

  options.virtualCtsMaxSkewFraction = 2.0f;
  PlaceResult result;
  const std::string clamped = place(options, &result);

  EXPECT_NE(clamped.find("[WARNING GPL-0165]"), std::string::npos);
  ASSERT_TRUE(std::regex_search(clamped, m, re));
  // Unclamped, the doubled insertion delays move it by about 2 ns.
  EXPECT_NEAR(std::stof(m[1]), slack_at_one, 1e-12);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
}

// With the registers on a staircase that rises to the right, at steps that
// widen in y, Manhattan distances add up along it, so the minimum spanning
// tree virtual CTS builds is the chain through them in order.  A register's
// distance through the tree to the root, the register nearest the centroid,
// is then the Manhattan distance between them.  Each register gets that
// distance over the largest one, times the skew fraction of the period, as
// latency.
TEST_F(TimingDrivenTest, VirtualCtsLatencyFollowsTreeDistance)
{
  constexpr float kPeriodNs = 2;
  const sta::Clock* clk = makeClock(kPeriodNs);
  std::vector<odb::dbITerm*> sinks;
  for (odb::dbITerm* iterm : block_->findNet("clk")->getITerms()) {
    sinks.push_back(iterm);
  }
  std::vector<odb::Point> locations;
  for (std::size_t i = 0; i < sinks.size(); ++i) {
    const int step = static_cast<int>(i);
    const odb::Point location(1000 + 1500 * step,
                              1000 + 40 * step * (step + 1) / 2);
    sinks[i]->getInst()->setLocation(location.x(), location.y());
    sinks[i]->getInst()->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    locations.push_back(location);
  }
  ASSERT_TRUE(block_->getDieArea().intersects(locations.back()));

  // The root, which must be unique.
  double sum_x = 0;
  double sum_y = 0;
  for (const odb::Point& p : locations) {
    sum_x += p.x();
    sum_y += p.y();
  }
  const double cx = sum_x / locations.size();
  const double cy = sum_y / locations.size();
  std::vector<double> from_centroid;
  from_centroid.reserve(locations.size());
  for (const odb::Point& p : locations) {
    from_centroid.push_back(std::abs(p.x() - cx) + std::abs(p.y() - cy));
  }
  std::vector<double> sorted = from_centroid;
  std::ranges::sort(sorted);
  ASSERT_LT(sorted[0], sorted[1]);
  const odb::Point root = locations[std::ranges::min_element(from_centroid)
                                    - from_centroid.begin()];
  const auto tree_dist = [&root](const odb::Point& p) {
    return odb::Point::manhattanDistance(p, root);
  };
  int64_t max_dist = 0;
  for (const odb::Point& p : locations) {
    max_dist = std::max<int64_t>(max_dist, tree_dist(p));
  }

  ClockBase clock_base(sta_.get(), db_.get(), &logger_);
  ASSERT_TRUE(clock_base.executeVirtualCts());

  const double max_latency = clock_base.getMaxSkewFraction() * kPeriodNs * 1e-9;
  for (std::size_t i = 0; i < sinks.size(); ++i) {
    float latency = 0;
    const sta::Pin* pin = db_network_->dbToSta(sinks[i]);
    ASSERT_TRUE(hasLatency(clk, pin, &latency)) << db_network_->pathName(pin);
    EXPECT_NEAR(latency,
                max_latency * tree_dist(locations[i]) / max_dist,
                1e-6 * max_latency)
        << db_network_->pathName(pin);
  }
}

// Without a clock, virtual CTS and net reweighting are skipped with warnings,
// and placement still finishes.
TEST_F(TimingDrivenTest, VirtualCtsWithoutAClockIsSkipped)
{
  PlaceOptions options = timingDriven();
  options.virtualCtsMode = true;
  PlaceResult result;
  const std::string log = place(options, &result);

  EXPECT_NE(log.find("[WARNING GPL-0160]"), std::string::npos);
  EXPECT_NE(log.find("[WARNING GPL-0105]"), std::string::npos);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
}

}  // namespace
}  // namespace gpl
