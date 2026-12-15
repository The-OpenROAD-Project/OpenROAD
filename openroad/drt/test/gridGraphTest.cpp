// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "db/drObj/drAccessPattern.h"
#include "db/drObj/drPin.h"
#include "db/infra/frBox.h"
#include "db/obj/frBlock.h"
#include "db/obj/frBoundary.h"
#include "db/obj/frTrackPattern.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "db/tech/frViaDef.h"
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

TEST_F(Fixture, SparseTrackMapsPreserveNativeEdges)
{
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 2;
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 900, 1, 100, 2));
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  FlexGridGraph graph(
      design->getTech(), logger.get(), &worker, router_cfg.get());
  frLayerCoordTrackPatternMap x, y;
  // An absent neighboring layer must not invalidate the current layer map.
  x.reserve(1);
  y.reserve(1);
  x[2][100] = nullptr;
  x[2][200] = nullptr;
  y[2][100] = nullptr;
  graph.init(design.get(), box, box, x, y, true, false);
  FlexMazeIdx start, end;
  ASSERT_TRUE(graph.hasMazeIdx({100, 100}, 2));
  ASSERT_TRUE(graph.hasMazeIdx({200, 100}, 2));
  graph.getMazeIdx(start, {100, 100}, 2);
  graph.getMazeIdx(end, {200, 100}, 2);
  EXPECT_EQ(end.x(), start.x() + 1);
  EXPECT_TRUE(graph.hasEdge(start.x(), start.y(), start.z(), frDirEnum::E));
  EXPECT_TRUE(graph.hasGridCostE(start.x(), start.y(), start.z()));
  EXPECT_FALSE(graph.hasEdge(start.x(), start.y(), start.z(), frDirEnum::U));
}

class InterLayerCutSpacingTest : public Fixture
{
 protected:
  void SetUp() override
  {
    auto* tech = design->getTech();
    addLayer(tech, "v1", odb::dbTechLayerType::CUT);
    addLayer(tech,
             "m2",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::VERTICAL);
    addLayer(tech, "v2", odb::dbTechLayerType::CUT);
    addLayer(tech,
             "m3",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::HORIZONTAL);
    addLayer(tech, "v3", odb::dbTechLayerType::CUT);
    addLayer(tech,
             "m4",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::VERTICAL);

    for (const auto& [cut_layer, name] :
         std::vector<std::pair<frLayerNum, const char*>>{
             {3, "via1"}, {5, "via2"}, {7, "via3"}}) {
      const auto* via_def = makeViaDef(name, cut_layer, {-50, -50}, {50, 50});
      tech->getLayer(cut_layer)->setDefaultViaDef(via_def);
    }

    for (frLayerNum l = 0; l <= tech->getTopLayerNum(); ++l) {
      tech->getLayer(l)->getInterLayerCutSpacingConstraintRef(false).assign(
          tech->getTopLayerNum() + 1, nullptr);
    }
    addInterLayerCutSpacing(7, 5, 200);
    addInterLayerCutSpacing(5, 3, 200);

    frBoundary boundary;
    boundary.setPoints({{0, 0}, {1000, 0}, {1000, 1000}, {0, 1000}});
    design->getTopBlock()->setBoundaries({boundary});

    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(false, 200, 4, 200, 2));
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(true, 200, 4, 200, 4));
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(false, 200, 4, 200, 6));
    design->getTopBlock()->addTrackPattern(
        std::make_unique<frTrackPattern>(true, 200, 4, 200, 8));
  }

  void addInterLayerCutSpacing(frLayerNum layer_num1,
                               frLayerNum layer_num2,
                               frCoord spacing)
  {
    auto* tech = design->getTech();
    auto* layer1 = tech->getLayer(layer_num1);
    const auto* layer2 = tech->getLayer(layer_num2);
    auto con = std::make_unique<frCutSpacingConstraint>(spacing,
                                                        false,
                                                        false,
                                                        layer2->getName(),
                                                        false,
                                                        -1,
                                                        -1,
                                                        false,
                                                        false,
                                                        -1);
    con->setSecondLayerNum(layer_num2);
    layer1->addCutSpacingConstraint(con.get());
    layer1->getInterLayerCutSpacingConstraintRef(false)[layer_num2] = con.get();
    tech->addUConstraint(std::move(con));
  }

  void initWorker(FlexDRWorker& worker) { worker.init(design.get()); }
};

TEST_F(InterLayerCutSpacingTest,
       TopRoutingLayerTrimGuardsUpperCutAndKeepsLowerCost)
{
  router_cfg->TOP_ROUTING_LAYER = 4;  // m2
  auto [macro, db_macro] = makeMacro("OBS", 0, 0, 1000, 1000);
  makeMacroObs(macro, 350, 350, 450, 450, /*lNum=*/5);  // v2 cut blockage
  makeInst("obs_inst", macro, db_macro);
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  frMIdx x_dim = 0;
  frMIdx y_dim = 0;
  frMIdx z_dim = 0;
  worker.getGridGraph().getDim(x_dim, y_dim, z_dim);
  EXPECT_EQ(z_dim, 2);

  // Positive control: v2 (z=1) -> v1 (z2=0) must still add via cost on m1/v1.
  FlexMazeIdx near_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({400, 400}, 2));
  worker.getGridGraph().getMazeIdx(near_idx, {400, 400}, 2);
  EXPECT_EQ(near_idx.z(), 0);
  EXPECT_TRUE(worker.getGridGraph().hasFixedShapeCostAdj(
      near_idx.x(), near_idx.y(), near_idx.z(), frDirEnum::U));

  FlexMazeIdx far_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({800, 800}, 2));
  worker.getGridGraph().getMazeIdx(far_idx, {800, 800}, 2);
  EXPECT_FALSE(worker.getGridGraph().hasFixedShapeCostAdj(
      far_idx.x(), far_idx.y(), far_idx.z(), frDirEnum::U));
}

