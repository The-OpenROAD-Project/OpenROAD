// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2026, The OpenROAD Authors

#include "search.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tile_generator.h"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace web {

namespace {

// One thread means the caller's own: a pool without workers runs each task as
// it is submitted.
size_t poolWorkers(const int threads)
{
  return threads > 1 ? static_cast<size_t>(threads) : 0;
}

// Runs every one of `builds` on `pool` and returns once all have finished.
void runAll(utl::ThreadPool& pool,
            const std::vector<std::function<void()>>& builds)
{
  pool.parallelFor(builds, [](const std::function<void()>& build) { build(); });
}

}  // namespace

Search::Search(utl::Logger* logger, const int threads)
    : logger_(logger),
      pool_(std::make_shared<utl::ThreadPool>(poolWorkers(threads)))
{
}

void Search::setThreadCount(const int threads)
{
  const size_t workers = poolWorkers(threads);
  const std::scoped_lock lock(pool_mutex_);
  if (pool_->threadCount() != workers) {
    pool_ = std::make_shared<utl::ThreadPool>(workers);
  }
}

std::shared_ptr<utl::ThreadPool> Search::threadPool() const
{
  const std::scoped_lock lock(pool_mutex_);
  return pool_;
}

Search::~Search()
{
  if (top_chip_ != nullptr) {
    removeOwner();  // unregister as a callback object
  }
}

void Search::inDbNetDestroy(odb::dbNet* net)
{
  clearShapes();
}

void Search::inDbInstDestroy(odb::dbInst* inst)
{
  if (inst->isPlaced()) {
    clearInsts();
  }
}

void Search::inDbInstSwapMasterAfter(odb::dbInst* inst)
{
  if (inst->isPlaced()) {
    clearInsts();
  }
}

void Search::inDbInstPlacementStatusBefore(odb::dbInst* inst,
                                           const odb::dbPlacementStatus& status)
{
  if (inst->getPlacementStatus().isPlaced() != status.isPlaced()) {
    clearInsts();
  }
}

void Search::inDbPostMoveInst(odb::dbInst* inst)
{
  if (inst->isPlaced()) {
    clearInsts();
  }
}

void Search::inDbBPinCreate(odb::dbBPin* pin)
{
  clearShapes();
}

void Search::inDbBPinDestroy(odb::dbBPin* pin)
{
  clearShapes();
}

void Search::inDbBTermPostConnect(odb::dbBTerm* bterm)
{
  if (!bterm->getBPins().empty()) {
    clearShapes();
  }
}

void Search::inDbBTermPostDisConnect(odb::dbBTerm* bterm, odb::dbNet* net)
{
  if (!bterm->getBPins().empty()) {
    clearShapes();
  }
}

void Search::inDbFillCreate(odb::dbFill* fill)
{
  clearFills();
}

void Search::inDbWireCreate(odb::dbWire* wire)
{
  clearShapes();
}

void Search::inDbWireDestroy(odb::dbWire* wire)
{
  clearShapes();
}

void Search::inDbSWireCreate(odb::dbSWire* wire)
{
  clearShapes();
}

void Search::inDbSWireDestroy(odb::dbSWire* wire)
{
  clearShapes();
}

void Search::inDbSWireAddSBox(odb::dbSBox* box)
{
  clearShapes();
}

void Search::inDbSWireRemoveSBox(odb::dbSBox* box)
{
  clearShapes();
}

void Search::inDbSWirePreDestroySBoxes(odb::dbSWire* wire)
{
  clearShapes();
}

void Search::inDbBlockageCreate(odb::dbBlockage* blockage)
{
  clearBlockages();
}

void Search::inDbBlockageDestroy(odb::dbBlockage* blockage)
{
  clearBlockages();
}

void Search::inDbObstructionCreate(odb::dbObstruction* obs)
{
  clearObstructions();
}

void Search::inDbObstructionDestroy(odb::dbObstruction* obs)
{
  clearObstructions();
}

void Search::inDbBlockSetDieArea(odb::dbBlock* block)
{
  setTopChip(block->getChip());
  // setTopChip only clears/announces on a chip swap; a die-area resize on the
  // unchanged chip still moves the tile bounds, so notify unconditionally.
  notifyModified();
}

void Search::inDbBlockSetCoreArea(odb::dbBlock* block)
{
  notifyModified();
}

void Search::inDbRegionAddBox(odb::dbRegion*, odb::dbBox*)
{
  notifyModified();
}

void Search::inDbRegionDestroy(odb::dbRegion* region)
{
  notifyModified();
}

void Search::inDbRowCreate(odb::dbRow* row)
{
  clearRows();
}

void Search::inDbRowDestroy(odb::dbRow* row)
{
  clearRows();
}

void Search::inDbWirePostModify(odb::dbWire* wire)
{
  clearShapes();
}

void Search::setTopChip(odb::dbChip* chip)
{
  if (!chip) {
    return;
  }
  odb::dbBlock* block = chip->getBlock();
  // Hold the unique lock for the entire reset+repopulate cycle so
  // that shapesReady()/getData() callers from other threads see
  // either the old or the new state, never a partial view.
  std::unique_lock lock(child_block_data_mutex_);
  // Compared under the lock, so two calls never both swap.  The same chip with
  // another block, made or replaced since, is swapped too.
  if (top_chip_ == chip && top_block_data_.block == block) {
    return;
  }
  // Set before clear() counts its edits: a build still seeing the old block
  // then ends invalid.
  top_block_data_.block = block;
  clear();

  if (top_chip_ != nullptr) {
    removeOwner();
  }

  addOwner(block);  // register as a callback object

  // Pre-populate children so the common path through getData() is
  // a lock-free hit.  This covers two distinct hierarchies:
  //   1. dbBlock children of the top block (intra-chip hierarchy).
  //   2. Every dbBlock reachable through dbChipInst (3D-IC /
  //      multi-die hierarchy).  These belong to dbChips other than
  //      top_chip_, so getData() routes them into
  //      child_block_data_ as well.
  if (block) {
    for (auto child : block->getChildren()) {
      childData(child);
    }
  }
  for (const ChipletNode& node : collectChiplets(chip)) {
    if (node.block && node.block != block) {
      childData(node.block);
    }
  }

  top_chip_ = chip;

  // emit newChip(chip);
}

