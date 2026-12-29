// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <array>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

// A hierarchical net lists its pins in the order the flat net lists them,
// whatever the order of the connect calls.
class ModNetPinOrderFixture : public SimpleDbFixture
{
 protected:
  ModNetPinOrderFixture()
  {
    createSimpleDB();
    block_ = db_->getChip()->getBlock();
    top_ = block_->getTopModule();
    child_ = dbModule::create(block_, "child");
    dbModInst::create(top_, child_, "u");
  }

  // The "a" pin of a new instance in module.
  dbITerm* makePin(dbModule* module, const std::string& name)
  {
    dbMaster* master = db_->findLib("lib1")->findMaster("and2");
    dbInst* inst = dbInst::create(block_, master, name.c_str(), false, module);
    return inst->findITerm("a");
  }

  // The pins of net that are on mod_net, in the order net lists them.
  static std::vector<dbITerm*> flatOrder(dbNet* net, const dbModNet* mod_net)
  {
    std::vector<dbITerm*> pins;
    for (dbITerm* pin : net->getITerms()) {
      if (pin->getModNet() == mod_net) {
        pins.push_back(pin);
      }
    }
    return pins;
  }

  static std::vector<dbITerm*> hierOrder(dbModNet* mod_net)
  {
    return {mod_net->getITerms().begin(), mod_net->getITerms().end()};
  }

  static std::vector<dbBTerm*> portOrder(dbSet<dbBTerm> ports)
  {
    return {ports.begin(), ports.end()};
  }

  dbBlock* block_;
  dbModule* top_;
  dbModule* child_;
};

TEST_F(ModNetPinOrderFixture, HierNetMadeAfterFlatNet)
{
  dbNet* net = dbNet::create(block_, "n");
  std::array<dbITerm*, 5> pins{};
  for (int i = 0; i < 5; i++) {
    pins[i] = makePin(top_, "i" + std::to_string(i));
    pins[i]->connect(net);
  }

  // The pins join the hierarchical net in an order unrelated to the flat
  // list: first, last, and middle of it, then the rest.
  dbModNet* mod_net = dbModNet::create(top_, "n");
  for (const int i : {4, 0, 2, 3, 1}) {
    pins[i]->connect(mod_net);
    EXPECT_EQ(hierOrder(mod_net), flatOrder(net, mod_net));
  }
  EXPECT_THAT(
      hierOrder(mod_net),
      testing::ElementsAre(pins[4], pins[3], pins[2], pins[1], pins[0]));
}

TEST_F(ModNetPinOrderFixture, FlatReconnectMovesPinInHierList)
{
  dbNet* net = dbNet::create(block_, "n");
  dbModNet* mod_net = dbModNet::create(top_, "n");
  std::array<dbITerm*, 3> pins{};
  for (int i = 0; i < 3; i++) {
    pins[i] = makePin(top_, "i" + std::to_string(i));
    pins[i]->connect(net, mod_net);
  }
  ASSERT_THAT(hierOrder(mod_net),
              testing::ElementsAre(pins[2], pins[1], pins[0]));

  // The pin leaves the flat net only and comes back, which puts it first in
  // the flat list.
  pins[0]->disconnectDbNet();
  pins[0]->connect(net);

  EXPECT_THAT(flatOrder(net, mod_net),
              testing::ElementsAre(pins[0], pins[2], pins[1]));
  EXPECT_EQ(hierOrder(mod_net), flatOrder(net, mod_net));
}

TEST_F(ModNetPinOrderFixture, HierReconnectKeepsFlatPlace)
{
  dbNet* net = dbNet::create(block_, "n");
  dbModNet* mod_net = dbModNet::create(top_, "n");
  std::array<dbITerm*, 3> pins{};
  for (int i = 0; i < 3; i++) {
    pins[i] = makePin(top_, "i" + std::to_string(i));
    pins[i]->connect(net, mod_net);
  }

  // The pin leaves the hierarchical net only and comes back.  The flat list
  // is untouched, so the pin returns to the same place.
  pins[1]->disconnectDbModNet();
  pins[1]->connect(mod_net);

  EXPECT_THAT(hierOrder(mod_net),
              testing::ElementsAre(pins[2], pins[1], pins[0]));
}

TEST_F(ModNetPinOrderFixture, TwoHierNetsOfOneFlatNet)
{
  // The flat list alternates between pins of the two modules.
  dbNet* net = dbNet::create(block_, "n");
  std::array<dbITerm*, 6> pins{};
  for (int i = 0; i < 6; i++) {
    dbModule* module = i % 2 == 0 ? top_ : child_;
    const char* prefix = i % 2 == 0 ? "i" : "u/i";
    pins[i] = makePin(module, prefix + std::to_string(i));
    pins[i]->connect(net);
  }

  dbModNet* top_net = dbModNet::create(top_, "n");
  dbModNet* child_net = dbModNet::create(child_, "n");
  for (const int i : {0, 3, 4, 5, 2, 1}) {
    pins[i]->connect(i % 2 == 0 ? top_net : child_net);
  }

  EXPECT_THAT(hierOrder(top_net),
              testing::ElementsAre(pins[4], pins[2], pins[0]));
  EXPECT_THAT(hierOrder(child_net),
              testing::ElementsAre(pins[5], pins[3], pins[1]));
}

