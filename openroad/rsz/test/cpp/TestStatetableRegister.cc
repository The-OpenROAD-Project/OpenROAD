// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// Statetable-modelled registers (e.g. MBFF libraries without ff/ff_bank
// groups) and the SequentialTimingEstimator.

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>

#include "TestResizerMtFixture.hh"
#include "engine/OptimizerTypes.hh"
#include "estimator/SequentialTimingEstimator.hh"
#include "estimator/TimingEstimator.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/Sequential.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {
namespace {

// TestResizerMtSequential plus statetable_dff.lib: STDFF_X1/STDFF_X2,
// STDFFR_X1 and STDLH_X1 are Nangate45 DFF_X1/DFF_X2/DFFR_X1/DLH_X1 with the
// ff/latch group replaced by a statetable; MB2STDFF_X1 is a 2-bit MBFF and
// MB2STDFFBUS_X1 the same with the bus output Q[1:0].  CLKQMACRO_X1 is
// STDFF_X1 without its statetable, a macro with a clocked output.
class TestResizerMtStatetable : public TestResizerMtSequential
{
 protected:
  TestResizerMtStatetable()
  {
    readLiberty(getFilePath("_main/openroad/rsz/test/statetable_dff.lib"));
    if (!updateLib(lib_, "_main/openroad/rsz/test/statetable_dff.lef")) {
      throw std::runtime_error("failed to load statetable_dff.lef");
    }
  }

  sta::LibertyCell* cell(const char* name) const
  {
    return db_network_->findLibertyCell(name);
  }

  static bool hasRole(const sta::LibertyCell* cell, const sta::TimingRole* role)
  {
    for (const sta::TimingArcSet* arc_set : cell->timingArcSets()) {
      if (arc_set->role()->genericRole() == role) {
        return true;
      }
    }
    return false;
  }

  // The production cell-level register check over the per-output classifier
  // (registerOutputRejectReason): a register output exists and no output is a
  // non-register (latch/clock-gate) output.
  static bool isRegisterCell(const sta::LibertyCell* cell)
  {
    return SequentialTimingEstimator::isFlipFlop(cell);
  }
};

}  // namespace

TEST_F(TestResizerMtStatetable, RegisterCellReadsStatetables)
{
  // Statetable registers have no ff/ff_bank groups, so sequentials() is empty,
  // yet the arc-based classifier recognizes them as registers.
  for (const char* name : {
           "STDFF_X1",
           "STDFF_X2",
           "STDFFR_X1",
           "MB2STDFF_X1",
           "MB2STDFFBUS_X1",
           "STDFFHL_X1",
           "STDFFHL_X2",
           "STSDFFHL_X1",
       }) {
    const sta::LibertyCell* reg = cell(name);
    ASSERT_NE(reg, nullptr) << name;
    ASSERT_NE(reg->statetable(), nullptr) << name;
    EXPECT_TRUE(reg->sequentials().empty()) << name;
    EXPECT_TRUE(isRegisterCell(reg)) << name;
  }

  // Without read_liberty -infer_latches a statetable latch's enable arc is
  // regClkToQ like a flip-flop's; its D->Q transparency arc tells it apart.
  const sta::LibertyCell* latch = cell("STDLH_X1");
  ASSERT_NE(latch, nullptr);
  ASSERT_NE(latch->statetable(), nullptr);
  EXPECT_TRUE(hasRole(latch, sta::TimingRole::regClkToQ()));
  EXPECT_FALSE(isRegisterCell(latch));
  EXPECT_EQ(registerOutputRejectReason(latch, latch->findLibertyPort("Q")),
            RegisterOutputReject::kTransparentDataArc);

  // An MBFF with a second statetable (a scan lockup latch) after its register
  // table: OpenSTA keeps only the last, the latch, so a statetable-based check
  // would misclassify it.  The arc-based classifier reads its Q clk->Q arcs.
  const sta::LibertyCell* lockup = cell("MB2STDFFLU_X1");
  ASSERT_NE(lockup, nullptr);
  ASSERT_NE(lockup->statetable(), nullptr);
  EXPECT_TRUE(isRegisterOutput(lockup, lockup->findLibertyPort("Q0")));
  EXPECT_TRUE(isRegisterOutput(lockup, lockup->findLibertyPort("Q1")));
  EXPECT_TRUE(isRegisterCell(lockup));

  // Async set/clear (recovery/removal checks, clear arcs) is not transparency.
  EXPECT_TRUE(isRegisterOutput(cell("STDFFR_X1"),
                               cell("STDFFR_X1")->findLibertyPort("Q")));

  // A macro with clocked outputs and data checks stores no bit of its own.
  const sta::LibertyCell* clocked_macro = cell("CLKQMACRO_X1");
  ASSERT_NE(clocked_macro, nullptr);
  EXPECT_TRUE(hasRole(clocked_macro, sta::TimingRole::regClkToQ()));
  EXPECT_TRUE(hasRole(clocked_macro, sta::TimingRole::setup()));
  EXPECT_FALSE(isRegisterCell(clocked_macro));

  // Nangate45's integrated clock gate is a statetable latch.
  const sta::LibertyCell* clock_gate = cell("CLKGATE_X1");
  ASSERT_NE(clock_gate, nullptr);
  ASSERT_NE(clock_gate->statetable(), nullptr);
  EXPECT_FALSE(isRegisterCell(clock_gate));
  EXPECT_EQ(registerOutputRejectReason(clock_gate,
                                       clock_gate->findLibertyPort("GCK")),
            RegisterOutputReject::kClockGate);

  // ff/latch-group cells keep their classification.
  EXPECT_TRUE(isRegisterCell(cell("DFF_X1")));
  EXPECT_TRUE(isRegisterCell(cell("DFFR_X1")));
  EXPECT_FALSE(isRegisterCell(cell("DLH_X1")));
  EXPECT_FALSE(isRegisterCell(cell("BUF_X1")));
  EXPECT_FALSE(isRegisterCell(nullptr));
}

