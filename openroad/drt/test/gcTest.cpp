// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2026, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "db/drObj/drFig.h"
#include "db/drObj/drNet.h"
#include "db/drObj/drShape.h"
#include "db/drObj/drVia.h"
#include "db/gcObj/gcNet.h"
#include "db/infra/frSegStyle.h"
#include "db/obj/frBPin.h"
#include "db/obj/frBTerm.h"
#include "db/obj/frBoundary.h"
#include "db/obj/frInstTerm.h"
#include "db/obj/frMarker.h"
#include "db/obj/frNet.h"
#include "db/obj/frShape.h"
#include "db/obj/frVia.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frLookupTbl.h"
#include "db/tech/frViaDef.h"
#include "dr/FlexDR.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gc/FlexGC.h"
#include "gc/GCRouteContext.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

using odb::dbTechLayerType;

namespace drt {
namespace {

// Fixture for GC tests
struct GCFixture : public Fixture
{
  GCFixture() : worker(design->getTech(), logger.get(), router_cfg.get()) {}

  void testMarker(frMarker* marker,
                  frLayerNum layer_num,
                  frConstraintTypeEnum type,
                  const odb::Rect& expected_bbox)
  {
    odb::Rect bbox = marker->getBBox();

    EXPECT_EQ(marker->getLayerNum(), layer_num);
    EXPECT_TRUE(marker->getConstraint());
    EXPECT_EQ(marker->getConstraint()->typeId(), type);

    EXPECT_EQ(bbox, expected_bbox);
  }

  void runGC()
  {
    // Needs to be run after all the objects are created but before gc
    initRegionQuery();

    // Run the GC engine
    const odb::Rect work(0, 0, 2000, 2000);
    worker.setExtBox(work);
    worker.setDrcBox(work);

    worker.init(design.get());
    worker.main();
  }

  drc::FlexGCWorker worker;
};

template <typename T>
class FixtureWithParam : public GCFixture,
                         public ::testing::WithParamInterface<T>
{
};

class GCWorkerBoundaryFixture : public FixtureWithParam<std::tuple<bool, bool>>
{
 protected:
  odb::Point point(int x, int y)
  {
    return std::get<0>(GetParam()) ? odb::Point(y, x) : odb::Point(x, y);
  }

  odb::Rect box(int xl, int yl, int xh, int yh)
  {
    return odb::Rect(point(xl, yl), point(xh, yh));
  }

  frLayerNum metalLayer() { return std::get<1>(GetParam()) ? 6 : 4; }

  void makeBoundaryDesign(bool connected, int wire_y = 3300)
  {
    auto* tech = design->getTech();
    tech->setDBUPerUU(2000);
    addLayer(tech, "v1", dbTechLayerType::CUT);
    addLayer(tech, "m2", dbTechLayerType::ROUTING);
    addLayer(tech, "v2", dbTechLayerType::CUT);
    addLayer(tech, "m3", dbTechLayerType::ROUTING);
    fr2DLookupTbl<frCoord, frCoord, frCoord> spacing_table(
        "WIDTH", {0}, "PARALLELRUNLENGTH", {0}, {{140}});
    auto spacing = std::make_unique<frSpacingTablePrlConstraint>(spacing_table);
    tech->getLayer(metalLayer())->setMinSpacing(spacing.get());
    tech->addUConstraint(std::move(spacing));

    auto* via = makeViaDef("v2", 5, point(-70, -140), point(70, 140));
    static_cast<frRect*>(via->getCutFigs()[0].get())
        ->setBBox(odb::Rect(-70, -70, 70, 70));
    auto* narrow = std::get<1>(GetParam()) ? via->getLayer2Figs()[0].get()
                                           : via->getLayer1Figs()[0].get();
    auto* wide = std::get<1>(GetParam()) ? via->getLayer1Figs()[0].get()
                                         : via->getLayer2Figs()[0].get();
    static_cast<frRect*>(narrow)->setBBox(box(-70, -140, 70, 140));
    static_cast<frRect*>(wide)->setBBox(box(-140, -70, 140, 70));

    auto* net = makeNet("n1");
    makeVia(via, net, point(27290, 3020));
    makePathsegExt(
        net, metalLayer(), point(27290, wire_y), point(27670, wire_y), 140);
    if (connected) {
      makePathsegExt(
          net, metalLayer(), point(27290, 2740), point(27290, wire_y), 140);
    }
    initRegionQuery();
  }

  void runBoundaryGC(int ext_min)
  {
    worker.setExtBox(box(ext_min, -2000, 52000, 26000));
    worker.setDrcBox(box(28900, -500, 50500, 24500));
    worker.init(design.get());
    worker.main();
  }
};

TEST_P(GCWorkerBoundaryFixture, connected_metal_outside_context)
{
  makeBoundaryDesign(true);
  // The wide landing reaches 27430, selecting the whole via. The narrow
  // landing and its connecting wire end at 27360, outside this context.
  runBoundaryGC(27400);
  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_P(GCWorkerBoundaryFixture, connected_metal_touching_context)
{
  makeBoundaryDesign(true);
  runBoundaryGC(27360);
  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_P(GCWorkerBoundaryFixture, connected_metal_crossing_context)
{
  makeBoundaryDesign(true);
  runBoundaryGC(27300);
  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_P(GCWorkerBoundaryFixture, real_gap)
{
  makeBoundaryDesign(false);
  worker.setExtBox(box(27000, 2500, 28000, 4000));
  // The genuine marker straddles the checking-region boundary.
  worker.setDrcBox(box(27290, 2700, 27900, 3900));
  worker.init(design.get());
  worker.main();
  const auto& markers = worker.getMarkers();
  ASSERT_EQ(markers.size(), 1);
  testMarker(markers.front().get(),
             metalLayer(),
             frConstraintTypeEnum::frcSpacingTablePrlConstraint,
             box(27220, 3160, 27360, 3230));
}

TEST_P(GCWorkerBoundaryFixture, legal_gap)
{
  makeBoundaryDesign(false, 3370);
  runBoundaryGC(27000);
  EXPECT_TRUE(worker.getMarkers().empty());
}

INSTANTIATE_TEST_SUITE_P(Boundary,
                         GCWorkerBoundaryFixture,
                         ::testing::Combine(::testing::Bool(),
                                            ::testing::Bool()));

class GCViaContextFixture : public FixtureWithParam<int>
{
};

TEST_P(GCViaContextFixture, imports_intersecting_figures)
{
  const int index = GetParam();
  const int layer = 2 + index % 3;
  const int offsets[] = {-201, -100, -50, 100, 1101};
  const int offset = offsets[(index / 3) % 5];
  const bool transpose = index >= 15;
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING);
  auto* via = makeViaDef("V1", 3, {100, 100}, {200, 200});
  odb::Rect local(offset, 100, offset + 100, 200);
  if (transpose) {
    local = odb::Rect(100, offset, 200, offset + 100);
  }
  frShape* figure = nullptr;
  if (layer == 2) {
    figure = via->getLayer1Figs()[0].get();
  } else if (layer == 3) {
    figure = via->getCutFigs()[0].get();
  } else {
    figure = via->getLayer2Figs()[0].get();
  }
  static_cast<frRect*>(figure)->setBBox(local);
  auto outside = std::make_unique<frRect>();
  outside->setLayerNum(layer);
  outside->setBBox(odb::Rect(3000, 3000, 3100, 3100));
  if (layer == 2) {
    via->addLayer1Fig(std::move(outside));
  } else if (layer == 3) {
    via->addCutFig(std::move(outside));
  } else {
    via->addLayer2Fig(std::move(outside));
  }
  auto* net = makeNet("signal");
  makeVia(via, net, {10000, 10000});
  initRegionQuery();
  worker.setExtBox(odb::Rect(10000, 10000, 11000, 11000));
  worker.setDrcBox(odb::Rect(10200, 10200, 10800, 10800));
  worker.init(design.get());
  const auto* imported = worker.getNet(net);
  ASSERT_NE(imported, nullptr);
  const bool included = offset == -100 || offset == -50 || offset == 100;
  odb::Rect translated = local;
  odb::dbTransform(odb::Point(10000, 10000)).apply(translated);
  const gtl::rectangle_data<frCoord> expected(translated.xMin(),
                                              translated.yMin(),
                                              translated.xMax(),
                                              translated.yMax());
  if (layer == 3) {
    const auto& rectangles = imported->getRectangles(layer);
    ASSERT_EQ(rectangles.size(), included ? 1 : 0);
    if (included) {
      EXPECT_EQ(rectangles.front(), expected);
    }
  } else {
    using gtl::operators::operator+=;
    using gtl::operators::operator^=;
    auto difference = imported->getPolygons(layer);
    gtl::polygon_90_set_data<frCoord> expected_set;
    if (included) {
      expected_set += expected;
    }
    difference ^= expected_set;
    EXPECT_TRUE(difference.empty());
  }
}

INSTANTIATE_TEST_SUITE_P(ViaContext,
                         GCViaContextFixture,
                         ::testing::Range(0, 30));

// Two touching metal shape from different nets generate a short
TEST_F(GCFixture, metal_short)
{
  // Setup
  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n2, 2, {500, 0}, {1000, 0});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcShortConstraint,
             odb::Rect(499, -50, 501, 50));
}

/*
 *
 *                     |---------------|(750,200)
 *                     |               |
 *                     |               |
 *                     |     i1        |
 *                     |     OBS       |
 *                     |               |
 *                     |****|(550,90)  |
 *                     | in |          |
 * --------------------|----|--(600,50)|
 * |           (450,40)|****| |        |
 * |         n1        |      |        |
 * --------------------|---------------|
 * (0,-50)        (450,-50)
 */
// short with obs
TEST_F(GCFixture, metal_short_obs)
{
  // Setup
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {600, 0});
  auto [block, master] = makeMacro("OBS");
  makeMacroObs(block, 450, -50, 750, 200, 2);
  makeMacroPin(block, "in", 450, 40, 550, 90, 2);
  auto i1 = makeInst("i1", block, master);
  auto instTerm = i1->getInstTerms()[0].get();
  instTerm->addToNet(n1);

  n1->addInstTerm(instTerm);
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 3);
  // short of pin+net (450,-50), (550,90)
  // with obs 450,-50), (750,200)
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcShortConstraint,
             odb::Rect(450, -50, 550, 40));

  // shorts of net (0,-50), (600,50)
  // with obs (450,-50), (750,200)
  // 2 max rectangles generated
  testMarker(markers[1].get(),
             2,
             frConstraintTypeEnum::frcShortConstraint,
             odb::Rect(550, -50, 600, 50));
  testMarker(markers[2].get(),
             2,
             frConstraintTypeEnum::frcShortConstraint,
             odb::Rect(450, -50, 600, 40));
}

// Two touching metal shape from the same net must have sufficient
// overlap
TEST_F(GCFixture, metal_non_sufficient)
{
  // Setup
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {0, 500});
  makePathseg(n1, 2, {0, 0}, {500, 0});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcNonSufficientMetalConstraint,
             odb::Rect(0, 0, 50, 50));
}

// Path seg less than min width flags a violation
using MinCutFixture = FixtureWithParam<std::pair<int, bool>>;

TEST_P(MinCutFixture, min_cut)
{
  const auto [spacing, legal] = GetParam();
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeMinimumCut(2, 200, 200, spacing);
  frNet* n1 = makeNet("n1");
  frViaDef* vd1 = makeViaDef("v1", 3, {0, 0}, {200, 200});
  makeVia(vd1, n1, {0, 0});
  makePathseg(n1, 2, {0, 100}, {200, 100}, 200);
  makePathseg(n1, 2, {200, 100}, {400, 100}, 100);
  frViaDef* vd2 = makeViaDef("v2", 3, {0, 0}, {100, 100});
  makeVia(vd2, n1, {400, 50});
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcMinimumcutConstraint,
               odb::Rect(200, 50, 400, 150));
  }
}

INSTANTIATE_TEST_SUITE_P(MinCutSuite,
                         MinCutFixture,
                         testing::Values(std::make_pair(1000, false),
                                         std::make_pair(199, true)));

// Path seg less than min width flags a violation
TEST_F(GCFixture, min_width)
{
  // Setup
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0}, 60);

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcMinWidthConstraint,
             odb::Rect(0, -30, 500, 30));
}

// Abutting Path seg less than min width don't flag a violation
// as their combined width is ok
TEST_F(GCFixture, min_width_combines_shapes)
{
  // Setup
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0}, 60);
  makePathseg(n1, 2, {0, 60}, {500, 60}, 60);

  runGC();

  // Test the results
  EXPECT_EQ(worker.getMarkers().size(), 0);
}

