// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for Region, the polygon-90 set PDN uses for outlines that need
// not be rectangles (a polygon die, a core cut around macros), and for
// getInstanceOutline.

#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "PdnTest.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "polygon.h"
#include "tst/physical_builder.h"

namespace pdn {
namespace {

using ::testing::ElementsAre;
using ::testing::UnorderedElementsAreArray;

using TestRegion = PdnTest;

// A 4000 square with its top-right 2000 square cut away, leaving a notch whose
// walls are the vertical edge at x = 2000 and the horizontal one at y = 2000.
odb::Polygon lShape()
{
  return odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {4000, 0},
      {4000, 2000},
      {2000, 2000},
      {2000, 4000},
      {0, 4000},
  });
}

using EdgeTuple = std::tuple<odb::Point, odb::Point, odb::Point, bool, bool>;

std::vector<EdgeTuple> edgeTuples(const Region& region)
{
  std::vector<EdgeTuple> edges;
  for (const Region::Edge& edge : region.getEdges()) {
    edges.emplace_back(edge.start,
                       edge.end,
                       edge.normal,
                       edge.convex_at_start,
                       edge.convex_at_end);
  }
  return edges;
}

// -------- Construction --------

// A default region, one built from a rect with no area, and one built from a
// polygon with no points are all empty, and every query on an empty region
// comes back empty.
TEST_F(TestRegion, AnEmptyRegionHasNothingInIt)
{
  odb::Rect inverted;
  inverted.mergeInit();
  for (const Region& empty : {
           Region(),
           Region(inverted),
           Region(odb::Rect(0, 0, 0, 100)),
           Region(odb::Rect(0, 0, 100, 0)),
           Region(odb::Polygon()),
           Region(std::vector<odb::Rect>{}),
           Region(std::vector<odb::Polygon>{}),
       }) {
    EXPECT_TRUE(empty.isEmpty());
    EXPECT_EQ(empty.getEnclosingRect(), odb::Rect());
    EXPECT_TRUE(empty.getRects().empty());
    EXPECT_TRUE(empty.getPolygons().empty());
    EXPECT_TRUE(empty.getEdges().empty());
    EXPECT_TRUE(empty.bloat({10, 10, 10, 10}).isEmpty());
    EXPECT_TRUE(empty.fillHoles().isEmpty());
    EXPECT_EQ(empty.getMarginBeyond(odb::Rect(0, 0, 10, 10), odb::Point(1, 0)),
              0);
    EXPECT_FALSE(
        empty.isOnInteriorWall(odb::Rect(0, 0, 10, 10), odb::Point(1, 0)));
    EXPECT_TRUE(empty.contains(Region()));
    EXPECT_FALSE(empty.contains(Region(odb::Rect(0, 0, 10, 10))));
  }
}

// The same L can be built from its outline, from a list of outlines, or from
// the overlapping rects that make it up.
TEST_F(TestRegion, ARegionCanBeBuiltFromRectsOrPolygons)
{
  const Region from_rect(odb::Rect(0, 0, 4000, 2000));
  EXPECT_THAT(from_rect.getRects(), ElementsAre(odb::Rect(0, 0, 4000, 2000)));

  const Region from_polygon(lShape());
  EXPECT_EQ(from_polygon.getEnclosingRect(), odb::Rect(0, 0, 4000, 4000));
  EXPECT_EQ(from_polygon.getPolygons().size(), 1u);

  const Region from_rects(std::vector<odb::Rect>{
      odb::Rect(0, 0, 4000, 2000),
      odb::Rect(0, 0, 2000, 4000),
  });
  const Region from_polygons(std::vector<odb::Polygon>{lShape()});
  for (const Region& l : {from_rects, from_polygons}) {
    EXPECT_TRUE(l.contains(from_polygon));
    EXPECT_TRUE(from_polygon.contains(l));
  }
}

// -------- Boolean operations --------

