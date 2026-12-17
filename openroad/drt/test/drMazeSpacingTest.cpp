// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <utility>

#include "db/obj/frBoundary.h"
#include "db/obj/frTrackPattern.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frViaDef.h"
#include "dr/FlexDR.h"
#include "dr/FlexGridGraph.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "gtest/gtest.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace drt {

class MazeSpacingCostTest : public Fixture
{
 protected:
  void initTwoLayerGrid(FlexDRWorker& worker,
                        frLayerCoordTrackPatternMap& x_tracks,
                        frLayerCoordTrackPatternMap& y_tracks,
                        const odb::Rect& box)
  {
    addLayer(design->getTech(), "v1", odb::dbTechLayerType::CUT);
    addLayer(design->getTech(),
             "m2",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::VERTICAL);
    auto* tech = design->getTech();
    auto* via_def = makeViaDef("via12", 3, {-40, -40}, {40, 40});
    tech->getLayer(3)->setDefaultViaDef(via_def);
    router_cfg->BOTTOM_ROUTING_LAYER = 2;
    router_cfg->TOP_ROUTING_LAYER = 4;
    frBoundary boundary;
    boundary.setPoints({
        box.ll(),
        {box.xMax(), box.yMin()},
        box.ur(),
        {box.xMin(), box.yMax()},
    });
    design->getTopBlock()->setBoundaries({boundary});
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(false, 100, 5, 200, 2));
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(true, 100, 5, 200, 2));
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(false, 100, 5, 200, 4));
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(true, 100, 5, 200, 4));

    x_tracks.reserve(2);
    y_tracks.reserve(2);
    for (frCoord c = 100; c <= 900; c += 200) {
      x_tracks[2][c] = nullptr;
      y_tracks[2][c] = nullptr;
      x_tracks[4][c] = nullptr;
      y_tracks[4][c] = nullptr;
    }
    worker.setRouteBox(box);
    worker.setExtBox(box);
    worker.gridGraph_.setCost(1, 1, 1);
    worker.gridGraph_.init(
        design.get(), box, box, x_tracks, y_tracks, true, false);
    frMIdx x_dim = 0;
    frMIdx y_dim = 0;
    frMIdx z_dim = 0;
    worker.gridGraph_.getDim(x_dim, y_dim, z_dim);
    ASSERT_EQ(x_dim, 5);
    ASSERT_EQ(y_dim, 5);
    ASSERT_EQ(z_dim, 2);
    ASSERT_TRUE(worker.gridGraph_.hasEdge(2, 1, 0, frDirEnum::U));
  }

  FlexGridGraph& gridGraph(FlexDRWorker& worker) { return worker.gridGraph_; }

  void callPlanarHelper(FlexDRWorker& worker,
                        const odb::Rect& box,
                        frMIdx z,
                        FlexDRWorker::ModCostType type,
                        frCoord width2,
                        frCoord min_spacing)
  {
    worker.modMinSpacingCostPlanarHelper(
        box, z, type, width2, min_spacing, false, false, false, false, false);
  }

  void callViaHelper(FlexDRWorker& worker,
                     const odb::Rect& box,
                     frMIdx z,
                     FlexDRWorker::ModCostType type,
                     frCoord width,
                     frCoord min_spacing,
                     const frViaDef* via_def)
  {
    drEolSpacingConstraint dr_con;
    worker.modMinSpacingCostViaHelper(box,
                                      z,
                                      type,
                                      width,
                                      min_spacing,
                                      via_def,
                                      dr_con,
                                      true,
                                      false,
                                      false,
                                      false);
  }

  void callEolHelper(FlexDRWorker& worker,
                     const odb::Rect& test_box,
                     frMIdx z,
                     FlexDRWorker::ModCostType type,
                     int eol_type)
  {
    worker.modEolSpacingCost_helper(test_box, z, type, eol_type, false, false);
  }

  void callMinimumcutHelper(FlexDRWorker& worker,
                            const odb::Rect& box,
                            frMIdx z,
                            FlexDRWorker::ModCostType type)
  {
    worker.modMinimumcutCostVia(box, z, type, true);
  }

  bool hasPlanarFixedCost(const FlexGridGraph& gg, frMIdx i, frMIdx j, frMIdx z)
  {
    if (i > 0) {
      return gg.hasFixedShapeCostAdj(i - 1, j, z, frDirEnum::E, false);
    }
    return gg.hasFixedShapeCostAdj(i + 1, j, z, frDirEnum::W, false);
  }

  bool hasViaFixedCost(const FlexGridGraph& gg, frMIdx i, frMIdx j, frMIdx z)
  {
    return gg.hasFixedShapeCostAdj(i, j, z, frDirEnum::U, false);
  }
};

