// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "rsz/PlacementDensityGrid.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "boost/polygon/polygon.hpp"  // NOLINT(misc-include-cleaner) Boost polygon headers require a specific include order.
#include "boost/polygon/polygon_90_set_data.hpp"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "utl/Logger.h"

namespace rsz {

using odb::dbBlock;
using odb::dbBlockage;
using odb::dbBox;
using odb::dbInst;
using odb::dbMaster;
using odb::dbPlacementStatus;
using odb::dbRow;
using odb::Point;
using odb::Rect;

namespace {

// Whether the heat map, with its default settings, counts a placed instance
// of master: all but fillers, pads and covers.
bool countsMaster(dbMaster* master)
{
  return !master->isFiller() && !master->isPad() && !master->isCover();
}

// Later steps, such as timing repair, may place cells in a soft halo.
bool hasHardHalo(dbInst* inst)
{
  const dbBox* halo = inst->getHalo();
  return halo != nullptr && !halo->isSoft();
}

// Whether the blocked area depends on inst, of master: a hard halo adds to
// it, and the area under a macro, or under an instance with a hard halo, is
// left out of it, since that is instance area.
bool shapesBlockedArea(dbInst* inst, dbMaster* master)
{
  return master->isBlock() || hasHardHalo(inst);
}

// The halo around box, the box of inst.
Rect haloRect(dbInst* inst, const Rect& box)
{
  // The halo's widths to the left, bottom, right and top.
  const Rect halo = inst->getTransformedHalo();
  return {box.xMin() - halo.xMin(),
          box.yMin() - halo.yMin(),
          box.xMax() + halo.xMax(),
          box.yMax() + halo.yMax()};
}

// The last line at or below coord, of lines through origin every step.
int lineAtOrBelow(const int coord, const int origin, const int step)
{
  const int64_t offset = (int64_t{coord} - origin) % step;
  return static_cast<int>(coord - (offset < 0 ? offset + step : offset));
}

}  // namespace

PlacementDensityGrid::PlacementDensityGrid(dbBlock* block, utl::Logger* logger)
    : block_(block),
      logger_(logger),
      requested_bin_width_(0),
      requested_bin_height_(0)
{
  addOwner(block_);
}

PlacementDensityGrid::PlacementDensityGrid(dbBlock* block,
                                           utl::Logger* logger,
                                           const Point& origin,
                                           const int bin_width,
                                           const int bin_height)
    : block_(block),
      logger_(logger),
      requested_origin_(origin),
      requested_bin_width_(std::max(bin_width, 1)),
      requested_bin_height_(std::max(bin_height, 1))
{
  addOwner(block_);
}

void PlacementDensityGrid::ensureBuilt()
{
  // The router sizes its gcells from the routing layers, and odb has no
  // callback for a change to them.
  if (requested_bin_width_ == 0
      && block_->getMaxRoutingLayer() != max_routing_layer_) {
    stale_ = true;
  }
  if (stale_) {
    build();
    stale_ = false;
  }
}

PlacementDensity PlacementDensityGrid::getDensity(const Point& point) const
{
  return getDensity(cellHolding(point));
}

void PlacementDensityGrid::checkBuilt() const
{
  if (stale_) {
    logger_->error(utl::RSZ,
                   3218,
                   "The placement density grid is out of date; ensureBuilt() "
                   "must bring it up to date before a query.");
  }
}

PlacementDensity PlacementDensityGrid::getDensity(const Rect& region) const
{
  checkBuilt();

  PlacementDensity density;
  if (occupied_area_.empty() || !region.overlaps(core_)) {
    return density;
  }
  const Rect inside = region.intersect(core_);
  density.region_area = inside.area();
  if (density.region_area == 0) {
    return density;
  }
  density.instance_area = sumBins(occupied_area_, inside);
  if (!blocked_area_.empty()) {
    density.blocked_area = sumBins(blocked_area_, inside);
  }
  return density;
}

bool PlacementDensityGrid::isFree(const Rect& region) const
{
  checkBuilt();

  if (occupied_area_.empty() || region.area() == 0 || !core_.contains(region)) {
    return false;
  }
  // Rect::overlaps() takes a shared edge for no overlap, so a cell may abut
  // its neighbors.
  const BinRange range = binsCovering(region);
  for (int y = range.y_lo; y <= range.y_hi; y++) {
    for (int x = range.x_lo; x <= range.x_hi; x++) {
      const size_t bin = binIndex(x, y);
      for (const uint32_t inst_id : bin_insts_[bin]) {
        if (inst_boxes_[inst_id].overlaps(region)) {
          return false;
        }
      }
      if (blocked_begin_.empty()) {
        continue;
      }
      for (uint32_t i = blocked_begin_[bin]; i < blocked_begin_[bin + 1]; i++) {
        if (blocked_rects_[i].overlaps(region)) {
          return false;
        }
      }
    }
  }
  return true;
}

double PlacementDensityGrid::sumBins(const std::vector<int64_t>& bins,
                                     const Rect& region) const
{
  // Only the bins on the edges of the region can be partly inside it.
  const BinRange range = binsCovering(region);
  const auto x_share = [&](const int x) {
    const Rect bin = getBinRect(x, range.y_lo);
    return static_cast<double>(std::min(bin.xMax(), region.xMax())
                               - std::max(bin.xMin(), region.xMin()))
           / bin.dx();
  };
  const auto y_share = [&](const int y) {
    const Rect bin = getBinRect(range.x_lo, y);
    return static_cast<double>(std::min(bin.yMax(), region.yMax())
                               - std::max(bin.yMin(), region.yMin()))
           / bin.dy();
  };
  const double lo_x_share = x_share(range.x_lo);
  const double hi_x_share = x_share(range.x_hi);

  double sum = 0;
  for (int y = range.y_lo; y <= range.y_hi; y++) {
    const int64_t* row = &bins[binIndex(0, y)];
    double row_sum = lo_x_share * static_cast<double>(row[range.x_lo]);
    if (range.x_hi > range.x_lo) {
      int64_t whole = 0;
      for (int x = range.x_lo + 1; x < range.x_hi; x++) {
        whole += row[x];
      }
      row_sum += static_cast<double>(whole)
                 + (hi_x_share * static_cast<double>(row[range.x_hi]));
    }
    const bool edge = y == range.y_lo || y == range.y_hi;
    sum += edge ? y_share(y) * row_sum : row_sum;
  }
  return sum;
}

Rect PlacementDensityGrid::getBinRect(const int x, const int y) const
{
  const int64_t lx = bin_origin_.x() + (static_cast<int64_t>(x) * bin_width_);
  const int64_t ly = bin_origin_.y() + (static_cast<int64_t>(y) * bin_height_);
  return Rect(
      static_cast<int>(std::max<int64_t>(lx, core_.xMin())),
      static_cast<int>(std::max<int64_t>(ly, core_.yMin())),
      static_cast<int>(std::min<int64_t>(lx + bin_width_, core_.xMax())),
      static_cast<int>(std::min<int64_t>(ly + bin_height_, core_.yMax())));
}

PlacementDensityGrid::BinRange PlacementDensityGrid::binsCovering(
    const Rect& rect) const
{
  // The upper edges are exclusive: a rect ending on a bin boundary does not
  // reach into the next bin.
  return {
      .x_lo = (rect.xMin() - bin_origin_.x()) / bin_width_,
      .y_lo = (rect.yMin() - bin_origin_.y()) / bin_height_,
      .x_hi = (rect.xMax() - 1 - bin_origin_.x()) / bin_width_,
      .y_hi = (rect.yMax() - 1 - bin_origin_.y()) / bin_height_,
  };
}

Rect PlacementDensityGrid::cellHolding(const Point& point) const
{
  if (requested_bin_width_ != 0) {
    const int x = lineAtOrBelow(point.x(), requested_origin_.x(), bin_width_);
    const int y = lineAtOrBelow(point.y(), requested_origin_.y(), bin_height_);
    return {x, y, x + bin_width_, y + bin_height_};
  }
  // As the router lays out its gcells: as many whole tiles as fit across the
  // die, at least one, with the last one stretched to the die's edge.
  const auto span = [](const int coord,
                       const int lo,
                       const int hi,
                       const int tile) -> std::pair<int, int> {
    const int count = std::max(1, (hi - lo) / tile);
    const auto index = static_cast<int>(
        std::clamp<int64_t>((int64_t{coord} - lo) / tile, 0, count - 1));
    const int start = lo + (index * tile);
    return {start, index == count - 1 ? hi : start + tile};
  };
  const auto [x_lo, x_hi]
      = span(point.x(), die_.xMin(), die_.xMax(), bin_width_);
  const auto [y_lo, y_hi]
      = span(point.y(), die_.yMin(), die_.yMax(), bin_height_);
  return {x_lo, y_lo, x_hi, y_hi};
}

void PlacementDensityGrid::build()
{
  max_routing_layer_ = block_->getMaxRoutingLayer();
  die_ = block_->getDieArea();
  core_ = block_->getCoreArea();
  bin_count_x_ = 0;
  bin_count_y_ = 0;
  occupied_area_.clear();
  blocked_area_.clear();
  inst_boxes_.clear();
  bin_insts_.clear();
  blocked_begin_.clear();
  blocked_rects_.clear();
  if (core_.dx() <= 0 || core_.dy() <= 0) {
    return;
  }

  Point origin = requested_origin_;
  bin_width_ = requested_bin_width_;
  bin_height_ = requested_bin_height_;
  if (bin_width_ == 0) {
    // As the global router lays out its gcells.
    origin = die_.ll();
    bin_width_ = block_->getGCellTileSize();
    bin_height_ = bin_width_;
  }
  bin_origin_ = Point(lineAtOrBelow(core_.xMin(), origin.x(), bin_width_),
                      lineAtOrBelow(core_.yMin(), origin.y(), bin_height_));
  bin_count_x_ = static_cast<int>(
      (int64_t{core_.xMax()} - bin_origin_.x() + bin_width_ - 1) / bin_width_);
  bin_count_y_ = static_cast<int>(
      (int64_t{core_.yMax()} - bin_origin_.y() + bin_height_ - 1)
      / bin_height_);
  occupied_area_.assign(static_cast<size_t>(bin_count_x_) * bin_count_y_, 0);
  bin_insts_.resize(occupied_area_.size());

  // Room for every instance id, and some to spare for the ones to come.
  const size_t inst_count = block_->getInsts().size();
  inst_boxes_.reserve(inst_count + (inst_count / 8) + 1);
  std::vector<Rect> halos;
  std::vector<Rect> own_areas;
  for (dbInst* inst : block_->getInsts()) {
    const dbPlacementStatus status = inst->getPlacementStatus();
    if (!status.isPlaced()) {
      continue;
    }
    dbMaster* master = inst->getMaster();
    updateInst(inst, master, status);
    if (!shapesBlockedArea(inst, master)) {
      continue;
    }
    const Rect box = inst->getBBox()->getBox();
    if (hasHardHalo(inst)) {
      halos.push_back(haloRect(inst, box));
    }
    if (countsMaster(master)) {
      own_areas.push_back(box);
    }
  }
  buildBlockedArea(halos, own_areas);
}

void PlacementDensityGrid::buildBlockedArea(const std::vector<Rect>& halos,
                                            const std::vector<Rect>& own_areas)
{
  using boost::polygon::operators::operator+=;
  using boost::polygon::operators::operator-=;

  // Pad rows hold IO cells, not standard cells.
  std::vector<Rect> rows;
  for (dbRow* row : block_->getRows()) {
    if (row->getSite()->getClass() != odb::dbSiteClass::PAD) {
      rows.push_back(row->getBBox());
    }
  }
  std::vector<Rect> blocking;
  for (const Rect& halo : halos) {
    if (halo.overlaps(core_)) {
      blocking.push_back(halo.intersect(core_));
    }
  }
  for (dbBlockage* blockage : block_->getBlockages()) {
    const Rect box = blockage->getBBox()->getBox();
    if (!blockage->isSoft() && box.overlaps(core_)) {
      blocking.push_back(box.intersect(core_));
    }
  }

  namespace geom = odb::geom;
  geom::BoostPolygon90Set blocked = geom::toPolygonSet90(core_);
  blocked -= geom::toPolygonSet90(rows);
  blocked += geom::toPolygonSet90(blocking);
  blocked -= geom::toPolygonSet90(own_areas);
  const std::vector<Rect> blocked_rects = geom::extractRectangles(blocked);
  if (blocked_rects.empty()) {
    return;
  }
  blocked_area_.assign(occupied_area_.size(), 0);
  // The rects do not overlap, so no area counts twice.
  for (const Rect& rect : blocked_rects) {
    addBox(blocked_area_, rect, 1);
  }
  fileBlockedRects(blocked_rects);
}

void PlacementDensityGrid::fileBlockedRects(const std::vector<Rect>& rects)
{
  // The pieces of rects, bin by bin, counted on a first pass and placed on a
  // second.
  const auto for_each_piece = [&](const auto& visit) {
    for (const Rect& rect : rects) {
      const BinRange range = binsCovering(rect);
      for (int y = range.y_lo; y <= range.y_hi; y++) {
        for (int x = range.x_lo; x <= range.x_hi; x++) {
          visit(binIndex(x, y), rect.intersect(getBinRect(x, y)));
        }
      }
    }
  };
  blocked_begin_.assign(occupied_area_.size() + 1, 0);
  for_each_piece(
      [this](const size_t bin, const Rect&) { blocked_begin_[bin + 1]++; });
  for (size_t bin = 1; bin < blocked_begin_.size(); bin++) {
    blocked_begin_[bin] += blocked_begin_[bin - 1];
  }
  blocked_rects_.resize(blocked_begin_.back());
  std::vector<uint32_t> next(blocked_begin_.begin(), blocked_begin_.end() - 1);
  for_each_piece([&](const size_t bin, const Rect& piece) {
    blocked_rects_[next[bin]++] = piece;
  });
}

void PlacementDensityGrid::instEdited(dbInst* inst,
                                      const dbPlacementStatus& status)
{
  // While stale_ is set, the coming build reads every instance afresh, so
  // there is nothing to keep up to date.
  if (stale_) {
    return;
  }
  dbMaster* master = inst->getMaster();
  if (shapesBlockedArea(inst, master)) {
    stale_ = true;
    return;
  }
  updateInst(inst, master, status);
}

void PlacementDensityGrid::updateInst(dbInst* inst,
                                      dbMaster* master,
                                      const dbPlacementStatus& status)
{
  if (occupied_area_.empty()) {
    return;
  }
  const uint32_t id = inst->getId();
  // Take back what the instance added, from the box recorded then.
  if (id < inst_boxes_.size()) {
    Rect& added = inst_boxes_[id];
    addBox(occupied_area_, added, -1);
    listInst(id, added, -1);
    added = Rect();
  }
  if (status.isPlaced() && countsMaster(master)) {
    Rect& added = recordFor(id);
    added = inst->getBBox()->getBox();
    addBox(occupied_area_, added, 1);
    listInst(id, added, 1);
  }
}

void PlacementDensityGrid::listInst(const uint32_t inst_id,
                                    const Rect& box,
                                    const int sign)
{
  // As addBox() skips them.
  if (box.area() == 0 || !box.overlaps(core_)) {
    return;
  }
  const BinRange range = binsCovering(box.intersect(core_));
  for (int y = range.y_lo; y <= range.y_hi; y++) {
    for (int x = range.x_lo; x <= range.x_hi; x++) {
      std::vector<uint32_t>& ids = bin_insts_[binIndex(x, y)];
      if (sign > 0) {
        ids.push_back(inst_id);
        continue;
      }
      // The order means nothing, so the last id fills the hole.
      const auto it = std::ranges::find(ids, inst_id);
      if (it != ids.end()) {
        *it = ids.back();
        ids.pop_back();
      }
    }
  }
}

void PlacementDensityGrid::addBox(std::vector<int64_t>& bins,
                                  const Rect& box,
                                  const int sign)
{
  // Off the core, an instance is recorded but adds nothing.
  if (box.area() == 0 || !box.overlaps(core_)) {
    return;
  }
  const Rect inside = box.intersect(core_);
  const BinRange range = binsCovering(inside);
  for (int y = range.y_lo; y <= range.y_hi; y++) {
    for (int x = range.x_lo; x <= range.x_hi; x++) {
      bins[binIndex(x, y)] += sign * inside.intersect(getBinRect(x, y)).area();
    }
  }
}

Rect& PlacementDensityGrid::recordFor(const uint32_t inst_id)
{
  if (inst_id >= inst_boxes_.size()) {
    if (inst_id >= inst_boxes_.capacity()) {
      // New instances come a few at a time, so grow by an eighth rather than
      // doubling.
      inst_boxes_.reserve(std::max<size_t>(
          inst_id + 1, inst_boxes_.capacity() + (inst_boxes_.capacity() / 8)));
    }
    inst_boxes_.resize(inst_id + 1);
  }
  return inst_boxes_[inst_id];
}

////////////////////////////////////////////////////////////////
// dbBlockCallBackObj

void PlacementDensityGrid::inDbInstCreate(dbInst* inst)
{
  instEdited(inst, inst->getPlacementStatus());
}

void PlacementDensityGrid::inDbInstDestroy(dbInst* inst)
{
  instEdited(inst, dbPlacementStatus(dbPlacementStatus::NONE));
}

void PlacementDensityGrid::inDbInstPlacementStatusBefore(
    dbInst* inst,
    const dbPlacementStatus& status)
{
  instEdited(inst, status);
}

void PlacementDensityGrid::inDbInstSwapMasterBefore(dbInst* inst,
                                                    dbMaster* master)
{
  // After the swap, the old master is no longer known.
  if (shapesBlockedArea(inst, inst->getMaster()) || master->isBlock()) {
    stale_ = true;
  }
}

void PlacementDensityGrid::inDbInstSwapMasterAfter(dbInst* inst)
{
  instEdited(inst, inst->getPlacementStatus());
}

void PlacementDensityGrid::inDbPostMoveInst(dbInst* inst)
{
  instEdited(inst, inst->getPlacementStatus());
}

void PlacementDensityGrid::inDbBlockageCreate(dbBlockage*)
{
  stale_ = true;
}

void PlacementDensityGrid::inDbBlockageDestroy(dbBlockage*)
{
  stale_ = true;
}

void PlacementDensityGrid::inDbRowCreate(dbRow*)
{
  stale_ = true;
}

void PlacementDensityGrid::inDbRowDestroy(dbRow*)
{
  stale_ = true;
}

void PlacementDensityGrid::inDbBlockSetDieArea(dbBlock*)
{
  // The router's gcells start at the die.
  stale_ = true;
}

void PlacementDensityGrid::inDbBlockSetCoreArea(dbBlock*)
{
  stale_ = true;
}

}  // namespace rsz
