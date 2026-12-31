// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "lr/DualMultipliers.hh"
#include "lr/LrState.hh"
#include "lr/LrSubproblem.hh"
#include "lr/SizingPowerCache.hh"
#include "lr/SweepEngine.hh"
#include "lr/Termination.hh"
#include "utl/Logger.h"

namespace rsz {
namespace {

constexpr float kTol = 1e-5f;

// ---------------------------------------------------------------------------
// Cap re-check
// ---------------------------------------------------------------------------

TEST(GlobalSizing, DriverLimitDelta)
{
  EXPECT_FLOAT_EQ(driverLimitDelta(true, 10.0f, true, 12.0f, 10.0f), -2.0f);
  EXPECT_FLOAT_EQ(driverLimitDelta(true, 10.0f, true, 12.0f, 8.0f), 0.0f);
  EXPECT_FLOAT_EQ(driverLimitDelta(false, 0.0f, true, 12.0f, 8.0f), 0.0f);
  EXPECT_FLOAT_EQ(driverLimitDelta(true, 10.0f, false, 0.0f, 10.0f), 0.0f);
}

TEST(GlobalSizing, SelectCapReverts)
{
  // Non-negative slack or no harmful contributors -> no reverts.
  EXPECT_TRUE(selectCapReverts(0.0f, {{0, -5.0f}}).empty());
  EXPECT_TRUE(selectCapReverts(1.0f, {{0, -5.0f}}).empty());
  EXPECT_TRUE(selectCapReverts(-3.0f, {{0, 1.0f}, {1, 0.0f}}).empty());

  // Picks fewest biggest offenders needed to clear violation, ignoring relief.
  EXPECT_EQ(selectCapReverts(-2.0f, {{0, -1.0f}, {1, -3.0f}}),
            (std::vector<int>{1}));
  EXPECT_EQ(
      selectCapReverts(-4.0f, {{0, 10.0f}, {1, -2.5f}, {2, -2.0f}, {3, -0.5f}}),
      (std::vector<int>{1, 2}));
  // Pre-existing violation exhausts all harmful contributors.
  EXPECT_EQ(selectCapReverts(-10.0f, {{0, -2.0f}, {1, -3.0f}, {2, 1.0f}}),
            (std::vector<int>{1, 0}));

  // Tie-break on commit order (mover index), independent of input order.
  const std::vector<CapContribution> a = {
      {.mover = 2, .slack_delta = -3.0f},
      {.mover = 0, .slack_delta = -3.0f},
      {.mover = 1, .slack_delta = -3.0f},
  };
  const std::vector<CapContribution> b = {
      {.mover = 1, .slack_delta = -3.0f},
      {.mover = 2, .slack_delta = -3.0f},
      {.mover = 0, .slack_delta = -3.0f},
  };
  EXPECT_EQ(selectCapReverts(-2.0f, a), (std::vector<int>{0}));
  EXPECT_EQ(selectCapReverts(-5.0f, a), (std::vector<int>{0, 1}));
  EXPECT_EQ(selectCapReverts(-5.0f, b), (std::vector<int>{0, 1}));
}

// ---------------------------------------------------------------------------
// KKT flow projection
// ---------------------------------------------------------------------------

// a --e0--> c --e2--> d(endpoint)
// b --e1--/
ProjectionTopology flowFixture()
{
  return {
      .vertices = {
          {.in_begin = 0, .in_end = 1, .is_endpoint = true},   // d
          {.in_begin = 1, .in_end = 3, .out_begin = 0, .out_end = 1},  // c
          {.out_begin = 1, .out_end = 2},                      // a
          {.out_begin = 2, .out_end = 3},                      // b
      },
      .in_edges = {2, 0, 1},
      .out_edges = {2, 0, 1},
  };
}

TEST(GlobalSizing, ProjectFlowBalance)
{
  const ProjectionTopology topo = flowFixture();

  // Normal rescaling preserves endpoint lambda and conserves flow at c.
  std::vector<float> lambda = {3.0f, 5.0f, 2.0f};
  projectFlowBalance(topo, LrState::kLambdaFloor, lambda);
  EXPECT_NEAR(lambda[2], 2.0f, kTol);
  EXPECT_NEAR(lambda[0], 0.75f, kTol);
  EXPECT_NEAR(lambda[1], 1.25f, kTol);

  // Zero in-sum fallback splits target evenly.
  lambda = {0.0f, 0.0f, 2.0f};
  projectFlowBalance(topo, LrState::kLambdaFloor, lambda);
  EXPECT_NEAR(lambda[0], 1.0f, kTol);
  EXPECT_NEAR(lambda[1], 1.0f, kTol);

  // Floor clamping redistributes residual among unclamped arcs.
  lambda = {10.0f, 0.1f, 5.0f};
  projectFlowBalance(topo, 1.0f, lambda);
  EXPECT_NEAR(lambda[0], 4.0f, kTol);
  EXPECT_NEAR(lambda[1], 1.0f, kTol);

  // Infeasible target (< count * floor) clamps every in-arc to floor.
  lambda = {0.4f, 0.3f, 1.5f};
  projectFlowBalance(topo, 1.0f, lambda);
  EXPECT_NEAR(lambda[0], 1.0f, kTol);
  EXPECT_NEAR(lambda[1], 1.0f, kTol);

  // Internal vertex with no outgoing arcs is left untouched.
  ProjectionTopology dangling{
      .vertices = {{.in_begin = 0, .in_end = 2}},
      .in_edges = {0, 1},
      .out_edges = {},
  };
  lambda = {0.5f, 0.3f};
  projectFlowBalance(dangling, LrState::kLambdaFloor, lambda);
  EXPECT_NEAR(lambda[0], 0.5f, kTol);
  EXPECT_NEAR(lambda[1], 0.3f, kTol);
}

// ---------------------------------------------------------------------------
// Dual seeding, Sharma arc-slack update, edge multiplier carry, config
// ---------------------------------------------------------------------------

TEST(GlobalSizing, MangirasSeederAndConfigValidate)
{
  EXPECT_NEAR(mangirasArcLambda(10.0f, 10.0f, 4.0f, 2.0f, 2.0f), 4.0f, kTol);
  EXPECT_NEAR(mangirasArcLambda(5.0f, 10.0f, 4.0f, 2.0f, 2.0f), 1.0f, kTol);
  EXPECT_NEAR(mangirasArcLambda(10.0f, 0.0f, 4.0f, 2.0f, 2.0f), 4.0f, kTol);
  EXPECT_NEAR(mangirasArcLambda(10.0f, 10.0f, 4.0f, 0.0f, 2.0f), 1.0f, kTol);
  EXPECT_NEAR(mangirasArcLambda(-1.0f, 10.0f, 4.0f, 2.0f, 2.0f), 0.0f, kTol);

  utl::Logger logger;
  GlobalSizingConfig cfg;
  EXPECT_NO_THROW(cfg.validate(&logger));
  for (GlobalSizingConfig bad : {
           GlobalSizingConfig{.max_iterations = 0},
           GlobalSizingConfig{.timing_bias = -1.0f},
       }) {
    EXPECT_THROW(bad.validate(&logger), std::runtime_error);
  }
}

TEST(GlobalSizing, SharmaArcSlackFactor)
{
  constexpr float T = 10.0f;
  EXPECT_FLOAT_EQ(sharmaArcSlackFactor(-2.0f, 0.0f, false), 1.0f);
  EXPECT_FLOAT_EQ(sharmaArcSlackFactor(0.0f, T, false), 1.0f);
  EXPECT_NEAR(
      sharmaArcSlackFactor(-2.0f, T, false), std::pow(1.2f, 4.0f), kTol);
  EXPECT_NEAR(sharmaArcSlackFactor(2.0f, T, false), 0.8f, kTol);
  EXPECT_NEAR(sharmaArcSlackFactor(-2.0f, T, true), 1.2f, kTol);
  EXPECT_NEAR(sharmaArcSlackFactor(2.0f, T, true), std::pow(0.8f, 4.0f), kTol);
  EXPECT_NEAR(sharmaArcSlackFactor(20.0f, T, false), 1e-3f, 1e-6f);
  EXPECT_NEAR(sharmaArcSlackFactor(20.0f, T, true), 1e-12f, 1e-15f);
}

TEST(GlobalSizing, CarryMultipliers)
{
  constexpr EdgeEnds kP{.from = 1, .to = 2};
  constexpr EdgeEnds kQ{.from = 3, .to = 4};
  constexpr EdgeEnds kR{.from = 5, .to = 6};
  constexpr EdgeEnds kEmpty{};

  // Re-created edge beyond vector takes its pin pair's multiplier; old slot 0s.
  std::vector<EdgeEnds> slots = {kP, kQ};
  std::vector<float> lam = {4.0f, 9.0f};
  EdgeCarryStats stats = carryMultipliers({kEmpty, kQ, kP}, slots, lam);
  EXPECT_EQ(lam, (std::vector<float>{0.0f, 9.0f, 4.0f}));
  EXPECT_EQ(stats.carried, 1);
  EXPECT_EQ(stats.started_at_zero, 0);

  // Split 1 -> 2 divides evenly; merge 2 -> 1 sums.
  slots = {kP, kEmpty, kQ};
  lam = {6.0f, 0.0f, 9.0f};
  stats = carryMultipliers({kEmpty, kP, kQ, kP}, slots, lam);
  EXPECT_EQ(lam, (std::vector<float>{0.0f, 3.0f, 9.0f, 3.0f}));
  EXPECT_EQ(stats.carried, 2);

  stats = carryMultipliers({kEmpty, kP, kQ, kEmpty}, slots, lam);
  EXPECT_EQ(lam, (std::vector<float>{0.0f, 6.0f, 9.0f, 0.0f}));
  EXPECT_EQ(stats.carried, 1);

  // Recycled id for a brand-new pin pair starts at 0, not the old pair's value.
  slots = {kP, kQ};
  lam = {5.0f, 9.0f};
  stats = carryMultipliers({kR, kQ}, slots, lam);
  EXPECT_EQ(lam, (std::vector<float>{0.0f, 9.0f}));
  EXPECT_EQ(stats.carried, 0);
  EXPECT_EQ(stats.started_at_zero, 1);
}

// ---------------------------------------------------------------------------
// Size x Vth grid
// ---------------------------------------------------------------------------

TEST(GlobalSizing, SizeVthGridAndWindow)
{
  // Flavors ordered by mean rank key (vth 10 mean 3.0 < vth 20 mean 4.0, even
  // though vth 20 has the smaller minimum 0.5).
  const std::vector<GridMember> group = {
      {.vth_key = 20, .rank_key = 0.5f, .name = "lvt_a"},
      {.vth_key = 20, .rank_key = 7.5f, .name = "lvt_b"},
      {.vth_key = 10, .rank_key = 3.0f, .name = "hvt_b"},
      {.vth_key = 10, .rank_key = 3.0f, .name = "hvt_a"},
  };
  const std::vector<GridCoord> coords = buildSizeVthGrid(group);
  EXPECT_EQ(coords[3].flavor, 0);
  EXPECT_EQ(coords[3].width_rank, 0);  // hvt_a < hvt_b on tie
  EXPECT_EQ(coords[2].flavor, 0);
  EXPECT_EQ(coords[2].width_rank, 1);
  EXPECT_EQ(coords[0].flavor, 1);
  EXPECT_EQ(coords[0].width_rank, 0);
  EXPECT_EQ(coords[1].flavor, 1);
  EXPECT_EQ(coords[1].width_rank, 1);

  // Column heights & +-1 width-rank window with shallow-column clamping.
  EXPECT_EQ(buildColumnHeights({{.flavor = 0, .width_rank = 0},
                                {.flavor = 2, .width_rank = 0}}),
            (std::vector<int>{1, 0, 1}));

  const std::vector<int> heights = {10, 3, 0};
  const GridCoord deep = {.flavor = 0, .width_rank = 7};
  EXPECT_TRUE(withinSizeStep(heights, deep, {.flavor = 0, .width_rank = 6}));
  EXPECT_TRUE(withinSizeStep(heights, deep, {.flavor = 0, .width_rank = 8}));
  EXPECT_FALSE(withinSizeStep(heights, deep, {.flavor = 0, .width_rank = 5}));
  // Shallow column clamps ref_rank=7 to 2 -> ranks 1 and 2 reachable, 0 not.
  EXPECT_TRUE(withinSizeStep(heights, deep, {.flavor = 1, .width_rank = 2}));
  EXPECT_TRUE(withinSizeStep(heights, deep, {.flavor = 1, .width_rank = 1}));
  EXPECT_FALSE(withinSizeStep(heights, deep, {.flavor = 1, .width_rank = 0}));
  EXPECT_FALSE(withinSizeStep(heights, deep, {.flavor = 2, .width_rank = 0}));
}

// ---------------------------------------------------------------------------
// SweepEngine & TimingScale
// ---------------------------------------------------------------------------

TEST(GlobalSizing, AcceptGateMoveAndTimingWeight)
{
  auto decide = [](float gain, bool downsize) {
    return LrSubproblem::GateDecision{
        .best_cost = 100.0f * (1.0f - gain),
        .baseline_cost = 100.0f,
        .best_is_downsize = downsize,
    };
  };
  EXPECT_FALSE(acceptGateMove(decide(0.01f, false), 0.02f));
  EXPECT_TRUE(acceptGateMove(decide(0.03f, false), 0.02f));
  EXPECT_TRUE(acceptGateMove(decide(0.001f, true), 0.05f));
  EXPECT_FALSE(acceptGateMove(decide(0.0f, true), 0.0f));

  const TimingScaleInput in{
      .gates = {
          {.power = 1.0f, .lambda_delay = 10.0f, .has_pressure = true},
          {.power = 5.0f, .lambda_delay = 20.0f, .has_pressure = true},
          {.power = 3.0f, .lambda_delay = 999.0f, .has_pressure = false},
      },
  };
  // median(power) = 3.0, median(priced lambda_delay) = 20.0 (upper median).
  const TimingScaleWeight w = computeTimingWeight(in, 2.0f);
  EXPECT_FALSE(w.degenerate);
  EXPECT_NEAR(w.tw, 2.0f * 3.0f / 20.0f, kTol);

  EXPECT_TRUE(computeTimingWeight({}, 1.0f).degenerate);
  EXPECT_FLOAT_EQ(computeTimingWeight({}, 1.0f).tw, 1.0f);
}

// ---------------------------------------------------------------------------
// Termination
// ---------------------------------------------------------------------------

TEST(GlobalSizing, ThresholdBatteryCriteria)
{
  const ThresholdBatteryInputs base{
      .tns = -5.0f,
      .wns = -1.0f,
      .T = 10.0f,
      .power = 100.0f,
      .tns_window_ago = -10.0f,
      .power_window_ago = 120.0f,
      .tns_at_handover = -1.0f,
  };
  auto with = [&](auto fn) {
    ThresholdBatteryInputs in = base;
    fn(in);
    return thresholdBatteryStop(in);
  };

  // Timing phase criteria.
  EXPECT_EQ(thresholdBatteryStop(base), StopReason::kNone);
  // Target exits require WNS >= setup_slack_margin.
  EXPECT_EQ(with([](auto& x) { x.tns = -0.5f; }), StopReason::kNone);
  EXPECT_EQ(with([](auto& x) { x.wns = -0.05f; }), StopReason::kNone);
  EXPECT_EQ(with([](auto& x) {
              x.wns = 0.0f;
              x.tns = 0.0f;
            }),
            StopReason::kTnsTarget);
  EXPECT_EQ(with([](auto& x) {
              x.setup_slack_margin = -0.1f;
              x.wns = -0.05f;
            }),
            StopReason::kWnsTarget);
  EXPECT_EQ(with([](auto& x) {
              x.tns = -9.5f;
              x.have_window = true;
            }),
            StopReason::kTnsStall);
  EXPECT_EQ(with([](auto& x) {
              x.tns = -8.0f;
              x.have_window = true;
            }),
            StopReason::kNone);
  EXPECT_EQ(with([](auto& x) {
              x.tns = -0.01f;
              x.wns = -0.001f;
              x.T = 0.0f;
            }),
            StopReason::kNone);

  // Power phase criteria.
  EXPECT_EQ(with([](auto& x) {
              x.phase = BatteryPhase::kPower;
              x.tns = -1.0f;
            }),
            StopReason::kNone);
  EXPECT_EQ(with([](auto& x) {
              x.phase = BatteryPhase::kPower;
              x.tns = -1.01f;
            }),
            StopReason::kTnsDegraded);
  EXPECT_EQ(with([](auto& x) {
              x.phase = BatteryPhase::kPower;
              x.tns = -1.0f;
              x.power = 99.5f;
              x.have_window = true;
              x.power_window_ago = 100.0f;
            }),
            StopReason::kPowerStall);
  EXPECT_EQ(with([](auto& x) {
              x.phase = BatteryPhase::kPower;
              x.tns = -1.0f;
              x.power = 98.0f;
              x.have_window = true;
              x.power_window_ago = 100.0f;
            }),
            StopReason::kNone);
}

TEST(GlobalSizing, TerminationPhaseHandoverAndReporting)
{
  utl::Logger logger;
  GlobalSizingConfig config;
  LrState state;
  state.logger = &logger;
  state.config = &config;
  state.T = 10.0f;

  // Flat TNS stalls timing at iter 4 -> handover -> flat power stalls at
  // iter 8.
  Termination term;
  const IterMetrics flat{
      .wns = -2.0f,
      .tns = -5.0f,
      .leakage = 100.0f,
      .power = 250.0f,
  };
  logger.redirectStringBegin();
  for (int iter = 0; iter < 8; ++iter) {
    EXPECT_EQ(term.inPowerPhase(), iter >= 4);
    EXPECT_EQ(term.stopAfterSweep(state, iter, flat), iter == 7);
  }
  term.reportRunEnd(state);
  const std::string log = logger.redirectStringEnd();

  EXPECT_NE(log.find("RSZ-0450"), std::string::npos);
  EXPECT_NE(log.find("8 iteration(s) (4 timing + 4 power)"), std::string::npos);
  EXPECT_NE(log.find("total_power=250"), std::string::npos);

  // Iteration-cap path emits RSZ-0451 once on reportRunEnd().
  Termination cap;
  logger.redirectStringBegin();
  for (int iter = 0; iter < 3; ++iter) {
    EXPECT_FALSE(cap.stopAfterSweep(state, iter, flat));
  }
  cap.reportRunEnd(state);
  cap.reportRunEnd(state);
  const std::string cap_log = logger.redirectStringEnd();
  const auto first = cap_log.find("RSZ-0451");
  EXPECT_NE(first, std::string::npos);
  EXPECT_EQ(cap_log.find("RSZ-0451", first + 1), std::string::npos);
}

TEST(GlobalSizing, ProjectFlowBalanceStaysFiniteUnderOverflowInputs)
{
  // Two-stage fanout cone: edge 0 -> v0 -> {edge 1, edge 2} -> v1 -> {edge 3,
  // edge 4}. Extreme float values near FLT_MAX must not overflow to +inf/NaN.
  ProjectionTopology topo;
  topo.in_edges = {1, 2, 0};
  topo.out_edges = {3, 4, 1, 2};
  topo.vertices = {
      {.in_begin = 0, .in_end = 2, .out_begin = 0, .out_end = 2},
      {.in_begin = 2, .in_end = 3, .out_begin = 2, .out_end = 4},
  };
  const float huge = std::numeric_limits<float>::max() * 0.75f;
  std::vector<float> lambda = {huge, huge, huge, huge, huge};
  projectFlowBalance(topo, /*floor=*/1e-6f, lambda);
  for (const float v : lambda) {
    EXPECT_TRUE(std::isfinite(v));
    EXPECT_GE(v, 1e-6f);
  }
}

TEST(GlobalSizing, CapCurve1DEvalInterpolatesAndExtrapolates)
{
  const CapCurve1D constant = CapCurve1D::constant(2.5f);
  EXPECT_FALSE(constant.useFallback());
  EXPECT_FLOAT_EQ(constant.eval(0.0f), 2.5f);
  EXPECT_FLOAT_EQ(constant.eval(100.0f), 2.5f);
  EXPECT_TRUE(CapCurve1D::fallback().useFallback());

  // Two-point curve (single segment).
  const std::vector<float> caps2 = {2.0f, 6.0f};
  const std::vector<double> vals2 = {4.0, 12.0};
  const CapCurve1D curve2 = CapCurve1D::fromSamples(caps2, vals2);
  EXPECT_FLOAT_EQ(curve2.eval(0.0f), 0.0f);
  EXPECT_FLOAT_EQ(curve2.eval(4.0f), 8.0f);
  EXPECT_FLOAT_EQ(curve2.eval(8.0f), 16.0f);

  // Five-point curve with distinct slopes per segment (2, 1, 4, 0.5) so binary
  // search exercises multiple segments, exact knots, and both extrapolations.
  const std::vector<float> caps5 = {1.0f, 3.0f, 7.0f, 9.0f, 13.0f};
  const std::vector<double> vals5 = {2.0, 6.0, 10.0, 18.0, 20.0};
  const CapCurve1D curve5 = CapCurve1D::fromSamples(caps5, vals5);

  EXPECT_FLOAT_EQ(curve5.eval(0.0f), 0.0f);
  EXPECT_FLOAT_EQ(curve5.eval(1.0f), 2.0f);
  EXPECT_FLOAT_EQ(curve5.eval(2.0f), 4.0f);
  EXPECT_FLOAT_EQ(curve5.eval(3.0f), 6.0f);
  EXPECT_FLOAT_EQ(curve5.eval(5.0f), 8.0f);
  EXPECT_FLOAT_EQ(curve5.eval(7.0f), 10.0f);
  EXPECT_FLOAT_EQ(curve5.eval(8.0f), 14.0f);
  EXPECT_FLOAT_EQ(curve5.eval(9.0f), 18.0f);
  EXPECT_FLOAT_EQ(curve5.eval(11.0f), 19.0f);
  EXPECT_FLOAT_EQ(curve5.eval(13.0f), 20.0f);
  EXPECT_FLOAT_EQ(curve5.eval(17.0f), 22.0f);
}

}  // namespace
}  // namespace rsz