bool Search::shapesReady() const
{
  if (top_block_data_.shapes_index.built.load()) {
    return true;
  }
  // Multi-die designs: check chiplet master blocks too.  Hold the
  // shared lock for the iteration so a concurrent setTopChip() (which
  // holds the unique lock) cannot reshape the map under us.
  std::shared_lock lock(child_block_data_mutex_);
  for (const auto& [block, data] : child_block_data_) {
    if (data->shapes_index.built.load()) {
      return true;
    }
  }
  return false;
}

void Search::setOnModified(std::function<void()> cb)
{
  std::lock_guard lock(on_modified_mutex_);
  on_modified_ = std::move(cb);
}

void Search::notifyModified()
{
  // Bumped here as well as in invalidate() so revision() moves for the edits
  // that call this directly (die/core area, region boxes).  Bumping twice for
  // one edit is harmless: callers only compare it for equality.
  revision_.fetch_add(1, std::memory_order_release);

  std::function<void()> cb;
  {
    std::lock_guard lock(on_modified_mutex_);
    cb = on_modified_;
  }
  if (cb) {
    cb();
  }
}

void Search::invalidate(IndexState& index,
                        const std::function<void()>& clear_trees)
{
  revision_.fetch_add(1, std::memory_order_release);
  // Counted before `built` is read, the reverse of finishBuild(), so one of
  // the two always sees the other.
  index.edits.fetch_add(1);

  // Nothing to drop while the index is invalid, and taking the lock then would
  // make every edit wait for the rebuild in progress.
  if (!index.built) {
    return;
  }
  {
    std::unique_lock lock(index.mutex);
    if (!index.built.exchange(false)) {
      return;
    }
    clear_trees();
  }
  notifyModified();
}

void Search::clear()
{
  child_block_data_.clear();
  clearShapes();
  clearFills();
  clearInsts();
  clearBlockages();
  clearObstructions();
  clearRows();
}

void Search::setInstGroups(
    odb::dbBlock* block,
    std::shared_ptr<const std::vector<uint32_t>> inst_groups,
    const uint64_t built_at_revision)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  std::unique_lock lock(data.inst_groups_mutex);
  data.inst_groups = std::move(inst_groups);
  data.inst_groups_revision = built_at_revision;
}

std::shared_ptr<const std::vector<uint32_t>> Search::instGroups(
    odb::dbBlock* block)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  std::shared_lock lock(data.inst_groups_mutex);
  if (data.inst_groups_revision != revision()) {
    return nullptr;
  }
  return data.inst_groups;
}

void Search::clearShapes()
{
  BlockData& data = top_block_data_;
  invalidate(data.shapes_index, [&data] {
    data.box_shapes.clear();
    data.snet_via_shapes.clear();
    data.snet_shapes.clear();
  });
}

void Search::clearFills()
{
  BlockData& data = top_block_data_;
  invalidate(data.fills_index, [&data] { data.fills.clear(); });
}

void Search::clearInsts()
{
  BlockData& data = top_block_data_;
  invalidate(data.insts_index, [&data] { data.insts.clear(); });
}

void Search::noteOwnerColorsUsed()
{
  top_block_data_.overlay_owners_init = true;
}

// Moves revision() on every edit -- which the cached palettes poll -- but calls
// out only once per render of the overlay, so a cluster tree written one
// addInst at a time does not broadcast once per instance.
void Search::ownerColorsModified()
{
  revision_.fetch_add(1, std::memory_order_release);
  if (top_block_data_.overlay_owners_init.exchange(false)) {
    notifyModified();
  }
}

void Search::inDbInstCreate(odb::dbInst* inst)
{
  // Mirrors inDbInstDestroy: an instance created already placed belongs in the
  // index.  It also joins a module, so the overlay palettes move with it.
  if (inst->isPlaced()) {
    clearInsts();
  }
  ownerColorsModified();
}

void Search::inDbPostInstParentChange(odb::dbInst* /* inst */)
{
  ownerColorsModified();
}

void Search::inDbModuleCreate(odb::dbModule* /* module */)
{
  ownerColorsModified();
}

void Search::inDbModuleDestroy(odb::dbModule* /* module */)
{
  ownerColorsModified();
}

void Search::inDbGroupCreate(odb::dbGroup* /* group */)
{
  ownerColorsModified();
}

void Search::inDbGroupDestroy(odb::dbGroup* /* group */)
{
  ownerColorsModified();
}

void Search::inDbGroupAddInst(odb::dbGroup* /* group */,
                              odb::dbInst* /* inst */)
{
  ownerColorsModified();
}

void Search::inDbGroupRemoveInst(odb::dbGroup* /* group */,
                                 odb::dbInst* /* inst */)
{
  ownerColorsModified();
}

void Search::inDbGroupAddModInst(odb::dbGroup* /* group */,
                                 odb::dbModInst* /* modinst */)
{
  ownerColorsModified();
}

void Search::inDbGroupRemoveModInst(odb::dbGroup* /* group */,
                                    odb::dbModInst* /* modinst */)
{
  ownerColorsModified();
}

void Search::inDbGroupAddGroup(odb::dbGroup* /* group */,
                               odb::dbGroup* /* child */)
{
  ownerColorsModified();
}

void Search::inDbGroupRemoveGroup(odb::dbGroup* /* group */,
                                  odb::dbGroup* /* child */)
{
  ownerColorsModified();
}

void Search::clearBlockages()
{
  BlockData& data = top_block_data_;
  invalidate(data.blockages_index, [&data] { data.blockages.clear(); });
}

void Search::clearObstructions()
{
  BlockData& data = top_block_data_;
  invalidate(data.obstructions_index, [&data] { data.obstructions.clear(); });
}

void Search::clearRows()
{
  BlockData& data = top_block_data_;
  invalidate(data.rows_index, [&data] { data.rows.clear(); });
}

