// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <string>

#include "ScanValidateTypes.hh"
#include "StaticPropagator.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "tst/fixture.h"

namespace dft::test {
namespace {

using validate::LogicValue;
using validate::StaticPropagator;

constexpr const char* kTestRoot = "_main/openroad/dft/test/";

class TestStaticPropagator : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    readLiberty(std::string(kTestRoot)
                + "sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib");
    lib_ = loadTechAndLib("sky130",
                          "sky130hd",
                          std::string(kTestRoot) + "sky130hd/sky130hd.tlef");
    updateLib(lib_,
              std::string(kTestRoot) + "sky130hd/sky130_fd_sc_hd_merged.lef");
    sta_->postReadLef(/*tech=*/nullptr, lib_);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib_->getTech());
    block_ = odb::dbBlock::create(chip, "top");
  }

  odb::dbNet* createPortNet(const char* name, odb::dbIoType io)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    bterm->setIoType(io);
    return net;
  }

  odb::dbInst* createCell(const char* master_name, const char* inst_name)
  {
    odb::dbMaster* master = lib_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << master_name;
    return odb::dbInst::create(block_, master, inst_name);
  }

  void setCase(const char* target_name, sta::LogicValue val)
  {
    sta::Pin* pin = sta_->cmdNetwork()->findPin(target_name);
    ASSERT_NE(pin, nullptr) << target_name;
    sta_->setCaseAnalysis(pin, val, sta_->cmdMode());
  }

  void linkBlock() { sta_->postReadDb(db_.get()); }

  odb::dbLib* lib_ = nullptr;
  odb::dbBlock* block_ = nullptr;
};

