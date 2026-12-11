// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Minimal reproducer for an OpenSTA incremental required-time propagation bug
// discovered by dbsta_incremental_timing_fuzz_test:
//
// When a vertex V's winning arrival Tag changes (e.g. a different CRPR clock
// pin wins on a propagated clock, so tag_group != prev_tag_group),
// Search::setVertexArrivals() calls vertex->deletePaths() + makePaths(), which
// resets V's Path::required_ to +/-INF and calls requiredInvalid(V) (enqueuing
// only V, not its fanin). If V's downstream path to all endpoints is also
// severed in the same batch (so V's true new required time is +/-INF),
// RequiredVisitor::visit(V) compares prev_req (+/-INF) against new_req
// (+/-INF), sees changed == false, and skips enqueueFanin(V). Untouched fanin
// pins (nand0/A1, ff_in0/Q) then retain stale finite required times.

#include <cmath>
#include <limits>
#include <string>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/fixture.h"
#include "tst/loaded_design.h"

namespace sta {
namespace {

class TestDbStaIncrementalRequired : public tst::Fixture
{
 protected:
  TestDbStaIncrementalRequired()
  {
    tst::loadTechnology(
        tst::Technology::kNangate45, db_.get(), sta_.get(), &logger_);
    db_->setLogger(&logger_);
    db_network_ = sta_->getDbNetwork();
  }

  float vertexRequired(const char* pin_name,
                       bool is_driver,
                       const RiseFallBoth* rf,
                       const MinMax* min_max)
  {
    Pin* pin = db_network_->findPin(pin_name);
    EXPECT_NE(pin, nullptr) << "Missing pin " << pin_name;
    if (pin == nullptr) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    Graph* graph = sta_->graph();
    Vertex* v
        = is_driver ? graph->pinDrvrVertex(pin) : graph->pinLoadVertex(pin);
    EXPECT_NE(v, nullptr) << "Missing vertex for " << pin_name;
    if (v == nullptr) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    return delayAsFloat(sta_->required(v, rf, sta_->scenes(), min_max));
  }

  dbNetwork* db_network_ = nullptr;
};

TEST_F(TestDbStaIncrementalRequired,
       ArrivalResetAndSeveredEndpointInvalidatesFaninRequireds)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  odb::dbBlock* block = odb::dbBlock::create(chip, "top");

  auto make_net
      = [&](const char* name) { return odb::dbNet::create(block, name); };
  auto make_bterm = [&](const char* name, odb::dbIoType io, odb::dbNet* net) {
    odb::dbBTerm* bt = odb::dbBTerm::create(net, name);
    bt->setIoType(io);
    return bt;
  };
  auto make_inst = [&](const char* master_name, const char* inst_name) {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << "Missing master " << master_name;
    if (master == nullptr) {
      return static_cast<odb::dbInst*>(nullptr);
    }
    return odb::dbInst::create(block, master, inst_name);
  };

  odb::dbNet* clk = make_net("clk");
  odb::dbNet* clk_buf_net = make_net("clk_buf_net");
  odb::dbNet* in0 = make_net("in0");
  odb::dbNet* in1 = make_net("in1");
  odb::dbNet* out0 = make_net("out0");
  odb::dbNet* out1 = make_net("out1");
  make_bterm("clk", odb::dbIoType::INPUT, clk);
  make_bterm("in0", odb::dbIoType::INPUT, in0);
  make_bterm("in1", odb::dbIoType::INPUT, in1);
  make_bterm("out0", odb::dbIoType::OUTPUT, out0);
  make_bterm("out1", odb::dbIoType::OUTPUT, out1);

  odb::dbInst* clk_buf = make_inst("BUF_X4", "clk_buf");
  clk_buf->findITerm("A")->connect(clk);
  clk_buf->findITerm("Z")->connect(clk_buf_net);

  odb::dbNet* q0 = make_net("q0");
  odb::dbNet* q1 = make_net("q1");
  odb::dbNet* n_a = make_net("n_a");
  odb::dbNet* n_b = make_net("n_b");
  odb::dbNet* n_g0 = make_net("n_g0");
  odb::dbNet* n_out = make_net("n_out");
  odb::dbNet* n_b0 = make_net("n_b0");

  // Launch flops (clocked via propagated clock buffer so each flop carries a
  // distinct CRPR tag).
  odb::dbInst* ff_in0 = make_inst("DFF_X1", "ff_in0");
  ff_in0->findITerm("CK")->connect(clk_buf_net);
  ff_in0->findITerm("D")->connect(in0);
  ff_in0->findITerm("Q")->connect(q0);

  odb::dbInst* ff_in1 = make_inst("DFF_X1", "ff_in1");
  ff_in1->findITerm("CK")->connect(clk_buf_net);
  ff_in1->findITerm("D")->connect(in1);
  ff_in1->findITerm("Q")->connect(q1);

  // Two symmetric branches feeding nand0: initially buf_b (BUF_X4) is faster
  // than buf_a (BUF_X2); downsizing buf_b to BUF_X1 flips which launch flop
  // wins at nand0/ZN, changing nand0/ZN's TagGroup.
  odb::dbInst* buf_a = make_inst("BUF_X2", "buf_a");
  buf_a->findITerm("A")->connect(q0);
  buf_a->findITerm("Z")->connect(n_a);

  odb::dbInst* buf_b = make_inst("BUF_X4", "buf_b");
  buf_b->findITerm("A")->connect(q1);
  buf_b->findITerm("Z")->connect(n_b);