void Search::eagerInit(odb::dbBlock* block)
{
  if (block == nullptr) {
    return;
  }
  const auto t0 = std::chrono::steady_clock::now();

  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;

  // Only builds that never wait on the pool run on it: a pool task blocked on
  // an index lock held by a thread waiting on the pool would deadlock.
  const std::shared_ptr<utl::ThreadPool> pool = threadPool();
  std::array<utl::ThreadPoolFuture<void>, 3> builds{
      pool->submit([this, block, &data] { updateInsts(block, data); }),
      pool->submit([this, block, &data] { updateBlockages(block, data); }),
      pool->submit([this, block, &data] { updateRows(block, data); }),
  };
  try {
    updateShapes(block, data);
    updateFills(block, data);
    updateObstructions(block, data);
  } catch (...) {
    // The builds on the pool still use `data`.
    for (utl::ThreadPoolFuture<void>& done : builds) {
      done.wait();
    }
    throw;
  }
  for (utl::ThreadPoolFuture<void>& done : builds) {
    done.get();
  }

  const auto t1 = std::chrono::steady_clock::now();
  const auto ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
  debugPrint(
      logger_, utl::WEB, "timing", 1, "Search init took {}ms (parallel)", ms);
}

std::shared_ptr<Search::BlockData> Search::getData(odb::dbBlock* block)
{
  // Aliases no owner: the top entry lives as long as this object, so queries
  // on it have no count to touch.
  const auto top = [this] {
    return std::shared_ptr<BlockData>(std::shared_ptr<BlockData>(),
                                      &top_block_data_);
  };
  // Defensive: a null block can reach here if a db callback fires during
  // teardown or before the design is loaded.  Fall back to the top-level
  // entry rather than dereferencing null in getChip().
  if (block == nullptr) {
    return top();
  }
  if (block->getChip() == top_chip_) {
    return top();
  }
  // Common path: setTopChip() pre-populated this entry.  Try a
  // lock-free find under shared lock first; only escalate to a unique
  // lock when we actually need to insert (rare — happens for blocks
  // first touched by a db callback).
  {
    std::shared_lock lock(child_block_data_mutex_);
    auto it = child_block_data_.find(block);
    if (it != child_block_data_.end()) {
      return it->second;
    }
  }
  std::unique_lock lock(child_block_data_mutex_);
  // setTopChip() may have made `block` the top one while this waited.
  if (block->getChip() == top_chip_) {
    return top();
  }
  return childData(block);
}

std::shared_ptr<Search::BlockData>& Search::childData(odb::dbBlock* block)
{
  std::shared_ptr<BlockData>& entry = child_block_data_[block];
  if (!entry) {
    entry = std::make_shared<BlockData>(block);
  }
  return entry;
}

std::optional<uint64_t> Search::beginBuild(const BlockData& data,
                                           IndexState& index,
                                           odb::dbBlock* block)
{
  if (index.built) {
    return std::nullopt;  // already done by another thread
  }
  // Read before the block, which setTopChip() changes before counting edits.
  const uint64_t start = index.edits;
  if (data.block != block) {
    return std::nullopt;
  }
  index.built_from = block;
  return start;
}

void Search::finishBuild(IndexState& index,
                         const uint64_t start,
                         std::unique_lock<std::shared_mutex>& lock,
                         const std::function<void()>& clear_trees)
{
  // Stored before `edits` is read, the reverse of invalidate(), so one of the
  // two always sees the other.
  index.built = true;
  const bool stale = index.edits != start;
  if (stale) {
    index.built = false;
    clear_trees();
  }
  lock.unlock();
  if (stale) {
    notifyModified();
  }
}

template <typename Build>
std::optional<std::shared_lock<std::shared_mutex>>
Search::lockBuilt(IndexState& index, odb::dbBlock* block, const Build& build)
{
  for (;;) {
    const bool building = !index.built;
    if (building) {
      build();
    }
    std::shared_lock lock(index.mutex);
    // Otherwise an edit cleared the index after the check: build it, once.
    if (building || index.built) {
      // The trees are `built_from`'s, or empty.
      if (index.built_from != block) {
        return std::nullopt;
      }
      return lock;
    }
  }
}

void Search::updateShapes(odb::dbBlock* block, BlockData& data)
{
  if (block == nullptr) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(data.shapes_index.mutex);
  const std::optional<uint64_t> start
      = beginBuild(data, data.shapes_index, block);
  if (!start) {
    return;
  }

  const auto t0 = std::chrono::steady_clock::now();

  const auto clear_trees = [&data] {
    data.box_shapes.clear();
    data.snet_via_shapes.clear();
    data.snet_shapes.clear();
  };
  clear_trees();

  // Single pass over all nets to collect both special and routing shapes.
  LayerMap<std::vector<RectValue<SNetValue<odb::dbNet*>>>> snet_shapes;
  LayerMap<std::vector<RectValue<SNetDBoxValue<odb::dbNet*>>>>
      snet_net_via_shapes;
  LayerMap<std::vector<RouteBoxValue<odb::dbNet*>>> net_shapes;

  for (odb::dbNet* net : block->getNets()) {
    addSNet(net, snet_shapes, snet_net_via_shapes);
    addNet(net, net_shapes);
  }

  for (odb::dbBTerm* term : block->getBTerms()) {
    for (odb::dbBPin* pin : term->getBPins()) {
      odb::dbPlacementStatus status = pin->getPlacementStatus();
      if (status == odb::dbPlacementStatus::NONE
          || status == odb::dbPlacementStatus::UNPLACED) {
        continue;
      }
      for (odb::dbBox* box : pin->getBoxes()) {
        if (!box) {
          continue;
        }
        odb::dbTechLayer* layer = box->getTechLayer();
        net_shapes[layer].emplace_back(box->getBox(), kBterm, term->getNet());
      }
    }
  }

  const auto t_collect = std::chrono::steady_clock::now();
  debugPrint(
      logger_,
      utl::WEB,
      "timing",
      1,
      "updateShapes collect took {}ms",
      std::chrono::duration_cast<std::chrono::milliseconds>(t_collect - t0)
          .count());

  // Pre-populate map keys so pool tasks only write to existing entries.
  for (const auto& [layer, _] : snet_shapes) {
    data.snet_shapes[layer];
  }
  for (const auto& [layer, _] : snet_net_via_shapes) {
    data.snet_via_shapes[layer];
  }
  for (const auto& [layer, _] : net_shapes) {
    data.box_shapes[layer];
  }

  // Build R-trees in parallel — one pool task per layer per map.
  std::vector<std::function<void()>> trees;
  for (auto& [layer, layer_shapes] : snet_shapes) {
    trees.emplace_back([&data, layer, &layer_shapes] {
      data.snet_shapes[layer] = RtreeSNetShapes<odb::dbNet*>(
          layer_shapes.begin(), layer_shapes.end());
    });
  }
  for (auto& [layer, layer_shapes] : snet_net_via_shapes) {
    trees.emplace_back([&data, layer, &layer_shapes] {
      data.snet_via_shapes[layer] = RtreeSNetDBoxShapes<odb::dbNet*>(
          layer_shapes.begin(), layer_shapes.end());
    });
  }
  for (auto& [layer, layer_shapes] : net_shapes) {
    trees.emplace_back([&data, layer, &layer_shapes] {
      data.box_shapes[layer] = RtreeRoutingShapes<odb::dbNet*>(
          layer_shapes.begin(), layer_shapes.end());
    });
  }
  runAll(*threadPool(), trees);

  const auto t_rtree = std::chrono::steady_clock::now();

  finishBuild(data.shapes_index, *start, lock, clear_trees);

  const auto rtree_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            t_rtree - t_collect)
                            .count();
  debugPrint(logger_,
             utl::WEB,
             "timing",
             1,
             "updateShapes rtree took {}ms ({} tasks)",
             rtree_ms,
             trees.size());

  const auto total_ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t_rtree - t0)
            .count();
  debugPrint(
      logger_, utl::WEB, "timing", 1, "updateShapes took {}ms", total_ms);
}

