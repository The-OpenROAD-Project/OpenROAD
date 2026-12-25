// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2026, The OpenROAD Authors

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "odb/PtrSetMap.h"
#include "utl/ThreadPool.h"

namespace utl {
class Logger;
}

#include "boost/geometry/geometry.hpp"
#include "boost/geometry/index/rtree.hpp"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"

namespace web {

struct TileVisibility;

namespace bgi = boost::geometry::index;

// This is a geometric search structure.  It wraps up Boost's
// rtree.  OpenDB also has some code for this purpose but I
// find it confusing so just made a simpler solution for now.
//
// Currently this class is static once built and doesn't follow
// db changes.  TODO: this should be into an observer of OpenDB.
class Search : public odb::dbBlockCallBackObj
{
  template <typename T>
  class MinSizePredicate;

  template <typename T>
  class MinHeightPredicate;

  template <typename T>
  class PolygonIntersectPredicate;

 public:
  enum RouteBoxType
  {
    kWire,
    kVia,
    kBterm
  };

  template <typename T>
  using LayerMap = odb::PtrMap<odb::dbTechLayer, T>;

  template <typename T>
  using RectValue = std::pair<odb::Rect, T>;
  template <typename T>
  using RouteBoxValue = std::tuple<odb::Rect, RouteBoxType, T>;
  template <typename T>
  using SNetValue = std::tuple<odb::dbSBox*, odb::Polygon, T>;
  template <typename T>
  using SNetDBoxValue = std::pair<odb::dbSBox*, T>;
  ;

  struct FillIndexableGetter
  {
    using result_type = odb::Rect;  // NOLINT(readability-identifier-naming)
    odb::Rect operator()(odb::dbFill* t) const
    {
      odb::Rect fill;
      t->getRect(fill);
      return fill;
    }
  };

  // Every tree below indexes on a Rect STORED IN THE TREE (the `first` of a
  // RectValue pair), never on one derived from ODB by an indexable getter.
  // Boost's rtree invokes the indexable getter on every element a query
  // visits, and each derivation (inst->getBBox()->getBox(), sbox->getBox())
  // is a chain of dbTable lookups whose cache behavior is far worse than the
  // traversal itself.  At zoom-out the query box spans the whole design, so
  // nothing prunes and the getter runs once per element per tile per layer —
  // it dominated the web viewer's render time on large designs.  The extra 16
  // bytes per entry buy that back.
  template <typename T>
  using RtreeRect = bgi::rtree<RectValue<T>, bgi::quadratic<16>>;
  template <typename T>
  using RtreeRoutingShapes = bgi::rtree<RouteBoxValue<T>, bgi::quadratic<16>>;
  template <typename T>
  using RtreeSNetShapes = RtreeRect<SNetValue<T>>;
  template <typename T>
  using RtreeSNetDBoxShapes = RtreeRect<SNetDBoxValue<T>>;
  using RtreeFill
      = bgi::rtree<odb::dbFill*, bgi::quadratic<16>, FillIndexableGetter>;

  // This is an iterator range for return values
  template <typename Tree>
  class Range
  {
   public:
    using Iterator = typename Tree::const_query_iterator;

    Range() = default;
    Range(const Iterator& begin, const Iterator& end) : begin_(begin), end_(end)
    {
    }

    Iterator begin() { return begin_; }
    Iterator end() { return end_; }

   private:
    Iterator begin_;
    Iterator end_;
  };
  using InstRange = std::vector<odb::dbInst*>;
  using RoutingRange = std::vector<RouteBoxValue<odb::dbNet*>>;
  using SNetSBoxRange = std::vector<SNetDBoxValue<odb::dbNet*>>;
  using SNetShapeRange = std::vector<SNetValue<odb::dbNet*>>;
  using FillRange = std::vector<odb::dbFill*>;
  using ObstructionRange = std::vector<odb::dbObstruction*>;
  using BlockageRange = std::vector<odb::dbBlockage*>;
  using RowRange = std::vector<RectValue<odb::dbRow*>>;

  // `threads` is the number of threads that build the R-trees; see
  // setThreadCount().
  Search(utl::Logger* logger, int threads);
  ~Search() override;

  // Builds started after this use `threads`; one or fewer means the calling
  // thread only.
  void setThreadCount(int threads);

  // Pre-build all R-tree indices in parallel.
  void eagerInit(odb::dbBlock* block);

