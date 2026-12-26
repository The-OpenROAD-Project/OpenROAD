// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "db/obj/frBlock.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frBoundary.h"
#include "db/obj/frGCellPattern.h"
#include "db/obj/frGuide.h"
#include "db/obj/frNet.h"
#include "db/obj/frShape.h"
#include "db/obj/frTrackPattern.h"
#include "db/taObj/taPin.h"
#include "db/taObj/taShape.h"
#include "db/tech/frConstraint.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "frRegionQuery.h"
#include "gtest/gtest.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "pa/FlexPA.h"
#include "ta/FlexTA.h"

using odb::dbTechLayerDir;
using odb::dbTechLayerType;

namespace drt {
namespace {

// Fixture for FlexTAWorker tests. Adds TA-specific scaffolding (die area,
// gcell patterns, track patterns, guides) on top of the shared Fixture.
struct TAFixture : public Fixture
{
  void setDieArea(frCoord xl, frCoord yl, frCoord xh, frCoord yh)
  {
    frBoundary boundary;
    std::vector<odb::Point> pts = {{xl, yl}, {xh, yl}, {xh, yh}, {xl, yh}};
    boundary.setPoints(pts);
    std::vector<frBoundary> boundaries{boundary};
    design->getTopBlock()->setBoundaries(boundaries);
  }

  void createGCellPattern(frUInt4 gcell_width, frUInt4 gcell_height)
  {
    const odb::Rect die = design->getTopBlock()->getDieBox();
    if (die.dx() % gcell_width != 0) {
      logger->error(DRT, 185, "die width is not divisible by gcell width");
    }
    if (die.dy() % gcell_height != 0) {
      logger->error(DRT, 188, "die height is not divisible by gcell height");
    }
    design->getTopBlock()->setGCellPatterns({
        frGCellPattern(/*horizontal=*/true,
                       die.xMin(),
                       gcell_width,
                       die.dx() / gcell_width),
        frGCellPattern(/*horizontal=*/false,
                       die.yMin(),
                       gcell_height,
                       die.dy() / gcell_height),
    });
  }
  // is_horizontal_pattern follows the frTrackPattern convention: a pattern
  // marked horizontal=true generates vertical tracks (varying x) and
  // horizontal=false generates horizontal tracks (varying y).
  void addTrackPattern(frLayerNum layer_num,
                       bool is_horizontal_pattern,
                       frCoord start_coord,
                       frUInt4 num_tracks,
                       frUInt4 spacing)
  {
    design->getTopBlock()->addTrackPattern(std::make_unique<frTrackPattern>(
        is_horizontal_pattern, start_coord, num_tracks, spacing, layer_num));
  }

  frGuide* makeGuide(frNet* net,
                     frLayerNum layer_num,
                     const odb::Point& begin,
                     const odb::Point& end)
  {
    auto guide = std::make_unique<frGuide>(begin, layer_num, end);
    auto* ptr = guide.get();
    net->addGuide(std::move(guide));
    return ptr;
  }

  void initTAQueries()
  {
    initRegionQuery();
    design->getRegionQuery()->initGuide();
  }