void Search::updateFills(odb::dbBlock* block, BlockData& data)
{
  if (block == nullptr) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(data.fills_index.mutex);
  const std::optional<uint64_t> start
      = beginBuild(data, data.fills_index, block);
  if (!start) {
    return;
  }

  const auto t0 = std::chrono::steady_clock::now();

  const auto clear_trees = [&data] { data.fills.clear(); };
  clear_trees();

  LayerMap<std::vector<odb::dbFill*>> fills;
  for (odb::dbFill* fill : block->getFills()) {
    fills[fill->getTechLayer()].push_back(fill);
  }

  // Pre-populate map keys, then build R-trees in parallel.
  for (const auto& [layer, _] : fills) {
    data.fills[layer];
  }
  std::vector<std::function<void()>> trees;
  for (auto& [layer, layer_fill] : fills) {
    trees.emplace_back([&data, layer, &layer_fill] {
      data.fills[layer] = RtreeFill(layer_fill.begin(), layer_fill.end());
    });
  }
  runAll(*threadPool(), trees);

  finishBuild(data.fills_index, *start, lock, clear_trees);

  const auto t1 = std::chrono::steady_clock::now();
  const auto ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
  if (ms > 10) {
    debugPrint(
        logger_, utl::WEB, "search", 1, "Search::updateFills took {}ms", ms);
  }
}

void Search::updateInsts(odb::dbBlock* block, BlockData& data)
{
  if (block == nullptr) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(data.insts_index.mutex);
  const std::optional<uint64_t> start
      = beginBuild(data, data.insts_index, block);
  if (!start) {
    return;
  }

  const auto t0 = std::chrono::steady_clock::now();

  const auto clear_trees = [&data] { data.insts.clear(); };
  clear_trees();

  std::vector<RectValue<odb::dbInst*>> insts;
  for (odb::dbInst* inst : block->getInsts()) {
    if (inst->isPlaced()) {
      insts.emplace_back(inst->getBBox()->getBox(), inst);
    }
  }
  data.insts = RtreeRect<odb::dbInst*>(insts.begin(), insts.end());

  finishBuild(data.insts_index, *start, lock, clear_trees);

  const auto t1 = std::chrono::steady_clock::now();
  const auto ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
  debugPrint(
      logger_, utl::WEB, "search", 1, "Search::updateInsts took {}ms", ms);
}

void Search::updateBlockages(odb::dbBlock* block, BlockData& data)
{
  if (block == nullptr) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(data.blockages_index.mutex);
  const std::optional<uint64_t> start
      = beginBuild(data, data.blockages_index, block);
  if (!start) {
    return;
  }

  const auto t0 = std::chrono::steady_clock::now();

  const auto clear_trees = [&data] { data.blockages.clear(); };
  clear_trees();

  std::vector<RectValue<odb::dbBlockage*>> blockages;
  for (odb::dbBlockage* blockage : block->getBlockages()) {
    if (blockage->isSystemReserved()) {
      continue;
    }
    blockages.emplace_back(blockage->getBBox()->getBox(), blockage);
  }
  data.blockages
      = RtreeRect<odb::dbBlockage*>(blockages.begin(), blockages.end());

  finishBuild(data.blockages_index, *start, lock, clear_trees);

  const auto t1 = std::chrono::steady_clock::now();
  const auto ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
  if (ms > 10) {
    debugPrint(logger_,
               utl::WEB,
               "search",
               1,
               "Search::updateBlockages took {}ms",
               ms);
  }
}

void Search::updateObstructions(odb::dbBlock* block, BlockData& data)
{
  if (block == nullptr) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(data.obstructions_index.mutex);
  const std::optional<uint64_t> start
      = beginBuild(data, data.obstructions_index, block);
  if (!start) {
    return;
  }

  const auto t0 = std::chrono::steady_clock::now();

  const auto clear_trees = [&data] { data.obstructions.clear(); };
  clear_trees();

  LayerMap<std::vector<RectValue<odb::dbObstruction*>>> obstructions;
  for (odb::dbObstruction* obs : block->getObstructions()) {
    if (obs->isSystemReserved()) {
      continue;
    }
    odb::dbBox* bbox = obs->getBBox();
    obstructions[bbox->getTechLayer()].emplace_back(bbox->getBox(), obs);
  }
  // Pre-populate map keys, then build R-trees in parallel.
  for (const auto& [layer, _] : obstructions) {
    data.obstructions[layer];
  }
  std::vector<std::function<void()>> trees;
  for (auto& [layer, layer_obs] : obstructions) {
    trees.emplace_back([&data, layer, &layer_obs] {
      data.obstructions[layer]
          = RtreeRect<odb::dbObstruction*>(layer_obs.begin(), layer_obs.end());
    });
  }
  runAll(*threadPool(), trees);

  finishBuild(data.obstructions_index, *start, lock, clear_trees);

  const auto t1 = std::chrono::steady_clock::now();
  const auto ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
  if (ms > 10) {
    debugPrint(logger_,
               utl::WEB,
               "search",
               1,
               "Search::updateObstructions took {}ms",
               ms);
  }
}

