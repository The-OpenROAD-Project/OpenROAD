// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The network of nodes and connections built from the shapes of a supply net.

#include "gtest/gtest.h"
#include "ir_network.h"
#include "node.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/db_fixture.h"
#include "tst/physical_builder.h"

namespace psm {
namespace {

class IRNetworkTest : public tst::DbFixture
{
 protected:
  // Creates a strap with a small supply pin at each end.
  void SetUp() override
  {
    odb::dbTech* tech = tst::makeTech(getDb());
    odb::dbTechLayer* metal
        = tst::addRoutingLayer(tech, "M1", {.width = 1000, .pitch = 2000});
    odb::dbBlock* block = tst::makeBlock(getDb(), tech, {0, 0, 40000, 1000});
    const tst::BTermOptions options{
        .io_type = odb::dbIoType::INOUT,
        .sig_type = odb::dbSigType::POWER,
        .bpins = {
            {.layer_name = "M1", .rect = {0, 0, 300, 1000}},
            {.layer_name = "M1", .rect = {39700, 0, 40000, 1000}},
        },
    };
    bterm_ = makeBTerm(block, "VDD", options);
    ASSERT_NE(bterm_, nullptr);
    odb::dbNet* net = bterm_->getNet();
    net->setSigType(odb::dbSigType::POWER);
    const odb::dbSBox* strap = odb::dbSBox::create(
        odb::dbSWire::create(net, odb::dbWireType::ROUTED),
        metal,
        0,
        0,
        40000,
        1000,
        odb::dbWireShapeType::STRIPE);
    ASSERT_NE(strap, nullptr);
  }

  odb::dbBTerm* bterm_{nullptr};
};

// The node of the right pin is merged into a node of the strap that is outside
// of the pin, which must not leave the pin without a node.
TEST_F(IRNetworkTest, SmallPinsAtBothEndsOfStrapHaveNodes)
{
  const IRNetwork network(
      bterm_->getNet(), getLogger(), /*floorplanning=*/false);

  const Node::NodeSet nodes = network.getBPinShapeNodes();
  ASSERT_EQ(nodes.size(), 2);
  EXPECT_LT((*nodes.begin())->getPoint().x(), 10000);
  const int right_x = (*nodes.rbegin())->getPoint().x();
  EXPECT_GT(right_x, 30000);
  EXPECT_LT(right_x, 39700);
}

TEST_F(IRNetworkTest, DisconnectedMergedPinHasNoNode)
{
  for (odb::dbBPin* bpin : bterm_->getBPins()) {
    if (bpin->getBBox().xMin() == 39700) {
      odb::dbBoolProperty::create(bpin, "PSM_DISCONNECT", true);
    }
  }
  const IRNetwork network(
      bterm_->getNet(), getLogger(), /*floorplanning=*/false);

  const Node::NodeSet nodes = network.getBPinShapeNodes();
  ASSERT_EQ(nodes.size(), 1);
  EXPECT_LT((*nodes.begin())->getPoint().x(), 10000);
}

}  // namespace
}  // namespace psm
