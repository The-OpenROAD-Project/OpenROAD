// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <map>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include "db/drObj/drAccessPattern.h"
#include "db/drObj/drPin.h"
#include "db/infra/frBox.h"
#include "db/obj/frBlock.h"
#include "db/obj/frBoundary.h"
#include "db/obj/frMarker.h"
#include "db/obj/frTrackPattern.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "dr/FlexDR.h"
#include "dr/FlexGridGraph.h"
#include "dr/FlexMazeTypes.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gtest/gtest.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rp/FlexRP.h"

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

TEST_F(Fixture, UnidirectionalLayerSkipsWrongWayTracks)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m2", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 4;

  tech->getLayer(2)->setUnidirectional(true);

  // m1 (HORIZONTAL): preferred Y tracks at 200..800, wrong-way X at 150..750.
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 4, 200, 2));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 150, 4, 200, 2));
  // m2 (VERTICAL): preferred X tracks at 200..800.
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 200, 4, 200, 4));

  const odb::Rect box(0, 0, 1000, 1000);
  for (const bool use_non_pref : {true, false}) {
    router_cfg->USENONPREFTRACKS = use_non_pref;
    FlexDRViaData via_data;
    FlexDRWorker worker(
        &via_data, design.get(), logger.get(), router_cfg.get());
    worker.setRouteBox(box);
    worker.setExtBox(box);
    FlexGridGraph graph(tech, logger.get(), &worker, router_cfg.get());
    frLayerCoordTrackPatternMap x_map;
    frLayerCoordTrackPatternMap y_map;
    graph.init(design.get(), box, box, x_map, y_map, true, false);

    frMIdx x_dim = 0;
    frMIdx y_dim = 0;
    frMIdx z_dim = 0;
    graph.getDim(x_dim, y_dim, z_dim);
    EXPECT_EQ(x_dim, 4);
    EXPECT_EQ(y_dim, 4);
    EXPECT_EQ(z_dim, 2);
    EXPECT_FALSE(graph.hasMazeIdx({150, 200}, 2));
    EXPECT_TRUE(graph.hasMazeIdx({200, 200}, 2));
  }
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
             {3, "via1"},
             {5, "via2"},
             {7, "via3"},
         }) {
      const auto* via_def = makeViaDef(name, cut_layer, {-50, -50}, {50, 50});
      tech->getLayer(cut_layer)->setDefaultViaDef(via_def);
    }

    for (frLayerNum l = 0; l <= tech->getTopLayerNum(); ++l) {
      tech->getLayer(l)->getInterLayerCutSpacingConstraintRef(false).assign(
          tech->getTopLayerNum() + 1, nullptr);
      tech->getLayer(l)->getInterLayerCutSpacingConstraintRef(true).assign(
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

namespace {

class DirectionalMinimumCutTest
    : public InterLayerCutSpacingTest,
      public ::testing::WithParamInterface<
          std::tuple<frMinimumcutConnectionEnum, bool>>
{
};

TEST_P(DirectionalMinimumCutTest, ChecksBothViaOrders)
{
  auto* tech = design->getTech();
  const auto [connection, per_class] = GetParam();
  const bool from_below = connection == frMinimumcutConnectionEnum::FROMBELOW;
  makeMinimumCut(4, 80, 80, 400, connection);
  auto* rule = tech->getLayer(4)->getMinimumcutConstraints().front();
  rule->setNumCuts(2);
  if (per_class) {
    const frLayerNum cut_layer = from_below ? 3 : 5;
    makeCutClass(cut_layer, "VA", 100, 100);
    rule->setCutClass(tech->getLayer(cut_layer), 0, tech->getVias());
  }

  FlexRP prep(design.get(), logger.get(), router_cfg.get());
  prep.main();

  // The 100-wide pads are 300 apart, within the 400 minimum-cut distance.
  constexpr int m2_index = 1;
  constexpr bool down = true;
  constexpr bool up = false;
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(m2_index, down, up, true, 400));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(m2_index, up, down, true, 400));
  const bool other_side = from_below ? up : down;
  EXPECT_FALSE(
      tech->isVia2ViaForbiddenLen(m2_index, other_side, other_side, true, 400));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(m2_index, down, up, true, 600));
}

INSTANTIATE_TEST_SUITE_P(
    MinimumCut,
    DirectionalMinimumCutTest,
    testing::Combine(testing::Values(frMinimumcutConnectionEnum::FROMBELOW,
                                     frMinimumcutConnectionEnum::FROMABOVE),
                     testing::Bool()));

}  // namespace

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

TEST_F(Fixture, CleanupClearsGridStorageAndAccessPointLocations)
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
  x[2][100] = nullptr;
  x[2][200] = nullptr;
  y[2][100] = nullptr;
  graph.init(design.get(), box, box, x, y, true, false);
  frMIdx x_dim = -1;
  frMIdx y_dim = -1;
  frMIdx z_dim = -1;
  graph.getDim(x_dim, y_dim, z_dim);
  ASSERT_GT(x_dim, 0);
  ASSERT_GT(y_dim, 0);
  ASSERT_GT(z_dim, 0);

  graph.cleanup();
  graph.getDim(x_dim, y_dim, z_dim);
  EXPECT_EQ(x_dim, 0);
  EXPECT_EQ(y_dim, 0);
  EXPECT_EQ(z_dim, 0);

  // Verify cleanup() also clears access-point locations if init() did not run.
  FlexGridGraph ap_graph(
      design->getTech(), logger.get(), &worker, router_cfg.get());
  ap_graph.addAccessPointLocation(2, 100, 100);
  ASSERT_TRUE(ap_graph.isAccessPointLocation(2, 100, 100));
  ap_graph.cleanup();
  EXPECT_FALSE(ap_graph.isAccessPointLocation(2, 100, 100));
}

