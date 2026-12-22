// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// repair_timing -setup -phases GLOBAL_SIZING on placed designs, with the
// set_global_sizing_config options.

#include <map>
#include <stdexcept>
#include <string>

#include "RszDesignFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "utl/Logger.h"

namespace rsz {
namespace {

class GlobalSizingFlowTest : public RszDesignFixture
{
 protected:
  // Key: Instance name. Value: Master name.
  using CellUsage = std::map<std::string, std::string>;

  void loadGcd(const double period)
  {
    loadNangate45();
    readDefDesign("gcd_nangate45_placed.def");
    makeClock("clk", period);
    estimatePlacement();
  }

  // Two registers around gates that drive 1 pF loads.
  void loadRegisters()
  {
    loadNangate45();
    readDefDesign("repair_setup_dont_touch_sizeup.def");
    makeClock("clk", 0.35);
    setOutputLoads(1.0);
    estimatePlacement();
  }

  CellUsage cellUsage(const std::string& text = "") const
  {
    CellUsage usage;
    for (odb::dbInst* inst : block_->getInsts()) {
      const std::string master = inst->getMaster()->getName();
      if (master.find(text) != std::string::npos) {
        usage[inst->getName()] = master;
      }
    }
    return usage;
  }
};

TEST_F(GlobalSizingFlowTest, ImprovesTimingBySizingOnly)
{
  loadGcd(0.3);
  logger_.setDebugLevel(utl::RSZ, "global_sizing", 2);
  const float tns_before = tns();
  ASSERT_LT(tns_before, 0.0);
  const int insts_before = instCount();
  const LogicSignature before = logicSignature();
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(GlobalSizingFlowTest, RecoversPowerOnceTimingIsMet)
{
  loadGcd(1.0);
  ASSERT_GT(wns(), 0.0);
  odb::dbIntProperty::create(block_, "gs_max_iterations", 40);
  const double area_before = resizer_.computeDesignArea();
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_LT(resizer_.computeDesignArea(), area_before);
  EXPECT_GE(wns(), 0.0);
}

TEST_F(GlobalSizingFlowTest, PowerObjectiveChangesTheResult)
{
  loadGcd(0.3);
  odb::dbStringProperty* objective
      = odb::dbStringProperty::create(block_, "gs_power_objective", "leakage");
  odb::dbDatabase::beginEco(block_);
  repairSetup({.phases = "GLOBAL_SIZING"});
  const CellUsage leakage_cells = cellUsage();
  odb::dbDatabase::undoEco(block_);
  objective->setValue("total");
  estimatePlacement();
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_NE(cellUsage(), leakage_cells);
}

TEST_F(GlobalSizingFlowTest, RegistersAreSizedOnRequest)
{
  loadRegisters();
  const CellUsage registers = cellUsage("DFF");
  ASSERT_FALSE(registers.empty());
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_EQ(cellUsage("DFF"), registers);

  odb::dbBoolProperty::create(block_, "gs_size_registers", true);
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_NE(cellUsage("DFF"), registers);
}

TEST_F(GlobalSizingFlowTest, DontTouchInstancesKeepTheirCells)
{
  loadRegisters();
  repairSetup({.phases = "GLOBAL_SIZING", .setup_margin = 0.0});
  const CellUsage sized = cellUsage();
  for (odb::dbInst* inst : block_->getInsts()) {
    resizer_.setDontTouch(network_->dbToSta(inst), true);
  }
  odb::dbBoolProperty::create(block_, "gs_size_registers", true);
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_EQ(cellUsage(), sized);
}

TEST_F(GlobalSizingFlowTest, InvalidIterationCountIsAnError)
{
  loadGcd(0.3);
  odb::dbIntProperty::create(block_, "gs_max_iterations", 0);
  EXPECT_THROW(repairSetup({.phases = "GLOBAL_SIZING"}), std::runtime_error);
}

}  // namespace
}  // namespace rsz
