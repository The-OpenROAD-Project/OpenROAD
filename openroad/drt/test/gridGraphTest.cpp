// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <queue>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "db/drObj/drAccessPattern.h"
#include "db/drObj/drFig.h"
#include "db/drObj/drNet.h"
#include "db/drObj/drPin.h"
#include "db/drObj/drShape.h"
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
#include "dr/FlexWavefront.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gc/FlexGC.h"
#include "gtest/gtest.h"
#include "odb/db.h"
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

TEST_F(InterLayerCutSpacingTest, CutSpacingTableNegativePrlAppliesSecondSpacing)
{
  router_cfg->TOP_ROUTING_LAYER = 4;  // m2
  makeCutClass(3, "VA", 100, 100);
  auto* db_rule = odb::dbTechLayerCutSpacingTableDefRule::create(
      db_tech->findLayer("v1"));
  db_rule->setDefault(50);
  db_rule->setPrlValid(true);
  db_rule->setPrl(-120);
  std::map<std::string, uint32_t> row_map{{"VA/END", 0}, {"VA/SIDE", 1}};
  std::map<std::string, uint32_t> col_map{{"VA/END", 0}, {"VA/SIDE", 1}};
  std::vector<std::vector<std::pair<int, int>>> table{
      {{50, 250}, {50, 250}},
      {{50, 250}, {50, 250}},
  };
  db_rule->setSpacingTable(table, row_map, col_map);
  makeLef58CutSpcTbl(3, db_rule);

  FlexRP rp(design.get(), logger.get(), router_cfg.get());
  rp.main();

  auto [macro, db_macro] = makeMacro("OBS_NEG_PRL", 0, 0, 1000, 1000);
  makeMacroObs(macro, 350, 350, 450, 450, /*lNum=*/3);  // v1 cut at (400, 400)
  makeInst("obs_neg_prl_inst", macro, db_macro);
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  // Diagonal via at (600, 600) has dx=100, dy=100 => prl=-100 > -120 and
  // dist^2 = 20000 in [50^2, 250^2), so SECOND spacing (250) must add cost.
  FlexMazeIdx diag_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({600, 600}, 2));
  worker.getGridGraph().getMazeIdx(diag_idx, {600, 600}, 2);
  EXPECT_TRUE(worker.getGridGraph().hasFixedShapeCostAdj(
      diag_idx.x(), diag_idx.y(), diag_idx.z(), frDirEnum::U));

  // Diagonal via at (800, 800) has prl=-300 <= -120 => FIRST spacing (50).
  FlexMazeIdx far_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({800, 800}, 2));
  worker.getGridGraph().getMazeIdx(far_idx, {800, 800}, 2);
  EXPECT_FALSE(worker.getGridGraph().hasFixedShapeCostAdj(
      far_idx.x(), far_idx.y(), far_idx.z(), frDirEnum::U));
}

TEST_F(InterLayerCutSpacingTest,
       CutSpacingTablePositivePrlUsesFirstSpacingBelowThreshold)
{
  router_cfg->TOP_ROUTING_LAYER = 4;  // m2
  makeCutClass(3, "VA", 100, 100);
  auto* db_rule = odb::dbTechLayerCutSpacingTableDefRule::create(
      db_tech->findLayer("v1"));
  db_rule->setDefault(50);
  db_rule->setPrlValid(true);
  db_rule->setPrl(60);
  std::map<std::string, uint32_t> row_map{{"VA/END", 0}, {"VA/SIDE", 1}};
  std::map<std::string, uint32_t> col_map{{"VA/END", 0}, {"VA/SIDE", 1}};
  std::vector<std::vector<std::pair<int, int>>> table{
      {{50, 250}, {50, 250}},
      {{50, 250}, {50, 250}},
  };
  db_rule->setSpacingTable(table, row_map, col_map);
  makeLef58CutSpcTbl(3, db_rule);

  FlexRP rp(design.get(), logger.get(), router_cfg.get());
  rp.main();

  auto [macro, db_macro] = makeMacro("OBS_POS_PRL", 0, 0, 1000, 1000);
  makeMacroObs(macro, 350, 410, 450, 510, /*lNum=*/3);
  makeInst("obs_pos_prl_inst", macro, db_macro);
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  // Via at (600, 400) has dx=100, dy=-40 => prl=40 <= 60 (positive but below
  // rule PRL), so FIRST spacing (50) applies and dist=100 must not add cost.
  FlexMazeIdx below_prl_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({600, 400}, 2));
  worker.getGridGraph().getMazeIdx(below_prl_idx, {600, 400}, 2);
  EXPECT_FALSE(worker.getGridGraph().hasFixedShapeCostAdj(
      below_prl_idx.x(), below_prl_idx.y(), below_prl_idx.z(), frDirEnum::U));

  // Via at (400, 200) has dx=-100, dy=160 => prl=100 > 60, so SECOND spacing
  // (250) applies and dist=160 must add cost.
  FlexMazeIdx above_prl_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({400, 200}, 2));
  worker.getGridGraph().getMazeIdx(above_prl_idx, {400, 200}, 2);
  EXPECT_TRUE(worker.getGridGraph().hasFixedShapeCostAdj(
      above_prl_idx.x(), above_prl_idx.y(), above_prl_idx.z(), frDirEnum::U));
}