TEST_F(TestStaticPropagator, PropagatesThroughLibertyGatesTieCellsAndComplexAoi)
{
  odb::dbNet* tm = createPortNet("test_mode", odb::dbIoType::INPUT);
  odb::dbNet* data_x = createPortNet("data_in", odb::dbIoType::INPUT);
  odb::dbNet* scan_d0 = createPortNet("scan_d0", odb::dbIoType::INPUT);
  odb::dbNet* scan_d1 = createPortNet("scan_d1", odb::dbIoType::INPUT);
  odb::dbNet* clk = createPortNet("clk", odb::dbIoType::INPUT);
  odb::dbNet* n_tieh = odb::dbNet::create(block_, "n_tieh");
  odb::dbNet* n_tiel = odb::dbNet::create(block_, "n_tiel");
  odb::dbNet* n_inv = odb::dbNet::create(block_, "n_inv");
  odb::dbNet* n_and = odb::dbNet::create(block_, "n_and");
  odb::dbNet* n_or = odb::dbNet::create(block_, "n_or");
  odb::dbNet* n_aoi = odb::dbNet::create(block_, "n_aoi");
  odb::dbNet* n_mux = odb::dbNet::create(block_, "n_mux");
  odb::dbNet* n_ff_q = odb::dbNet::create(block_, "n_ff_q");

  // Sky130 tie cell: HI=1, LO=0.
  odb::dbInst* u_tie = createCell("sky130_fd_sc_hd__conb_1", "u_tie");
  u_tie->findITerm("HI")->connect(n_tieh);
  u_tie->findITerm("LO")->connect(n_tiel);

  // INV(test_mode=1) -> 0.
  odb::dbInst* u_inv = createCell("sky130_fd_sc_hd__inv_1", "u_inv");
  u_inv->findITerm("A")->connect(tm);
  u_inv->findITerm("Y")->connect(n_inv);

  // AND2(n_inv=0, data_x=X) -> 0 (data_x masked).
  odb::dbInst* u_and = createCell("sky130_fd_sc_hd__and2_1", "u_and");
  u_and->findITerm("A")->connect(n_inv);
  u_and->findITerm("B")->connect(data_x);
  u_and->findITerm("X")->connect(n_and);

  // OR2(n_and=0, n_tieh=1) -> 1.
  odb::dbInst* u_or = createCell("sky130_fd_sc_hd__or2_1", "u_or");
  u_or->findITerm("A")->connect(n_and);
  u_or->findITerm("B")->connect(n_tieh);
  u_or->findITerm("X")->connect(n_or);

  // Complex AOI21: Y = !((A1 & A2) | B1). With A1=1, A2=1, B1=X -> Y=0
  // (B1 is masked by the controlling AND term).
  odb::dbInst* u_aoi = createCell("sky130_fd_sc_hd__a21oi_1", "u_aoi");
  u_aoi->findITerm("A1")->connect(n_tieh);
  u_aoi->findITerm("A2")->connect(n_or);
  u_aoi->findITerm("B1")->connect(data_x);
  u_aoi->findITerm("Y")->connect(n_aoi);

  // MUX2(A0=scan_d0(X), A1=scan_d1(X), S=n_or(1)) -> A1 sensitized, A0 masked.
  odb::dbInst* u_mux = createCell("sky130_fd_sc_hd__mux2_1", "u_mux");
  u_mux->findITerm("A0")->connect(scan_d0);
  u_mux->findITerm("A1")->connect(scan_d1);
  u_mux->findITerm("S")->connect(n_or);
  u_mux->findITerm("X")->connect(n_mux);

  // Sequential cell: D -> Q has no combinational arc and CLK -> Q is non-comb.
  odb::dbInst* u_ff = createCell("sky130_fd_sc_hd__dfxtp_1", "u_ff");
  u_ff->findITerm("D")->connect(data_x);
  u_ff->findITerm("CLK")->connect(clk);
  u_ff->findITerm("Q")->connect(n_ff_q);

  linkBlock();
  setCase("test_mode", sta::LogicValue::one);

  StaticPropagator prop(sta_.get(), &logger_);
  prop.propagate();

  EXPECT_EQ(prop.getDriverValue(u_tie->findITerm("HI")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_tie->findITerm("LO")), LogicValue::Zero);
  EXPECT_EQ(prop.getDriverValue(u_inv->findITerm("Y")), LogicValue::Zero);
  EXPECT_EQ(prop.getDriverValue(u_and->findITerm("X")), LogicValue::Zero);
  EXPECT_EQ(prop.getDriverValue(u_or->findITerm("X")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_aoi->findITerm("Y")), LogicValue::Zero);
  EXPECT_EQ(prop.getDriverValue(u_mux->findITerm("X")), LogicValue::Unknown);
  EXPECT_EQ(prop.getPinValue(u_mux->findITerm("S")), LogicValue::One);

  // OpenSTA SearchPred0 / BDD combinational sensitization checks:
  EXPECT_FALSE(prop.isInputSensitized(
      u_and, u_and->findITerm("X"), u_and->findITerm("B")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_aoi, u_aoi->findITerm("Y"), u_aoi->findITerm("B1")));
  EXPECT_TRUE(prop.isInputSensitized(
      u_mux, u_mux->findITerm("X"), u_mux->findITerm("A1")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_mux, u_mux->findITerm("X"), u_mux->findITerm("A0")));

  // Sequential / non-combinational arcs and mismatched-instance pins are false.
  EXPECT_FALSE(
      prop.isInputSensitized(u_ff, u_ff->findITerm("Q"), u_ff->findITerm("D")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_ff, u_ff->findITerm("Q"), u_ff->findITerm("CLK")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_mux, u_and->findITerm("X"), u_mux->findITerm("A1")));

  // Directly constraining the output pin constant disables sensitization.
  setCase("u_mux/X", sta::LogicValue::zero);
  EXPECT_FALSE(prop.isInputSensitized(
      u_mux, u_mux->findITerm("X"), u_mux->findITerm("A1")));
}