  void runHorizontalInitTA()
  {
    FlexTAWorker worker(design.get(),
                        logger.get(),
                        router_cfg.get(),
                        /*save_updates=*/false);
    worker.setRouteBox(design->getTopBlock()->getDieBox());
    worker.setExtBox(design->getTopBlock()->getDieBox());
    worker.setDir(odb::dbTechLayerDir::HORIZONTAL);
    worker.setTAIter(0);
    worker.main_mt();
    worker.end();
    EXPECT_EQ(worker.getNumAssigned(), 2);
  }
};

// A single guide on a horizontal routing layer should be assigned to one of
// the available horizontal tracks during initial track assignment.
TEST_F(TAFixture, single_horizontal_iroute_assigned)
{
  // m1 (layer 2) is set up by the Fixture as HORIZONTAL. Horizontal tracks
  // run along x, varying in y -> use is_horizontal_pattern=false.
  setDieArea(0, 0, 2000, 2000);
  createGCellPattern(1000, 1000);
  addTrackPattern(/*layer_num=*/2,
                  /*is_horizontal_pattern=*/false,
                  /*start_coord=*/100,
                  /*num_tracks=*/10,
                  /*spacing=*/200);

  frNet* n1 = makeNet("n1");
  frGuide* guide = makeGuide(n1, /*layer_num=*/2, {500, 500}, {1500, 500});

  initTAQueries();

  FlexTAWorker worker(
      design.get(), logger.get(), router_cfg.get(), /*save_updates=*/false);
  worker.setRouteBox(design->getTopBlock()->getDieBox());
  worker.setExtBox(design->getTopBlock()->getDieBox());
  worker.setDir(odb::dbTechLayerDir::HORIZONTAL);
  worker.setTAIter(0);

  EXPECT_TRUE(worker.isInitTA());
  EXPECT_EQ(worker.getNumAssigned(), 0);

  worker.main_mt();
  worker.end();

  EXPECT_EQ(worker.getNumAssigned(), 1);

  // Tracks built by initTracks() from the pattern above: y = 100, 300, ...
  // 1900.
  const std::vector<frCoord> expected_tracks
      = {100, 300, 500, 700, 900, 1100, 1300, 1500, 1700, 1900};
  EXPECT_EQ(worker.getTrackLocs(2), expected_tracks);

  // After end(), the guide carries the assigned frPathSeg. Its y-coord must
  // match one of the available tracks.
  ASSERT_EQ(guide->getRoutes().size(), 1);
  const auto* path_seg
      = static_cast<frPathSeg*>(guide->getRoutes().front().get());
  ASSERT_EQ(path_seg->typeId(), frcPathSeg);
  const auto [bp, ep] = path_seg->getPoints();
  EXPECT_EQ(bp.y(), ep.y());
  // assignIroute_bestTrack picks the midpoint track (idx 2, y=500) from the
  // five tracks in gcell (0,0,1000,1000).
  EXPECT_EQ(bp.y(), expected_tracks[2]);
}

TEST_F(TAFixture, two_parallel_no_coupling)
{
  setDieArea(0, 0, 21000, 2000);
  createGCellPattern(1000, 1000);
  addTrackPattern(/*layer_num=*/2,
                  /*is_horizontal_pattern=*/false,
                  /*start_coord=*/100,
                  /*num_tracks=*/19,
                  /*spacing=*/100);
  makeSimpleSpacingConstraint(2, 100);

  frGuide* g1
      = makeGuide(makeNet("n1"), /*layer_num=*/2, {500, 500}, {5500, 500});
  frGuide* g2
      = makeGuide(makeNet("n2"), /*layer_num=*/2, {500, 500}, {5500, 500});
  initTAQueries();

  runHorizontalInitTA();
  const auto* path_seg1
      = static_cast<frPathSeg*>(g1->getRoutes().front().get());
  const auto* path_seg2
      = static_cast<frPathSeg*>(g2->getRoutes().front().get());
  EXPECT_EQ(path_seg1->getPoints().first.y(), 500);
  EXPECT_EQ(path_seg2->getPoints().first.y(), 700);
}

TEST_F(TAFixture, pa_off_track_pin_nearby_grid)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 500, 3, 200);
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-50, -50}, {50, 50}));
  frLef58RightWayOnGridOnlyConstraint rwo;
  tech->getLayer(4)->setLef58RightWayOnGridOnlyConstraint(&rwo);
  router_cfg->VIA_ACCESS_LAYERNUM = 2;
  auto [blk, db_m] = makeMacro("C", 0, 0, 1000, 1000);
  makeMacroPin(blk, "a", 150, 450, 250, 550, 2);
  makeInst("i1", blk, db_m)->getInstTerms()[0]->addToNet(makeNet("n1"));
  initRegionQuery();
  FlexPA pa(design.get(), logger.get(), nullptr, router_cfg.get());
  EXPECT_NO_THROW(pa.main());
}