TEST_F(InterLayerCutSpacingTest,
       InterLayerCutSpacingTableUsesSecondLayerViaCutClassAndPrl)
{
  router_cfg->TOP_ROUTING_LAYER = 6;  // m3
  auto* tech = design->getTech();
  // Remove legacy inter-layer spacing on v2->v1 so only LEF58 table applies.
  tech->getLayer(5)->getInterLayerCutSpacingConstraintRef(false)[3] = nullptr;

  // v1 (secondLayer) default via is 100x100 (VSML), while v2 default via is
  // 200x200 (VLRG). Both cut classes exist on v1 so using v2's bbox on v1
  // misclassifies v1 as VLRG instead of VSML.
  makeCutClass(3, "VSML", 100, 100);
  makeCutClass(3, "VLRG", 200, 200);
  makeCutClass(5, "VLRG", 200, 200);
  const auto* via2_large
      = makeViaDef("via2_large", 5, {-100, -100}, {100, 100});
  tech->getLayer(5)->setDefaultViaDef(via2_large);

  auto* db_rule = odb::dbTechLayerCutSpacingTableDefRule::create(
      db_tech->findLayer("v2"));
  db_rule->setLayerValid(true);
  db_rule->setSecondLayer(db_tech->findLayer("v1"));
  db_rule->setDefault(50);
  db_rule->setPrlValid(true);
  db_rule->setPrl(0);
  db_rule->addPrlEntry("VLRG", "VSML", -120);
  std::map<std::string, uint32_t> col_map{{"VLRG/END", 0}, {"VLRG/SIDE", 1}};
  std::map<std::string, uint32_t> row_map{
      {"VSML/END", 0},
      {"VSML/SIDE", 1},
      {"VLRG/END", 2},
      {"VLRG/SIDE", 3},
  };
  std::vector<std::vector<std::pair<int, int>>> table{
      {{50, 250}, {50, 250}},  // (VLRG, VSML/END)
      {{50, 250}, {50, 250}},  // (VLRG, VSML/SIDE)
      {{50, 50}, {50, 50}},    // (VLRG, VLRG/END)
      {{50, 50}, {50, 50}},    // (VLRG, VLRG/SIDE)
  };
  db_rule->setSpacingTable(table, row_map, col_map);
  makeLef58CutSpcTbl(5, db_rule);

  FlexRP rp(design.get(), logger.get(), router_cfg.get());
  rp.main();

  const auto* con
      = tech->getLayer(5)->getLef58DefaultInterCutSpcTblConstraint();
  ASSERT_NE(con, nullptr);
  EXPECT_EQ(con->getDefaultSpacing(), (std::pair<frCoord, frCoord>{50, 250}));
  EXPECT_EQ(con->getDefaultPrl(), -120);

  auto [macro, db_macro] = makeMacro("OBS_INTER_TBL", 0, 0, 1000, 1000);
  makeMacroObs(
      macro, 300, 300, 500, 500, /*lNum=*/5);  // v2 200x200 at (400,400)
  makeInst("obs_inter_tbl_inst", macro, db_macro);
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 1000, 1000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  // v1 cut at (600, 600) is (550, 550)-(650, 650): dx=50, dy=50 => prl=-50
  // (> -120) and dist^2=5000 in [50^2, 250^2), so cost must be added on v1.
  FlexMazeIdx diag_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({600, 600}, 2));
  worker.getGridGraph().getMazeIdx(diag_idx, {600, 600}, 2);
  EXPECT_TRUE(worker.getGridGraph().hasFixedShapeCostAdj(
      diag_idx.x(), diag_idx.y(), diag_idx.z(), frDirEnum::U));

  // v1 cut at (800, 800) has dx=250, dy=250 => prl=-250 <= -120 => FIRST (50).
  FlexMazeIdx far_idx;
  ASSERT_TRUE(worker.getGridGraph().hasMazeIdx({800, 800}, 2));
  worker.getGridGraph().getMazeIdx(far_idx, {800, 800}, 2);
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
    y[2][200] = nullptr;
    // Layer 2's wrong-way edges follow the tracks of the layer two below.
    x[0][200] = nullptr;
    x[0][300] = nullptr;
    x[0][400] = nullptr;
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

    // Search 4 hops along y = 100. The wrong-way edges to y = 200 make every
    // node on the way a search stop, so tailDir commits Node::prevDir. Their
    // y = 200 ends are sources that are never queued, so the search skips
    // them without costing a turn, which needs via tables this tech lacks.
    EXPECT_TRUE(graph.hasEdge(b.x(), b.y(), b.z(), frDirEnum::N));
    auto set_turn_stops = [&graph, &a] {
      for (const frCoord x_coord : {200, 300, 400}) {
        FlexMazeIdx upper;
        graph.getMazeIdx(upper, {x_coord, 200}, a.z());
        graph.setSrc(upper);
      }
    };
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
    set_turn_stops();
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
    set_turn_stops();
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
    set_turn_stops();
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

namespace {

void expectWavefrontGridEq(const FlexWavefrontGrid& got,
                           const FlexWavefrontGrid& exp)
{
  EXPECT_EQ(got.primaryKey(), exp.primaryKey());
  EXPECT_EQ(got.secondaryKey(), exp.secondaryKey());
  EXPECT_EQ(got.getCost(), exp.getCost());
  EXPECT_EQ(got.getDist(), exp.getDist());
  EXPECT_EQ(got.getPathCost(), exp.getPathCost());
  EXPECT_EQ(got.x(), exp.x());
  EXPECT_EQ(got.y(), exp.y());
  EXPECT_EQ(got.z(), exp.z());
  EXPECT_EQ(got.isPrevViaUp(), exp.isPrevViaUp());
  EXPECT_EQ(got.getTLength(), exp.getTLength());
  EXPECT_EQ(got.getLastDir(), exp.getLastDir());
  EXPECT_EQ(got.getBackTraceBuffer(), exp.getBackTraceBuffer());
  frCoord got_vx = 0;
  frCoord got_vy = 0;
  frCoord exp_vx = 0;
  frCoord exp_vy = 0;
  got.getVLength(got_vx, got_vy);
  exp.getVLength(exp_vx, exp_vy);
  EXPECT_EQ(got_vx, exp_vx);
  EXPECT_EQ(got_vy, exp_vy);
}

struct FieldwiseLess
{
  static auto rank(const FlexWavefrontGrid& grid)
  {
    frCoord length_x = 0;
    frCoord length_y = 0;
    grid.getVLength(length_x, length_y);
    return std::make_tuple(-static_cast<int64_t>(grid.getCost()),
                           -static_cast<int64_t>(grid.getDist()),
                           grid.z(),
                           grid.getPathCost(),
                           -grid.x(),
                           -grid.y(),
                           -static_cast<int>(grid.getLastDir()),
                           !grid.isPrevViaUp(),
                           -static_cast<int64_t>(grid.getTLength()),
                           -static_cast<int64_t>(length_x),
                           -static_cast<int64_t>(length_y),
                           -static_cast<int>(grid.getBackTraceBuffer()));
  }
  bool operator()(const FlexWavefrontGrid& a, const FlexWavefrontGrid& b) const
  {
    return rank(a) < rank(b);
  }
};

using ReferenceQueue = std::priority_queue<FlexWavefrontGrid,
                                           std::vector<FlexWavefrontGrid>,
                                           FieldwiseLess>;

}  // namespace