void Search::updateRows(odb::dbBlock* block, BlockData& data)
{
  if (block == nullptr) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(data.rows_index.mutex);
  const std::optional<uint64_t> start
      = beginBuild(data, data.rows_index, block);
  if (!start) {
    return;
  }

  const auto t0 = std::chrono::steady_clock::now();

  const auto clear_trees = [&data] { data.rows.clear(); };
  clear_trees();

  std::vector<RectValue<odb::dbRow*>> rows;
  for (odb::dbRow* row : block->getRows()) {
    rows.emplace_back(row->getBBox(), row);
  }
  data.rows = RtreeRect<odb::dbRow*>(rows.begin(), rows.end());

  finishBuild(data.rows_index, *start, lock, clear_trees);

  const auto t1 = std::chrono::steady_clock::now();
  const auto ms
      = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
  if (ms > 10) {
    debugPrint(
        logger_, utl::WEB, "search", 1, "Search::updateRows took {}ms", ms);
  }
}

void Search::addVia(
    odb::dbNet* net,
    odb::dbShape* shape,
    int x,
    int y,
    LayerMap<std::vector<RouteBoxValue<odb::dbNet*>>>& tree_shapes)
{
  if (shape->getType() == odb::dbShape::TECH_VIA) {
    odb::dbTechVia* via = shape->getTechVia();
    for (odb::dbBox* box : via->getBoxes()) {
      odb::Rect bbox = box->getBox();
      bbox.moveDelta(x, y);
      tree_shapes[box->getTechLayer()].emplace_back(bbox, kVia, net);
    }
  } else {
    odb::dbVia* via = shape->getVia();
    for (odb::dbBox* box : via->getBoxes()) {
      odb::Rect bbox = box->getBox();
      bbox.moveDelta(x, y);
      tree_shapes[box->getTechLayer()].emplace_back(bbox, kVia, net);
    }
  }
}

void Search::addSNet(
    odb::dbNet* net,
    LayerMap<std::vector<RectValue<SNetValue<odb::dbNet*>>>>& net_shapes,
    LayerMap<std::vector<RectValue<SNetDBoxValue<odb::dbNet*>>>>& via_shapes)
{
  for (odb::dbSWire* swire : net->getSWires()) {
    for (odb::dbSBox* box : swire->getWires()) {
      // The sbox bbox is the tree's index in every case, including the
      // octilinear one where the payload polygon is the real shape.
      const odb::Rect bbox = box->getBox();
      if (box->isVia()) {
        odb::dbTechLayer* layer;
        if (auto via = box->getTechVia()) {
          layer = via->getBottomLayer()->getUpperLayer();
        } else {
          auto block_via = box->getBlockVia();
          layer = block_via->getBottomLayer()->getUpperLayer();
        }
        via_shapes[layer].emplace_back(bbox,
                                       SNetDBoxValue<odb::dbNet*>{box, net});
      } else {
        if (box->getDirection() == odb::dbSBox::OCTILINEAR) {
          net_shapes[box->getTechLayer()].emplace_back(
              bbox, SNetValue<odb::dbNet*>{box, box->getOct(), net});
        } else {
          net_shapes[box->getTechLayer()].emplace_back(
              bbox, SNetValue<odb::dbNet*>{box, bbox, net});
        }
      }
    }
  }
}

void Search::addNet(
    odb::dbNet* net,
    LayerMap<std::vector<RouteBoxValue<odb::dbNet*>>>& tree_shapes)
{
  odb::dbWire* wire = net->getWire();

  if (wire == nullptr) {
    return;
  }

  odb::dbWireShapeItr itr;
  odb::dbShape s;

  for (itr.begin(wire); itr.next(s);) {
    if (s.isVia()) {
      addVia(net, &s, itr.prev_x_, itr.prev_y_, tree_shapes);
    } else {
      tree_shapes[s.getTechLayer()].emplace_back(s.getBox(), kWire, net);
    }
  }
}

template <typename T>
class Search::MinSizePredicate
{
 public:
  MinSizePredicate(int min_size) : min_size_(min_size) {}

  // Every Rect-indexed tree stores std::pair<Rect, payload>, so one overload
  // covers insts, obstructions, special-net shapes and special-net vias alike
  // — and reads the box the tree already holds instead of re-deriving it.
  template <typename V>
  bool operator()(const std::pair<odb::Rect, V>& o) const
  {
    return checkBox(o.first);
  }

  bool operator()(const RouteBoxValue<T>& o) const
  {
    return checkBox(std::get<0>(o));
  }

  bool operator()(odb::dbFill* o) const
  {
    odb::Rect fill;
    o->getRect(fill);
    return checkBox(fill);
  }

  bool checkBox(const odb::Rect& box) const
  {
    return box.maxDXDY() >= min_size_;
  }

 private:
  int min_size_;
};

template <typename T>
class Search::PolygonIntersectPredicate
{
 public:
  PolygonIntersectPredicate(const odb::Rect& region) : region_(region) {}

  // Only special-net shapes carry a polygon.  Note this deliberately tests
  // the stored POLYGON, not the pair's bounding Rect — the Rect is the
  // tree's index, the polygon is the actual shape.
  bool operator()(const RectValue<SNetValue<T>>& o) const
  {
    return checkPolygon(std::get<1>(o.second));
  }

  bool checkPolygon(const odb::Polygon& poly) const
  {
    return boost::geometry::intersects(region_, poly);
  }

 private:
  odb::Rect region_;
};

