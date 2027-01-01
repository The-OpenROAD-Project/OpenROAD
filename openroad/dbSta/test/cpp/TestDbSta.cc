// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "dbSdcNetwork.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbTypes.h"
#include "sta/ConcreteNetwork.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PatternMatch.hh"
#include "sta/PowerClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/SearchClass.hh"
#include "sta/Sta.hh"
#include "sta/StringUtil.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"

namespace sta {

namespace {

class TestDbSta : public tst::IntegratedFixture
{
 protected:
  TestDbSta()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/dbSta/test/")
  {
  }
};

InstanceSeq findLiteralInstances(dbSdcNetwork* network, const std::string& path)
{
  PatternMatch pattern(path);
  return network->findInstancesMatching(nullptr, &pattern);
}

class RemovalLookupObserver : public odb::dbBlockCallBackObj
{
 public:
  explicit RemovalLookupObserver(dbSdcNetwork* network) : network_(network) {}

  void inDbPostInstParentChange(odb::dbInst* inst) override
  {
    EXPECT_EQ(parent_changes, destroys);
    ++parent_changes;
    EXPECT_EQ(inst->getModule(), nullptr);
    EXPECT_TRUE(inst->getITerms().empty());
    EXPECT_TRUE(findLiteralInstances(network_, removed_path).empty());
  }

  void inDbInstDestroy(odb::dbInst*) override
  {
    ++destroys;
    EXPECT_EQ(parent_changes, destroys);
  }

  std::string removed_path;
  int parent_changes = 0;
  int destroys = 0;