TEST_F(TestResizerMtStatetable, StatetableFlipFlopGetsSequentialEstimator)
{
  prepareFlipFlop("STDFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = cell("STDFF_X1");
  sta::LibertyCell* candidate = cell("STDFF_X2");
  ASSERT_NE(current, nullptr);
  ASSERT_NE(candidate, nullptr);

  // Statetable cells are size equivalents like their ff-group originals.
  const sta::LibertyCellSeq swappable = resizer_.getSwappableCells(current);
  EXPECT_NE(std::ranges::find(swappable, candidate), swappable.end());

  setDataSlack(5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");

  // A statetable flip-flop gets an estimator, so a Q-path swap is scored
  // with its D-side setup effects.
  const std::shared_ptr<const SequentialTimingEstimator> estimator
      = SequentialTimingEstimator::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(estimator, nullptr);
  const SequentialTimingEstimator::Result identity
      = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.gain, 0.0f);

  // Same timing as DFF_X1 -> DFF_X2 in FlipFlopSwapScoresItsWorstSetupSlack:
  // the larger setup time costs the D check, the cell's worst point.
  const SequentialTimingEstimator::Result swap = estimator->estimate(candidate);
  ASSERT_TRUE(swap.legal) << swap.reason;
  EXPECT_LT(swap.gain, 0.0f);
}

TEST_F(TestResizerMtStatetable, StatetableFlipFlopIsACaptureCell)
{
  // A statetable register has no ff group, but its timing arcs make it a
  // flip-flop: a violating D input makes it a capture-cell target, scored
  // like DFF_X1 -> DFF_X2 in CaptureCellGainIsItsSetupSlackChange.
  prepareFlipFlop("STDFF_X1");
  ASSERT_FALSE(HasFatalFailure());
  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  expectCaptureGainMatchesSta("STDFF_X2");
}

TEST_F(TestResizerMtStatetable, ShorthandStatetablesExpandHighLowRows)
{
  // "H/L R : - : H/L" is one row in OpenSTA (high_low input and next
  // values), standing for an H row and an L row.  Vendor MBFF libraries
  // write every data and scan load this way.
  for (const char* name : {"STDFFHL_X1", "STSDFFHL_X1", "STDLHHL_X1"}) {
    const sta::LibertyCell* shorthand = cell(name);
    ASSERT_NE(shorthand, nullptr) << name;
    ASSERT_NE(shorthand->statetable(), nullptr) << name;
    bool has_high_low_row = false;
    for (const sta::StatetableRow& row : shorthand->statetable()->table()) {
      for (const sta::StateInputValue value : row.inputValues()) {
        has_high_low_row |= value == sta::StateInputValue::high_low;
      }
    }
    EXPECT_TRUE(has_high_low_row) << name;
  }

  EXPECT_TRUE(isRegisterCell(cell("STDFFHL_X1")));
  EXPECT_TRUE(isRegisterCell(cell("STSDFFHL_X1")));
  // The same shorthand at a level is still a latch.
  const sta::LibertyCell* latch = cell("STDLHHL_X1");
  EXPECT_TRUE(hasRole(latch, sta::TimingRole::regClkToQ()));
  EXPECT_FALSE(isRegisterCell(latch));
}

TEST_F(TestResizerMtStatetable, ShorthandFlipFlopGetsSequentialEstimator)
{
  prepareFlipFlop("STDFFHL_X1");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = cell("STDFFHL_X1");
  ASSERT_NE(current, nullptr);
  setDataSlack(5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");

  const std::shared_ptr<const SequentialTimingEstimator> estimator
      = SequentialTimingEstimator::prepare(resizer_, target, SideSlackRules{});
  ASSERT_NE(estimator, nullptr);
  const SequentialTimingEstimator::Result identity
      = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.gain, 0.0f);
}

TEST_F(TestResizerMtStatetable, StatetableLatchGetsNoSequentialEstimator)
{
  prepareSequential("STDLH_X1", "G");
  ASSERT_FALSE(HasFatalFailure());
  const Target latch = makeTarget("out0", "dq_seq", "Q");
  EXPECT_EQ(
      SequentialTimingEstimator::prepare(resizer_, latch, SideSlackRules{}),
      nullptr);
}

TEST_F(TestResizerMtSequential, FaninSideLossSkipsOwnInputsScoredSequentially)
{
  prepareFlipFlop("DFF_X2");
  ASSERT_FALSE(HasFatalFailure());
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X2");
  sta::LibertyCell* larger_d = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(larger_d, nullptr);
  ASSERT_GT(larger_d->findLibertyPort("D")->capacitance(),
            current->findLibertyPort("D")->capacitance());

  setDataSlack(-5e-12, sta::MinMax::max());
  ASSERT_FALSE(HasFatalFailure());
  const Target target = makeTarget("out0", "dq_seq", "Q");

  const FaninSideLoadOptions all_critical{};
  FailReason fail_reason = FailReason::kNone;
  std::optional<EstimatorContext> context = TimingEstimator::buildContext(
      resizer_, target, 0, &fail_reason, false, false, nullptr, &all_critical);
  ASSERT_TRUE(context.has_value()) << failReasonName(fail_reason);
  EXPECT_FALSE(context->skip_target_side_loads);

  // CK -> Q is the selected arc, so the D net is a side net and dq_seq/D, the
  // register's own setup-checked input, is one of its loads.
  const sta::Pin* own_d = db_network_->findPin("dq_seq/D");
  bool found_own_d = false;
  for (const FaninSideNet& side_net : context->fanin_side_nets) {
    for (const SideLoad& load : side_net.loads) {
      if (load.pin == own_d) {
        found_own_d = true;
        EXPECT_TRUE(load.on_target);
        EXPECT_LT(load.slack, 0.0f);
      } else {
        EXPECT_FALSE(load.on_target);
      }
    }
  }
  ASSERT_TRUE(found_own_d);

  // Without a sequential estimator the delay estimator still charges it.
  const DelayEstimate charged = TimingEstimator::estimate(*context, larger_d);
  EXPECT_GT(charged.side_paths_evaluated, 0);
  EXPECT_GT(charged.side_loss, 0.0f);

  // The sequential estimator scores dq_seq/D (data delay from the larger cap
  // and the setup margin), so the fanin side loss must not charge it again.
  ASSERT_NE(
      SequentialTimingEstimator::prepare(resizer_, target, SideSlackRules{}),
      nullptr);
  context->skip_target_side_loads = true;
  const DelayEstimate skipped = TimingEstimator::estimate(*context, larger_d);
  EXPECT_EQ(skipped.side_paths_evaluated, 0);
  EXPECT_FLOAT_EQ(skipped.side_loss, 0.0f);
  EXPECT_FLOAT_EQ(skipped.arrival_impr, charged.arrival_impr);
}

// A checked data input driven directly by a primary input port with no
// set_driving_cell is modeled (prepareInput gives the port its drive
// resistance, zero here), so the register still gets an estimator -- it is
// not skipped for sizing.  The input slack is forced negative so the unscored
// check slack guard (>= 25 ps) cannot skip the D check; own.legal then shows
// that the check was modeled.
TEST_F(TestResizerMtSequential, PortDrivenDataInputWithoutDrivingCellIsModeled)
{
  prepareFlipFlop("DFF_X2");
  ASSERT_FALSE(HasFatalFailure());

  // Drive D directly from the path_in primary input port (no set_driving_cell,
  // no set_input_transition) instead of the gate-driven n1 net.
  odb::dbInst* ff = block_->findInst("dq_seq");
  ASSERT_NE(ff, nullptr);
  odb::dbNet* port_net = block_->findNet("path_in");
  ASSERT_NE(port_net, nullptr);
  ff->findITerm("D")->disconnect();
  ff->findITerm("D")->connect(port_net);

  // A large input delay forces dq_seq/D into a setup violation.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setInputDelay(db_network_->findPin("path_in"),
                      sta::RiseFallBoth::riseFall(),
                      sdc->findClock("clk"),
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.5e-9,
                      sdc);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  // D is port-driven and its setup slack is negative (well below the 25 ps
  // unscored-check guard), so a failed check would fail the whole prepare.
  sta::Vertex* d_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D"));
  ASSERT_NE(d_vertex, nullptr);
  const float d_slack = sta_->slack(d_vertex, sta::MinMax::max());
  ASSERT_LT(d_slack, 0.0f);

  const Target target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialTimingEstimator> estimator
      = SequentialTimingEstimator::prepare(resizer_, target, SideSlackRules{});
  // Definitive: missing set_driving_cell does not make prepareSetupHoldCheck
  // fail -- the register is prepared and scores its own cell.
  ASSERT_NE(estimator, nullptr);
  const SequentialTimingEstimator::Result own
      = estimator->estimate(db_network_->findLibertyCell("DFF_X2"));
  EXPECT_TRUE(own.legal) << own.reason;
}