  // Path A from ff_in0/Q: buf_a -> nand0 -> buf_out -> ff_out0/D.
  // Inserting buf_out isolates nand0/ZN's load capacitance when ff_out0/D is
  // disconnected, so nand0/A1 relies on RequiredVisitor::visit(nand0/ZN) to
  // propagate +/-INF back to nand0/A1.
  odb::dbInst* nand0 = make_inst("NAND2_X1", "nand0");
  nand0->findITerm("A1")->connect(n_a);
  nand0->findITerm("A2")->connect(n_b);
  nand0->findITerm("ZN")->connect(n_g0);

  odb::dbInst* buf_out = make_inst("BUF_X1", "buf_out");
  buf_out->findITerm("A")->connect(n_g0);
  buf_out->findITerm("Z")->connect(n_out);

  // Path B from ff_in0/Q: buf0 -> ff_out1/D (remains live with different
  // required time).
  odb::dbInst* buf0 = make_inst("BUF_X4", "buf0");
  buf0->findITerm("A")->connect(q0);
  buf0->findITerm("Z")->connect(n_b0);

  // Capture flops.
  odb::dbInst* ff_out0 = make_inst("DFF_X1", "ff_out0");
  ff_out0->findITerm("CK")->connect(clk_buf_net);
  ff_out0->findITerm("D")->connect(n_out);
  ff_out0->findITerm("Q")->connect(out0);

  odb::dbInst* ff_out1 = make_inst("DFF_X1", "ff_out1");
  ff_out1->findITerm("CK")->connect(clk_buf_net);
  ff_out1->findITerm("D")->connect(n_b0);
  ff_out1->findITerm("Q")->connect(out1);

  sta_->postReadDef(block);

  // Define 0.5 ns propagated clock.
  Cell* top_cell = db_network_->cell(db_network_->topInstance());
  Port* clk_port = db_network_->findPort(top_cell, "clk");
  Pin* clk_pin = db_network_->findPin(db_network_->topInstance(), clk_port);
  PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  const float period
      = static_cast<float>(sta_->units()->timeUnit()->userToSta(0.5));
  FloatSeq waveform{0.0f, period / 2.0f};
  sta_->makeClock(
      "clk", clk_pins, false, period, waveform, "", sta_->cmdMode());
  Clock* sdc_clk = sta_->cmdMode()->sdc()->findClock("clk");
  sta_->setPropagatedClock(sdc_clk, sta_->cmdMode());

  sta_->ensureGraph();
  sta_->ensureLevelized();

  // Baseline full timing.
  sta_->updateTiming(/*full=*/true);
  sta_->findRequireds();

  // Sanity check: nand0/A1 initially has a finite required time from ff_out0/D.
  const float initial_req
      = vertexRequired("nand0/A1", false, RiseFallBoth::rise(), MinMax::max());
  ASSERT_FALSE(fuzzyInf(initial_req));

  // Edit 1: Downsize buf_b (BUF_X4 -> BUF_X1) so the winning arrival Tag at
  // nand0/ZN changes (setVertexArrivals deletes/recreates paths with +/-INF
  // requireds).
  buf_b->swapMaster(db_->findMaster("BUF_X1"));

  // Edit 2: Disconnect ff_out0/D from n_g0 so nand0/ZN no longer reaches any
  // endpoint (its true new required time is +/-INF).
  ff_out0->findITerm("D")->disconnect();

  // Incremental timing update.
  sta_->updateTiming(/*full=*/false);
  sta_->findRequireds();
  const float inc_nand_a1_max
      = vertexRequired("nand0/A1", false, RiseFallBoth::rise(), MinMax::max());
  const float inc_nand_a1_min
      = vertexRequired("nand0/A1", false, RiseFallBoth::rise(), MinMax::min());
  const float inc_ff_q_min
      = vertexRequired("ff_in0/Q", true, RiseFallBoth::rise(), MinMax::min());

  // Full search oracle (same graph and delays).
  sta_->updateTiming(/*full=*/true);
  sta_->findRequireds();
  const float full_nand_a1_max
      = vertexRequired("nand0/A1", false, RiseFallBoth::rise(), MinMax::max());
  const float full_nand_a1_min
      = vertexRequired("nand0/A1", false, RiseFallBoth::rise(), MinMax::min());
  const float full_ff_q_min
      = vertexRequired("ff_in0/Q", true, RiseFallBoth::rise(), MinMax::min());

  // After severing ff_out0/D, nand0/A1 has no downstream endpoint and must be
  // unconstrained (+/-INF), matching full timing.
  EXPECT_TRUE(fuzzyInf(full_nand_a1_max));
  EXPECT_TRUE(fuzzyInf(full_nand_a1_min));
  EXPECT_TRUE(fuzzyInf(inc_nand_a1_max))
      << "Stale finite required on nand0/A1 (rise/max): incremental="
      << (inc_nand_a1_max * 1e12f) << " ps, full=+INF";
  EXPECT_TRUE(fuzzyInf(inc_nand_a1_min))
      << "Stale finite required on nand0/A1 (rise/min): incremental="
      << (inc_nand_a1_min * 1e12f) << " ps, full=-INF";
  EXPECT_TRUE(fuzzyEqual(inc_ff_q_min, full_ff_q_min))
      << "Stale required propagated to ff_in0/Q (rise/min): incremental="
      << (inc_ff_q_min * 1e12f) << " ps, full=" << (full_ff_q_min * 1e12f)
      << " ps";
}

}  // namespace
}  // namespace sta