 private:
  dbSdcNetwork* network_;
};

}  // namespace

TEST_F(TestDbSta, DeletionKeepsLiteralCacheIncremental)
{
  readVerilogAndSetup("TestDbSta_0.v");
  auto* sdc_network = dynamic_cast<dbSdcNetwork*>(sta_->sdcNetwork());
  ASSERT_NE(sdc_network, nullptr);
  odb::dbModule* child = odb::dbModule::create(block_, "cache_child");
  ASSERT_NE(child, nullptr);
  ASSERT_NE(
      odb::dbModInst::create(block_->getTopModule(), child, R"(cache\/parent)"),
      nullptr);
  odb::dbMaster* master = db_->findMaster("BUF_X1");
  ASSERT_NE(master, nullptr);

  constexpr int count = 1024;
  std::vector<odb::dbInst*> victims;
  victims.reserve(count);
  for (int i = 0; i < count; ++i) {
    const std::string name = "victim_" + std::to_string(i);
    odb::dbInst* inst
        = odb::dbInst::create(block_, master, name.c_str(), false, child);
    ASSERT_NE(inst, nullptr);
    victims.push_back(inst);
  }
  odb::dbInst* survivor
      = odb::dbInst::create(block_, master, "survivor", false, child);
  ASSERT_NE(survivor, nullptr);
  ASSERT_EQ(findLiteralInstances(sdc_network, "cache/parent/survivor").size(),
            1);
  sta_->ensureGraph();
  const size_t initial_builds = sdc_network->sdcPathCacheBuildCount();
  ASSERT_GT(initial_builds, 0);

  // Registered after dbSta: inspect its cache before final destruction.
  RemovalLookupObserver observer(sdc_network);
  observer.addOwner(block_);
  for (int i = 0; i < count; ++i) {
    SCOPED_TRACE(i);
    observer.removed_path = "cache/parent/victim_" + std::to_string(i);
    odb::dbInst::destroy(victims[i]);
    EXPECT_TRUE(
        findLiteralInstances(sdc_network, observer.removed_path).empty());
    PatternMatch pin_pattern("cache/parent/survivor/A");
    const PinSeq pins = sdc_network->findPinsMatching(nullptr, &pin_pattern);
    ASSERT_EQ(pins.size(), 1);
    EXPECT_EQ(pins.front(), db_network_->dbToSta(survivor->findITerm("A")));
  }
  EXPECT_EQ(observer.parent_changes, count);
  EXPECT_EQ(observer.destroys, count);
  const size_t final_builds = sdc_network->sdcPathCacheBuildCount();
  RecordProperty("deleted_instances", count);
  RecordProperty("initial_cache_builds", std::to_string(initial_builds));
  RecordProperty("final_cache_builds", std::to_string(final_builds));
  EXPECT_EQ(final_builds, initial_builds);

  odb::dbInst* replacement
      = odb::dbInst::create(block_, master, "victim_0", false, child);
  ASSERT_NE(replacement, nullptr);
  const InstanceSeq matches
      = findLiteralInstances(sdc_network, "cache/parent/victim_0");
  ASSERT_EQ(matches.size(), 1);
  EXPECT_EQ(matches.front(), db_network_->dbToSta(replacement));
}

TEST_F(TestDbSta, PinlessReparentUpdatesLiteralCache)
{
  readVerilogAndSetup("TestDbSta_0.v");
  auto* sdc_network = dynamic_cast<dbSdcNetwork*>(sta_->sdcNetwork());
  ASSERT_NE(sdc_network, nullptr);
  odb::dbLib* pinless_lib
      = odb::dbLib::create(db_.get(), "pinless_lib", block_->getTech());
  ASSERT_NE(pinless_lib, nullptr);
  odb::dbMaster* master = odb::dbMaster::create(pinless_lib, "PINLESS");
  ASSERT_NE(master, nullptr);
  master->setFrozen();
  db_network_->readLefAfter(pinless_lib);
  odb::dbModule* child = odb::dbModule::create(block_, "cache_child");
  ASSERT_NE(child, nullptr);
  ASSERT_NE(
      odb::dbModInst::create(block_->getTopModule(), child, R"(cache\/parent)"),
      nullptr);
  odb::dbInst* inst
      = odb::dbInst::create(block_, master, "pinless", false, child);
  ASSERT_NE(inst, nullptr);
  ASSERT_TRUE(inst->getITerms().empty());
  ASSERT_EQ(findLiteralInstances(sdc_network, "cache/parent/pinless").size(),
            1);
  const size_t initial_builds = sdc_network->sdcPathCacheBuildCount();

  block_->getTopModule()->addInst(inst);
  EXPECT_TRUE(
      findLiteralInstances(sdc_network, "cache/parent/pinless").empty());
  const InstanceSeq matches = findLiteralInstances(sdc_network, "pinless");
  ASSERT_EQ(matches.size(), 1);
  EXPECT_EQ(matches.front(), db_network_->dbToSta(inst));
  EXPECT_GT(sdc_network->sdcPathCacheBuildCount(), initial_builds);
}

TEST_F(TestDbSta, TestHierarchyConnectivity)
{
  std::string test_name = "TestDbSta_0";
  readVerilogAndSetup(test_name + ".v");

  Pin* sta_hier_pin = db_network_->findPin("sub_inst/mod_in");
  ASSERT_NE(sta_hier_pin, nullptr);

  odb::dbModNet* modnet = block_->findModNet("sub_inst/mod_in");
  ASSERT_NE(modnet, nullptr);

  odb::dbNet* dbnet = block_->findNet("net2");
  ASSERT_NE(dbnet, nullptr);

  Net* sta_modnet = db_network_->dbToSta(modnet);
  Net* sta_net = db_network_->dbToSta(dbnet);

  odb::dbInst* buf_inst = block_->findInst("buf");
  ASSERT_NE(buf_inst, nullptr);

  // Sanity check
  db_network_->checkAxioms();

  // Check connectivity b/w Net* and Pin*
  bool bool_return;
  bool_return = db_network_->isConnected(sta_modnet, sta_hier_pin);
  ASSERT_TRUE(bool_return);

  bool_return = db_network_->isConnected(sta_net, sta_hier_pin);
  ASSERT_TRUE(bool_return);

  // Check connectivity b/w Net* and Net*
  bool_return = db_network_->isConnected(sta_modnet, sta_net);
  ASSERT_TRUE(bool_return);

  bool_return = db_network_->isConnected(sta_net, sta_modnet);
  ASSERT_TRUE(bool_return);

  // Check Network::highestNetAbove(Net* net)
  odb::dbNet* dbnet_out2 = block_->findNet("out2");
  ASSERT_NE(dbnet_out2, nullptr);
  Net* sta_dbnet_out2 = db_network_->dbToSta(dbnet_out2);
  ASSERT_NE(sta_dbnet_out2, nullptr);
  const Net* sta_highest_net = db_network_->highestNetAbove(sta_dbnet_out2);
  ASSERT_EQ(sta_highest_net, sta_dbnet_out2);

  odb::dbModNet* modnet_mod_out = block_->findModNet("sub_inst/mod_out");
  ASSERT_NE(modnet_mod_out, nullptr);
  Net* sta_modnet_mod_out = db_network_->dbToSta(modnet_mod_out);
  ASSERT_NE(sta_modnet_mod_out, nullptr);
  odb::dbModNet* modnet_out2 = block_->findModNet("out2");
  ASSERT_NE(modnet_out2, nullptr);
  Net* sta_modnet_out2 = db_network_->dbToSta(modnet_out2);
  ASSERT_NE(sta_modnet_out2, nullptr);
  // highestNetAbove on a mod net now returns the associated flat dbNet, not the
  // highest mod net, so that parasitic externality checks work correctly.
  const Net* sta_highest_modnet_out
      = db_network_->highestNetAbove(sta_modnet_mod_out);
  ASSERT_EQ(sta_highest_modnet_out, sta_dbnet_out2);

  // Regression for PR #3194: dbNetwork::highestConnectedNet on a hier
  // dbModNet must return the associated flat dbNet, not the modnet wrapper
  // itself. Parasitics::findParasiticNet uses this as the lookup key into
  // the parasitic network map. SPEF is a flat format so parasitics are
  // keyed by flat dbNet; returning the modnet wrapper caused a cache miss
  // and silently degraded delay calculation to LumpedCap.
  const Net* sta_highest_connected_modnet
      = db_network_->highestConnectedNet(sta_modnet_mod_out);
  ASSERT_EQ(sta_highest_connected_modnet, sta_dbnet_out2);

  // Flat dbNet input: highestConnectedNet is idempotent.
  const Net* sta_highest_connected_flat
      = db_network_->highestConnectedNet(sta_dbnet_out2);
  ASSERT_EQ(sta_highest_connected_flat, sta_dbnet_out2);

  // Check get_ports -of_object Net*
  NetTermIterator* term_iter = db_network_->termIterator(sta_dbnet_out2);
  while (term_iter->hasNext()) {
    Term* term = term_iter->next();
    Pin* pin = db_network_->pin(term);
    Port* port = db_network_->port(pin);
    ASSERT_EQ(db_network_->name(port), block_->findBTerm("out2")->getName());
  }

  // Check dbBTerm::getITerm()
  odb::dbBTerm* bterm_clk = block_->findBTerm("in1");
  ASSERT_NE(bterm_clk, nullptr);
  // There is no related dbITerm for a dbBTerm
  ASSERT_EQ(bterm_clk->getITerm(), nullptr);
}

// Coverage for dbNetwork::findFlatDbNet overloads. Verifies that a flat
// dbNet can be reached from any of: a leaf iterm pin, a top-level bterm
// pin, a hierarchical moditerm pin, a flat dbNet, and a hierarchical
// dbModNet. Pair this with the FlatNet test, which characterizes the
// non-hierarchy-resolving flatNet overloads.
TEST_F(TestDbSta, FindFlatDbNet)
{
  std::string test_name = "TestDbSta_0";
  readVerilogAndSetup(test_name + ".v");

  odb::dbNet* dbnet_net2 = block_->findNet("net2");
  ASSERT_NE(dbnet_net2, nullptr);

  odb::dbModNet* modnet_mod_in = block_->findModNet("sub_inst/mod_in");
  ASSERT_NE(modnet_mod_in, nullptr);
  // The hier net for sub_inst/mod_in shares the flat net "net2".
  ASSERT_EQ(modnet_mod_in->findRelatedNet(), dbnet_net2);

  // 1. findFlatDbNet(Pin*) on an iterm pin (buf/Z drives net2).
  odb::dbInst* buf_inst = block_->findInst("buf");
  ASSERT_NE(buf_inst, nullptr);
  Pin* iterm_pin = db_network_->dbToSta(buf_inst->findITerm("Z"));
  ASSERT_NE(iterm_pin, nullptr);
  EXPECT_EQ(db_network_->findFlatDbNet(iterm_pin), dbnet_net2);

  // 2. findFlatDbNet(Pin*) on a top-level bterm pin (in1).
  odb::dbBTerm* bterm_in1 = block_->findBTerm("in1");
  ASSERT_NE(bterm_in1, nullptr);
  Pin* bterm_pin = db_network_->dbToSta(bterm_in1);
  ASSERT_NE(bterm_pin, nullptr);
  EXPECT_EQ(db_network_->findFlatDbNet(bterm_pin), bterm_in1->getNet());

  // 3. findFlatDbNet(Pin*) on a moditerm pin (sub_inst/mod_in).
  Pin* moditerm_pin = db_network_->findPin("sub_inst/mod_in");
  ASSERT_NE(moditerm_pin, nullptr);
  EXPECT_EQ(db_network_->findFlatDbNet(moditerm_pin), dbnet_net2);

  // 4. findFlatDbNet(Net*) on a flat dbNet returns the same dbNet.
  Net* sta_dbnet = db_network_->dbToSta(dbnet_net2);
  EXPECT_EQ(db_network_->findFlatDbNet(sta_dbnet), dbnet_net2);

  // 5. findFlatDbNet(Net*) on a dbModNet resolves to the related flat
  // dbNet.
  Net* sta_modnet = db_network_->dbToSta(modnet_mod_in);
  EXPECT_EQ(db_network_->findFlatDbNet(sta_modnet), dbnet_net2);

  // 6. findFlatDbNet(Net*) on null returns null.
  EXPECT_EQ(db_network_->findFlatDbNet(static_cast<Net*>(nullptr)), nullptr);
}

// A deleted constant net must leave the constant net set, or a new net that
// reuses its slot is treated as constant.
TEST_F(TestDbSta, DeletedConstantNetIsForgotten)
{
  readVerilogAndSetup("TestDbSta_0.v");

  odb::dbNet* tie = odb::dbNet::create(block_, "tie_lo");
  ASSERT_NE(tie, nullptr);
  tie->setSigType(odb::dbSigType::GROUND);
  Net* tie_net = db_network_->dbToSta(tie);
  db_network_->addConstantNet(tie_net, LogicValue::zero);
  ASSERT_TRUE(db_network_->ConcreteNetwork::isGround(tie_net));

  odb::dbNet::destroy(tie);
  odb::dbNet* fresh = odb::dbNet::create(block_, "fresh");
  ASSERT_NE(fresh, nullptr);
  Net* fresh_net = db_network_->dbToSta(fresh);
  ASSERT_EQ(fresh_net, tie_net);  // odb reused the freed slot
  EXPECT_FALSE(db_network_->ConcreteNetwork::isGround(fresh_net));
}

// makeNet() in a design with hierarchy also makes the hierarchical net of the
// new net, which a pin joins when it is connected to the flat net.
TEST_F(TestDbSta, MakeNetMakesItsHierarchicalNet)
{
  readVerilogAndSetup("TestDbSta_0.v");

  Net* net = db_network_->makeNet("new_net",
                                  db_network_->topInstance(),
                                  odb::dbNameUniquifyType::IF_NEEDED);

  odb::dbNet* flat_net = db_network_->staToDb(net);
  ASSERT_NE(flat_net, nullptr);
  EXPECT_EQ(flat_net->getName(), "new_net");
  odb::dbModNet* mod_net = block_->getTopModule()->getModNet("new_net");
  ASSERT_NE(mod_net, nullptr);
  EXPECT_EQ(mod_net->findRelatedNet(), flat_net);

  odb::dbInst* load = block_->findInst("load");
  odb::dbITerm* load_input = load->findITerm("A");
  load_input->disconnect();
  db_network_->connect(db_network_->dbToSta(load),
                       db_network_->dbToSta(load_input->getMTerm()),
                       net);

  EXPECT_EQ(load_input->getNet(), flat_net);
  EXPECT_EQ(load_input->getModNet(), mod_net);
  EXPECT_NO_THROW(db_network_->checkAxioms());
}

// The hierarchical net is in the module of the parent instance, under the
// base name of the flat net.
TEST_F(TestDbSta, MakeNetInAModuleMakesItsHierarchicalNetThere)
{
  readVerilogAndSetup("TestDbSta_0.v");
  odb::dbModInst* sub_inst = block_->findModInst("sub_inst");
  ASSERT_NE(sub_inst, nullptr);

  Net* net = db_network_->makeNet("new_net",
                                  db_network_->dbToSta(sub_inst),
                                  odb::dbNameUniquifyType::IF_NEEDED);

  odb::dbNet* flat_net = db_network_->staToDb(net);
  ASSERT_NE(flat_net, nullptr);
  EXPECT_EQ(flat_net->getName(), "sub_inst/new_net");
  odb::dbModNet* mod_net = sub_inst->getMaster()->getModNet("new_net");
  ASSERT_NE(mod_net, nullptr);
  EXPECT_EQ(mod_net->findRelatedNet(), flat_net);
  EXPECT_EQ(block_->getTopModule()->getModNet("new_net"), nullptr);

  odb::dbITerm* load_input = block_->findInst("sub_inst/load0")->findITerm("A");
  load_input->disconnect();
  load_input->connect(flat_net);

  EXPECT_EQ(load_input->getModNet(), mod_net);
}

// A design without hierarchy has no hierarchical nets.
TEST_F(TestDbSta, MakeNetWithoutHierarchyMakesNoHierarchicalNet)
{
  readVerilogAndSetup("TestDbSta_0.v",
                      /* init_default_sdc = */ true,
                      /* hierarchy = */ false);

  Net* net = db_network_->makeNet("new_net",
                                  db_network_->topInstance(),
                                  odb::dbNameUniquifyType::IF_NEEDED);

  EXPECT_NE(db_network_->staToDb(net), nullptr);
  EXPECT_EQ(block_->getTopModule()->getModNet("new_net"), nullptr);
}

// deleteNet() of the flat net also removes the hierarchical net that makeNet()
// made, so the same name can be made again.
TEST_F(TestDbSta, DeleteNetRemovesTheHierarchicalNetOfMakeNet)
{
  readVerilogAndSetup("TestDbSta_0.v");
  odb::dbModule* top_module = block_->getTopModule();
  odb::dbInst* load = block_->findInst("load");
  odb::dbITerm* load_input = load->findITerm("A");
  load_input->disconnect();

  for (int i = 0; i < 2; i++) {
    Net* net = db_network_->makeNet("scratch",
                                    db_network_->topInstance(),
                                    odb::dbNameUniquifyType::IF_NEEDED);
    EXPECT_EQ(db_network_->staToDb(net)->getName(), "scratch");
    ASSERT_NE(top_module->getModNet("scratch"), nullptr);
    db_network_->connect(db_network_->dbToSta(load),
                         db_network_->dbToSta(load_input->getMTerm()),
                         net);
    ASSERT_EQ(load_input->getModNet(), top_module->getModNet("scratch"));

    // The pin leaves before the net is deleted.
    load_input->disconnect();
    db_network_->deleteNet(net);

    EXPECT_EQ(block_->findNet("scratch"), nullptr);
    EXPECT_EQ(top_module->getModNet("scratch"), nullptr);
  }
}

// connect() given a hierarchical net puts the pin on that net and on its flat
// net.
TEST_F(TestDbSta, ConnectToHierarchicalNetJoinsItsFlatNet)
{
  readVerilogAndSetup("TestDbSta_0.v");

  odb::dbNet* flat_net = block_->findNet("net1");
  odb::dbModNet* mod_net = block_->getTopModule()->getModNet("net1");
  ASSERT_NE(flat_net, nullptr);
  ASSERT_NE(mod_net, nullptr);

  // load/A is on net2.
  odb::dbInst* load = block_->findInst("load");
  odb::dbITerm* load_input = load->findITerm("A");
  ASSERT_NE(load_input->getNet(), flat_net);

  Pin* pin = db_network_->connect(db_network_->dbToSta(load),
                                  db_network_->dbToSta(load_input->getMTerm()),
                                  db_network_->dbToSta(mod_net));

  EXPECT_EQ(pin, db_network_->dbToSta(load_input));
  EXPECT_EQ(load_input->getModNet(), mod_net);
  EXPECT_EQ(load_input->getNet(), flat_net);
  EXPECT_NO_THROW(db_network_->checkAxioms());
}

// deleteNet() given a hierarchical net that stays inside its module deletes
// that net and its flat net.
TEST_F(TestDbSta, DeleteHierarchicalNetDeletesItsFlatNet)
{
  readVerilogAndSetup("TestDbSta_0.v");

  odb::dbModNet* mod_net = block_->getTopModule()->getModNet("net1");
  ASSERT_NE(mod_net, nullptr);
  ASSERT_NE(block_->findNet("net1"), nullptr);
  odb::dbITerm* driver = block_->findInst("drvr")->findITerm("Z");

  db_network_->deleteNet(db_network_->dbToSta(mod_net));

  EXPECT_EQ(block_->getTopModule()->getModNet("net1"), nullptr);
  EXPECT_EQ(block_->findNet("net1"), nullptr);
  EXPECT_EQ(driver->getNet(), nullptr);
  EXPECT_EQ(driver->getModNet(), nullptr);
}

// A hierarchical net on a module port is one part of a net that goes on in
// another module, so deleteNet() refuses it.
TEST_F(TestDbSta, DeleteHierarchicalNetOnAModulePortIsAnError)
{
  readVerilogAndSetup("TestDbSta_0.v");

  odb::dbModNet* mod_net = block_->getTopModule()->getModNet("net2");
  ASSERT_NE(mod_net, nullptr);
  ASSERT_FALSE(mod_net->getModITerms().empty());

  EXPECT_THROW(db_network_->deleteNet(db_network_->dbToSta(mod_net)),
               std::runtime_error);
  EXPECT_NE(block_->getTopModule()->getModNet("net2"), nullptr);
  EXPECT_NE(block_->findNet("net2"), nullptr);
}

// Characterization tests for dbNetwork::flatNet in the presence of
// hierarchy. flatNet does NOT walk the hierarchy: a hierarchical input
// (moditerm Pin*, dbModNet Net*) yields nullptr even when a related flat
// dbNet exists. Callers that need hierarchical resolution must use
// findFlatDbNet. These expectations pin down the current behavior so any
// future change to flatNet is intentional and reviewed.
TEST_F(TestDbSta, FlatNet)
{
  std::string test_name = "TestDbSta_0";
  readVerilogAndSetup(test_name + ".v");

  odb::dbNet* dbnet_net2 = block_->findNet("net2");
  ASSERT_NE(dbnet_net2, nullptr);

  odb::dbModNet* modnet_mod_in = block_->findModNet("sub_inst/mod_in");
  ASSERT_NE(modnet_mod_in, nullptr);
  // Sanity: the hierarchical net for sub_inst/mod_in shares flat net "net2".
  ASSERT_EQ(modnet_mod_in->findRelatedNet(), dbnet_net2);

  // 1. flatNet(Pin*) on a leaf iterm pin returns the directly attached
  // flat dbNet.
  odb::dbInst* buf_inst = block_->findInst("buf");
  ASSERT_NE(buf_inst, nullptr);
  Pin* iterm_pin = db_network_->dbToSta(buf_inst->findITerm("Z"));
  ASSERT_NE(iterm_pin, nullptr);
  EXPECT_EQ(db_network_->flatNet(iterm_pin), dbnet_net2);

  // 2. flatNet(Pin*) on a top-level bterm pin returns the directly
  // attached flat dbNet.
  odb::dbBTerm* bterm_in1 = block_->findBTerm("in1");
  ASSERT_NE(bterm_in1, nullptr);
  Pin* bterm_pin = db_network_->dbToSta(bterm_in1);
  ASSERT_NE(bterm_pin, nullptr);
  EXPECT_EQ(db_network_->flatNet(bterm_pin), bterm_in1->getNet());

  // 3. flatNet(Pin*) on a hierarchical moditerm pin returns nullptr —
  // moditerms attach only to modnets, and flatNet does not resolve through
  // the modnet. Callers needing the related flat dbNet must use
  // findFlatDbNet instead.
  Pin* moditerm_pin = db_network_->findPin("sub_inst/mod_in");
  ASSERT_NE(moditerm_pin, nullptr);
  EXPECT_EQ(db_network_->flatNet(moditerm_pin), nullptr);

  // 4. flatNet(Net*) on a flat dbNet returns the same dbNet.
  Net* sta_dbnet = db_network_->dbToSta(dbnet_net2);
  EXPECT_EQ(db_network_->flatNet(sta_dbnet), dbnet_net2);

  // 5. flatNet(Net*) on a hierarchical dbModNet returns nullptr — flatNet
  // does not resolve through the modnet to its related flat dbNet.
  Net* sta_modnet = db_network_->dbToSta(modnet_mod_in);
  EXPECT_EQ(db_network_->flatNet(sta_modnet), nullptr);

  // 6. flatNet(Net*) on null returns null.
  EXPECT_EQ(db_network_->flatNet(static_cast<Net*>(nullptr)), nullptr);

  // 7. flatNet(Term*) on a top-level bterm returns its dbNet.
  Term* bterm_term = db_network_->dbToStaTerm(bterm_in1);
  ASSERT_NE(bterm_term, nullptr);
  EXPECT_EQ(db_network_->flatNet(bterm_term), bterm_in1->getNet());
}

// Reassociating a moditerm pin must preserve its modnet connection and not
// trip ORD-2026 in connectPin. moditerms only attach to modnets, so the
// flat-net leg of reassociatePinConnection must resolve to nullptr for
// these pins. Regression for the hierarchical repair_tie_fanout flow.
TEST_F(TestDbSta, ReassociateModITermPin)
{
  std::string test_name = "TestDbSta_0";
  readVerilogAndSetup(test_name + ".v");

  Pin* moditerm_pin = db_network_->findPin("sub_inst/mod_in");
  ASSERT_NE(moditerm_pin, nullptr);

  odb::dbITerm* iterm = nullptr;
  odb::dbBTerm* bterm = nullptr;
  odb::dbModITerm* moditerm = nullptr;
  db_network_->staToDb(moditerm_pin, iterm, bterm, moditerm);
  ASSERT_EQ(iterm, nullptr);
  ASSERT_EQ(bterm, nullptr);
  ASSERT_NE(moditerm, nullptr);

  odb::dbModNet* original_modnet = moditerm->getModNet();
  ASSERT_NE(original_modnet, nullptr);
  // The pin's modnet has a related flat dbNet, so a buggy reassociate that
  // forwarded findFlatDbNet's result into connectPin would trigger ORD-2026.
  ASSERT_NE(db_network_->findFlatDbNet(moditerm_pin), nullptr);

  db_network_->reassociatePinConnection(moditerm_pin);

  EXPECT_EQ(moditerm->getModNet(), original_modnet);
  EXPECT_TRUE(db_network_->isConnected(db_network_->dbToSta(original_modnet),
                                       moditerm_pin));
  db_network_->checkAxioms();
}

// Driver-path resolution stays consistent across incremental netlist edits.
//
// Topology (TestDbSta_DriverInputPortAcrossNetlistEdits.v):
//   clk -> b1(BUF) -> inv1(INV) -> nd1(NAND2) -> out1
//                                   nd1/A2 <- in2
//
// A Path* is only valid until the next netlist edit: updateTiming() runs
// Search::arrivalsInvalid() -> Search::deletePaths() -> Vertex::deletePaths(),
// which frees the per-vertex Path arena.  Holding a Path* across an edit and
// dereferencing it afterwards is a use-after-free that asan traps (#10833);
// this test therefore re-queries the driver path after every edit.
//
// What it checks, on freshly queried paths only:
//   1. Baseline: drvr_path->prevArc()->from() resolves on nd1's own
//      LibertyCell and round-trips through findLibertyPort(), and the
//      critical path into nd1/ZN arrives through A1 (the clk cone).
//   2. Delete upstream b1 + updateTiming: the A1 cone loses its driver, so a
//      fresh query must show the critical path now arriving through A2.
//   3. Add a fresh BUF + clock + updateTiming: both still hold and the
//      network stays self-consistent.
//
// Scope note: this exercises dbSta/OpenSTA path queries only.  It is not a
// regression test for #10210 -- it does not drive any rsz consumer, so
// reverting rsz to the faulty prevPath()->pin() lookup leaves it green.  The
// two expressions coincide on a healthy path and diverge only under a stale
// Path or PathExpanded pin-collapsing, so real #10210 coverage needs an
// rsz-side test; none exists today.
TEST_F(TestDbSta, DriverInputPortAcrossNetlistEdits)
{
  const auto* test_info = testing::UnitTest::GetInstance()->current_test_info();
  const std::string test_name
      = std::string(test_info->test_suite_name()) + "_" + test_info->name();
  readVerilogAndSetup(test_name + ".v");
  sta_->updateTiming(true);

  Network* network = sta_->network();

  // Re-query nd1's driver path from the live graph.  The result is only valid
  // until the next netlist edit, so it is used immediately and never stored.
  auto nd1_drvr_path = [&]() -> Path* {
    Instance* nd1 = db_network_->dbToSta(block_->findInst("nd1"));
    EXPECT_NE(nd1, nullptr);
    if (nd1 == nullptr) {
      return nullptr;
    }
    Pin* zn = network->findPin(nd1, "ZN");
    EXPECT_NE(zn, nullptr);
    if (zn == nullptr) {
      return nullptr;
    }
    return sta_->vertexWorstArrivalPath(sta_->ensureGraph()->pinDrvrVertex(zn),
                                        MinMax::max());
  };

  // The invariant rsz depends on: the driver's input port comes from the
  // path's own timing arc, so it always resolves on the driver's cell -- which
  // is exactly the lookup upsizeCell()/downsizeCell() perform by name on the
  // candidate replacement cells.  Returns the port name for the caller.
  auto drvr_in_port_name = [&](Path* drvr_path) -> std::string {
    EXPECT_NE(drvr_path, nullptr);
    if (drvr_path == nullptr) {
      return {};
    }
    const Pin* drvr_pin = drvr_path->pin(sta_.get());
    EXPECT_EQ(network->pathName(drvr_pin), "nd1/ZN");

    const TimingArc* in_arc = drvr_path->prevArc(sta_.get());
    EXPECT_NE(in_arc, nullptr);
    if (in_arc == nullptr) {
      return {};
    }
    const LibertyPort* in_port = in_arc->from();
    EXPECT_NE(in_port, nullptr);
    if (in_port == nullptr) {
      return {};
    }

    const LibertyCell* drvr_cell
        = network->libertyCell(network->instance(drvr_pin));
    EXPECT_NE(drvr_cell, nullptr);
    if (drvr_cell != nullptr) {
      EXPECT_EQ(in_port->libertyCell(), drvr_cell);
      EXPECT_EQ(drvr_cell->findLibertyPort(in_port->name()), in_port);
    }
    return in_port->name();
  };

  // 1. Baseline: the clk cone through b1/inv1 wins, so the arc is A1 -> ZN.
  const std::string pre_in_port = drvr_in_port_name(nd1_drvr_path());
  EXPECT_EQ(pre_in_port, "A1");

  // 2. Delete the driver of the A1 cone and rebuild timing.
  sta_->deleteInstance(db_network_->dbToSta(block_->findInst("b1")));
  sta_->updateTiming(true);

  const std::string post_in_port = drvr_in_port_name(nd1_drvr_path());
  EXPECT_EQ(post_in_port, "A2")
      << "critical path into nd1/ZN should move to the in2 cone once b1 is "
         "deleted";
  EXPECT_NE(pre_in_port, post_in_port);

  // 3. Add a fresh BUF driven by a new clock; the arena slots freed in step 2
  //    get reused here.  A freshly queried path must still be self-consistent.
  odb::dbNet* in3_net = odb::dbNet::create(block_, "in3");
  odb::dbBTerm* new_bt = odb::dbBTerm::create(in3_net, "in3");
  new_bt->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* nfan_net = odb::dbNet::create(block_, "nfan");
  odb::dbInst* bnew
      = odb::dbInst::create(block_, db_->findMaster("BUF_X1"), "bnew");
  bnew->findITerm("A")->connect(in3_net);
  bnew->findITerm("Z")->connect(nfan_net);
  // Each new net has its hierarchical net in the top module.
  odb::dbModNet* in3_hier_net
      = odb::dbModNet::create(block_->getTopModule(), "in3");
  new_bt->connect(in3_hier_net);
  bnew->findITerm("A")->connect(in3_hier_net);
  odb::dbModNet* nfan_hier_net
      = odb::dbModNet::create(block_->getTopModule(), "nfan");
  bnew->findITerm("Z")->connect(nfan_hier_net);

  PinSet clk2_pins(db_network_);
  clk2_pins.insert(db_network_->dbToSta(new_bt));
  FloatSeq clk2_waveform = {0.0f, 0.1f};
  sta_->makeClock(
      "clk2", clk2_pins, false, 0.2f, clk2_waveform, "", sta_->cmdMode());
  sta_->updateTiming(true);

  EXPECT_EQ(drvr_in_port_name(nd1_drvr_path()), "A2");
  db_network_->checkAxioms();
}

TEST_F(TestDbSta, LevelsOfLogicExcludesClockTree)
{
  readVerilogAndSetup("TestDbSta_LevelsOfLogic.v");

  Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
  ASSERT_NE(clk, nullptr);

  auto sorted_depths = [&](bool exclude_buffers, bool exclude_inverters) {
    std::vector<int> depths
        = sta_->levelsOfLogic(exclude_buffers, exclude_inverters);
    std::ranges::sort(depths);
    return depths;
  };

  // Endpoints: r1/CK (0), r2/CK (0), out (0: r2 excluded),
  // r1/D (1: in_buf, r1 excluded), r2/D (2: buf1, inv1; r1/r2 excluded).
  // Propagating the clock tree (clk_buf1 -> clk_buf2) must not add clock
  // buffers to any path depth, sequential cells are excluded on both ends,
  // and input-port-launched paths remain unaffected.
  const std::vector<int> ideal_all = sorted_depths(false, false);
  EXPECT_EQ(ideal_all, (std::vector<int>{0, 0, 0, 1, 2}));

  sta_->setPropagatedClock(clk, sta_->cmdMode());

  EXPECT_EQ(sorted_depths(false, false), ideal_all);
  EXPECT_EQ(sorted_depths(true, false), (std::vector<int>{0, 0, 0, 0, 1}));
  EXPECT_EQ(sorted_depths(false, true), (std::vector<int>{0, 0, 0, 1, 1}));
  EXPECT_EQ(sorted_depths(true, true), (std::vector<int>{0, 0, 0, 0, 0}));
}

// Regression for #12401: a group_path -through a hierarchical module net must
// retain its endpoints across flat-net-first ODB reconnects,
// dbNetwork::connectPin swaps, and journaled ECO rollbacks, without duplicating
// STA wire edges.
TEST_F(TestDbSta, GroupPathThruModNetSurvivesPinReconnect)
{
  block_ = tst::readVerilogAndLink(
      getFilePath(test_root_path_ + "hier_thru_pin_swap.v"),
      "top",
      true,
      db_.get(),
      sta_.get(),
      &logger_,
      lib_);

  Pin* clk_pin = db_network_->dbToSta(block_->findBTerm("clk"));
  ASSERT_NE(clk_pin, nullptr);
  PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  FloatSeq waveform = {0.0f, 0.05f};
  sta_->makeClock("clk", clk_pins, false, 0.1f, waveform, "", sta_->cmdMode());

  odb::dbModNet* u_b_mod = block_->findModNet("u/b");
  ASSERT_NE(u_b_mod, nullptr);
  auto make_thru_u_b = [&]() -> ExceptionThruSeq* {
    auto* nets = new NetSet(db_network_);
    nets->insert(db_network_->dbToSta(u_b_mod));
    auto* thrus = new ExceptionThruSeq;
    thrus->push_back(new ExceptionThru(
        nullptr, nets, nullptr, RiseFallBoth::riseFall(), true, db_network_));
    return thrus;
  };

  sta_->makeGroupPath(
      "g", false, nullptr, make_thru_u_b(), nullptr, "", sta_->cmdSdc());

  auto group_endpoints = [&](const std::string& group) {
    StringSeq groups = {group};
    PathEndSeq ends = sta_->findPathEnds(nullptr,
                                         nullptr,
                                         nullptr,
                                         false,
                                         sta_->scenes(),
                                         MinMaxAll::max(),
                                         100,
                                         1,
                                         false,
                                         false,
                                         -INF,
                                         INF,
                                         false,
                                         groups,
                                         true,
                                         false,
                                         false,
                                         false,
                                         false,
                                         false);
    std::vector<std::string> names;
    for (PathEnd* pe : ends) {
      names.push_back(db_network_->pathName(pe->vertex(sta_.get())->pin()));
    }
    std::ranges::sort(names);
    const auto dup = std::ranges::unique(names);
    names.erase(dup.begin(), dup.end());
    return names;
  };

  auto incoming_wire_edges = [&](odb::dbITerm* iterm) {
    Graph* graph = sta_->ensureGraph();
    Vertex* v = graph->pinLoadVertex(db_network_->dbToSta(iterm));
    int count = 0;
    if (v) {
      VertexInEdgeIterator iter(v, graph);
      while (iter.hasNext()) {
        if (iter.next()->isWire()) {
          ++count;
        }
      }
    }
    return count;
  };

  const std::vector<std::string> expected = {"u/r2/D"};
  ASSERT_EQ(group_endpoints("g"), expected);

  odb::dbITerm* a = block_->findITerm("u/g/A");
  odb::dbITerm* b = block_->findITerm("u/g/B");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  odb::dbNet* a_net = a->getNet();
  odb::dbModNet* a_mod = a->getModNet();
  odb::dbNet* b_net = b->getNet();
  odb::dbModNet* b_mod = b->getModNet();
  ASSERT_EQ(b_mod, u_b_mod);

  // 1. Direct ODB flat-first reconnect, as in #12401's reproducer.
  a->disconnect();
  a->connect(b_net);
  a->connect(b_mod);
  b->disconnect();
  b->connect(a_net);
  b->connect(a_mod);

  EXPECT_EQ(group_endpoints("g"), expected);
  EXPECT_EQ(incoming_wire_edges(a), 1);
  EXPECT_EQ(incoming_wire_edges(b), 1);
  EXPECT_EQ(db_network_->checkAxioms(), 0);
  EXPECT_EQ(sta_->checkSanity(), 0);

  // 2. Journaled Resizer::swapPins style connectPin, followed by undoEco
  // (which replays iterm->connect(dbNet) before iterm->connect(dbModNet)).
  Pin* pin_a = db_network_->dbToSta(a);
  Pin* pin_b = db_network_->dbToSta(b);
  odb::dbDatabase::beginEco(block_);
  sta_->disconnectPin(pin_a);
  db_network_->connectPin(
      pin_a, db_network_->dbToSta(a_net), db_network_->dbToSta(a_mod), false);
  sta_->disconnectPin(pin_b);
  db_network_->connectPin(
      pin_b, db_network_->dbToSta(b_net), db_network_->dbToSta(b_mod), false);
  EXPECT_EQ(group_endpoints("g"), expected);
  EXPECT_EQ(incoming_wire_edges(a), 1);
  EXPECT_EQ(incoming_wire_edges(b), 1);

  odb::dbDatabase::undoEco(block_);
  EXPECT_EQ(a->getModNet(), b_mod);
  EXPECT_EQ(b->getModNet(), a_mod);
  EXPECT_EQ(group_endpoints("g"), expected);
  EXPECT_EQ(incoming_wire_edges(a), 1);
  EXPECT_EQ(incoming_wire_edges(b), 1);
  EXPECT_EQ(db_network_->checkAxioms(), 0);
  EXPECT_EQ(sta_->checkSanity(), 0);

  // 3. Direct dbNetwork::connectPin replacement without prior disconnectPin.
  db_network_->connectPin(
      pin_a, db_network_->dbToSta(a_net), db_network_->dbToSta(a_mod), false);
  db_network_->connectPin(
      pin_b, db_network_->dbToSta(b_net), db_network_->dbToSta(b_mod), false);
  EXPECT_EQ(group_endpoints("g"), expected);
  EXPECT_EQ(incoming_wire_edges(a), 1);
  EXPECT_EQ(incoming_wire_edges(b), 1);
  EXPECT_EQ(db_network_->checkAxioms(), 0);
  EXPECT_EQ(sta_->checkSanity(), 0);
}

// A dbModNet has the drivers of its flat dbNet, and follows its pins to
// another dbNet.
TEST_F(TestDbSta, DriversOfHierarchicalNetFollowItsFlatNet)
{
  block_ = tst::readVerilogAndLink(
      getFilePath(test_root_path_ + "hier_thru_pin_swap.v"),
      "top",
      true,
      db_.get(),
      sta_.get(),
      &logger_,
      lib_);

  odb::dbITerm* a = block_->findITerm("u/g/A");
  odb::dbITerm* other_drvr = block_->findITerm("r3/Q");
  odb::dbITerm* thru_drvr = block_->findITerm("d2/Z");
  odb::dbModInst* u_inst = block_->findModInst("u");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(other_drvr, nullptr);
  ASSERT_NE(thru_drvr, nullptr);
  ASSERT_NE(u_inst, nullptr);
  odb::dbModITerm* u_a_moditerm = u_inst->findModITerm("a");
  ASSERT_NE(u_a_moditerm, nullptr);
  odb::dbModNet* a_mod = a->getModNet();
  odb::dbNet* other_net = other_drvr->getNet();
  odb::dbNet* thru_net = thru_drvr->getNet();
  odb::dbModNet* thru_mod = thru_drvr->getModNet();
  ASSERT_NE(a_mod, nullptr);
  ASSERT_NE(other_net, nullptr);
  ASSERT_NE(thru_net, nullptr);
  ASSERT_NE(thru_mod, nullptr);
  ASSERT_EQ(a->getNet(), other_net);

  const Net* a_mod_net = db_network_->dbToSta(a_mod);
  PinSet* drvrs = db_network_->drivers(a_mod_net);
  EXPECT_EQ(drvrs, db_network_->drivers(db_network_->dbToSta(other_net)));
  ASSERT_EQ(drvrs->size(), 1);
  EXPECT_TRUE(drvrs->contains(db_network_->dbToSta(other_drvr)));
  // Both flat nets have an entry before the edit.
  ASSERT_EQ(db_network_->drivers(db_network_->dbToSta(thru_net))->size(), 1);

  // Move the module pin u/a and the load below it from n_other to n_thru.
  u_a_moditerm->disconnect();
  a->disconnectDbNet();
  a->connect(thru_net);
  u_a_moditerm->connect(thru_mod);
  ASSERT_EQ(a_mod->findRelatedNet(), thru_net);

  drvrs = db_network_->drivers(a_mod_net);
  EXPECT_EQ(drvrs, db_network_->drivers(db_network_->dbToSta(thru_net)));
  ASSERT_EQ(drvrs->size(), 1);
  EXPECT_TRUE(drvrs->contains(db_network_->dbToSta(thru_drvr)));
  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(other_net))->size(), 1);
  EXPECT_EQ(db_network_->checkAxioms(), 0);
  EXPECT_EQ(sta_->checkSanity(), 0);
}