  // Returns true once shape R-trees are built for the active design.
  // For 3DBX/multi-die designs the top dbChip is a HIER container with
  // no block, so top_block_data_ never receives geometry — shapes live
  // in chiplet master blocks under child_block_data_.  We consider the
  // search "ready" as soon as any indexed block has populated its
  // shape R-tree, otherwise the frontend would stay frozen on
  // "Loading shapes…".
  bool shapesReady() const;

  // Build the structure for the given chip.
  void setTopChip(odb::dbChip* chip);

  // Install a callback fired (debounced) whenever a design edit invalidates
  // one of the spatial indices — i.e. the same valid→invalid transition that
  // Qt's Search emits `modified()` on.  TileGenerator uses it to drop its PNG
  // tile cache and push a redraw to connected clients.  Pass `{}` to clear.
  void setOnModified(std::function<void()> cb);
  // Moves revision() and fires on_modified_ unconditionally (no per-index
  // debounce), for edits that change rendering but not a spatial index
  // (die/core area, region boxes) or that ODB does not report (chiplet moves).
  void notifyModified();

  // Counter bumped on every design edit this object hears about, whether or
  // not setOnModified's callback fires for it.  That callback is deliberately
  // debounced to a valid→invalid index transition so a batch of edits does not
  // flood connected clients with redraws, which makes it unsuitable for
  // invalidating a cache: an edit arriving while an index is already invalid
  // is silent.  Caches poll this instead and rebuild when it moves.
  uint64_t revision() const
  {
    return revision_.load(std::memory_order_acquire);
  }

  // Find all box shapes in the given bounds on the given layer which
  // are at least min_size in either dimension.  A kBterm box of a port
  // with no net has a null net.
  RoutingRange searchBoxShapes(odb::dbBlock* block,
                               odb::dbTechLayer* layer,
                               int x_lo,
                               int y_lo,
                               int x_hi,
                               int y_hi,
                               int min_size = 0);

  // Find all via sbox shapes in the given bounds on the given layer which
  // are at least min_size in either dimension.
  SNetSBoxRange searchSNetViaShapes(odb::dbBlock* block,
                                    odb::dbTechLayer* layer,
                                    int x_lo,
                                    int y_lo,
                                    int x_hi,
                                    int y_hi,
                                    int min_size = 0);

  // Find all polgyon shapes in the given bounds on the given layer which
  // are at least min_size in either dimension.
  SNetShapeRange searchSNetShapes(odb::dbBlock* block,
                                  odb::dbTechLayer* layer,
                                  int x_lo,
                                  int y_lo,
                                  int x_hi,
                                  int y_hi,
                                  int min_size = 0);

  // Find all fills in the given bounds on the given layer which
  // are at least min_size in either dimension.
  FillRange searchFills(odb::dbBlock* block,
                        odb::dbTechLayer* layer,
                        int x_lo,
                        int y_lo,
                        int x_hi,
                        int y_hi,
                        int min_size = 0);

  // Find all instances in the given bounds with height of at least min_height
  InstRange searchInsts(odb::dbBlock* block,
                        int x_lo,
                        int y_lo,
                        int x_hi,
                        int y_hi,
                        int min_height = 0);

  // Find all blockages in the given bounds with height of at least min_height
  BlockageRange searchBlockages(odb::dbBlock* block,
                                int x_lo,
                                int y_lo,
                                int x_hi,
                                int y_hi,
                                int min_height = 0);

  // Find all obstructions in the given bounds on the given layer which
  // are at least min_size in either dimension.
  ObstructionRange searchObstructions(odb::dbBlock* block,
                                      odb::dbTechLayer* layer,
                                      int x_lo,
                                      int y_lo,
                                      int x_hi,
                                      int y_hi,
                                      int min_size = 0);

  // Bounds of what is indexed on `layer` in `block`, nullopt when nothing is.
  // Each builds the index it reads, like the searches do.
  //
  // shapeBounds: routing, via and BTerm boxes, special-net shapes, and the
  // special-net vias indexed on it (their cut layer).
  std::optional<odb::Rect> shapeBounds(odb::dbBlock* block,
                                       odb::dbTechLayer* layer);
  std::optional<odb::Rect> fillBounds(odb::dbBlock* block,
                                      odb::dbTechLayer* layer);
  std::optional<odb::Rect> obstructionBounds(odb::dbBlock* block,
                                             odb::dbTechLayer* layer);