TEST(FlexWavefrontTest, MatchesStdPriorityQueueAndReplaceTop)
{
  auto make_grid = [](int x,
                      int y,
                      int z,
                      frCoord dist,
                      frCost path_cost,
                      frCost cost,
                      uint8_t buf,
                      bool prev_up,
                      frCoord tlen) {
    return FlexWavefrontGrid(
        x, y, z, x * 10, y * 10, prev_up, tlen, dist, path_cost, cost, buf);
  };

  std::vector<FlexWavefrontGrid> items;
  items.reserve(160);
  // Cover normal costs, ties on cost+dist, extreme zIdx (<0, 61, 62, 63, 100),
  // and pathCost ties differing only in low 6 bits.
  const std::vector<int> zs = {-2, -1, 0, 1, 15, 61, 62, 63, 100};
  const std::vector<frCoord> dists = {-50, 0, 10, 10, 200};
  const std::vector<frCost> costs
      = {0, 100, 100, 250, 5000, 0x80000000u, 0xFFFFFFFFu};
  const std::vector<frCost> paths = {0, 1, 63, 64, 65, 1024, 0xFFFFFFFFu};
  for (size_t i = 0; i < 160; ++i) {
    items.push_back(make_grid(static_cast<int>((i * 7) % 11),
                              static_cast<int>((i * 13) % 9),
                              zs[i % zs.size()],
                              dists[(i / 3) % dists.size()],
                              paths[(i / 5) % paths.size()],
                              costs[(i / 7) % costs.size()],
                              static_cast<uint8_t>(i & 0x3Fu),
                              (i & 1u) != 0,
                              static_cast<frCoord>((i * 3) % 5)));
  }

  FlexWavefront wf;
  ReferenceQueue ref;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0 && (i % 5 == 0) && !wf.empty()) {
      const bool wf_outranks = wf.outranksTop(items[i]);
      const bool ref_outranks = FieldwiseLess{}(ref.top(), items[i]);
      EXPECT_EQ(ref.top() < items[i], ref_outranks) << "mismatch at i=" << i;
      EXPECT_EQ(wf_outranks, ref_outranks) << "mismatch at i=" << i;
      if (!wf_outranks) {
        const FlexWavefrontGrid got = wf.replaceTop(items[i]);
        const FlexWavefrontGrid exp = ref.top();
        ref.pop();
        ref.push(items[i]);
        expectWavefrontGridEq(got, exp);
        continue;
      }
    }
    wf.push(items[i]);
    ref.push(items[i]);
  }
  ASSERT_EQ(wf.size(), ref.size());
  while (!ref.empty()) {
    const FlexWavefrontGrid got = wf.popTop();
    const FlexWavefrontGrid exp = ref.top();
    ref.pop();
    expectWavefrontGridEq(got, exp);
  }
  EXPECT_TRUE(wf.empty());
}

TEST(FlexWavefrontTest, RandomizedInterleavedOpsAndFullTies)
{
  std::mt19937 rng(0x5eed1234u);  // NOLINT(bugprone-random-generator-seed)
  const std::vector<int> zs = {-2, -1, 0, 1, 15, 61, 62, 63, 100};
  const std::vector<frCoord> dists = {-500, -1, 0, 10, 10, 200};
  const std::vector<frCost> costs
      = {0, 100, 100, 100, 250, 5000, 0x80000000u, 0xFFFFFFFFu};
  const std::vector<frCost> paths = {0, 1, 63, 64, 65, 127, 1024, 0xFFFFFFFFu};
  const std::vector<frCoord> vlengths = {-20, 0, 15, 15, 90};
  const std::vector<frCoord> tlengths = {0, 1, 4, 12};

  auto rand_grid = [&] {
    return FlexWavefrontGrid(static_cast<int>(rng() % 5),
                             static_cast<int>(rng() % 5),
                             zs[rng() % zs.size()],
                             vlengths[rng() % vlengths.size()],
                             vlengths[rng() % vlengths.size()],
                             (rng() & 1u) != 0,
                             tlengths[rng() % tlengths.size()],
                             dists[rng() % dists.size()],
                             paths[rng() % paths.size()],
                             costs[rng() % costs.size()],
                             static_cast<uint8_t>(rng() & 0x3Fu));
  };

  FlexWavefront wf;
  for (int round = 0; round < 3; ++round) {
    if (round > 0) {
      wf.cleanup();
    }
    ReferenceQueue ref;
    std::vector<FlexWavefrontGrid> recent;
    recent.reserve(256);

    auto pick_candidate = [&] {
      const uint32_t kind = rng() % 10;
      if (!ref.empty() && kind == 0) {
        // Exact duplicate full tie against current queue top.
        return ref.top();
      }
      if (!recent.empty() && kind == 1) {
        // Exact duplicate full tie against a previously inserted entry.
        return recent[rng() % recent.size()];
      }
      if (!recent.empty() && kind == 2) {
        // Near-tie differing only in low-order payload fields.
        const FlexWavefrontGrid& base = recent[rng() % recent.size()];
        frCoord vx = 0;
        frCoord vy = 0;
        base.getVLength(vx, vy);
        const uint32_t field = rng() % 4;
        if (field == 0) {
          vx = vlengths[rng() % vlengths.size()];
        } else if (field == 1) {
          vy = vlengths[rng() % vlengths.size()];
        }
        const bool prev_up
            = (field == 2) ? !base.isPrevViaUp() : base.isPrevViaUp();
        const uint8_t buf
            = (field == 3) ? static_cast<uint8_t>(
                                 (base.getBackTraceBuffer() ^ 0x15u) & 0x3Fu)
                           : base.getBackTraceBuffer();
        return FlexWavefrontGrid(base.x(),
                                 base.y(),
                                 base.z(),
                                 vx,
                                 vy,
                                 prev_up,
                                 base.getTLength(),
                                 base.getDist(),
                                 base.getPathCost(),
                                 base.getCost(),
                                 buf);
      }
      return rand_grid();
    };

    for (int op = 0; op < 800; ++op) {
      const uint32_t action = rng() % 100;
      if (wf.empty() || action < 50) {
        const FlexWavefrontGrid item = pick_candidate();
        wf.push(item);
        ref.push(item);
        if (recent.size() < 256) {
          recent.push_back(item);
        } else {
          recent[rng() % recent.size()] = item;
        }
      } else if (action < 75) {
        expectWavefrontGridEq(wf.top(), ref.top());
        const FlexWavefrontGrid got = wf.popTop();
        const FlexWavefrontGrid exp = ref.top();
        ref.pop();
        expectWavefrontGridEq(got, exp);
      } else if (action < 95) {
        const FlexWavefrontGrid cand = pick_candidate();
        const bool wf_outranks = wf.outranksTop(cand);
        const bool ref_outranks = FieldwiseLess{}(ref.top(), cand);
        ASSERT_EQ(ref.top() < cand, ref_outranks)
            << "round=" << round << " op=" << op;
        ASSERT_EQ(wf_outranks, ref_outranks)
            << "round=" << round << " op=" << op;
        if (!wf_outranks) {
          const FlexWavefrontGrid got = wf.replaceTop(cand);
          const FlexWavefrontGrid exp = ref.top();
          ref.pop();
          ref.push(cand);
          expectWavefrontGridEq(got, exp);
        } else {
          wf.push(cand);
          ref.push(cand);
        }
      } else {
        expectWavefrontGridEq(wf.top(), ref.top());
        wf.pop();
        ref.pop();
      }
      ASSERT_EQ(wf.size(), ref.size());
      ASSERT_EQ(wf.empty(), ref.empty());
    }

    while (!ref.empty()) {
      expectWavefrontGridEq(wf.top(), ref.top());
      const FlexWavefrontGrid got = wf.popTop();
      const FlexWavefrontGrid exp = ref.top();
      ref.pop();
      expectWavefrontGridEq(got, exp);
    }
    EXPECT_TRUE(wf.empty());
  }
  wf.fit();
  EXPECT_TRUE(wf.empty());
}