TEST_F(TAFixture, pa_via_probe_ignores_rect_min_step)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  tech->getLayer(4)->getDbLayer()->setWrongWayWidth(100);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 500, 3, 200);
  // Via enclosure matches m2 routing width (100), so via + 3*width probe forms
  // a 100x400 4-edge rectangle shorter than minAdjacentLength (500).
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-50, -50}, {50, 50}));
  auto* min_step = makeMinStep58Constraint(4);
  min_step->setMinStepLength(150);
  min_step->setMinAdjacentLength(500);
  router_cfg->VIA_ACCESS_LAYERNUM = 2;
  auto [blk, db_m] = makeMacro("C", 0, 0, 1000, 1000);
  auto* term = makeMacroPin(blk, "a", 450, 450, 550, 550, 2);
  makeInst("i1", blk, db_m)->getInstTerms()[0]->addToNet(makeNet("n1"));
  initRegionQuery();
  FlexPA pa(design.get(), logger.get(), nullptr, router_cfg.get());
  EXPECT_NO_THROW(pa.main());
  const auto* pin_access
      = static_cast<frMTerm*>(term)->getPins()[0]->getPinAccess(0);
  ASSERT_GT(pin_access->getNumAccessPoints(), 0);
  EXPECT_TRUE(pin_access->getAccessPoint(0)->hasAccess(frDirEnum::U));
}

TEST_F(TAFixture, pa_via_probe_enforces_stepped_min_step)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  tech->getLayer(4)->getDbLayer()->setWrongWayWidth(100);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 500, 3, 200);
  // Via enclosure is wider than m2 routing width in both X and Y (140 vs 100),
  // forming a true stepped polygon (> 4 vertices) where the via meets any
  // probe direction; PA must still enforce LEF58_MINSTEP and reject it.
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-70, -70}, {70, 70}));
  auto* min_step = makeMinStep58Constraint(4);
  min_step->setMinStepLength(150);
  min_step->setMinAdjacentLength(500);
  router_cfg->VIA_ACCESS_LAYERNUM = 2;
  auto [blk, db_m] = makeMacro("C", 0, 0, 1000, 1000);
  makeMacroPin(blk, "a", 430, 430, 570, 570, 2);
  makeInst("i1", blk, db_m)->getInstTerms()[0]->addToNet(makeNet("n1"));
  initRegionQuery();
  FlexPA pa(design.get(), logger.get(), nullptr, router_cfg.get());
  EXPECT_THROW(pa.main(), std::runtime_error);
}

TEST_F(TAFixture, pa_pattern_ignores_rect_min_step)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 500, 3, 200);
  // genPatternsGC drops bare 100x100 via pads without probe wires, which are
  // 4-edge rectangles shorter than minAdjacentLength (200).
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-50, -50}, {50, 50}));
  auto* min_step = makeMinStep58Constraint(4);
  min_step->setMinStepLength(150);
  min_step->setMinAdjacentLength(200);
  router_cfg->VIA_ACCESS_LAYERNUM = 2;
  auto [blk, db_m] = makeMacro("C", 0, 0, 1000, 1000);
  makeMacroPin(blk, "a", 450, 450, 550, 550, 2);
  makeMacroPin(blk, "b", 650, 450, 750, 550, 2);
  frInst* inst = makeInst("i1", blk, db_m);
  inst->getInstTerms()[0]->addToNet(makeNet("n1"));
  inst->getInstTerms()[1]->addToNet(makeNet("n2"));
  initRegionQuery();
  FlexPA pa(design.get(), logger.get(), nullptr, router_cfg.get());
  EXPECT_NO_THROW(pa.main());
}

TEST_F(TAFixture, pa_nearby_grid_skips_half_track)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 100, 2, 800);
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-50, -50}, {50, 50}));
  frLef58RightWayOnGridOnlyConstraint rwo;
  tech->getLayer(4)->setLef58RightWayOnGridOnlyConstraint(&rwo);
  auto [blk, db_m] = makeMacro("C", 0, 0, 1200, 1000);
  auto* term = makeMacroPin(blk, "a", 620, 450, 720, 550, 2);
  makeInst("i1", blk, db_m)->getInstTerms()[0]->addToNet(makeNet("n1"));
  initRegionQuery();
  FlexPA(design.get(), logger.get(), nullptr, router_cfg.get()).main();
  const auto* pa = static_cast<frMTerm*>(term)->getPins()[0]->getPinAccess(0);
  EXPECT_EQ(pa->getAccessPoint(0)->getPoint().x(), 900);
}