// Check violation for off-grid points
TEST_F(GCFixture, off_grid)
{
  // Setup
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {1, 1}, {501, 1});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(worker.getMarkers().size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcOffGridConstraint,
             odb::Rect(1, -49, 501, 51));
}

// Check violation for corner spacing
TEST_F(GCFixture, corner_basic)
{
  // Setup
  makeCornerConstraint(2);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n1, 2, {500, 200}, {1000, 200});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(worker.getMarkers().size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58CornerSpacingConstraint,
             odb::Rect(500, 50, 500, 150));
}

// Check no violation for corner spacing with EOL spacing
// (same as corner_basic but for eol)
TEST_F(GCFixture, corner_eol_no_violation)
{
  // Setup
  makeCornerConstraint(2, 200);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n1, 2, {500, 200}, {1000, 200});

  runGC();

  // Test the results
  EXPECT_EQ(worker.getMarkers().size(), 0);
}

// Check no violation for corner spacing with PRL > 0
// (same as corner_basic but for n2's pathseg begin pt)
TEST_F(GCFixture, corner_prl_no_violation)
{
  // Setup
  makeCornerConstraint(2);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n1, 2, {400, 200}, {1000, 200});

  runGC();

  // Test the results
  EXPECT_EQ(worker.getMarkers().size(), 0);
}

using CornerToCornerFixture = FixtureWithParam<bool>;

TEST_P(CornerToCornerFixture, corner_to_corner)
{
  const bool legal = GetParam();
  // Setup
  auto con = makeCornerConstraint(2);
  con->setCornerToCorner(legal);

  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 0}, {200, 0});
  makePathseg(n1, 2, {350, 250}, {1000, 250});

  runGC();

  // Test the results
  EXPECT_EQ(worker.getMarkers().size(), (legal ? 0 : 1));
}

INSTANTIATE_TEST_SUITE_P(CornerToCornerSuite,
                         CornerToCornerFixture,
                         testing::Values(true, false));

using ConcaveCornerFixture = FixtureWithParam<std::pair<int, int>>;

// Check violations for corner spacing on concave corners in every orientation.
TEST_P(ConcaveCornerFixture, corner_concave)
{
  const auto [x_sign, y_sign] = GetParam();
  makeCornerConstraint(2, /* no eol */ -1, frCornerTypeEnum::CONCAVE);

  frNet* n1 = makeNet("n1");

  constexpr int base = 1000;

  makePathsegExt(n1,
                 2,
                 {std::min(base, base + x_sign * 500), base},
                 {std::max(base, base + x_sign * 500), base});
  makePathsegExt(n1,
                 2,
                 {base, std::min(base, base + y_sign * 500)},
                 {base, std::max(base, base + y_sign * 500)});
  makePathseg(n1,
              2,
              {std::min(base + x_sign * 200, base + x_sign * 1000),
               base + y_sign * 200},
              {std::max(base + x_sign * 200, base + x_sign * 1000),
               base + y_sign * 200});

  runGC();

  auto& markers = worker.getMarkers();
  ASSERT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58CornerSpacingConstraint,
             odb::Rect(std::min(base + x_sign * 50, base + x_sign * 200),
                       std::min(base + y_sign * 50, base + y_sign * 150),
                       std::max(base + x_sign * 50, base + x_sign * 200),
                       std::max(base + y_sign * 50, base + y_sign * 150)));
}

INSTANTIATE_TEST_SUITE_P(ConcaveCornerSuite,
                         ConcaveCornerFixture,
                         testing::Values(std::make_pair(1, 1),
                                         std::make_pair(1, -1),
                                         std::make_pair(-1, 1),
                                         std::make_pair(-1, -1)));

// Check violation for parallel-run-length (PRL) spacing tables
// This test runs over a variety of width / prl / spacing values
// where the spacing is both legal or illegal.
using SpacingPrlFixture = FixtureWithParam<std::tuple<int, int, int, bool>>;

TEST_P(SpacingPrlFixture, spacing_prl)
{
  const auto [width, prl, spacing, legal] = GetParam();
  // Setup
  makeSpacingConstraint(2);

  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");

  frCoord y = /* n2_width / 2 */ 50 + spacing + width / 2;
  if (!legal) {
    /* move too close making a violation */
    y -= 10;
  }
  makePathseg(n1, 2, {0, y}, {prl, y}, width);
  makePathseg(n2, 2, {0, 0}, {500, 0}, 100);

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  if (legal) {
    EXPECT_EQ(worker.getMarkers().size(), 0);
  } else {
    EXPECT_EQ(worker.getMarkers().size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcSpacingTablePrlConstraint,
               odb::Rect(0, 50, prl, y - width / 2));
  }
}

INSTANTIATE_TEST_SUITE_P(
    SpacingPrlSuite,
    SpacingPrlFixture,
    testing::Values(std::make_tuple(100, 300, 100, true),
                    std::make_tuple(100, 500, 200, true),
                    std::make_tuple(220, 300, 300, true),
                    std::make_tuple(220, 500, 400, true),
                    std::make_tuple(100, 300, 100, false),
                    std::make_tuple(100, 500, 200, false),
                    std::make_tuple(220, 300, 300, false),
                    std::make_tuple(220, 500, 400, false)));

// Check violation for spacing two widths with design rule width on macro
// obstruction

using DesignRuleWidthFixture = FixtureWithParam<bool>;

TEST_P(DesignRuleWidthFixture, design_rule_width)
{
  const bool legal = GetParam();
  // Setup
  auto dbLayer = db_tech->findLayer("m1");
  dbLayer->initTwoWidths(2);
  dbLayer->addTwoWidthsIndexEntry(90);
  dbLayer->addTwoWidthsIndexEntry(190);
  dbLayer->addTwoWidthsSpacingTableEntry(0, 0, 0);
  dbLayer->addTwoWidthsSpacingTableEntry(0, 1, 50);
  dbLayer->addTwoWidthsSpacingTableEntry(1, 0, 50);
  dbLayer->addTwoWidthsSpacingTableEntry(1, 1, 150);
  makeSpacingTableTwConstraint(2, {90, 190}, {-1, -1}, {{0, 50}, {50, 100}});
  /*
  WIDTH  90     0      50
  WIDTH 190     50    150
  */
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 50}, {500, 50}, 100);
  auto [block, master] = makeMacro("DRW");
  makeMacroObs(block, 0, 140, 500, 340, 2, legal ? 100 : -1);
  makeInst("i1", block, master);
  /*
  If DESIGNRULEWIDTH is 100
    width(n1) = 100      width(obs) = 100 : reqSpcVal = 0
  legal

  if DESIGNRULEWIDTH is -1 (undefined)
    width(n1) = 100      width(obs) = 200 : reqSpcVal = 100
  illegal
  */
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcSpacingTableTwConstraint,
               odb::Rect(0, 100, 500, 140));
  }
}

INSTANTIATE_TEST_SUITE_P(DesignRuleWidthSuite,
                         DesignRuleWidthFixture,
                         testing::Bool());

// Check for a min step violation.
TEST_F(GCFixture, min_step)
{
  // Setup
  makeMinStepConstraint(2);
  EXPECT_TRUE(design->getTech()->hasMinStepConstraint());

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {200, 0});
  makePathseg(n1, 2, {100, 20}, {200, 20});

  runGC();

  // Test the results
  EXPECT_EQ(worker.getMarkers().size(), 1);
}

// Check for a lef58 style min step violation.  The checker is very
// limited and just supports NOBETWEENEOL style.
TEST_F(GCFixture, min_step58_nobetweeneol)
{
  // Setup
  auto con = makeMinStep58Constraint(2);
  con->setEolWidth(200);
  EXPECT_TRUE(design->getTech()->hasMinStepConstraint());

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n1, 2, {200, 20}, {300, 20});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58MinStepConstraint,
             odb::Rect(200, 50, 300, 70));
}

// Check for a lef58 style min step violation.  The checker is very
// limited and just supports NOBETWEENEOL style.
TEST_F(GCFixture, min_step58_minadjlength)
{
  // Setup
  auto con = makeMinStep58Constraint(2);
  con->setMinAdjacentLength(100);
  con->setNoAdjEol(200);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n1, 2, {200, -30}, {200, 70});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 2);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58MinStepConstraint,
             odb::Rect(150, 50, 500, 70));
  testMarker(markers[1].get(),
             2,
             frConstraintTypeEnum::frcLef58MinStepConstraint,
             odb::Rect(0, 50, 250, 70));
}

// Verify that LEF58_MINSTEP MINADJACENTLENGTH without EXCEPTRECTANGLE flags
// a short 4-edge rectangle by default.
TEST_F(GCFixture, min_step58_minadjlength_rect_enforced_by_default)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(150);
  con->setMinAdjacentLength(200);
  con->setMaxEdges(1);

  frNet* n_rect = makeNet("n_rect");
  makePathseg(n_rect, 2, {100, 100}, {250, 100});

  runGC();

  auto& markers = worker.getMarkers();
  ASSERT_FALSE(markers.empty());
  for (const auto& marker : markers) {
    EXPECT_EQ(marker->getConstraint()->typeId(),
              frConstraintTypeEnum::frcLef58MinStepConstraint);
    EXPECT_EQ(marker->getSrcs().count(n_rect), 1);
  }
}

// Verify that setIgnoreRectMinStep() skips 4-edge rectangles for LEF58_MINSTEP
// MINADJACENTLENGTH while still enforcing it on stepped (> 4-vertex) polygons.
TEST_F(GCFixture, min_step58_minadjlength_ignore_rect)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(150);
  con->setMinAdjacentLength(200);
  con->setMaxEdges(1);

  // Pure 4-edge rectangle (150 x 100): violates without ignore, skipped with
  // setIgnoreRectMinStep().
  frNet* n_rect = makeNet("n_rect");
  makePathseg(n_rect, 2, {100, 100}, {250, 100});

  // Stepped polygon (> 4 vertices): must still be flagged with
  // setIgnoreRectMinStep().
  frNet* n_step = makeNet("n_step");
  makePathseg(n_step, 2, {0, 500}, {500, 500});
  makePathseg(n_step, 2, {200, 470}, {200, 570});

  worker.setIgnoreRectMinStep();
  runGC();

  auto& markers = worker.getMarkers();
  ASSERT_FALSE(markers.empty());
  for (const auto& marker : markers) {
    EXPECT_EQ(marker->getConstraint()->typeId(),
              frConstraintTypeEnum::frcLef58MinStepConstraint);
    EXPECT_EQ(marker->getSrcs().count(n_step), 1);
    EXPECT_EQ(marker->getSrcs().count(n_rect), 0);
  }
}

// Verify that setIgnoreRectMinStep() does not disable LEF 5.7 MINSTEP checks.
TEST_F(GCFixture, min_step_enforced_with_ignore_rect)
{
  makeMinStepConstraint(2);
  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 0}, {200, 0});
  makePathseg(n1, 2, {100, 20}, {200, 20});

  worker.setIgnoreRectMinStep();
  runGC();

  EXPECT_EQ(worker.getMarkers().size(), 1);
}

// NOADJACENTEOL with MINADJACENTLENGTH skips a pure rectangle because no
// concave corner is adjacent to the step edge.
TEST_F(GCFixture, min_step58_noadj_eol_rect_clean)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(240);
  con->setMinAdjacentLength(120);
  con->setNoAdjEol(200);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 0}, {150, 0});

  runGC();

  EXPECT_TRUE(worker.getMarkers().empty());
}

// Verify NOADJACENTEOL with MINADJACENTLENGTH when the next edge is EOL.
TEST_F(GCFixture, min_step58_noadj_eol_concave_boundary)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(240);
  con->setMinAdjacentLength(120);
  con->setNoAdjEol(200);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  // Step (100,100)-(100,150) is 50 long with an EOL top of 100 and a concave
  // neighbor of 120, which equals the threshold and passes.
  makePathseg(n1, 2, {0, 0}, {220, 0}, 200);
  makePathseg(n1, 2, {50, 0}, {50, 150}, 100);
  runGC();
  EXPECT_TRUE(worker.getMarkers().empty());

  // Extending the right end by 10 makes the concave neighbor 130, which flags.
  makePathseg(n1, 2, {220, 0}, {230, 0}, 200);
  runGC();
  ASSERT_EQ(worker.getMarkers().size(), 1);
  EXPECT_EQ(worker.getMarkers()[0]->getConstraint()->typeId(),
            frConstraintTypeEnum::frcLef58MinStepConstraint);
}

