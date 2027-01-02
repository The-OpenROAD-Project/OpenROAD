// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2027-2027, The OpenROAD Authors

// The netlist that restructure leaves behind in a design with hierarchy.

#include <cstddef>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "HierFixture.h"
#include "cut/blif.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "rmp/Restructure.h"
#include "sta/Liberty.hh"
#include "tst/logger_checks.h"

// ABC, which rmp links, defines a main() that gtest_main would lose to.
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace rmp {
namespace {

class RestructureHier : public HierFixture
{
 protected:
  // restructure -target area, with the tie cells of the library.
  void restructureForArea()
  {
    restructure_.setMode("area");
    restructure_.setTieLoPort(
        db_network_->findLibertyCell("LOGIC0_X1")->findLibertyPort("Z"));
    restructure_.setTieHiPort(
        db_network_->findLibertyCell("LOGIC1_X1")->findLibertyPort("Z"));

    std::string liberty = getFilePath("_main/test/Nangate45/Nangate45_typ.lib");
    std::string work_dir = testing::TempDir();
    std::string abc_log = work_dir + "/abc.log";
    restructure_.run(liberty.data(),
                     /*slack_threshold=*/0,
                     /*max_depth=*/16,
                     work_dir.data(),
                     abc_log.data());
  }
};

// Two instances of a chain of five gates, and two gates in the top module
// after them.  The gates of each module are replaced by gates of that
// module, and no module port changes.  Output t of a chain is a net inside
// the chain that nothing outside reads, and it keeps its driver.
TEST_F(RestructureHier, ReplacesTheGatesOfEachModuleInThatModule)
{
  readDesign("restructure_hier.v", "restructure_hier");
  restructureForArea();

  EXPECT_NO_THROW(db_network_->checkAxioms());
  expectInstancesNamedByModule();

  for (const char* chain : {"u1", "u2"}) {
    odb::dbModule* module = block_->findModInst(chain)->getMaster();
    EXPECT_EQ(module->getModBTerms().size(), 8) << chain;
    EXPECT_EQ(portDrivers(module, "t").size(), 1) << chain;
    // The chain is fewer gates, and none of them is one that it came with.
    EXPECT_GT(module->getInsts().size(), 0) << chain;
    EXPECT_LT(module->getInsts().size(), 5) << chain;
    for (const char* gate : {"g1", "g2", "g3", "g4", "g5"}) {
      EXPECT_EQ(module->findDbInst(gate), nullptr) << chain << "/" << gate;
    }
  }
}

// A gate with a constant output is replaced by a tie cell in its module.
// Output y is wired back to input fb outside the module, so its net has two
// hierarchical nets there, and the tie cell drives the one of the gate.
// Nothing reads output z, whose net has no other pin than its driver.
TEST_F(RestructureHier, ReplacesAConstantGateByATieCellInItsModule)
{
  readDesign("restructure_hier_const.v", "restructure_hier_const");
  restructureForArea();

  EXPECT_NO_THROW(db_network_->checkAxioms());
  expectInstancesNamedByModule();

  EXPECT_EQ(block_->findInst("u1/g"), nullptr);
  EXPECT_EQ(block_->findInst("u1/g2"), nullptr);
  const odb::dbModule* module = block_->findModInst("u1")->getMaster();
  odb::dbNet* net = block_->findInst("r1")->findITerm("D")->getNet();
  ASSERT_NE(net, nullptr);
  for (const char* port : {"y", "z"}) {
    const std::vector<odb::dbITerm*> drivers = portDrivers(module, port);
    ASSERT_EQ(drivers.size(), 1) << port;
    const odb::dbInst* tie_cell = drivers[0]->getInst();
    EXPECT_EQ(tie_cell->getMaster()->getName(), "LOGIC0_X1") << port;
    EXPECT_EQ(tie_cell->getModule(), module) << port;
    EXPECT_NE(drivers[0]->getNet(), nullptr) << port;
  }
  EXPECT_EQ(portDrivers(module, "y")[0]->getNet(), net);
}

// Output y of the module is wired back to its input fb outside the module,
// so the net has two hierarchical nets in the module.  The gate that drives
// the net anew is on the one of the output.
TEST_F(RestructureHier, ANewDriverTakesTheHierarchicalNetOfTheOldOne)
{
  readDesign("restructure_hier_loop.v", "restructure_hier_loop");
  restructureForArea();

  EXPECT_NO_THROW(db_network_->checkAxioms());
  expectInstancesNamedByModule();

  const odb::dbModule* module = block_->findModInst("u1")->getMaster();
  EXPECT_EQ(module->findDbInst("g3"), nullptr);
  EXPECT_LT(module->getInsts().size(), 4);
  EXPECT_EQ(portDrivers(module, "y").size(), 1);
  EXPECT_EQ(portDrivers(module, "z").size(), 1);
  EXPECT_TRUE(portDrivers(module, "fb").empty());
}

// A net inside a blif that has the name of a net of another module is a new
// net of the module of the replaced gates.
TEST_F(RestructureHier, ANetInsideABlifIsNotANetOfAnotherModule)
{
  readDesign("restructure_hier.v", "restructure_hier");

  cut::Blif blif(&logger_, sta_.get(), "LOGIC0_X1", "Z", "LOGIC1_X1", "Z", 1);
  const odb::dbModule* chain = block_->findModInst("u1")->getMaster();
  for (odb::dbInst* inst : chain->getInsts()) {
    blif.addReplaceableInstance(inst);
  }
  const std::string blif_file = testing::TempDir() + "/u1.blif";
  ASSERT_TRUE(blif.writeBlif(blif_file.c_str()));

  // The net between g1 and g2 gets the name of net d of the top module.
  std::string text;
  {
    std::ifstream in(blif_file);
    text.assign(std::istreambuf_iterator<char>(in), {});
  }
  const std::string inside_name = "u1/n1";
  const std::string top_name = "d";
  size_t renamed = 0;
  for (size_t pos = text.find(inside_name); pos != std::string::npos;
       pos = text.find(inside_name, pos + top_name.size())) {
    text.replace(pos, inside_name.size(), top_name);
    renamed++;
  }
  ASSERT_EQ(renamed, 2);
  // A constant that drives a further net inside the blif.
  const size_t end = text.rfind(".end");
  ASSERT_NE(end, std::string::npos);
  text.insert(end, ".gate _const0_ z=zero\n");
  {
    std::ofstream out(blif_file);
    out << text;
  }

  const odb::dbNet* top_net = block_->findNet(top_name.c_str());
  ASSERT_NE(top_net, nullptr);
  ASSERT_TRUE(blif.readBlif(blif_file.c_str(), block_));

  EXPECT_NO_THROW(db_network_->checkAxioms());
  expectInstancesNamedByModule();
  EXPECT_EQ(chain->getInsts().size(), 6);
  int tie_cells = 0;
  for (const odb::dbInst* inst : chain->getInsts()) {
    if (inst->getMaster()->getName() == "LOGIC0_X1") {
      tie_cells++;
    }
  }
  EXPECT_EQ(tie_cells, 1);
  for (const odb::dbModNet* mod_net : chain->getModNets()) {
    EXPECT_GT(mod_net->connectionCount(), 0) << mod_net->getName();
  }
  EXPECT_EQ(top_net->getITerms().size(), 2);
  for (const odb::dbITerm* iterm : top_net->getITerms()) {
    EXPECT_EQ(iterm->getInst()->getModule(), block_->getTopModule());
  }
}

// The instances that a blif replaces are in one module.
TEST_F(RestructureHier, ABlifDoesNotReplaceInstancesOfTwoModules)
{
  readDesign("restructure_hier.v", "restructure_hier");

  cut::Blif blif(&logger_, sta_.get(), "LOGIC0_X1", "Z", "LOGIC1_X1", "Z", 1);
  blif.addReplaceableInstance(block_->findInst("u1/g5"));
  blif.addReplaceableInstance(block_->findInst("t1_g"));
  const std::string blif_file = testing::TempDir() + "/two_modules.blif";
  ASSERT_TRUE(blif.writeBlif(blif_file.c_str()));

  EXPECT_LOGGER_ERROR(blif.readBlif(blif_file.c_str(), block_), "CUT-0056");
  EXPECT_NE(block_->findInst("u1/g5"), nullptr);
  EXPECT_NE(block_->findInst("t1_g"), nullptr);
}

}  // namespace
}  // namespace rmp
