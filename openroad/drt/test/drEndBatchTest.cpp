// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "db/drObj/drNet.h"
#include "db/drObj/drShape.h"
#include "db/drObj/drVia.h"
#include "db/infra/frSegStyle.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frNet.h"
#include "db/obj/frShape.h"
#include "db/obj/frVia.h"
#include "db/tech/frViaDef.h"
#include "distributed/drUpdate.h"
#include "dr/FlexDR.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "frRegionQuery.h"
#include "gtest/gtest.h"
#include "odb/geom.h"

namespace drt {

class EndBatchTest : public Fixture
{
 protected:
  void setupMetalLayer()
  {
    router_cfg->BOTTOM_ROUTING_LAYER = 2;
    router_cfg->TOP_ROUTING_LAYER = 2;
    router_cfg->MTSAFEDIST = 5000;
    router_cfg->DRCSAFEDIST = 500;
    router_cfg->MAX_THREADS = 4;
  }

  static void runEndWorkersBatch(
      FlexDR& dr,
      std::vector<std::unique_ptr<FlexDRWorker>>& batch)
  {
    dr.endWorkersBatch(batch);
  }

  static int getNumWorkUnits(const FlexDR& dr) { return dr.numWorkUnits_; }
  static bool getIncreaseClipsize(const FlexDR& dr)
  {
    return dr.increaseClipsize_;
  }

  std::unique_ptr<FlexDRWorker> makeModifiedWorker(
      FlexDRViaData& via_data,
      frNet* net,
      const odb::Rect& route_box,
      const odb::Rect& ext_box,
      const odb::Point& new_seg_begin,
      const odb::Point& new_seg_end)
  {
    auto worker = std::make_unique<FlexDRWorker>(
        &via_data, design.get(), logger.get(), router_cfg.get());
    worker->setRouteBox(route_box);
    worker->setExtBox(ext_box);
    worker->setDrcBox(route_box);
    worker->setDRIter(1);
    worker->initNumMarkers_ = 1;
    auto u_dr_net = std::make_unique<drNet>(net, router_cfg.get());
    auto* dr_net = u_dr_net.get();
    dr_net->setModified(true);
    auto u_dr_ps = std::make_unique<drPathSeg>();
    u_dr_ps->setPoints(new_seg_begin, new_seg_end);
    u_dr_ps->setLayerNum(2);
    frSegStyle style;
    style.setWidth(100);
    style.setBeginStyle(frcExtendEndStyle, 50);
    style.setEndStyle(frcExtendEndStyle, 50);
    u_dr_ps->setStyle(style);
    dr_net->addRoute(std::move(u_dr_ps));
    dr_net->setBestRouteConnFigs();
    worker->nets_.push_back(std::move(u_dr_net));
    return worker;
  }

  static void markSkippedAndCongested(FlexDRWorker& worker)
  {
    worker.skipRouting_ = true;
    worker.isCongested_ = true;
  }

  static void addExtFigUpdate(FlexDRWorker& worker, const odb::Point3D& pt)
  {
    frSegStyle style;
    style.setWidth(120);
    style.setBeginStyle(frcExtendEndStyle, 50);
    style.setEndStyle(frcTruncateEndStyle, 0);
    worker.nets_.front()->updateExtFigStyle(pt, style);
  }

  static void enableDistributed(FlexDRWorker& worker)
  {
    worker.dist_on_ = true;
  }