// Verify NOADJACENTEOL with MINADJACENTLENGTH when the previous edge is EOL.
TEST_F(GCFixture, min_step58_noadj_eol_prev_concave_boundary)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(240);
  con->setMinAdjacentLength(120);
  con->setNoAdjEol(200);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  // Step (120,150)-(120,100) is 50 long with a previous EOL top of 100 and a
  // concave next neighbor of 120, which equals the threshold and passes.
  makePathseg(n1, 2, {0, 0}, {220, 0}, 200);
  makePathseg(n1, 2, {170, 0}, {170, 150}, 100);
  runGC();
  EXPECT_TRUE(worker.getMarkers().empty());

  // Extending the left end by 10 makes the concave neighbor 130, which flags.
  makePathseg(n1, 2, {-10, 0}, {0, 0}, 200);
  runGC();
  ASSERT_EQ(worker.getMarkers().size(), 1);
  EXPECT_EQ(worker.getMarkers()[0]->getConstraint()->typeId(),
            frConstraintTypeEnum::frcLef58MinStepConstraint);
}

// Single-value MINADJACENTLENGTH without NOADJACENTEOL still flags short
// adjacent edges.
TEST_F(GCFixture, min_step58_minadjlength_single_flags)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(240);
  con->setMinAdjacentLength(200);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 0}, {150, 0}, 100);
  runGC();
  ASSERT_FALSE(worker.getMarkers().empty());
  EXPECT_EQ(worker.getMarkers()[0]->getConstraint()->typeId(),
            frConstraintTypeEnum::frcLef58MinStepConstraint);
}

// Two-value MINADJACENTLENGTH requires one neighbor >= max(d1, d2) and the
// other >= min(d1, d2), regardless of argument order.
TEST_F(GCFixture, min_step58_minadjlength2)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(300);
  con->setMinAdjacentLength(150);
  con->setMinAdjacentLength2(350);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  // Inner step of length 200 has neighbors (350, 150) and top of length 150 has
  // (200, 500). Both pairs meet the exact thresholds.
  makePathseg(n1, 2, {0, 0}, {500, 0}, 300);
  makePathseg(n1, 2, {75, 0}, {75, 350}, 150);

  runGC();
  EXPECT_TRUE(worker.getMarkers().empty());

  con->setMinAdjacentLength(350);
  con->setMinAdjacentLength2(150);
  runGC();
  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_F(GCFixture, min_step58_minadjlength2_violation_min)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(300);
  con->setMinAdjacentLength(350);
  con->setMinAdjacentLength2(150);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  // Inner step of length 200 has neighbors (440, 100), so 100 < 150 flags.
  makePathseg(n1, 2, {0, 0}, {540, 0}, 300);
  makePathseg(n1, 2, {50, 0}, {50, 350}, 100);

  runGC();
  ASSERT_FALSE(worker.getMarkers().empty());
  EXPECT_EQ(worker.getMarkers()[0]->getConstraint()->typeId(),
            frConstraintTypeEnum::frcLef58MinStepConstraint);
}

TEST_F(GCFixture, min_step58_minadjlength2_violation_max)
{
  auto con = makeMinStep58Constraint(2);
  con->setMinStepLength(300);
  con->setMinAdjacentLength(350);
  con->setMinAdjacentLength2(150);
  con->setMaxEdges(1);

  frNet* n1 = makeNet("n1");
  // Inner step of length 200 has neighbors (340, 160), so 340 < 350 flags.
  makePathseg(n1, 2, {0, 0}, {500, 0}, 300);
  makePathseg(n1, 2, {80, 0}, {80, 350}, 160);

  runGC();
  ASSERT_FALSE(worker.getMarkers().empty());
  EXPECT_EQ(worker.getMarkers()[0]->getConstraint()->typeId(),
            frConstraintTypeEnum::frcLef58MinStepConstraint);
}

// Check for a lef58 rect only violation.  The markers are
// the concave corners expanded by min-width and intersected
// with the metal shapes.
TEST_F(GCFixture, rect_only)
{
  // Setup
  makeRectOnlyConstraint(2);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 0}, {500, 0});
  makePathseg(n1, 2, {200, 0}, {200, 100});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 3);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58RectOnlyConstraint,
             odb::Rect(150, -50, 250, 100));
  testMarker(markers[1].get(),
             2,
             frConstraintTypeEnum::frcLef58RectOnlyConstraint,
             odb::Rect(150, -50, 350, 50));
  testMarker(markers[2].get(),
             2,
             frConstraintTypeEnum::frcLef58RectOnlyConstraint,
             odb::Rect(50, -50, 250, 50));
}

using MarkerBoxes = std::set<std::tuple<int, int, int, int>>;

// m1 net with a wire-only T at x=200 and a wire that ends at x=500 in a wider
// via pad, which forms a second T.
struct RectOnlyViaPadFixture : public GCFixture
{
  // Adds v1 and m2, puts the rect-only rule on m1, and returns the via whose
  // pads are wider than a wire.
  frViaDef* makeTech(const bool except_via)
  {
    auto* tech = design->getTech();
    addLayer(tech, "v1", dbTechLayerType::CUT);
    addLayer(tech, "m2", dbTechLayerType::ROUTING);
    makeRectOnlyConstraint(2, except_via);
    return makeViaDef("v1", 3, {-100, -100}, {100, 100});
  }

  void makeLayout(const bool except_via)
  {
    frViaDef* via = makeTech(except_via);
    frNet* n1 = makeNet("n1");
    makePathseg(n1, 2, {0, 0}, {500, 0});
    makePathseg(n1, 2, {200, 0}, {200, 100});
    makeVia(via, n1, {500, 0});
  }

  // Checks the layout as pin access does: the long wire is a fixed pin, and
  // the T wire and the via are the candidate access shapes.
  void runPinAccess(const bool except_via)
  {
    frViaDef* via_def = makeTech(except_via);
    auto [macro, db_master] = makeMacro("M_PIN");
    makeMacroPin(macro, "p", 0, -50, 500, 50, 2);
    auto* inst = makeInst("i1", macro, db_master);
    frNet* n1 = makeNet("n1");
    inst->getInstTerms()[0]->addToNet(n1);
    initRegionQuery();

    frSegStyle style;
    style.setWidth(100);
    style.setBeginStyle(frcTruncateEndStyle, 0);
    style.setEndStyle(frcTruncateEndStyle, 0);
    frPathSeg tee_wire;
    tee_wire.setLayerNum(2);
    tee_wire.setPoints({200, 0}, {200, 100});
    tee_wire.setStyle(style);
    frVia via(via_def, odb::Point(500, 0));

    const odb::Rect work(0, 0, 2000, 2000);
    worker.setExtBox(work);
    worker.setDrcBox(work);
    worker.addTargetObj(inst);
    worker.initPA0(design.get());
    worker.addPAObj(&tee_wire, n1);
    worker.addPAObj(&via, n1);
    worker.initPA1();
    worker.main();
  }

  static MarkerBoxes rectOnlyMarkerBoxes(const drc::FlexGCWorker& gc_worker)
  {
    MarkerBoxes boxes;
    for (const auto& marker : gc_worker.getMarkers()) {
      if (marker->getConstraint()
          && marker->getConstraint()->typeId()
                 == frConstraintTypeEnum::frcLef58RectOnlyConstraint) {
        const odb::Rect box = marker->getBBox();
        boxes.emplace(box.xMin(), box.yMin(), box.xMax(), box.yMax());
      }
    }
    return boxes;
  }

  MarkerBoxes rectOnlyMarkerBoxes() const
  {
    return rectOnlyMarkerBoxes(worker);
  }

  // The rect-only markers the layout should give: with EXCEPTVIA the T on
  // the via pad is exempt.
  MarkerBoxes expectedBoxes(const bool except_via) const
  {
    MarkerBoxes boxes = wire_tee_boxes;
    if (!except_via) {
      boxes.insert(via_pad_boxes.begin(), via_pad_boxes.end());
    }
    return boxes;
  }

  const MarkerBoxes wire_tee_boxes{{50, -50, 250, 50},
                                   {150, -50, 250, 100},
                                   {150, -50, 350, 50}};
  const MarkerBoxes via_pad_boxes{{300, -50, 500, 50},
                                  {400, -100, 500, 50},
                                  {400, -50, 500, 100}};
};

// Without EXCEPTVIA both Ts are violations.
TEST_F(RectOnlyViaPadFixture, via_pad_is_checked)
{
  makeLayout(false);
  runGC();

  EXPECT_EQ(rectOnlyMarkerBoxes(), expectedBoxes(false));
}

// EXCEPTVIA skips the corners on the via pad but still flags the wire-only T.
TEST_F(RectOnlyViaPadFixture, except_via_skips_via_pad)
{
  makeLayout(true);
  runGC();

  EXPECT_EQ(rectOnlyMarkerBoxes(), expectedBoxes(true));
}

// Pin access gets the same result for its candidate shapes.
TEST_F(RectOnlyViaPadFixture, pin_access_via_pad_is_checked)
{
  runPinAccess(false);

  EXPECT_EQ(rectOnlyMarkerBoxes(), expectedBoxes(false));
}

TEST_F(RectOnlyViaPadFixture, pin_access_except_via_skips_via_pad)
{
  runPinAccess(true);

  EXPECT_EQ(rectOnlyMarkerBoxes(), expectedBoxes(true));
}

// Check for a min enclosed area violation.
TEST_F(GCFixture, min_enclosed_area)
{
  // Setup
  makeMinEnclosedAreaConstraint(2);

  frNet* n1 = makeNet("n1");

  makePathsegExt(n1, 2, {0, 0}, {200, 0});
  makePathsegExt(n1, 2, {0, 0}, {0, 200});
  makePathsegExt(n1, 2, {0, 200}, {200, 200});
  makePathsegExt(n1, 2, {200, 0}, {200, 200});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcMinEnclosedAreaConstraint,
             odb::Rect(50, 50, 150, 150));
}

using Lef58AreaFixture = FixtureWithParam<bool>;

TEST_P(Lef58AreaFixture, lef58_area)
{
  const bool legal = GetParam();
  // The wire below provides 200 x 100 = 20000 DBU^2.  Require just under that
  // when legal and just over it when illegal.
  makeLef58AreaConstraint(2, /* area */ legal ? 20000 : 30000);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 100}, {200, 100});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58AreaConstraint,
               odb::Rect(0, 50, 200, 150));
  }
}

INSTANTIATE_TEST_SUITE_P(Lef58AreaSuite, Lef58AreaFixture, testing::Bool());

// Check the LEF58 area EXCEPTRECTANGLE option: the rule is ignored for a
// single-rectangle shape but still applies to a non-rectangular one.  The
// required area is set high so both shapes are below it; only the shape
// decides whether a marker is produced.
using Lef58AreaExceptRectFixture = FixtureWithParam<bool>;

TEST_P(Lef58AreaExceptRectFixture, lef58_area_except_rectangle)
{
  const bool rectangular = GetParam();
  makeLef58AreaConstraint(
      2, /* area */ 100000, /* rect_width */ -1, /* except_rectangle */ true);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 100}, {200, 100});
  if (!rectangular) {
    // Add a stem to turn the wire into a (non-rectangular) T-shape.
    makePathseg(n1, 2, {100, 50}, {100, 300});
  }

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (rectangular) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58AreaConstraint,
               odb::Rect(0, 50, 200, 300));
  }
}

INSTANTIATE_TEST_SUITE_P(Lef58AreaExceptRectSuite,
                         Lef58AreaExceptRectFixture,
                         testing::Bool());

// Same rectangle below the required area, varying only EXCEPTRECTANGLE: with
// it set the rectangle is excepted (no marker); without it the rule applies.
using Lef58AreaExceptRectRectFixture = FixtureWithParam<bool>;

TEST_P(Lef58AreaExceptRectRectFixture, lef58_area_except_rectangle_rect)
{
  const bool except_rectangle = GetParam();
  makeLef58AreaConstraint(
      2, /* area */ 30000, /* rect_width */ -1, except_rectangle);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 100}, {200, 100});  // rectangle, area 20000

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (except_rectangle) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58AreaConstraint,
               odb::Rect(0, 50, 200, 150));
  }
}

INSTANTIATE_TEST_SUITE_P(Lef58AreaExceptRectRectSuite,
                         Lef58AreaExceptRectRectFixture,
                         testing::Bool());