TEST_F(TestRegion, BooleanOperationsCombineTheAreas)
{
  const Region a(odb::Rect(0, 0, 2000, 1000));
  const Region b(odb::Rect(1000, 0, 3000, 1000));

  EXPECT_THAT(a.intersect(b).getRects(),
              ElementsAre(odb::Rect(1000, 0, 2000, 1000)));
  EXPECT_THAT(a.intersect(odb::Rect(1500, 0, 5000, 500)).getRects(),
              ElementsAre(odb::Rect(1500, 0, 2000, 500)));
  EXPECT_TRUE(a.intersect(Region(odb::Rect(5000, 0, 6000, 1000))).isEmpty());
  EXPECT_THAT(a.subtract(b).getRects(),
              ElementsAre(odb::Rect(0, 0, 1000, 1000)));
  EXPECT_THAT(a.unite(b).getRects(), ElementsAre(odb::Rect(0, 0, 3000, 1000)));

  EXPECT_TRUE(a.unite(b).contains(a));
  EXPECT_FALSE(a.contains(b));
}

// -------- bloat / fillHoles --------

// Each side moves by its own margin; a negative margin pulls it in.
TEST_F(TestRegion, BloatMovesEachSideByItsOwnMargin)
{
  const Region region(odb::Rect(1000, 1000, 3000, 2000));

  EXPECT_EQ(region.bloat({.left = 100, .bottom = 200, .right = 300, .top = 400})
                .getEnclosingRect(),
            odb::Rect(900, 800, 3300, 2400));
  EXPECT_EQ(
      region.bloat({.left = -100, .bottom = -200, .right = -300, .top = -400})
          .getEnclosingRect(),
      odb::Rect(1100, 1200, 2700, 1600));
  EXPECT_EQ(
      region.bloat({.left = 100, .bottom = -200, .right = -300, .top = 400})
          .getEnclosingRect(),
      odb::Rect(900, 1200, 2700, 2400));

  // Over-shrinking collapses a region to empty.
  EXPECT_TRUE(
      region.bloat({.left = -2000, .bottom = 0, .right = -2000, .top = 0})
          .isEmpty());

  // Bloating an L-shape moves its concave corner inward (shrinking the notch),
  // rather than expanding into the full bounding box.
  const Region l(lShape());
  const Region bloated_l
      = l.bloat({.left = 100, .bottom = 200, .right = 300, .top = 400});
  const Region expected_l(std::vector<odb::Rect>{
      odb::Rect(-100, -200, 4300, 2400),
      odb::Rect(-100, -200, 2300, 4400),
  });
  EXPECT_TRUE(bloated_l.contains(expected_l));
  EXPECT_TRUE(expected_l.contains(bloated_l));
  // Concave notch beyond bloat [2300..4300, 2400..4400] remains excluded.
  EXPECT_FALSE(bloated_l.contains(Region(odb::Rect(2400, 2500, 4000, 4000))));
}

// fillHoles closes holes (including multiple holes and an island inside a
// hole), keeps separate pieces separate, and is a no-op on hole-free shapes.
TEST_F(TestRegion, FillHolesKeepsOnlyTheOuterBoundaries)
{
  const odb::Rect hole1(500, 500, 1200, 1200);
  const odb::Rect hole2(1800, 1800, 2500, 2500);
  const odb::Rect island(700, 700, 1000, 1000);
  const Region holed = Region(odb::Rect(0, 0, 3000, 3000))
                           .subtract(Region(hole1))
                           .subtract(Region(hole2))
                           .unite(Region(island));
  const Region other(odb::Rect(5000, 0, 6000, 1000));
  ASSERT_FALSE(holed.contains(Region(hole1)));
  ASSERT_FALSE(holed.contains(Region(hole2)));

  const Region filled = holed.unite(other).fillHoles();
  EXPECT_EQ(filled.getPolygons().size(), 2u);
  EXPECT_THAT(filled.getRects(),
              ::testing::UnorderedElementsAre(odb::Rect(0, 0, 3000, 3000),
                                              odb::Rect(5000, 0, 6000, 1000)));
  // No-op on hole-free L-shape.
  const Region l(lShape());
  EXPECT_TRUE(l.fillHoles().contains(l));
  EXPECT_TRUE(l.contains(l.fillHoles()));
}

// -------- getEdges --------

