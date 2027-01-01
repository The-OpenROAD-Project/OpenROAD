// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <sstream>
#include <stdexcept>
#include <string>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

// A dbModNet stores its flat net.  These tests follow the stored net through
// the edits that change it.
class ModNetFlatNetFixture : public SimpleDbFixture
{
 protected:
  ModNetFlatNetFixture()
  {
    createSimpleDB();
    block_ = db_->getChip()->getBlock();
    top_ = block_->getTopModule();
    child_ = dbModule::create(block_, "child");
    child_inst_ = dbModInst::create(top_, child_, "u");

    // A flat net and its hierarchical net in the top module, with one pin.
    net_ = dbNet::create(block_, "n");
    mod_net_ = dbModNet::create(top_, "n");
    pin_ = makePin(top_, "first");
    pin_->connect(net_, mod_net_);
  }

  // The "a" pin of a new instance in module.
  dbITerm* makePin(dbModule* module, const std::string& name)
  {
    dbMaster* master = db_->findLib("lib1")->findMaster("and2");
    dbInst* inst = dbInst::create(block_, master, name.c_str(), false, module);
    return inst->findITerm("a");
  }

  // A hierarchical net in the child module that the port "p" ties to the
  // net of the top module.  It has no leaf pin.
  dbModNet* makeChildNetTiedToTopNet()
  {
    dbModBTerm* port = dbModBTerm::create(child_, "p");
    child_inst_pin_ = dbModITerm::create(child_inst_, "p", port);
    dbModNet* child_mod_net = dbModNet::create(child_, "p");
    port->connect(child_mod_net);
    child_inst_pin_->connect(mod_net_);
    return child_mod_net;
  }

  // Ties the net of the child module to top_mod_net as well, through the
  // port "q".
  void tieChildNetTo(dbModNet* child_mod_net, dbModNet* top_mod_net)
  {
    dbModBTerm* port = dbModBTerm::create(child_, "q");
    dbModITerm* inst_pin = dbModITerm::create(child_inst_, "q", port);
    port->connect(child_mod_net);
    inst_pin->connect(top_mod_net);
  }

  dbBlock* block_;
  dbModule* top_;
  dbModule* child_;
  dbModInst* child_inst_;
  dbModITerm* child_inst_pin_ = nullptr;
  dbNet* net_;
  dbModNet* mod_net_;
  dbITerm* pin_;
};

TEST_F(ModNetFlatNetFixture, NewHierNetHasNone)
{
  EXPECT_EQ(dbModNet::create(top_, "other")->findRelatedNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, PinOnBothNetsSetsIt)
{
  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, FlatConnectOfAPinOnTheHierNetSetsIt)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(other_mod_net);
  ASSERT_EQ(other_mod_net->findRelatedNet(), nullptr);

  pin->connect(other);

  EXPECT_EQ(other_mod_net->findRelatedNet(), other);
}

TEST_F(ModNetFlatNetFixture, HierNetCreatedForAFlatNetStoresIt)
{
  dbNet* other = dbNet::create(block_, "other");

  dbModNet* other_mod_net = dbModNet::create(top_, other);

  EXPECT_EQ(other_mod_net->getParent(), top_);
  EXPECT_EQ(other_mod_net->getName(), "other");
  EXPECT_EQ(other_mod_net->findRelatedNet(), other);
  other->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, HierNetCreatedForAFlatNetHasItsBaseName)
{
  dbNet* other = dbNet::create(block_, "u/other");

  dbModNet* other_mod_net = dbModNet::create(child_, other);

  EXPECT_EQ(other_mod_net->getName(), "other");
}

TEST_F(ModNetFlatNetFixture, FlatConnectJoinsTheHierNetCreatedForTheFlatNet)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, other);
  dbITerm* pin = makePin(top_, "i");

  pin->connect(other);

  EXPECT_EQ(pin->getNet(), other);
  EXPECT_EQ(pin->getModNet(), other_mod_net);
  other->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, HierNetIsNotCreatedForAFlatNetWithAPin)
{
  dbNet* other = dbNet::create(block_, "other");
  makePin(top_, "i")->connect(other);

  EXPECT_THROW(dbModNet::create(top_, other), std::runtime_error);

  EXPECT_EQ(top_->getModNet("other"), nullptr);
}