template <typename T>
class Search::MinHeightPredicate
{
 public:
  MinHeightPredicate(int min_height) : min_height_(min_height) {}

  // Instances, blockages and rows all live in RectValue trees; the stored
  // Rect is read directly rather than re-derived from ODB.
  template <typename V>
  bool operator()(const std::pair<odb::Rect, V>& o) const
  {
    return checkBox(o.first);
  }

  bool checkBox(const odb::Rect& box) const { return box.dy() >= min_height_; }

 private:
  int min_height_;
};

// Eagerly collect shape search results under a shared_lock so we don't
// hold a lazy iterator into an R-tree that another thread may rebuild.
// Mirrors the pattern used by searchInsts / searchFills.

// Grow `acc` by the bounds of `tree`.  An rtree keeps its bounds up to date as
// it is built, so this is O(1) however many shapes it holds.
template <typename Tree>
static void mergeTreeBounds(const Tree& tree, std::optional<odb::Rect>& acc)
{
  if (tree.empty()) {
    return;
  }
  const auto b = tree.bounds();
  const odb::Rect r(boost::geometry::get<boost::geometry::min_corner, 0>(b),
                    boost::geometry::get<boost::geometry::min_corner, 1>(b),
                    boost::geometry::get<boost::geometry::max_corner, 0>(b),
                    boost::geometry::get<boost::geometry::max_corner, 1>(b));
  if (acc) {
    acc->merge(r);
  } else {
    acc = r;
  }
}

template <typename LayerTrees>
static void mergeLayerTreeBounds(const LayerTrees& trees,
                                 odb::dbTechLayer* layer,
                                 std::optional<odb::Rect>& acc)
{
  const auto it = trees.find(layer);
  if (it != trees.end()) {
    mergeTreeBounds(it->second, acc);
  }
}

std::optional<odb::Rect> Search::shapeBounds(odb::dbBlock* block,
                                             odb::dbTechLayer* layer)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.shapes_index, block, [&] { updateShapes(block, data); });
  if (!lock) {
    return {};
  }

  std::optional<odb::Rect> bounds;
  mergeLayerTreeBounds(data.box_shapes, layer, bounds);
  mergeLayerTreeBounds(data.snet_shapes, layer, bounds);
  mergeLayerTreeBounds(data.snet_via_shapes, layer, bounds);
  return bounds;
}

std::optional<odb::Rect> Search::fillBounds(odb::dbBlock* block,
                                            odb::dbTechLayer* layer)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.fills_index, block, [&] { updateFills(block, data); });
  if (!lock) {
    return {};
  }

  std::optional<odb::Rect> bounds;
  mergeLayerTreeBounds(data.fills, layer, bounds);
  return bounds;
}

std::optional<odb::Rect> Search::obstructionBounds(odb::dbBlock* block,
                                                   odb::dbTechLayer* layer)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock = lockBuilt(
      data.obstructions_index, block, [&] { updateObstructions(block, data); });
  if (!lock) {
    return {};
  }

  std::optional<odb::Rect> bounds;
  mergeLayerTreeBounds(data.obstructions, layer, bounds);
  return bounds;
}

std::optional<odb::Rect> Search::snetViaBounds(odb::dbBlock* block,
                                               odb::dbTechLayer* layer)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.shapes_index, block, [&] { updateShapes(block, data); });
  if (!lock) {
    return {};
  }

  std::optional<odb::Rect> bounds;
  mergeLayerTreeBounds(data.snet_via_shapes, layer, bounds);
  return bounds;
}

std::optional<odb::Rect> Search::instBounds(odb::dbBlock* block)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.insts_index, block, [&] { updateInsts(block, data); });
  if (!lock) {
    return {};
  }

  std::optional<odb::Rect> bounds;
  mergeTreeBounds(data.insts, bounds);
  return bounds;
}

Search::RoutingRange Search::searchBoxShapes(odb::dbBlock* block,
                                             odb::dbTechLayer* layer,
                                             int x_lo,
                                             int y_lo,
                                             int x_hi,
                                             int y_hi,
                                             int min_size)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.shapes_index, block, [&] { updateShapes(block, data); });
  if (!lock) {
    return {};
  }

  auto it = data.box_shapes.find(layer);
  if (it == data.box_shapes.end()) {
    return {};
  }

  auto& rtree = it->second;
  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  RoutingRange results;
  if (min_size > 0) {
    for (auto qi = rtree.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(MinSizePredicate<odb::dbNet*>(min_size)));
         qi != rtree.qend();
         ++qi) {
      results.push_back(*qi);
    }
  } else {
    for (auto qi = rtree.qbegin(bgi::intersects(query)); qi != rtree.qend();
         ++qi) {
      results.push_back(*qi);
    }
  }
  return results;
}

Search::SNetSBoxRange Search::searchSNetViaShapes(odb::dbBlock* block,
                                                  odb::dbTechLayer* layer,
                                                  int x_lo,
                                                  int y_lo,
                                                  int x_hi,
                                                  int y_hi,
                                                  int min_size)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.shapes_index, block, [&] { updateShapes(block, data); });
  if (!lock) {
    return {};
  }

  auto it = data.snet_via_shapes.find(layer);
  if (it == data.snet_via_shapes.end()) {
    return {};
  }

  auto& rtree = it->second;
  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  SNetSBoxRange results;
  if (min_size > 0) {
    for (auto qi = rtree.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(MinSizePredicate<odb::dbNet*>(min_size)));
         qi != rtree.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  } else {
    for (auto qi = rtree.qbegin(bgi::intersects(query)); qi != rtree.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  }
  return results;
}

Search::SNetShapeRange Search::searchSNetShapes(odb::dbBlock* block,
                                                odb::dbTechLayer* layer,
                                                int x_lo,
                                                int y_lo,
                                                int x_hi,
                                                int y_hi,
                                                int min_size)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.shapes_index, block, [&] { updateShapes(block, data); });
  if (!lock) {
    return {};
  }

  auto it = data.snet_shapes.find(layer);
  if (it == data.snet_shapes.end()) {
    return {};
  }

  auto& rtree = it->second;
  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  SNetShapeRange results;
  if (min_size > 0) {
    for (auto qi = rtree.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(MinSizePredicate<odb::dbNet*>(min_size))
             && bgi::satisfies(PolygonIntersectPredicate<odb::dbNet*>(query)));
         qi != rtree.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  } else {
    for (auto qi = rtree.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(PolygonIntersectPredicate<odb::dbNet*>(query)));
         qi != rtree.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  }
  return results;
}