// A rect has four edges, walked counter-clockwise with the outward normal on
// each, and every corner convex.
TEST_F(TestRegion, GetEdgesOfARectWalkItsSides)
{
  const Region region(odb::Rect(0, 0, 4000, 2000));

  const std::vector<EdgeTuple> expected{
      {{0, 0}, {4000, 0}, {0, -1}, true, true},
      {{4000, 0}, {4000, 2000}, {1, 0}, true, true},
      {{4000, 2000}, {0, 2000}, {0, 1}, true, true},
      {{0, 2000}, {0, 0}, {-1, 0}, true, true},
  };
  EXPECT_THAT(edgeTuples(region), UnorderedElementsAreArray(expected));
}

// The L has one concave corner, at the inside of the notch, where the two
// notch walls meet.
TEST_F(TestRegion, GetEdgesMarksTheConcaveCornerOfAnL)
{
  const Region region(lShape());

  const std::vector<EdgeTuple> expected{
      {{0, 0}, {4000, 0}, {0, -1}, true, true},
      {{4000, 0}, {4000, 2000}, {1, 0}, true, true},
      {{4000, 2000}, {2000, 2000}, {0, 1}, true, false},
      {{2000, 2000}, {2000, 4000}, {1, 0}, false, true},
      {{2000, 4000}, {0, 4000}, {0, 1}, true, true},
      {{0, 4000}, {0, 0}, {-1, 0}, true, true},
  };
  EXPECT_THAT(edgeTuples(region), UnorderedElementsAreArray(expected));

  for (const Region::Edge& edge : region.getEdges()) {
    EXPECT_EQ(edge.isHorizontal(), edge.normal.x() == 0);
  }
}

// Vertices in the middle of a straight run are merged away, so an edge always
// runs corner to corner -- whether they come from the outline or from rows
// stacked to make the region.
TEST_F(TestRegion, GetEdgesMergesCollinearVertices)
{
  const Region outline(odb::Polygon(std::vector<odb::Point>{
      {0, 0},
      {2000, 0},
      {4000, 0},
      {4000, 1000},
      {4000, 2000},
      {0, 2000},
  }));
  const Region rows(std::vector<odb::Rect>{
      odb::Rect(0, 0, 4000, 1000),
      odb::Rect(0, 1000, 4000, 2000),
  });
  const Region rect(odb::Rect(0, 0, 4000, 2000));

  EXPECT_THAT(edgeTuples(outline), UnorderedElementsAreArray(edgeTuples(rect)));
  EXPECT_THAT(edgeTuples(rows), UnorderedElementsAreArray(edgeTuples(rect)));
}

// A U-shape has two adjacent concave corners, so the bottom of its notch has
// convex_at_start == false && convex_at_end == false. Also check getEdges on
// disjoint multi-polygon and holed regions.
TEST_F(TestRegion, GetEdgesHandlesUShapeAdjacentConcaveCornersHolesAndDisjoint)
{
  const Region u_shape(std::vector<odb::Rect>{
      odb::Rect(0, 0, 6000, 2000),
      odb::Rect(0, 2000, 2000, 6000),
      odb::Rect(4000, 2000, 6000, 6000),
  });
  bool found_double_concave = false;
  for (const Region::Edge& e : u_shape.getEdges()) {
    if (e.start == odb::Point(4000, 2000) && e.end == odb::Point(2000, 2000)) {
      EXPECT_EQ(e.normal, odb::Point(0, 1));
      EXPECT_FALSE(e.convex_at_start);
      EXPECT_FALSE(e.convex_at_end);
      found_double_concave = true;
    }
  }
  EXPECT_TRUE(found_double_concave);

  // Disjoint two-rect region produces 8 edges (4 per polygon).
  const Region two_rects(std::vector<odb::Rect>{
      odb::Rect(0, 0, 1000, 1000),
      odb::Rect(3000, 0, 4000, 1000),
  });
  EXPECT_EQ(two_rects.getEdges().size(), 8u);

  // Holed square is represented as a single keyholed polygon: 4 outer + 4 hole
  // + 2 opposing keyhole-bridge edges = 10 edges.
  const Region holed = Region(odb::Rect(0, 0, 4000, 4000))
                           .subtract(Region(odb::Rect(1000, 1000, 3000, 3000)));
  EXPECT_EQ(holed.getEdges().size(), 10u);
}