TEST_F(Fixture, FlatMarkerHistoryStridedPlanarAndViaSet)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m2", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 4;

  // m1 (HORIZONTAL): Y tracks at 200..800, m2 (VERTICAL): X tracks at 200..800.
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 4, 200, 2));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 200, 4, 200, 4));

  const odb::Rect ext_box(0, 0, 1000, 1000);
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  worker.setRouteBox(ext_box);
  worker.setExtBox(ext_box);
  FlexGridGraph graph(tech, logger.get(), &worker, router_cfg.get());
  frLayerCoordTrackPatternMap x_map;
  frLayerCoordTrackPatternMap y_map;
  graph.init(design.get(), ext_box, ext_box, x_map, y_map, true, false);

  // Verify getIdxRangeX/Y against track coordinates 200, 400, 600, 800.
  EXPECT_EQ(graph.getIdxRangeX(350, 650), (std::pair<frMIdx, frMIdx>{1, 2}));
  EXPECT_EQ(graph.getIdxRangeY(200, 800), (std::pair<frMIdx, frMIdx>{0, 3}));
  const auto empty_x = graph.getIdxRangeX(0, 100);
  EXPECT_EQ(empty_x.first, 0);
  EXPECT_EQ(empty_x.second, 0);
  const auto high_x = graph.getIdxRangeX(900, 1000);
  EXPECT_GT(high_x.first, high_x.second);

  auto planar_cost = [&](frMIdx x, frMIdx y, frMIdx z) {
    return x > 0 ? graph.getMarkerCostAdj(x - 1, y, z, frDirEnum::E)
                 : graph.getMarkerCostAdj(x + 1, y, z, frDirEnum::W);
  };
  auto via_cost = [&](frMIdx x, frMIdx y, frMIdx z) {
    return graph.getMarkerCostAdj(x, y, z, frDirEnum::U);
  };

  // Strided planar marker cost across both H (z=0) and V (z=1) layers.
  std::vector<frMIdx> newly_marked;
  graph.addMarkerCostPlanarRangeX(-2, 10, 1, 0, newly_marked);
  EXPECT_EQ(newly_marked.size(), 4);
  for (frMIdx x = 0; x < 4; ++x) {
    EXPECT_EQ(planar_cost(x, 1, 0), 10);
  }
  EXPECT_EQ(planar_cost(0, 0, 0), 0);

  // Re-adding over already-marked nodes must not duplicate newly_marked entries
  // and must accumulate cost up to byte saturation.
  graph.addMarkerCostPlanarRangeX(1, 2, 1, 0, newly_marked);
  EXPECT_EQ(newly_marked.size(), 4);
  EXPECT_EQ(planar_cost(1, 1, 0), 20);
  EXPECT_EQ(planar_cost(2, 1, 0), 20);

  // Cross-direction striding on vertical layer z=1 (step != 1 for RangeX) and
  // horizontal layer z=0 (step != 1 for RangeY).
  graph.addMarkerCostPlanarRangeX(0, 2, 2, 1, newly_marked);
  EXPECT_EQ(newly_marked.size(), 7);
  for (frMIdx x = 0; x <= 2; ++x) {
    EXPECT_EQ(planar_cost(x, 2, 1), 10);
  }
  graph.addMarkerCostPlanarRangeY(3, 0, 2, 0, newly_marked);
  EXPECT_EQ(newly_marked.size(), 9);  // (3,1,0) already marked
  EXPECT_EQ(planar_cost(3, 0, 0), 10);
  EXPECT_EQ(planar_cost(3, 1, 0), 20);
  EXPECT_EQ(planar_cost(3, 2, 0), 10);
  graph.addMarkerCostPlanarRangeY(1, 1, 3, 1, newly_marked);
  EXPECT_EQ(newly_marked.size(), 11);  // (1,2,1) already marked
  EXPECT_EQ(planar_cost(1, 1, 1), 10);
  EXPECT_EQ(planar_cost(1, 2, 1), 20);
  EXPECT_EQ(planar_cost(1, 3, 1), 10);

  // Out-of-bounds calls must be no-ops.
  graph.addMarkerCostPlanarTrack(-1, 0, 0, newly_marked);
  graph.addMarkerCostPlanarRangeX(0, 1, 99, 0, newly_marked);
  graph.addMarkerCostPlanarRangeY(99, 0, 1, 0, newly_marked);
  EXPECT_EQ(newly_marked.size(), 11);

  // Decay planar costs to 0 and verify re-add records them again.
  for (int step = 0; step < 30 && !newly_marked.empty(); ++step) {
    for (size_t i = 0; i < newly_marked.size();) {
      if (graph.decayMarkerCostPlanarByIdx(newly_marked[i], 0.5f)) {
        newly_marked[i] = newly_marked.back();
        newly_marked.pop_back();
      } else {
        ++i;
      }
    }
  }
  EXPECT_TRUE(newly_marked.empty());
  EXPECT_EQ(planar_cost(1, 1, 0), 0);
  graph.addMarkerCostPlanarTrack(1, 1, 0, newly_marked);
  EXPECT_EQ(newly_marked.size(), 1);
  EXPECT_EQ(planar_cost(1, 1, 0), 10);

  // Via valid index lookup + add/decay by index with Node::inViaHistory dedup.
  frMIdx v_idx = -1;
  EXPECT_FALSE(graph.getValidIdx(-1, 0, 0, v_idx));
  EXPECT_FALSE(graph.getValidIdx(0, 0, 5, v_idx));
  ASSERT_TRUE(graph.getValidIdx(2, 2, 0, v_idx));
  std::vector<frMIdx> via_history;
  EXPECT_TRUE(graph.addMarkerCostViaByIdx(v_idx, via_history));
  EXPECT_EQ(via_history.size(), 1);
  EXPECT_EQ(via_history[0], v_idx);
  EXPECT_EQ(via_cost(2, 2, 0), 10);
  // Duplicate add while in via history must be a no-op.
  EXPECT_FALSE(graph.addMarkerCostViaByIdx(v_idx, via_history));
  EXPECT_EQ(via_history.size(), 1);
  EXPECT_EQ(via_cost(2, 2, 0), 10);
  // Partial decay keeps the node in via history.
  EXPECT_FALSE(graph.decayMarkerCostViaByIdx(v_idx, 0.5f));
  EXPECT_EQ(via_cost(2, 2, 0), 5);
  EXPECT_FALSE(graph.addMarkerCostViaByIdx(v_idx, via_history));
  EXPECT_EQ(via_cost(2, 2, 0), 5);
  // Decaying to 0 clears inViaHistory so subsequent adds record it again.
  EXPECT_TRUE(graph.decayMarkerCostViaByIdx(v_idx, 0.0f));
  EXPECT_EQ(via_cost(2, 2, 0), 0);
  via_history.clear();
  // Pre-existing via marker cost (e.g. from patch wires via addMarkerCost)
  // must not suppress recording the node in via history.
  graph.addMarkerCost(2, 2, 0, frDirEnum::U);
  EXPECT_EQ(via_cost(2, 2, 0), 10);
  EXPECT_TRUE(graph.addMarkerCostViaByIdx(v_idx, via_history));
  EXPECT_EQ(via_history.size(), 1);
  EXPECT_EQ(via_cost(2, 2, 0), 20);
  EXPECT_FALSE(graph.addMarkerCostViaByIdx(v_idx, via_history));
  EXPECT_TRUE(graph.decayMarkerCostViaByIdx(v_idx, 0.0f));
  EXPECT_EQ(via_cost(2, 2, 0), 0);
}