TEST_F(TestStaticPropagator, ReadsSdcCaseAnalysisPrecedenceWithoutMutatingSdc)
{
  odb::dbNet* n_mode_a = createPortNet("mode_a", odb::dbIoType::INPUT);
  odb::dbNet* n_mode_b = createPortNet("mode_b", odb::dbIoType::INPUT);
  odb::dbNet* n_rise = createPortNet("clk_pulse", odb::dbIoType::INPUT);
  odb::dbNet* n_out_a = odb::dbNet::create(block_, "n_out_a");
  odb::dbNet* n_out_b = odb::dbNet::create(block_, "n_out_b");
  odb::dbNet* n_out_r = odb::dbNet::create(block_, "n_out_r");

  odb::dbInst* u_inv_a = createCell("sky130_fd_sc_hd__inv_1", "u_inv_a");
  u_inv_a->findITerm("A")->connect(n_mode_a);
  u_inv_a->findITerm("Y")->connect(n_out_a);

  odb::dbInst* u_inv_b
      = createCell("sky130_fd_sc_hd__inv_1", "sub/inv_inst/SIZEONLY_inv");
  u_inv_b->findITerm("A")->connect(n_mode_b);
  u_inv_b->findITerm("Y")->connect(n_out_b);

  odb::dbInst* u_inv_r = createCell("sky130_fd_sc_hd__inv_1", "u_inv_r");
  u_inv_r->findITerm("A")->connect(n_rise);
  u_inv_r->findITerm("Y")->connect(n_out_r);

  linkBlock();

  sta::Network* cmd_net = sta_->cmdNetwork();
  sta::Pin* pin_mode_a = cmd_net->findPin("mode_a");
  sta::Pin* pin_mode_b = cmd_net->findPin("mode_b");
  sta::Pin* pin_rise = cmd_net->findPin("clk_pulse");
  sta::Pin* pin_inv_out = cmd_net->findPin("sub/inv_inst/SIZEONLY_inv/Y");
  ASSERT_NE(pin_mode_a, nullptr);
  ASSERT_NE(pin_mode_b, nullptr);
  ASSERT_NE(pin_rise, nullptr);
  ASSERT_NE(pin_inv_out, nullptr);

  // User SDC: set_case_analysis overrides set_logic_zero; rise is non-static.
  sta_->setLogicValue(pin_mode_a, sta::LogicValue::zero, sta_->cmdMode());
  sta_->setCaseAnalysis(pin_mode_a, sta::LogicValue::one, sta_->cmdMode());
  sta_->setCaseAnalysis(pin_rise, sta::LogicValue::rise, sta_->cmdMode());
  sta_->setCaseAnalysis(pin_inv_out, sta::LogicValue::one, sta_->cmdMode());

  StaticPropagator prop(sta_.get(), &logger_);
  prop.propagate();

  EXPECT_EQ(prop.getPinValue(u_inv_a->findITerm("A")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_inv_a->findITerm("Y")), LogicValue::Zero);
  EXPECT_EQ(prop.getPinValue(u_inv_b->findITerm("A")), LogicValue::Unknown);
  EXPECT_EQ(prop.getDriverValue(u_inv_b->findITerm("Y")), LogicValue::One);
  EXPECT_EQ(prop.getPinValue(u_inv_r->findITerm("A")), LogicValue::Unknown);

  // StaticPropagator is strictly read-only: caller's SDC state is untouched.
  sta::LogicValue check_val = sta::LogicValue::unknown;
  bool exists = false;
  sta_->cmdSdc()->caseLogicValue(pin_mode_a, check_val, exists);
  EXPECT_TRUE(exists);
  EXPECT_EQ(check_val, sta::LogicValue::one);
  sta_->cmdSdc()->caseLogicValue(pin_mode_b, check_val, exists);
  EXPECT_FALSE(exists);
  sta_->cmdSdc()->caseLogicValue(pin_inv_out, check_val, exists);
  EXPECT_TRUE(exists);
  EXPECT_EQ(check_val, sta::LogicValue::one);
}

