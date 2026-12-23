// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Antenna checks on real LEF/DEF designs: ant_check.lef/def (hand-tuned
// sky130 rules), merged_spacing.lef with sw130_random.def (sky130 rules as
// released), and small nets built on ant_check.lef. Each test asserts every
// ratio on its nets, read from the DesignCheck.

#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "AntennaReport.hh"
#include "AntennaTestUtil.h"
#include "ant/AntennaChecker.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/db_fixture.h"
#include "tst/physical_builder.h"

namespace ant::test {
namespace {

// Expected ratios, to the two decimals the report prints.
std::vector<ExpectedPin> antCheckPins()
{
  return {
      {
          .pin = "output50/A",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 1.25, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 1.25, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 1.07, .required = 5.0, .violated = false},
                  .csr = Ratio{.actual = 1.07, .required = 0.0, .violated = false},
              },
              {
                  .layer = "mcon",
                  .par = Ratio{.actual = 0.14, .required = 3.0, .violated = false},
                  .car = Ratio{.actual = 0.14, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met1",
                  .par = Ratio{.actual = 55.12, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 56.36, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 275.2, .required = 10.0, .violated = true},
                  .csr = Ratio{.actual = 276.28, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via",
                  .par = Ratio{.actual = 0.11, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.25, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met2",
                  .par = Ratio{.actual = 42.07, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 98.43, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 209.46, .required = 10.0, .violated = true},
                  .csr = Ratio{.actual = 485.74, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via2",
                  .par = Ratio{.actual = 0.09, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.34, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met3",
                  .par = Ratio{.actual = 11.7, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 110.13, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 43.22, .required = 15.15, .violated = true},
                  .csr = Ratio{.actual = 528.96, .required = 0.0, .violated = false},
              },
          },
      },
      {
          .pin = "_264_/B2",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 0.9, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 0.9, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 0.81, .required = 5.0, .violated = false},
                  .csr = Ratio{.actual = 0.81, .required = 0.0, .violated = false},
              },
              {
                  .layer = "mcon",
                  .par = Ratio{.actual = 0.12, .required = 3.0, .violated = false},
                  .car = Ratio{.actual = 0.12, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met1",
                  .par = Ratio{.actual = 0.45, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 1.35, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 2.21, .required = 10.0, .violated = false},
                  .csr = Ratio{.actual = 3.02, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via",
                  .par = Ratio{.actual = 0.09, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.21, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met2",
                  .par = Ratio{.actual = 42.07, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 43.41, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 209.46, .required = 10.0, .violated = true},
                  .csr = Ratio{.actual = 212.48, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via2",
                  .par = Ratio{.actual = 0.09, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.3, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met3",
                  .par = Ratio{.actual = 11.7, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 55.11, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 43.22, .required = 15.15, .violated = true},
                  .csr = Ratio{.actual = 255.7, .required = 0.0, .violated = false},
              },
          },
      },
  };
}

std::vector<ExpectedPin> api1Pins()
{
  return {
      {
          .pin = "output50/A",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 1.25, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 1.25, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 1.07, .required = 75.0, .violated = false},
                  .csr = Ratio{.actual = 1.07, .required = 0.0, .violated = false},
              },
              {
                  .layer = "mcon",
                  .par = Ratio{.actual = 0.14, .required = 3.0, .violated = false},
                  .car = Ratio{.actual = 0.14, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met1",
                  .par = Ratio{.actual = 55.56, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 56.81, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 277.26, .required = 400.0, .violated = false},
                  .csr = Ratio{.actual = 278.33, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via",
                  .par = Ratio{.actual = 0.11, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.25, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met2",
                  .par = Ratio{.actual = 84.8, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 141.61, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 421.83, .required = 400.0, .violated = true},
                  .csr = Ratio{.actual = 700.16, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via2",
                  .par = Ratio{.actual = 0.38, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.63, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met3",
                  .par = Ratio{.actual = 40.49, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 182.09, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 218.01, .required = 2878.88, .violated = false},
                  .csr = Ratio{.actual = 918.17, .required = 0.0, .violated = false},
              },
          },
      },
      {
          .pin = "_264_/B2",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 0.9, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 0.9, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 0.81, .required = 75.0, .violated = false},
                  .csr = Ratio{.actual = 0.81, .required = 0.0, .violated = false},
              },
              {
                  .layer = "mcon",
                  .par = Ratio{.actual = 0.12, .required = 3.0, .violated = false},
                  .car = Ratio{.actual = 0.12, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met1",
                  .par = Ratio{.actual = 0.45, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 1.35, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 2.21, .required = 400.0, .violated = false},
                  .csr = Ratio{.actual = 3.02, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via",
                  .par = Ratio{.actual = 0.09, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.21, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met2",
                  .par = Ratio{.actual = 14.43, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 15.77, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 70.95, .required = 400.0, .violated = false},
                  .csr = Ratio{.actual = 73.97, .required = 0.0, .violated = false},
              },
              {
                  .layer = "via2",
                  .par = Ratio{.actual = 0.16, .required = 6.0, .violated = false},
                  .car = Ratio{.actual = 0.37, .required = 0.0, .violated = false},
                  .psr = std::nullopt,
                  .csr = std::nullopt,
              },
              {
                  .layer = "met3",
                  .par = Ratio{.actual = 40.49, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 56.26, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 218.01, .required = 2878.88, .violated = false},
                  .csr = Ratio{.actual = 291.98, .required = 0.0, .violated = false},
              },
          },
      },
  };
}

std::vector<ExpectedPin> disjointStubsPins()
{
  return {
      {
          .pin = "u1/A",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 18.17, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 18.17, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 20.91, .required = 5.0, .violated = true},
                  .csr = Ratio{.actual = 20.91, .required = 0.0, .violated = false},
              },
          },
      },
      {
          .pin = "u2/A",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 18.17, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 18.17, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 20.91, .required = 5.0, .violated = true},
                  .csr = Ratio{.actual = 20.91, .required = 0.0, .violated = false},
              },
          },
      },
  };
}

std::vector<ExpectedPin> outputPinBridgePins()
{
  return {
      {
          .pin = "u2/A",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 35.66, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 35.66, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 27.49, .required = 10.24, .violated = true},
                  .csr = Ratio{.actual = 27.49, .required = 0.0, .violated = false},
              },
          },
      },
      {
          .pin = "u3/A",
          .layers = {
              {
                  .layer = "li1",
                  .par = Ratio{.actual = 35.66, .required = 0.0, .violated = false},
                  .car = Ratio{.actual = 35.66, .required = 0.0, .violated = false},
                  .psr = Ratio{.actual = 27.49, .required = 10.24, .violated = true},
                  .csr = Ratio{.actual = 27.49, .required = 0.0, .violated = false},
              },
          },
      },
  };
}