TEST_F(Fixture, PlanarRangeMatchesGetIdxForNoneDirection)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m2", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  addLayer(tech, "v2", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m3", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::NONE);
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 6;

  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 4, 200, 2));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 200, 4, 200, 4));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 4, 200, 6));

  const odb::Rect ext_box(0, 0, 1000, 1000);
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  worker.setRouteBox(ext_box);
  worker.setExtBox(ext_box);
  FlexGridGraph graph(tech, logger.get(), &worker, router_cfg.get());
  frLayerCoordTrackPatternMap x_map;
  frLayerCoordTrackPatternMap y_map;
  graph.init(design.get(), ext_box, ext_box, x_map, y_map, true, false);
  ASSERT_EQ(graph.getZDir(2), odb::dbTechLayerDir::NONE);

  auto planar_cost = [&](frMIdx x, frMIdx y, frMIdx z) {
    return x > 0 ? graph.getMarkerCostAdj(x - 1, y, z, frDirEnum::E)
                 : graph.getMarkerCostAdj(x + 1, y, z, frDirEnum::W);
  };

  // Top layer z=2 has direction NONE, so getIdx uses column-major layout.
  // Marking along Y at x=3 (the right edge) would step past nodes_ with the
  // wrong stride.
  std::vector<frMIdx> newly_marked;
  graph.addMarkerCostPlanarRangeY(3, 1, 3, 2, newly_marked);
  EXPECT_EQ(newly_marked.size(), 3);
  EXPECT_EQ(planar_cost(3, 0, 2), 0);
  EXPECT_EQ(planar_cost(3, 1, 2), 10);
  EXPECT_EQ(planar_cost(3, 2, 2), 10);
  EXPECT_EQ(planar_cost(3, 3, 2), 10);

  graph.addMarkerCostPlanarRangeX(0, 3, 1, 2, newly_marked);
  EXPECT_EQ(newly_marked.size(), 6);
  EXPECT_EQ(planar_cost(0, 1, 2), 10);
  EXPECT_EQ(planar_cost(1, 1, 2), 10);
  EXPECT_EQ(planar_cost(2, 1, 2), 10);
  EXPECT_EQ(planar_cost(3, 1, 2), 20);
}

TEST_F(Fixture, PlanarRangeAndViaLookupOnSparseLines)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m2", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  addLayer(tech, "v2", odb::dbTechLayerType::CUT);
  addLayer(tech,
           "m3",
           odb::dbTechLayerType::ROUTING,
           odb::dbTechLayerDir::HORIZONTAL);
  addLayer(tech, "v3", odb::dbTechLayerType::CUT);
  addLayer(
      tech, "m4", odb::dbTechLayerType::ROUTING, odb::dbTechLayerDir::VERTICAL);
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 8;

  tech->getLayer(2)->setUnidirectional(true);
  tech->getLayer(4)->setUnidirectional(true);

  // m1 stores only y=0,3 (coords 200,800) and m2 stores only x=0,3, while m3
  // and m4 populate all four x and y coordinates so lines 1 and 2 are unstored.
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 2, 600, 2));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 200, 2, 600, 4));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(false, 200, 4, 200, 6));
  design->getTopBlock()->addTrackPattern(
      std::make_unique<frTrackPattern>(true, 200, 4, 200, 8));

  const odb::Rect ext_box(0, 0, 1000, 1000);
  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  worker.setRouteBox(ext_box);
  worker.setExtBox(ext_box);
  FlexGridGraph graph(tech, logger.get(), &worker, router_cfg.get());
  frLayerCoordTrackPatternMap x_map;
  frLayerCoordTrackPatternMap y_map;
  graph.init(design.get(), ext_box, ext_box, x_map, y_map, true, false);

  auto planar_cost = [&](frMIdx x, frMIdx y, frMIdx z) {
    return x > 0 ? graph.getMarkerCostAdj(x - 1, y, z, frDirEnum::E)
                 : graph.getMarkerCostAdj(x + 1, y, z, frDirEnum::W);
  };

  // Cross-line RangeY on sparse horizontal layer m1 (z=0): only stored rows
  // y=0 and y=3 must be marked without corrupting m2.
  std::vector<frMIdx> newly_marked;
  graph.addMarkerCostPlanarRangeY(1, 0, 3, 0, newly_marked);
#ifndef DEBUG_DRT_UNDERFLOW
  EXPECT_EQ(newly_marked.size(), 2);
