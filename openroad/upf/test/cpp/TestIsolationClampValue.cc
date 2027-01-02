// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2027-2027, The OpenROAD Authors

// The isolation cell that eval_upf picks for the clamp value of a strategy.

#include <string>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "openroad/upf/upf.h"
#include "tst/db_fixture.h"
#include "tst/logger_checks.h"
#include "tst/sky130_fixture.h"

namespace upf {
namespace {

// Each cell clamps its output to the value in its name while SLEEP_B is low.
const char* const kClampZeroCell = "sky130_fd_sc_hd__lpflow_inputiso0n_1";
const char* const kClampOneCell = "sky130_fd_sc_hd__lpflow_inputiso1n_1";
const char* const kBuffer = "sky130_fd_sc_hd__buf_1";

const char* const kCellLibrary
    = "_main/openroad/upf/test/data/sky130hd/"
      "sky130_fd_sc_hd__tt_025C_1v80.lib";
// The two isolation cells and no inverter.
const char* const kIsolationCellsOnly
    = "_main/openroad/upf/test/data/isolation/isolation_cells.lib";

// A buffer in domain PD_P drives a buffer in the top domain.  Isolation
// strategy iso_p isolates the outputs of PD_P.  Each test reads its Liberty
// library.
class IsolationClampValue : public tst::Sky130Fixture
{
 protected:
  void SetUp() override
  {
    odb::dbModule* top = block_->getTopModule();
    odb::dbModule* child = odb::dbModule::create(block_, "child");
    odb::dbModInst::create(top, child, "p");

    odb::dbMaster* buffer = db_->findMaster(kBuffer);
    tst::InstOptions driver_options;
    driver_options.parent_module = child;
    driver_options.iterms = {{.net_name = "p_out", .term_name = "X"}};
    makeInst(block_, buffer, "p/driver", driver_options);

    tst::InstOptions load_options;
    load_options.parent_module = top;
    load_options.iterms = {{.net_name = "p_out", .term_name = "A"}};
    load_ = makeInst(block_, buffer, "load", load_options);

    EXPECT_TRUE(create_power_domain(getLogger(), block_, "PD_TOP"));
    EXPECT_TRUE(update_power_domain(getLogger(), block_, "PD_TOP", "."));
    EXPECT_TRUE(create_power_domain(getLogger(), block_, "PD_P"));
    EXPECT_TRUE(update_power_domain(getLogger(), block_, "PD_P", "p"));
    EXPECT_TRUE(create_logic_port(getLogger(), block_, "p_iso_control", "in"));
  }

  // An empty clamp_value is a strategy with no -clamp_value.
  void makeIsolation(const std::string& clamp_value,
                     const std::string& sense = "low")
  {
    EXPECT_TRUE(set_isolation(getLogger(),
                              block_,
                              "iso_p",
                              "PD_P",
                              /*update=*/false,
                              "outputs",
                              clamp_value,
                              "p_iso_control",
                              sense,
                              "parent"));
  }

  void useCell(const char* cell)
  {
    EXPECT_TRUE(use_interface_cell(getLogger(), block_, "PD_P", "iso_p", cell));
  }

  bool evalUpf()
  {
    return eval_upf(getSta()->getDbNetwork(), getLogger(), block_);
  }

  // The master of the instance that drives the load, or "" with no driver.
  std::string loadDriverMaster()
  {
    odb::dbNet* net = load_->findITerm("A")->getNet();
    for (odb::dbITerm* iterm : net->getITerms()) {
      if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
        return iterm->getInst()->getMaster()->getName();
      }
    }
    return "";
  }

  odb::dbInst* load_;
};

TEST_F(IsolationClampValue, PicksTheCellThatClampsToTheValue)
{
  readLiberty(kCellLibrary);
  makeIsolation("1");
  useCell(kClampZeroCell);
  useCell(kClampOneCell);

  EXPECT_TRUE(evalUpf());
  EXPECT_EQ(loadDriverMaster(), kClampOneCell);
}

TEST_F(IsolationClampValue, PicksTheClampZeroCellWithNoClampValue)
{
  readLiberty(kCellLibrary);
  makeIsolation("");
  useCell(kClampOneCell);
  useCell(kClampZeroCell);

  EXPECT_TRUE(evalUpf());
  EXPECT_EQ(loadDriverMaster(), kClampZeroCell);
}

TEST_F(IsolationClampValue, NoCellForTheClampValueIsAnError)
{
  readLiberty(kCellLibrary);
  makeIsolation("1");
  useCell(kClampZeroCell);

  EXPECT_LOGGER_ERROR(evalUpf(), "UPF-0079");
}

TEST_F(IsolationClampValue, NoClampZeroCellWithNoClampValueIsAnError)
{
  readLiberty(kCellLibrary);
  makeIsolation("");
  useCell(kClampOneCell);

  EXPECT_LOGGER_ERROR(evalUpf(), "UPF-0079");
}

// The isolation signal is active high and the enable pin of each cell is
// active low, so each cell needs an inverter.
TEST_F(IsolationClampValue, CellForTheClampValueThatNeedsAnInverterIsNoError)
{
  readLiberty(kIsolationCellsOnly);
  makeIsolation("1", "high");
  useCell(kClampZeroCell);
  useCell(kClampOneCell);

  EXPECT_TRUE(evalUpf());
  EXPECT_EQ(loadDriverMaster(), kBuffer);
}

}  // namespace
}  // namespace upf