  // Bounding box of the special-net vias indexed on `layer`.  A via is indexed
  // on its cut layer, but its enclosures are drawn on the metal layers either
  // side of it, so those layers' extents need this too.
  std::optional<odb::Rect> snetViaBounds(odb::dbBlock* block,
                                         odb::dbTechLayer* layer);

  // Bounding box of every indexed instance in `block`.
  std::optional<odb::Rect> instBounds(odb::dbBlock* block);

  // Find all rows in the given bounds with height of at least min_height.
  RowRange searchRows(odb::dbBlock* block,
                      int x_lo,
                      int y_lo,
                      int x_hi,
                      int y_hi,
                      int min_height = 0);

  using Edge = std::pair<odb::Point, odb::Point>;

  struct SnapResult
  {
    Edge edge;
    int distance = std::numeric_limits<int>::max();
    bool found = false;
  };

  // Find the nearest rectangular edge to a point within search_radius.
  // When horizontal is true, checks top/bottom edges; when vertical is true,
  // checks left/right edges.  After finding the closest edge, applies point
  // snap if the cursor is within point_snap_threshold of an endpoint/midpoint.
  SnapResult searchNearestEdge(odb::dbBlock* block,
                               odb::Point pt,
                               int search_radius,
                               int point_snap_threshold,
                               bool horizontal,
                               bool vertical,
                               const TileVisibility& vis,
                               const std::set<std::string>& visible_layers);

  // ─── Name-group mapping (flat designs) ──────────────────────────────
  //
  // A flat design has no dbModule tree, so the web viewer's module overlay
  // resolves each instance to a group synthesized from its name instead (see
  // HierarchyReport).  The mapping is produced there and parked here, because
  // Search is already what watches the db for the edits that invalidate it.
  //
  // Indexed by dbInst::getId(); the tile renderer reads it once per instance
  // per tile, where a hash lookup would not pay.  Held by shared_ptr so a
  // render in flight keeps reading one while another thread installs its
  // replacement.

  // `built_at_revision` is the revision() the mapping was built against,
  // read BEFORE the walk that produced it -- stamping it here instead would
  // call a mapping fresh that an edit invalidated while it was being built.
  void setInstGroups(odb::dbBlock* block,
                     std::shared_ptr<const std::vector<uint32_t>> inst_groups,
                     uint64_t built_at_revision);

  // Null when nothing was installed for this block, or when the design has
  // changed since.  Dropping it is deliberate: a stale mapping colors
  // instances by a group they are no longer in, which reads as authoritative
  // and is wrong.  The client installs a fresh one on its next update.
  std::shared_ptr<const std::vector<uint32_t>> instGroups(odb::dbBlock* block);

  void clearShapes();
  void clearFills();
  void clearInsts();
  void clearBlockages();
  void clearObstructions();
  void clearRows();

  // An overlay keyed by the module or group tree has just been drawn, so the
  // next edit to either is worth announcing.  See overlay_owners_init.
  void noteOwnerColorsUsed();

