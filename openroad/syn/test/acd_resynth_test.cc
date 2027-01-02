// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2027, The OpenROAD Authors

// The netlist that acd_resynth leaves behind.

#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "flow/acd.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Units.hh"
#include "syn/synthesis.h"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"

// ABC, which syn links, defines a main() that gtest_main would lose to.
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace syn {
namespace {

class AcdResynth : public tst::IntegratedFixture
{
 protected:
  AcdResynth()
      : tst::IntegratedFixture(tst::Technology::kNangate45,
                               "_main/openroad/syn/test/"),
        synthesis_(db_.get(), sta_.get(), &resizer_, &logger_)
  {
  }

  // Reads and links a netlist of the test directory, and gives its port clk
  // a clock with the period in ns.
  void readDesign(const std::string& verilog_file,
                  const char* top,
                  const bool hierarchy,
                  const float clock_period)
  {
    block_
        = tst::readVerilogAndLink(getFilePath(test_root_path_ + verilog_file),
                                  top,
                                  hierarchy,
                                  db_.get(),
                                  sta_.get(),
                                  &logger_,
                                  lib_);

    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->dbToSta(block_->findBTerm("clk")));
    const double period = sta_->units()->timeUnit()->userToSta(clock_period);
    sta_->makeClock("clk",
                    clk_pins,
                    /*add_to_pins=*/false,
                    period,
                    sta::FloatSeq{0, static_cast<float>(period / 2)},
                    /*comment=*/"",
                    sta_->cmdMode());
  }

  // One pass of acd_resynth -apply -effort 1e13.
  void resynthesize()
  {
    synthesis_.acdResynth(/*max_leaves=*/6,
                          /*max_intermediate_leaves=*/8,
                          /*max_cells=*/20,
                          /*max_outerfans=*/3,
                          /*exclude_buffers=*/false,
                          /*allow_lateral=*/false,
                          /*timing_opt_effort=*/1e13,
                          /*apply=*/true);
  }

  // A net with loads has one driver.  A port of the design is a driver or
  // a load like a pin of an instance.
  void expectOneDriverOnEachLoadedNet()
  {
    for (odb::dbNet* net : block_->getNets()) {
      if (net->getSigType() != odb::dbSigType::SIGNAL) {
        continue;
      }
      int drivers = 0;
      int loads = 0;
      for (odb::dbITerm* iterm : net->getITerms()) {
        if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
          drivers++;
        } else {
          loads++;
        }
      }
      for (odb::dbBTerm* bterm : net->getBTerms()) {
        if (bterm->getIoType() == odb::dbIoType::INPUT) {
          drivers++;
        } else {
          loads++;
        }
      }
      if (loads > 0) {
        EXPECT_EQ(drivers, 1) << net->getName();
      }
    }
  }

  Synthesis synthesis_;
};

// A node that is two outputs of a network is repeated, so that each output
// has a node of its own with the same function.
TEST_F(AcdResynth, SplitSharedOutputsGivesEachOutputANode)
{
  sta::LibertyPort* and_out
      = db_network_->findLibertyCell("AND2_X1")->findLibertyPort("ZN");
  sta::LibertyPort* inv_out
      = db_network_->findLibertyCell("INV_X1")->findLibertyPort("ZN");
  acd::GateNetwork net;
  net.ninputs = 2;
  net.nodes.push_back(
      {.driver_port = and_out, .fanins = {{true, 0}, {true, 1}}});
  net.nodes.push_back({.driver_port = inv_out, .fanins = {{false, 0}}});
  net.outs = {{false, 1}, {false, 1}, {false, 0}};
  const acd::TruthTable function = acd::evaluateFunction(net);

  acd::splitSharedOutputs(net);

  ASSERT_EQ(net.nodes.size(), 3);
  EXPECT_EQ(net.outs[0], std::make_pair(false, 1));
  EXPECT_EQ(net.outs[1], std::make_pair(false, 2));
  EXPECT_EQ(net.outs[2], std::make_pair(false, 0));
  EXPECT_EQ(net.nodes[2].driver_port, inv_out);
  EXPECT_EQ(net.nodes[2].fanins, net.nodes[1].fanins);
  EXPECT_TRUE(acd::evaluateFunction(net) == function);
}

