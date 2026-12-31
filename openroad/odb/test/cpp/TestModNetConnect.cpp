// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

// Records the flat net and the hierarchical net that a pin is on when the
// callback after a flat connect runs, as "<flat net> <hierarchical net>".
class FlatConnectRecorder : public dbBlockCallBackObj
{
 public:
  void inDbITermPostConnect(dbITerm* iterm) override
  {
    record(iterm->getNet(), iterm->getModNet());
  }
  void inDbBTermPostConnect(dbBTerm* bterm) override
  {
    record(bterm->getNet(), bterm->getModNet());
  }

  std::vector<std::string> pairs;

 private:
  void record(dbNet* net, dbModNet* mod_net)
  {
    pairs.push_back(net->getName() + " "
                    + (mod_net ? mod_net->getName() : "none"));
  }
};

// Connecting a pin to a hierarchical net also puts it on the flat net of
// that hierarchical net.
class ModNetConnectFixture : public SimpleDbFixture
{
 protected:
  ModNetConnectFixture()
  {
    createSimpleDB();
    block_ = db_->getChip()->getBlock();
    top_ = block_->getTopModule();
    child_ = dbModule::create(block_, "child");
    child_inst_ = dbModInst::create(top_, child_, "u");

    // A flat net and its hierarchical net in the top module, with one pin.
    net_ = dbNet::create(block_, "n");
    mod_net_ = dbModNet::create(top_, "n");
    first_pin_ = makePin(top_, "first");
    first_pin_->connect(net_, mod_net_);
  }

  // The "a" pin of a new instance in module.
  dbITerm* makePin(dbModule* module, const std::string& name)
  {
    dbMaster* master = db_->findLib("lib1")->findMaster("and2");
    dbInst* inst = dbInst::create(block_, master, name.c_str(), false, module);
    return inst->findITerm("a");
  }

  dbBlock* block_;
  dbModule* top_;
  dbModule* child_;
  dbModInst* child_inst_;
  dbNet* net_;
  dbModNet* mod_net_;
  dbITerm* first_pin_;
};

TEST_F(ModNetConnectFixture, PinWithNoNetJoinsBoth)
{
  dbITerm* pin = makePin(top_, "i");

  pin->connect(mod_net_);

  EXPECT_EQ(pin->getModNet(), mod_net_);
  EXPECT_EQ(pin->getNet(), net_);
}

TEST_F(ModNetConnectFixture, PinMovesFromAnotherFlatNet)
{
  dbNet* other = dbNet::create(block_, "other");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(other);

  pin->connect(mod_net_);

  EXPECT_EQ(pin->getModNet(), mod_net_);
  EXPECT_EQ(pin->getNet(), net_);
  EXPECT_TRUE(other->getITerms().empty());
}

TEST_F(ModNetConnectFixture, PinMovesFromAnotherPairOfNets)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(other, other_mod_net);

  pin->connect(mod_net_);

  EXPECT_EQ(pin->getModNet(), mod_net_);
  EXPECT_EQ(pin->getNet(), net_);
  EXPECT_TRUE(other->getITerms().empty());
  EXPECT_TRUE(other_mod_net->getITerms().empty());
}

TEST_F(ModNetConnectFixture, PinOnTheHierNetAlreadyGetsItsFlatNet)
{
  dbITerm* pin = makePin(top_, "i");
  pin->connect(net_, mod_net_);
  pin->disconnectDbNet();
  ASSERT_EQ(pin->getNet(), nullptr);

  pin->connect(mod_net_);

  EXPECT_EQ(pin->getModNet(), mod_net_);
  EXPECT_EQ(pin->getNet(), net_);
}

TEST_F(ModNetConnectFixture, HierNetWithNoFlatNetTakesThatOfItsFirstPin)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* empty_mod_net = dbModNet::create(top_, "other");
  ASSERT_EQ(empty_mod_net->findRelatedNet(), nullptr);
  dbITerm* pin_on_flat = makePin(top_, "i0");
  pin_on_flat->connect(other);

  pin_on_flat->connect(empty_mod_net);

  EXPECT_EQ(pin_on_flat->getNet(), other);
  EXPECT_EQ(empty_mod_net->findRelatedNet(), other);

  dbITerm* pin = makePin(top_, "i1");
  pin->connect(empty_mod_net);

  EXPECT_EQ(pin->getNet(), other);
}

TEST_F(ModNetConnectFixture, NoFlatNetOnEitherSide)
{
  dbModNet* empty_mod_net = dbModNet::create(top_, "other");
  dbITerm* pin = makePin(top_, "i");

  pin->connect(empty_mod_net);

  EXPECT_EQ(pin->getModNet(), empty_mod_net);
  EXPECT_EQ(pin->getNet(), nullptr);
}