TEST_F(TAFixture, pa_pattern_planar_fallback_for_conflicting_vias)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 500, 3, 200);
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-50, -50}, {50, 50}));
  frLef58RightWayOnGridOnlyConstraint rwo;
  tech->getLayer(4)->setLef58RightWayOnGridOnlyConstraint(&rwo);
  // Two adjacent pins whose up-vias violate v1 cut spacing (gap 100 < 150),
  // but each pin has valid planar access on m1 (W on "a", E on "b").
  makeLef58CutSpacingConstraint_parallelOverlap(3, 150);
  router_cfg->VIA_ACCESS_LAYERNUM = 0;
  auto [blk, db_m] = makeMacro("C", 0, 0, 1200, 1000);
  makeMacroPin(blk, "a", 450, 450, 550, 550, 2);
  makeMacroPin(blk, "b", 650, 450, 750, 550, 2);
  frInst* inst = makeInst("i1", blk, db_m);
  inst->getInstTerms()[0]->addToNet(makeNet("n1"));
  inst->getInstTerms()[1]->addToNet(makeNet("n2"));
  initRegionQuery();
  FlexPA pa(design.get(), logger.get(), nullptr, router_cfg.get());
  EXPECT_NO_THROW(pa.main());
}

TEST_F(TAFixture, pa_pattern_errors_when_conflicting_vias_have_no_planar_access)
{
  auto* tech = design->getTech();
  addLayer(tech, "v1", dbTechLayerType::CUT);
  addLayer(tech, "m2", dbTechLayerType::ROUTING, dbTechLayerDir::VERTICAL);
  addTrackPattern(2, false, 500, 3, 200);
  addTrackPattern(4, true, 500, 3, 200);
  tech->getLayer(3)->addViaDef(makeViaDef("V1", 3, {-50, -50}, {50, 50}));
  frLef58RightWayOnGridOnlyConstraint rwo;
  tech->getLayer(4)->setLef58RightWayOnGridOnlyConstraint(&rwo);
  // Same conflicting up-vias, but planar access is disallowed on m1
  // (VIA_ACCESS_LAYERNUM = 2), so PA must still raise DRT-0085.
  makeLef58CutSpacingConstraint_parallelOverlap(3, 150);
  router_cfg->VIA_ACCESS_LAYERNUM = 2;
  auto [blk, db_m] = makeMacro("C", 0, 0, 1200, 1000);
  makeMacroPin(blk, "a", 450, 450, 550, 550, 2);
  makeMacroPin(blk, "b", 650, 450, 750, 550, 2);
  frInst* inst = makeInst("i1", blk, db_m);
  inst->getInstTerms()[0]->addToNet(makeNet("n1"));
  inst->getInstTerms()[1]->addToNet(makeNet("n2"));
  initRegionQuery();
  FlexPA pa(design.get(), logger.get(), nullptr, router_cfg.get());
  EXPECT_THROW(pa.main(), std::runtime_error);
}