// Two outputs of a replaced cone can have one function, and are then one
// node of the replacement.  The second pass on gcd replaces such a cone.
TEST_F(AcdResynth, EveryNetWithLoadsKeepsOneDriver)
{
  readDesign("gcd.v", "gcd", /*hierarchy=*/false, /*clock_period=*/0.52);
  resynthesize();
  resynthesize();

  expectOneDriverOnEachLoadedNet();
}

// Two gates and the carry output of a half adder are replaced.  The half
// adder stays for its sum output and goes on reading the second gate, whose
// net is taken over by a new gate.
TEST_F(AcdResynth, AGateReadByATwoOutputGateThatStaysKeepsItsNetDriven)
{
  readDesign("acd_resynth_half_adder.v",
             "acd_resynth_half_adder",
             /*hierarchy=*/false,
             /*clock_period=*/0.15);
  resynthesize();

  EXPECT_EQ(block_->findInst("u1"), nullptr);
  EXPECT_EQ(block_->findInst("u2"), nullptr);
  odb::dbInst* half_adder = block_->findInst("g");
  ASSERT_NE(half_adder, nullptr);
  const odb::dbNet* read_net = half_adder->findITerm("A")->getNet();
  ASSERT_NE(read_net, nullptr);
  EXPECT_NE(read_net->getFirstOutput(), nullptr);
  expectOneDriverOnEachLoadedNet();
}

// Two instances of a chain of gates, and gates in the top module after them.
// With hierarchy the gates that replace a cone are made in the module of the
// cone, under the path of that module, and no module port changes.  Output t
// of a chain is a net inside the chain that nothing outside reads, and it
// keeps its driver.
TEST_F(AcdResynth, KeepsEachRewriteInItsModuleWithHierarchy)
{
  readDesign("acd_resynth_hier.v",
             "acd_resynth_hier",
             /*hierarchy=*/true,
             /*clock_period=*/0.2);
  resynthesize();

  EXPECT_NO_THROW(db_network_->checkAxioms());

  int new_gates_in_chains = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    const std::string name = inst->getName();
    const odb::dbModInst* mod_inst = inst->getModule()->getModInst();
    if (mod_inst == nullptr) {
      EXPECT_EQ(name.find('/'), std::string::npos) << name;
      continue;
    }
    const std::string path = mod_inst->getHierarchicalName() + "/";
    EXPECT_TRUE(name.starts_with(path)) << name << " in " << path;
    // The chains came with gates g1 to g5.
    if (name.starts_with(path) && name[path.size()] != 'g') {
      new_gates_in_chains++;
    }
  }
  EXPECT_GT(new_gates_in_chains, 0);

  for (const char* chain : {"u1", "u2"}) {
    odb::dbModule* module = block_->findModInst(chain)->getMaster();
    EXPECT_EQ(module->getModBTerms().size(), 8) << chain;
    const odb::dbModNet* tap = module->findModBTerm("t")->getModNet();
    ASSERT_NE(tap, nullptr) << chain;
    int tap_drivers = 0;
    for (const odb::dbITerm* iterm : tap->getITerms()) {
      if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
        tap_drivers++;
      }
    }
    EXPECT_EQ(tap_drivers, 1) << chain;
  }

  // A net inside a replaced cone does not outlive its pins.
  for (odb::dbNet* net : block_->getNets()) {
    EXPECT_FALSE(net->getITerms().empty() && net->getBTerms().empty())
        << net->getName();
  }
}

