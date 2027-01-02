// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <vector>

#include "db/obj/frTrackPattern.h"
#include "db/tech/frLayer.h"
#include "dr/FlexDR.h"
#include "dr/FlexGridGraph.h"
#include "dr/FlexMazeTypes.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gtest/gtest.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace drt {

class SplitNodeCountTest : public Fixture
{
 protected:
  static frMIdx nodeIdx(const FlexGridGraph& graph, const FlexMazeIdx& m)
  {
    return graph.getIdx(m.x(), m.y(), m.z());
  }
  static bool ndrAllocated(const FlexGridGraph& graph)
  {
    return !graph.ndrCounts_.empty();
  }
};

TEST_F(SplitNodeCountTest, SplitNodeCountFlagsAndLazyNdr)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m2", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  const auto* via1 = makeViaDef("via1", 3, {-50, -50}, {50, 50});
  tech->getLayer(3)->setDefaultViaDef(via1);
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 100, 2, 100, 2));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 100, 2, 100, 4));
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 4;

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 400, 400);
  worker.setRouteBox(box);
  worker.setExtBox(box);

  FlexGridGraph graph(tech, logger.get(), &worker, router_cfg.get());
  frLayerCoordTrackPatternMap x, y;
  x[2][100] = nullptr;
  x[2][200] = nullptr;
  x[4][100] = nullptr;
  x[4][200] = nullptr;
  y[2][100] = nullptr;
  y[2][200] = nullptr;
  y[4][100] = nullptr;
  y[4][200] = nullptr;
  graph.init(design.get(), box, box, x, y, true, false);
  graph.setCost(/*drcCostIn=*/10, /*markerCostIn=*/20, /*FixedShapeCostIn=*/30);

  FlexMazeIdx a, east, north, up;
  ASSERT_TRUE(graph.hasMazeIdx({100, 100}, 2));
  ASSERT_TRUE(graph.hasMazeIdx({200, 100}, 2));
  ASSERT_TRUE(graph.hasMazeIdx({100, 200}, 2));
  ASSERT_TRUE(graph.hasMazeIdx({100, 100}, 4));
  graph.getMazeIdx(a, {100, 100}, 2);
  graph.getMazeIdx(east, {200, 100}, 2);
  graph.getMazeIdx(north, {100, 200}, 2);
  graph.getMazeIdx(up, {100, 100}, 4);
  const frMIdx east_idx = nodeIdx(graph, east);
  const frMIdx north_idx = nodeIdx(graph, north);
  const frMIdx a_idx = nodeIdx(graph, a);
  frLayer* m1 = tech->getLayer(2);
  frLayer* m2 = tech->getLayer(4);

  // Lazy NDR mutations before allocation must leave flags and counts clear.
  graph.setFixedShapeCostPlanarHorz(east_idx, 0, true);
  graph.setFixedShapeCostPlanarVert(north_idx, 0, true);
  graph.setFixedShapeCostVia(a_idx, 0, true);
  graph.resetRouteShapeCostVia(a_idx, true);
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_FALSE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, true));
  EXPECT_FALSE(ndrAllocated(graph));
#ifndef DEBUG_DRT_UNDERFLOW
  graph.setFixedShapeCostPlanarHorz(east_idx, 256, true);
  EXPECT_FALSE(ndrAllocated(graph));
  graph.subRouteShapeCostPlanar(east_idx, true);
  graph.subRouteShapeCostVia(a_idx, true);
  graph.subFixedShapeCostPlanar(east_idx, true);
  graph.subFixedShapeCostVia(a_idx, true);
  EXPECT_EQ(graph.getRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true),
            0);
  EXPECT_FALSE(ndrAllocated(graph));