constexpr const char* kTestDir = "_main/openroad/ant/test/";

std::string testFile(const char* name)
{
  return std::string(kTestDir) + name;
}

class AntennaDesignTest : public tst::DbFixture
{
 protected:
  void load(const char* lef, const char* def)
  {
    ASSERT_NE(loadTechAndLibLef("tech", "lib", testFile(lef)), nullptr);
    block_ = readDef(testFile(def));
    ASSERT_NE(block_, nullptr);
  }

  odb::dbNet* net(const char* name) const { return block_->findNet(name); }

  odb::dbBlock* block_{nullptr};
  AntennaChecker checker_{getDb(), getLogger()};
};

// ant_check.lef: hand-tuned rules where only side area ratios can violate.
TEST_F(AntennaDesignTest, AntCheck)
{
  load("ant_check.lef", "ant_check.def");

  const DesignCheck design = checker_.check();
  EXPECT_EQ(design.violatingNets(), 1);
  expectNetCheck(netCheck(design, "net50"), antCheckPins());
}

// The report file holds the violating nets' detail.
TEST_F(AntennaDesignTest, AntReport)
{
  load("ant_check.lef", "ant_check.def");
  const std::string report_file = ::testing::TempDir() + "ant_report.rpt";
  checker_.setReportFileName(report_file.c_str());
  EXPECT_EQ(checker_.checkAntennas(), 1);

  std::ifstream file(report_file);
  const std::string report((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
  EXPECT_EQ(report, formatNetCheck(checker_.checkNet(net("net50"))));
}

// sky130 rules as released, where only one of two gates violates.
TEST_F(AntennaDesignTest, Api1)
{
  load("merged_spacing.lef", "sw130_random.def");

  const DesignCheck design = checker_.check();
  EXPECT_EQ(design.violatingNets(), 1);
  expectNetCheck(netCheck(design, "net50"), api1Pins());
  EXPECT_FALSE(netCheck(design, "net51").violated);
}

// The report holds the violating nets, and a single net can be checked on
// its own.
TEST_F(AntennaDesignTest, Drt1)
{
  load("merged_spacing.lef", "sw130_random.def");

  // The report lists the violating net unless asked for every net.
  const DesignCheck design = checker_.check();
  const std::string violating = formatReport(design, false);
  EXPECT_NE(violating.find("Net: net50"), std::string::npos);
  EXPECT_EQ(violating.find("Net: net51"), std::string::npos);
  EXPECT_NE(formatReport(design, true).find("Net: net51"), std::string::npos);

  // One net can be checked on its own.
  const DesignCheck net50 = checker_.check(net("net50"));
  ASSERT_EQ(net50.nets.size(), 1);
  EXPECT_EQ(net50.violatingNets(), 1);
  expectNetCheck(net50.nets[0], api1Pins());
}

// These designs place sky130 buf_1 cells from ant_check.lef and route net n1
// on li1.
class AntennaStubTest : public AntennaDesignTest
{
 protected:
  void SetUp() override
  {
    lib_ = loadTechAndLibLef("tech", "lib", testFile("ant_check.lef"));
    ASSERT_NE(lib_, nullptr);
    block_ = tst::makeBlock(getDb(), lib_->getTech(), {0, 0, 250000, 100000});
    buf_ = lib_->findMaster("sky130_fd_sc_ms__buf_1");
    li1_ = lib_->getTech()->findLayer("li1");
  }

  void place(const char* name, int x, const char* term)
  {
    makeInst(block_,
             buf_,
             name,
             {
                 .location = {x, 10000},
                 .status = odb::dbPlacementStatus::PLACED,
                 .iterms = {{.net_name = "n1", .term_name = term}},
             });
  }

  odb::dbLib* lib_{nullptr};
  odb::dbMaster* buf_{nullptr};
  odb::dbTechLayer* li1_{nullptr};
};

// Two li1 stubs joined only through input pin u1/A form one piece of metal,
// whichever order the stubs are built in.
TEST_F(AntennaStubTest, DisjointStubs)
{
  place("u1", 10000, "A");
  place("u2", 50000, "A");
  tst::RoutePath(net("n1"))
      .on(li1_, {8000, 11615})
      .to({10200, 11615})
      .on(li1_, {10800, 11615})
      .to({50200, 11615});

  const DesignCheck design = checker_.check();
  EXPECT_EQ(design.violatingNets(), 1);
  expectNetCheck(netCheck(design, "n1"), disjointStubsPins());
}

TEST_F(AntennaStubTest, DisjointStubsReversed)
{
  place("u1", 10000, "A");
  place("u2", 50000, "A");
  tst::RoutePath(net("n1"))
      .on(li1_, {10800, 11615})
      .to({50200, 11615})
      .on(li1_, {8000, 11615})
      .to({10200, 11615});

  expectNetCheck(checker_.checkNet(net("n1")), disjointStubsPins());
}

// Stubs joined only by the driver's output pin u1/X are one node, so both gates
// see the whole area and the driver's diffusion (the 10.24 required ratio).
TEST_F(AntennaStubTest, OutputPinBridge)
{
  place("u1", 10000, "X");
  place("u2", 2000, "A");
  place("u3", 200000, "A");
  tst::RoutePath(net("n1"))
      .on(li1_, {2500, 11615})
      .to({11700, 11615})
      .on(li1_, {11790, 11615})
      .to({200500, 11615});

  const DesignCheck design = checker_.check();
  EXPECT_EQ(design.violatingNets(), 1);
  expectNetCheck(netCheck(design, "n1"), outputPinBridgePins());
}

}  // namespace
}  // namespace ant::test
