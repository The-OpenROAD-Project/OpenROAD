// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <vector>

#include "PdnTest.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "pdn/PdnGen.hh"
#include "sroute.h"
#include "tst/logger_checks.h"

namespace pdn {
namespace {

class TestSRoute : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    block()->setDieArea(odb::Rect(0, 0, 30000, 30000));
    block()->setCoreArea(odb::Rect(0, 0, 30000, 30000));

    stack1_ = makeBasicViaStack();
    stack2_ = addStackedLevel(stack1_);

    net_ = odb::dbNet::create(block(), "VIN");
    net_->setSigType(odb::dbSigType::POWER);
    net_->setSpecial();

    outer_net_ = odb::dbNet::create(block(), "VDD");
    outer_net_->setSigType(odb::dbSigType::POWER);
    outer_net_->setSpecial();

    pdngen_ = std::make_unique<PdnGen>(db_.get(), getLogger());
    sroute_ = std::make_unique<SRoute>(pdngen_.get(), db_.get(), getLogger());
  }

  odb::dbSWire* addNetRing()
  {
    auto* swire = odb::dbSWire::create(net_, odb::dbWireType::ROUTED);
    // Ring strips: horizontal height h_dy = 1000, vertical width v_dx = 1000.
    odb::dbSBox::create(
        swire, stack1_.bottom, 0, 0, 20000, 1000, odb::dbWireShapeType::RING);
    odb::dbSBox::create(swire,
                        stack1_.bottom,
                        0,
                        19000,
                        20000,
                        20000,
                        odb::dbWireShapeType::RING);
    odb::dbSBox::create(
        swire, stack1_.top, 0, 0, 1000, 20000, odb::dbWireShapeType::RING);
    odb::dbSBox::create(
        swire, stack1_.top, 19000, 0, 20000, 20000, odb::dbWireShapeType::RING);
    return swire;
  }

  void addNetRingAndStripe(int stripe_x_max = 19000)
  {
    auto* swire = addNetRing();
    // Internal horizontal stripe with DY = 500 (!= h_dy).
    odb::dbSBox::create(swire,
                        stack1_.bottom,
                        1000,
                        9750,
                        stripe_x_max,
                        10250,
                        odb::dbWireShapeType::STRIPE);
  }