Search::FillRange Search::searchFills(odb::dbBlock* block,
                                      odb::dbTechLayer* layer,
                                      int x_lo,
                                      int y_lo,
                                      int x_hi,
                                      int y_hi,
                                      int min_size)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.fills_index, block, [&] { updateFills(block, data); });
  if (!lock) {
    return {};
  }

  auto it = data.fills.find(layer);
  if (it == data.fills.end()) {
    return FillRange();
  }

  auto& rtree = it->second;
  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  FillRange results;
  if (min_size > 0) {
    for (auto qit = rtree.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(MinSizePredicate<odb::dbFill*>(min_size)));
         qit != rtree.qend();
         ++qit) {
      results.push_back(*qit);
    }
  } else {
    for (auto qit = rtree.qbegin(bgi::intersects(query)); qit != rtree.qend();
         ++qit) {
      results.push_back(*qit);
    }
  }
  return results;
}

Search::InstRange Search::searchInsts(odb::dbBlock* block,
                                      int x_lo,
                                      int y_lo,
                                      int x_hi,
                                      int y_hi,
                                      int min_height)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.insts_index, block, [&] { updateInsts(block, data); });
  if (!lock) {
    return {};
  }

  // Eagerly collect results so we don't hold a lazy iterator into the
  // R-tree — another thread may rebuild it (via ODB callbacks from the
  // placer) between the query and the caller's iteration.
  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  InstRange results;
  if (min_height > 0) {
    for (auto it = data.insts.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(MinHeightPredicate<odb::dbInst*>(min_height)));
         it != data.insts.qend();
         ++it) {
      results.push_back(it->second);
    }
  } else {
    for (auto it = data.insts.qbegin(bgi::intersects(query));
         it != data.insts.qend();
         ++it) {
      results.push_back(it->second);
    }
  }
  return results;
}

Search::BlockageRange Search::searchBlockages(odb::dbBlock* block,
                                              int x_lo,
                                              int y_lo,
                                              int x_hi,
                                              int y_hi,
                                              int min_height)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock = lockBuilt(
      data.blockages_index, block, [&] { updateBlockages(block, data); });
  if (!lock) {
    return {};
  }

  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  BlockageRange results;
  if (min_height > 0) {
    for (auto qi = data.blockages.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(
                 MinHeightPredicate<odb::dbBlockage*>(min_height)));
         qi != data.blockages.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  } else {
    for (auto qi = data.blockages.qbegin(bgi::intersects(query));
         qi != data.blockages.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  }
  return results;
}

Search::ObstructionRange Search::searchObstructions(odb::dbBlock* block,
                                                    odb::dbTechLayer* layer,
                                                    int x_lo,
                                                    int y_lo,
                                                    int x_hi,
                                                    int y_hi,
                                                    int min_size)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock = lockBuilt(
      data.obstructions_index, block, [&] { updateObstructions(block, data); });
  if (!lock) {
    return {};
  }

  auto it = data.obstructions.find(layer);
  if (it == data.obstructions.end()) {
    return {};
  }

  auto& rtree = it->second;
  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  ObstructionRange results;
  if (min_size > 0) {
    for (auto qi
         = rtree.qbegin(bgi::intersects(query)
                        && bgi::satisfies(
                            MinSizePredicate<odb::dbObstruction*>(min_size)));
         qi != rtree.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  } else {
    for (auto qi = rtree.qbegin(bgi::intersects(query)); qi != rtree.qend();
         ++qi) {
      results.push_back(qi->second);
    }
  }
  return results;
}

Search::RowRange Search::searchRows(odb::dbBlock* block,
                                    int x_lo,
                                    int y_lo,
                                    int x_hi,
                                    int y_hi,
                                    int min_height)
{
  const std::shared_ptr<BlockData> entry = getData(block);
  BlockData& data = *entry;
  const auto lock
      = lockBuilt(data.rows_index, block, [&] { updateRows(block, data); });
  if (!lock) {
    return {};
  }

  const odb::Rect query(x_lo, y_lo, x_hi, y_hi);
  RowRange results;
  if (min_height > 0) {
    for (auto qi = data.rows.qbegin(
             bgi::intersects(query)
             && bgi::satisfies(MinHeightPredicate<odb::dbRow*>(min_height)));
         qi != data.rows.qend();
         ++qi) {
      results.push_back(*qi);
    }
  } else {
    for (auto qi = data.rows.qbegin(bgi::intersects(query));
         qi != data.rows.qend();
         ++qi) {
      results.push_back(*qi);
    }
  }
  return results;
}

// ─── Snap (nearest edge search) ─────────────────────────────────────────────

namespace {

using Edge = std::pair<odb::Point, odb::Point>;

int edgeToPointDistance(const odb::Point& pt, const Edge& edge)
{
  using BPoint = boost::geometry::model::d2::point_xy<int>;
  using BLine = boost::geometry::model::linestring<BPoint>;

  const BPoint bpt(pt.x(), pt.y());
  BLine bline;
  bline.push_back(BPoint(edge.first.x(), edge.first.y()));
  bline.push_back(BPoint(edge.second.x(), edge.second.y()));

  return static_cast<int>(boost::geometry::distance(bpt, bline));
}

// Prefer shorter edges when distances are equal.
bool isShorterEdge(const Edge& lhs, const Edge& rhs)
{
  const int64_t lhs_len = static_cast<int64_t>(lhs.first.x() - lhs.second.x())
                              * (lhs.first.x() - lhs.second.x())
                          + static_cast<int64_t>(lhs.first.y() - lhs.second.y())
                                * (lhs.first.y() - lhs.second.y());
  const int64_t rhs_len = static_cast<int64_t>(rhs.first.x() - rhs.second.x())
                              * (rhs.first.x() - rhs.second.x())
                          + static_cast<int64_t>(rhs.first.y() - rhs.second.y())
                                * (rhs.first.y() - rhs.second.y());
  return lhs_len < rhs_len;
}

}  // namespace