TEST_F(InterLayerCutSpacingTest, LowerCutBelowBottomGridLayerDoesNotUnderflow)
{
  router_cfg->TOP_ROUTING_LAYER = 8;  // m4
  auto* tech = design->getTech();
  const auto* via0 = makeViaDef("via0", 1, {-50, -50}, {50, 50});
  tech->getLayer(1)->setDefaultViaDef(via0);
  addInterLayerCutSpacing(3, 1, 200);

  auto [macro, db_macro] = makeMacro("OBS_V1", 0, 0, 1000, 1000);
  makeMacroObs(macro, 350, 350, 450, 450, /*lNum=*/3);  // v1 cut blockage
  makeInst("obs_v1_inst", macro, db_macro);
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  // Positive control: v1 (z=0) -> v2 (z2=1) still adds via cost on m2/v2 while
  // v1 (z=0) -> v0 (z2=-1) returns early without underflowing the grid.
  FlexMazeIdx near_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({400, 400}, 4));
  worker.getGridGraph().getMazeIdx(near_idx, {400, 400}, 4);
  EXPECT_EQ(near_idx.z(), 1);
  EXPECT_TRUE(worker.getGridGraph().hasFixedShapeCostAdj(
      near_idx.x(), near_idx.y(), near_idx.z(), frDirEnum::U));

  FlexMazeIdx far_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({800, 800}, 4));
  worker.getGridGraph().getMazeIdx(far_idx, {800, 800}, 4);
  EXPECT_FALSE(worker.getGridGraph().hasFixedShapeCostAdj(
      far_idx.x(), far_idx.y(), far_idx.z(), frDirEnum::U));
}

TEST_F(Fixture, NodeStateBitpackAndDirtyReset)
{
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 2;
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 100, 3, 100, 2));
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 500, 500);
  worker.setRouteBox(box);
  worker.setExtBox(box);

  for (const bool follow_guide : {true, false}) {
    FlexGridGraph graph(
        design->getTech(), logger.get(), &worker, router_cfg.get());
    frLayerCoordTrackPatternMap x, y;
    x[2][100] = nullptr;
    x[2][200] = nullptr;
    x[2][300] = nullptr;
    y[2][100] = nullptr;
    y[2][200] = nullptr;
    graph.init(design.get(), box, box, x, y, true, follow_guide);

    FlexMazeIdx a, b;
    graph.getMazeIdx(a, {100, 100}, 2);
    graph.getMazeIdx(b, {200, 100}, 2);
    EXPECT_TRUE(graph.hasEdge(a.x(), a.y(), a.z(), frDirEnum::E));
    EXPECT_TRUE(graph.hasEdge(b.x(), b.y(), b.z(), frDirEnum::W));
    EXPECT_EQ(graph.hasGuide(a.x(), a.y(), a.z(), frDirEnum::E), !follow_guide);
    if (follow_guide) {
      graph.setGuide(a.x(), a.y(), b.x(), b.y(), a.z());
      EXPECT_TRUE(graph.hasGuide(a.x(), a.y(), a.z(), frDirEnum::E));
      graph.resetGuide(a.x(), a.y(), b.x(), b.y(), a.z());
      EXPECT_FALSE(graph.hasGuide(a.x(), a.y(), a.z(), frDirEnum::E));
    }

    // Run a real maze search, then resetStatus() and verify a second search
    // in the opposite direction succeeds cleanly with no stale prevDir/src/dst.
    auto make_pin = [](const FlexMazeIdx& dst) {
      drPin pin;
      auto ap = std::make_unique<drAccessPattern>();
      ap->setMazeIdx(dst);
      pin.addAccessPattern(std::move(ap));
      return pin;
    };
    drPin dst_b = make_pin(b);
    std::vector<FlexMazeIdx> conn_comps = {a};
    std::vector<FlexMazeIdx> path;
    FlexMazeIdx cc1 = a;
    FlexMazeIdx cc2 = a;
    std::map<FlexMazeIdx, frBox3D*> taper_boxes;
    graph.setSrc(a);
    graph.setDst(b);
    EXPECT_TRUE(graph.search(
        conn_comps, &dst_b, path, cc1, cc2, {150, 100}, taper_boxes, false));
    ASSERT_FALSE(path.empty());

    graph.resetStatus();
    drPin dst_a = make_pin(a);
    path.clear();
    conn_comps = {b};
    cc1 = b;
    cc2 = b;
    graph.setSrc(b);
    graph.setDst(a);
    EXPECT_TRUE(graph.search(
        conn_comps, &dst_a, path, cc1, cc2, {150, 100}, taper_boxes, false));
    ASSERT_FALSE(path.empty());

    // Removing an edge must clear both endpoints in adjEdgeMask.
    EXPECT_TRUE(graph.removeEdge(a.x(), a.y(), a.z(), frDirEnum::E));
    EXPECT_FALSE(graph.hasEdge(a.x(), a.y(), a.z(), frDirEnum::E));
    EXPECT_FALSE(graph.hasEdge(b.x(), b.y(), b.z(), frDirEnum::W));
  }
}

}  // namespace drt