TEST_F(TestStaticPropagator, ResolvesLibertyTristateHighZAndRespectsSdcOverride)
{
  // sky130_fd_sc_hd__ebufn_2 has active-low enable TE_B (three_state: TE_B).
  odb::dbNet* te_b_on = createPortNet("te_b_on", odb::dbIoType::INPUT);
  odb::dbNet* te_b_off = createPortNet("te_b_off", odb::dbIoType::INPUT);
  odb::dbNet* te_b_unk = createPortNet("te_b_unk", odb::dbIoType::INPUT);
  odb::dbNet* data_a = createPortNet("data_a", odb::dbIoType::INPUT);
  odb::dbNet* data_x = createPortNet("data_x", odb::dbIoType::INPUT);
  odb::dbNet* bus_on = odb::dbNet::create(block_, "bus_on");
  odb::dbNet* bus_off = odb::dbNet::create(block_, "bus_off");
  odb::dbNet* bus_unk = odb::dbNet::create(block_, "bus_unk");
  odb::dbNet* bus_pass = odb::dbNet::create(block_, "bus_pass");
  odb::dbNet* bus_off_x = odb::dbNet::create(block_, "bus_off_x");
  odb::dbNet* bus_shared = odb::dbNet::create(block_, "bus_shared");
  odb::dbNet* bus_shared_out = odb::dbNet::create(block_, "bus_shared_out");

  odb::dbInst* u_tbuf_on = createCell("sky130_fd_sc_hd__ebufn_2", "u_tbuf_on");
  u_tbuf_on->findITerm("A")->connect(data_a);
  u_tbuf_on->findITerm("TE_B")->connect(te_b_on);
  u_tbuf_on->findITerm("Z")->connect(bus_on);

  odb::dbInst* u_tbuf_pass
      = createCell("sky130_fd_sc_hd__ebufn_2", "u_tbuf_pass");
  u_tbuf_pass->findITerm("A")->connect(data_x);
  u_tbuf_pass->findITerm("TE_B")->connect(te_b_on);
  u_tbuf_pass->findITerm("Z")->connect(bus_pass);

  odb::dbInst* u_tbuf_off
      = createCell("sky130_fd_sc_hd__ebufn_2", "u_tbuf_off");
  u_tbuf_off->findITerm("A")->connect(data_a);
  u_tbuf_off->findITerm("TE_B")->connect(te_b_off);
  u_tbuf_off->findITerm("Z")->connect(bus_off);

  odb::dbInst* u_tbuf_off_x
      = createCell("sky130_fd_sc_hd__ebufn_2", "u_tbuf_off_x");
  u_tbuf_off_x->findITerm("A")->connect(data_x);
  u_tbuf_off_x->findITerm("TE_B")->connect(te_b_off);
  u_tbuf_off_x->findITerm("Z")->connect(bus_off_x);

  odb::dbInst* u_tbuf_unk
      = createCell("sky130_fd_sc_hd__ebufn_2", "u_tbuf_unk");
  u_tbuf_unk->findITerm("A")->connect(data_a);
  u_tbuf_unk->findITerm("TE_B")->connect(te_b_unk);
  u_tbuf_unk->findITerm("Z")->connect(bus_unk);

  // Active-high inverting tristate (einvp_1, three_state: TE').
  odb::dbNet* te_on = createPortNet("te_on", odb::dbIoType::INPUT);
  odb::dbNet* te_off = createPortNet("te_off", odb::dbIoType::INPUT);
  odb::dbNet* te_unk = createPortNet("te_unk", odb::dbIoType::INPUT);
  odb::dbNet* bus_einv_on = odb::dbNet::create(block_, "bus_einv_on");
  odb::dbNet* bus_einv_off = odb::dbNet::create(block_, "bus_einv_off");
  odb::dbNet* bus_einv_unk = odb::dbNet::create(block_, "bus_einv_unk");

  odb::dbInst* u_einv_on = createCell("sky130_fd_sc_hd__einvp_1", "u_einv_on");
  u_einv_on->findITerm("A")->connect(data_a);
  u_einv_on->findITerm("TE")->connect(te_on);
  u_einv_on->findITerm("Z")->connect(bus_einv_on);

  odb::dbInst* u_einv_off
      = createCell("sky130_fd_sc_hd__einvp_1", "u_einv_off");
  u_einv_off->findITerm("A")->connect(data_a);
  u_einv_off->findITerm("TE")->connect(te_off);
  u_einv_off->findITerm("Z")->connect(bus_einv_off);

  odb::dbInst* u_einv_unk
      = createCell("sky130_fd_sc_hd__einvp_1", "u_einv_unk");
  u_einv_unk->findITerm("A")->connect(data_x);
  u_einv_unk->findITerm("TE")->connect(te_unk);
  u_einv_unk->findITerm("Z")->connect(bus_einv_unk);

  // Shared bus: disabled tristate alongside an active constant driver and load.
  odb::dbInst* u_shared_tie
      = createCell("sky130_fd_sc_hd__conb_1", "u_shared_tie");
  u_shared_tie->findITerm("HI")->connect(bus_shared);
  odb::dbInst* u_shared_einv_off
      = createCell("sky130_fd_sc_hd__einvp_1", "u_shared_einv_off");
  u_shared_einv_off->findITerm("A")->connect(data_x);
  u_shared_einv_off->findITerm("TE")->connect(te_off);
  u_shared_einv_off->findITerm("Z")->connect(bus_shared);
  odb::dbInst* u_shared_load
      = createCell("sky130_fd_sc_hd__inv_1", "u_shared_load");
  u_shared_load->findITerm("A")->connect(bus_shared);
  u_shared_load->findITerm("Y")->connect(bus_shared_out);

  linkBlock();
  setCase("te_b_on", sta::LogicValue::zero);
  setCase("te_b_off", sta::LogicValue::one);
  setCase("te_on", sta::LogicValue::one);
  setCase("te_off", sta::LogicValue::zero);
  setCase("data_a", sta::LogicValue::one);

  StaticPropagator prop(sta_.get(), &logger_);
  prop.propagate();

  EXPECT_EQ(prop.getDriverValue(u_tbuf_on->findITerm("Z")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_tbuf_off->findITerm("Z")), LogicValue::HighZ);
  EXPECT_EQ(prop.getDriverValue(u_tbuf_unk->findITerm("Z")),
            LogicValue::Unknown);
  EXPECT_EQ(prop.getTristateEnableValue(u_tbuf_on->findITerm("Z")),
            LogicValue::One);
  EXPECT_EQ(prop.getTristateEnableValue(u_tbuf_off->findITerm("Z")),
            LogicValue::Zero);
  EXPECT_EQ(prop.getTristateEnableValue(u_tbuf_unk->findITerm("Z")),
            LogicValue::Unknown);

  EXPECT_EQ(prop.getDriverValue(u_einv_on->findITerm("Z")), LogicValue::Zero);
  EXPECT_EQ(prop.getDriverValue(u_einv_off->findITerm("Z")), LogicValue::HighZ);
  EXPECT_EQ(prop.getDriverValue(u_einv_unk->findITerm("Z")),
            LogicValue::Unknown);
  EXPECT_EQ(prop.getTristateEnableValue(u_einv_on->findITerm("Z")),
            LogicValue::One);
  EXPECT_EQ(prop.getTristateEnableValue(u_einv_off->findITerm("Z")),
            LogicValue::Zero);
  EXPECT_EQ(prop.getTristateEnableValue(u_einv_unk->findITerm("Z")),
            LogicValue::Unknown);

  // Active tristate data arc A -> Z is sensitized; disabled A -> Z is blocked;
  // non-combinational TE_B / TE -> Z is never sensitized even when Unknown.
  EXPECT_TRUE(prop.isInputSensitized(
      u_tbuf_pass, u_tbuf_pass->findITerm("Z"), u_tbuf_pass->findITerm("A")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_tbuf_off, u_tbuf_off->findITerm("Z"), u_tbuf_off->findITerm("A")));
  EXPECT_FALSE(prop.isInputSensitized(u_tbuf_off_x,
                                      u_tbuf_off_x->findITerm("Z"),
                                      u_tbuf_off_x->findITerm("A")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_tbuf_unk, u_tbuf_unk->findITerm("Z"), u_tbuf_unk->findITerm("TE_B")));
  EXPECT_FALSE(prop.isInputSensitized(
      u_einv_unk, u_einv_unk->findITerm("Z"), u_einv_unk->findITerm("TE")));

  // Explicit SDC override placed directly on a disabled tristate pin wins
  // over HighZ.
  setCase("u_tbuf_off/Z", sta::LogicValue::zero);
  EXPECT_EQ(prop.getDriverValue(u_tbuf_off->findITerm("Z")), LogicValue::Zero);

  // Shared bus: another active driver drives the net's load to One while the
  // disabled tristate driver still reports HighZ. (OpenSTA Sim only propagates
  // driver constants to load pins, including bidirect/inout, not sibling
  // tristate outputs.)
  EXPECT_EQ(prop.getDriverValue(u_shared_tie->findITerm("HI")),
            LogicValue::One);
  EXPECT_EQ(prop.getPinValue(u_shared_load->findITerm("A")), LogicValue::One);
  EXPECT_EQ(prop.getPinValue(u_shared_einv_off->findITerm("Z")),
            LogicValue::Unknown);
  EXPECT_EQ(prop.getDriverValue(u_shared_einv_off->findITerm("Z")),
            LogicValue::HighZ);
}