TEST_F(GCFixture, layer_min_area_includes_unconditional_lef58)
{
  frLayer* layer = design->getTech()->getLayer(2);
  odb::dbTechLayer* trim
      = odb::dbTechLayer::create(db_tech, "m2_trim", odb::dbTechLayerType::CUT);
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 100000, -1, true);
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 110000)->setRectWidth(200);
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 120000)->setExceptMinWidth(100);
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 130000)->setExceptEdgeLength(234);
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 140000)->setExceptEdgeLengths({100, 200});
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 150000)->setExceptMinSize({100, 260});
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 160000)->setExceptStep({50, 100});
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 170000)->setOverlap(1);
  EXPECT_EQ(layer->getMinArea(), 0);
  makeLef58AreaConstraint(2, 180000)->setTrimLayer(trim);
  EXPECT_EQ(layer->getMinArea(), 0);

  makeLef58AreaConstraint(2, 30000);
  EXPECT_EQ(layer->getMinArea(), 30000);
  makeLef58AreaConstraint(2, 50000);
  EXPECT_EQ(layer->getMinArea(), 50000);
  auto legacy_small = std::make_unique<frAreaConstraint>(40000);
  layer->setAreaConstraint(legacy_small.get());
  EXPECT_EQ(layer->getMinArea(), 50000);
  auto legacy_large = std::make_unique<frAreaConstraint>(60000);
  layer->setAreaConstraint(legacy_large.get());
  EXPECT_EQ(layer->getMinArea(), 60000);
  constexpr int64_t kLargeArea = 3000000000;
  makeLef58AreaConstraint(2, kLargeArea);
  EXPECT_EQ(layer->getMinArea(), kLargeArea);
  layer->setAreaConstraint(nullptr);
}

// Check for a spacing table influence violation.
TEST_F(GCFixture, spacing_table_infl_vertical)
{
  // Setup
  makeSpacingTableInfluenceConstraint(2, {10}, {{200, 100}});

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {50, 0}, {50, 200});
  makePathseg(n1, 2, {0, 100}, {350, 100});
  makePathseg(n1, 2, {0, 250}, {350, 250});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcSpacingTableInfluenceConstraint,
             odb::Rect(100, 150, 300, 200));
}
// Check for a spacing table influence violation.
TEST_F(GCFixture, spacing_table_infl_horizontal)
{
  // Setup
  makeSpacingTableInfluenceConstraint(2, {10}, {{200, 150}});

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 500}, {500, 500});
  makePathseg(n1, 2, {100, 0}, {100, 500});
  makePathseg(n1, 2, {300, 0}, {300, 500});
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcSpacingTableInfluenceConstraint,
             odb::Rect(150, 250, 250, 450));
}

// Check for a spacing table twowidths violation.
TEST_F(GCFixture, spacing_table_twowidth)
{
  // Setup
  auto dbLayer = db_tech->findLayer("m1");
  dbLayer->initTwoWidths(2);
  dbLayer->addTwoWidthsIndexEntry(90);
  dbLayer->addTwoWidthsIndexEntry(190);
  dbLayer->addTwoWidthsSpacingTableEntry(0, 0, 0);
  dbLayer->addTwoWidthsSpacingTableEntry(0, 1, 50);
  dbLayer->addTwoWidthsSpacingTableEntry(1, 0, 50);
  dbLayer->addTwoWidthsSpacingTableEntry(1, 1, 150);
  makeSpacingTableTwConstraint(2, {90, 190}, {-1, -1}, {{0, 50}, {50, 100}});

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 50}, {500, 50}, 100);
  makePathseg(n1, 2, {0, 240}, {500, 240}, 200);

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcSpacingTableTwConstraint,
             odb::Rect(0, 100, 500, 140));
}

// Check for a SPACING RANGE violation.
using SpacingRangeFixture = FixtureWithParam<std::tuple<int, int, bool>>;

TEST_P(SpacingRangeFixture, spacing_range)
{
  const auto [minWidth, y, legal] = GetParam();
  // Setup
  makeSpacingRangeConstraint(2, 500, minWidth, 400);

  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");

  makePathseg(n1, 2, {0, 50}, {1000, 50});
  makePathseg(n2, 2, {0, y}, {1000, y});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    if (y == 100) {
      EXPECT_EQ(markers[0]->getConstraint()->typeId(),
                frConstraintTypeEnum::frcShortConstraint);
    } else {
      testMarker(markers[0].get(),
                 2,
                 frConstraintTypeEnum::frcSpacingRangeConstraint,
                 odb::Rect(0, 100, 1000, y - 50));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(SpacingRangeSuite,
                         SpacingRangeFixture,
                         testing::Values(std::make_tuple(0, 200, false),
                                         std::make_tuple(200, 200, true),
                                         std::make_tuple(200, 100, false)));

// Check for a SPACING RANGE SAME/DIFF net violation.

using SpacingRangeSameDiffNetFixture = FixtureWithParam<std::pair<bool, bool>>;

TEST_P(SpacingRangeSameDiffNetFixture, spacing_range_same_diff_net)
{
  const auto [samenet, legal] = GetParam();
  // Setup
  makeSpacingRangeConstraint(2, 500, 0, 400);

  frNet* n1 = makeNet("n1");
  frNet* n2 = n1;
  if (!samenet) {
    n2 = makeNet("n2");
  }

  makePathseg(n1, 2, {0, 50}, {1000, 50});
  makePathseg(n2, 2, {0, 200}, {1000, 200});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcSpacingRangeConstraint,
               odb::Rect(0, 100, 1000, 150));
  }
}

INSTANTIATE_TEST_SUITE_P(SpacingRangeSameDiffNetSuite,
                         SpacingRangeSameDiffNetFixture,
                         testing::Values(std::make_pair(false, false),
                                         std::make_pair(true, true)));

// Check for a basic end-of-line (EOL) spacing violation.
using EolBasicFixture = FixtureWithParam<bool>;

TEST_P(EolBasicFixture, eol_basic)
{
  const bool lef58 = GetParam();
  // Setup
  if (lef58) {
    makeLef58SpacingEolConstraint(2);
  } else {
    makeSpacingEndOfLineConstraint(2);
  }

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {500, 0}, {500, 500});
  makePathseg(n1, 2, {0, 700}, {1000, 700});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             lef58 ? frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint
                   : frConstraintTypeEnum::frcSpacingEndOfLineConstraint,
             odb::Rect(450, 500, 550, 650));
}

INSTANTIATE_TEST_SUITE_P(EolBasicSuite, EolBasicFixture, testing::Bool());

// Check for a basic end-of-line (EOL) spacing violation.
TEST_F(GCFixture, eol_endtoend)
{
  // Setup
  auto con = makeLef58SpacingEolConstraint(2);
  auto endToEnd
      = std::make_shared<frLef58SpacingEndOfLineWithinEndToEndConstraint>();
  con->getWithinConstraint()->setEndToEndConstraint(endToEnd);
  endToEnd->setEndToEndSpace(300);
  con->getWithinConstraint()->setSameMask(true);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 50}, {100, 50});
  makePathseg(n1, 2, {350, 50}, {1000, 50});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint,
             odb::Rect(100, 0, 350, 100));
}
// Check for a basic end-of-line (EOL) spacing violation with extension.
TEST_F(GCFixture, eol_endtoend_ext)
{
  // Setup
  auto con = makeLef58SpacingEolConstraint(2);
  auto endToEnd
      = std::make_shared<frLef58SpacingEndOfLineWithinEndToEndConstraint>();
  endToEnd->setEndToEndSpace(300);
  endToEnd->setExtension(50);
  con->getWithinConstraint()->setEndToEndConstraint(endToEnd);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 50}, {100, 50});
  makePathseg(n1, 2, {350, 200}, {1000, 200});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint,
             odb::Rect(100, 100, 350, 150));
}

TEST_F(GCFixture, eol_wrongdirspc)
{
  // Setup
  auto con = makeLef58SpacingEolConstraint(2);
  con->setWrongDirSpace(100);
  db_tech->findLayer("m1")->setDirection(odb::dbTechLayerDir::VERTICAL);
  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 50}, {100, 50});
  makePathseg(n1, 2, {250, 50}, {1000, 50});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 0);
}

using EolExtBasicFixture = FixtureWithParam<std::pair<int, bool>>;

TEST_P(EolExtBasicFixture, eol_ext_basic)
{
  const auto [ext, legal] = GetParam();
  // Setup
  makeEolExtensionConstraint(2, 100, {51, 101}, {20, ext}, false);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 100}, {500, 100});
  makePathseg(n1, 2, {690, 100}, {1000, 100});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    if (markers.size() == 1) {
      testMarker(markers[0].get(),
                 2,
                 frConstraintTypeEnum::frcLef58EolExtensionConstraint,
                 odb::Rect(500, 50, 690, 150));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(EolExtBasicSuite,
                         EolExtBasicFixture,
                         testing::Values(std::make_pair(30, true),
                                         std::make_pair(50, false)));

TEST_F(GCFixture, eol_prlend)
{
  // Setup
  makeLef58SpacingEolConstraint(2,    // layer_num
                                200,  // space
                                200,  // width
                                50,   // within
                                400,  // end_prl_spacing
                                50);  // end_prl

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 50}, {100, 50});
  makePathseg(n1, 2, {320, 100}, {1000, 100});

  // Test if you have a non-prl case when you have prl rule
  // this yields no violation
  makePathseg(n1, 2, {0, 500}, {100, 500});
  makePathseg(n1, 2, {320, 500}, {1000, 500});

  // Test if you have a non-prl case when you have prl rule
  // this still yields a violation
  makePathseg(n1, 2, {0, 1000}, {100, 1000});
  makePathseg(n1, 2, {220, 1000}, {1000, 1000});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 2);
  testMarker(markers[0].get(),
             2,
             frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint,
             odb::Rect(100, 50, 320, 100));
  testMarker(markers[1].get(),
             2,
             frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint,
             odb::Rect(100, 950, 220, 1050));
}

using EolExtParOnlyFixture = FixtureWithParam<bool>;

TEST_P(EolExtParOnlyFixture, eol_ext_paronly)
{
  const bool parOnly = GetParam();
  // Setup
  makeEolExtensionConstraint(2, 100, {101}, {50}, parOnly);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {0, 100}, {500, 100});
  makePathseg(n1, 2, {520, 290}, {910, 290});
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (parOnly) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58EolExtensionConstraint,
               odb::Rect(500, 150, 520, 240));
  }
}

INSTANTIATE_TEST_SUITE_P(EolExtParOnlySuite,
                         EolExtParOnlyFixture,
                         testing::Bool());

// Check for eol keepout violation.
using EolKeepoutFixture = FixtureWithParam<bool>;

TEST_P(EolKeepoutFixture, eol_keepout)
{
  const bool legal = GetParam();
  // Setup
  makeLef58EolKeepOutConstraint(2);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {500, 0}, {500, 500});
  frCoord x_extra = 0;
  if (legal) {
    x_extra = 200;
  }
  makePathseg(n1, 2, {400 + x_extra, 700}, {700 + x_extra, 700});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58EolKeepOutConstraint,
               odb::Rect(450, 500, 550, 650));
  }
}

INSTANTIATE_TEST_SUITE_P(EolKeepoutSuite, EolKeepoutFixture, testing::Bool());

TEST_F(GCFixture, eol_keepout_except_within)
{
  // Setup
  makeLef58EolKeepOutConstraint(2, false, true);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {500, 0}, {500, 500});
  makePathseg(n1, 2, {400, 700}, {700, 700});

  runGC();

  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 0);
}

// Check for eol keepout violation CORNERONLY.
using EolKeepoutCornerFixture = FixtureWithParam<std::tuple<bool, bool>>;

TEST_P(EolKeepoutCornerFixture, eol_keepout_corner)
{
  const auto [concave, legal] = GetParam();
  // Setup
  makeLef58EolKeepOutConstraint(2, true);

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {500, 0}, {500, 500});
  frCoord x_extra = 0;
  if (concave && !legal) {
    makePathseg(n1, 2, {360, 400}, {360, 750});
  }
  if (!concave && !legal) {
    x_extra = 10;
  }
  makePathseg(n1, 2, {400 + x_extra, 700}, {600 + x_extra, 700});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58EolKeepOutConstraint,
               odb::Rect(410, 500, 450, 650));
  }
}

INSTANTIATE_TEST_SUITE_P(EolKeepoutCornerSuite,
                         EolKeepoutCornerFixture,
                         testing::Combine(testing::Bool(), testing::Bool()));

