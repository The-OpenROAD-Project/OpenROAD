// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "rsz/PlacementDensityGrid.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "boost/polygon/polygon.hpp"  // NOLINT(misc-include-cleaner) Boost polygon headers require a specific include order.
#include "boost/polygon/polygon_90_set_data.hpp"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "utl/Logger.h"
#include "utl/spatialIndex.h"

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

PlacementDensityGrid::~PlacementDensityGrid() = default;

bool PlacementDensityGrid::hasObstructions(dbBlock* block)
{
  for (dbBlockage* blockage : block->getBlockages()) {
    if (!blockage->isSoft()) {
      return true;
    }
  }
  for (dbInst* inst : block->getInsts()) {
    if (inst->getPlacementStatus().isPlaced()
        && (inst->getMaster()->isBlock() || hasHardHalo(inst))) {
      return true;
    }
  }
  return false;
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

void PlacementDensityGrid::checkUpToDate() const
{
  // Building here would race with the other threads querying.
  if (stale_) {
    logger_->error(utl::RSZ,
                   3218,
                   "The placement density grid is out of date; ensureBuilt() "
                   "must bring it up to date before a query.");
  }
}

PlacementDensity PlacementDensityGrid::getDensity(const Rect& region) const
{
  checkUpToDate();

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

bool PlacementDensityGrid::overlapsObstruction(const Rect& box) const
{
  checkUpToDate();
  if (outline_ == nullptr) {
    return false;
  }
  for (const auto& [rect, obstruction] : outline_->query(box)) {
    if (obstruction && rect.overlaps(box)) {
      return true;
    }
  }
  return false;
}

std::optional<Point> PlacementDensityGrid::findFreeLocation(
    const Rect& box,
    const dbInst* ignore_inst) const
{
  checkUpToDate();
  const int width = box.dx();
  const int height = box.dy();
  if (outline_ == nullptr || width > core_.dx() || height > core_.dy()
      || usable_area_ < box.area()) {
    return std::nullopt;
  }
  Rect self_box;
  if (ignore_inst != nullptr && ignore_inst->getId() < inst_boxes_.size()) {
    self_box = inst_boxes_[ignore_inst->getId()];
  }
  const Rect corners(
      core_.xMin(), core_.yMin(), core_.xMax() - width, core_.yMax() - height);
  FreeSpotSearch search{
      .target = corners.closestPtInside(box.ll()),
      .width = width,
      .height = height,
      .corners = corners,
      .self_box = self_box,
      .has_self = self_box.area() > 0 && self_box.overlaps(core_),
      .best_free = std::nullopt,
      .best_free_cost = std::numeric_limits<int64_t>::max(),
      .best_full = std::nullopt,
      .best_full_cost = std::numeric_limits<int64_t>::max(),
  };
  // Start at the bin holding the cell's center.
  const int x0
      = (search.target.x() + (width / 2) - bin_origin_.x()) / bin_width_;
  const int y0
      = (search.target.y() + (height / 2) - bin_origin_.y()) / bin_height_;
  const int last_ring
      = std::max({x0, bin_count_x_ - 1 - x0, y0, bin_count_y_ - 1 - y0});
  const int64_t ring_step = std::min(bin_width_, bin_height_);
  for (int ring = 0; ring <= last_ring; ring++) {
    // Every bin on a ring lies at least ring - 1 whole bins from the target.
    if (ring > 0 && search.best_free_cost <= (ring - 1) * ring_step) {
      break;
    }
    for (int y = std::max(y0 - ring, 0);
         y <= std::min(y0 + ring, bin_count_y_ - 1);
         y++) {
      if (y == y0 - ring || y == y0 + ring) {
        for (int x = std::max(x0 - ring, 0);
             x <= std::min(x0 + ring, bin_count_x_ - 1);
             x++) {
          searchBin(x, y, search);
        }
        continue;
      }
      if (x0 - ring >= 0) {
        searchBin(x0 - ring, y, search);
      }
      if (x0 + ring < bin_count_x_) {
        searchBin(x0 + ring, y, search);
      }
    }
  }
  return search.best_free.has_value() ? search.best_free : search.best_full;
}

int64_t PlacementDensityGrid::binFreeArea(const int x,
                                          const int y,
                                          const Rect& bin,
                                          const FreeSpotSearch& search) const
{
  const size_t index = binIndex(x, y);
  int64_t free_area = bin.area() - occupied_area_[index]
                      - (blocked_area_.empty() ? 0 : blocked_area_[index]);
  if (search.has_self && search.self_box.overlaps(bin)) {
    free_area += search.self_box.intersect(bin).area();
  }
  return free_area;
}

bool PlacementDensityGrid::hasRoomFor(const Rect& placed,
                                      const FreeSpotSearch& search) const
{
  if (placed.area() == 0) {
    return true;
  }
  const BinRange range = binsCovering(placed);
  for (int y = range.y_lo; y <= range.y_hi; y++) {
    for (int x = range.x_lo; x <= range.x_hi; x++) {
      const Rect bin = getBinRect(x, y);
      if (binFreeArea(x, y, bin, search) < placed.intersect(bin).area()) {
        return false;
      }
    }
  }
  return true;
}

void PlacementDensityGrid::searchBin(const int x,
                                     const int y,
                                     FreeSpotSearch& search) const
{
  const size_t index = binIndex(x, y);
  if (outlined_bins_[index]) {
    return;
  }
  const Rect bin = getBinRect(x, y);
  // The corners that put the cell's center in the bin.
  const Rect centered(bin.xMin() - (search.width / 2),
                      bin.yMin() - (search.height / 2),
                      bin.xMax() - (search.width / 2),
                      bin.yMax() - (search.height / 2));
  if (!centered.intersects(search.corners)) {
    return;
  }
  const Rect spots = centered.intersect(search.corners);
  const int64_t min_dist = odb::manhattanDistance(spots, search.target);
  const bool can_beat_full
      = !search.best_free.has_value() && min_dist < search.best_full_cost;
  bool can_beat_free = min_dist < search.best_free_cost;
  if (can_beat_free) {
    // Any cell centered in bin overlaps it by at least min(bin, cell / 2) on
    // each axis, so skip full bins before querying the outline R-tree.
    const int64_t min_overlap = int64_t{std::min(bin.dx(), search.width / 2)}
                                * std::min(bin.dy(), search.height / 2);
    can_beat_free = binFreeArea(x, y, bin, search) >= min_overlap;
  }
  if (!can_beat_free && !can_beat_full) {
    return;
  }
  const auto try_free = [&](const Point& candidate) {
    const int64_t dist = Point::manhattanDistance(candidate, search.target);
    if (dist >= search.best_free_cost) {
      return false;
    }
    const Rect placed(candidate.x(),
                      candidate.y(),
                      candidate.x() + search.width,
                      candidate.y() + search.height);
    if (!hasRoomFor(placed, search)) {
      return false;
    }
    search.best_free = candidate;
    search.best_free_cost = dist;
    return true;
  };
  const auto consider = [&](const Rect& free_spots) {
    const Point spot = free_spots.closestPtInside(search.target);
    const int64_t dist = Point::manhattanDistance(spot, search.target);
    if (!search.best_free.has_value() && dist < search.best_full_cost) {
      search.best_full = spot;
      search.best_full_cost = dist;
    }
    if (!can_beat_free || dist >= search.best_free_cost) {
      return;
    }
    if (try_free(spot)) {
      return;
    }
    // The closest corner in centered can straddle a full neighbor bin. Also try
    // aligning a cell edge to bin's edge on each axis, which keeps a cell no
    // larger than bin inside it and keeps a larger cell out of that neighbor.
    const int xs[] = {spot.x(), bin.xMin(), bin.xMax() - search.width};
    const int ys[] = {spot.y(), bin.yMin(), bin.yMax() - search.height};
    for (const int cy : ys) {
      if (cy < free_spots.yMin() || cy > free_spots.yMax()) {
        continue;
      }
      for (const int cx : xs) {
        if (cx < free_spots.xMin() || cx > free_spots.xMax()
            || (cx == spot.x() && cy == spot.y())) {
          continue;
        }
        try_free(Point(cx, cy));
      }
    }
  };

  // Corners where the cell would overlap an outline rect in reach.
  const Rect reach(spots.xMin(),
                   spots.yMin(),
                   spots.xMax() + search.width,
                   spots.yMax() + search.height);
  std::vector<Rect> taken;
  for (const auto& [rect, obstruction] : outline_->query(reach)) {
    if (rect.overlaps(reach)) {
      taken.emplace_back(rect.xMin() - search.width,
                         rect.yMin() - search.height,
                         rect.xMax(),
                         rect.yMax());
    }
  }
  if (taken.empty()) {
    consider(spots);
    return;
  }
  using boost::polygon::operators::operator-=;
  namespace geom = odb::geom;
  geom::BoostPolygon90Set free_spots = geom::toPolygonSet90(spots);
  free_spots -= geom::toPolygonSet90(taken);
  for (const Rect& rect : geom::extractRectangles(free_spots)) {
    consider(rect);
  }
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
  outline_.reset();
  outlined_bins_.clear();
  usable_area_ = 0;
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

  // Room for every instance id, and some to spare for the ones to come.
  const size_t inst_count = block_->getInsts().size();
  inst_boxes_.reserve(inst_count + (inst_count / 8) + 1);
  std::vector<Rect> halos;
  std::vector<Rect> own_areas;
  std::vector<Rect> macros;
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
    if (master->isBlock() && box.overlaps(core_)) {
      macros.push_back(box.intersect(core_));
    }
  }
  buildBlockedArea(halos, own_areas, macros);
}

void PlacementDensityGrid::buildBlockedArea(const std::vector<Rect>& halos,
                                            const std::vector<Rect>& own_areas,
                                            const std::vector<Rect>& macros)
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
  geom::BoostPolygon90Set off_rows = geom::toPolygonSet90(core_);
  off_rows -= geom::toPolygonSet90(rows);
  geom::BoostPolygon90Set obstructions = geom::toPolygonSet90(blocking);
  obstructions += geom::toPolygonSet90(macros);
  geom::BoostPolygon90Set blocked = off_rows;
  blocked += geom::toPolygonSet90(blocking);
  blocked -= geom::toPolygonSet90(own_areas);
  off_rows -= obstructions;
  buildOutline(geom::extractRectangles(obstructions),
               geom::extractRectangles(off_rows));

  const std::vector<Rect> blocked_rects = geom::extractRectangles(blocked);
  if (blocked_rects.empty()) {
    return;
  }
  blocked_area_.assign(occupied_area_.size(), 0);
  // The rects do not overlap, so no area counts twice.
  for (const Rect& rect : blocked_rects) {
    addBox(blocked_area_, rect, 1);
  }
}