// -------- getMarginBeyond --------

// The margin is how far the whole face can move outward before any of it
// leaves the region.
TEST_F(TestRegion, GetMarginBeyondMeasuresHowFarTheFaceCanMove)
{
  const Region region(lShape());
  const odb::Rect inside(500, 500, 1000, 1000);

  EXPECT_EQ(region.getMarginBeyond(inside, odb::Point(0, 1)), 3000);
  EXPECT_EQ(region.getMarginBeyond(inside, odb::Point(1, 0)), 3000);
  EXPECT_EQ(region.getMarginBeyond(inside, odb::Point(0, -1)), 500);
  EXPECT_EQ(region.getMarginBeyond(inside, odb::Point(-1, 0)), 500);

  // Below the notch the region stops at the notch floor.
  EXPECT_EQ(region.getMarginBeyond(odb::Rect(2500, 500, 3500, 1500),
                                   odb::Point(0, 1)),
            500);
  // A face that straddles the notch wall is held back by the part of it
  // under the notch.
  EXPECT_EQ(region.getMarginBeyond(odb::Rect(1500, 500, 2500, 1000),
                                   odb::Point(0, 1)),
            1000);

  // Face already on the boundary has margin 0; face strictly outside also 0.
  EXPECT_EQ(
      region.getMarginBeyond(odb::Rect(0, 500, 500, 1000), odb::Point(-1, 0)),
      0);
  EXPECT_EQ(region.getMarginBeyond(odb::Rect(3000, 3000, 3500, 3500),
                                   odb::Point(1, 0)),
            0);

  // Bottom-left notch tests (-1, 0) and (0, -1) directions against a notch.
  const Region bl_notch = Region(odb::Rect(0, 0, 4000, 4000))
                              .subtract(Region(odb::Rect(0, 0, 2000, 2000)));
  EXPECT_EQ(bl_notch.getMarginBeyond(odb::Rect(2500, 500, 3500, 1500),
                                     odb::Point(-1, 0)),
            500);
  EXPECT_EQ(bl_notch.getMarginBeyond(odb::Rect(500, 2500, 1500, 3500),
                                     odb::Point(0, -1)),
            500);

  // Face approaching an interior hole stops at the hole wall.
  const Region holed = Region(odb::Rect(0, 0, 4000, 4000))
                           .subtract(Region(odb::Rect(1500, 1500, 2500, 2500)));
  EXPECT_EQ(
      holed.getMarginBeyond(odb::Rect(500, 1600, 1000, 2400), odb::Point(1, 0)),
      500);
}

// A face with no extent across its normal has nothing to move.
TEST_F(TestRegion, GetMarginBeyondADegenerateFaceIsZero)
{
  const Region region(lShape());
  EXPECT_EQ(
      region.getMarginBeyond(odb::Rect(500, 500, 500, 1000), odb::Point(0, 1)),
      0);
  EXPECT_EQ(
      region.getMarginBeyond(odb::Rect(500, 500, 1000, 500), odb::Point(1, 0)),
      0);
}

// The edge form measures from the edge's span along its own normal,
// whichever way round the edge runs (both horizontal and vertical edges).
TEST_F(TestRegion, GetMarginBeyondAnEdgeUsesItsSpanAndNormal)
{
  const Region region(lShape());

  Region::Edge edge;
  edge.start = odb::Point(500, 1000);
  edge.end = odb::Point(1000, 1000);
  edge.normal = odb::Point(0, 1);
  EXPECT_EQ(region.getMarginBeyond(edge), 3000);

  std::swap(edge.start, edge.end);
  EXPECT_EQ(region.getMarginBeyond(edge), 3000);

  // Vertical edge facing (+1, 0).
  Region::Edge v_edge;
  v_edge.start = odb::Point(1000, 500);
  v_edge.end = odb::Point(1000, 1500);
  v_edge.normal = odb::Point(1, 0);
  EXPECT_EQ(region.getMarginBeyond(v_edge), 3000);
  std::swap(v_edge.start, v_edge.end);
  EXPECT_EQ(region.getMarginBeyond(v_edge), 3000);
}

// -------- isOnInteriorWall --------