TEST_F(ModNetPinOrderFixture, PinMovesToHierNetWithPinsOfAnotherFlatNet)
{
  // No pin of the hierarchical net is in the flat net of the pin that
  // joins, so there is no neighbor to place it by.
  dbNet* net = dbNet::create(block_, "n");
  dbNet* other_net = dbNet::create(block_, "other");
  dbModNet* mod_net = dbModNet::create(top_, "other");
  std::array<dbITerm*, 3> pins{};
  for (int i = 0; i < 3; i++) {
    pins[i] = makePin(top_, "i" + std::to_string(i));
    pins[i]->connect(net);
  }
  dbITerm* other_pin = makePin(top_, "j");
  other_pin->connect(other_net, mod_net);

  pins[1]->connect(mod_net);
  pins[1]->connect(other_net);

  EXPECT_THAT(hierOrder(mod_net), testing::ElementsAre(pins[1], other_pin));
  EXPECT_EQ(hierOrder(mod_net), flatOrder(other_net, mod_net));
}

TEST_F(ModNetPinOrderFixture, MergeIntoNetWithoutHierNet)
{
  // The net that is merged away has the hierarchical net; the net that stays
  // has none and gets it.
  dbNet* survivor = dbNet::create(block_, "survivor");
  dbNet* removed = dbNet::create(block_, "removed");
  dbModNet* mod_net = dbModNet::create(top_, "removed");
  for (int i = 0; i < 3; i++) {
    makePin(top_, "s" + std::to_string(i))->connect(survivor);
    makePin(top_, "r" + std::to_string(i))->connect(removed, mod_net);
  }

  mod_net->connectTermsOf(survivor);
  survivor->mergeNet(removed);

  EXPECT_EQ(hierOrder(mod_net).size(), 6);
  EXPECT_EQ(hierOrder(mod_net), flatOrder(survivor, mod_net));
}

TEST_F(ModNetPinOrderFixture, MergeOfTwoHierNets)
{
  dbNet* survivor = dbNet::create(block_, "survivor");
  dbNet* removed = dbNet::create(block_, "removed");
  dbModNet* survivor_mod_net = dbModNet::create(top_, "survivor");
  dbModNet* removed_mod_net = dbModNet::create(top_, "removed");
  for (int i = 0; i < 3; i++) {
    makePin(top_, "s" + std::to_string(i))->connect(survivor, survivor_mod_net);
    makePin(top_, "r" + std::to_string(i))->connect(removed, removed_mod_net);
  }

  survivor_mod_net->mergeModNet(removed_mod_net);
  survivor->mergeNet(removed);

  EXPECT_EQ(hierOrder(survivor_mod_net).size(), 6);
  EXPECT_EQ(hierOrder(survivor_mod_net), flatOrder(survivor, survivor_mod_net));
}

TEST_F(ModNetPinOrderFixture, UndoPutsPinsBackInOneOrder)
{
  dbNet* net = dbNet::create(block_, "n");
  dbModNet* mod_net = dbModNet::create(top_, "n");
  std::array<dbITerm*, 4> pins{};
  for (int i = 0; i < 4; i++) {
    pins[i] = makePin(top_, "i" + std::to_string(i));
    pins[i]->connect(net, mod_net);
  }

  // The edits that are undone take one pin off the flat net only and another
  // off both nets.
  dbDatabase::beginEco(block_);
  pins[1]->disconnectDbNet();
  pins[2]->disconnect();
  dbDatabase::undoEco(block_);

  EXPECT_EQ(hierOrder(mod_net).size(), 4);
  EXPECT_EQ(hierOrder(mod_net), flatOrder(net, mod_net));
}

TEST_F(ModNetPinOrderFixture, ReversedFlatListReversesHierLists)
{
  // The DEF reader reverses the pin list of each net it has read.
  dbNet* net = dbNet::create(block_, "n");
  dbModNet* top_net = dbModNet::create(top_, "n");
  dbModNet* child_net = dbModNet::create(child_, "n");
  std::array<dbITerm*, 6> pins{};
  for (int i = 0; i < 6; i++) {
    const bool in_top = i % 2 == 0;
    pins[i] = makePin(in_top ? top_ : child_,
                      (in_top ? "i" : "u/i") + std::to_string(i));
    pins[i]->connect(net, in_top ? top_net : child_net);
  }

  net->getITerms().reverse();

  EXPECT_THAT(hierOrder(top_net),
              testing::ElementsAre(pins[0], pins[2], pins[4]));
  EXPECT_THAT(hierOrder(child_net),
              testing::ElementsAre(pins[1], pins[3], pins[5]));
}

TEST_F(ModNetPinOrderFixture, PortsFollowFlatOrder)
{
  dbNet* net = dbNet::create(block_, "n");
  std::array<dbBTerm*, 4> ports{};
  for (int i = 0; i < 4; i++) {
    ports[i] = dbBTerm::create(net, ("p" + std::to_string(i)).c_str());
  }

  dbModNet* mod_net = dbModNet::create(top_, "n");
  for (const int i : {1, 3, 0, 2}) {
    ports[i]->connect(mod_net);
  }
  EXPECT_THAT(portOrder(mod_net->getBTerms()),
              testing::ElementsAre(ports[3], ports[2], ports[1], ports[0]));

  // A port that comes back to the flat net is first in both lists.
  ports[1]->disconnectDbNet();
  ports[1]->connect(net);
  EXPECT_THAT(portOrder(net->getBTerms()),
              testing::ElementsAre(ports[1], ports[3], ports[2], ports[0]));
  EXPECT_EQ(portOrder(mod_net->getBTerms()), portOrder(net->getBTerms()));
}

}  // namespace
}  // namespace odb