TEST_F(TestStaticPropagator, HandlesPortlessBlocksSupplyNetsAndNullSta)
{
  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSigType(odb::dbSigType::POWER);
  odb::dbNet* vss = odb::dbNet::create(block_, "VSS");
  vss->setSigType(odb::dbSigType::GROUND);

  odb::dbNet* n_tieh = odb::dbNet::create(block_, "n_tieh");
  odb::dbNet* n_inv_tie = odb::dbNet::create(block_, "n_inv_tie");
  odb::dbNet* n_inv_vdd = odb::dbNet::create(block_, "n_inv_vdd");
  odb::dbNet* n_inv_vss = odb::dbNet::create(block_, "n_inv_vss");

  odb::dbInst* u_tie = createCell("sky130_fd_sc_hd__conb_1", "u_tie");
  u_tie->findITerm("HI")->connect(n_tieh);
  odb::dbInst* u_inv_tie = createCell("sky130_fd_sc_hd__inv_1", "u_inv_tie");
  u_inv_tie->findITerm("A")->connect(n_tieh);
  u_inv_tie->findITerm("Y")->connect(n_inv_tie);

  odb::dbInst* u_inv_vdd = createCell("sky130_fd_sc_hd__inv_1", "u_inv_vdd");
  u_inv_vdd->findITerm("A")->connect(vdd);
  u_inv_vdd->findITerm("Y")->connect(n_inv_vdd);

  odb::dbInst* u_inv_vss = createCell("sky130_fd_sc_hd__inv_1", "u_inv_vss");
  u_inv_vss->findITerm("A")->connect(vss);
  u_inv_vss->findITerm("Y")->connect(n_inv_vss);

  // Unlinked STA and null STA degrade safely without crashing and warn once.
  const int warns_before_unlinked = logger_.getWarningCount();
  StaticPropagator unlinked_prop(sta_.get(), &logger_);
  unlinked_prop.propagate();
  unlinked_prop.propagate();
  EXPECT_EQ(logger_.getWarningCount(), warns_before_unlinked + 1);
  EXPECT_EQ(unlinked_prop.getPinValue(u_inv_vdd->findITerm("A")),
            LogicValue::Unknown);
  EXPECT_TRUE(unlinked_prop.isInputSensitized(
      u_inv_vdd, u_inv_vdd->findITerm("Y"), u_inv_vdd->findITerm("A")));

  StaticPropagator null_prop(/*sta=*/nullptr, &logger_);
  null_prop.propagate();
  EXPECT_EQ(logger_.getWarningCount(), warns_before_unlinked + 2);
  EXPECT_EQ(null_prop.getDriverValue(u_inv_vdd->findITerm("Y")),
            LogicValue::Unknown);
  EXPECT_FALSE(null_prop.isInputSensitized(
      nullptr, u_inv_vdd->findITerm("Y"), u_inv_vdd->findITerm("A")));

  // No logger attached: still degrades silently without dereferencing null.
  StaticPropagator quiet_null_prop(/*sta=*/nullptr, /*logger=*/nullptr);
  quiet_null_prop.propagate();

  // No dbBTerms on block_: propagate() triggers OpenSTA Sim via graph vertex
  // and resolves both tie cells and POWER/GROUND supply nets without warning.
  linkBlock();

  const int warns_before_linked = logger_.getWarningCount();
  StaticPropagator prop(sta_.get(), &logger_);
  prop.propagate();
  EXPECT_EQ(logger_.getWarningCount(), warns_before_linked);

  EXPECT_EQ(prop.getPinValue(u_inv_vdd->findITerm("A")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_inv_vdd->findITerm("Y")), LogicValue::Zero);
  EXPECT_EQ(prop.getPinValue(u_inv_vss->findITerm("A")), LogicValue::Zero);
  EXPECT_EQ(prop.getDriverValue(u_inv_vss->findITerm("Y")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_tie->findITerm("HI")), LogicValue::One);
  EXPECT_EQ(prop.getDriverValue(u_inv_tie->findITerm("Y")), LogicValue::Zero);
}