TEST_F(Fixture, MainCleanupReleasesGCWorker)
{
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 2;
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 4, 200, 2));
  initRegionQuery();
  auto marker = std::make_unique<frMarker>();
  marker->setBBox(odb::Rect(0, 0, 100, 100));
  marker->setLayerNum(2);
  marker->setConstraint(design->getTech()->getLayer(2)->getShortConstraint());
  design->getRegionQuery()->addMarker(marker.get());
  design->getTopBlock()->addMarker(std::move(marker));
  frDebugSettings debug;
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setDebugSettings(&debug);
  worker.setDRIter(2);
  worker.setRipupMode(RipUpMode::DRC);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.main(design.get());
  EXPECT_EQ(worker.getInitNumMarkers(), 1);
  EXPECT_EQ(worker.getGCWorker(), nullptr);
  EXPECT_TRUE(worker.end(design.get()));
  EXPECT_TRUE(design->getTopBlock()->getMarkers().empty());
}

TEST_F(Fixture, NodeStateBitpackAndDirtyReset)
{
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 2;
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 100, 1, 100, 2));
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 600, 300);
  worker.setRouteBox(box);
  worker.setExtBox(box);

  for (const bool follow_guide : {true, false}) {
    FlexGridGraph graph(
        design->getTech(), logger.get(), &worker, router_cfg.get());
    frLayerCoordTrackPatternMap x, y;
    x[2][100] = nullptr;
    x[2][200] = nullptr;
    x[2][300] = nullptr;
    x[2][400] = nullptr;
    x[2][500] = nullptr;
    y[2][100] = nullptr;
    graph.init(design.get(), box, box, x, y, true, follow_guide);

    FlexMazeIdx a, b, far;
    graph.getMazeIdx(a, {100, 100}, 2);
    graph.getMazeIdx(b, {200, 100}, 2);
    graph.getMazeIdx(far, {500, 100}, 2);
    EXPECT_TRUE(graph.hasEdge(a.x(), a.y(), a.z(), frDirEnum::E));
    EXPECT_TRUE(graph.hasEdge(b.x(), b.y(), b.z(), frDirEnum::W));
    EXPECT_EQ(graph.hasGuide(a.x(), a.y(), a.z(), frDirEnum::E), !follow_guide);
    if (follow_guide) {
      graph.setGuide(a.x(), a.y(), b.x(), b.y(), a.z());
      EXPECT_TRUE(graph.hasGuide(a.x(), a.y(), a.z(), frDirEnum::E));
      graph.resetGuide(a.x(), a.y(), b.x(), b.y(), a.z());
      EXPECT_FALSE(graph.hasGuide(a.x(), a.y(), a.z(), frDirEnum::E));
    }

    // Search 4 hops along a single y track so tailDir commits Node::prevDir.
    auto make_pin = [](const FlexMazeIdx& dst) {
      drPin pin;
      auto ap = std::make_unique<drAccessPattern>();
      ap->setMazeIdx(dst);
      pin.addAccessPattern(std::move(ap));
      return pin;
    };
    drPin dst_far = make_pin(far);
    std::vector<FlexMazeIdx> conn_comps = {a};
    std::vector<FlexMazeIdx> path;
    FlexMazeIdx cc1 = a;
    FlexMazeIdx cc2 = a;
    std::map<FlexMazeIdx, frBox3D*> taper_boxes;
    graph.setSrc(a);
    graph.setDst(far);
    EXPECT_TRUE(graph.search(
        conn_comps, &dst_far, path, cc1, cc2, {300, 100}, taper_boxes, false));
    ASSERT_EQ(path.size(), 2);
    EXPECT_EQ(path.front(), far);
    EXPECT_EQ(path.back(), a);

    // Clearing only src/dst leaves prevDir set and blocks the reverse search.
    graph.resetSrc();
    graph.resetDst();
    drPin dst_a = make_pin(a);
    path.clear();
    conn_comps = {far};
    cc1 = far;
    cc2 = far;
    graph.setSrc(far);
    graph.setDst(a);
    EXPECT_FALSE(graph.search(
        conn_comps, &dst_a, path, cc1, cc2, {300, 100}, taper_boxes, false));

    // resetStatus() clears prevDir via dirtyPrevDirs_ so reverse search works.
    graph.resetStatus();
    path.clear();
    conn_comps = {far};
    cc1 = far;
    cc2 = far;
    graph.setSrc(far);
    graph.setDst(a);
    EXPECT_TRUE(graph.search(
        conn_comps, &dst_a, path, cc1, cc2, {300, 100}, taper_boxes, false));
    ASSERT_EQ(path.size(), 2);
    EXPECT_EQ(path.front(), a);
    EXPECT_EQ(path.back(), far);

    // Removing an edge must clear both endpoints in adjEdgeMask.
    EXPECT_TRUE(graph.removeEdge(a.x(), a.y(), a.z(), frDirEnum::E));
    EXPECT_FALSE(graph.hasEdge(a.x(), a.y(), a.z(), frDirEnum::E));
    EXPECT_FALSE(graph.hasEdge(b.x(), b.y(), b.z(), frDirEnum::W));
  }
}

}  // namespace drt