// The walls of the notch are interior walls on all 4 normal directions,
// including rails overhanging an outer edge whose clipped face sits on a wall.
TEST_F(TestRegion, AFaceOnTheNotchIsOnAnInteriorWall)
{
  const Region region(lShape());

  EXPECT_TRUE(region.isOnInteriorWall(odb::Rect(1500, 3000, 2000, 3500),
                                      odb::Point(1, 0)));
  EXPECT_TRUE(region.isOnInteriorWall(odb::Rect(2500, 1500, 3500, 2000),
                                      odb::Point(0, 1)));

  // Overhanging rail clipping (polygon.cpp:354-366):
  // Rail overhangs outer left edge (x=-200..2000) with right face on notch
  // wall x=2000 -> clipped to [0..2000], face still 2000 -> true!
  EXPECT_TRUE(region.isOnInteriorWall(odb::Rect(-200, 3000, 2000, 3500),
                                      odb::Point(1, 0)));
  // Rail overhangs outer left edge (x=-200..500) with right face strictly
  // inside at x=500 -> clipped to [0..500], has room to grow -> false!
  EXPECT_FALSE(region.isOnInteriorWall(odb::Rect(-200, 1000, 500, 1500),
                                       odb::Point(1, 0)));

  // Bottom-left notch tests (-1, 0) and (0, -1) interior walls!
  const Region bl_notch = Region(odb::Rect(0, 0, 4000, 4000))
                              .subtract(Region(odb::Rect(0, 0, 2000, 2000)));
  EXPECT_TRUE(bl_notch.isOnInteriorWall(odb::Rect(2000, 500, 2500, 1500),
                                        odb::Point(-1, 0)));
  EXPECT_TRUE(bl_notch.isOnInteriorWall(odb::Rect(500, 2000, 1500, 2500),
                                        odb::Point(0, -1)));
  // Plain rectangle has no interior walls on any side.
  const Region rect(odb::Rect(0, 0, 4000, 4000));
  EXPECT_FALSE(
      rect.isOnInteriorWall(odb::Rect(0, 1000, 1000, 2000), odb::Point(-1, 0)));
  EXPECT_FALSE(rect.isOnInteriorWall(odb::Rect(3000, 1000, 4000, 2000),
                                     odb::Point(1, 0)));
  EXPECT_FALSE(
      rect.isOnInteriorWall(odb::Rect(1000, 0, 2000, 1000), odb::Point(0, -1)));
  EXPECT_FALSE(rect.isOnInteriorWall(odb::Rect(1000, 3000, 2000, 4000),
                                     odb::Point(0, 1)));
}

// Only faces on the notch count: not one on the bounding box, not one with
// room to move, not one on a shape outside the region, and not one that
// overhangs the wall rather than stopping at it.
TEST_F(TestRegion, OtherFacesAreNotOnAnInteriorWall)
{
  const Region region(lShape());

  EXPECT_FALSE(region.isOnInteriorWall(odb::Rect(0, 1000, 500, 1500),
                                       odb::Point(-1, 0)));
  EXPECT_FALSE(region.isOnInteriorWall(odb::Rect(500, 500, 1000, 1000),
                                       odb::Point(1, 0)));
  EXPECT_FALSE(region.isOnInteriorWall(odb::Rect(3000, 3000, 3500, 3500),
                                       odb::Point(-1, 0)));
  EXPECT_FALSE(region.isOnInteriorWall(odb::Rect(1500, 3000, 2500, 3500),
                                       odb::Point(1, 0)));
}

// -------- getInstanceOutline --------

// Fixture with an OVERLAP layer for outlines, a routing layer and a tech via
// for obstructions that are not outlines, and a 1000 x 2000 block master.
class TestInstanceOutline : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();
    overlap_ = odb::dbTechLayer::create(
        tech(), "OVERLAP", odb::dbTechLayerType::OVERLAP);
    metal_ = tst::addRoutingLayer(tech(), "M1");
    odb::dbTechLayer* cut = tst::addCutLayer(tech(), "V1");
    odb::dbTechLayer* upper = tst::addRoutingLayer(tech(), "M2");
    via_ = tst::addVia(tech(), "VIA12", metal_, cut, upper);
  }

  odb::dbMaster* makeMacro(const char* name)
  {
    return tst::makeMaster(
        db_->findLib("lib"), name, 1000, 2000, {}, odb::dbMasterType::BLOCK);
  }

  odb::dbInst* place(odb::dbMaster* master,
                     int x,
                     int y,
                     odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    odb::dbInst* inst = odb::dbInst::create(block(), master, "inst");
    inst->setOrient(orient);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    return inst;
  }

  odb::dbTechLayer* overlap_ = nullptr;
  odb::dbTechLayer* metal_ = nullptr;
  odb::dbTechVia* via_ = nullptr;
};