TEST_F(MazeSpacingCostTest, PlanarHelperMatchesCornerDistanceAndSkipsColumns)
{
  makeSimpleSpacingConstraint(2, 150);
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  frLayerCoordTrackPatternMap x_tracks;
  frLayerCoordTrackPatternMap y_tracks;
  const odb::Rect grid_box(0, 0, 1000, 1000);
  initTwoLayerGrid(worker, x_tracks, y_tracks, grid_box);

  // box_left is left of x=100 (bx.xMax()=99), so getNodeIdxBox clamps to i=0
  // where dx=150 (dxSquare==bloatDistSquare==22500) and skips the column.
  const odb::Rect box_left(-200, 250, -100, 350);
  callPlanarHelper(worker, box_left, 0, FlexDRWorker::addFixedShape, 100, 150);

  const auto& gg = gridGraph(worker);
  for (int j = 0; j < 5; ++j) {
    EXPECT_FALSE(hasPlanarFixedCost(gg, 0, j, 0)) << "at j=" << j;
  }

  // box=[280,280..350,350], width2=100 (half=50), minSpacing=150 ->
  // bloatDist=150 (bloatDistSquare=22500). Corner distances at (100,100),
  // (100,500), and (500,100) are 33800, 26900, and 26900 (in [22500, 40000)).
  const odb::Rect box(280, 280, 350, 350);
  callPlanarHelper(worker, box, 0, FlexDRWorker::addFixedShape, 100, 150);

  for (int i = 0; i < 5; ++i) {
    const frCoord x = gg.xCoord(i);
    for (int j = 0; j < 5; ++j) {
      const frCoord y = gg.yCoord(j);
      const std::array<odb::Point, 4> corners = {
          odb::Point(x - 50, y - 50),
          odb::Point(x - 50, y + 50),
          odb::Point(x + 50, y - 50),
          odb::Point(x + 50, y + 50),
      };
      frSquaredDistance min_dist_sq
          = std::numeric_limits<frSquaredDistance>::max();
      for (const auto& pt : corners) {
        const frCoord dx
            = std::max({box.xMin() - pt.x(), pt.x() - box.xMax(), 0});
        const frCoord dy
            = std::max({box.yMin() - pt.y(), pt.y() - box.yMax(), 0});
        min_dist_sq = std::min(min_dist_sq,
                               static_cast<frSquaredDistance>(dx) * dx
                                   + static_cast<frSquaredDistance>(dy) * dy);
      }
      const bool expected
          = min_dist_sq < static_cast<frSquaredDistance>(150) * 150;
      EXPECT_EQ(hasPlanarFixedCost(gg, i, j, 0), expected)
          << "at (" << x << ", " << y << ")";
    }
  }
}