// Output y of the module is wired back to its input fb outside the module,
// so the net has two hierarchical nets in the module, and the gate that
// drives it anew is on the one of the output.  A net inside the chain goes
// to an input of a module instance that nothing reads, and stays driven.
TEST_F(AcdResynth, ANewDriverTakesTheHierarchicalNetOfTheOldOne)
{
  readDesign("acd_resynth_hier_loop.v",
             "acd_resynth_hier_loop",
             /*hierarchy=*/true,
             /*clock_period=*/0.2);
  resynthesize();

  EXPECT_NO_THROW(db_network_->checkAxioms());
  const odb::dbModule* module = block_->findModInst("u1")->getMaster();
  EXPECT_EQ(module->findDbInst("g5"), nullptr);

  const auto drivers = [](const odb::dbModNet* mod_net) {
    int drivers = 0;
    for (const odb::dbITerm* iterm : mod_net->getITerms()) {
      if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
        drivers++;
      }
    }
    return drivers;
  };
  EXPECT_EQ(drivers(module->findModBTerm("y")->getModNet()), 1);
  EXPECT_EQ(drivers(module->findModBTerm("z")->getModNet()), 1);
  EXPECT_EQ(drivers(module->findModBTerm("fb")->getModNet()), 0);
  const odb::dbModInst* unread = block_->findModInst("u1/s");
  ASSERT_NE(unread, nullptr);
  EXPECT_EQ(drivers(unread->findModITerm("i")->getModNet()), 1);
  expectOneDriverOnEachLoadedNet();
}

// The cut of the two gates and the carry output of the half adder.  The half
// adder stays for its sum output, so its input on the net of the second gate
// is the staying load of that output of the cut, and no part of the load
// that a gate outside the cut puts on it.
TEST_F(AcdResynth, AnInputOfAGateThatStaysIsTheStayingLoadOfItsNet)
{
  readDesign("acd_resynth_half_adder.v",
             "acd_resynth_half_adder",
             /*hierarchy=*/false,
             /*clock_period=*/0.15);
  sta_->findRequireds();

  sta::LibertyPort* and_out
      = db_network_->findLibertyCell("AND2_X1")->findLibertyPort("ZN");
  sta::LibertyCell* half_adder = db_network_->findLibertyCell("HA_X1");
  acd::GateNetwork cut;
  cut.ninputs = 4;
  cut.nodes.push_back(
      {.driver_port = and_out, .fanins = {{true, 0}, {true, 1}}});
  cut.nodes.push_back(
      {.driver_port = and_out, .fanins = {{false, 0}, {true, 2}}});
  cut.nodes.push_back({
      .driver_port = half_adder->findLibertyPort("CO"),
      .fanins = {{false, 1}, {true, 3}},
  });
  cut.outs = {{false, 2}, {false, 1}};
  acd::SynthesisProblem problem(acd::evaluateFunction(cut));

  const auto net = [&](const char* name) {
    return db_network_->dbToSta(block_->findNet(name));
  };
  const auto instance = [&](const char* name) {
    return db_network_->dbToSta(block_->findInst(name));
  };
  std::vector<sta::Net*> roots = {net("n_co"), net("n2")};
  std::vector<sta::Net*> leaves = {net("qa"), net("qb"), net("qc"), net("qd")};
  const std::unordered_set<sta::Instance*> cone
      = {instance("u1"), instance("u2"), instance("g")};
  const std::unordered_set<sta::Instance*> staying = {instance("g")};
  acd::populateCutTiming(
      db_network_, sta_.get(), problem, roots, leaves, cone, staying);

  const float pin_load = half_adder->findLibertyPort("A")
                             ->scenePort(sta_->cmdScene(), sta::MinMax::max())
                             ->capacitance();
  EXPECT_GT(pin_load, 0);
  EXPECT_FLOAT_EQ(problem.output(1).staying_load, pin_load);
  EXPECT_NEAR(problem.output(1).external_load, 0, pin_load * 1e-3);
  EXPECT_EQ(problem.output(0).staying_load, 0);
  EXPECT_GT(problem.output(0).external_load, 0);
}

}  // namespace
}  // namespace syn