// A macro that declares no outline is its placed bounding box.
TEST_F(TestInstanceOutline, AMacroWithoutAnOutlineIsItsBoundingBox)
{
  odb::dbMaster* master = makeMacro("plain");
  odb::dbBox::create(master, metal_, 0, 0, 1000, 2000);

  EXPECT_THAT(getInstanceOutline(place(master, 100, 200)).getRects(),
              ElementsAre(odb::Rect(100, 200, 1100, 2200)));
}

// An OVERLAP polygon is the macro's outline, placed with the instance.
// Obstructions on other layers, and via obstructions, are not part of it.
TEST_F(TestInstanceOutline, AnOverlapPolygonIsTheOutline)
{
  odb::dbMaster* master = makeMacro("lshaped");
  odb::dbPolygon::create(
      master,
      overlap_,
      {{0, 0}, {1000, 0}, {1000, 1000}, {500, 1000}, {500, 2000}, {0, 2000}});
  odb::dbBox::create(master, metal_, 0, 0, 1000, 2000);
  odb::dbPolygon::create(
      master, metal_, {{0, 0}, {1000, 0}, {1000, 2000}, {0, 2000}});
  odb::dbBox::create(master, via_, 500, 500);

  const Region outline = getInstanceOutline(place(master, 1000, 0));
  EXPECT_EQ(outline.getEnclosingRect(), odb::Rect(1000, 0, 2000, 2000));
  EXPECT_TRUE(outline.contains(Region(odb::Rect(1000, 1000, 1500, 2000))));
  EXPECT_FALSE(outline.contains(Region(odb::Rect(1500, 1000, 2000, 2000))));
}

// OVERLAP rects make up the outline too, and follow the instance's
// orientation: mirrored about y, the notch moves to the other side.
TEST_F(TestInstanceOutline, OverlapRectsAreTheOutlineInPlacedOrientation)
{
  odb::dbMaster* master = makeMacro("rects");
  odb::dbBox::create(master, overlap_, 0, 0, 1000, 1000);
  odb::dbBox::create(master, overlap_, 0, 1000, 500, 2000);

  const Region outline
      = getInstanceOutline(place(master, 0, 0, odb::dbOrientType::MY));
  EXPECT_EQ(outline.getEnclosingRect(), odb::Rect(0, 0, 1000, 2000));
  EXPECT_TRUE(outline.contains(Region(odb::Rect(500, 1000, 1000, 2000))));
  EXPECT_FALSE(outline.contains(Region(odb::Rect(0, 1000, 500, 2000))));
}