// The track index must match a full 2D scan as an exact multiset, even
// when queries span multiple tracks or hit overflow entries.
TEST_F(TAFixture, worker_region_query_matches_exact_2d_intersections)
{
  setDieArea(0, 0, 100000, 4000);
  createGCellPattern(1000, 1000);
  // Layer 2 (m1, HORIZONTAL): non-uniform tracks (two interleaved patterns).
  addTrackPattern(2, false, 100, 18, 200);
  addTrackPattern(2, false, 250, 10, 300);
  initTAQueries();

  FlexTAWorker worker(
      design.get(), logger.get(), router_cfg.get(), /*save_updates=*/false);
  worker.setRouteBox({0, 0, 100000, 4000});
  worker.setExtBox({-500, -500, 100500, 4500});
  worker.setDir(odb::dbTechLayerDir::HORIZONTAL);
  worker.setTAIter(0);
  // main_mt() runs initTracks() + rq_.init() even with zero guides.
  worker.main_mt();

  const auto& tracks = worker.getTrackLocs(2);
  ASSERT_GT(tracks.size(), 15u);

  auto& rq = worker.getWorkerRegionQuery();
  struct RefCost
  {
    odb::Rect box;
    frBlockObject* obj;
    frConstraint* con;
  };
  std::vector<RefCost> ref_costs;
  std::vector<RefCost> ref_via_costs;
  std::vector<frNet*> dummy_nets;
  dummy_nets.reserve(6);
  for (int i = 0; i < 6; ++i) {
    dummy_nets.push_back(makeNet(("ref_n" + std::to_string(i)).c_str()));
  }

  std::mt19937 rng(42);  // NOLINT(bugprone-random-generator-seed)
  std::uniform_int_distribution<int> x_dist(-2000, 102000);
  std::uniform_int_distribution<int> len_dist(0, 45000);
  std::uniform_int_distribution<size_t> t_dist(0, tracks.size() - 1);
  std::uniform_int_distribution<int> net_dist(0, 5);
  std::uniform_int_distribution<int> mode_dist(0, 9);

  // Force duplicates and spans > 8 bins alongside off-track coordinates and
  // non-degenerate 2D rectangles (y1 != y2) so the loop covers edge cases.
  const std::vector<frCoord> off_tracks = {-250, 4150, 4350};
  for (int op = 0; op < 600; ++op) {
    const int m = mode_dist(rng);
    if (m < 7 || ref_costs.empty()) {
      frCoord y
          = (m == 0) ? off_tracks[op % off_tracks.size()] : tracks[t_dist(rng)];
      frCoord x1 = x_dist(rng);
      // Force some long-span entries covering many bins.
      frCoord x2 = x1 + ((m == 1) ? 75000 : (len_dist(rng) % 9000));
      frCoord y2 = (m == 4) ? y + 250 : y;
      odb::Rect box(x1, y, x2, y2);
      frBlockObject* obj = (m == 2) ? nullptr : dummy_nets[net_dist(rng)];
      rq.addCost(box, 2, obj, nullptr);
      ref_costs.push_back({.box = box, .obj = obj, .con = nullptr});
      if (m == 3) {
        // Exact duplicate insertion, removing once must leave one copy.
        rq.addCost(box, 2, obj, nullptr);
        ref_costs.push_back({.box = box, .obj = obj, .con = nullptr});
      }
      if (m % 2 == 0) {
        rq.addViaCost(box, 2, obj, nullptr);
        ref_via_costs.push_back({.box = box, .obj = obj, .con = nullptr});
      }
    } else {
      const size_t idx = rng() % ref_costs.size();
      const RefCost rc = ref_costs[idx];
      rq.removeCost(rc.box, 2, rc.obj, rc.con);
      ref_costs.erase(ref_costs.begin() + static_cast<ptrdiff_t>(idx));
      if (!ref_via_costs.empty()) {
        const size_t vidx = rng() % ref_via_costs.size();
        const RefCost vc = ref_via_costs[vidx];
        rq.removeViaCost(vc.box, 2, vc.obj, vc.con);
        ref_via_costs.erase(ref_via_costs.begin()
                            + static_cast<ptrdiff_t>(vidx));
      }
    }
  }

  using Key = std::tuple<frCoord, frCoord, frCoord, frCoord, uintptr_t>;
  auto to_sorted_keys = [](const auto& vec) {
    std::vector<Key> out;
    out.reserve(vec.size());
    for (const auto& [b, pr] : vec) {
      out.emplace_back(b.xMin(),
                       b.yMin(),
                       b.xMax(),
                       b.yMax(),
                       reinterpret_cast<uintptr_t>(pr.first));
    }
    std::ranges::sort(out);
    return out;
  };
  auto ref_query = [](const std::vector<RefCost>& ref, const odb::Rect& q) {
    std::vector<Key> out;
    for (const auto& e : ref) {
      if (q.intersects(e.box)) {
        out.emplace_back(e.box.xMin(),
                         e.box.yMin(),
                         e.box.xMax(),
                         e.box.yMax(),
                         reinterpret_cast<uintptr_t>(e.obj));
      }
    }
    std::ranges::sort(out);
    return out;
  };

  for (int q = 0; q < 250; ++q) {
    frCoord x1 = x_dist(rng);
    frCoord x2 = x1 + (len_dist(rng) % 30000);
    frCoord y1 = 0;
    frCoord y2 = 0;
    if (q % 3 == 0) {
      // Single-track query.
      y1 = y2 = tracks[t_dist(rng)];
    } else if (q % 3 == 1) {
      // Multi-track (NDR bloated) query.
      y1 = tracks[t_dist(rng)] - 350;
      y2 = y1 + 900;
    } else {
      // Off-track / boundary-spanning query.
      y1 = -500;
      y2 = 4500;
    }
    odb::Rect qbox(x1, y1, x2, y2);
    std::vector<rq_box_value_t<std::pair<frBlockObject*, frConstraint*>>> got;
    rq.queryCost(qbox, 2, got);
    EXPECT_EQ(to_sorted_keys(got), ref_query(ref_costs, qbox));

    got.clear();
    rq.queryViaCost(qbox, 2, got);
    EXPECT_EQ(to_sorted_keys(got), ref_query(ref_via_costs, qbox));
  }
}