TEST_F(MazeSpacingCostTest, ViaHelperSkipsMissingEdgeAndUpdatesReqDistOnPrl)
{
  // Layer 2 (z=0): width=100, 2D PRL table {0, 400} -> {100, 200} spacing.
  makeSpacingConstraint(2);
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  frLayerCoordTrackPatternMap x_tracks;
  frLayerCoordTrackPatternMap y_tracks;
  const odb::Rect grid_box(0, 0, 1000, 1000);
  initTwoLayerGrid(worker, x_tracks, y_tracks, grid_box);

  auto& gg = gridGraph(worker);
  // Disable via edges at (x=300, y=300) and (x=700, y=300) inside query box.
  gg.removeEdge(1, 1, 0, frDirEnum::U);
  gg.removeEdge(3, 1, 0, frDirEnum::U);

  auto* wide_via = makeViaDef("wide_via12", 3, {-250, -40}, {250, 40});
  // Horizontal shape [250, 480, 1000, 520]:
  // - At x=100 (i=0, j=1): via x=[-150..350] overlaps [250..1000] by 100 (<400)
  //   -> reqDist=100; dy = 480 - 340 = 140 >= 100 -> false.
  // - At x=300 (i=1, j=1): missing U edge -> skipped -> false.
  // - At x=500 (i=2, j=1): via x=[250..750] overlaps [250..1000] by 500 (>=400)
  //   -> reqDist=200; dy = 140 < 200 -> true.
  // - At x=700 (i=3, j=1): via x=[450..950] overlaps [250..1000] by 500
  // (>=400),
  //   so it WOULD violate reqDist=200, but missing U edge -> skipped -> false.
  const odb::Rect prl_box(250, 480, 1000, 520);
  callViaHelper(
      worker, prl_box, 0, FlexDRWorker::addFixedShape, 100, 0, wide_via);
  EXPECT_FALSE(hasViaFixedCost(gg, 0, 1, 0));
  EXPECT_FALSE(hasViaFixedCost(gg, 1, 1, 0));
  EXPECT_TRUE(hasViaFixedCost(gg, 2, 1, 0));
  EXPECT_FALSE(hasViaFixedCost(gg, 3, 1, 0));
}

TEST_F(MazeSpacingCostTest, EolAndMinCutSkipMissingViaEdges)
{
  auto* tech = design->getTech();
  auto mincut = std::make_unique<frMinimumcutConstraint>();
  mincut->setWidth(200);
  mincut->setNumCuts(2);
  mincut->setWithin(100);
  tech->getLayer(2)->addMinimumcutConstraint(mincut.get());
  tech->addUConstraint(std::move(mincut));

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  frLayerCoordTrackPatternMap x_tracks;
  frLayerCoordTrackPatternMap y_tracks;
  const odb::Rect grid_box(0, 0, 1000, 1000);
  initTwoLayerGrid(worker, x_tracks, y_tracks, grid_box);

  auto& gg = gridGraph(worker);
  // Disable via edge at (i=1, j=1, z=0), keep (i=2, j=1, z=0) enabled.
  gg.removeEdge(1, 1, 0, frDirEnum::U);

  const odb::Rect test_box(250, 250, 550, 350);
  // eolType=2 tests z=0 via edges.
  callEolHelper(worker, test_box, 0, FlexDRWorker::addFixedShape, 2);
  EXPECT_FALSE(hasViaFixedCost(gg, 1, 1, 0));
  EXPECT_TRUE(hasViaFixedCost(gg, 2, 1, 0));

  // eolType=1 from z=1 tests z-1=0 via edges.
  callEolHelper(worker, test_box, 1, FlexDRWorker::subFixedShape, 1);
  EXPECT_FALSE(hasViaFixedCost(gg, 1, 1, 0));
  EXPECT_FALSE(hasViaFixedCost(gg, 2, 1, 0));

  // modMinimumcutCostVia on fat box [250, 200, 550, 450] (width>=200) skips
  // missing U edge at (1,1,0) and adds cost to live U edge at (2,1,0).
  const odb::Rect fat_box(250, 200, 550, 450);
  callMinimumcutHelper(worker, fat_box, 0, FlexDRWorker::addFixedShape);
  EXPECT_FALSE(hasViaFixedCost(gg, 1, 1, 0));
  EXPECT_TRUE(hasViaFixedCost(gg, 2, 1, 0));
}

}  // namespace drt