// Verify getInstanceOutline across all 8 orientations on a dbPolygon OVERLAP
// macro, and verify combining a dbPolygon OVERLAP + standalone dbBox OVERLAP
// on one master keeps both without losing the standalone rect.
TEST_F(TestInstanceOutline, OverlapPolygonAllOrientsAndCombinedPolygonPlusRect)
{
  // L-shaped master 1000x2000: bottom [0..1000, 0..1000], left [0..500,
  // 1000..2000]; notch [500..1000, 1000..2000].
  odb::dbMaster* poly_m = makeMacro("poly_all_orients");
  odb::dbPolygon::create(
      poly_m,
      overlap_,
      {{0, 0}, {1000, 0}, {1000, 1000}, {500, 1000}, {500, 2000}, {0, 2000}});

  // Check every orientation against exact transformed L-region!
  for (odb::dbOrientType orient : {
           odb::dbOrientType::R0,
           odb::dbOrientType::R90,
           odb::dbOrientType::R180,
           odb::dbOrientType::R270,
           odb::dbOrientType::MX,
           odb::dbOrientType::MY,
           odb::dbOrientType::MXR90,
           odb::dbOrientType::MYR90,
       }) {
    odb::dbInst* inst = odb::dbInst::create(
        block(), poly_m, (std::string("p_") + orient.getString()).c_str());
    inst->setOrient(orient);
    inst->setLocation(1000, 2000);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

    const odb::dbTransform xf = inst->getTransform();
    odb::Rect r1(0, 0, 1000, 1000);
    odb::Rect r2(0, 1000, 500, 2000);
    xf.apply(r1);
    xf.apply(r2);
    const Region expected(std::vector<odb::Rect>{r1, r2});
    const Region actual = getInstanceOutline(inst);
    EXPECT_THAT(edgeTuples(actual),
                UnorderedElementsAreArray(edgeTuples(expected)))
        << "orient=" << orient.getString();
    odb::dbInst::destroy(inst);
  }

  // Master with BOTH a dbPolygon OVERLAP and an independent dbBox OVERLAP:
  // polygon covers [0..1000, 0..1000] U [0..500, 1000..2000], standalone rect
  // adds [700..1000, 1500..2000].
  odb::dbMaster* combo = makeMacro("poly_plus_rect");
  odb::dbPolygon::create(
      combo,
      overlap_,
      {{0, 0}, {1000, 0}, {1000, 1000}, {500, 1000}, {500, 2000}, {0, 2000}});
  odb::dbBox::create(combo, overlap_, 700, 1500, 1000, 2000);
  const Region combo_out = getInstanceOutline(place(combo, 0, 0));
  EXPECT_TRUE(combo_out.contains(Region(odb::Rect(700, 1500, 1000, 2000))));
  EXPECT_TRUE(combo_out.contains(Region(odb::Rect(0, 1000, 500, 2000))));
  EXPECT_FALSE(combo_out.contains(Region(odb::Rect(550, 1050, 650, 1450))));
}

// End-to-end odb::lefin round-trip parsing LEF OBS LAYER OVERLAP POLYGON.
TEST_F(TestInstanceOutline, OverlapPolygonFromLefRoundTrip)
{
  const std::string lef = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS

LAYER OVERLAP
  TYPE OVERLAP ;
END OVERLAP

MACRO L_POLY_LEF
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 4.0 BY 4.0 ;
  OBS
    LAYER OVERLAP ;
      POLYGON 0.0 0.0 4.0 0.0 4.0 2.0 2.0 2.0 2.0 4.0 0.0 4.0 ;
  END
END L_POLY_LEF

END LIBRARY
)";

  const auto lef_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_polygon_test.lef";
  {
    std::ofstream ofs(lef_path);
    ofs << lef;
  }
  auto ldb = makeUniqueDb(getLogger());
  odb::lefin reader(
      ldb.get(), getLogger(), /*ignore_non_routing_layers=*/false);
  odb::dbLib* llib = reader.createTechAndLib("t", "l", lef_path.c_str());
  ASSERT_NE(llib, nullptr);
  auto* lchip = odb::dbChip::create(ldb.get(), ldb->getTech());
  auto* lblock = odb::dbBlock::create(lchip, "top");
  lblock->setDefUnits(1000);

  auto* inst
      = odb::dbInst::create(lblock, llib->findMaster("L_POLY_LEF"), "u_l");
  inst->setOrient(odb::dbOrientType::R90);
  inst->setLocation(1000, 1000);
  inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  const Region out = getInstanceOutline(inst);
  // Under R90 at (1000,1000), notch [2..4, 2..4] rotates to [1000..3000,
  // 3000..5000] (top-left)!
  EXPECT_EQ(out.getEnclosingRect(), odb::Rect(1000, 1000, 5000, 5000));
  EXPECT_FALSE(out.contains(Region(odb::Rect(1100, 3100, 2900, 4900))));
  EXPECT_TRUE(out.contains(Region(odb::Rect(3100, 3100, 4900, 4900))));
}