Search::SnapResult Search::searchNearestEdge(
    odb::dbBlock* block,
    odb::Point pt,
    int search_radius,
    int point_snap_threshold,
    bool horizontal,
    bool vertical,
    const TileVisibility& vis,
    const std::set<std::string>& visible_layers)
{
  if (!block) {
    return {};
  }

  Edge closest_edge;
  int edge_distance = std::numeric_limits<int>::max();

  auto check_rect = [&](const odb::Rect& rect) {
    const odb::Point ll(rect.xMin(), rect.yMin());
    const odb::Point lr(rect.xMax(), rect.yMin());
    const odb::Point ul(rect.xMin(), rect.yMax());
    const odb::Point ur(rect.xMax(), rect.yMax());

    auto try_edge = [&](const Edge& e) {
      const int dist = edgeToPointDistance(pt, e);
      if (dist < edge_distance
          || (dist == edge_distance && isShorterEdge(e, closest_edge))) {
        edge_distance = dist;
        closest_edge = e;
      }
    };

    if (horizontal) {
      try_edge({ul, ur});  // top
      try_edge({ll, lr});  // bottom
    }
    if (vertical) {
      try_edge({ll, ul});  // left
      try_edge({lr, ur});  // right
    }
  };

  // Build directional search box.
  odb::Rect search_box;
  if (horizontal && !vertical) {
    search_box = odb::Rect(
        pt.x(), pt.y() - search_radius, pt.x(), pt.y() + search_radius);
  } else if (vertical && !horizontal) {
    search_box = odb::Rect(
        pt.x() - search_radius, pt.y(), pt.x() + search_radius, pt.y());
  } else {
    search_box = odb::Rect(pt.x() - search_radius,
                           pt.y() - search_radius,
                           pt.x() + search_radius,
                           pt.y() + search_radius);
  }

  // Die area.
  check_rect(block->getDieArea());

  // Instances.
  for (auto* inst : searchInsts(block,
                                search_box.xMin(),
                                search_box.yMin(),
                                search_box.xMax(),
                                search_box.yMax())) {
    if (vis.isInstVisible(inst, nullptr)) {
      check_rect(inst->getBBox()->getBox());
    }
  }

  // Layer-based shapes.
  odb::dbTech* tech = block->getTech();
  if (tech) {
    for (auto* layer : tech->getLayers()) {
      if (!visible_layers.contains(layer->getName())) {
        continue;
      }

      // Routing shapes (wires, vias, bterms).
      if (vis.routing || vis.pins) {
        for (const auto& [box, type, net] :
             searchBoxShapes(block,
                             layer,
                             search_box.xMin(),
                             search_box.yMin(),
                             search_box.xMax(),
                             search_box.yMax())) {
          if (type == kWire && !(vis.routing && vis.routing_segments)) {
            continue;
          }
          if (type == kVia && !(vis.routing && vis.routing_vias)) {
            continue;
          }
          if (!vis.pins && type == kBterm) {
            continue;
          }
          if (vis.isNetVisible(net)) {
            check_rect(box);
          }
        }
      }

      // Special net shapes (segments).
      if (vis.special_nets && vis.srouting_segments) {
        for (const auto& [sbox, poly, net] :
             searchSNetShapes(block,
                              layer,
                              search_box.xMin(),
                              search_box.yMin(),
                              search_box.xMax(),
                              search_box.yMax())) {
          if (vis.isNetVisible(net)) {
            check_rect(sbox->getBox());
          }
        }
      }

      // Special net vias.
      if (vis.special_nets && vis.srouting_vias) {
        for (const auto& [sbox, net] : searchSNetViaShapes(block,
                                                           layer,
                                                           search_box.xMin(),
                                                           search_box.yMin(),
                                                           search_box.xMax(),
                                                           search_box.yMax())) {
          if (vis.isNetVisible(net)) {
            check_rect(sbox->getBox());
          }
        }
      }

      // Fills.
      for (auto* fill : searchFills(block,
                                    layer,
                                    search_box.xMin(),
                                    search_box.yMin(),
                                    search_box.xMax(),
                                    search_box.yMax())) {
        odb::Rect fill_rect;
        fill->getRect(fill_rect);
        check_rect(fill_rect);
      }

      // Obstructions.
      if (vis.routing_obstructions) {
        for (auto* obs : searchObstructions(block,
                                            layer,
                                            search_box.xMin(),
                                            search_box.yMin(),
                                            search_box.xMax(),
                                            search_box.yMax())) {
          check_rect(obs->getBBox()->getBox());
        }
      }
    }
  }

  // Blockages.
  if (vis.placement_blockages) {
    for (auto* blk : searchBlockages(block,
                                     search_box.xMin(),
                                     search_box.yMin(),
                                     search_box.xMax(),
                                     search_box.yMax())) {
      check_rect(blk->getBBox()->getBox());
    }
  }

  // Rows.
  if (vis.rows) {
    for (const auto& [row_rect, row] : searchRows(block,
                                                  search_box.xMin(),
                                                  search_box.yMin(),
                                                  search_box.xMax(),
                                                  search_box.yMax())) {
      check_rect(row_rect);
    }
  }

  if (edge_distance == std::numeric_limits<int>::max()) {
    return {};
  }

  // Point snap: if cursor is close to an endpoint or midpoint, snap to it.
  const std::array<odb::Point, 3> snap_points
      = {closest_edge.first,
         odb::Point((closest_edge.first.x() + closest_edge.second.x()) / 2,
                    (closest_edge.first.y() + closest_edge.second.y()) / 2),
         closest_edge.second};

  for (const auto& snap_pt : snap_points) {
    if (std::abs(snap_pt.x() - pt.x()) < point_snap_threshold
        && std::abs(snap_pt.y() - pt.y()) < point_snap_threshold) {
      closest_edge.first = snap_pt;
      closest_edge.second = snap_pt;
      break;
    }
  }

  SnapResult result;
  result.edge = closest_edge;
  result.distance = edge_distance;
  result.found = true;
  return result;
}

}  // namespace web