// A candidate with a larger input capacitance on a port-driven data input
// moves the data arrival by the port's drive resistance times the
// capacitance change.  The candidate gets the current cell's check models, so
// the D setup slack, the cell's worst, loses that arrival change alone.
TEST_F(TestResizerMtSequential, PortDrivenDataInputMovesByDriveResistance)
{
  prepareFlipFlop("DFF_X2");
  ASSERT_FALSE(HasFatalFailure());
  odb::dbInst* ff = block_->findInst("dq_seq");
  ff->findITerm("D")->disconnect();
  ff->findITerm("D")->connect(block_->findNet("path_in"));
  sta::LibertyCell* current = db_network_->findLibertyCell("DFF_X2");
  sta::LibertyCell* larger_d = db_network_->findLibertyCell("DFF_X1");
  copyFlipFlopChecks(current, larger_d);
  ASSERT_FALSE(HasFatalFailure());

  // A large input delay makes D setup-critical: a later data arrival violates
  // setup, and an earlier one would only cost hold slack, which has plenty.
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setInputDelay(db_network_->findPin("path_in"),
                      sta::RiseFallBoth::riseFall(),
                      sdc->findClock("clk"),
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      sta::MinMaxAll::all(),
                      false,
                      0.5e-9,
                      sdc);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);
  ASSERT_LT(sta_->slack(
                sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D")),
                sta::MinMax::max()),
            0.0f);

  // DFF_X1 has the larger D capacitance in either transition.
  float min_delta_cap = std::numeric_limits<float>::infinity();
  float max_delta_cap = 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const float cap
        = larger_d->findLibertyPort("D")->capacitance(rf, sta::MinMax::max())
          - current->findLibertyPort("D")->capacitance(rf, sta::MinMax::max());
    ASSERT_GT(cap, 0.0f);
    min_delta_cap = std::min(min_delta_cap, cap);
    max_delta_cap = std::max(max_delta_cap, cap);
  }

  // An ideal input does not move with the load.  A 100 kOhm drive makes the
  // data arrive later by the resistance times the dC of its transition, so
  // the worst D check loses between the smaller and the larger product.
  const Target target = makeTarget("out0", "dq_seq", "Q");
  for (const float resistance : {0.0f, 100e3f}) {
    sta_->setDriveResistance(db_network_->port(db_network_->findPin("path_in")),
                             sta::RiseFallBoth::riseFall(),
                             sta::MinMaxAll::all(),
                             resistance,
                             sdc);
    sta_->updateTiming(true);
    const std::shared_ptr<const SequentialTimingEstimator> estimator
        = SequentialTimingEstimator::prepare(
            resizer_, target, SideSlackRules{});
    ASSERT_NE(estimator, nullptr);
    const SequentialTimingEstimator::Result result
        = estimator->estimate(larger_d);
    // An unmodeled driver would leave the candidate unscorable instead.
    EXPECT_EQ(result.reason, "sequential_estimate_legal");
    EXPECT_GE(-result.gain, 0.999f * resistance * min_delta_cap - 1e-18f);
    EXPECT_LE(-result.gain, 1.001f * resistance * max_delta_cap + 1e-18f);
  }
}

}  // namespace rsz
