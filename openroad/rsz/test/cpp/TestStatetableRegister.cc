// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// Statetable-modelled registers (e.g. MBFF libraries without ff/ff_bank
// groups) and the SequentialTimingEstimator.

#include "TestResizerMtFixture.hh"
// The fixture header must come first; see its comment.
#include "sta/PortDirection.hh"
#include "sta/Sequential.hh"

namespace rsz {

// TestResizerMtSequential plus statetable_dff.lib: STDFF_X1/STDFF_X2,
// STDFFR_X1 and STDLH_X1 are Nangate45 DFF_X1/DFF_X2/DFFR_X1/DLH_X1 with the
// ff/latch group replaced by a statetable; MB2STDFF_X1 is a 2-bit MBFF.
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

  // Cell-level register check over the production per-output classifier: a
  // register output exists and no output is a non-register (latch/clock-gate)
  // output.  Production classifies per output (registerOutputRejectReason).
  static bool isRegisterCell(const sta::LibertyCell* cell)
  {
    if (cell == nullptr) {
      return false;
    }
    bool any_register_output = false;
    sta::LibertyCellPortIterator port_iter(cell);
    while (port_iter.hasNext()) {
      const sta::LibertyPort* port = port_iter.next();
      if (!port->direction()->isAnyOutput()) {
        continue;
      }
      const RegisterOutputReject reason
          = registerOutputRejectReason(cell, port);
      if (reason == RegisterOutputReject::kNone) {
        any_register_output = true;
      } else if (reason != RegisterOutputReject::kNoClkToQ) {
        return false;
      }
    }
    return any_register_output;
  }
};

TEST_F(TestResizerMtStatetable, RegisterCellReadsStatetables)
{
  // Statetable registers have no ff/ff_bank groups, so sequentials() is empty,
  // yet the arc-based classifier recognizes them as registers.
  for (const char* name : {"STDFF_X1",
                           "STDFF_X2",
                           "STDFFR_X1",
                           "MB2STDFF_X1",
                           "STDFFHL_X1",
                           "STDFFHL_X2",
                           "STSDFFHL_X1"}) {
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
  // with its D-side setup/hold effects.
  const std::shared_ptr<const SequentialTimingEstimator> estimator
      = SequentialTimingEstimator::prepare(resizer_, target);
  ASSERT_NE(estimator, nullptr);
  const SequentialTimingEstimator::Result identity
      = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.weighted_side_slack_loss, 0.0f);
  EXPECT_FLOAT_EQ(identity.max_side_slack_loss, 0.0f);

  // Same timing as DFF_X1 -> DFF_X2 in
  // FlipFlopSetupPenaltyUsesCapturedDataMargin.
  const SequentialTimingEstimator::Result swap = estimator->estimate(candidate);
  ASSERT_TRUE(swap.legal) << swap.reason;
  EXPECT_GT(swap.max_side_slack_loss, 0.0f);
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
      = SequentialTimingEstimator::prepare(resizer_, target);
  ASSERT_NE(estimator, nullptr);
  const SequentialTimingEstimator::Result identity
      = estimator->estimate(current);
  ASSERT_TRUE(identity.legal) << identity.reason;
  EXPECT_FLOAT_EQ(identity.max_side_slack_loss, 0.0f);
}

TEST_F(TestResizerMtStatetable, StatetableLatchGetsNoSequentialEstimator)
{
  prepareSequential("STDLH_X1", "G");
  ASSERT_FALSE(HasFatalFailure());
  const Target latch = makeTarget("out0", "dq_seq", "Q");
  EXPECT_EQ(SequentialTimingEstimator::prepare(resizer_, latch), nullptr);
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
  std::optional<EstimatorContext> context = DelayEstimator::buildContext(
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
  const DelayEstimate charged = DelayEstimator::estimate(*context, larger_d);
  EXPECT_GT(charged.side_paths_evaluated, 0);
  EXPECT_GT(charged.side_loss, 0.0f);

  // The sequential estimator scores dq_seq/D (data delay from the larger cap
  // and the setup margin), so the fanin side loss must not charge it again.
  ASSERT_NE(SequentialTimingEstimator::prepare(resizer_, target), nullptr);
  context->skip_target_side_loads = true;
  const DelayEstimate skipped = DelayEstimator::estimate(*context, larger_d);
  EXPECT_EQ(skipped.side_paths_evaluated, 0);
  EXPECT_FLOAT_EQ(skipped.side_loss, 0.0f);
  EXPECT_FLOAT_EQ(skipped.arrival_impr, charged.arrival_impr);
}

// A checked data input driven directly by a primary input port with no
// set_driving_cell is modeled (prepareInput treats it as an unchanged-load
// primary input), so the register still gets an estimator -- it is not
// skipped for sizing.  The input slack is forced negative so the unscored
// check slack guard (>= 25 ps) cannot be what keeps prepare() non-null.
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
  // unscored-check guard), so a failed check would make prepare() return null.
  sta::Vertex* d_vertex
      = sta_->graph()->pinLoadVertex(db_network_->findPin("dq_seq/D"));
  ASSERT_NE(d_vertex, nullptr);
  const float d_slack = sta_->slack(d_vertex, sta::MinMax::max());
  ASSERT_LT(d_slack, 0.0f);

  const Target target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialTimingEstimator> estimator
      = SequentialTimingEstimator::prepare(resizer_, target);
  // Definitive: missing set_driving_cell does not make prepareSetupHoldCheck
  // fail -- the register is prepared and cap-changing candidates are scored.
  ASSERT_NE(estimator, nullptr);
  sta::LibertyCell* larger_d = db_network_->findLibertyCell("DFF_X1");
  ASSERT_NE(larger_d, nullptr);
  ASSERT_GT(larger_d->findLibertyPort("D")->capacitance(),
            db_network_->findLibertyCell("DFF_X2")
                ->findLibertyPort("D")
                ->capacitance());
  const SequentialTimingEstimator::Result bare_result
      = estimator->estimate(larger_d);
  EXPECT_TRUE(bare_result.legal) << bare_result.reason;
  EXPECT_EQ(bare_result.reason, "sequential_estimate_legal");

  // Also verify a transition-only primary input port (set_input_transition
  // without set_driving_cell or set_drive).
  sta_->setInputSlew(db_network_->port(db_network_->findPin("path_in")),
                     sta::RiseFallBoth::riseFall(),
                     sta::MinMaxAll::all(),
                     0.06e-9f,
                     sdc);
  sta_->updateTiming(true);
  const Target slew_target = makeTarget("out0", "dq_seq", "Q");
  const std::shared_ptr<const SequentialTimingEstimator> slew_estimator
      = SequentialTimingEstimator::prepare(resizer_, slew_target);
  ASSERT_NE(slew_estimator, nullptr);
  const SequentialTimingEstimator::Result slew_result
      = slew_estimator->estimate(larger_d);
  EXPECT_TRUE(slew_result.legal) << slew_result.reason;
  EXPECT_EQ(slew_result.reason, "sequential_estimate_legal");
}

}  // namespace rsz