#endif

  // Route shape planar and via flags stay set until count reaches zero.
  graph.addRouteShapeCostPlanar(east_idx, false);
  graph.addRouteShapeCostPlanar(east_idx, false);
  EXPECT_EQ(
      graph.getRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false), 2);
  EXPECT_TRUE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));
  graph.subRouteShapeCostPlanar(east_idx, false);
  EXPECT_TRUE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));
  graph.subRouteShapeCostPlanar(east_idx, false);
  EXPECT_FALSE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));

  graph.addRouteShapeCostVia(a_idx, false);
  graph.addRouteShapeCostVia(a_idx, false);
  EXPECT_TRUE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, false));
  EXPECT_TRUE(
      graph.hasRouteShapeCostAdj(up.x(), up.y(), up.z(), frDirEnum::D, false));
  graph.resetRouteShapeCostVia(a_idx, false);
  EXPECT_FALSE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, false));

  // Fixed shape add, sub, set, truncation, and via override.
  graph.addFixedShapeCostPlanar(east_idx, false);
  graph.addFixedShapeCostPlanar(east_idx, false);
  EXPECT_TRUE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));
  graph.subFixedShapeCostPlanar(east_idx, false);
  EXPECT_TRUE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));
  graph.subFixedShapeCostPlanar(east_idx, false);
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));

  graph.setFixedShapeCostPlanarVert(north_idx, 3, false);
  EXPECT_EQ(
      graph.getFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::N, false), 3);
  EXPECT_TRUE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::N, false));
#ifndef DEBUG_DRT_UNDERFLOW
  graph.setFixedShapeCostPlanarVert(north_idx, 256, false);
  EXPECT_EQ(
      graph.getFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::N, false), 0);
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::N, false));
#else
  graph.setFixedShapeCostPlanarVert(north_idx, 0, false);