TEST_F(ModNetConnectFixture, FlatNetFoundThroughAModulePort)
{
  // The hierarchical net in the child has no pin yet; its flat net is that
  // of the net above the port.
  dbModBTerm* port = dbModBTerm::create(child_, "p");
  dbModITerm* inst_pin = dbModITerm::create(child_inst_, "p", port);
  inst_pin->connect(mod_net_);
  dbModNet* child_mod_net = dbModNet::create(child_, "p");
  port->connect(child_mod_net);
  ASSERT_EQ(child_mod_net->findRelatedNet(), net_);
  dbITerm* pin = makePin(child_, "u/i");

  pin->connect(child_mod_net);

  EXPECT_EQ(pin->getModNet(), child_mod_net);
  EXPECT_EQ(pin->getNet(), net_);
}

TEST_F(ModNetConnectFixture, PortJoinsFlatNetOfHierNet)
{
  dbNet* port_net = dbNet::create(block_, "port_net");
  dbBTerm* port = dbBTerm::create(port_net, "port");

  port->connect(mod_net_);

  EXPECT_EQ(port->getModNet(), mod_net_);
  EXPECT_EQ(port->getNet(), net_);
  EXPECT_TRUE(port_net->getBTerms().empty());
}

TEST_F(ModNetConnectFixture, FlatConnectCallbackSeesPinOnBothNewNets)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(other, other_mod_net);
  FlatConnectRecorder recorder;
  recorder.addOwner(block_);

  pin->connect(mod_net_);

  recorder.removeOwner();
  EXPECT_THAT(recorder.pairs, testing::ElementsAre("n n"));
}

TEST_F(ModNetConnectFixture, FlatConnectCallbackSeesPortOnBothNewNets)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  dbBTerm* port = dbBTerm::create(other, "port");
  port->connect(other, other_mod_net);
  FlatConnectRecorder recorder;
  recorder.addOwner(block_);

  port->connect(mod_net_);

  recorder.removeOwner();
  EXPECT_THAT(recorder.pairs, testing::ElementsAre("n n"));
}

TEST_F(ModNetConnectFixture, FlatConnectCallbackSeesNewPortOnBothNets)
{
  FlatConnectRecorder recorder;
  recorder.addOwner(block_);

  dbBTerm::create(net_, "port");

  recorder.removeOwner();
  EXPECT_THAT(recorder.pairs, testing::ElementsAre("n n"));
}

TEST_F(ModNetConnectFixture, TwoNetConnectTakesThePairAsGiven)
{
  dbNet* other = dbNet::create(block_, "other");
  dbITerm* pin = makePin(top_, "i");

  pin->connect(other, mod_net_);

  EXPECT_EQ(pin->getModNet(), mod_net_);
  EXPECT_EQ(pin->getNet(), other);
}

TEST_F(ModNetConnectFixture, UndoCoversBothNets)
{
  dbNet* other = dbNet::create(block_, "other");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(other);

  dbDatabase::beginEco(block_);
  pin->connect(mod_net_);
  dbDatabase::endEco(block_);
  ASSERT_EQ(pin->getNet(), net_);
  ASSERT_EQ(pin->getModNet(), mod_net_);

  dbDatabase::undoEco(block_);

  EXPECT_EQ(pin->getNet(), other);
  EXPECT_EQ(pin->getModNet(), nullptr);
}

// Replaying a recorded connect puts the pin back on both nets.
TEST_F(ModNetConnectFixture, RedoCoversBothNets)
{
  dbNet* other = dbNet::create(block_, "other");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(other);
  const std::string eco_file = testing::TempDir() + "/modnet_connect_pin.eco";
  dbDatabase::beginEco(block_);
  pin->connect(mod_net_);
  dbDatabase::writeEco(block_, eco_file.c_str());
  dbDatabase::undoEco(block_);
  ASSERT_EQ(pin->getNet(), other);
  ASSERT_EQ(pin->getModNet(), nullptr);

  dbDatabase::readEco(block_, eco_file.c_str());

  EXPECT_EQ(pin->getNet(), net_);
  EXPECT_EQ(pin->getModNet(), mod_net_);
}

TEST_F(ModNetConnectFixture, RedoCoversBothNetsOfPort)
{
  dbNet* port_net = dbNet::create(block_, "port_net");
  dbBTerm* port = dbBTerm::create(port_net, "port");
  const std::string eco_file = testing::TempDir() + "/modnet_connect_port.eco";
  dbDatabase::beginEco(block_);
  port->connect(mod_net_);
  dbDatabase::writeEco(block_, eco_file.c_str());
  dbDatabase::undoEco(block_);
  ASSERT_EQ(port->getNet(), port_net);
  ASSERT_EQ(port->getModNet(), nullptr);

  dbDatabase::readEco(block_, eco_file.c_str());

  EXPECT_EQ(port->getNet(), net_);
  EXPECT_EQ(port->getModNet(), mod_net_);
}

}  // namespace
}  // namespace odb
