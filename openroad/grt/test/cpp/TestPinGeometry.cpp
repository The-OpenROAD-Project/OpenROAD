// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "PinGeometry.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/db_fixture.h"
#include "tst/physical_builder.h"

namespace grt {
namespace {

// An L with a 60x20 bottom bar, a 20x60 left bar, and its notch upper right.
struct LShape
{
  std::vector<odb::Point> points{
      {0, 0},
      {60000, 0},
      {60000, 20000},
      {20000, 20000},
      {20000, 60000},
      {0, 60000},
  };
  std::vector<odb::Rect> outline{
      {0, 0, 60000, 20000},
      {0, 20000, 20000, 60000},
  };
  odb::Rect bbox{0, 0, 60000, 60000};
  // Pins on the notch: one atop the bottom bar and one right of the left bar.
  odb::Rect north_pin{29000, 19000, 31000, 20000};
  odb::Rect east_pin{19000, 29000, 20000, 31000};
};

// The edge choice from bounds alone, as it was before outlines.
PinEdge closestBoundsEdge(const odb::Rect& bounds, const odb::Rect& box)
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

int64_t totalArea(const std::vector<odb::Rect>& rects)
{
  int64_t area = 0;
  for (const odb::Rect& rect : rects) {
    area += rect.area();
  }
  return area;
}

TEST(PinGeometryTest, NotchPinsFaceTheNotch)
{
  const LShape l;
  EXPECT_EQ(findPinEdge(l.outline, {l.north_pin}), PinEdge::north);
  EXPECT_EQ(findPinEdge(l.outline, {l.east_pin}), PinEdge::east);
  // The bounding box puts both on a side across the macro.
  EXPECT_EQ(findPinEdge({l.bbox}, {l.north_pin}), PinEdge::south);
  EXPECT_EQ(findPinEdge({l.bbox}, {l.east_pin}), PinEdge::west);
}

TEST(PinGeometryTest, OuterPinsFaceOut)
{
  const LShape l;
  EXPECT_EQ(findPinEdge(l.outline, {{30000, 0, 31000, 1000}}), PinEdge::south);
  EXPECT_EQ(findPinEdge(l.outline, {{0, 30000, 1000, 31000}}), PinEdge::west);
  EXPECT_EQ(findPinEdge(l.outline, {{9000, 59000, 11000, 60000}}),
            PinEdge::north);
  EXPECT_EQ(findPinEdge(l.outline, {{59000, 9000, 60000, 11000}}),
            PinEdge::east);
}

TEST(PinGeometryTest, IsClosestEdgeUsesOutline)
{
  const LShape l;
  EXPECT_TRUE(isClosestEdge(l.outline, l.north_pin, PinEdge::north));
  EXPECT_FALSE(isClosestEdge(l.outline, l.north_pin, PinEdge::south));
  EXPECT_TRUE(isClosestEdge(l.outline, l.east_pin, PinEdge::east));
  EXPECT_FALSE(isClosestEdge(l.outline, l.east_pin, PinEdge::west));
}

TEST(PinGeometryTest, DecompositionDoesNotMatter)
{
  const LShape l;
  const std::vector<odb::Rect> columns
      = {{0, 0, 20000, 60000}, {20000, 0, 60000, 20000}};
  const std::vector<odb::Rect> overlapping
      = {{0, 0, 60000, 20000}, {0, 0, 20000, 60000}};
  for (const std::vector<odb::Rect>& outline : {columns, overlapping}) {
    EXPECT_EQ(findPinEdge(outline, {l.north_pin}), PinEdge::north);
    EXPECT_EQ(findPinEdge(outline, {l.east_pin}), PinEdge::east);
  }
}

TEST(PinGeometryTest, PinCenteredOutsideOutline)
{
  const LShape l;
  // Mostly in the notch, so the closest point of the outline is used.
  EXPECT_EQ(findPinEdge(l.outline, {{19000, 29000, 23000, 31000}}),
            PinEdge::east);
  EXPECT_EQ(findPinEdge(l.outline, {{29000, 19000, 31000, 23000}}),
            PinEdge::north);
}

TEST(PinGeometryTest, RectOutlineMatchesBounds)
{
  const odb::Rect bounds(0, 0, 100000, 50000);
  for (int x = -20000; x <= 110000; x += 5000) {
    for (int y = -20000; y <= 60000; y += 5000) {
      for (const int size : {1000, 10000, 30000}) {
        const odb::Rect box(x, y, x + size, y + size / 2);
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
    overlap_ = odb::dbTechLayer::create(
        tech_, "OVERLAP", odb::dbTechLayerType::OVERLAP);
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
        odb::dbMasterType::BLOCK);
    odb::dbPolygon::create(l_block_, overlap_, l_.points);
  }

  odb::dbInst* place(odb::dbMaster* master,
                     const std::string& name,
                     const odb::dbOrientType orient)
  {
    odb::dbInst* inst = odb::dbInst::create(block_, master, name.c_str());
    inst->setOrient(orient);
    inst->setLocation(100000, 200000);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    return inst;
  }

  // Returns the edge that the master direction from -> to faces in inst.
  static PinEdge placedDirection(odb::dbInst* inst,
                                 odb::Point from,
                                 odb::Point to)
  {
    const odb::dbTransform transform = inst->getTransform();
    transform.apply(from);
    transform.apply(to);
    if (to.y() != from.y()) {
      return to.y() > from.y() ? PinEdge::north : PinEdge::south;
    }
    return to.x() > from.x() ? PinEdge::east : PinEdge::west;
  }

  const LShape l_;
  odb::dbTech* tech_ = nullptr;
  odb::dbTechLayer* overlap_ = nullptr;
  odb::dbLib* lib_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  odb::dbMaster* l_block_ = nullptr;
};

TEST_F(PinOutlineTest, InstOutlineFollowsOrientation)
{
  // One cache for all instances of the master.
  InstOutlines outlines;
  for (const odb::dbOrientType::Value orient : {
           odb::dbOrientType::R0,
           odb::dbOrientType::R90,
           odb::dbOrientType::R180,
           odb::dbOrientType::R270,
           odb::dbOrientType::MY,
           odb::dbOrientType::MYR90,
           odb::dbOrientType::MX,
           odb::dbOrientType::MXR90,
       }) {
    const odb::dbOrientType orient_type(orient);
    SCOPED_TRACE(orient_type.getString());
    odb::dbInst* inst = place(
        l_block_, std::string("blk_") + orient_type.getString(), orient_type);
    const std::vector<odb::Rect> outline = outlines.find(inst);
    EXPECT_EQ(totalArea(outline), totalArea(l_.outline));
    for (const odb::Rect& rect : outline) {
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
  odb::dbMaster* rect_block = tst::makeMaster(
      lib_, "RECT_BLOCK", 60000, 60000, {}, odb::dbMasterType::BLOCK);
  odb::dbInst* inst = place(rect_block, "blk", odb::dbOrientType::R0);
  InstOutlines outlines;
  EXPECT_EQ(outlines.find(inst),
            std::vector<odb::Rect>{inst->getBBox()->getBox()});
}

TEST_F(PinOutlineTest, DieOutline)
{
  EXPECT_EQ(findDieOutline(block_),
            std::vector<odb::Rect>{block_->getDieArea()});

  block_->setDieArea(odb::Polygon(l_.points));
  const std::vector<odb::Rect> outline = findDieOutline(block_);
  EXPECT_EQ(totalArea(outline), totalArea(l_.outline));
  EXPECT_EQ(findPinEdge(outline, {l_.north_pin}), PinEdge::north);
  EXPECT_EQ(findPinEdge(outline, {l_.east_pin}), PinEdge::east);
}

}  // namespace
}  // namespace grt