// Check for an end-of-line (EOL) spacing violation involving one
// parallel edge
using EolParallelEdgeFixture = FixtureWithParam<bool>;
TEST_P(EolParallelEdgeFixture, eol_parallel_edge)
{
  const bool lef58 = GetParam();
  // Setup
  if (lef58) {
    makeLef58SpacingEolParEdgeConstraint(
        makeLef58SpacingEolConstraint(2), 200, 200);
  } else {
    makeSpacingEndOfLineConstraint(
        2, /* par_space */ 200, /* par_within */ 200);
  }

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {500, 0}, {500, 500});
  makePathseg(n1, 2, {0, 700}, {1000, 700});
  makePathseg(n1, 2, {300, 0}, {300, 450});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             lef58 ? frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint
                   : frConstraintTypeEnum::frcSpacingEndOfLineConstraint,
             odb::Rect(450, 500, 550, 650));
}

INSTANTIATE_TEST_SUITE_P(EolParallelEdgeSuite,
                         EolParallelEdgeFixture,
                         testing::Bool());

// Check for an end-of-line (EOL) spacing violation involving two
// parallel edges
using EolParallelTwoEdgeFixture = FixtureWithParam<bool>;
TEST_P(EolParallelTwoEdgeFixture, eol_parallel_two_edge)
{
  const bool lef58 = GetParam();
  // Setup
  if (lef58) {
    makeLef58SpacingEolParEdgeConstraint(
        makeLef58SpacingEolConstraint(2), 200, 200, true);
  } else {
    makeSpacingEndOfLineConstraint(2,
                                   /* par_space */ 200,
                                   /* par_within */ 200,
                                   /* two_edges */ true);
  }

  frNet* n1 = makeNet("n1");

  makePathseg(n1, 2, {500, 0}, {500, 500});
  makePathseg(n1, 2, {0, 700}, {1000, 700});
  makePathseg(n1, 2, {300, 0}, {300, 450});
  makePathseg(n1, 2, {700, 0}, {700, 450});

  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             lef58 ? frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint
                   : frConstraintTypeEnum::frcSpacingEndOfLineConstraint,
             odb::Rect(450, 500, 550, 650));
}

INSTANTIATE_TEST_SUITE_P(EolParallelTwoEdgeSuite,
                         EolParallelTwoEdgeFixture,
                         testing::Bool());

using EolMinMaxFixture = FixtureWithParam<std::tuple<bool, bool, bool>>;

TEST_P(EolMinMaxFixture, eol_min_max)
{
  const auto [max, twoSides, legal] = GetParam();
  makeLef58SpacingEolMinMaxLenConstraint(
      makeLef58SpacingEolConstraint(2), 500, max, twoSides);
  frNet* n1 = makeNet("n1");
  frCoord y = 500;
  if (twoSides)  // both sides need to meet minMax for eolSpacing to be
                 // triggered and one of them need to violate minMax for
                 // eolSpacing to be neglected
  {
    if (max && legal) {
      y += 10;  // right(510) > std::max(500) --> minMax violated --> legal
    } else if (!max && !legal) {
      y += 100;  // right(600) & left(500) >= std::min(500) --> minMax is met
                 // --> illegal
    }
  } else if (legal)  // both sides need to violate minMax to have no
                     // eolSpacing violations
  {
    if (max) {
      y += 110;  // right(610) & left(510) > std::max(500)
    } else {
      y -= 10;  // right(490) & left(390) < std::min(500)
    }
  }
  makePathseg(n1, 2, {500, 0}, {500, y});
  makePathseg(n1, 2, {0, 700}, {1000, 700});

  makePathseg(n1, 2, {0, 50}, {450, 50});
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    if (markers.size() == 1) {
      testMarker(markers[0].get(),
                 2,
                 frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint,
                 odb::Rect(450, y, 550, 650));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(EolMinMaxSuite,
                         EolMinMaxFixture,
                         testing::Combine(testing::Bool(),
                                          testing::Bool(),
                                          testing::Bool()));

using EolEncloseCutFixture = FixtureWithParam<std::pair<int, bool>>;
TEST_P(EolEncloseCutFixture, eol_enclose_cut)
{
  const auto [y, legal] = GetParam();
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeLef58SpacingEolCutEncloseConstraint(makeLef58SpacingEolConstraint(4));
  frNet* n1 = makeNet("n1");
  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {100, 100});

  makePathseg(n1, 4, {500, 0}, {500, 500});
  makePathseg(n1, 4, {0, 700}, {1000, 700});
  makeVia(vd, n1, {400, y});
  runGC();
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
    if (markers.size() == 1) {
      testMarker(markers[0].get(),
                 4,
                 frConstraintTypeEnum::frcLef58SpacingEndOfLineConstraint,
                 odb::Rect(450, 500, 550, 650));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(EolEncloseCutSuite,
                         EolEncloseCutFixture,
                         testing::Values(std::make_pair(0, true),
                                         std::make_pair(350, false)));

using CutSpcTblFixture = FixtureWithParam<bool>;
TEST_P(CutSpcTblFixture, cut_spc_tbl)
{
  const bool viol = GetParam();
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeCutClass(3, "Vx", 100, 200);
  auto layer = db_tech->findLayer("v2");
  auto dbRule = odb::dbTechLayerCutSpacingTableDefRule::create(layer);
  dbRule->setDefault(100);
  dbRule->setVertical(true);
  std::map<std::string, uint32_t> row_map;
  std::map<std::string, uint32_t> col_map;
  std::vector<std::vector<std::pair<int, int>>> table;
  row_map["Vx/SIDE"] = 1;
  row_map["Vx/END"] = 0;
  col_map["Vx/SIDE"] = 1;
  col_map["Vx/END"] = 0;
  if (viol) {
    table.push_back({{300, 300}, {300, 300}});
    table.push_back({{300, 300}, {300, 301}});
  } else {
    table.push_back({{301, 301}, {301, 301}});
    table.push_back({{301, 301}, {301, 300}});
  }

  dbRule->setSpacingTable(table, row_map, col_map);
  makeLef58CutSpcTbl(3, dbRule);
  frNet* n1 = makeNet("n1");

  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {200, 100});

  makeVia(vd, n1, {0, 0});
  makeVia(vd, n1, {0, 400});

  runGC();
  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), (viol ? 1 : 0));
}

INSTANTIATE_TEST_SUITE_P(CutSpcTblSuite, CutSpcTblFixture, testing::Bool());

using CutSpcTblExAlignedFixture = FixtureWithParam<std::pair<int, int>>;
TEST_P(CutSpcTblExAlignedFixture, cut_spc_tbl_ex_aligned)
{
  const auto [x, viol] = GetParam();
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeCutClass(3, "Vx", 100, 100);
  auto layer = db_tech->findLayer("v2");
  auto dbRule = odb::dbTechLayerCutSpacingTableDefRule::create(layer);
  dbRule->setDefault(200);
  dbRule->addExactElignedEntry("Vx", 250);
  dbRule->setVertical(true);
  makeLef58CutSpcTbl(3, dbRule);
  frNet* n1 = makeNet("n1");

  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {100, 100});

  makeVia(vd, n1, {0, 0});
  makeVia(vd, n1, {x, 300});

  runGC();
  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), viol);
}

INSTANTIATE_TEST_SUITE_P(CutSpcTblExAlignedSuite,
                         CutSpcTblExAlignedFixture,
                         testing::Values(std::make_pair(0, 1),
                                         std::make_pair(10, 0)));

TEST_F(GCFixture, metal_width_via_map)
{
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  frViaDef* vd_bar = makeViaDef("V2_BAR", 3, {0, 0}, {100, 100});
  frViaDef* vd_large = makeViaDef("V2_LARGE", 3, {0, 0}, {200, 200});

  auto db_layer = db_tech->findLayer("v2");
  auto dbRule = odb::dbMetalWidthViaMap::create(db_tech);
  dbRule->setAboveLayerWidthLow(300);
  dbRule->setAboveLayerWidthHigh(300);
  dbRule->setBelowLayerWidthLow(300);
  dbRule->setBelowLayerWidthHigh(300);
  dbRule->setCutLayer(db_layer);
  dbRule->setViaName("V2_LARGE");

  makeMetalWidthViaMap(3, dbRule);

  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 150}, {1000, 150}, 300);
  makePathseg(n1, 4, {0, 150}, {1000, 150}, 300);
  makeVia(vd_bar, n1, {100, 0});
  makeVia(vd_large, n1, {300, 0});
  runGC();

  // Test the results
  auto& markers = worker.getMarkers();

  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             3,
             frConstraintTypeEnum::frcMetalWidthViaConstraint,
             odb::Rect(100, 0, 200, 100));
}

using CutSpcParallelOverlapFixture = FixtureWithParam<std::pair<int, int>>;
TEST_P(CutSpcParallelOverlapFixture, cut_spc_parallel_overlap)
{
  const auto [spacing, legal] = GetParam();
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  frViaDef* vd_bar = makeViaDef("V2_BAR", 3, {0, 0}, {100, 100});

  makeLef58CutSpacingConstraint_parallelOverlap(3, spacing);

  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");
  makeVia(vd_bar, n1, {0, 0});
  makeVia(vd_bar, n2, {150, 0});
  runGC();

  // // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
  }
  if (!markers.empty()) {
    testMarker(markers[0].get(),
               3,
               frConstraintTypeEnum::frcLef58CutSpacingConstraint,
               odb::Rect(100, 0, 150, 100));
  }
}

INSTANTIATE_TEST_SUITE_P(CutSpcParallelOverlapSuite,
                         CutSpcParallelOverlapFixture,
                         testing::Values(std::make_pair(100, false),
                                         std::make_pair(50, true)));

using CutSpcAdjacentCutsFixture = FixtureWithParam<bool>;
TEST_P(CutSpcAdjacentCutsFixture, cut_spc_adjacent_cuts)
{
  const bool lef58 = GetParam();
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeCutClass(3, "VA", 110, 110);
  if (lef58) {
    makeLef58CutSpacingConstraint_adjacentCut(3, 190, 3, 1, 200);
    frNet* n1 = makeNet("n1");
    frNet* n2 = makeNet("n2");
    frNet* n3 = makeNet("n3");
    frNet* n4 = makeNet("n4");
    frViaDef* vd = makeViaDef("v", 3, {0, 0}, {110, 110});

    makeVia(vd, n1, {1000, 1000});
    makeVia(vd, n2, {1000, 820});
    makeVia(vd, n3, {820, 1000});
    makeVia(vd, n4, {1000, 1180});

    runGC();

    // Test the results
    auto& markers = worker.getMarkers();

    EXPECT_EQ(markers.size(), 3);
  }
}

INSTANTIATE_TEST_SUITE_P(CutSpcAdjacentCutsSuite,
                         CutSpcAdjacentCutsFixture,
                         testing::Bool());

TEST_F(GCFixture, cut_spc_adjacent_cuts_two_within_no_viol)
{
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeCutClass(3, "VA", 110, 110);

  auto con = makeLef58CutSpacingConstraint_adjacentCut(3, 190, 3, 1, 190, 250);
  EXPECT_TRUE(con->hasTwoCutWithin());
  EXPECT_EQ(con->getCutWithin1(), 190);
  EXPECT_EQ(con->getCutWithin2(), 250);

  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");
  frNet* n3 = makeNet("n3");
  frNet* n4 = makeNet("n4");
  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {110, 110});

  makeVia(vd, n1, {1000, 1000});
  makeVia(vd, n2, {1000, 820});
  makeVia(vd, n3, {820, 1000});
  makeVia(vd, n4, {1000, 1180});

  runGC();

  // All 3 neighbors at dist 180 are below within1 (190), so threshold of 3 is
  // not met
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 0);
}

TEST_F(GCFixture, cut_spc_adjacent_cuts_two_within_viol)
{
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeCutClass(3, "VA", 110, 110);

  auto con = makeLef58CutSpacingConstraint_adjacentCut(3, 190, 3, 1, 150, 200);
  EXPECT_TRUE(con->hasTwoCutWithin());
  EXPECT_EQ(con->getCutWithin1(), 150);
  EXPECT_EQ(con->getCutWithin2(), 200);

  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");
  frNet* n3 = makeNet("n3");
  frNet* n4 = makeNet("n4");
  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {110, 110});

  makeVia(vd, n1, {1000, 1000});
  // 3 neighbors at dist 180 (within [150, 200))
  makeVia(vd, n2, {1000, 820});
  makeVia(vd, n3, {820, 1000});
  makeVia(vd, n4, {1000, 1180});

  runGC();

  // 3 neighbors in [150, 200) violate spacing of 190
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 3);
}