  odb::dbInst* addHeaderInst(const char* name, int x, int y)
  {
    auto* master = odb::dbMaster::create(db_->findLib("lib"), "HDR");
    master->setWidth(400);
    master->setHeight(2000);
    master->setType(odb::dbMasterType::CORE);
    auto* mterm = odb::dbMTerm::create(
        master, "VIN", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    auto* mpin = odb::dbMPin::create(mterm);
    odb::dbBox::create(mpin, stack1_.bottom, 0, 0, 400, 2000);
    master->setFrozen();

    auto* inst = odb::dbInst::create(block(), master, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  std::vector<odb::dbSBox*> getAddedSWireBoxes()
  {
    std::vector<odb::dbSBox*> result;
    auto swires = net_->getSWires();
    if (swires.empty()) {
      return result;
    }
    odb::dbSWire* newest = *swires.begin();
    for (odb::dbSBox* box : newest->getWires()) {
      result.push_back(box);
    }
    return result;
  }

  bool hasBoxOnLayerWithXMax(odb::dbTechLayer* layer, int x_max)
  {
    for (odb::dbSBox* box : getAddedSWireBoxes()) {
      if (box->getTechLayer() == layer && box->xMax() == x_max) {
        return true;
      }
    }
    return false;
  }

  ViaStack stack1_;
  ViaStack stack2_;
  odb::dbNet* net_ = nullptr;
  odb::dbNet* outer_net_ = nullptr;
  std::unique_ptr<PdnGen> pdngen_;
  std::unique_ptr<SRoute> sroute_;
};

TEST_F(TestSRoute, OmittedOuterNetSucceedsWithoutCrash)
{
  addNetRingAndStripe();
  auto* inst = addHeaderInst("h0", 15000, 9000);

  sroute_->createSrouteWires("VIN",
                             "",
                             stack1_.bottom,
                             stack2_.top,
                             200,
                             200,
                             {},
                             {},
                             10,
                             10,
                             {stack1_.bottom, stack2_.top},
                             {1000, 1000},
                             {500},
                             {inst});

  // avg_iterm_x stays at 15200 when there is no outer net to steer around.
  EXPECT_TRUE(hasBoxOnLayerWithXMax(stack2_.top, 15200));
}

TEST_F(TestSRoute, UnknownOuterNetIsRejected)
{
  addNetRingAndStripe();
  auto* inst = addHeaderInst("h0", 15000, 9000);

  EXPECT_LOGGER_ERROR(sroute_->createSrouteWires("VIN",
                                                 "NO_SUCH_NET",
                                                 stack1_.bottom,
                                                 stack2_.top,
                                                 200,
                                                 200,
                                                 {},
                                                 {},
                                                 10,
                                                 10,
                                                 {stack1_.bottom, stack2_.top},
                                                 {1000, 1000},
                                                 {500},
                                                 {inst}),
                      "PDN-0122");
}

TEST_F(TestSRoute, EmptyRingIsRejected)
{
  auto* empty_net = odb::dbNet::create(block(), "EMPTY_NET");
  EXPECT_NE(empty_net, nullptr);

  EXPECT_LOGGER_ERROR(sroute_->createSrouteWires("EMPTY_NET",
                                                 "",
                                                 stack1_.bottom,
                                                 stack2_.top,
                                                 200,
                                                 200,
                                                 {},
                                                 {},
                                                 10,
                                                 10,
                                                 {stack1_.bottom, stack2_.top},
                                                 {1000, 1000},
                                                 {500},
                                                 {}),
                      "PDN-0123");
}

TEST_F(TestSRoute, MissingHorizontalStripeDestroysEmptySWire)
{
  addNetRing();
  auto* inst = addHeaderInst("h0", 15000, 9000);
  const auto swire_count = net_->getSWires().size();

  EXPECT_LOGGER_ERROR(sroute_->createSrouteWires("VIN",
                                                 "",
                                                 stack1_.bottom,
                                                 stack2_.top,
                                                 200,
                                                 200,
                                                 {},
                                                 {stack1_.via},
                                                 10,
                                                 10,
                                                 {stack1_.bottom, stack2_.top},
                                                 {1000, 1000},
                                                 {500},
                                                 {inst}),
                      "PDN-0121");

  EXPECT_EQ(net_->getSWires().size(), swire_count);
  for (odb::dbSWire* swire : net_->getSWires()) {
    EXPECT_FALSE(swire->getWires().empty());
  }
}

TEST_F(TestSRoute, SelectsClosestOuterVerticalStripe)
{
  // Internal horizontal stripe ends at x=15000 so the old comparison
  // (wire->xMax() < pdn_wire->xMax()) rejected closer outer stripes > 15000.
  addNetRingAndStripe(/*stripe_x_max=*/15000);
  auto* inst = addHeaderInst("h0", 15000, 9000);  // avg_iterm_x = 15200

  auto* outer_sw = odb::dbSWire::create(outer_net_, odb::dbWireType::ROUTED);
  // Left vertical stripe far to the left of avg_iterm_x.
  odb::dbSBox::create(outer_sw,
                      stack2_.top,
                      1000,
                      0,
                      2000,
                      20000,
                      odb::dbWireShapeType::STRIPE);
  // Closer right stripe created first so LIFO iteration visits far_right first.
  odb::dbSBox::create(outer_sw,
                      stack2_.top,
                      15300,
                      0,
                      15800,
                      20000,
                      odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(outer_sw,
                      stack2_.top,
                      17000,
                      0,
                      17500,
                      20000,
                      odb::dbWireShapeType::STRIPE);

  sroute_->createSrouteWires("VIN",
                             "VDD",
                             stack1_.bottom,
                             stack2_.top,
                             200,
                             200,
                             {},
                             {},
                             10,
                             10,
                             {stack1_.bottom, stack2_.top},
                             {1000, 1000},
                             {500},
                             {inst});

  // With the closer stripe at xMin=15300 selected, avg_iterm_x shifts to
  // 15300 - 500 - 1000/2 = 14300.
  EXPECT_TRUE(hasBoxOnLayerWithXMax(stack2_.top, 14300));
  EXPECT_FALSE(hasBoxOnLayerWithXMax(stack2_.top, 15200));
}

TEST_F(TestSRoute, SingleSidedRightOuterStripeEnforcesSpacing)
{
  addNetRingAndStripe();
  auto* inst = addHeaderInst("h0", 15000, 9000);  // avg_iterm_x = 15200

  auto* outer_sw = odb::dbSWire::create(outer_net_, odb::dbWireType::ROUTED);
  // Only a right vertical stripe, its clearance zone containing avg_iterm_x.
  odb::dbSBox::create(outer_sw,
                      stack2_.top,
                      15300,
                      0,
                      15800,
                      20000,
                      odb::dbWireShapeType::STRIPE);

  sroute_->createSrouteWires("VIN",
                             "VDD",
                             stack1_.bottom,
                             stack2_.top,
                             200,
                             200,
                             {},
                             {},
                             10,
                             10,
                             {stack1_.bottom, stack2_.top},
                             {1000, 1000},
                             {500},
                             {inst});

  // avg_iterm_x shifts to 15300 - 500 - 1000/2 = 14300.
  EXPECT_TRUE(hasBoxOnLayerWithXMax(stack2_.top, 14300));
  EXPECT_FALSE(hasBoxOnLayerWithXMax(stack2_.top, 15200));
}

TEST_F(TestSRoute, SingleSidedLeftOuterStripeEnforcesSpacing)
{
  addNetRingAndStripe();
  auto* inst = addHeaderInst("h0", 15000, 9000);  // avg_iterm_x = 15200

  auto* outer_sw = odb::dbSWire::create(outer_net_, odb::dbWireType::ROUTED);
  // Only a left vertical stripe, its clearance zone containing avg_iterm_x.
  odb::dbSBox::create(outer_sw,
                      stack2_.top,
                      14000,
                      0,
                      14500,
                      20000,
                      odb::dbWireShapeType::STRIPE);

  sroute_->createSrouteWires("VIN",
                             "VDD",
                             stack1_.bottom,
                             stack2_.top,
                             200,
                             200,
                             {},
                             {},
                             10,
                             10,
                             {stack1_.bottom, stack2_.top},
                             {1000, 1000},
                             {500},
                             {inst});

  // avg_iterm_x shifts to 14500 + 500 + 1000/2 = 15500.
  EXPECT_TRUE(hasBoxOnLayerWithXMax(stack2_.top, 15500));
  EXPECT_FALSE(hasBoxOnLayerWithXMax(stack2_.top, 15200));
}

}  // namespace
}  // namespace pdn