// Regression for hierarchical CTS (TritonCTS::destroyClockModNet) and partial
// ModNet disconnects: detaching or destroying a dbModNet while a pin's flat
// dbNet stays connected must keep the driver set of the dbNet intact for new
// loads, and the detached dbModNet must report no drivers.
TEST_F(TestDbSta, DisconnectModNetPreservesFlatDriverCacheAndEvictsModNetCache)
{
  block_ = tst::readVerilogAndLink(
      getFilePath(test_root_path_ + "hier_thru_pin_swap.v"),
      "top",
      true,
      db_.get(),
      sta_.get(),
      &logger_,
      lib_);

  odb::dbBTerm* clk_bterm = block_->findBTerm("clk");
  ASSERT_NE(clk_bterm, nullptr);
  Pin* clk_pin = db_network_->dbToSta(clk_bterm);
  PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);
  FloatSeq waveform = {0.0f, 0.05f};
  sta_->makeClock("clk", clk_pins, false, 0.1f, waveform, "", sta_->cmdMode());
  Graph* graph = sta_->ensureGraph();

  auto incoming_wire_edges = [&](odb::dbITerm* iterm) {
    Vertex* v = graph->pinLoadVertex(db_network_->dbToSta(iterm));
    int count = 0;
    if (v) {
      VertexInEdgeIterator iter(v, graph);
      while (iter.hasNext()) {
        if (iter.next()->isWire()) {
          ++count;
        }
      }
    }
    return count;
  };

  // 1. Load-pin dbModNet disconnect evicts mod_net's cached driver without
  // disturbing the flat net's cached driver.
  odb::dbITerm* b = block_->findITerm("u/g/B");
  odb::dbModInst* u_inst = block_->findModInst("u");
  ASSERT_NE(b, nullptr);
  ASSERT_NE(u_inst, nullptr);
  odb::dbModITerm* u_b_moditerm = u_inst->findModITerm("b");
  ASSERT_NE(u_b_moditerm, nullptr);
  odb::dbNet* b_net = b->getNet();
  odb::dbModNet* b_mod = b->getModNet();
  odb::dbModNet* u_b_parent_mod = u_b_moditerm->getModNet();
  ASSERT_NE(b_net, nullptr);
  ASSERT_NE(b_mod, nullptr);
  ASSERT_NE(u_b_parent_mod, nullptr);

  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(b_net))->size(), 1);
  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(b_mod))->size(), 1);

  u_b_moditerm->disconnect();
  b->disconnectDbModNet();
  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(b_net))->size(), 1);
  EXPECT_TRUE(db_network_->drivers(db_network_->dbToSta(b_mod))->empty());

  b->connect(b_mod);
  u_b_moditerm->connect(u_b_parent_mod);
  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(b_mod))->size(), 1);
  EXPECT_EQ(db_network_->checkAxioms(), 0);
  EXPECT_EQ(sta_->checkSanity(), 0);

  // 2. Destroying the root clock dbModNet while leaving the BTerm on its flat
  // dbNet (as TritonCTS::destroyClockModNet does) must not poison drivers(clk)
  // when inserting a root clock buffer on clk_net.
  odb::dbNet* clk_net = clk_bterm->getNet();
  odb::dbModNet* clk_mod = clk_bterm->getModNet();
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(clk_mod, nullptr);
  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(clk_net))->size(), 1);

  std::vector<odb::dbITerm*> clk_sinks;
  for (odb::dbITerm* iterm : clk_net->getITerms()) {
    if (iterm->getIoType() == odb::dbIoType::INPUT) {
      clk_sinks.push_back(iterm);
    }
  }
  for (odb::dbITerm* sink : clk_sinks) {
    sink->disconnect();
  }
  odb::dbModNet::destroy(clk_mod);
  ASSERT_EQ(clk_bterm->getNet(), clk_net);
  ASSERT_EQ(clk_bterm->getModNet(), nullptr);

  LibertyCell* buf_cell = db_network_->findLibertyCell("CLKBUF_X1");
  ASSERT_NE(buf_cell, nullptr);
  Instance* root_buf = sta_->makeInstance(
      "clkbuf_0_clk", buf_cell, db_network_->topInstance());
  ASSERT_NE(root_buf, nullptr);
  odb::dbInst* root_buf_db = nullptr;
  odb::dbModInst* unused_mod_inst = nullptr;
  db_network_->staToDb(root_buf, root_buf_db, unused_mod_inst);
  ASSERT_NE(root_buf_db, nullptr);
  odb::dbITerm* buf_in = root_buf_db->findITerm("A");
  ASSERT_NE(buf_in, nullptr);
  buf_in->connect(clk_net);

  EXPECT_EQ(db_network_->drivers(db_network_->dbToSta(clk_net))->size(), 1);
  EXPECT_EQ(incoming_wire_edges(buf_in), 1);
  EXPECT_EQ(sta_->checkSanity(), 0);
}