void PlacementDensityGrid::buildOutline(const std::vector<Rect>& obstructions,
                                        const std::vector<Rect>& off_rows)
{
  std::vector<std::pair<Rect, bool>> rects;
  rects.reserve(obstructions.size() + off_rows.size());
  for (const Rect& rect : obstructions) {
    rects.emplace_back(rect, true);
  }
  for (const Rect& rect : off_rows) {
    rects.emplace_back(rect, false);
  }
  // Neither the two sets nor the rects of one overlap.
  std::vector<int64_t> outlined_area(occupied_area_.size(), 0);
  int64_t total_area = 0;
  for (const auto& [rect, obstruction] : rects) {
    addBox(outlined_area, rect, 1);
    total_area += rect.area();
  }
  outlined_bins_.assign(outlined_area.size(), false);
  for (int y = 0; y < bin_count_y_; y++) {
    for (int x = 0; x < bin_count_x_; x++) {
      const size_t index = binIndex(x, y);
      outlined_bins_[index] = outlined_area[index] >= getBinRect(x, y).area();
    }
  }
  usable_area_ = core_.area() - total_area;
  outline_ = std::make_unique<utl::SpatialIndex<Rect, bool>>(rects);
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
    added = Rect();
  }
  if (status.isPlaced() && countsMaster(master)) {
    Rect& added = recordFor(id);
    added = inst->getBBox()->getBox();
    addBox(occupied_area_, added, 1);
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
