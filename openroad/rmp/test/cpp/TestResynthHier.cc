// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2027-2027, The OpenROAD Authors

// The netlist that the resynth commands leave behind in a design with
// hierarchy.

#include "HierFixture.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "rmp/Restructure.h"

// ABC, which rmp links, defines a main() that gtest_main would lose to.
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace rmp {
namespace {

class ResynthHier : public HierFixture
{
 protected:
  // Two instances of a chain of five gates, and two gates in the top module
  // after them.
  void readChains()
  {
    readDesign("resynth_hier.v", "resynth_hier");
    allowTieCells();
  }

  // ABC needs the tie cells, which are not used by default.
  void allowTieCells()
  {
    for (const char* tie_cell : {"LOGIC0_X1", "LOGIC1_X1"}) {
      resizer_.setDontUse(db_network_->findLibertyCell(tie_cell), false);
    }
  }

  // The modules and their ports are as they were read, and each output of
  // a chain has one driver in the chain.
  void expectChainsKept()
  {
    EXPECT_NO_THROW(db_network_->checkAxioms());
    expectInstancesNamedByModule();
    for (const char* chain : {"u1", "u2"}) {
      const odb::dbModule* module = block_->findModInst(chain)->getMaster();
      EXPECT_EQ(module->getModBTerms().size(), 7) << chain;
      EXPECT_FALSE(module->getInsts().empty()) << chain;
      EXPECT_EQ(portDrivers(module, "y").size(), 1) << chain;
    }
  }
};

// The gates of each module are replaced by gates of that module.
TEST_F(ResynthHier, ResynthReplacesTheGatesOfEachModuleInThatModule)
{
  readChains();
  restructure_.resynth(sta_->cmdScene());

  expectChainsKept();
  for (const char* chain : {"u1", "u2"}) {
    const odb::dbModule* module = block_->findModInst(chain)->getMaster();
    for (const char* gate : {"g1", "g2", "g3", "g4", "g5"}) {
      EXPECT_EQ(module->findDbInst(gate), nullptr) << chain << "/" << gate;
    }
  }
  EXPECT_EQ(block_->findInst("t1_g"), nullptr);
  EXPECT_EQ(block_->findInst("d_g"), nullptr);
}

// Annealing replaces the cuts of the modules many times over, and undoes
// the replacements that it does not keep.
TEST_F(ResynthHier, ResynthAnnealingKeepsEachModuleConsistent)
{
  readChains();
  restructure_.setAnnealingSeed(1);
  restructure_.setAnnealingIters(20);
  restructure_.resynthAnnealing(sta_->cmdScene());

  expectChainsKept();
}

TEST_F(ResynthHier, ResynthGeneticKeepsEachModuleConsistent)
{
  readChains();
  restructure_.setGeneticSeed(1);
  restructure_.setGeneticIters(3);
  restructure_.setGeneticPopulationSize(4);
  restructure_.resynthGenetic(sta_->cmdScene());

  expectChainsKept();
}

// Module mid holds a flop and an instance of module leaf.  The gates on
// both sides of the flop and the gates of leaf are replaced where they are.
TEST_F(ResynthHier, ResynthReplacesTheGatesOfNestedModules)
{
  readDesign("resynth_hier_nested.v", "resynth_hier_nested");
  allowTieCells();
  restructure_.resynth(sta_->cmdScene());

  EXPECT_NO_THROW(db_network_->checkAxioms());
  expectInstancesNamedByModule();

  const odb::dbModule* mid = block_->findModInst("u1")->getMaster();
  const odb::dbModule* leaf = block_->findModInst("u1/u2")->getMaster();
  EXPECT_EQ(mid->getModBTerms().size(), 6);
  EXPECT_EQ(leaf->getModBTerms().size(), 5);
  EXPECT_EQ(portDrivers(mid, "y").size(), 1);
  EXPECT_EQ(portDrivers(leaf, "y").size(), 1);
  for (const char* gate : {"u1/u2/g1", "u1/u2/g4", "u1/g5", "u1/g6", "u1/g9"}) {
    EXPECT_EQ(block_->findInst(gate), nullptr) << gate;
  }
  EXPECT_NE(block_->findInst("u1/r"), nullptr);
  for (const char* flop_pin : {"u1/r/D", "r_out/D"}) {
    const odb::dbNet* net = block_->findITerm(flop_pin)->getNet();
    ASSERT_NE(net, nullptr) << flop_pin;
    EXPECT_NE(net->getFirstOutput(), nullptr) << flop_pin;
  }
}

}  // namespace
}  // namespace rmp