TEST_F(TestDbSta, ReadDbClearsStaleLefAndLibertyLinks)
{
  const std::string initial_lef_lib_name = lib_->getName();
  LibertyLibrary* bus_lib = readLiberty(test_root_path_ + "bus1.lib");
  ASSERT_NE(bus_lib, nullptr);

  LibertyCell* buf1_cell = db_network_->findLibertyCell("BUF_X1");
  LibertyCell* buf2_cell = db_network_->findLibertyCell("BUF_X2");
  LibertyCell* inv_cell = db_network_->findLibertyCell("INV_X1");
  LibertyCell* bus4_cell = db_network_->findLibertyCell("bus4");
  ASSERT_NE(buf1_cell, nullptr);
  ASSERT_NE(buf2_cell, nullptr);
  ASSERT_NE(inv_cell, nullptr);
  ASSERT_NE(bus4_cell, nullptr);

  LibertyLibrary* ng45_liberty = buf1_cell->libertyLibrary();
  ASSERT_NE(ng45_liberty, nullptr);
  const std::string ng45_liberty_name = ng45_liberty->name();

  // Add a LEF library sharing the Liberty library's name and containing a
  // bus-port macro so read_db must clean up both bus-bit extPort links and
  // restore library_map_ for the colliding Liberty library.
  odb::dbLib* colliding_lib = odb::dbLib::create(
      db_.get(), ng45_liberty_name.c_str(), db_->getTech());
  ASSERT_NE(colliding_lib, nullptr);
  odb::dbMaster* bus4_master = odb::dbMaster::create(colliding_lib, "bus4");
  ASSERT_NE(bus4_master, nullptr);
  odb::dbMTerm::create(
      bus4_master, "clk", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  for (int i = 0; i < 4; ++i) {
    const std::string in_name = "in[" + std::to_string(i) + "]";
    const std::string out_name = "out[" + std::to_string(i) + "]";
    odb::dbMTerm::create(bus4_master,
                         in_name.c_str(),
                         odb::dbIoType::INPUT,
                         odb::dbSigType::SIGNAL);
    odb::dbMTerm::create(bus4_master,
                         out_name.c_str(),
                         odb::dbIoType::OUTPUT,
                         odb::dbSigType::SIGNAL);
  }
  bus4_master->setFrozen();
  db_network_->readLefAfter(colliding_lib);

  // Preconditions before read_db: all four Liberty cells and their ports are
  // linked to the pre-loaded LEF masters/mterms.
  ASSERT_NE(db_network_->staToDb(buf1_cell), nullptr);
  ASSERT_NE(db_network_->staToDb(buf2_cell), nullptr);
  ASSERT_NE(db_network_->staToDb(inv_cell), nullptr);
  ASSERT_NE(db_network_->staToDb(bus4_cell), nullptr);
  ASSERT_NE(db_network_->staToDb(inv_cell->findLibertyPort("A")), nullptr);
  ASSERT_NE(db_network_->staToDb(bus4_cell->findLibertyPort("in[0]")), nullptr);
  ASSERT_FALSE(buf1_cell->dontUse());
  ASSERT_FALSE(inv_cell->dontUse());
  ASSERT_FALSE(bus4_cell->dontUse());

  // User-configured dont_use on a cell present in the reloaded DB must survive.
  buf2_cell->setDontUse(true);
  ASSERT_TRUE(buf2_cell->dontUse());

  // Build and serialize a database containing only a subset of masters
  // (BUF_X1 and BUF_X2, omitting INV_X1 and bus4).
  auto make_buf_master = [](odb::dbLib* target_lib, const char* name) {
    odb::dbMaster* master = odb::dbMaster::create(target_lib, name);
    master->setWidth(1000);
    master->setHeight(1000);
    master->setType(odb::dbMasterType::CORE);
    odb::dbMTerm::create(
        master, "A", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
    odb::dbMTerm::create(
        master, "Z", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
    master->setFrozen();
    return master;
  };

  std::stringstream stream;
  {
    std::unique_ptr<odb::dbDatabase, decltype(&odb::dbDatabase::destroy)>
        subset_db(odb::dbDatabase::create(), &odb::dbDatabase::destroy);
    odb::dbTech* subset_tech = odb::dbTech::create(subset_db.get(), "subset");
    odb::dbLib* subset_lib
        = odb::dbLib::create(subset_db.get(), "subset_lib", subset_tech);
    odb::dbMaster* subset_buf1 = make_buf_master(subset_lib, "BUF_X1");
    make_buf_master(subset_lib, "BUF_X2");

    odb::dbChip* subset_chip
        = odb::dbChip::create(subset_db.get(), subset_tech);
    odb::dbBlock* subset_block = odb::dbBlock::create(subset_chip, "top");
    odb::dbNet* in_net = odb::dbNet::create(subset_block, "in");
    odb::dbNet* out_net = odb::dbNet::create(subset_block, "out");
    odb::dbBTerm* in_bterm = odb::dbBTerm::create(in_net, "in");
    in_bterm->setIoType(odb::dbIoType::INPUT);
    odb::dbBTerm* out_bterm = odb::dbBTerm::create(out_net, "out");
    out_bterm->setIoType(odb::dbIoType::OUTPUT);
    odb::dbInst* u1 = odb::dbInst::create(subset_block, subset_buf1, "u1");
    u1->findITerm("A")->connect(in_net);
    u1->findITerm("Z")->connect(out_net);

    subset_db->write(stream);
  }

  // Reloading the database replaces dbLib/dbMaster/dbMTerm tables and must
  // clear all stale concrete libraries and Liberty external pointers.
  db_->read(stream);

  auto expect_all_ports_unlinked = [&](LibertyCell* cell) {
    EXPECT_EQ(db_network_->staToDb(cell), nullptr);
    LibertyCellPortIterator port_iter(cell);
    while (port_iter.hasNext()) {
      EXPECT_EQ(db_network_->staToDb(port_iter.next()), nullptr);
    }
    LibertyCellPortBitIterator bit_iter(cell);
    while (bit_iter.hasNext()) {
      EXPECT_EQ(db_network_->staToDb(bit_iter.next()), nullptr);
    }
  };

  // Liberty cells missing from the loaded DB must have no dangling pointers
  // and must be flagged dont-use by checkLibertyCellsWithoutLef().
  expect_all_ports_unlinked(inv_cell);
  EXPECT_TRUE(inv_cell->dontUse());
  expect_all_ports_unlinked(bus4_cell);
  EXPECT_TRUE(bus4_cell->dontUse());

  // Liberty cells present in the loaded DB must point to the newly loaded
  // masters/mterms, with user dont_use preserved.
  odb::dbMaster* new_buf1 = db_->findMaster("BUF_X1");
  odb::dbMaster* new_buf2 = db_->findMaster("BUF_X2");
  ASSERT_NE(new_buf1, nullptr);
  ASSERT_NE(new_buf2, nullptr);
  EXPECT_EQ(db_network_->staToDb(buf1_cell), new_buf1);
  EXPECT_EQ(db_network_->staToDb(buf1_cell->findLibertyPort("A")),
            new_buf1->findMTerm("A"));
  EXPECT_EQ(db_network_->staToDb(buf1_cell->findLibertyPort("Z")),
            new_buf1->findMTerm("Z"));
  EXPECT_FALSE(buf1_cell->dontUse());
  EXPECT_EQ(db_network_->staToDb(buf2_cell), new_buf2);
  EXPECT_TRUE(buf2_cell->dontUse());

  // Stale non-liberty concrete libraries must be gone, the new DB library
  // registered, and Liberty lookup by name must still succeed after removing
  // the colliding non-liberty library.
  EXPECT_EQ(db_network_->findLibrary(initial_lef_lib_name), nullptr);
  EXPECT_NE(db_network_->findLibrary("subset_lib"), nullptr);
  EXPECT_EQ(db_network_->findLiberty(ng45_liberty_name), ng45_liberty);

  // Restored netlist is linked and consistent.
  ASSERT_NE(db_->getChip(), nullptr);
  EXPECT_EQ(db_network_->block(), db_->getChip()->getBlock());
  EXPECT_NE(db_network_->findInstance("u1"), nullptr);
  EXPECT_EQ(db_network_->checkAxioms(), 0);
}

TEST_F(TestDbSta, ReadDbWithoutChipRebuildsLibLinks)
{
  const std::string initial_lef_lib_name = lib_->getName();
  LibertyCell* buf1_cell = db_network_->findLibertyCell("BUF_X1");
  LibertyCell* inv_cell = db_network_->findLibertyCell("INV_X1");
  ASSERT_NE(buf1_cell, nullptr);
  ASSERT_NE(inv_cell, nullptr);
  ASSERT_NE(db_network_->staToDb(inv_cell), nullptr);

  std::stringstream stream;
  {
    std::unique_ptr<odb::dbDatabase, decltype(&odb::dbDatabase::destroy)>
        lef_only_db(odb::dbDatabase::create(), &odb::dbDatabase::destroy);
    odb::dbTech* tech = odb::dbTech::create(lef_only_db.get(), "lef_only");
    odb::dbLib* lib
        = odb::dbLib::create(lef_only_db.get(), "lef_only_lib", tech);
    odb::dbMaster* master = odb::dbMaster::create(lib, "BUF_X1");
    odb::dbMTerm::create(
        master, "A", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
    odb::dbMTerm::create(
        master, "Z", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
    master->setFrozen();
    lef_only_db->write(stream);
  }

  db_->read(stream);

  EXPECT_EQ(db_network_->block(), nullptr);
  EXPECT_EQ(db_network_->staToDb(inv_cell), nullptr);
  EXPECT_EQ(db_network_->staToDb(inv_cell->findLibertyPort("A")), nullptr);

  odb::dbMaster* new_buf1 = db_->findMaster("BUF_X1");
  ASSERT_NE(new_buf1, nullptr);
  EXPECT_EQ(db_network_->staToDb(buf1_cell), new_buf1);
  EXPECT_EQ(db_network_->staToDb(buf1_cell->findLibertyPort("A")),
            new_buf1->findMTerm("A"));
  EXPECT_EQ(db_network_->staToDb(buf1_cell->findLibertyPort("Z")),
            new_buf1->findMTerm("Z"));
  EXPECT_EQ(db_network_->findLibrary(initial_lef_lib_name), nullptr);
  EXPECT_NE(db_network_->findLibrary("lef_only_lib"), nullptr);
}

// clear() deletes the concrete libraries, so it must also drop the handles
// into them and the block they were built from.
TEST_F(TestDbSta, ClearResetsDbState)
{
  readVerilogAndSetup("TestDbSta_0.v");
  ASSERT_NE(db_network_->block(), nullptr);
  ASSERT_TRUE(db_network_->isLinked());

  sta_->clear();
  db_network_->clear();

  EXPECT_EQ(db_network_->block(), nullptr);
  EXPECT_FALSE(db_network_->isLinked());
}

TEST_F(TestDbSta, ActivityHelpers)
{
  const std::string verilog_path = testing::TempDir() + "/activity_dbsta.v";
  {
    std::ofstream v(verilog_path);
    v << R"(
module top (
  input [1:0] bus_in,
  input scalar_in,
  output [2:0] out
);
  BUF_X1 u0 (.A(bus_in[0]), .Z(out[0]));
  BUF_X1 u1 (.A(bus_in[1]), .Z(out[1]));
  BUF_X1 u2 (.A(scalar_in), .Z(out[2]));
endmodule
)";
  }

  block_ = tst::readVerilogAndLink(
      verilog_path, "top", false, db_.get(), sta_.get(), &logger_, lib_);
  ASSERT_NE(block_, nullptr);

  Pin* bus0 = db_network_->dbToSta(block_->findBTerm("bus_in[0]"));
  Pin* bus1 = db_network_->dbToSta(block_->findBTerm("bus_in[1]"));
  Pin* u0_out = db_network_->dbToSta(block_->findITerm("u0/Z"));
  Pin* u1_out = db_network_->dbToSta(block_->findITerm("u1/Z"));
  Pin* u2_out = db_network_->dbToSta(block_->findITerm("u2/Z"));
  ASSERT_NE(bus0, nullptr);
  ASSERT_NE(bus1, nullptr);
  ASSERT_NE(u0_out, nullptr);
  ASSERT_NE(u1_out, nullptr);
  ASSERT_NE(u2_out, nullptr);
  auto activity
      = [this](const Pin* pin) { return sta_->userActivity(pin).value(); };

  sta_->setUserActivity(bus0,
                        PwrActivity(1.0e8f, 0.75f, PwrActivityOrigin::saif));
  sta_->setUserActivity(u1_out,
                        PwrActivity(1.5e8f, 0.35f, PwrActivityOrigin::user));

  // copyUserActivity(overwrite=false) fills a pin without activity and
  // keeps the explicit activity a pin already has.
  sta_->copyUserActivity(u1_out, u0_out, /*overwrite=*/false);
  ASSERT_TRUE(sta_->userActivity(u0_out).has_value());
  EXPECT_EQ(activity(u0_out).origin(), PwrActivityOrigin::user);
  EXPECT_NEAR(activity(u0_out).duty(), 0.35f, 1e-4f);
  sta_->copyUserActivity(bus0, u0_out, /*overwrite=*/false);
  EXPECT_EQ(activity(u0_out).origin(), PwrActivityOrigin::user);
  EXPECT_NEAR(activity(u0_out).duty(), 0.35f, 1e-4f);

  // The default copy overwrites explicit activity.
  sta_->copyUserActivity(bus0, u1_out);
  EXPECT_EQ(activity(u1_out).origin(), PwrActivityOrigin::saif);
  EXPECT_NEAR(activity(u1_out).duty(), 0.75f, 1e-4f);

  // The dbITerm copy used by mbff and scan_replace.
  sta_->copyUserActivity(block_->findITerm("u0/Z"), block_->findITerm("u2/Z"));
  ASSERT_TRUE(sta_->userActivity(u2_out).has_value());
  EXPECT_EQ(activity(u2_out).origin(), PwrActivityOrigin::user);
  EXPECT_NEAR(activity(u2_out).duty(), 0.35f, 1e-4f);

  // Two explicit annotations trade places.
  sta_->swapUserActivity(u1_out, u2_out);
  EXPECT_EQ(activity(u1_out).origin(), PwrActivityOrigin::user);
  EXPECT_NEAR(activity(u1_out).duty(), 0.35f, 1e-4f);
  EXPECT_EQ(activity(u2_out).origin(), PwrActivityOrigin::saif);
  EXPECT_NEAR(activity(u2_out).duty(), 0.75f, 1e-4f);

  // Null pins are ignored: a swap keeps the other pin's activity, and a copy
  // adds no null entry.
  sta_->swapUserActivity(u1_out, nullptr);
  ASSERT_TRUE(sta_->userActivity(u1_out).has_value());
  EXPECT_EQ(activity(u1_out).origin(), PwrActivityOrigin::user);
  sta_->copyUserActivity(u1_out, nullptr);
  EXPECT_FALSE(sta_->userActivity(nullptr).has_value());

  // Swapping with a pin without activity moves the annotation.
  sta_->swapUserActivity(u0_out, bus1);
  EXPECT_FALSE(sta_->userActivity(u0_out).has_value());
  ASSERT_TRUE(sta_->userActivity(bus1).has_value());
  EXPECT_EQ(activity(bus1).origin(), PwrActivityOrigin::user);

#ifdef STA_OPENROAD_FORK
  // Only the OpenROAD fork caches ActivitySim results.
  Pin* scalar = db_network_->dbToSta(block_->findBTerm("scalar_in"));
  ASSERT_NE(scalar, nullptr);
  sta_->setUserActivity(
      u0_out, PwrActivity(2.0e7f, 0.10f, PwrActivityOrigin::simulation));
  sta_->setUserActivity(
      u1_out, PwrActivity(9.0e7f, 0.90f, PwrActivityOrigin::simulation));

  // copyUserActivity(overwrite=false) never copies a simulation entry, not
  // even onto a port, and lets explicit activity replace one.
  sta_->copyUserActivity(u1_out, scalar, /*overwrite=*/false);
  EXPECT_FALSE(sta_->userActivity(scalar).has_value());
  sta_->copyUserActivity(u1_out, u0_out, /*overwrite=*/false);
  EXPECT_EQ(activity(u0_out).origin(), PwrActivityOrigin::simulation);
  EXPECT_NEAR(activity(u0_out).duty(), 0.10f, 1e-4f);
  sta_->copyUserActivity(u2_out, u0_out, /*overwrite=*/false);
  EXPECT_EQ(activity(u0_out).origin(), PwrActivityOrigin::saif);
  EXPECT_NEAR(activity(u0_out).duty(), 0.75f, 1e-4f);

  // swapUserActivity moves the explicit annotation and does not move the
  // simulation entry onto the other pin.
  sta_->swapUserActivity(u0_out, u1_out);
  EXPECT_FALSE(sta_->userActivity(u0_out).has_value());
  EXPECT_EQ(activity(u1_out).origin(), PwrActivityOrigin::saif);
  EXPECT_NEAR(activity(u1_out).duty(), 0.75f, 1e-4f);
#endif
}

TEST_F(TestDbSta, BTermDestroyClearsUserActivity)
{
  const std::string verilog_path = testing::TempDir() + "/activity_bterm.v";
  {
    std::ofstream v(verilog_path);
    v << R"(
module top (
  input a,
  output y
);
  BUF_X1 u0 (.A(a), .Z(y));
endmodule
)";
  }

  block_ = tst::readVerilogAndLink(
      verilog_path, "top", false, db_.get(), sta_.get(), &logger_, lib_);
  ASSERT_NE(block_, nullptr);

  // Destroying a dbBTerm deletes its OpenSTA pin, which drops its activity
  // and its driver vertex from the cached driver list.
  odb::dbBTerm* bterm = block_->findBTerm("a");
  ASSERT_NE(bterm, nullptr);
  Pin* pin = db_network_->dbToSta(bterm);
  sta_->setUserActivity(pin,
                        PwrActivity(2.0e8f, 0.50f, PwrActivityOrigin::saif));
  ASSERT_TRUE(sta_->userActivity(pin).has_value());
  sta_->ensureGraph();
  const size_t drvr_count = sta_->levelizedDrvrVertices().size();
  odb::dbBTerm::destroy(bterm);
  EXPECT_FALSE(sta_->userActivity(pin).has_value());
  EXPECT_EQ(sta_->levelizedDrvrVertices().size(), drvr_count - 1);
}

TEST_F(TestDbSta, ActivityJournalRestoresChangedAndDeletedPins)
{
  const std::string verilog_path = testing::TempDir() + "/activity_journal.v";
  {
    std::ofstream v(verilog_path);
    v << R"(
module top (
  input a,
  input b,
  output y,
  output z
);
  BUF_X1 u0 (.A(a), .Z(y));
  BUF_X1 u1 (.A(b), .Z(z));
endmodule
)";
  }

  block_ = tst::readVerilogAndLink(
      verilog_path, "top", false, db_.get(), sta_.get(), &logger_, lib_);
  ASSERT_NE(block_, nullptr);
  auto pin = [this](const char* name) -> Pin* {
    odb::dbITerm* iterm = block_->findITerm(name);
    return iterm ? db_network_->dbToSta(iterm) : nullptr;
  };
  const PwrActivity saif(1.0e8f, 0.75f, PwrActivityOrigin::saif);
  const PwrActivity user(2.0e8f, 0.25f, PwrActivityOrigin::user);
  const PwrActivity changed(3.0e8f, 0.50f, PwrActivityOrigin::user);
  sta_->setUserActivity(pin("u0/Z"), saif);
  sta_->setUserActivity(pin("u1/Z"), user);

  // Change u1/Z in the outer journal, delete u0 in a nested journal that
  // commits into the outer one, then undo the outer journal.
  odb::dbDatabase::beginEco(block_);
  sta_->beginActivityJournal();
  sta_->setUserActivity(pin("u1/Z"), changed);
  odb::dbDatabase::beginEco(block_);
  sta_->beginActivityJournal();
  odb::dbInst* u0 = block_->findInst("u0");
  ASSERT_NE(u0, nullptr);
  for (odb::dbITerm* iterm : u0->getITerms()) {
    iterm->disconnect();
  }
  odb::dbInst::destroy(u0);
  odb::dbDatabase::commitEco(block_);
  sta_->commitActivityJournal();
  odb::dbDatabase::undoEco(block_);
  sta_->restoreActivityJournal();

  // undoEco recreates u0 with new pins; the journal puts its activity back.
  ASSERT_NE(pin("u0/Z"), nullptr);
  const std::optional<PwrActivity> u0_act = sta_->userActivity(pin("u0/Z"));
  ASSERT_TRUE(u0_act.has_value());
  EXPECT_EQ(u0_act->origin(), PwrActivityOrigin::saif);
  EXPECT_FLOAT_EQ(u0_act->density(), 1.0e8f);
  EXPECT_FLOAT_EQ(u0_act->duty(), 0.75f);
  const std::optional<PwrActivity> u1_act = sta_->userActivity(pin("u1/Z"));
  ASSERT_TRUE(u1_act.has_value());
  EXPECT_EQ(u1_act->origin(), PwrActivityOrigin::user);
  EXPECT_FLOAT_EQ(u1_act->density(), 2.0e8f);
  EXPECT_FLOAT_EQ(u1_act->duty(), 0.25f);

  // Activity set on an unannotated pin inside the journal is removed on undo.
  odb::dbDatabase::beginEco(block_);
  sta_->beginActivityJournal();
  sta_->setUserActivity(pin("u1/A"), changed);
  odb::dbDatabase::undoEco(block_);
  sta_->restoreActivityJournal();
  EXPECT_FALSE(sta_->userActivity(pin("u1/A")).has_value());
#ifdef STA_OPENROAD_FORK
  // A simulation entry copied onto an unannotated pin inside the journal is
  // removed on undo.
  sta_->setUserActivity(
      pin("u0/A"), PwrActivity(5.0e7f, 0.50f, PwrActivityOrigin::simulation));
  odb::dbDatabase::beginEco(block_);
  sta_->beginActivityJournal();
  sta_->copyUserActivity(pin("u0/A"), pin("u1/A"));
  ASSERT_TRUE(sta_->userActivity(pin("u1/A")).has_value());
  odb::dbDatabase::undoEco(block_);
  sta_->restoreActivityJournal();
  EXPECT_FALSE(sta_->userActivity(pin("u1/A")).has_value());
#endif
}

TEST_F(TestDbSta, ActivityJournalRestoresHierarchicalLeafPins)
{
  const std::string verilog_path
      = testing::TempDir() + "/activity_journal_hier.v";
  {
    std::ofstream v(verilog_path);
    v << R"(
module child (
  input a,
  output y
);
  BUF_X1 u0 (.A(a), .Z(y));
endmodule

module top (
  input a,
  output y
);
  child c0 (.a(a), .y(y));
endmodule
)";
  }

  block_ = tst::readVerilogAndLink(
      verilog_path, "top", true, db_.get(), sta_.get(), &logger_, lib_);
  ASSERT_NE(block_, nullptr);
  odb::dbModInst* c0 = block_->getTopModule()->findModInst("c0");
  ASSERT_NE(c0, nullptr);
  Pin* leaf_out = db_network_->dbToSta(block_->findITerm("c0/u0/Z"));
  ASSERT_NE(leaf_out, nullptr);
  sta_->setUserActivity(leaf_out,
                        PwrActivity(1.0e8f, 0.75f, PwrActivityOrigin::saif));

  // Destroying a hierarchical instance deletes the OpenSTA pins of its leaf
  // instances; undoing it must bring their activity back.
  odb::dbDatabase::beginEco(block_);
  sta_->beginActivityJournal();
  odb::dbModInst::destroy(c0);
  odb::dbDatabase::undoEco(block_);
  sta_->restoreActivityJournal();

  const std::optional<PwrActivity> act
      = sta_->userActivity(db_network_->dbToSta(block_->findITerm("c0/u0/Z")));
  ASSERT_TRUE(act.has_value());
  EXPECT_EQ(act->origin(), PwrActivityOrigin::saif);
  EXPECT_FLOAT_EQ(act->duty(), 0.75f);
}

}  // namespace sta