  // From dbBlockCallBackObj
  void inDbNetDestroy(odb::dbNet* net) override;
  void inDbInstDestroy(odb::dbInst* inst) override;
  void inDbInstSwapMasterAfter(odb::dbInst* inst) override;
  void inDbInstPlacementStatusBefore(
      odb::dbInst* inst,
      const odb::dbPlacementStatus& status) override;
  void inDbPostMoveInst(odb::dbInst* inst) override;
  void inDbBPinCreate(odb::dbBPin* pin) override;
  void inDbBPinDestroy(odb::dbBPin* pin) override;
  // The shapes index keeps each pin box with its port's net; a port with no
  // pins has nothing there.
  void inDbBTermPostConnect(odb::dbBTerm* bterm) override;
  void inDbBTermPostDisConnect(odb::dbBTerm* bterm, odb::dbNet* net) override;
  void inDbFillCreate(odb::dbFill* fill) override;
  void inDbWireCreate(odb::dbWire* wire) override;
  void inDbWireDestroy(odb::dbWire* wire) override;
  void inDbSWireCreate(odb::dbSWire* wire) override;
  void inDbSWireDestroy(odb::dbSWire* wire) override;
  void inDbSWireAddSBox(odb::dbSBox* box) override;
  void inDbSWireRemoveSBox(odb::dbSBox* box) override;
  // dbSWire::destroy() frees the boxes before inDbSWireDestroy() fires.
  void inDbSWirePreDestroySBoxes(odb::dbSWire* wire) override;
  void inDbBlockSetDieArea(odb::dbBlock* block) override;
  void inDbBlockSetCoreArea(odb::dbBlock* block) override;
  void inDbBlockageCreate(odb::dbBlockage* blockage) override;
  void inDbBlockageDestroy(odb::dbBlockage* blockage) override;
  void inDbObstructionCreate(odb::dbObstruction* obs) override;
  void inDbObstructionDestroy(odb::dbObstruction* obs) override;
  void inDbRegionAddBox(odb::dbRegion*, odb::dbBox*) override;
  void inDbRegionDestroy(odb::dbRegion* region) override;
  void inDbRowCreate(odb::dbRow* row) override;
  void inDbRowDestroy(odb::dbRow* row) override;
  void inDbWirePostModify(odb::dbWire* wire) override;
  // The owner-colour overlays (_modules, _clusters) are keyed by an instance's
  // dbModule or dbGroup, so their inputs are these -- not the geometry the
  // callbacks above watch.
  void inDbInstCreate(odb::dbInst* inst) override;
  void inDbPostInstParentChange(odb::dbInst* inst) override;
  void inDbModuleCreate(odb::dbModule* module) override;
  void inDbModuleDestroy(odb::dbModule* module) override;
  void inDbGroupCreate(odb::dbGroup* group) override;
  void inDbGroupDestroy(odb::dbGroup* group) override;
  void inDbGroupAddInst(odb::dbGroup* group, odb::dbInst* inst) override;
  void inDbGroupRemoveInst(odb::dbGroup* group, odb::dbInst* inst) override;
  void inDbGroupAddModInst(odb::dbGroup* group,
                           odb::dbModInst* modinst) override;
  void inDbGroupRemoveModInst(odb::dbGroup* group,
                              odb::dbModInst* modinst) override;
  void inDbGroupAddGroup(odb::dbGroup* group, odb::dbGroup* child) override;
  void inDbGroupRemoveGroup(odb::dbGroup* group, odb::dbGroup* child) override;

  // signals:
  //  void modified();
  //  void newChip(odb::dbChip* chip);

 private:
  struct BlockData;

  // One index's lock and state.  `edits` counts invalidate() calls, so a build
  // can tell whether one landed while it read the design.
  struct IndexState
  {
    std::shared_mutex mutex;
    std::atomic_bool built{false};
    std::atomic_uint64_t edits{0};
    // The block the trees were last built from, guarded by `mutex`.
    odb::dbBlock* built_from = nullptr;
  };

  void addSNet(
      odb::dbNet* net,
      LayerMap<std::vector<RectValue<SNetValue<odb::dbNet*>>>>& net_shapes,
      LayerMap<std::vector<RectValue<SNetDBoxValue<odb::dbNet*>>>>& via_shapes);
  void addNet(odb::dbNet* net,
              LayerMap<std::vector<RouteBoxValue<odb::dbNet*>>>& tree_shapes);
  void addVia(odb::dbNet* net,
              odb::dbShape* shape,
              int x,
              int y,
              LayerMap<std::vector<RouteBoxValue<odb::dbNet*>>>& tree_shapes);

  // Each builds one of `data`'s indices from `block`.  An edit that lands while
  // it reads the design leaves the index invalid, to be built again.
  void updateShapes(odb::dbBlock* block, BlockData& data);
  void updateFills(odb::dbBlock* block, BlockData& data);
  void updateInsts(odb::dbBlock* block, BlockData& data);
  void updateBlockages(odb::dbBlock* block, BlockData& data);
  void updateObstructions(odb::dbBlock* block, BlockData& data);
  void updateRows(odb::dbBlock* block, BlockData& data);

  // Under `index`'s unique lock: the edit count a build of `data` from `block`
  // starts at, recording `block` in `index`, or nullopt when it is built or
  // `data` now holds another block.
  static std::optional<uint64_t> beginBuild(const BlockData& data,
                                            IndexState& index,
                                            odb::dbBlock* block);
  // Releases `lock` with `index` built, or, if an edit landed since `start`,
  // emptied by `clear_trees` (the edit may have freed what was read) and the
  // edit announced, as invalidate() skipped it.
  void finishBuild(IndexState& index,
                   uint64_t start,
                   std::unique_lock<std::shared_mutex>& lock,
                   const std::function<void()>& clear_trees);
  // `index` locked shared, built by `build` first when it is not.  An edit
  // landing in that build leaves it empty for this query.  Nullopt when the
  // trees hold another block than `block`, which then finds nothing.
  template <typename Build>
  std::optional<std::shared_lock<std::shared_mutex>>
  lockBuilt(IndexState& index, odb::dbBlock* block, const Build& build);

