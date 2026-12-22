// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/pinGeometry.h"
#include "tst/db_fixture.h"
#include "tst/physical_builder.h"

namespace odb {
namespace {

TEST(PinGeometry, FindPinEdgeVotesForTheClosestEdge)
{
  const Rect bounds(0, 0, 100, 200);
  EXPECT_EQ(findPinEdge({bounds}, {Rect(40, 190, 60, 200)}), PinEdge::north);
  EXPECT_EQ(findPinEdge({bounds}, {Rect(40, 0, 60, 10)}), PinEdge::south);
  EXPECT_EQ(findPinEdge({bounds}, {Rect(90, 90, 100, 110)}), PinEdge::east);
  EXPECT_EQ(findPinEdge({bounds}, {Rect(0, 90, 10, 110)}), PinEdge::west);
  // Two boxes at the east edge outvote one at the north edge.
  EXPECT_EQ(findPinEdge({bounds},
                        {Rect(40, 190, 60, 200),
                         Rect(90, 20, 100, 40),
                         Rect(90, 60, 100, 80)}),
            PinEdge::east);
}

TEST(PinGeometry, IsClosestEdgeAcceptsTies)
{
  const Rect bounds(0, 0, 100, 200);
  const Rect corner(0, 190, 10, 200);
  EXPECT_TRUE(isClosestEdge({bounds}, corner, PinEdge::north));
  EXPECT_TRUE(isClosestEdge({bounds}, corner, PinEdge::west));
  EXPECT_FALSE(isClosestEdge({bounds}, corner, PinEdge::south));
  EXPECT_FALSE(isClosestEdge({bounds}, corner, PinEdge::east));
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
  InstOutlines outlines;
  EXPECT_EQ(findITermEdge(iterm, outlines), PinEdge::north);
  inst->setOrient(dbOrientType::R180);
  EXPECT_EQ(findITermEdge(iterm, outlines), PinEdge::south);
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

// An L with a 60x20 bottom bar, a 20x60 left bar, and its notch upper right.
struct LShape
{
  std::vector<Point> points{
      {0, 0},
      {60000, 0},
      {60000, 20000},
      {20000, 20000},
      {20000, 60000},
      {0, 60000},
  };
  std::vector<Rect> outline{
      {0, 0, 60000, 20000},
      {0, 20000, 20000, 60000},
  };
  Rect bbox{0, 0, 60000, 60000};
  // Pins on the notch: one atop the bottom bar and one right of the left bar.
  Rect north_pin{29000, 19000, 31000, 20000};
  Rect east_pin{19000, 29000, 20000, 31000};
};

// The edge choice from bounds alone, as it was before outlines.
PinEdge closestBoundsEdge(const Rect& bounds, const Rect& box)
{
  const int north = bounds.yMax() - box.yMax();
  const int south = box.yMin() - bounds.yMin();
  const int east = bounds.xMax() - box.xMax();
  const int west = box.xMin() - bounds.xMin();
  const int min_dist = std::min({north, south, east, west});
  if (north == min_dist) {
    return PinEdge::north;
  }
  if (south == min_dist) {
    return PinEdge::south;
  }
  if (east == min_dist) {
    return PinEdge::east;
  }
  return PinEdge::west;
}

int64_t totalArea(const std::vector<Rect>& rects)
{
  int64_t area = 0;
  for (const Rect& rect : rects) {
    area += rect.area();
  }
  return area;
}

TEST(PinGeometry, NotchPinsFaceTheNotch)
{
  const LShape l;
  EXPECT_EQ(findPinEdge(l.outline, {l.north_pin}), PinEdge::north);
  EXPECT_EQ(findPinEdge(l.outline, {l.east_pin}), PinEdge::east);
  // The bounding box puts both on a side across the macro.
  EXPECT_EQ(findPinEdge({l.bbox}, {l.north_pin}), PinEdge::south);
  EXPECT_EQ(findPinEdge({l.bbox}, {l.east_pin}), PinEdge::west);
}

TEST(PinGeometry, OuterPinsFaceOut)
{
  const LShape l;
  EXPECT_EQ(findPinEdge(l.outline, {{30000, 0, 31000, 1000}}), PinEdge::south);
  EXPECT_EQ(findPinEdge(l.outline, {{0, 30000, 1000, 31000}}), PinEdge::west);
  EXPECT_EQ(findPinEdge(l.outline, {{9000, 59000, 11000, 60000}}),
            PinEdge::north);
  EXPECT_EQ(findPinEdge(l.outline, {{59000, 9000, 60000, 11000}}),
            PinEdge::east);
}

TEST(PinGeometry, IsClosestEdgeUsesOutline)
{
  const LShape l;
  EXPECT_TRUE(isClosestEdge(l.outline, l.north_pin, PinEdge::north));
  EXPECT_FALSE(isClosestEdge(l.outline, l.north_pin, PinEdge::south));
  EXPECT_TRUE(isClosestEdge(l.outline, l.east_pin, PinEdge::east));
  EXPECT_FALSE(isClosestEdge(l.outline, l.east_pin, PinEdge::west));
}

TEST(PinGeometry, DecompositionDoesNotMatter)
{
  const LShape l;
  const std::vector<Rect> columns
      = {{0, 0, 20000, 60000}, {20000, 0, 60000, 20000}};
  const std::vector<Rect> overlapping
      = {{0, 0, 60000, 20000}, {0, 0, 20000, 60000}};
  for (const std::vector<Rect>& outline : {columns, overlapping}) {
    EXPECT_EQ(findPinEdge(outline, {l.north_pin}), PinEdge::north);
    EXPECT_EQ(findPinEdge(outline, {l.east_pin}), PinEdge::east);
  }
}

TEST(PinGeometry, RectOrderDoesNotMatter)
{
  const LShape l;
  // Centered in the notch, equally far from both bars but only on the left one.
  const Rect pin(19000, 29000, 41000, 31000);
  std::vector<Rect> reversed(l.outline.rbegin(), l.outline.rend());
  EXPECT_EQ(findPinEdge(l.outline, {pin}), PinEdge::east);
  EXPECT_EQ(findPinEdge(reversed, {pin}), PinEdge::east);
}

TEST(PinGeometry, LargeCoordinatesDoNotOverflow)
{
  // An L whose upper bar is over 2^31 DBU (Manhattan) from the pin center.
  const std::vector<Rect> outline = {
      {0, 0, 1500000000, 900000000},
      {1490000000, 900000000, 1500000000, 1000000000},
      {1490000000, 1000000000, 1500000000, 1500000000},
  };
  const Rect pin(1499000, 499000, 1501000, 501000);
  EXPECT_EQ(findPinEdge(outline, {pin}), PinEdge::south);
}

TEST(PinGeometry, PinCenteredOnInnerCornerLine)
{
  const LShape l;
  // Rays along a notch wall must not run on into the other bar.
  EXPECT_EQ(findPinEdge(l.outline, {{19000, 19000, 21000, 20000}}),
            PinEdge::north);
  EXPECT_EQ(findPinEdge(l.outline, {{19000, 19000, 20000, 21000}}),
            PinEdge::east);
}

TEST(PinGeometry, PinCenteredOutsideOutline)
{
  const LShape l;
  // Mostly in the notch, so the closest point of the outline is used.
  EXPECT_EQ(findPinEdge(l.outline, {{19000, 29000, 23000, 31000}}),
            PinEdge::east);
  EXPECT_EQ(findPinEdge(l.outline, {{29000, 19000, 31000, 23000}}),
            PinEdge::north);
}

TEST(PinGeometry, RectOutlineMatchesBounds)
{
  const Rect bounds(0, 0, 100000, 50000);
  for (int x = -20000; x <= 110000; x += 5000) {
    for (int y = -20000; y <= 60000; y += 5000) {
      for (const int size : {1000, 10000, 30000}) {
        const Rect box(x, y, x + size, y + size / 2);
        const PinEdge edge = closestBoundsEdge(bounds, box);
        EXPECT_EQ(findPinEdge({bounds}, {box}), edge) << box;
        EXPECT_TRUE(isClosestEdge({bounds}, box, edge)) << box;
      }
    }
  }
}

class PinOutlineTest : public tst::DbFixture
{
 protected:
  void SetUp() override
  {
    tech_ = tst::makeTech(getDb());
    const tst::LayerStack stack = tst::makeLayerStack(tech_, 3);
    overlap_ = dbTechLayer::create(tech_, "OVERLAP", dbTechLayerType::OVERLAP);
    lib_ = tst::makeLib(getDb(), tech_);
    block_ = tst::makeBlock(getDb(), tech_, {0, 0, 1000000, 1000000});
    l_block_ = tst::makeMaster(
        lib_,
        "L_BLOCK",
        l_.bbox.dx(),
        l_.bbox.dy(),
        {
            {.name = "n", .layer = stack.metal(2), .rect = l_.north_pin},
            {.name = "e", .layer = stack.metal(3), .rect = l_.east_pin},
        },
        dbMasterType::BLOCK);
    dbPolygon::create(l_block_, overlap_, l_.points);
  }

  dbInst* place(dbMaster* master,
                const std::string& name,
                const dbOrientType orient)
  {
    dbInst* inst = dbInst::create(block_, master, name.c_str());
    inst->setOrient(orient);
    inst->setLocation(100000, 200000);
    inst->setPlacementStatus(dbPlacementStatus::FIRM);
    return inst;
  }

  // Returns the edge that the master direction from -> to faces in inst.
  static PinEdge placedDirection(dbInst* inst, Point from, Point to)
  {
    const dbTransform transform = inst->getTransform();
    transform.apply(from);
    transform.apply(to);
    if (to.y() != from.y()) {
      return to.y() > from.y() ? PinEdge::north : PinEdge::south;
    }
    return to.x() > from.x() ? PinEdge::east : PinEdge::west;
  }

  const LShape l_;
  dbTech* tech_ = nullptr;
  dbTechLayer* overlap_ = nullptr;
  dbLib* lib_ = nullptr;
  dbBlock* block_ = nullptr;
  dbMaster* l_block_ = nullptr;
};

TEST_F(PinOutlineTest, InstOutlineFollowsOrientation)
{
  // One cache for all instances of the master.
  InstOutlines outlines;
  for (const dbOrientType::Value orient : {
           dbOrientType::R0,
           dbOrientType::R90,
           dbOrientType::R180,
           dbOrientType::R270,
           dbOrientType::MY,
           dbOrientType::MYR90,
           dbOrientType::MX,
           dbOrientType::MXR90,
       }) {
    const dbOrientType orient_type(orient);
    SCOPED_TRACE(orient_type.getString());
    dbInst* inst = place(
        l_block_, std::string("blk_") + orient_type.getString(), orient_type);
    const std::vector<Rect> outline = outlines.find(inst);
    EXPECT_EQ(totalArea(outline), totalArea(l_.outline));
    for (const Rect& rect : outline) {
      EXPECT_TRUE(inst->getBBox()->getBox().contains(rect)) << rect;
    }
    EXPECT_EQ(findITermEdge(inst->findITerm("n"), outlines),
              placedDirection(inst, {30000, 19000}, {30000, 21000}));
    EXPECT_EQ(findITermEdge(inst->findITerm("e"), outlines),
              placedDirection(inst, {19000, 30000}, {21000, 30000}));
  }
}

TEST_F(PinOutlineTest, InstWithoutOverlapUsesBBox)
{
  dbMaster* rect_block = tst::makeMaster(
      lib_, "RECT_BLOCK", 60000, 60000, {}, dbMasterType::BLOCK);
  dbInst* inst = place(rect_block, "blk", dbOrientType::R0);
  InstOutlines outlines;
  EXPECT_EQ(outlines.find(inst), std::vector<Rect>{inst->getBBox()->getBox()});
}

TEST_F(PinOutlineTest, DieOutline)
{
  EXPECT_EQ(findDieOutline(block_), std::vector<Rect>{block_->getDieArea()});

  block_->setDieArea(Polygon(l_.points));
  const std::vector<Rect> outline = findDieOutline(block_);
  EXPECT_EQ(totalArea(outline), totalArea(l_.outline));
  EXPECT_EQ(findPinEdge(outline, {l_.north_pin}), PinEdge::north);
  EXPECT_EQ(findPinEdge(outline, {l_.east_pin}), PinEdge::east);
}

}  // namespace
}  // namespace odb