  static void addViaAndPatchToFirstNet(FlexDRWorker& worker,
                                       const frViaDef* via_def,
                                       const odb::Point& via_origin,
                                       const odb::Point& pwire_origin)
  {
    drNet* dr_net = worker.nets_.front().get();
    auto u_via = std::make_unique<drVia>(via_def);
    u_via->setOrigin(via_origin);
    u_via->setBottomConnected(true);
    u_via->setTopConnected(false);
    dr_net->addRoute(std::move(u_via));

    auto u_pw = std::make_unique<drPatchWire>();
    u_pw->setOrigin(pwire_origin);
    u_pw->setOffsetBox({-20, -20, 20, 20});
    u_pw->setLayerNum(2);
    dr_net->addRoute(std::move(u_pw));
    dr_net->setBestRouteConnFigs();
  }
};

TEST_F(EndBatchTest, QueryDRObjFilteredMatchesUnfilteredOrder)
{
  setupMetalLayer();
  frNet* n0 = makeNet("q_net0");
  frNet* n1 = makeNet("q_net1");
  frNet* n2 = makeNet("q_net2");
  makePathseg(n0, 2, {100, 100}, {400, 100}, 100);
  makePathseg(n1, 2, {100, 200}, {400, 200}, 100);
  makePathseg(n2, 2, {100, 300}, {400, 300}, 100);
  makePathseg(n0, 2, {100, 400}, {400, 400}, 100);
  initRegionQuery();

  frRegionQuery::NetPtrSet filter;
  filter.reserve(2);
  filter.insert(n0);
  filter.insert(n2);

  const odb::Rect query_box(0, 0, 500, 500);
  std::vector<frBlockObject*> unfiltered;
  design->getRegionQuery()->queryDRObj(query_box, unfiltered);
  std::vector<frBlockObject*> expected;
  for (frBlockObject* obj : unfiltered) {
    if (obj->typeId() == frcPathSeg) {
      frNet* net = static_cast<frPathSeg*>(obj)->getNet();
      if (net == n0 || net == n2) {
        expected.push_back(obj);
      }
    }
  }

  std::vector<frBlockObject*> filtered;
  design->getRegionQuery()->queryDRObjFiltered(query_box, filter, filtered);
  EXPECT_EQ(filtered, expected);
  EXPECT_EQ(filtered.size(), 3);
}

TEST_F(EndBatchTest, EndWorkersBatchMatchesSerialOnCrossingAndOffsetPatch)
{
  setupMetalLayer();
  frNet* n_cross = makeNet("cross_net");
  frNet* n_patch = makeNet("patch_net");
  frNet* n_untouched = makeNet("untouched_net");

  // Long segment spanning both workers (w0:[0..400], w1:[800..1200]) across
  // the gap [400..800], so w0 mutates the R-tree before w1 queries live state.
  makePathseg(n_cross, 2, {200, 200}, {1000, 200}, 100);

  // PatchWire whose origin (1000, 300) sits inside w2:[800..1200], while its
  // bbox [1500..1600, 250..350] lies completely outside w2's routeBox.
  auto u_pw = std::make_unique<frPatchWire>();
  u_pw->setOrigin({1000, 300});
  u_pw->setOffsetBox({500, -50, 600, 50});
  u_pw->setLayerNum(2);
  n_patch->addPatchWire(std::move(u_pw));

  // Unmodified net object in extBox that must never be touched.
  makePathseg(n_untouched, 2, {500, 200}, {700, 200}, 100);
  frBlockObject* untouched_ps = n_untouched->getShapes().front().get();

  initRegionQuery();
  frRegionQuery::NetPtrSet patch_set{n_patch};
  frRegionQuery::NetPtrSet cross_set{n_cross};
  ASSERT_GE(design->getRegionQuery()->getEndRemovePad(patch_set), 500);
  EXPECT_EQ(design->getRegionQuery()->getEndRemovePad(cross_set), 0);

  FlexDRViaData via_data;
  std::vector<std::unique_ptr<FlexDRWorker>> batch;
  batch.push_back(makeModifiedWorker(via_data,
                                     n_cross,
                                     {0, 0, 400, 400},
                                     {-2000, -2000, 2400, 2400},
                                     {100, 200},
                                     {400, 200}));
  batch.push_back(makeModifiedWorker(via_data,
                                     n_cross,
                                     {800, 0, 1200, 400},
                                     {-1200, -2000, 3200, 2400},
                                     {800, 200},
                                     {1100, 200}));
  batch.push_back(makeModifiedWorker(via_data,
                                     n_patch,
                                     {800, 0, 1200, 400},
                                     {-1200, -2000, 3200, 2400},
                                     {850, 300},
                                     {950, 300}));

  FlexDR dr(nullptr, design.get(), logger.get(), nullptr, router_cfg.get());
  runEndWorkersBatch(dr, batch);
  EXPECT_TRUE(batch.empty());
  EXPECT_EQ(getNumWorkUnits(dr), 3);
  EXPECT_FALSE(getIncreaseClipsize(dr));

  // Offset patchWire must have been removed by w2 and replaced with pathSeg.
  EXPECT_TRUE(n_patch->getPatchWires().empty());
  EXPECT_EQ(design->getRegionQuery()->getEndRemovePad(patch_set), 0);
  ASSERT_EQ(n_patch->getShapes().size(), 1);

  // Untouched net must remain intact in both frNet and regionQuery.
  EXPECT_EQ(n_untouched->getShapes().size(), 1);
  std::vector<frBlockObject*> rq_objs;
  design->getRegionQuery()->queryDRObj({450, 150, 750, 250}, 2, rq_objs);
  EXPECT_NE(std::ranges::find(rq_objs, untouched_ps), rq_objs.end());

  // Cross net must match exact merged segment: w0 merged [100..400] +
  // [400..1000] into [100..1000], then w1 clipped [100..800] and merged with
  // [800..1100] into [100..1100].
  std::vector<std::pair<odb::Point, odb::Point>> seg_pts;
  for (const auto& s : n_cross->getShapes()) {
    auto* ps = static_cast<frPathSeg*>(s.get());
    seg_pts.push_back(ps->getPoints());
  }
  ASSERT_EQ(seg_pts.size(), 1);
  EXPECT_EQ(seg_pts[0],
            std::make_pair(odb::Point(100, 200), odb::Point(1100, 200)));
  std::vector<frBlockObject*> cross_rq;
  design->getRegionQuery()->queryDRObj({150, 150, 1050, 250}, 2, cross_rq);
  EXPECT_NE(std::ranges::find(cross_rq, n_cross->getShapes().front().get()),
            cross_rq.end());
}

TEST_F(EndBatchTest, EndWorkersBatchSkipsInactiveAndUpdatesExtFigs)
{
  setupMetalLayer();
  frNet* n_skip = makeNet("skip_net");
  frNet* n_ext = makeNet("ext_net");
  makePathseg(n_skip, 2, {100, 100}, {300, 100}, 100);
  makePathseg(n_ext, 2, {500, 100}, {700, 100}, 100);
  makePathseg(n_ext, 2, {200, 100}, {350, 100}, 100);
  initRegionQuery();

  FlexDRViaData via_data;
  std::vector<std::unique_ptr<FlexDRWorker>> batch;
  auto w_skip = makeModifiedWorker(via_data,
                                   n_skip,
                                   {0, 0, 400, 400},
                                   {-1000, -1000, 1400, 1400},
                                   {100, 200},
                                   {300, 200});
  markSkippedAndCongested(*w_skip);
  batch.push_back(std::move(w_skip));

  auto w_ext = makeModifiedWorker(via_data,
                                  n_ext,
                                  {400, 0, 800, 400},
                                  {-600, -1000, 1800, 1400},
                                  {500, 200},
                                  {700, 200});
  addExtFigUpdate(*w_ext, odb::Point3D(350, 100, 2));
  batch.push_back(std::move(w_ext));

  FlexDR dr(nullptr, design.get(), logger.get(), nullptr, router_cfg.get());
  runEndWorkersBatch(dr, batch);
  EXPECT_TRUE(batch.empty());
  EXPECT_EQ(getNumWorkUnits(dr), 1);
  EXPECT_TRUE(getIncreaseClipsize(dr));

  // Skipped worker kept its original segment.
  ASSERT_EQ(n_skip->getShapes().size(), 1);
  EXPECT_EQ(
      static_cast<frPathSeg*>(n_skip->getShapes().front().get())->getPoints(),
      std::make_pair(odb::Point(100, 100), odb::Point(300, 100)));

  // Worker with ext-fig updates replaced its route segment and updated the
  // external segment style through the staged path.
  ASSERT_EQ(n_ext->getShapes().size(), 2);
  bool saw_routed = false;
  bool saw_ext_updated = false;
  for (const auto& s : n_ext->getShapes()) {
    auto* ps = static_cast<frPathSeg*>(s.get());
    if (ps->getPoints()
        == std::make_pair(odb::Point(500, 200), odb::Point(700, 200))) {
      saw_routed = true;
    } else if (ps->getPoints()
               == std::make_pair(odb::Point(200, 100), odb::Point(350, 100))) {
      EXPECT_EQ(ps->getStyle().getWidth(), 120);
      EXPECT_EQ(ps->getStyle().getEndStyle(), frcTruncateEndStyle);
      saw_ext_updated = true;
    }
  }
  EXPECT_TRUE(saw_routed);
  EXPECT_TRUE(saw_ext_updated);
}

TEST_F(EndBatchTest, GetEndQueryBoxClipsAndIsolatesPerNetLivePad)
{
  setupMetalLayer();
  frNet* n_patch = makeNet("clip_patch_net");
  frNet* n_other = makeNet("other_net");
  auto u_pw1 = std::make_unique<frPatchWire>();
  u_pw1->setOrigin({200, 200});
  u_pw1->setOffsetBox({500, -50, 600, 50});
  u_pw1->setLayerNum(2);
  frPatchWire* pw1 = u_pw1.get();
  n_patch->addPatchWire(std::move(u_pw1));

  auto u_pw2 = std::make_unique<frPatchWire>();
  u_pw2->setOrigin({200, 200});
  u_pw2->setOffsetBox({200, -50, 300, 50});
  u_pw2->setLayerNum(2);
  frPatchWire* pw2 = u_pw2.get();
  n_patch->addPatchWire(std::move(u_pw2));

  initRegionQuery();
  frRegionQuery::NetPtrSet patch_set{n_patch};
  frRegionQuery::NetPtrSet other_set{n_other};
  ASSERT_EQ(design->getRegionQuery()->getEndRemovePad(patch_set), 500);
  EXPECT_EQ(design->getRegionQuery()->getEndRemovePad(other_set), 0);

  FlexDRViaData via_data;
  auto worker = makeModifiedWorker(via_data,
                                   n_patch,
                                   {100, 100, 300, 300},
                                   {0, 0, 400, 400},
                                   {150, 200},
                                   {250, 200});
  // Bloated routeBox [-400,-400..800,800] must clip to extBox [0,0..400,400].
  EXPECT_EQ(worker->getEndQueryBox(design.get(), patch_set),
            odb::Rect(0, 0, 400, 400));
  EXPECT_EQ(worker->getEndQueryBox(design.get(), other_set),
            odb::Rect(100, 100, 300, 300));

  design->getRegionQuery()->removeDRObj(pw1);
  EXPECT_EQ(design->getRegionQuery()->getEndRemovePad(patch_set), 200);
  design->getRegionQuery()->removeDRObj(pw2);
  EXPECT_EQ(design->getRegionQuery()->getEndRemovePad(patch_set), 0);
}

TEST_F(EndBatchTest, GetOwnershipAnchorCoversAnchoredTypes)
{
  setupMetalLayer();
  frNet* net = makeNet("anchor_net");
  frViaDef* via_def = makeViaDef("via0", 1, {-50, -50}, {50, 50});

  frVia fr_via(via_def, {10, 20});
  EXPECT_EQ(getOwnershipAnchor(&fr_via), std::optional<odb::Point>({10, 20}));

  frPatchWire fr_pw;
  fr_pw.setOrigin({30, 40});
  EXPECT_EQ(getOwnershipAnchor(&fr_pw), std::optional<odb::Point>({30, 40}));

  frPathSeg fr_ps;
  EXPECT_EQ(getOwnershipAnchor(&fr_ps), std::nullopt);
  fr_ps.setApPathSeg({50, 60});
  EXPECT_EQ(getOwnershipAnchor(&fr_ps), std::optional<odb::Point>({50, 60}));

  drVia dr_via(via_def);
  dr_via.setOrigin({70, 80});
  EXPECT_EQ(getOwnershipAnchor(&dr_via), std::optional<odb::Point>({70, 80}));

  drPatchWire dr_pw;
  dr_pw.setOrigin({90, 100});
  EXPECT_EQ(getOwnershipAnchor(&dr_pw), std::optional<odb::Point>({90, 100}));

  drPathSeg dr_ps;
  EXPECT_EQ(getOwnershipAnchor(&dr_ps), std::nullopt);
  dr_ps.setApPathSeg({110, 120});
  EXPECT_EQ(getOwnershipAnchor(&dr_ps), std::optional<odb::Point>({110, 120}));

  EXPECT_EQ(getOwnershipAnchor(net), std::nullopt);
}

TEST_F(EndBatchTest, DistributedStagedCommitRecordsUpdatesAndDirectEndWorks)
{
  setupMetalLayer();
  frViaDef* via_def = makeViaDef("via0", 1, {-50, -50}, {50, 50});
  frNet* n_dist = makeNet("dist_net");
  frNet* n_direct = makeNet("direct_net");
  makePathseg(n_dist, 2, {100, 100}, {300, 100}, 100);
  makePathseg(n_direct, 2, {500, 100}, {700, 100}, 100);
  initRegionQuery();

  FlexDRViaData via_data;
  auto w_dist = makeModifiedWorker(via_data,
                                   n_dist,
                                   {0, 0, 400, 400},
                                   {-1000, -1000, 1400, 1400},
                                   {120, 200},
                                   {280, 200});
  enableDistributed(*w_dist);
  addViaAndPatchToFirstNet(*w_dist, via_def, {200, 200}, {240, 200});

  std::vector<std::unique_ptr<FlexDRWorker>> batch;
  batch.push_back(std::move(w_dist));
  FlexDR dr(nullptr, design.get(), logger.get(), nullptr, router_cfg.get());
  runEndWorkersBatch(dr, batch);
  EXPECT_EQ(getNumWorkUnits(dr), 1);

  ASSERT_EQ(n_dist->getShapes().size(), 1);
  ASSERT_EQ(n_dist->getVias().size(), 1);
  ASSERT_EQ(n_dist->getPatchWires().size(), 1);

  int remove_count = 0;
  int add_ps_count = 0;
  int add_via_count = 0;
  int add_pw_count = 0;
  for (const auto& bucket : design->getUpdates()) {
    for (const auto& upd : bucket) {
      if (upd.getType() == drUpdate::REMOVE_FROM_NET) {
        ++remove_count;
      } else if (upd.getType() == drUpdate::ADD_SHAPE) {
        if (upd.getObjTypeId() == frcPathSeg) {
          ++add_ps_count;
        } else if (upd.getObjTypeId() == frcVia) {
          ++add_via_count;
        } else if (upd.getObjTypeId() == frcPatchWire) {
          ++add_pw_count;
        }
      }
    }
  }
  EXPECT_EQ(remove_count, 1);
  EXPECT_EQ(add_ps_count, 1);
  EXPECT_EQ(add_via_count, 1);
  EXPECT_EQ(add_pw_count, 1);

  auto w_direct = makeModifiedWorker(via_data,
                                     n_direct,
                                     {400, 0, 800, 400},
                                     {-600, -1000, 1800, 1400},
                                     {520, 250},
                                     {680, 250});
  EXPECT_TRUE(w_direct->end(design.get()));
  ASSERT_EQ(n_direct->getShapes().size(), 1);
  EXPECT_EQ(
      static_cast<frPathSeg*>(n_direct->getShapes().front().get())->getPoints(),
      std::make_pair(odb::Point(520, 250), odb::Point(680, 250)));

  auto w_inactive = makeModifiedWorker(via_data,
                                       n_direct,
                                       {400, 0, 800, 400},
                                       {-600, -1000, 1800, 1400},
                                       {520, 300},
                                       {680, 300});
  markSkippedAndCongested(*w_inactive);
  EXPECT_FALSE(w_inactive->end(design.get()));
}

}  // namespace drt