#endif
  EXPECT_EQ(planar_cost(1, 0, 0), 10);
  EXPECT_EQ(planar_cost(1, 3, 0), 10);
  EXPECT_EQ(planar_cost(0, 1, 1), 0);
  EXPECT_EQ(planar_cost(3, 1, 1), 0);

  // Cross-line RangeX on sparse vertical layer m2 (z=1): only stored cols
  // x=0 and x=3 must be marked without corrupting m3.
  graph.addMarkerCostPlanarRangeX(0, 3, 2, 1, newly_marked);
#ifndef DEBUG_DRT_UNDERFLOW
  EXPECT_EQ(newly_marked.size(), 4);
#endif
  EXPECT_EQ(planar_cost(0, 2, 1), 10);
  EXPECT_EQ(planar_cost(3, 2, 1), 10);
  EXPECT_EQ(planar_cost(2, 0, 2), 0);
  EXPECT_EQ(planar_cost(2, 1, 2), 0);

  // Along-line RangeX and point mark on an unstored row on m1 must be no-ops.
  graph.addMarkerCostPlanarRangeX(0, 3, 1, 0, newly_marked);
  graph.addMarkerCostPlanarTrack(1, 1, 0, newly_marked);
#ifndef DEBUG_DRT_UNDERFLOW
  EXPECT_EQ(newly_marked.size(), 4);
#endif

  // getValidIdx must reject unstored lines so distinct unstored vias do not
  // alias on the shared spare line.
  frMIdx v_idx = -1;
#ifndef DEBUG_DRT_UNDERFLOW
  EXPECT_FALSE(graph.getValidIdx(1, 1, 0, v_idx));
  EXPECT_FALSE(graph.getValidIdx(1, 2, 1, v_idx));
#endif
  EXPECT_TRUE(graph.getValidIdx(1, 0, 0, v_idx));
  EXPECT_TRUE(graph.getValidIdx(0, 2, 1, v_idx));
}

class GCPatchCostTest : public Fixture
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

    via1_ = makeViaDef("via1", 3, {-50, -50}, {50, 50});
    tech->getLayer(3)->setDefaultViaDef(via1_);
    via2_ = makeViaDef("via2", 5, {-50, -50}, {50, 50});
    tech->getLayer(5)->setDefaultViaDef(via2_);
    makeSimpleSpacingConstraint(2, 50);

    for (frLayerNum l = 0; l <= tech->getTopLayerNum(); ++l) {
      tech->getLayer(l)->getInterLayerCutSpacingConstraintRef(false).assign(
          tech->getTopLayerNum() + 1, nullptr);
      tech->getLayer(l)->getInterLayerCutSpacingConstraintRef(true).assign(
          tech->getTopLayerNum() + 1, nullptr);
    }
    frBoundary boundary;
    boundary.setPoints({{0, 0}, {2000, 0}, {2000, 2000}, {0, 2000}});
    design->getTopBlock()->setBoundaries({boundary});

    for (const frLayerNum lnum : {2, 4, 6}) {
      design->getTopBlock()->addTrackPattern(
          std::make_unique<frTrackPattern>(true, 0, 11, 200, lnum));
      design->getTopBlock()->addTrackPattern(
          std::make_unique<frTrackPattern>(false, 0, 11, 200, lnum));
    }
    router_cfg->BOTTOM_ROUTING_LAYER = 2;
    router_cfg->TOP_ROUTING_LAYER = 6;
  }

  void initWorker(FlexDRWorker& worker) { worker.init(design.get()); }
  void writeGCPatches(FlexDRWorker& worker,
                      drNet* target_net = nullptr,
                      const std::vector<FlexMazeIdx>& valid_indices = {})
  {
    worker.writeGCPatchesToDRWorker(target_net, valid_indices);
  }
  static FlexMazeIdx findMazeIdx(const FlexGridGraph& graph,
                                 const odb::Point& pt,
                                 const frLayerNum layer_num)
  {
    const frMIdx z = graph.getMazeZIdx(layer_num);
    return {graph.getMazeXIdx(pt.x()), graph.getMazeYIdx(pt.y()), z};
  }
  static int countPatchWires(const drNet* net)
  {
    int count = 0;
    for (const auto& fig : net->getRouteConnFigs()) {
      if (fig->typeId() == drcPatchWire) {
        ++count;
      }
    }
    return count;
  }
  void addPathCost(FlexDRWorker& worker, drConnFig* fig)
  {
    worker.addPathCost(fig);
  }
  void subPathCost(FlexDRWorker& worker, drConnFig* fig)
  {
    worker.subPathCost(fig, false, true);
  }
  drc::FlexGCWorker* getGCWorker(FlexDRWorker& worker)
  {
    return worker.getGCWorker();
  }
  const std::vector<std::unique_ptr<drNet>>& getNets(const FlexDRWorker& worker)
  {
    return worker.getNets();
  }
  void routeQueueMain(FlexDRWorker& worker, drNet* net)
  {
    std::queue<FlexDRWorker::RouteQueueEntry> queue;
    queue.emplace(net, net->getNumReroutes(), true, nullptr);
    worker.route_queue_main(queue);
  }

  frViaDef* via1_{nullptr};
  frViaDef* via2_{nullptr};
};

