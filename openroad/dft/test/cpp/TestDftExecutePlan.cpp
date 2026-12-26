// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// End-to-end tests of execute_dft_plan: scan replace, architect and stitch a
// design, then check the scan chains written to ODB.

#include <fstream>
#include <iterator>
#include <string>
#include <variant>

#include "DftConfig.hh"
#include "ScanArchitectConfig.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dft/Dft.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "sta/NetworkClass.hh"
#include "sta/SdcClass.hh"
#include "sta/Units.hh"
#include "tst/fixture.h"
#include "tst/loaded_design.h"

namespace dft::test {
namespace {

bool isConnected(const std::variant<odb::dbBTerm*, odb::dbITerm*>& term)
{
  return std::visit([](auto* t) { return t != nullptr; }, term);
}

class TestDftExecutePlan : public tst::Fixture
{
 protected:
  TestDftExecutePlan()
  {
    using namespace std::string_literals;
    readLiberty(kTestRoot + "sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib"s);
    lib_ = loadTechAndLib(
        "sky130", "sky130hd", kTestRoot + "sky130hd/sky130hd.tlef"s);
    updateLib(lib_, kTestRoot + "sky130hd/sky130_fd_sc_hd_merged.lef"s);
    sta_->postReadLef(/*tech=*/nullptr, lib_);
    db_network_ = sta_->getDbNetwork();
  }

  static constexpr const char* kTestRoot = "_main/openroad/dft/test/";

  // Reads the design and defines a clock on its "clock" port
  void readDesign(const std::string& verilog_file, const char* top)
  {
    block_ = tst::readVerilogAndLink(getFilePath(kTestRoot + verilog_file),
                                     top,
                                     /*hierarchy=*/false,
                                     db_.get(),
                                     sta_.get(),
                                     &logger_,
                                     lib_);

    sta::Instance* top_inst = db_network_->topInstance();
    sta::Port* clk_port
        = db_network_->findPort(db_network_->cell(top_inst), "clock");
    ASSERT_NE(clk_port, nullptr);
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->findPin(top_inst, clk_port));

    const float period = sta_->units()->timeUnit()->userToSta(2.0);
    sta::FloatSeq waveform{0.0f, period / 2.0f};
    sta_->makeClock("main_clock",
                    clk_pins,
                    /*add_to_pins=*/false,
                    period,
                    waveform,
                    /*comment=*/"",
                    sta_->cmdMode());
  }

  // Expects every scan cell's scan enable and scan in to be on the logic 0 tie
  // net and to simulate to 0, and returns the number of scan cells.
  int expectScanPinsTiedLow()
  {
    int num_scan_cells = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      odb::dbITerm* scan_enable = db_network_->getScanEnable(inst);
      odb::dbITerm* scan_in = db_network_->getScanIn(inst);
      if (scan_enable == nullptr || scan_in == nullptr) {
        continue;
      }
      ++num_scan_cells;
      for (odb::dbITerm* iterm : {scan_enable, scan_in}) {
        odb::dbNet* net = iterm->getNet();
        EXPECT_NE(net, nullptr) << iterm->getName();
        if (net == nullptr) {
          continue;
        }
        EXPECT_EQ(net->getName(), "dft_scan_tie_lo");
        EXPECT_EQ(
            sta_->simLogicValue(db_network_->dbToSta(iterm), sta_->cmdMode()),
            sta::LogicValue::zero)
            << iterm->getName();
      }
    }
    return num_scan_cells;
  }

  odb::dbLib* lib_{nullptr};
  odb::dbBlock* block_{nullptr};
  sta::dbNetwork* db_network_{nullptr};
};

// 10 flops with -max_length 1 -max_chains 6 have a chain length of 2, so only
// 5 chains can be filled. No empty sixth chain may reach stitching.
TEST_F(TestDftExecutePlan, MaxChainsAboveBalancedCountStitchesNoEmptyChain)
{
  readDesign("max_chain_count_sky130.v", "max_chain_count");

  Dft dft(db_.get(), sta_.get(), /*resizer=*/nullptr, &logger_);
  ScanArchitectConfig* config
      = dft.getMutableDftConfig()->getMutableScanArchitectConfig();
  config->setMaxLength(1);
  config->setMaxChains(6);

  dft.scanReplace();
  dft.executeDftPlan();

  odb::dbSet<odb::dbScanChain> chains = block_->getDft()->getScanChains();
  ASSERT_EQ(chains.size(), 5);
  for (odb::dbScanChain* chain : chains) {
    EXPECT_TRUE(isConnected(chain->getScanIn())) << chain->getName();
    EXPECT_TRUE(isConnected(chain->getScanOut())) << chain->getName();
    EXPECT_TRUE(isConnected(chain->getScanEnable())) << chain->getName();

    int num_insts = 0;
    for (odb::dbScanPartition* partition : chain->getScanPartitions()) {
      for (odb::dbScanList* list : partition->getScanLists()) {
        num_insts += list->getScanInsts().size();
      }
    }
    EXPECT_EQ(num_insts, 2) << chain->getName();
  }
}

// Skeleton test verifying chain enumeration and report output prior to full
// backtracing and chain-verification integration.
TEST_F(TestDftExecutePlan, ScanValidateSkeletonReturnsChainCountAndWritesReport)
{
  readDesign("max_chain_count_sky130.v", "max_chain_count");

  Dft dft(db_.get(), sta_.get(), /*resizer=*/nullptr, &logger_);
  const ScanValidateResult empty_result = dft.scanValidate();
  EXPECT_FALSE(empty_result.passed());
  EXPECT_EQ(empty_result.total_chains, 0);

  ScanArchitectConfig* config
      = dft.getMutableDftConfig()->getMutableScanArchitectConfig();
  config->setMaxLength(1);
  config->setMaxChains(6);

  dft.scanReplace();
  dft.executeDftPlan();

  const std::string report_path
      = std::string(testing::TempDir()) + "/scan_validate.rpt";
  ScanValidateConfig validate_config;
  validate_config.report_path = report_path;
  const ScanValidateResult result = dft.scanValidate(validate_config);
  EXPECT_FALSE(result.passed());
  EXPECT_EQ(result.total_chains, 5);
  EXPECT_EQ(result.verified_chains, 0);
  EXPECT_EQ(result.failed_chains, 5);

  std::ifstream report_stream(report_path);
  ASSERT_TRUE(report_stream.good());
  const std::string report_contents(
      (std::istreambuf_iterator<char>(report_stream)),
      std::istreambuf_iterator<char>());
  EXPECT_NE(report_contents.find("0/5 chain(s) verified (5 failed)."),
            std::string::npos);
  EXPECT_NE(report_contents.find("not yet implemented"), std::string::npos);
}

// scan_replace ties the scan enable and scan in of each new scan cell to logic
// 0 so the design keeps working until stitching, and stitching then moves the
// pins onto the chains and removes the unused tie net.
TEST_F(TestDftExecutePlan, ScanReplaceTiesScanPinsUntilStitched)
{
  readDesign("max_chain_count_sky130.v", "max_chain_count");

  Dft dft(db_.get(), sta_.get(), /*resizer=*/nullptr, &logger_);
  dft.scanReplace();
  EXPECT_EQ(expectScanPinsTiedLow(), 10);
  EXPECT_EQ(block_->findNet("dft_scan_tie_hi"), nullptr);

  dft.executeDftPlan();
  EXPECT_EQ(block_->findNet("dft_scan_tie_lo"), nullptr);
}

}  // namespace
}  // namespace dft::test