TEST_F(GCFixture, cut_keepoutzone)
{
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  frViaDef* vd_bar = makeViaDef("V2_BAR", 3, {0, 0}, {200, 150});
  makeCutClass(3, "Vx", 150, 200);

  auto db_layer = db_tech->findLayer("v2");
  auto dbRule = odb::dbTechLayerKeepOutZoneRule::create(db_layer);
  dbRule->setFirstCutClass("Vx");
  dbRule->setEndSideExtension(51);
  dbRule->setEndForwardExtension(51);
  dbRule->setSideSideExtension(51);
  dbRule->setSideForwardExtension(51);
  makeKeepOutZoneRule(3, dbRule);

  frNet* n1 = makeNet("n1");
  makeVia(vd_bar, n1, {0, 0});
  makeVia(vd_bar, n1, {150, 200});
  runGC();

  // // Test the results
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             3,
             frConstraintTypeEnum::frcLef58KeepOutZoneConstraint,
             odb::Rect(150, 150, 200, 200));
}

using RouteWrongDirectionSpcFixture
    = FixtureWithParam<std::tuple<int, bool, bool, int, int>>;
TEST_P(RouteWrongDirectionSpcFixture, route_wrong_direction_spc)
{
  const auto [spacing, legal, noneolValid, noneolWidth, prlLength] = GetParam();
  // Setup
  auto db_layer = db_tech->findLayer("m1");
  db_layer->setDirection(odb::dbTechLayerDir::VERTICAL);
  auto dbRule = odb::dbTechLayerWrongDirSpacingRule::create(db_layer);
  dbRule->setWrongdirSpace(spacing);
  if (noneolValid) {
    dbRule->setNoneolValid(noneolValid);
    dbRule->setNoneolWidth(noneolWidth);
  }
  if (prlLength != 0) {
    dbRule->setPrlLength(prlLength);
  }

  makeLef58WrongDirSpcConstraint(2, dbRule);

  frNet* n1 = makeNet("n1");
  frNet* n2 = makeNet("n2");
  makePathseg(n1, 2, {0, 50}, {100, 50}, 100);
  if (prlLength != 0) {
    makePathseg(n2, 2, {50, 200}, {150, 200}, 100);
  } else {
    makePathseg(n2, 2, {0, 200}, {100, 200}, 100);
  }

  runGC();

  // // Test the results
  auto& markers = worker.getMarkers();
  if (legal) {
    EXPECT_EQ(markers.size(), 0);
  } else {
    EXPECT_EQ(markers.size(), 1);
  }
  if (!markers.empty()) {
    testMarker(markers[0].get(),
               2,
               frConstraintTypeEnum::frcLef58SpacingWrongDirConstraint,
               odb::Rect(0, 100, 100, 150));
  }
}

INSTANTIATE_TEST_SUITE_P(
    RouteWrongDirectionSpcSuite,
    RouteWrongDirectionSpcFixture,
    testing::Values(std::make_tuple(100, false, false, 150, 0),
                    std::make_tuple(50, true, false, 150, 0),
                    std::make_tuple(100, true, true, 150, 0),
                    std::make_tuple(100, true, false, 150, 50)));

TEST_F(GCFixture, twowires_forbidden_spc)
{
  // Setup
  auto db_layer = db_tech->findLayer("m1");
  auto rule = odb::dbTechLayerTwoWiresForbiddenSpcRule::create(db_layer);
  rule->setMinSpacing(0);
  rule->setMaxSpacing(300);
  rule->setMinSpanLength(0);
  rule->setMaxSpanLength(500);
  rule->setPrl(0);
  makeLef58TwoWiresForbiddenSpc(2, rule);
  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 50}, {500, 50});
  makePathseg(n1, 2, {0, 200}, {500, 200});

  runGC();

  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
}

TEST_F(GCFixture, forbidden_spc)
{
  // Setup
  auto db_layer = db_tech->findLayer("m1");
  auto rule = odb::dbTechLayerForbiddenSpacingRule::create(db_layer);
  rule->setForbiddenSpacing({550, 800});
  rule->setPrl(1);
  rule->setWidth(300);
  rule->setTwoEdges(300);
  makeLef58ForbiddenSpc(2, rule);
  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 50}, {500, 50});
  makePathseg(n1, 2, {0, 700}, {500, 700});
  // wire in between
  makePathseg(n1, 2, {0, 300}, {500, 300});
  // wire above
  makePathseg(n1, 2, {0, 900}, {500, 900});

  runGC();

  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
}

TEST_F(GCFixture, lef58_enclosure)
{
  // Setup
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeCutClass(3, "Vx", 100, 200);
  makeLef58EnclosureConstrainut(3, 0, 0, 0, 0);
  makeLef58EnclosureConstrainut(3, 0, 200, 100, 50);

  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {200, 100});

  frNet* n1 = makeNet("n1");
  makeVia(vd, n1, {0, 0});
  makePathseg(n1, 4, {-50, 50}, {250, 50}, 200);

  runGC();
  // BELOW ENC VALID, ABOVE ENCLOSURE VIOLATING
  auto& markers = worker.getMarkers();
  EXPECT_EQ(markers.size(), 1);
  if (!markers.empty()) {
    testMarker(markers[0].get(),
               4,
               frConstraintTypeEnum::frcLef58EnclosureConstraint,
               odb::Rect(0, 0, 200, 100));
  }
}

struct EnclosureCandidateFixture
    : public FixtureWithParam<std::tuple<bool, bool>>
{
  frLef58EnclosureConstraint* addRule(frCoord width,
                                      frCoord first,
                                      frCoord second,
                                      bool end_side = false)
  {
    const bool above = std::get<0>(GetParam());
    auto* layer = design->getTech()->getLayer(3);
    auto* rule = odb::dbTechLayerCutEnclosureRule::create(layer->getDbLayer());
    rule->setAbove(above);
    rule->setBelow(!above);
    rule->setMinWidth(width);
    rule->setFirstOverhang(first);
    rule->setSecondOverhang(second);
    rule->setType(end_side ? odb::dbTechLayerCutEnclosureRule::ENDSIDE
                           : odb::dbTechLayerCutEnclosureRule::DEFAULT);
    auto con = std::make_unique<frLef58EnclosureConstraint>(rule);
    con->setCutClassIdx(0);
    auto* result = con.get();
    layer->addLef58EnclosureConstraint(result);
    design->getTech()->addUConstraint(std::move(con));
    return result;
  }

  odb::Rect makeEnclosure(const odb::Rect& cut,
                          const odb::Rect& plate,
                          const odb::Rect& wire)
  {
    const auto [above, transpose] = GetParam();
    const auto point = [transpose](int x, int y) {
      return odb::Point(700 + (transpose ? y : x), 1100 + (transpose ? x : y));
    };
    const auto rectangle = [&point](const odb::Rect& box) {
      return odb::Rect(point(box.xMin(), box.yMin()),
                       point(box.xMax(), box.yMax()));
    };
    addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
    addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
    makeCutClass(3, "Vx", cut.minDXDY(), cut.maxDXDY());
    auto via = std::make_unique<frViaDef>("v");
    for (int layer = 2; layer <= 4; ++layer) {
      auto shape = std::make_unique<frRect>();
      shape->setLayerNum(layer);
      const int target_layer = above ? 4 : 2;
      odb::Rect local_box(-250, -250, 250, 250);
      if (layer == 3) {
        local_box = cut;
      } else if (layer == target_layer) {
        local_box = plate;
      }
      shape->setBBox(rectangle(local_box));
      if (layer == 2) {
        via->addLayer1Fig(std::move(shape));
      } else if (layer == 3) {
        via->addCutFig(std::move(shape));
      } else {
        via->addLayer2Fig(std::move(shape));
      }
    }
    auto* net = makeNet("n1");
    makeVia(design->getTech()->addVia(std::move(via)), net, {0, 0});
    makePathseg(net,
                above ? 4 : 2,
                point(wire.xMin(), wire.yCenter()),
                point(wire.xMax(), wire.yCenter()),
                wire.dy());
    return rectangle(cut);
  }
};

TEST_P(EnclosureCandidateFixture, lef58_enclosure_containing_alternative)
{
  makeEnclosure({-50, -50, 50, 50}, {-150, -60, 150, 60}, {-80, -50, 400, 70});
  addRule(0, 10, 100);

  runGC();

  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_P(EnclosureCandidateFixture, lef58_enclosure_endside_alternative)
{
  makeEnclosure(
      {-50, -100, 50, 100}, {-60, -200, 60, 200}, {-70, -130, 400, 130});
  addRule(0, 100, 10, true);

  runGC();

  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_P(EnclosureCandidateFixture, lef58_enclosure_widest_width_bucket)
{
  const auto cut = makeEnclosure(
      {-50, -50, 50, 50}, {-150, -60, 150, 60}, {-80, -20, 400, 100});
  addRule(0, 10, 100);
  auto* strict = addRule(150, 80, 80);

  runGC();

  const auto& markers = worker.getMarkers();
  ASSERT_EQ(markers.size(), 1);
  EXPECT_EQ(markers[0]->getConstraint(), strict);
  testMarker(markers[0].get(),
             std::get<0>(GetParam()) ? 4 : 2,
             frConstraintTypeEnum::frcLef58EnclosureConstraint,
             cut);
}

TEST_P(EnclosureCandidateFixture, lef58_enclosure_below_width_threshold)
{
  makeEnclosure({-50, -50, 50, 50}, {-150, -60, 150, 60}, {-80, -20, 400, 100});
  addRule(200, 80, 80);

  runGC();

  EXPECT_TRUE(worker.getMarkers().empty());
}

INSTANTIATE_TEST_SUITE_P(EnclosureCandidates,
                         EnclosureCandidateFixture,
                         testing::Combine(testing::Bool(), testing::Bool()));

using CutSpcTblOrthFixture = FixtureWithParam<std::pair<bool, int>>;
TEST_P(CutSpcTblOrthFixture, cut_spc_tbl_orth)
{
  const auto [violating, y] = GetParam();
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  makeSpacingTableOrthConstraint(3, 150, 50);
  frViaDef* vd = makeViaDef("v", 3, {0, 0}, {100, 100});
  frNet* n1 = makeNet("n1");
  makeVia(vd, n1, {0, 0});
  makeVia(vd, n1, {0, 240});
  makeVia(vd, n1, {y, 110});
  runGC();
  auto& markers = worker.getMarkers();
  if (violating) {
    EXPECT_EQ(markers.size(), 1);
  } else {
    EXPECT_EQ(markers.size(), 0);
  }
}

INSTANTIATE_TEST_SUITE_P(CutSpcTblOrthSuite,
                         CutSpcTblOrthFixture,
                         testing::Values(std::make_pair(true, 140),
                                         std::make_pair(false, 150)));

using WidthTblOrthFixture = FixtureWithParam<std::tuple<int, int>>;
TEST_P(WidthTblOrthFixture, width_tbl_orth)
{
  const auto [horz_spc, vert_spc] = GetParam();
  makeWidthTblOrthConstraint(2, horz_spc, vert_spc);
  design->getTech()->getLayer(2)->setMinWidth(
      10);  // to ignore NSMetal violations
  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 100}, {200, 100}, 100);
  makePathseg(n1, 2, {150, 50}, {350, 50}, 100);
  const frCoord dx = 50;
  const frCoord dy = 50;
  const bool violating = dx < horz_spc && dy < vert_spc;
  runGC();
  auto& markers = worker.getMarkers();
  if (violating) {
    EXPECT_EQ(markers.size(), 1);
  } else {
    EXPECT_EQ(markers.size(), 0);
  }
}
INSTANTIATE_TEST_SUITE_P(WidthTblOrthSuite,
                         WidthTblOrthFixture,
                         testing::Combine(testing::Values(40, 50, 60),
                                          testing::Values(40, 50, 60)));