TEST_F(GCPatchCostTest, WriteGCPatchesAddsAndRipupRemovesShapeCostSymmetrically)
{
  // Give m1 a min-area constraint so FlexGC surgically adds a patch extending
  // net1's 100x100 via enclosure (area 10,000 < 50,000) across adjacent tracks.
  auto* tech = design->getTech();
  auto min_area = std::make_unique<frAreaConstraint>(50000);
  tech->getLayer(2)->setAreaConstraint(min_area.get());
  tech->addUConstraint(std::move(min_area));

  frNet* n1 = makeNet("n1");
  makeVia(via1_, n1, {400, 400});
  frNet* n2 = makeNet("n2");
  makeVia(via1_, n2, {1600, 1600});
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 2000, 2000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  drNet* dn1 = nullptr;
  drNet* dn2 = nullptr;
  for (const auto& u_net : getNets(worker)) {
    if (u_net->getFrNet() == n1) {
      dn1 = u_net.get();
    } else if (u_net->getFrNet() == n2) {
      dn2 = u_net.get();
    }
  }
  ASSERT_NE(dn1, nullptr);
  ASSERT_NE(dn2, nullptr);

  drc::FlexGCWorker* gc = getGCWorker(worker);
  gc->setTargetNet(dn1);
  gc->setEnableSurgicalFix(true);
  gc->main();
  ASSERT_FALSE(gc->getPWires().empty());
  const odb::Rect patch_bbox = gc->getPWires().front()->getBBox();

  // Sample a grid node inside the surgical patch that was NOT covered by n1's
  // original via enclosure.
  FlexMazeIdx probe_idx;
  bool found_probe = false;
  const FlexGridGraph& graph = worker.getGridGraph();
  frMIdx x_dim = 0;
  frMIdx y_dim = 0;
  frMIdx z_dim = 0;
  graph.getDim(x_dim, y_dim, z_dim);
  const frMIdx z0 = graph.getMazeZIdx(2);
  auto planar_cost = [&](const FlexMazeIdx& idx) {
    return idx.x() > 0
               ? graph.getRouteShapeCostAdj(
                     idx.x() - 1, idx.y(), idx.z(), frDirEnum::E, false)
               : graph.getRouteShapeCostAdj(
                     idx.x() + 1, idx.y(), idx.z(), frDirEnum::W, false);
  };
  for (frMIdx x = 0; x < x_dim && !found_probe; ++x) {
    for (frMIdx y = 0; y < y_dim && !found_probe; ++y) {
      odb::Point pt;
      graph.getPoint(pt, x, y);
      if (patch_bbox.intersects(pt) && planar_cost({x, y, z0}) == 0) {
        probe_idx = {x, y, z0};
        found_probe = true;
      }
    }
  }
  ASSERT_TRUE(found_probe);

  writeGCPatches(worker);
  gc->clearPWires();
  EXPECT_EQ(planar_cost(probe_idx), 1);

  // Add an overlapping n2 shape at probe_idx, then rip up n1: n1's subPathCost
  // must remove only n1's patch cost without wiping out n2's cost.
  odb::Point probe_pt;
  graph.getPoint(probe_pt, probe_idx.x(), probe_idx.y());
  auto n2_patch = std::make_unique<drPatchWire>();
  n2_patch->setLayerNum(2);
  n2_patch->setOrigin(probe_pt);
  n2_patch->setOffsetBox({-50, -50, 50, 50});
  n2_patch->addToNet(dn2);
  addPathCost(worker, n2_patch.get());
  ASSERT_EQ(planar_cost(probe_idx), 2);

  for (const auto& fig : dn1->getRouteConnFigs()) {
    subPathCost(worker, fig.get());
  }
  EXPECT_EQ(planar_cost(probe_idx), 1);

  subPathCost(worker, n2_patch.get());
  EXPECT_EQ(planar_cost(probe_idx), 0);
}

TEST_F(GCPatchCostTest, PatchWireOutsideGridLayersIsIgnoredInModPathCost)
{
  router_cfg->TOP_ROUTING_LAYER = 4;  // m2 (m3 layer 6 is outside grid)
  frNet* n1 = makeNet("n1");
  makeVia(via1_, n1, {400, 400});
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 2000, 2000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  ASSERT_EQ(getNets(worker).size(), 1);
  drNet* dn1 = getNets(worker).front().get();

  auto pwire = std::make_unique<drPatchWire>();
  pwire->setLayerNum(6);  // m3 > TOP_ROUTING_LAYER
  pwire->setOrigin({400, 400});
  pwire->setOffsetBox({-50, -50, 50, 50});
  pwire->addToNet(dn1);

  addPathCost(worker, pwire.get());
  subPathCost(worker, pwire.get());
}

TEST_F(GCPatchCostTest, WriteGCPatchesKeepsSiblingSubnetAnchoredLocally)
{
  auto* tech = design->getTech();
  auto min_area = std::make_unique<frAreaConstraint>(50000);
  tech->getLayer(2)->setAreaConstraint(min_area.get());
  tech->addUConstraint(std::move(min_area));

  // Two disconnected vias on the same frNet split into two drNet subnets.
  frNet* n1 = makeNet("n1");
  makeVia(via1_, n1, {400, 400});
  makeVia(via1_, n1, {1600, 400});
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 2000, 2000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setDRIter(1);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  ASSERT_EQ(getNets(worker).size(), 2);
  drNet* dn_left = nullptr;
  drNet* dn_right = nullptr;
  for (const auto& u_net : getNets(worker)) {
    for (const auto& fig : u_net->getRouteConnFigs()) {
      if (fig->getBBox().xMin() < 1000) {
        dn_left = u_net.get();
      } else {
        dn_right = u_net.get();
      }
    }
  }
  ASSERT_NE(dn_left, nullptr);
  ASSERT_NE(dn_right, nullptr);
  ASSERT_NE(dn_left, dn_right);

  drc::FlexGCWorker* gc = getGCWorker(worker);
  gc->setTargetNet(dn_left);
  gc->setEnableSurgicalFix(true);
  gc->main();
  ASSERT_EQ(gc->getPWires().size(), 2);

  const FlexMazeIdx left_idx
      = findMazeIdx(worker.getGridGraph(), {400, 400}, 2);
  writeGCPatches(worker, dn_left, {left_idx});
  gc->clearPWires();

  // Each subnet keeps its own patch anchored locally instead of snapping
  // dn_right's patch onto dn_left's path point at (400, 400).
  EXPECT_EQ(countPatchWires(dn_left), 1);
  EXPECT_EQ(countPatchWires(dn_right), 1);
  for (const auto& fig : dn_right->getRouteConnFigs()) {
    if (fig->typeId() == drcPatchWire) {
      const auto* pw = static_cast<const drPatchWire*>(fig.get());
      EXPECT_EQ(pw->getOrigin(), odb::Point(1600, 400));
      EXPECT_GT(pw->getBBox().xMin(), 1000);
    }
  }

  gc->setEnableSurgicalFix(false);
  gc->main();
  EXPECT_TRUE(gc->getMarkers().empty());
}