TEST_F(ModNetFlatNetFixture, HierNetIsNotCreatedForAFlatNetThatHasOne)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* mod_net = dbModNet::create(top_, other);

  EXPECT_THROW(dbModNet::create(child_, other), std::runtime_error);

  EXPECT_EQ(child_->getModNet("other"), nullptr);
  EXPECT_EQ(mod_net->findRelatedNet(), other);
}

TEST_F(ModNetFlatNetFixture, UndoRemovesAHierNetCreatedForAFlatNet)
{
  dbITerm* pin = makePin(top_, "i");

  dbDatabase::beginEco(block_);
  dbNet* other = dbNet::create(block_, "other");
  dbModNet::create(top_, other);
  pin->connect(other);
  dbDatabase::endEco(block_);
  ASSERT_NE(pin->getModNet(), nullptr);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(block_->findNet("other"), nullptr);
  EXPECT_EQ(top_->getModNet("other"), nullptr);
  EXPECT_EQ(pin->getNet(), nullptr);
  EXPECT_EQ(pin->getModNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, FlatConnectJoinsTheHierNetOfTheModule)
{
  dbITerm* pin = makePin(top_, "i");

  pin->connect(net_);

  EXPECT_EQ(pin->getNet(), net_);
  EXPECT_EQ(pin->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, FlatConnectOfAPortJoinsTheHierNetOfTheTopModule)
{
  dbBTerm* port = dbBTerm::create(dbNet::create(block_, "other"), "port");

  port->connect(net_);

  EXPECT_EQ(port->getNet(), net_);
  EXPECT_EQ(port->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, FlatConnectJoinsNoHierNetOfAnotherModule)
{
  dbITerm* pin = makePin(child_, "u/i");

  pin->connect(net_);

  EXPECT_EQ(pin->getNet(), net_);
  EXPECT_EQ(pin->getModNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, FlatConnectJoinsTheOldestHierNetOfTheModule)
{
  // A feed-through of the child ties a second net of the top module to the
  // flat net.
  dbModNet* second_mod_net = dbModNet::create(top_, "second");
  tieChildNetTo(makeChildNetTiedToTopNet(), second_mod_net);
  ASSERT_EQ(second_mod_net->findRelatedNet(), net_);
  dbITerm* pin = makePin(top_, "i");

  pin->connect(net_);

  EXPECT_EQ(pin->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, FlatConnectKeepsAHierNetOfTheFlatNet)
{
  dbModNet* second_mod_net = dbModNet::create(top_, "second");
  tieChildNetTo(makeChildNetTiedToTopNet(), second_mod_net);
  dbITerm* pin = makePin(top_, "i");
  pin->connect(second_mod_net);
  pin->disconnectDbNet();

  pin->connect(net_);

  EXPECT_EQ(pin->getNet(), net_);
  EXPECT_EQ(pin->getModNet(), second_mod_net);
}

TEST_F(ModNetFlatNetFixture, FlatConnectToAnotherNetTakesItsHierNet)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  makePin(top_, "i")->connect(other, other_mod_net);
  dbITerm* second_pin = makePin(top_, "second");
  second_pin->connect(net_, mod_net_);

  pin_->connect(other);

  EXPECT_EQ(pin_->getNet(), other);
  EXPECT_EQ(pin_->getModNet(), other_mod_net);
  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
  EXPECT_EQ(other_mod_net->findRelatedNet(), other);
  net_->checkSanityModNetConsistency();
  other->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, FlatConnectToANetWithNoHierNetLeavesTheHierNet)
{
  dbITerm* second_pin = makePin(top_, "second");
  second_pin->connect(net_, mod_net_);
  dbNet* other = dbNet::create(block_, "other");

  pin_->connect(other);

  EXPECT_EQ(pin_->getNet(), other);
  EXPECT_EQ(pin_->getModNet(), nullptr);
  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
  net_->checkSanityModNetConsistency();
  other->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, UndoOfAFlatConnectRestoresTheHierNet)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  makePin(top_, "i")->connect(other, other_mod_net);

  dbDatabase::beginEco(block_);
  pin_->connect(other);
  dbDatabase::endEco(block_);
  ASSERT_EQ(pin_->getModNet(), other_mod_net);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(pin_->getNet(), net_);
  EXPECT_EQ(pin_->getModNet(), mod_net_);
  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
}

// A flat connect that is refused leaves the pin on both of its nets.
TEST_F(ModNetFlatNetFixture, RefusedFlatConnectLeavesBothNets)
{
  dbNet* other = dbNet::create(block_, "other");
  other->setDoNotTouch(true);

  EXPECT_THROW(pin_->connect(other), std::runtime_error);

  EXPECT_EQ(pin_->getNet(), net_);
  EXPECT_EQ(pin_->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, RefusedFlatConnectToANetWithAHierNetLeavesBothNets)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  makePin(top_, "i")->connect(other, other_mod_net);
  other->setDoNotTouch(true);

  EXPECT_THROW(pin_->connect(other), std::runtime_error);

  EXPECT_EQ(pin_->getNet(), net_);
  EXPECT_EQ(pin_->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, RefusedFlatConnectFromADontTouchNetLeavesBothNets)
{
  dbNet* other = dbNet::create(block_, "other");
  net_->setDoNotTouch(true);

  EXPECT_THROW(pin_->connect(other), std::runtime_error);

  EXPECT_EQ(pin_->getNet(), net_);
  EXPECT_EQ(pin_->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, FlatConnectToANetOfAnotherBlockIsRefused)
{
  dbBlock* other_block = dbBlock::create(block_, "other_block");
  // Ids are per block.  The second net has an id that differs from that of
  // the net the pin is on.
  dbNet::create(other_block, "first");
  dbNet* other = dbNet::create(other_block, "other");
  ASSERT_NE(other->getId(), net_->getId());

  EXPECT_THROW(pin_->connect(other), std::runtime_error);

  EXPECT_EQ(pin_->getNet(), net_);
  EXPECT_EQ(pin_->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, RefusedFlatConnectOfAPortLeavesBothNets)
{
  dbBTerm* port = dbBTerm::create(net_, "port");
  ASSERT_EQ(port->getModNet(), mod_net_);
  dbNet* other = dbNet::create(block_, "other");
  net_->setDoNotTouch(true);

  EXPECT_THROW(port->connect(other), std::runtime_error);

  EXPECT_EQ(port->getNet(), net_);
  EXPECT_EQ(port->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, FlatConnectOfAPortToANetOfAnotherBlockIsRefused)
{
  dbBTerm* port = dbBTerm::create(net_, "port");
  dbBlock* other_block = dbBlock::create(block_, "other_block");
  // Ids are per block.  The second net has an id that differs from that of
  // the net the pin is on.
  dbNet::create(other_block, "first");
  dbNet* other = dbNet::create(other_block, "other");
  ASSERT_NE(other->getId(), net_->getId());

  EXPECT_THROW(port->connect(other), std::runtime_error);

  EXPECT_EQ(port->getNet(), net_);
  EXPECT_EQ(port->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, DestroyedPortLeavesTheHierNet)
{
  dbBTerm* port = dbBTerm::create(net_, "port");
  ASSERT_EQ(port->getModNet(), mod_net_);

  dbBTerm::destroy(port);

  EXPECT_TRUE(mod_net_->getBTerms().empty());
}

TEST_F(ModNetFlatNetFixture, PortOfADestroyedFlatNetLeavesTheHierNet)
{
  dbBTerm::create(net_, "port");
  ASSERT_EQ(mod_net_->getBTerms().size(), 1);

  dbNet::destroy(net_);

  EXPECT_TRUE(mod_net_->getBTerms().empty());
}

TEST_F(ModNetFlatNetFixture, KeptWhileAPinIsOnTheHierNet)
{
  pin_->disconnectDbNet();

  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, LostWhenTheLastPinLeaves)
{
  pin_->disconnectDbModNet();

  EXPECT_EQ(mod_net_->findRelatedNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, FollowsThePinsToAnotherFlatNet)
{
  dbNet* other = dbNet::create(block_, "other");

  pin_->connect(other, mod_net_);

  EXPECT_EQ(mod_net_->findRelatedNet(), other);
}

TEST_F(ModNetFlatNetFixture, ReturnsToTheRemainingPinsWhenAMovedPinLeaves)
{
  dbITerm* second_pin = makePin(top_, "second");
  second_pin->connect(net_, mod_net_);
  dbNet* other = dbNet::create(block_, "other");
  // The pin goes to another flat net and then leaves the hierarchical net.
  pin_->connect(other, mod_net_);
  ASSERT_EQ(mod_net_->findRelatedNet(), other);

  pin_->disconnectDbModNet();

  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
  net_->checkSanityModNetConsistency();
  other->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, NetTiedByAModulePinTakesIt)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();

  EXPECT_EQ(child_mod_net->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, NetsTiedBeforeTheFirstPinTakeIt)
{
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  dbModBTerm* port = dbModBTerm::create(child_, "q");
  dbModITerm* inst_pin = dbModITerm::create(child_inst_, "q", port);
  dbModNet* child_mod_net = dbModNet::create(child_, "q");
  port->connect(child_mod_net);
  inst_pin->connect(other_mod_net);
  ASSERT_EQ(child_mod_net->findRelatedNet(), nullptr);

  makePin(top_, "i")->connect(other, other_mod_net);

  EXPECT_EQ(other_mod_net->findRelatedNet(), other);
  EXPECT_EQ(child_mod_net->findRelatedNet(), other);
}

TEST_F(ModNetFlatNetFixture, NetWithNoPinLosesItWhenTheTieIsCut)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();

  child_inst_pin_->disconnect();

  EXPECT_EQ(child_mod_net->findRelatedNet(), nullptr);
  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, NetWithAPinKeepsItWhenTheTieIsCut)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();
  makePin(child_, "u/i")->connect(child_mod_net);

  child_inst_pin_->disconnect();

  EXPECT_EQ(child_mod_net->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, NetsWithNoPinLoseItWhenTheLastPinLeaves)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();

  pin_->disconnect();

  EXPECT_EQ(mod_net_->findRelatedNet(), nullptr);
  EXPECT_EQ(child_mod_net->findRelatedNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, LostWhenTheFlatNetIsDestroyed)
{
  // The pin stays on the hierarchical net, so that net is not cut off.
  pin_->disconnectDbNet();

  dbNet::destroy(net_);

  EXPECT_EQ(mod_net_->findRelatedNet(), nullptr);
  EXPECT_EQ(pin_->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, MovesWithAMergeOfFlatNets)
{
  dbNet* other = dbNet::create(block_, "other");
  // No pin of the hierarchical net is on the flat net that goes away.
  pin_->disconnectDbNet();

  other->mergeNet(net_);

  EXPECT_EQ(mod_net_->findRelatedNet(), other);
}

TEST_F(ModNetFlatNetFixture, DestroyedHierNetLeavesTheFlatNetUsable)
{
  dbModNet* second = dbModNet::create(top_, "second");
  dbITerm* pin = makePin(top_, "i");
  pin->connect(net_, second);

  dbModNet::destroy(mod_net_);
  dbNet::destroy(net_);

  // The destroyed flat net took the pin off `second`, which went with it.
  EXPECT_EQ(top_->getModNet("second"), nullptr);
  EXPECT_EQ(pin->getModNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, UndoOfAMoveRestoresIt)
{
  dbNet* other = dbNet::create(block_, "other");

  dbDatabase::beginEco(block_);
  pin_->connect(other, mod_net_);
  dbDatabase::endEco(block_);
  ASSERT_EQ(mod_net_->findRelatedNet(), other);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, UndoOfADisconnectRestoresItBelowAModulePin)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();

  dbDatabase::beginEco(block_);
  pin_->disconnect();
  dbDatabase::endEco(block_);
  ASSERT_EQ(child_mod_net->findRelatedNet(), nullptr);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
  EXPECT_EQ(child_mod_net->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, UndoOfAFlatNetDestroyRestoresIt)
{
  // The pin stays on the hierarchical net, which then outlives the flat net.
  pin_->disconnectDbNet();
  dbITerm* pin = makePin(top_, "i");
  pin->connect(net_);
  ASSERT_EQ(pin->getModNet(), mod_net_);

  dbDatabase::beginEco(block_);
  dbNet::destroy(net_);
  dbDatabase::endEco(block_);
  ASSERT_EQ(mod_net_->findRelatedNet(), nullptr);
  dbDatabase::undoEco(block_);

  dbNet* restored = block_->findNet("n");
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(mod_net_->findRelatedNet(), restored);
  EXPECT_EQ(pin->getNet(), restored);
  EXPECT_EQ(pin->getModNet(), mod_net_);
}

// A flat net and a hierarchical net with no pin of any kind stay together,
// as when the hierarchical net is created for the flat net.
TEST_F(ModNetFlatNetFixture, KeptWhenTheLastPinLeavesBothNets)
{
  pin_->disconnect();

  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
  net_->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbITerm* pin = makePin(top_, "i");
  pin->connect(net_);
  EXPECT_EQ(pin->getModNet(), mod_net_);
}

TEST_F(ModNetFlatNetFixture, HierNetWithNoPinGoesWithItsFlatNet)
{
  pin_->disconnect();

  dbNet::destroy(net_);

  EXPECT_EQ(top_->getModNet("n"), nullptr);
}

TEST_F(ModNetFlatNetFixture, HierNetGoesWithAFlatNetDestroyedWithItsPins)
{
  dbNet::destroy(net_);

  EXPECT_EQ(top_->getModNet("n"), nullptr);
  EXPECT_EQ(pin_->getNet(), nullptr);
  EXPECT_EQ(pin_->getModNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, HierNetCreatedForAFlatNetGoesWithIt)
{
  dbNet* flat_net = dbNet::create(block_, "made");
  dbModNet::create(top_, flat_net);
  ASSERT_NE(top_->getModNet("made"), nullptr);

  dbNet::destroy(flat_net);

  EXPECT_EQ(top_->getModNet("made"), nullptr);
}

// A module pin is still on the hierarchical net, so it stays.
TEST_F(ModNetFlatNetFixture, HierNetWithAModulePinOutlivesItsFlatNet)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();

  dbNet::destroy(net_);

  EXPECT_EQ(top_->getModNet("n"), mod_net_);
  EXPECT_EQ(mod_net_->findRelatedNet(), nullptr);
  EXPECT_EQ(child_->getModNet("p"), child_mod_net);
  EXPECT_EQ(child_mod_net->findRelatedNet(), nullptr);
}

TEST_F(ModNetFlatNetFixture, UndoOfAFlatNetDestroyRestoresItsHierNet)
{
  dbDatabase::beginEco(block_);
  dbNet::destroy(net_);
  dbDatabase::endEco(block_);
  ASSERT_EQ(top_->getModNet("n"), nullptr);
  dbDatabase::undoEco(block_);

  dbNet* restored = block_->findNet("n");
  ASSERT_NE(restored, nullptr);
  dbModNet* restored_mod_net = top_->getModNet("n");
  ASSERT_NE(restored_mod_net, nullptr);
  EXPECT_EQ(restored_mod_net->findRelatedNet(), restored);
  EXPECT_EQ(pin_->getNet(), restored);
  EXPECT_EQ(pin_->getModNet(), restored_mod_net);
}

// The stored flat net is as it was before the pin joined, whatever the pin
// left behind when the connect was undone.
TEST_F(ModNetFlatNetFixture, UndoOfAConnectLeavesAHierNetCreatedForAFlatNet)
{
  dbNet* flat_net = dbNet::create(block_, "made");
  dbModNet* mod_net = dbModNet::create(top_, flat_net);
  dbITerm* pin = makePin(top_, "i");

  dbDatabase::beginEco(block_);
  pin->connect(flat_net);
  dbDatabase::endEco(block_);
  ASSERT_EQ(pin->getModNet(), mod_net);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(pin->getNet(), nullptr);
  EXPECT_EQ(mod_net->findRelatedNet(), flat_net);
}

TEST_F(ModNetFlatNetFixture, RedoOfAMoveSetsIt)
{
  dbNet* other = dbNet::create(block_, "other");
  const std::string eco_file = testing::TempDir() + "/modnet_flat_net.eco";
  dbDatabase::beginEco(block_);
  pin_->connect(other, mod_net_);
  dbDatabase::writeEco(block_, eco_file.c_str());
  dbDatabase::undoEco(block_);
  ASSERT_EQ(mod_net_->findRelatedNet(), net_);

  dbDatabase::readEco(block_, eco_file.c_str());

  EXPECT_EQ(mod_net_->findRelatedNet(), other);
}

TEST_F(ModNetFlatNetFixture, SurvivesWriteAndRead)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();
  ASSERT_EQ(child_mod_net->findRelatedNet(), net_);

  std::stringstream stream;
  db_->write(stream);
  dbDatabase* db_copy = dbDatabase::create();
  db_copy->read(stream);

  dbBlock* block = db_copy->getChip()->getBlock();
  dbNet* net = block->findNet("n");
  ASSERT_NE(net, nullptr);
  EXPECT_EQ(block->getTopModule()->getModNet("n")->findRelatedNet(), net);
  EXPECT_EQ(block->findModule("child")->getModNet("p")->findRelatedNet(), net);
}

// The check reports a hierarchical net that the pins of a flat net lead to
// and that stores another flat net.
TEST_F(ModNetFlatNetFixture, NetWithNoPinFollowsTheLastPinToAnotherFlatNet)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();
  dbNet* other = dbNet::create(block_, "other");

  pin_->connect(other, mod_net_);

  EXPECT_EQ(mod_net_->findRelatedNet(), other);
  EXPECT_EQ(child_mod_net->findRelatedNet(), other);
  other->checkSanityModNetConsistency();
  net_->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, NetWithNoPinStaysWhileAPinIsOnTheFlatNet)
{
  // The net in the child is a feed-through between two nets of the top
  // module, each with a pin on the flat net.
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();
  dbModNet* second_mod_net = dbModNet::create(top_, "second");
  tieChildNetTo(child_mod_net, second_mod_net);
  dbITerm* second_pin = makePin(top_, "second");
  second_pin->connect(net_, second_mod_net);
  dbNet* other = dbNet::create(block_, "other");

  pin_->connect(other, mod_net_);

  EXPECT_EQ(mod_net_->findRelatedNet(), other);
  EXPECT_EQ(child_mod_net->findRelatedNet(), net_);
  EXPECT_EQ(second_mod_net->findRelatedNet(), net_);

  second_pin->connect(other, second_mod_net);

  EXPECT_EQ(child_mod_net->findRelatedNet(), other);
  EXPECT_EQ(second_mod_net->findRelatedNet(), other);
  other->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, UndoOfAMoveRestoresItOnANetWithNoPin)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();
  dbNet* other = dbNet::create(block_, "other");

  dbDatabase::beginEco(block_);
  pin_->connect(other, mod_net_);
  ASSERT_EQ(child_mod_net->findRelatedNet(), other);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(mod_net_->findRelatedNet(), net_);
  EXPECT_EQ(child_mod_net->findRelatedNet(), net_);
}

TEST_F(ModNetFlatNetFixture, CheckReportsHierNetsThatTieTwoFlatNets)
{
  dbModNet* child_mod_net = makeChildNetTiedToTopNet();
  dbNet* other = dbNet::create(block_, "other");
  dbModNet* other_mod_net = dbModNet::create(top_, "other");
  makePin(top_, "i")->connect(other, other_mod_net);
  net_->checkSanityModNetConsistency();
  other->checkSanityModNetConsistency();
  ASSERT_EQ(logger_.getWarningCount(), 0);

  tieChildNetTo(child_mod_net, other_mod_net);

  EXPECT_EQ(child_mod_net->findRelatedNet(), net_);
  other->checkSanityModNetConsistency();
  EXPECT_GT(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, CheckReportsAStoredNetWithNoPinOnIt)
{
  net_->checkSanityModNetConsistency();
  ASSERT_EQ(logger_.getWarningCount(), 0);

  pin_->disconnectDbNet();

  ASSERT_EQ(mod_net_->findRelatedNet(), net_);
  net_->checkSanityModNetConsistency();
  EXPECT_GT(logger_.getWarningCount(), 0);
}

// In a design with hierarchy a signal net with a pin has a hierarchical net.
TEST_F(ModNetFlatNetFixture, CheckReportsANetWithAPinAndNoHierNet)
{
  db_->setHierarchy(true);
  dbNet* flat_only = dbNet::create(block_, "flat_only");

  flat_only->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);

  makePin(top_, "second")->connect(flat_only);

  flat_only->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 1);
}

TEST_F(ModNetFlatNetFixture, CheckAcceptsASupplyNetWithNoHierNet)
{
  db_->setHierarchy(true);
  dbNet* supply = dbNet::create(block_, "supply");
  supply->setSigType(dbSigType::POWER);
  makePin(top_, "second")->connect(supply);

  supply->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(ModNetFlatNetFixture, CheckAcceptsANetWithNoHierNetWithoutHierarchy)
{
  ASSERT_FALSE(db_->hasHierarchy());
  dbNet* flat_only = dbNet::create(block_, "flat_only");
  makePin(top_, "second")->connect(flat_only);

  flat_only->checkSanityModNetConsistency();
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

}  // namespace
}  // namespace odb