TEST_F(TAFixture, worker_region_query_uniform_tracks_and_shapes_parity)
{
  setDieArea(0, 0, 80000, 3000);
  createGCellPattern(1000, 1000);
  // Single uniform horizontal pattern on layer 2 (uniform_ fast path).
  addTrackPattern(2, false, 100, 14, 200);
  initTAQueries();

  FlexTAWorker worker(
      design.get(), logger.get(), router_cfg.get(), /*save_updates=*/false);
  worker.setRouteBox({0, 0, 80000, 3000});
  worker.setExtBox({-500, -500, 80500, 3500});
  worker.setDir(odb::dbTechLayerDir::HORIZONTAL);
  worker.setTAIter(0);
  worker.main_mt();

  const auto& tracks = worker.getTrackLocs(2);
  ASSERT_EQ(tracks.size(), 14u);
  auto& rq = worker.getWorkerRegionQuery();

  // Build several taPins with on-track and off-track taPathSegs.
  std::vector<std::unique_ptr<taPin>> pins;
  std::vector<std::pair<odb::Rect, taPin*>> active_shapes;
  auto add_seg = [&](int id, frCoord x1, frCoord x2, frCoord y) {
    auto pin = std::make_unique<taPin>();
    pin->setId(id);
    auto seg = std::make_unique<taPathSeg>();
    seg->setPoints({x1, y}, {x2, y});
    seg->setLayerNum(2);
    auto* seg_ptr = seg.get();
    pin->addPinFig(std::move(seg));
    rq.add(seg_ptr);
    active_shapes.emplace_back(odb::Rect(x1, y, x2, y), pin.get());
    pins.push_back(std::move(pin));
  };

  add_seg(1, 500, 1500, tracks[0]);
  add_seg(2, 1000, 75000, tracks[5]);   // long span (> 8 bins)
  add_seg(3, 12000, 26000, tracks[5]);  // multi-bin
  add_seg(4, 2000, 5000, -200);         // off-track external iroute
  add_seg(5, 10000, 14000, tracks[13]);

  // Remove pin 3 and verify it disappears while pin 2 remains.
  rq.remove(pins[2]->getFigs().front().get());
  active_shapes.erase(active_shapes.begin() + 2);

  const std::vector<odb::Rect> queries = {
      {0, tracks[0], 600, tracks[0]},
      {10000, tracks[5], 30000, tracks[5]},
      {0, tracks[4], 80000, tracks[6]},  // multi-track uniform range
      {1500, -200, 2500, -200},          // off-track hit
      {0, -500, 80000, 3500},            // full panel
      {15000, tracks[13], 20000, tracks[13]},
  };
  for (const odb::Rect& q : queries) {
    frOrderedIdSet<taPin*> got;
    rq.query(q, 2, got);
    frOrderedIdSet<taPin*> expected;
    for (const auto& [b, p] : active_shapes) {
      if (q.intersects(b)) {
        expected.insert(p);
      }
    }
    EXPECT_EQ(got, expected);
  }
}