TEST_F(GCPatchCostTest, WriteGCPatchesSkipsDisconnectedExternalPatch)
{
  auto* tech = design->getTech();
  auto min_area = std::make_unique<frAreaConstraint>(50000);
  tech->getLayer(2)->setAreaConstraint(min_area.get());
  tech->addUConstraint(std::move(min_area));

  // Pure external via just outside routeBox (x=180 < 200) whose 100x100 metal
  // enclosure (130..230) crosses into routeBox. Pure ext objects attach to the
  // first subnet (dn1), alongside the distant routed via at (1600, 400).
  frNet* n1 = makeNet("n1");
  makeVia(via1_, n1, {180, 400});
  makeVia(via1_, n1, {1600, 400});
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  worker.setRouteBox({200, 0, 2000, 2000});
  worker.setExtBox({0, 0, 2000, 2000});
  worker.setDrcBox({0, 0, 2000, 2000});
  worker.setDRIter(1);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  ASSERT_EQ(getNets(worker).size(), 1);
  drNet* dn1 = getNets(worker).front().get();

  drc::FlexGCWorker* gc = getGCWorker(worker);
  gc->setTargetNet(dn1);
  gc->setEnableSurgicalFix(true);
  gc->main();
  ASSERT_EQ(gc->getPWires().size(), 2);

  const FlexMazeIdx right_idx
      = findMazeIdx(worker.getGridGraph(), {1600, 400}, 2);
  writeGCPatches(worker, dn1, {right_idx});
  gc->clearPWires();

  // Only the patch touching the routed (1600, 400) polygon is kept; the patch
  // on the disconnected external via at (180, 400) must not be anchored 1420
  // DBU away onto (1600, 400).
  EXPECT_EQ(countPatchWires(dn1), 1);
  for (const auto& fig : dn1->getRouteConnFigs()) {
    if (fig->typeId() == drcPatchWire) {
      const auto* pw = static_cast<const drPatchWire*>(fig.get());
      EXPECT_EQ(pw->getOrigin(), odb::Point(1600, 400));
      EXPECT_GT(pw->getBBox().xMin(), 1000);
    }
  }

  gc->setEnableSurgicalFix(false);
  gc->main();
  EXPECT_EQ(gc->getMarkers().size(), 1);
  EXPECT_LT(gc->getMarkers().front()->getBBox().xMax(), 400);
}

TEST_F(GCPatchCostTest, WriteGCPatchesKeepsMiddleLayerViaStackPatch)
{
  auto* tech = design->getTech();
  auto min_area = std::make_unique<frAreaConstraint>(50000);
  tech->getLayer(4)->setAreaConstraint(min_area.get());
  tech->addUConstraint(std::move(min_area));

  // Stacked via m1-m2-m3 at (400, 400): path points exist only on m1 and m3,
  // so the m2 min-area patch falls back to nearestViaOrigin in the same
  // polygon.
  frNet* n1 = makeNet("n1");
  makeVia(via1_, n1, {400, 400});
  makeVia(via2_, n1, {400, 400});
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  const odb::Rect box(0, 0, 2000, 2000);
  worker.setRouteBox(box);
  worker.setExtBox(box);
  worker.setDrcBox(box);
  worker.setDRIter(1);
  worker.setRipupMode(RipUpMode::DRC);
  initWorker(worker);

  ASSERT_EQ(getNets(worker).size(), 1);
  drNet* dn1 = getNets(worker).front().get();

  drc::FlexGCWorker* gc = getGCWorker(worker);
  gc->setTargetNet(dn1);
  gc->setEnableSurgicalFix(true);
  gc->main();
  ASSERT_EQ(gc->getPWires().size(), 1);

  const FlexMazeIdx m1_idx = findMazeIdx(worker.getGridGraph(), {400, 400}, 2);
  const FlexMazeIdx m3_idx = findMazeIdx(worker.getGridGraph(), {400, 400}, 6);
  writeGCPatches(worker, dn1, {m1_idx, m3_idx});
  gc->clearPWires();

  EXPECT_EQ(countPatchWires(dn1), 1);
  for (const auto& fig : dn1->getRouteConnFigs()) {
    if (fig->typeId() == drcPatchWire) {
      const auto* pw = static_cast<const drPatchWire*>(fig.get());
      EXPECT_EQ(pw->getLayerNum(), 4);
      EXPECT_EQ(pw->getOrigin(), odb::Point(400, 400));
    }
  }
}

TEST_F(GCPatchCostTest, RouteQueueMainSkipsPatchWithoutLeakingEolCost)
{
  auto* tech = design->getTech();
  auto min_area = std::make_unique<frAreaConstraint>(50000);
  tech->getLayer(2)->setAreaConstraint(min_area.get());
  tech->addUConstraint(std::move(min_area));
  FlexRP rp(design.get(), logger.get(), router_cfg.get());
  rp.main();
  tech->getLayer(2)->setDrEolSpacingConstraint(200, 200, 50);

  // Pure external via grazing x=200 triggers a min-area patch that gets
  // skipped, while a 2-pin routed subnet on the far right (area 60,000 >=
  // 50,000) routes with non-empty `paths`.
  frNet* n1 = makeNet("n1");
  makeVia(via1_, n1, {180, 400});
  makePathseg(n1, 2, {1400, 1600}, {1400, 2000});
  makePathseg(n1, 2, {1600, 1600}, {1600, 2000});
  makePathseg(n1, 2, {1400, 1600}, {1600, 1600});
  initRegionQuery();

  FlexDRViaData via_data;
  FlexDRWorker worker(&via_data, design.get(), logger.get(), router_cfg.get());
  worker.setRouteBox({200, 0, 2000, 1800});
  worker.setExtBox({0, 0, 2000, 2000});
  worker.setDrcBox({0, 0, 2000, 2000});
  worker.setDRIter(1);
  worker.setRipupMode(RipUpMode::ALL);
  worker.setMazeEndIter(1);
  initWorker(worker);

  ASSERT_EQ(getNets(worker).size(), 1);
  drNet* dn1 = getNets(worker).front().get();

  const FlexGridGraph& graph = worker.getGridGraph();
  frMIdx x_dim = 0;
  frMIdx y_dim = 0;
  frMIdx z_dim = 0;
  graph.getDim(x_dim, y_dim, z_dim);
  const frMIdx z0 = graph.getMazeZIdx(2);
  auto sample_left_costs = [&] {
    std::vector<std::tuple<frMIdx, frMIdx, frUInt4, frUInt4>> out;
    for (frMIdx x = 0; x + 1 < x_dim; ++x) {
      odb::Point pt;
      graph.getPoint(pt, x, 0);
      if (pt.x() > 1000) {
        continue;
      }
      for (frMIdx y = 0; y + 1 < y_dim; ++y) {
        out.emplace_back(
            x,
            y,
            graph.getRouteShapeCostAdj(x, y, z0, frDirEnum::E, false),
            graph.getRouteShapeCostAdj(x, y, z0, frDirEnum::N, false));
      }
    }
    return out;
  };

  const auto before = sample_left_costs();
  ASSERT_FALSE(before.empty());
  bool has_nonzero = false;
  for (const auto& [x, y, ce, cn] : before) {
    if (ce > 0 || cn > 0) {
      has_nonzero = true;
      break;
    }
  }
  ASSERT_TRUE(has_nonzero);

  routeQueueMain(worker, dn1);
  EXPECT_EQ(countPatchWires(dn1), 0);
  EXPECT_EQ(sample_left_costs(), before);
}

}  // namespace drt