// A non-rectilinear OVERLAP polygon (such as a 3-vertex triangle) cannot be
// represented in Manhattan-only Region, so getInstanceOutline falls back to
// the instance bounding box.
TEST_F(TestInstanceOutline, NonRectilinearOverlapPolygonFallsBackToBoundingBox)
{
  odb::dbMaster* master = makeMacro("triangle");
  odb::dbPolygon::create(master, overlap_, {{0, 0}, {1000, 0}, {0, 2000}});

  EXPECT_THAT(getInstanceOutline(place(master, 100, 200)).getRects(),
              ElementsAre(odb::Rect(100, 200, 1100, 2200)));

  odb::dbMaster* mixed = makeMacro("mixed");
  odb::dbPolygon::create(
      mixed, overlap_, {{0, 0}, {500, 0}, {500, 1000}, {0, 1000}});
  odb::dbPolygon::create(mixed, overlap_, {{500, 0}, {1000, 0}, {500, 1000}});
  odb::dbInst* inst2 = odb::dbInst::create(block(), mixed, "inst2");
  inst2->setLocation(100, 200);
  inst2->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  EXPECT_THAT(getInstanceOutline(inst2).getRects(),
              ElementsAre(odb::Rect(100, 200, 1100, 2200)));
}

// Covers the remaining isRectilinear() branches in getInstanceOutline():
// - Exact 4-vertex rectilinear OVERLAP polygon stays rectilinear (not bbox).
// - 5-vertex chamfered OVERLAP polygon whose ONLY diagonal edge is the closing
//   wrap-around edge (last -> first) falls back to the instance bounding box.
// - A non-rectilinear polygon on a non-OVERLAP routing layer is ignored and
//   does not force a rectilinear OVERLAP outline to fall back.
TEST_F(TestInstanceOutline, OverlapPolygonRectilinearBoundaryAndDiagonalEdge)
{
  // 1) 4-vertex rectilinear OVERLAP smaller than the 1000x2000 master bbox.
  odb::dbMaster* rect_poly = makeMacro("rect_4v");
  odb::dbPolygon::create(
      rect_poly, overlap_, {{0, 0}, {500, 0}, {500, 1000}, {0, 1000}});
  EXPECT_THAT(getInstanceOutline(place(rect_poly, 100, 200)).getRects(),
              ElementsAre(odb::Rect(100, 200, 600, 1200)));

  // 2) 5-vertex chamfered OVERLAP where edges 0..3 are axis-aligned and only
  //    the wrap-around edge (0,500) -> (500,0) is diagonal -> falls back to
  //    full 1000x2000 bbox.
  odb::dbMaster* chamfer = makeMacro("chamfer_closing_diag");
  odb::dbPolygon::create(
      chamfer,
      overlap_,
      {{500, 0}, {1000, 0}, {1000, 2000}, {0, 2000}, {0, 500}});
  odb::dbInst* chamfer_inst = odb::dbInst::create(block(), chamfer, "u_chamf");
  chamfer_inst->setLocation(100, 200);
  chamfer_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  EXPECT_THAT(getInstanceOutline(chamfer_inst).getRects(),
              ElementsAre(odb::Rect(100, 200, 1100, 2200)));

  // 3) Diagonal polygon on a routing layer (not OVERLAP) alongside a
  //    rectilinear L-shaped OVERLAP polygon -> keeps the L-shaped outline.
  odb::dbMaster* non_ovl = makeMacro("diag_on_m1");
  odb::dbPolygon::create(
      non_ovl,
      overlap_,
      {{0, 0}, {1000, 0}, {1000, 1000}, {500, 1000}, {500, 2000}, {0, 2000}});
  odb::dbPolygon::create(non_ovl, metal_, {{0, 0}, {1000, 0}, {0, 2000}});
  odb::dbInst* non_ovl_inst = odb::dbInst::create(block(), non_ovl, "u_nonovl");
  non_ovl_inst->setLocation(100, 200);
  non_ovl_inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  const Region non_ovl_out = getInstanceOutline(non_ovl_inst);
  EXPECT_FALSE(non_ovl_out.contains(Region(odb::Rect(650, 1250, 1050, 2150))));
  EXPECT_TRUE(non_ovl_out.contains(Region(odb::Rect(150, 1250, 550, 2150))));
}

}  // namespace
}  // namespace pdn
