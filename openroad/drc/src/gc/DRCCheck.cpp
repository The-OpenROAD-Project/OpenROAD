// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/DRCCheck.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "db/obj/frBTerm.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frInst.h"
#include "db/obj/frInstBlockage.h"
#include "db/obj/frInstTerm.h"
#include "db/obj/frMarker.h"
#include "db/obj/frNet.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "frRTree.h"  // IWYU pragma: keep (boost.geometry traits for odb::Rect)
#include "gc/FlexGC.h"
#include "gc/StandaloneLimits.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "omp.h"
#include "utl/Logger.h"

using odb::dbTechLayerType;

namespace drt {

namespace {

// Visit the 7x7 GCell tiles in column order. The last cell is capped at
// count - 1 in x but at count in y. Workers derive their per-layer boxes.
template <class Fn>
void forEachDrcTile(frDesign* design,
                    const RouterConfiguration* router_cfg,
                    const odb::Rect& requiredDrcBox,
                    Fn fn)
{
  auto size = 7;
  auto offset = 0;
  auto gCellPatterns = design->getTopBlock()->getGCellPatterns();
  auto& xgp = gCellPatterns.at(0);
  auto& ygp = gCellPatterns.at(1);
  for (int i = offset; std::cmp_less(i, xgp.getCount()); i += size) {
    for (int j = offset; std::cmp_less(j, ygp.getCount()); j += size) {
      odb::Rect routeBox1
          = design->getTopBlock()->getGCellBox(odb::Point(i, j));
      const int max_i
          = std::min(static_cast<int>(xgp.getCount()) - 1, i + size - 1);
      const int max_j
          = std::min(static_cast<int>(ygp.getCount()), j + size - 1);
      odb::Rect routeBox2
          = design->getTopBlock()->getGCellBox(odb::Point(max_i, max_j));
      odb::Rect routeBox(routeBox1.xMin(),
                         routeBox1.yMin(),
                         routeBox2.xMax(),
                         routeBox2.yMax());
      odb::Rect drcBox;
      routeBox.bloat(router_cfg->DRCSAFEDIST, drcBox);
      if (!drcBox.intersects(requiredDrcBox)) {
        continue;
      }
      fn(routeBox);
    }
  }
}

}  // namespace

void getDRCMarkers(frDesign* design,
                   utl::Logger* logger,
                   RouterConfiguration* router_cfg,
                   frList<std::unique_ptr<frMarker>>& markers,
                   const odb::Rect& requiredDrcBox)
{
  std::vector<std::vector<std::unique_ptr<FlexGCWorker>>> workersBatches(1);
  forEachDrcTile(
      design, router_cfg, requiredDrcBox, [&](const odb::Rect& routeBox) {
        auto gcWorker = std::make_unique<FlexGCWorker>(
            design->getTech(), logger, router_cfg);
        gcWorker->setRouteBox(routeBox);
        if (workersBatches.back().size() >= router_cfg->BATCHSIZE) {
          workersBatches.emplace_back();
        }
        workersBatches.back().push_back(std::move(gcWorker));
      });
  std::map<MarkerId, frMarker*> mapMarkers;
  omp_set_num_threads(router_cfg->MAX_THREADS);
  for (auto& workers : workersBatches) {
#pragma omp parallel for schedule(dynamic)
    for (int i = 0; i < workers.size(); i++) {  // NOLINT
      workers[i]->init(design);
      workers[i]->main();
    }
    for (const auto& worker : workers) {
      for (auto& marker : worker->getMarkers()) {
        odb::Rect bbox = marker->getBBox();
        if (!bbox.intersects(requiredDrcBox)) {
          continue;
        }
        // Shapes are cut off at the worker's ext box, so a marker outside
        // its DRC box may come from a partial shape. The worker whose DRC box
        // holds the marker reports it.
        if (!bbox.intersects(worker->getDrcBox(marker->getLayerNum()))) {
          continue;
        }
        auto layerNum = marker->getLayerNum();
        auto con = marker->getConstraint();
        const MarkerId marker_id{
            .box = bbox,
            .lNum = layerNum,
            .con = con,
            .srcs = marker->getSrcs(),
        };
        if (mapMarkers.contains(marker_id)) {
          continue;
        }
        markers.push_back(std::make_unique<frMarker>(*marker));
        mapMarkers[marker_id] = markers.back().get();
      }
    }
    workers.clear();
  }
}

// Standalone check_drc: the same tiles and the same merge order as
// getDRCMarkers, but every tile is one task taken in turn by the next free
// thread, and a tile's worker is released before its thread takes the next
// tile. The workers run the standalone check path (FlexGCWorker::
// setStandaloneCheck). Routing callers keep getDRCMarkers.
void getStandaloneDRCMarkers(frDesign* design,
                             utl::Logger* logger,
                             RouterConfiguration* router_cfg,
                             frList<std::unique_ptr<frMarker>>& markers,
                             const odb::Rect& requiredDrcBox,
                             const StandaloneLimits& limits,
                             CheckDRCStats& stats)
{
  struct Work
  {
    std::unique_ptr<FlexGCWorker> worker;
    std::vector<std::unique_ptr<frMarker>> results;
    std::vector<frLayerNum> indexed_layers;
  };
  std::vector<Work> work;
  forEachDrcTile(
      design, router_cfg, requiredDrcBox, [&](const odb::Rect& routeBox) {
        auto gcWorker = std::make_unique<FlexGCWorker>(
            design->getTech(), logger, router_cfg);
        gcWorker->setRouteBox(routeBox);
        gcWorker->setStandaloneCheck(true, limits);
        work.push_back({
            .worker = std::move(gcWorker),
            .results = {},
            .indexed_layers = {},
        });
      });
  std::mutex error_mutex;
  std::exception_ptr failure;
  // Set by the first failing tile; the remaining tiles are skipped.
  std::atomic<bool> stop{false};
  const auto runTile = [&](Work& item) {
    item.worker->init(design);
    item.worker->main();
    item.indexed_layers = item.worker->getIndexedLayers();
    for (const auto& marker : item.worker->getMarkers()) {
      const auto bbox = marker->getBBox();
      if (bbox.intersects(requiredDrcBox)
          && bbox.intersects(item.worker->getDrcBox(marker->getLayerNum()))) {
        item.results.push_back(std::make_unique<frMarker>(*marker));
      }
    }
  };
  // The first exception is rethrown after all threads finish.
  const auto tryTile = [&](Work& item) {
    try {
      runTile(item);
    } catch (...) {
      std::scoped_lock lock(error_mutex);
      if (!failure) {
        failure = std::current_exception();
      }
      stop.store(true, std::memory_order_relaxed);
    }
  };
  omp_set_num_threads(router_cfg->MAX_THREADS);
#pragma omp parallel for schedule(dynamic, 1)
  for (auto& item : work) {
    if (!stop.load(std::memory_order_relaxed)) {
      tryTile(item);
    }
    // Release this tile's worker and its index before taking the next tile.
    item.worker.reset();
  }
  if (failure) {
    std::rethrow_exception(failure);
  }
  stats.tiles = work.size();
  for (const auto& item : work) {
    for (const auto layer : item.indexed_layers) {
      ++stats
            .indexed_layer_tiles[design->getTech()->getLayer(layer)->getName()];
    }
  }
  std::map<MarkerId, frMarker*> mapMarkers;
  for (auto& item : work) {
    // Merge in original tile order, independent of completion order.
    for (auto& marker : item.results) {
      MarkerId key{
          .box = marker->getBBox(),
          .lNum = marker->getLayerNum(),
          .con = marker->getConstraint(),
          .srcs = marker->getSrcs(),
      };
      if (!mapMarkers.contains(key)) {
        markers.push_back(std::move(marker));
        mapMarkers.emplace(key, markers.back().get());
      }
    }
  }
}

void reportDRC(const frDesign* design,
               odb::dbDatabase* db,
               utl::Logger* logger,
               const RouterConfiguration* router_cfg,
               const std::string& file_name,
               const frList<std::unique_ptr<frMarker>>& markers,
               const std::string& marker_name,
               odb::Rect drcBox)
{
  odb::dbBlock* block = db->getChip()->getBlock();
  odb::dbMarkerCategory* tool_category
      = odb::dbMarkerCategory::createOrReplace(block, marker_name.c_str());
  tool_category->setSource("DRT");

  // Obstructions Rtree
  std::vector<std::pair<odb::Rect, odb::dbObstruction*>> obstructions;
  for (odb::dbObstruction* obs : block->getObstructions()) {
    obstructions.emplace_back(obs->getBBox()->getBox(), obs);
  }
  const boost::geometry::index::rtree<std::pair<odb::Rect, odb::dbObstruction*>,
                                      boost::geometry::index::quadratic<16UL>>
      obs_rtree(obstructions.begin(), obstructions.end());

  std::vector<const frMarker*> sorted_markers;
  sorted_markers.reserve(std::distance(markers.begin(), markers.end()));
  for (const auto& marker : markers) {
    sorted_markers.push_back(marker.get());
  }
  auto marker_sort_key = [design](const frMarker* marker) {
    const odb::Rect bbox = marker->getBBox();
    auto tech = design->getTech();
    auto layer = tech->getLayer(marker->getLayerNum());
    auto con = marker->getConstraint();
    std::string viol_name = "unknown";
    if (con) {
      if (con->typeId() == frConstraintTypeEnum::frcShortConstraint
          && layer->getType() == dbTechLayerType::CUT) {
        viol_name = "Cut Short";
      } else {
        viol_name = con->getViolName();
      }
    }
    std::vector<std::string> sources;
    for (auto src : marker->getSrcs()) {
      if (!src) {
        continue;
      }
      switch (src->typeId()) {
        case frcNet:
          sources.push_back(static_cast<frNet*>(src)->getName());
          break;
        case frcInstTerm: {
          auto* inst_term = static_cast<frInstTerm*>(src);
          sources.push_back(inst_term->getInst()->getName() + "/"
                            + inst_term->getTerm()->getName());
          break;
        }
        case frcBTerm:
          sources.push_back(static_cast<frBTerm*>(src)->getName());
          break;
        default:
          sources.push_back(std::to_string(src->typeId()) + ":"
                            + std::to_string(src->getId()));
          break;
      }
    }
    std::ranges::sort(sources);
    return std::make_tuple(marker->getLayerNum(),
                           bbox.xMin(),
                           bbox.yMin(),
                           bbox.xMax(),
                           bbox.yMax(),
                           viol_name,
                           sources);
  };
  std::ranges::sort(sorted_markers,
                    [&](const frMarker* lhs, const frMarker* rhs) {
                      return marker_sort_key(lhs) < marker_sort_key(rhs);
                    });

  for (const frMarker* marker : sorted_markers) {
    // get violation bbox
    odb::Rect bbox = marker->getBBox();
    if (drcBox != odb::Rect() && !drcBox.intersects(bbox)) {
      continue;
    }
    auto tech = design->getTech();
    auto layer = tech->getLayer(marker->getLayerNum());
    auto layerType = layer->getType();

    auto con = marker->getConstraint();
    std::string violName;
    if (con) {
      if (con->typeId() == frConstraintTypeEnum::frcShortConstraint
          && layerType == dbTechLayerType::CUT) {
        violName = "Cut Short";
      } else {
        violName = con->getViolName();
      }
    } else {
      violName = "unknown";
    }

    odb::dbMarkerCategory* category
        = odb::dbMarkerCategory::createOrGet(tool_category, violName.c_str());

    odb::dbMarker* db_marker = odb::dbMarker::create(category);
    if (db_marker == nullptr) {
      continue;
    }

    // get source(s) of violation
    for (auto src : marker->getSrcs()) {
      if (src) {
        switch (src->typeId()) {
          case frcNet:
            db_marker->addSource(
                block->findNet(static_cast<frNet*>(src)->getName().c_str()));
            break;
          case frcInstTerm: {
            frInstTerm* instTerm = (static_cast<frInstTerm*>(src));
            std::string iterm_name;
            iterm_name += instTerm->getInst()->getName();
            iterm_name += '/';
            iterm_name += instTerm->getTerm()->getName();
            db_marker->addSource(block->findITerm(iterm_name.c_str()));
            break;
          }
          case frcBTerm: {
            frBTerm* bterm = static_cast<frBTerm*>(src);
            db_marker->addSource(block->findBTerm(bterm->getName().c_str()));
            break;
          }
          case frcInstBlockage: {
            frInst* inst = (static_cast<frInstBlockage*>(src))->getInst();
            db_marker->addSource(block->findInst(inst->getName().c_str()));
            break;
          }
          case frcInst: {
            frInst* inst = (static_cast<frInst*>(src));
            db_marker->addSource(block->findInst(inst->getName().c_str()));
            break;
          }
          case frcBlockage: {
            for (auto itr
                 = obs_rtree.qbegin(boost::geometry::index::intersects(bbox));
                 itr != obs_rtree.qend();
                 itr++) {
              db_marker->addSource(itr->second);
            }
            break;
          }
          default:
            logger->error(DRT,
                          291,
                          "Unexpected source type in marker: {}",
                          src->typeId());
        }
      }
    }
    db_marker->addShape(bbox);
    db_marker->setTechLayer(
        block->getTech()->findLayer(layer->getName().c_str()));
  }

  if (file_name.empty()) {
    if (router_cfg->VERBOSE > 0) {
      logger->warn(
          DRT,
          290,
          "Warning: no DRC report specified, skipped writing DRC report");
    }
    return;
  }

  tool_category->writeTR(file_name);
}

}  // namespace drt
