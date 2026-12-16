// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/pinGeometry.h"
#include "tst/db_fixture.h"

namespace odb {
namespace {

TEST(PinGeometry, FindPinEdgeVotesForTheClosestEdge)
{
  const Rect bounds(0, 0, 100, 200);
  EXPECT_EQ(findPinEdge(bounds, {Rect(40, 190, 60, 200)}), PinEdge::north);
  EXPECT_EQ(findPinEdge(bounds, {Rect(40, 0, 60, 10)}), PinEdge::south);
  EXPECT_EQ(findPinEdge(bounds, {Rect(90, 90, 100, 110)}), PinEdge::east);
  EXPECT_EQ(findPinEdge(bounds, {Rect(0, 90, 10, 110)}), PinEdge::west);
  // Two boxes at the east edge outvote one at the north edge.
  EXPECT_EQ(findPinEdge(bounds,
                        {Rect(40, 190, 60, 200),
                         Rect(90, 20, 100, 40),
                         Rect(90, 60, 100, 80)}),
            PinEdge::east);
}

TEST(PinGeometry, IsClosestEdgeAcceptsTies)
{
  const Rect bounds(0, 0, 100, 200);
  const Rect corner(0, 190, 10, 200);
  EXPECT_TRUE(isClosestEdge(bounds, corner, PinEdge::north));
  EXPECT_TRUE(isClosestEdge(bounds, corner, PinEdge::west));
  EXPECT_FALSE(isClosestEdge(bounds, corner, PinEdge::south));
  EXPECT_FALSE(isClosestEdge(bounds, corner, PinEdge::east));
}

TEST(PinGeometry, CoordinateTowardEdgeGrowsTowardTheEdge)
{
  const Point point(3, 5);
  EXPECT_EQ(coordinateTowardEdge(PinEdge::north, point), 5);
  EXPECT_EQ(coordinateTowardEdge(PinEdge::south, point), -5);
  EXPECT_EQ(coordinateTowardEdge(PinEdge::east, point), 3);
  EXPECT_EQ(coordinateTowardEdge(PinEdge::west, point), -3);
  EXPECT_EQ(coordinateTowardEdge(PinEdge::none, point), 0);
}

class PinGeometryDbTest : public tst::DbFixture
{
 protected:
  PinGeometryDbTest()
  {
    dbTech* tech = dbTech::create(db_.get(), "tech");
    m1_ = dbTechLayer::create(tech, "M1", dbTechLayerType::ROUTING);
    m2_ = dbTechLayer::create(tech, "M2", dbTechLayerType::ROUTING);
    lib_ = dbLib::create(db_.get(), "lib", tech, ',');
    block_ = dbBlock::create(dbChip::create(db_.get(), tech), "top");
    block_->setDieArea(Rect(0, 0, 10000, 10000));
  }

  // A 100x400 pad whose pin PAD has two M1 stripes at the north edge and
  // an M2 bond pad at the south edge.
  dbMaster* makePad()
  {
    dbMaster* master = dbMaster::create(lib_, "pad");
    master->setWidth(100);
    master->setHeight(400);
    master->setType(dbMasterType::PAD_INOUT);
    dbMTerm* mterm
        = dbMTerm::create(master, "PAD", dbIoType::INOUT, dbSigType::SIGNAL);
    dbBox::create(dbMPin::create(mterm), m1_, Rect(20, 300, 40, 400));
    dbBox::create(dbMPin::create(mterm), m1_, Rect(60, 300, 80, 400));
    dbBox::create(dbMPin::create(mterm), m2_, Rect(0, 0, 100, 100));
    master->setFrozen();
    return master;
  }

  // Adds a placed bterm with one shape to net.
  static dbBTerm* makePort(dbNet* net,
                           const char* name,
                           dbTechLayer* layer,
                           const Rect& rect)
  {
    dbBTerm* bterm = dbBTerm::create(net, name);
    dbBPin* bpin = dbBPin::create(bterm);
    dbBox::create(bpin, layer, rect);
    bpin->setPlacementStatus(dbPlacementStatus::PLACED);
    return bterm;
  }

  dbTechLayer* m1_;
  dbTechLayer* m2_;
  dbLib* lib_;
  dbBlock* block_;
};

TEST_F(PinGeometryDbTest, IsPadOrMacro)
{
  dbMaster* master = dbMaster::create(lib_, "cell");
  master->setType(dbMasterType::CORE);
  EXPECT_FALSE(isPadOrMacro(master));
  master->setType(dbMasterType::COVER);
  EXPECT_FALSE(isPadOrMacro(master));
  master->setType(dbMasterType::BLOCK);
  EXPECT_TRUE(isPadOrMacro(master));
  master->setType(dbMasterType::PAD_INPUT);
  EXPECT_TRUE(isPadOrMacro(master));
}

TEST_F(PinGeometryDbTest, FindITermEdgeFollowsTheOrientation)
{
  dbInst* inst
      = makeInst(block_,
                 makePad(),
                 "pad",
                 {
                     .location = Point(1000, 1000),
                     .status = dbPlacementStatus::PLACED,
                     .iterms = {{.net_name = "io", .term_name = "PAD"}},
                 });
  dbITerm* iterm = inst->findITerm("PAD");
  EXPECT_EQ(findITermEdge(iterm), PinEdge::north);
  inst->setOrient(dbOrientType::R180);
  EXPECT_EQ(findITermEdge(iterm), PinEdge::south);
}

TEST_F(PinGeometryDbTest, FindCoveringITermNeedsSameNetMetalOnTheLayer)
{
  dbInst* inst
      = makeInst(block_,
                 makePad(),
                 "pad",
                 {
                     .location = Point(0, 0),
                     .status = dbPlacementStatus::PLACED,
                     .iterms = {{.net_name = "io", .term_name = "PAD"}},
                 });
  dbITerm* iterm = inst->findITerm("PAD");
  dbNet* io = iterm->getNet();

  EXPECT_EQ(findCoveringITerm(makePort(io, "bond", m2_, Rect(10, 10, 90, 90))),
            iterm);
  EXPECT_EQ(
      findCoveringITerm(makePort(io, "partial", m2_, Rect(50, 50, 150, 150))),
      nullptr);
  EXPECT_EQ(
      findCoveringITerm(makePort(io, "other_layer", m1_, Rect(10, 10, 90, 90))),
      nullptr);
  dbNet* other = dbNet::create(block_, "other");
  EXPECT_EQ(findCoveringITerm(
                makePort(other, "other_net", m2_, Rect(10, 10, 90, 90))),
            nullptr);
}

}  // namespace
}  // namespace odb