TEST_F(TAFixture, worker_region_query_vertical_and_cut_layer_parity)
{
  addLayer(design->getTech(), "v1", odb::dbTechLayerType::CUT);
  addLayer(design->getTech(),
           "m2",
           odb::dbTechLayerType::ROUTING,
           odb::dbTechLayerDir::VERTICAL);
  setDieArea(0, 0, 3000, 20000);
  createGCellPattern(1000, 1000);
  // Layer 4 (m2, VERTICAL): uniform vertical tracks (varying in x).
  addTrackPattern(4, true, 150, 10, 250);
  initTAQueries();

  FlexTAWorker worker(
      design.get(), logger.get(), router_cfg.get(), /*save_updates=*/false);
  worker.setRouteBox({0, 0, 3000, 20000});
  worker.setExtBox({-500, -500, 3500, 20500});
  worker.setDir(odb::dbTechLayerDir::VERTICAL);
  worker.setTAIter(0);
  worker.main_mt();

  const auto& tracks = worker.getTrackLocs(4);
  ASSERT_EQ(tracks.size(), 10u);
  auto& rq = worker.getWorkerRegionQuery();
  frNet* n1 = makeNet("vn1");

  // On-track, off-track, and 2D overflow boxes on m2 (4) and cut v1 (3).
  const odb::Rect on_t(tracks[2], 1000, tracks[2], 9000);
  const odb::Rect off_t(-100, 2000, -100, 5000);
  const odb::Rect ov_2d(tracks[5], 3000, tracks[7], 6000);
  rq.addCost(on_t, 4, n1, nullptr);
  rq.addCost(off_t, 4, n1, nullptr);
  rq.addCost(ov_2d, 4, nullptr, nullptr);
  rq.addViaCost(on_t, 3, n1, nullptr);

  std::vector<rq_box_value_t<std::pair<frBlockObject*, frConstraint*>>> got;
  rq.queryCost({tracks[1], 4000, tracks[6], 4500}, 4, got);
  EXPECT_EQ(got.size(), 2u);
  got.clear();
  rq.queryCost({-100, 2500, -100, 2500}, 4, got);
  EXPECT_EQ(got.size(), 1u);
  got.clear();
  rq.queryViaCost({tracks[2], 8000, tracks[2], 10000}, 3, got);
  EXPECT_EQ(got.size(), 1u);

  rq.removeCost(ov_2d, 4, nullptr, nullptr);
  got.clear();
  rq.queryCost({tracks[1], 4000, tracks[6], 4500}, 4, got);
  EXPECT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0].first, on_t);
}

TEST_F(TAFixture, worker_region_query_uniform_range_overflow_is_empty)
{
  setDieArea(0, -1000001000, 10000, -999999000);
  createGCellPattern(1000, 1000);
  addTrackPattern(2, false, -1000000000, 2, 1);
  initTAQueries();

  FlexTAWorker worker(
      design.get(), logger.get(), router_cfg.get(), /*save_updates=*/false);
  worker.setRouteBox({0, -1000001000, 10000, -999999000});
  worker.setExtBox({-500, -1000001500, 10500, -999998500});
  worker.setDir(odb::dbTechLayerDir::HORIZONTAL);
  worker.setTAIter(0);
  worker.main_mt();

  const auto& tracks = worker.getTrackLocs(2);
  ASSERT_EQ(tracks.size(), 2u);
  auto& rq = worker.getWorkerRegionQuery();
  const odb::Rect box(100, tracks[0], 500, tracks[0]);
  rq.addCost(box, 2, nullptr, nullptr);

  std::vector<rq_box_value_t<std::pair<frBlockObject*, frConstraint*>>> got;
  rq.queryCost({0, 1500000000, 1000, 1500000010}, 2, got);
  EXPECT_TRUE(got.empty());
  got.clear();
  rq.queryCost({0, 1500000000, 1000, 1500000000}, 2, got);
  EXPECT_TRUE(got.empty());
  got.clear();
  rq.queryCost({0, -1000000010, 1000, 1500000010}, 2, got);
  EXPECT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0].first, box);
}

}  // namespace
}  // namespace drt