// Macro OBS with SPACING 0 (minSpacing=0) must not produce a short/abutting
// violation when a metal segment's edge exactly touches the OBS edge.
// Verifies the rects_abut path in checkMetalSpacing_short_obs
// (FlexGC_main.cpp): when rects_abut=true and reqSpcVal==0 the short check
// is suppressed.  A layer spacing rule is required so that a plain OBS
// (minSpacing=-1) yields reqSpcVal>0 and the baseline violation fires,
// confirming the fix case (minSpacing=0 → reqSpcVal=0 → return) is the
// only reason the check is suppressed.
using ShortObsMinSpacingFixture = FixtureWithParam<bool>;
TEST_P(ShortObsMinSpacingFixture, short_obs_min_spacing)
{
  const bool has_min_spacing = GetParam();
  // Add spacing rule: width=100 + PRL=0 → reqSpcVal=100 for a plain OBS.
  makeSpacingConstraint(2);
  frNet* n1 = makeNet("n1");
  // Horizontal path ending at x=500; OBS west face starts at x=500
  // → shapes abut (distX=distY=0, prlX=0, prlY=100 → rects_abut=true).
  makePathseg(n1, 2, {0, 0}, {500, 0});
  auto [block, master] = makeMacro("OBS");
  auto blk = makeMacroObs(block, 500, -50, 1000, 50, 2);
  if (has_min_spacing) {
    blk->setMinSpacing(0);  // SPACING 0 in LEF OBS → reqSpcVal=0 → suppressed
  }
  makeInst("i1", block, master);
  runGC();
  EXPECT_EQ(worker.getMarkers().size(), has_min_spacing ? 0u : 1u);
}
INSTANTIATE_TEST_SUITE_P(ShortObsMinSpacingSuite,
                         ShortObsMinSpacingFixture,
                         testing::Bool());

TEST_F(GCFixture, metal_width_via_map_cut_class)
{
  addLayer(design->getTech(), "v2", dbTechLayerType::CUT);
  addLayer(design->getTech(), "m2", dbTechLayerType::ROUTING);
  frViaDef* vd = makeViaDef("V2_BAR", 3, {0, 0}, {100, 100});
  auto* rule = odb::dbMetalWidthViaMap::create(db_tech);
  rule->setCutLayer(db_tech->findLayer("v2"));
  rule->setViaName("CUTCLASS_SINGLE");
  rule->setViaCutClass(true);
  makeMetalWidthViaMap(3, rule);
  frNet* n1 = makeNet("n1");
  makeVia(vd, n1, {100, 0});
  runGC();
  EXPECT_TRUE(worker.getMarkers().empty());
}

TEST_F(Fixture, null_constraint_marker)
{
  initRegionQuery();
  auto marker = std::make_unique<frMarker>();
  marker->setBBox(odb::Rect(0, 0, 100, 100));
  marker->setLayerNum(2);
  design->getRegionQuery()->addMarker(marker.get());
  design->getTopBlock()->addMarker(std::move(marker));
  frDebugSettings debug;
  FlexDRWorker dr(nullptr, design.get(), logger.get(), router_cfg.get());
  dr.setDebugSettings(&debug);
  dr.setDRIter(2);
  dr.setDrcBox(odb::Rect(0, 0, 1000, 1000));
  dr.main(design.get());
  EXPECT_EQ(dr.getInitNumMarkers(), 1);
}

TEST_F(Fixture, boundary_merge_resets_ap_pathseg)
{
  frNet* n1 = makeNet("n1");
  makePathseg(n1, 2, {0, 0}, {1500, 0});
  auto* seg = static_cast<frPathSeg*>(n1->getShapes().front().get());
  auto dps = std::make_unique<drPathSeg>(*seg);
  dps->setPoints({0, 0}, {1000, 0});
  dps->setApPathSeg({0, 0});
  initRegionQuery();
  FlexDRWorker w(nullptr, design.get(), logger.get(), router_cfg.get());
  w.setRouteBox({0, -500, 1000, 500});
  auto dnet = std::make_unique<drNet>(n1, router_cfg.get());
  dnet->clear();
  dnet->addRoute(std::move(dps));
  dnet->setBestRouteConnFigs();
  w.getNets().push_back(std::move(dnet));
  w.end(design.get());
  seg = static_cast<frPathSeg*>(n1->getShapes().front().get());
  EXPECT_FALSE(seg->isApPathSeg());
}

class FakeRouteContext : public drc::GCRouteContext
{
 public:
  FakeRouteContext(const frDesign* design, const odb::Rect& route_box)
      : design_(design), route_box_(route_box)
  {
  }

  drNet* addNet(std::unique_ptr<drNet> net)
  {
    drNet* ptr = net.get();
    net_map_[ptr->getFrNet()].push_back(ptr);
    nets_.push_back(std::move(net));
    return ptr;
  }

  const frDesign* getDesign() const override { return design_; }
  const odb::Rect& getRouteBox() const override { return route_box_; }
  RipUpMode getRipupMode() const override { return RipUpMode::DRC; }
  const std::vector<std::unique_ptr<drNet>>& getNets() const override
  {
    return nets_;
  }
  const std::vector<drNet*>* getDRNets(frNet* net) const override
  {
    auto it = net_map_.find(net);
    return it == net_map_.end() ? nullptr : &it->second;
  }
  void queryRouteObjs(const odb::Rect& /*box*/,
                      frLayerNum /*layer_num*/,
                      std::vector<drConnFig*>& /*result*/) const override
  {
  }

 private:
  const frDesign* design_;
  odb::Rect route_box_;
  std::vector<std::unique_ptr<drNet>> nets_;
  std::map<frNet*, std::vector<drNet*>> net_map_;
};

// Parameterized over legacy AREA (false) vs LEF58_AREA (true).
using FixedPinMinAreaFixture = FixtureWithParam<bool>;

TEST_P(FixedPinMinAreaFixture, fixed_pin_min_area_marking)
{
  const bool use_lef58 = GetParam();
  // Require 40000 DBU^2 on m1 (layer 2). Fixed pin is 200 x 100 = 20000 DBU^2.
  if (use_lef58) {
    makeLef58AreaConstraint(2, 40000);
  } else {
    auto con = std::make_unique<frAreaConstraint>(40000);
    design->getTech()->getLayer(2)->setAreaConstraint(con.get());
    design->getTech()->addUConstraint(std::move(con));
  }

  auto [macro, db_master] = makeMacro("M_PINS");
  makeMacroPin(macro, "p_untouched", 200, 200, 400, 300, 2);
  makeMacroPin(macro, "p_contained", 200, 600, 400, 700, 2);
  makeMacroPin(macro, "p_protruding", 200, 1000, 400, 1100, 2);
  auto* inst = makeInst("i1", macro, db_master);

  frNet* n1 = makeNet("n1");
  inst->getInstTerms()[0]->addToNet(n1);

  frNet* n2 = makeNet("n2");
  inst->getInstTerms()[1]->addToNet(n2);
  // Routed metal fully contained inside the fixed pin leaves all edges fixed.
  makePathseg(n2, 2, {250, 650}, {350, 650}, 100);

  frNet* n3 = makeNet("n3");
  inst->getInstTerms()[2]->addToNet(n3);
  // Routed metal protruding past the pin forms a 250 x 100 = 25000 DBU^2 shape.
  makePathseg(n3, 2, {300, 1050}, {450, 1050}, 100);

  runGC();

  const auto& markers = worker.getMarkers();
  ASSERT_EQ(markers.size(), 1);
  testMarker(markers[0].get(),
             2,
             use_lef58 ? frConstraintTypeEnum::frcLef58AreaConstraint
                       : frConstraintTypeEnum::frcAreaConstraint,
             odb::Rect(200, 1000, 450, 1100));
}