#endif

  graph.addFixedShapeCostVia(a_idx, false);
  EXPECT_TRUE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, false));
  graph.setOverrideShapeCostVia(a.x(), a.y(), a.z());
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, false));
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, true));
  graph.resetOverrideShapeCostVia(a.x(), a.y(), a.z());
  graph.setFixedShapeCostVia(a_idx, 0, false);
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, false));

  // Marker planar and via add and decay to zero clear hot flags and history.
  std::vector<frMIdx> planar_marked;
  graph.addMarkerCostPlanarTrack(east.x(), east.y(), east.z(), planar_marked);
  ASSERT_EQ(planar_marked.size(), 1);
  EXPECT_EQ(planar_marked[0], east_idx);
  EXPECT_EQ(graph.getMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::E), 10);
  EXPECT_TRUE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::E));
  EXPECT_FALSE(graph.decayMarkerCostPlanarByIdx(east_idx, 0.5f));
  EXPECT_TRUE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::E));
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(graph.decayMarkerCostPlanar(east.x(), east.y(), east.z()));
  }
  EXPECT_TRUE(graph.decayMarkerCostPlanar(east.x(), east.y(), east.z()));
  EXPECT_FALSE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::E));

  std::vector<frMIdx> via_marked;
  EXPECT_TRUE(graph.addMarkerCostViaByIdx(a_idx, via_marked));
  EXPECT_FALSE(graph.addMarkerCostViaByIdx(a_idx, via_marked));
  ASSERT_EQ(via_marked.size(), 1);
  EXPECT_TRUE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::U));
  EXPECT_TRUE(graph.decayMarkerCostViaByIdx(a_idx, 0.0f));
  EXPECT_FALSE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::U));
  // After decay clears inViaHistory, re-adding via marker cost succeeds.
  EXPECT_TRUE(graph.addMarkerCostViaByIdx(a_idx, via_marked));
  EXPECT_TRUE(graph.decayMarkerCostViaByIdx(a_idx, 0.0f));

  graph.addMarkerCost(a.x(), a.y(), a.z(), frDirEnum::E);
  EXPECT_TRUE(
      graph.hasMarkerCostAdj(east.x(), east.y(), east.z(), frDirEnum::W));
  EXPECT_TRUE(graph.decayMarkerCost(a.x(), a.y(), a.z(), frDirEnum::E, 0.0f));
  EXPECT_FALSE(
      graph.hasMarkerCostAdj(east.x(), east.y(), east.z(), frDirEnum::W));

  graph.addMarkerCost(a.x(), a.y(), a.z(), frDirEnum::U);
  EXPECT_TRUE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::U));
  for (int i = 0; i < 9; ++i) {
    EXPECT_FALSE(graph.decayMarkerCostVia(a.x(), a.y(), a.z()));
  }
  EXPECT_TRUE(graph.decayMarkerCostVia(a.x(), a.y(), a.z()));
  EXPECT_FALSE(graph.hasMarkerCostAdj(a.x(), a.y(), a.z(), frDirEnum::U));

  // Multiple NDR counters share hasAnyNdr without leaking across fields.
  const frCost base_east
      = graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::E, m1, true, false);
  const frCost base_north
      = graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::N, m1, true, false);
  const frCost base_up
      = graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::U, m1, true, false);
  const frCost base_down
      = graph.getCosts(up.x(), up.y(), up.z(), frDirEnum::D, m2, true, false);

  graph.addRouteShapeCostPlanar(east_idx, true);
  EXPECT_TRUE(ndrAllocated(graph));
  EXPECT_TRUE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  graph.setFixedShapeCostPlanarHorz(east_idx, 2, true);
  EXPECT_FALSE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, false));
  EXPECT_TRUE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_TRUE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::E, m1, false, false),
            base_east);
  EXPECT_GT(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::E, m1, true, false),
            base_east);
  // Clearing one NDR field keeps the sibling NDR field visible.
  graph.subRouteShapeCostPlanar(east_idx, true);
  EXPECT_FALSE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_TRUE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  graph.setFixedShapeCostPlanarHorz(east_idx, 0, true);
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::E, m1, true, false),
            base_east);

  graph.addFixedShapeCostPlanar(north_idx, true);
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::N, m1, false, false),
            base_north);
  EXPECT_GT(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::N, m1, true, false),
            base_north);
  graph.subFixedShapeCostPlanar(north_idx, true);
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::N, m1, true, false),
            base_north);

  graph.addRouteShapeCostVia(a_idx, true);
  EXPECT_GT(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::U, m1, true, false),
            base_up);
  EXPECT_GT(
      graph.getCosts(up.x(), up.y(), up.z(), frDirEnum::D, m2, true, false),
      base_down);
  graph.resetRouteShapeCostVia(a_idx, true);
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::U, m1, true, false),
            base_up);

  graph.addFixedShapeCostVia(a_idx, true);
  EXPECT_GT(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::U, m1, true, false),
            base_up);
  EXPECT_GT(
      graph.getCosts(up.x(), up.y(), up.z(), frDirEnum::D, m2, true, false),
      base_down);
  graph.setOverrideShapeCostVia(a.x(), a.y(), a.z());
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::U, m1, true, false),
            base_up);
  EXPECT_EQ(
      graph.getCosts(up.x(), up.y(), up.z(), frDirEnum::D, m2, true, false),
      base_down);
  graph.resetOverrideShapeCostVia(a.x(), a.y(), a.z());
  graph.subFixedShapeCostVia(a_idx, true);
  EXPECT_EQ(graph.getCosts(a.x(), a.y(), a.z(), frDirEnum::U, m1, true, false),
            base_up);

  graph.cleanup();
  EXPECT_FALSE(ndrAllocated(graph));
  graph.init(design.get(), box, box, x, y, true, false);
  EXPECT_FALSE(ndrAllocated(graph));
  EXPECT_FALSE(
      graph.hasRouteShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::E, true));
  EXPECT_FALSE(
      graph.hasFixedShapeCostAdj(a.x(), a.y(), a.z(), frDirEnum::U, true));
}

}  // namespace drt