  void clear();

  // Drops one of the top block's indices after an edit.  Exclusive, so the
  // queries reading it finish first and none after them sees its old entries.
  void invalidate(IndexState& index, const std::function<void()>& clear_trees);
  // Shared by every owner-colour callback; see its definition for why it does
  // not always notify.
  void ownerColorsModified();
  // Shared, so a query keeps a child entry alive while setTopChip() clears the
  // map.  The top entry's is non-owning.
  std::shared_ptr<BlockData> getData(odb::dbBlock* block);
  // The entry of a block outside the top chip, made if missing.  Needs
  // child_block_data_mutex_ held exclusively.
  std::shared_ptr<BlockData>& childData(odb::dbBlock* block);
  // The pool to fan out on.  The copy stays usable if setThreadCount() swaps
  // the pool meanwhile.
  std::shared_ptr<utl::ThreadPool> threadPool() const;

  utl::Logger* logger_;
  // Read by getData() without a lock; written under child_block_data_mutex_.
  std::atomic<odb::dbChip*> top_chip_{nullptr};

  // Fired through notifyModified() (see setOnModified); set at server startup
  // and read on edit and query threads, so guarded by on_modified_mutex_.
  std::function<void()> on_modified_;
  mutable std::mutex on_modified_mutex_;

  // See revision().  Bumped by every edit, undebounced.
  std::atomic_uint64_t revision_{0};

  struct BlockData
  {
    explicit BlockData(odb::dbBlock* block) : block(block) {}

    // The block the indices are built from.  The top entry's changes with
    // setTopChip().
    std::atomic<odb::dbBlock*> block;

    RtreeRect<odb::dbInst*> insts;
    RtreeRect<odb::dbBlockage*> blockages;
    RtreeRect<odb::dbRow*> rows;

    IndexState shapes_index;
    IndexState fills_index;
    IndexState insts_index;
    IndexState blockages_index;
    IndexState obstructions_index;
    IndexState rows_index;

    // The net is used for filter shapes by net type
    LayerMap<RtreeRoutingShapes<odb::dbNet*>> box_shapes;
    // Special net vias may be large multi-cut vias.  It is more efficient
    // to store the dbSBox (ie the via) than all the cuts.  This is
    // particularly true when you have parallel straps like m1 & m2 in asap7.
    LayerMap<RtreeSNetDBoxShapes<odb::dbNet*>> snet_via_shapes;
    LayerMap<RtreeSNetShapes<odb::dbNet*>> snet_shapes;
    LayerMap<RtreeFill> fills;
    LayerMap<RtreeRect<odb::dbObstruction*>> obstructions;

    // Not an index: the latch that debounces the owner-colour overlays, armed
    // by noteOwnerColorsUsed() and disarmed by the first edit after it.
    std::atomic_bool overlay_owners_init{false};

    // See setInstGroups().  Guarded by inst_groups_mutex; the revision is the
    // one the mapping was built against, compared against revision() on read.
    mutable std::shared_mutex inst_groups_mutex;
    std::shared_ptr<const std::vector<uint32_t>> inst_groups;
    uint64_t inst_groups_revision = 0;
  };
  // child_block_data_ is pre-populated in setTopChip().  After that,
  // getData() may still insert entries for blocks reached only via db
  // callbacks (rare but legal).  child_block_data_mutex_ guards the
  // map's structure (insert/clear), not the BlockData inside — those
  // each have their own per-category mutexes.
  mutable std::shared_mutex child_block_data_mutex_;
  odb::PtrMap<odb::dbBlock, std::shared_ptr<BlockData>> child_block_data_;
  BlockData top_block_data_{nullptr};

  // Guards pool_, which setThreadCount() swaps.
  mutable std::mutex pool_mutex_;
  // Last, so it is destroyed first: its threads are joined before the
  // BlockData their tasks write goes away.
  std::shared_ptr<utl::ThreadPool> pool_;
};

}  // namespace web