TEST_P(FixedPinMinAreaFixture, fixed_pin_min_area_patching)
{
  const bool use_lef58 = GetParam();
  // m1 (layer 2) is HORIZONTAL with width 100 and mfg grid 10.
  // Require 40000 DBU^2 (400 x 100) and a matching LEF58_MINSTEP rule.
  if (use_lef58) {
    makeLef58AreaConstraint(2, 40000);
  } else {
    auto con = std::make_unique<frAreaConstraint>(40000);
    design->getTech()->getLayer(2)->setAreaConstraint(con.get());
    design->getTech()->addUConstraint(std::move(con));
  }
  auto* min_step = makeMinStep58Constraint(2);
  min_step->setMinStepLength(200);
  min_step->setMinAdjacentLength(400);
  min_step->setMaxEdges(1);

  auto [macro, db_master] = makeMacro("M_PATCH");
  makeMacroPin(macro, "p_fixed", 500, 200, 700, 300, 2);
  makeMacroPin(macro, "p_mixed", 500, 800, 700, 900, 2);
  auto* inst = makeInst("i1", macro, db_master);
  frNet* n_fixed = makeNet("n_fixed");
  inst->getInstTerms()[0]->addToNet(n_fixed);
  frNet* n_mixed = makeNet("n_mixed");
  inst->getInstTerms()[1]->addToNet(n_mixed);

  initRegionQuery();

  const odb::Rect box(0, 0, 2000, 2000);
  FakeRouteContext route_ctx(design.get(), box);
  drNet* d_fixed
      = route_ctx.addNet(std::make_unique<drNet>(n_fixed, router_cfg.get()));
  drNet* d_mixed
      = route_ctx.addNet(std::make_unique<drNet>(n_mixed, router_cfg.get()));

  // Add a protruding routed segment on n_mixed so the merged polygon is
  // 250 x 100 = 25000 DBU^2 (< 40000) with non-fixed edges.
  auto seg = std::make_unique<drPathSeg>();
  seg->setLayerNum(2);
  seg->setPoints({600, 850}, {750, 850});
  frSegStyle style;
  style.setWidth(100);
  style.setBeginStyle(frcTruncateEndStyle, 0);
  style.setEndStyle(frcTruncateEndStyle, 0);
  seg->setStyle(style);
  seg->addToNet(d_mixed);
  d_mixed->addRoute(std::move(seg));

  // Untouched fixed pin must not be patched or marked.
  drc::FlexGCWorker gc_fixed(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_fixed.setExtBox(box);
  gc_fixed.setDrcBox(box);
  gc_fixed.setEnableSurgicalFix(true);
  gc_fixed.init(design.get());
  ASSERT_TRUE(gc_fixed.setTargetNet(d_fixed));
  gc_fixed.main();
  EXPECT_TRUE(gc_fixed.getPWires().empty());
  EXPECT_TRUE(gc_fixed.getMarkers().empty());

  // Mixed fixed+routed polygon must be patched cleanly, clearing both min-area
  // and min-step.
  drc::FlexGCWorker gc_mixed(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_mixed.setExtBox(box);
  gc_mixed.setDrcBox(box);
  gc_mixed.setEnableSurgicalFix(true);
  gc_mixed.init(design.get());
  ASSERT_TRUE(gc_mixed.setTargetNet(d_mixed));
  gc_mixed.main();
  ASSERT_EQ(gc_mixed.getPWires().size(), 1);
  EXPECT_EQ(gc_mixed.getPWires()[0]->getBBox().area(), 15000);
  EXPECT_TRUE(gc_mixed.getMarkers().empty());
}

INSTANTIATE_TEST_SUITE_P(FixedPinMinAreaSuite,
                         FixedPinMinAreaFixture,
                         testing::Bool());

// Parameterized over (use_lef58, obs_on_east).
using FixedPinMinAreaObsFixture = FixtureWithParam<std::tuple<bool, bool>>;

TEST_P(FixedPinMinAreaObsFixture, fixed_pin_min_area_patch_avoids_macro_obs)
{
  const auto [use_lef58, obs_on_east] = GetParam();
  makeSimpleSpacingConstraint(2, 100);
  if (use_lef58) {
    makeLef58AreaConstraint(2, 40000);
  } else {
    auto con = std::make_unique<frAreaConstraint>(40000);
    design->getTech()->getLayer(2)->setAreaConstraint(con.get());
    design->getTech()->addUConstraint(std::move(con));
  }

  auto [macro, db_macro] = makeMacro("M_BLOCK");
  makeMacroPin(macro, "p", 600, 800, 800, 900, 2);
  // Macro OBS clears the merged shape (600..850) by >100 spacing, but blocks
  // a 150-DBU patch on that side.
  if (obs_on_east) {
    makeMacroObs(macro, 980, 700, 1300, 1000, 2);
  } else {
    makeMacroObs(macro, 100, 700, 470, 1000, 2);
  }
  auto* inst = makeInst("i1", macro, db_macro);
  frNet* net = makeNet("n1");
  inst->getInstTerms()[0]->addToNet(net);

  initRegionQuery();

  const odb::Rect box(0, 0, 2000, 2000);
  FakeRouteContext route_ctx(design.get(), box);
  drNet* dnet
      = route_ctx.addNet(std::make_unique<drNet>(net, router_cfg.get()));

  // Routed metal protrudes 50 DBU east (600..850 = 250 x 100 = 25000 DBU^2).
  auto seg = std::make_unique<drPathSeg>();
  seg->setLayerNum(2);
  seg->setPoints({700, 850}, {850, 850});
  frSegStyle style;
  style.setWidth(100);
  style.setBeginStyle(frcTruncateEndStyle, 0);
  style.setEndStyle(frcTruncateEndStyle, 0);
  seg->setStyle(style);
  seg->addToNet(dnet);
  dnet->addRoute(std::move(seg));

  drc::FlexGCWorker gc(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc.setExtBox(box);
  gc.setDrcBox(box);
  gc.setEnableSurgicalFix(true);
  gc.init(design.get());
  ASSERT_TRUE(gc.setTargetNet(dnet));
  gc.main();

  ASSERT_EQ(gc.getPWires().size(), 1);
  // Patch must extend away from the macro OBS.
  const odb::Rect expected = obs_on_east ? odb::Rect(450, 800, 600, 900)
                                         : odb::Rect(850, 800, 1000, 900);
  EXPECT_EQ(gc.getPWires()[0]->getBBox(), expected);
  EXPECT_TRUE(gc.getMarkers().empty());
}

INSTANTIATE_TEST_SUITE_P(FixedPinMinAreaObsSuite,
                         FixedPinMinAreaObsFixture,
                         testing::Combine(testing::Bool(), testing::Bool()));

TEST_F(GCFixture, fixed_pin_min_area_odd_edge_patch)
{
  auto* tech = design->getTech();
  tech->setManufacturingGrid(5);
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  // Layer 2 (horizontal m1): odd-length vertical fixed edge [100, 275] (175).
  makeLef58AreaConstraint(2, 40000);
  // Layer 4 (vertical m2): odd-length horizontal fixed edge [85, 260] (175).
  makeLef58AreaConstraint(4, 40000);

  auto [macro, db_macro] = makeMacro("M_ODD");
  makeMacroPin(macro, "p_m1", 500, 100, 700, 275, 2);
  makeMacroPin(macro, "p_m2", 85, 500, 260, 700, 4);
  makeMacroPin(macro, "p_m2_n", 485, 500, 660, 700, 4);
  auto* inst = makeInst("i1", macro, db_macro);
  frNet* n_m1 = makeNet("n_m1");
  inst->getInstTerms()[0]->addToNet(n_m1);
  frNet* n_m2 = makeNet("n_m2");
  inst->getInstTerms()[1]->addToNet(n_m2);
  frNet* n_m2_n = makeNet("n_m2_n");
  inst->getInstTerms()[2]->addToNet(n_m2_n);
  initRegionQuery();

  const odb::Rect box(0, 0, 2000, 2000);
  FakeRouteContext route_ctx(design.get(), box);

  drNet* d_m1
      = route_ctx.addNet(std::make_unique<drNet>(n_m1, router_cfg.get()));
  {
    auto seg = std::make_unique<drPathSeg>();
    seg->setLayerNum(2);
    seg->setPoints({600, 150}, {725, 150});
    frSegStyle style;
    style.setWidth(100);
    style.setBeginStyle(frcTruncateEndStyle, 0);
    style.setEndStyle(frcTruncateEndStyle, 0);
    seg->setStyle(style);
    seg->addToNet(d_m1);
    d_m1->addRoute(std::move(seg));
  }

  drNet* d_m2
      = route_ctx.addNet(std::make_unique<drNet>(n_m2, router_cfg.get()));
  {
    auto seg = std::make_unique<drPathSeg>();
    seg->setLayerNum(4);
    seg->setPoints({135, 600}, {135, 725});
    frSegStyle style;
    style.setWidth(100);
    style.setBeginStyle(frcTruncateEndStyle, 0);
    style.setEndStyle(frcTruncateEndStyle, 0);
    seg->setStyle(style);
    seg->addToNet(d_m2);
    d_m2->addRoute(std::move(seg));
  }

  drNet* d_m2_n
      = route_ctx.addNet(std::make_unique<drNet>(n_m2_n, router_cfg.get()));
  {
    auto seg = std::make_unique<drPathSeg>();
    seg->setLayerNum(4);
    seg->setPoints({535, 475}, {535, 600});
    frSegStyle style;
    style.setWidth(100);
    style.setBeginStyle(frcTruncateEndStyle, 0);
    style.setEndStyle(frcTruncateEndStyle, 0);
    seg->setStyle(style);
    seg->addToNet(d_m2_n);
    d_m2_n->addRoute(std::move(seg));
  }

  // West edge runs South (low.y > high.y).
  drc::FlexGCWorker gc_m1(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_m1.setExtBox(box);
  gc_m1.setDrcBox(box);
  gc_m1.setEnableSurgicalFix(true);
  gc_m1.init(design.get());
  ASSERT_TRUE(gc_m1.setTargetNet(d_m1));
  gc_m1.main();
  ASSERT_EQ(gc_m1.getPWires().size(), 1);
  EXPECT_EQ(gc_m1.getPWires()[0]->getOrigin(), odb::Point(500, 187));
  EXPECT_EQ(gc_m1.getPWires()[0]->getOffsetBox(), odb::Rect(-15, -87, 0, 88));
  EXPECT_EQ(gc_m1.getPWires()[0]->getBBox(), odb::Rect(485, 100, 500, 275));

  // South edge runs East (low.x < high.x).
  drc::FlexGCWorker gc_m2(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_m2.setExtBox(box);
  gc_m2.setDrcBox(box);
  gc_m2.setEnableSurgicalFix(true);
  gc_m2.init(design.get());
  ASSERT_TRUE(gc_m2.setTargetNet(d_m2));
  gc_m2.main();
  ASSERT_EQ(gc_m2.getPWires().size(), 1);
  EXPECT_EQ(gc_m2.getPWires()[0]->getOrigin(), odb::Point(172, 500));
  EXPECT_EQ(gc_m2.getPWires()[0]->getOffsetBox(), odb::Rect(-87, -15, 88, 0));
  EXPECT_EQ(gc_m2.getPWires()[0]->getBBox(), odb::Rect(85, 485, 260, 500));

  // North edge runs West (low.x > high.x).
  drc::FlexGCWorker gc_m2_n(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_m2_n.setExtBox(box);
  gc_m2_n.setDrcBox(box);
  gc_m2_n.setEnableSurgicalFix(true);
  gc_m2_n.init(design.get());
  ASSERT_TRUE(gc_m2_n.setTargetNet(d_m2_n));
  gc_m2_n.main();
  ASSERT_EQ(gc_m2_n.getPWires().size(), 1);
  EXPECT_EQ(gc_m2_n.getPWires()[0]->getOrigin(), odb::Point(572, 700));
  EXPECT_EQ(gc_m2_n.getPWires()[0]->getOffsetBox(), odb::Rect(-87, 0, 88, 15));
  EXPECT_EQ(gc_m2_n.getPWires()[0]->getBBox(), odb::Rect(485, 700, 660, 715));
}

TEST_F(GCFixture, fixed_pin_min_area_die_edge_bterm_patch)
{
  makeSimpleSpacingConstraint(2, 100);
  makeLef58AreaConstraint(2, 40000);

  auto set_die = [&](frCoord xhi, frCoord yhi) {
    frBoundary bound;
    bound.setPoints({{0, 0}, {xhi, 0}, {xhi, yhi}, {0, yhi}});
    design->getTopBlock()->setBoundaries({bound});
  };
  set_die(2000, 2000);

  auto bterm_uptr = std::make_unique<frBTerm>("p_west");
  frBTerm* bterm = bterm_uptr.get();
  bterm->setId(numTerms++);
  auto bpin = std::make_unique<frBPin>();
  bpin->addPinFig(std::make_unique<frRect>(0, 600, 200, 700, 2, bpin.get()));
  bterm->addPin(std::move(bpin));
  frNet* net = makeNet("n_bterm");
  bterm->addToNet(net);
  net->addBTerm(bterm);
  design->getTopBlock()->addTerm(std::move(bterm_uptr));

  // Block inward East patch so unpatched code would choose outward West edge.
  auto [obs_macro, db_obs] = makeMacro("M_OBS");
  makeMacroObs(obs_macro, 450, 600, 550, 700, 2);
  makeInst("u_obs", obs_macro, db_obs);
  initRegionQuery();

  const odb::Rect box(0, 0, 2000, 2000);
  FakeRouteContext route_ctx(design.get(), box);
  drNet* dnet
      = route_ctx.addNet(std::make_unique<drNet>(net, router_cfg.get()));
  auto seg = std::make_unique<drPathSeg>();
  seg->setLayerNum(2);
  seg->setPoints({100, 650}, {250, 650});
  frSegStyle style;
  style.setWidth(100);
  style.setBeginStyle(frcTruncateEndStyle, 0);
  style.setEndStyle(frcTruncateEndStyle, 0);
  seg->setStyle(style);
  seg->addToNet(dnet);
  dnet->addRoute(std::move(seg));

  // Inward patch fits inside DIEAREA (0..2000); must not patch West (< 0).
  drc::FlexGCWorker gc_in(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_in.setExtBox(box);
  gc_in.setDrcBox(box);
  gc_in.setEnableSurgicalFix(true);
  gc_in.init(design.get());
  ASSERT_TRUE(gc_in.setTargetNet(dnet));
  gc_in.main();
  ASSERT_EQ(gc_in.getPWires().size(), 1);
  EXPECT_EQ(gc_in.getPWires()[0]->getBBox(), odb::Rect(250, 600, 400, 700));

  // Narrow die (0..300): neither side fits inside DIEAREA; emit no patch.
  set_die(300, 2000);
  drc::FlexGCWorker gc_none(
      design->getTech(), logger.get(), router_cfg.get(), &route_ctx);
  gc_none.setExtBox(box);
  gc_none.setDrcBox(box);
  gc_none.setEnableSurgicalFix(true);
  gc_none.init(design.get());
  ASSERT_TRUE(gc_none.setTargetNet(dnet));
  gc_none.main();
  EXPECT_TRUE(gc_none.getPWires().empty());
}

// The RectOnlyViaPadFixture layout as the routed shapes of a detailed-routing
// worker.
struct RectOnlyViaPadRouteFixture : public RectOnlyViaPadFixture
{
  void makeRoute(const bool except_via)
  {
    frViaDef* via_def = makeTech(except_via);
    frNet* n1 = makeNet("n1");
    initRegionQuery();

    const odb::Rect box(0, 0, 2000, 2000);
    route_ctx = std::make_unique<FakeRouteContext>(design.get(), box);
    dnet = route_ctx->addNet(std::make_unique<drNet>(n1, router_cfg.get()));
    addWire({0, 0}, {500, 0});
    addWire({200, 0}, {200, 100});
    auto via = std::make_unique<drVia>(via_def);
    via->setOrigin({500, 0});
    dnet->addRoute(std::move(via));

    gc = std::make_unique<drc::FlexGCWorker>(
        design->getTech(), logger.get(), router_cfg.get(), route_ctx.get());
    gc->setExtBox(box);
    gc->setDrcBox(box);
    gc->init(design.get());
    gc->main();
  }

  void addWire(const odb::Point& begin, const odb::Point& end)
  {
    auto seg = std::make_unique<drPathSeg>();
    seg->setLayerNum(2);
    seg->setPoints(begin, end);
    frSegStyle style;
    style.setWidth(100);
    style.setBeginStyle(frcTruncateEndStyle, 0);
    style.setEndStyle(frcTruncateEndStyle, 0);
    seg->setStyle(style);
    dnet->addRoute(std::move(seg));
  }

  std::unique_ptr<FakeRouteContext> route_ctx;
  drNet* dnet{nullptr};
  std::unique_ptr<drc::FlexGCWorker> gc;
};

TEST_F(RectOnlyViaPadRouteFixture, via_pad_is_checked)
{
  makeRoute(false);

  EXPECT_EQ(rectOnlyMarkerBoxes(*gc), expectedBoxes(false));
}

TEST_F(RectOnlyViaPadRouteFixture, except_via_skips_via_pad)
{
  makeRoute(true);

  EXPECT_EQ(rectOnlyMarkerBoxes(*gc), expectedBoxes(true));
}

// A rerouted net must not keep its old via pads: a wire corner where a pad
// used to be is a violation.
TEST_F(RectOnlyViaPadRouteFixture, except_via_forgets_rerouted_via)
{
  makeRoute(true);
  ASSERT_EQ(rectOnlyMarkerBoxes(*gc), expectedBoxes(true));

  // Without the via, the new wire's corner at (400, 50) is on the edge of
  // where the pad was.
  dnet->clear();
  addWire({0, 0}, {500, 0});
  addWire({450, 0}, {450, 100});
  gc->updateDRNet(dnet);
  gc->main();

  const MarkerBoxes expected{{300, -50, 500, 50}, {400, -50, 500, 100}};
  EXPECT_EQ(rectOnlyMarkerBoxes(*gc), expected);
}

}  // namespace
}  // namespace drt
