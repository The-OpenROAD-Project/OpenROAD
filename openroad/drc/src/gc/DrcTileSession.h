// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db/gcObj/gcNet.h"
#include "db/tech/frTechObject.h"
#include "gc/DrcGeometryIndex.h"
#include "gc/DrcNetShapes.h"
#include "gc/StandaloneLimits.h"

namespace drt {
// Terms used by the standalone check_drc path:
// - Indexed CUT layers (indexed_cut_layers): every cut spacing rule of the
//   layer is checked by DrcGeometryIndex::indexedCutLayer(). Indexed routing
//   layers (indexed_metal_layers): metal spacing is checked by
//   indexedMetalLayer(). The geometry of indexed layers stays in the index.
// - Omitted layers (gcNet::getIndexOmittedLayers()): the indexed layers on
//   which a net has geometry. FlexGC builds no gcPins for the net on them; the
//   map holds the net's index entry count there.
// - All other layers are returned as gcPins and keep the existing FlexGC
//   checks.
// - Classified fixed geometry: on routing layers the index marks which edges
//   and corners belong to fixed shapes, so FlexGC does not rebuild the fixed
//   polygon sets.
// - Range checks: indexCutLayers() and indexMetalLayers() compare rule values
//   and coordinates with the ranges the index arithmetic supports; if a check
//   fails, the layers stay with FlexGC.
//
// The DrcGeometryIndex of one standalone check_drc tile and the state that
// ties its entry IDs to the gcNets and gcRects of the tile.
class DrcTileSession
{
 public:
  using Catalog = DrcGeometryIndex::Catalog;
  using CutEvent = DrcGeometryIndex::CutEvent;
  using CutRule = DrcGeometryIndex::CutRule;
  using CutTask = DrcGeometryIndex::CutTask;
  using GeometryReply = DrcGeometryIndex::GeometryReply;
  using MetalRule = DrcGeometryIndex::MetalRule;
  using NetInput = DrcGeometryIndex::NetInput;
  using Owner = DrcGeometryIndex::Owner;
  using Pin = DrcGeometryIndex::Pin;
  using RectQuery = DrcGeometryIndex::RectQuery;
  using Words = DrcGeometryIndex::Words;
  static Catalog catalog(frTechObject* tech);
  static bool checksWithoutCutPins(frConstraintTypeEnum type);
  // The PRL spacing table and same-net spacing of a routing layer; empty when
  // its minimum spacing is not a PRL table or it has spacing range rules.
  static MetalSpacingFilter::Table prlTable(frLayer* layer);
  // CutRuleFlag bits of one cut spacing rule on its layer.
  static uint32_t cutRuleFlags(const frCutSpacingConstraint* con,
                               frLayer* layer);
  // Per-tile working tables of the check; FlexGC reads and writes them
  // directly.
  bool index_valid = false;
  std::map<uint32_t, std::vector<frCutSpacingConstraint*>> indexed_cut_layers;
  std::set<uint32_t> indexed_metal_layers;
  DrcGeometryIndex geometry_index;
  std::map<uint32_t, GeometryReply> prepared;
  using CutKey = std::pair<uint32_t, const frCutSpacingConstraint*>;
  std::map<CutKey, std::vector<CutEvent>> cut_events;
  std::vector<gcRect*> rectangle_handles;
  std::vector<size_t> rectangle_counts;
  std::unordered_map<gcRect*, uint32_t> rectangle_ids;
  std::vector<Words> layer_rectangle_ids;
  std::vector<bool> metal_ready;
  void bindSource(const std::shared_ptr<const FixedShapeSource>& snapshot);
  void clearPrefetch() { prefetched_.clear(); }
  DrcTileSession(frTechObject* tech, const StandaloneLimits& limits)
      : geometry_index(limits, catalog(tech)),
        layer_count_(tech->getLayers().size())
  {
  }
  void indexCutLayers(frTechObject* tech, const std::vector<gcNet*>& nets);
  void indexMetalLayers(frTechObject* tech,
                        const std::vector<gcNet*>& nets,
                        bool use_min_obs);
  NetInput netInput(gcNet* net, frTechObject* tech);
  // initialize() prepares nets in batches of at most kMaxBatchNets nets and
  // kMaxBatchBytes bytes, which bounds the geometry held for nets that are
  // prepared but not yet initialized. A net larger than one batch is
  // prepared on its own. Nets are initialized in input order either way.
  static constexpr size_t kMaxBatchNets = DrcGeometryIndex::kMaxBatchSize;
  static constexpr size_t kMaxBatchBytes = size_t{1} << 20;
  // Bytes counted for a batch before any net is added.
  static constexpr size_t kBatchBaseBytes = 36;
  // Bytes one net is counted for in a batch: 36 for the net, 24 for each
  // shape copied in full, and 4 for each reference to the fixed shape source.
  size_t batchBytes(const NetInput& input) const;
  void prepare(gcNet* net, frTechObject* tech);
  void prepareBatch(const std::vector<gcNet*>& nets,
                    const std::vector<NetInput>& inputs);
  void index();
  template <class Initialize>
  static void initialize(const std::vector<gcNet*>& nets,
                         frTechObject* tech,
                         std::shared_ptr<DrcTileSession>& session,
                         Initialize init,
                         bool use_min_obs,
                         const StandaloneLimits& limits)
  {
    if (!session) {
      session = std::make_shared<DrcTileSession>(tech, limits);
      session->indexCutLayers(tech, nets);
      session->indexMetalLayers(tech, nets, use_min_obs);
    }
    for (auto* net : nets) {
      session->bindSource(net->getDrcShapes().source);
    }
    std::vector<gcNet*> pending;
    std::vector<NetInput> inputs;
    size_t batch_bytes = kBatchBaseBytes;
    auto flush = [&] {
      if (pending.empty()) {
        return;
      }
      session->prepareBatch(pending, inputs);
      for (auto* net : pending) {
        init(net);
      }
      requireInvariant(session->prepared.empty(), "index batch not fully used");
      pending.clear();
      inputs.clear();
      batch_bytes = kBatchBaseBytes;
    };
    for (auto* net : nets) {
      auto input = session->netInput(net, tech);
      const auto bytes = session->batchBytes(input);
      if (pending.size() == kMaxBatchNets
          || batch_bytes + bytes > kMaxBatchBytes) {
        flush();
      }
      if (kBatchBaseBytes + bytes > kMaxBatchBytes) {
        // A net too large for one batch is prepared on its own.
        init(net);
      } else {
        pending.push_back(net);
        batch_bytes += bytes;
        inputs.push_back(std::move(input));
      }
    }
    flush();
  }
  static void prepareNet(gcNet* net,
                         frTechObject* tech,
                         const std::shared_ptr<DrcTileSession>& session);
  // Adds the staged polygons of the net being prepared to it.
  void polygons(gcNet* net) const;
  // Moves out the staged maximal rectangles of one pin of the net being
  // prepared.
  void rectangles(uint32_t layer,
                  uint32_t pin,
                  std::vector<DrcGeometryIndex::Rect>& result)
  {
    result = std::move(staged_.at(layer).at(pin).rectangles);
  }
  bool offerCut(gcRect* rect,
                frCutSpacingConstraint* con,
                frTechObject* tech,
                std::vector<CutTask>& tasks,
                std::vector<CutKey>& keys);
  void prepareCuts(const std::vector<CutTask>& tasks,
                   const std::vector<CutKey>& keys);
  using QueryKey = std::array<int32_t, 5>;
  void prefetchRectangles(const std::vector<QueryKey>& queries);
  template <class BoxType, class Result>
  void queryRectangles(const BoxType& box, uint32_t layer, Result& result)
  {
    const QueryKey key{
        int32_t(layer),
        bg::get<0, 0>(box),
        bg::get<0, 1>(box),
        bg::get<1, 0>(box),
        bg::get<1, 1>(box),
    };
    auto cached = prefetched_.find(key);
    const bool hit = cached != prefetched_.end();
    Words queried_ids;
    if (!hit) {
      queried_ids = geometry_index.orderedRectQuery({
          .layer = layer,
          .xl = key[1],
          .yl = key[2],
          .xh = key[3],
          .yh = key[4],
      });
    }
    const auto& ids = hit ? cached->second.ids : queried_ids;
    for (const auto id : ids) {
      requireInvariant(id < rectangle_handles.size() && rectangle_handles[id],
                       "rectangle query reply with an unknown rectangle");
      auto* rect = rectangle_handles[id];
      requireInvariant(uint32_t(rect->getLayerNum()) == layer,
                       "rectangle query reply on another layer");
      result.emplace_back(
          odb::Rect(
              gtl::xl(*rect), gtl::yl(*rect), gtl::xh(*rect), gtl::yh(*rect)),
          rect);
    }
  }
  template <class Nets>
  void buildIndex(const Nets& nets)
  {
    if (nets.empty()) {
      return;
    }
    index();
    rectangle_handles.assign(index_entries_, nullptr);
    rectangle_counts.assign(layer_count_, 0);
    rectangle_ids.clear();
    layer_rectangle_ids.assign(rectangle_counts.size(), {});
    metal_ready.assign(rectangle_counts.size(), false);
    size_t entry = 0;
    for (size_t n = 0; n < nets.size(); ++n) {
      const auto& net = nets[n];
      for (uint32_t layer = 0; layer < net->getPins().size(); ++layer) {
        if (const auto omitted = net->getIndexOmittedLayers().find(layer);
            omitted != net->getIndexOmittedLayers().end()) {
          requireInvariant(net->getPins(layer).empty(),
                           "omitted layer with pins");
          entry += omitted->second;
        }
        for (const auto& pin : net->getPins(layer)) {
          // Entry IDs follow the order of the returned pins, rings and
          // rectangles.
          if (!indexed_cut_layers.contains(layer)) {
            for (const auto& ring : pin->getPolygonEdges()) {
              entry += ring.size();
            }
          }
          for (const auto& rect : pin->getMaxRectangles()) {
            rectangle_handles.at(entry) = rect.get();
            rectangle_ids.emplace(rect.get(), entry);
            layer_rectangle_ids[layer].push_back(entry);
            ++rectangle_counts[layer];
            ++entry;
          }
        }
      }
    }
    // The index and this loop list the same rectangles in the same order;
    // a different count would shift every handle.
    requireInvariant(entry == index_entries_,
                     "index entry count differs from the nets' rectangles");
  }

 private:
  uint32_t index_entries_ = 0, layer_count_ = 0;
  std::shared_ptr<const FixedShapeSource> source_;
  // Polygons and maximal rectangles of the net being prepared.
  std::vector<std::vector<Pin>> staged_;
  struct CachedQuery
  {
    Words ids;
  };
  std::map<QueryKey, CachedQuery> prefetched_;
};
}  // namespace drt