TEST_F(TestStaticPropagator,
       RespectsOutputPinDisableAndBlackBoxInputConstraints)
{
  // Create a Liberty-less black-box master in OpenDB.
  odb::dbMaster* bb_master = odb::dbMaster::create(lib_, "BB_WRAP");
  bb_master->setWidth(100);
  bb_master->setHeight(100);
  bb_master->setType(odb::dbMasterType::BLOCK);
  odb::dbMTerm::create(
      bb_master, "A", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMTerm::create(
      bb_master, "B", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMTerm::create(
      bb_master, "C", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMTerm::create(
      bb_master, "Z", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
  bb_master->setFrozen();

  odb::dbNet* n_a = createPortNet("bb_a", odb::dbIoType::INPUT);
  odb::dbNet* n_c = createPortNet("bb_c", odb::dbIoType::INPUT);
  odb::dbNet* n_sel = createPortNet("mux_sel", odb::dbIoType::INPUT);
  odb::dbNet* n_vdd = odb::dbNet::create(block_, "VDD");
  n_vdd->setSigType(odb::dbSigType::POWER);
  odb::dbNet* n_bb_z = odb::dbNet::create(block_, "n_bb_z");
  odb::dbNet* n_mux_x = odb::dbNet::create(block_, "n_mux_x");

  odb::dbInst* u_bb = odb::dbInst::create(block_, bb_master, "u_bb");
  u_bb->findITerm("A")->connect(n_a);
  u_bb->findITerm("B")->connect(n_vdd);
  u_bb->findITerm("C")->connect(n_c);
  u_bb->findITerm("Z")->connect(n_bb_z);

  odb::dbInst* u_mux = createCell("sky130_fd_sc_hd__mux2_1", "u_mux_dis");
  u_mux->findITerm("A0")->connect(n_c);
  u_mux->findITerm("A1")->connect(n_a);
  u_mux->findITerm("S")->connect(n_sel);
  u_mux->findITerm("X")->connect(n_mux_x);

  linkBlock();
  setCase("mux_sel", sta::LogicValue::one);

  StaticPropagator prop(sta_.get(), &logger_);
  prop.propagate();

  // 1. Liberty cell: set_disable_timing on output pin blocks sensitization.
  EXPECT_TRUE(prop.isInputSensitized(
      u_mux, u_mux->findITerm("X"), u_mux->findITerm("A1")));
  sta::Pin* mux_x_pin = sta_->cmdNetwork()->findPin("u_mux_dis/X");
  ASSERT_NE(mux_x_pin, nullptr);
  sta_->disable(mux_x_pin, sta_->cmdSdc());
  EXPECT_FALSE(prop.isInputSensitized(
      u_mux, u_mux->findITerm("X"), u_mux->findITerm("A1")));
  sta_->removeDisable(mux_x_pin, sta_->cmdSdc());
  EXPECT_TRUE(prop.isInputSensitized(
      u_mux, u_mux->findITerm("X"), u_mux->findITerm("A1")));

  // 2. Black-box cell: unconstrained input is sensitized, but supply-tied,
  // case-constrained, or disabled inputs and disabled outputs return false.
  EXPECT_TRUE(
      prop.isInputSensitized(u_bb, u_bb->findITerm("Z"), u_bb->findITerm("A")));
  EXPECT_FALSE(
      prop.isInputSensitized(u_bb, u_bb->findITerm("Z"), u_bb->findITerm("B")));
  EXPECT_TRUE(
      prop.isInputSensitized(u_bb, u_bb->findITerm("Z"), u_bb->findITerm("C")));

  sta::Pin* bb_c_pin = sta_->cmdNetwork()->findPin("u_bb/C");
  ASSERT_NE(bb_c_pin, nullptr);
  sta_->disable(bb_c_pin, sta_->cmdSdc());
  EXPECT_FALSE(
      prop.isInputSensitized(u_bb, u_bb->findITerm("Z"), u_bb->findITerm("C")));

  sta::Pin* bb_z_pin = sta_->cmdNetwork()->findPin("u_bb/Z");
  ASSERT_NE(bb_z_pin, nullptr);
  sta_->disable(bb_z_pin, sta_->cmdSdc());
  EXPECT_FALSE(
      prop.isInputSensitized(u_bb, u_bb->findITerm("Z"), u_bb->findITerm("A")));
  sta_->removeDisable(bb_z_pin, sta_->cmdSdc());

  setCase("bb_a", sta::LogicValue::zero);
  EXPECT_FALSE(
      prop.isInputSensitized(u_bb, u_bb->findITerm("Z"), u_bb->findITerm("A")));
}

class TestStaticPropagatorLefOnly : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    lib_ = loadTechAndLib("sky130",
                          "sky130hd",
                          std::string(kTestRoot) + "sky130hd/sky130hd.tlef");
    updateLib(lib_,
              std::string(kTestRoot) + "sky130hd/sky130_fd_sc_hd_merged.lef");
    sta_->postReadLef(/*tech=*/nullptr, lib_);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib_->getTech());
    block_ = odb::dbBlock::create(chip, "top_lef_only");
  }

  odb::dbLib* lib_ = nullptr;
  odb::dbBlock* block_ = nullptr;
};

TEST_F(TestStaticPropagatorLefOnly, DegradesSafelyWithoutLibertyLibraries)
{
  odb::dbMaster* inv_master = lib_->findMaster("sky130_fd_sc_hd__inv_1");
  ASSERT_NE(inv_master, nullptr);
  odb::dbNet* n_in = odb::dbNet::create(block_, "n_in");
  odb::dbNet* n_out = odb::dbNet::create(block_, "n_out");
  odb::dbInst* u_inv = odb::dbInst::create(block_, inv_master, "u_inv");
  u_inv->findITerm("A")->connect(n_in);
  u_inv->findITerm("Y")->connect(n_out);

  // Link OpenDB block into STA without loading any Liberty files.
  sta_->postReadDb(db_.get());

  const int warns_before = logger_.getWarningCount();
  StaticPropagator prop(sta_.get(), &logger_);
  EXPECT_NO_THROW(prop.propagate());
  EXPECT_EQ(logger_.getWarningCount(), warns_before + 1);
  EXPECT_EQ(prop.getPinValue(u_inv->findITerm("A")), LogicValue::Unknown);
  EXPECT_EQ(prop.getDriverValue(u_inv->findITerm("Y")), LogicValue::Unknown);
  EXPECT_EQ(prop.getTristateEnableValue(u_inv->findITerm("Y")),
            LogicValue::Unknown);
  EXPECT_TRUE(prop.isInputSensitized(
      u_inv, u_inv->findITerm("Y"), u_inv->findITerm("A")));
}

}  // namespace
}  // namespace dft::test
