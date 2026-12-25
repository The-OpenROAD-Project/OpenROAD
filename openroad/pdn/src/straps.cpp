// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "straps.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "connect.h"
#include "domain.h"
#include "grid.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "odb/isotropy.h"
#include "pdn/PdnGen.hh"
#include "polygon.h"
#include "renderer.h"
#include "shape.h"
#include "techlayer.h"
#include "utl/Logger.h"

namespace pdn {

Straps::Straps(Grid* grid,
               odb::dbTechLayer* layer,
               int width,
               int pitch,
               int spacing,
               int number_of_straps)
    : GridComponent(grid),
      layer_(layer),
      width_(width),
      spacing_(spacing),
      pitch_(pitch),
      number_of_straps_(number_of_straps)
{
  if (spacing_ == 0 && pitch_ != 0) {
    // spacing not defined, so use pitch / (# of nets)
    spacing_ = pitch_ / getNetCount() - width_;
    // round down, later check will fail if spacing does not meet min spacing,
    // but rounding up will cause pitch check to fail.
    spacing_ = TechLayer::snapToManufacturingGrid(
        getBlock()->getDataBase()->getTech(), spacing_, false);
  }
  if (layer_ != nullptr) {
    direction_ = layer_->getDirection();
  }
}

void Straps::checkLayerSpecifications() const
{
  if (layer_ == nullptr) {
    return;
  }

  if (direction_ == odb::dbTechLayerDir::NONE) {
    getLogger()->error(
        utl::PDN,
        187,
        "Unable to place strap on {} with unknown routing direction.",
        layer_->getName());
  }

  TechLayer layer(layer_);

  checkLayerWidth(layer_, width_, direction_);
  checkLayerSpacing(layer_, width_, spacing_, direction_);
  layer.checkIfManufacturingGrid(width_, getLogger(), "Width");
  layer.checkIfManufacturingGrid(spacing_, getLogger(), "Spacing");
  layer.checkIfManufacturingGrid(pitch_, getLogger(), "Pitch");
  layer.checkIfManufacturingGrid(offset_, getLogger(), "Offset");

  if (snap_) {
    layer.populateGrid(getBlock(), direction_);
    if (!layer.hasGrid()) {
      getLogger()->error(utl::PDN,
                         215,
                         "Unable to snap strap on {} to grid, no routing grid "
                         "defined for layer.",
                         layer_->getName());
    }
  }

  const int strap_width = getStrapGroupWidth();
  if (pitch_ != 0) {
    const int min_pitch = strap_width + spacing_;
    if (pitch_ < min_pitch) {
      getLogger()->error(
          utl::PDN,
          175,
          "Pitch {:.4f} is too small for {}, must be at least {:.4f}",
          layer.dbuToMicron(pitch_),
          layer_->getName(),
          layer.dbuToMicron(min_pitch));
    }
  }

  checkLayerOffsetSpecification(true);
}

bool Straps::checkLayerOffsetSpecification(bool error) const
{
  const int strap_width = getStrapGroupWidth();
  odb::Rect grid_area = getGrid()->getDomainArea();
  if (allow_out_of_core_) {
    const odb::Rect die = getGrid()->getBlock()->getDieArea();
    grid_area.set_xhi(die.xMax());
    grid_area.set_yhi(die.yMax());
  }
  int grid_width = 0;
  if (isHorizontal()) {
    grid_width = grid_area.dy();
  } else {
    grid_width = grid_area.dx();
  }
  if (grid_width < offset_ + strap_width) {
    if (error) {
      const TechLayer layer(layer_);
      getLogger()->error(
          utl::PDN,
          185,
          "Insufficient width ({:.2f} um) to add straps on layer {} in grid "
          "\"{}\" "
          "with total strap width {:.1f} um and offset {:.1f} um.",
          layer.dbuToMicron(grid_width),
          layer_->getName(),
          getGrid()->getLongName(),
          layer.dbuToMicron(strap_width),
          layer.dbuToMicron(offset_));
    } else {
      return false;
    }
  }
  return true;
}

void Straps::setOffset(int offset, StrapOffsetType type)
{
  const int half_width = width_ / 2;
  switch (type) {
    case StrapOffsetType::kStart:
      offset += half_width;
      break;
    case StrapOffsetType::kFirst:
      break;
    case StrapOffsetType::kCenter:
      offset += half_width - getStrapGroupWidth() / 2;
      break;
    case StrapOffsetType::kLast:
      offset += width_ - getStrapGroupWidth();
      break;
    case StrapOffsetType::kEnd:
      offset += half_width - getStrapGroupWidth();
      break;
  }
  offset_ = offset;
}

void Straps::setSnapToGrid(bool snap)
{
  snap_ = snap;
}

void Straps::setExtend(ExtensionMode mode)
{
  extend_mode_ = mode;

  if (mode == kPadRing && !getDomain()->getPadRingInnerArea()) {
    getLogger()->error(utl::PDN,
                       242,
                       "Unable to find any placed pads to extend straps on {} "
                       "to.",
                       layer_->getName());
  }
}

void Straps::setStrapStartEnd(int start, int end)
{
  extend_mode_ = kFixed;
  strap_start_ = start;
  strap_end_ = end;
}

void Straps::makeShapes(const Shape::ShapeTreeMap& other_shapes)
{
  debugPrint(getLogger(),
             utl::PDN,
             "Make",
             1,
             "Strap start of make shapes for on layer {}",
             layer_->getName());
  clearShapes();

  auto* grid = getGrid();

  const odb::Rect die = grid->getBlock()->getDieArea();
  odb::Rect boundary;
  const odb::Rect core = grid->getDomainArea();
  // The area the straps may occupy, as an outline.  A strap is generated
  // across the full extent of `boundary` and then clipped to this, which on a
  // rectangular floorplan leaves it exactly as it was: the two describe the
  // same area.  On a polygon one it is what keeps a strap off the part of the
  // bounding box that is not there.
  Region extent;
  switch (extend_mode_) {
    case kCore:
      boundary = grid->getDomainBoundary();
      extent = grid->getDomainBoundaryRegion();
      break;
    case kRings:
      boundary = grid->getRingArea();
      extent = Region(boundary);
      break;
    case kBoundary:
      boundary = grid->getGridBoundary();
      extent = grid->getGridBoundaryRegion();
      break;
    case kPadRing:
      boundary = grid->getPadRingArea();
      extent = grid->getGridBoundaryRegion().intersect(boundary);
      break;
    case kFixed:
      boundary = odb::Rect(strap_start_, strap_start_, strap_end_, strap_end_);
      // an explicit extent is the user's to place, wherever it lands
      break;
  }

  if (extend_distance_ > 0 && extend_mode_ != kFixed) {
    // Run on past the target along the strap's own length, up to where
    // -extend_to_boundary would have stopped, but never short of the target.
    const int dist = extend_distance_;
    const bool horizontal = isHorizontal();
    odb::Rect grown = boundary
                          .bloat(dist,
                                 horizontal ? odb::Orientation2D::Horizontal
                                            : odb::Orientation2D::Vertical)
                          .intersect(grid->getGridBoundary());
    grown.merge(boundary);
    boundary = grown;
    const Region::Margin grow = horizontal ? Region::Margin{dist, 0, dist, 0}
                                           : Region::Margin{0, dist, 0, dist};
    extent = extent.bloat(grow)
                 .intersect(grid->getGridBoundaryRegion())
                 .unite(extent);
  }

  TechLayer layer(layer_);
  if (snap_) {
    layer.populateGrid(getBlock(), getDirection());
  }

  // collect shapes to avoid placing straps over
  Shape::ObstructionTree avoid;
  if (other_shapes.contains(layer_)) {
    for (const auto& shape : other_shapes.at(layer_)) {
      if (shape->getType() == odb::dbWireShapeType::RING) {
        // avoid ring shapes
        avoid.insert(shape);
      }
    }
  }

  debugPrint(
      getLogger(),
      utl::PDN,
      "Straps",
      1,
      "Make straps on {} / horizontal {} / die {} / core {} / boundary {}",
      layer_->getName(),
      isHorizontal(),
      Shape::getRectText(die, layer.getLefUnits()),
      Shape::getRectText(core, layer.getLefUnits()),
      Shape::getRectText(boundary, layer.getLefUnits()));

  // On a flipped instance grid the offset is written against the macro as it
  // was drawn, so it has to be measured from the mirrored edge and the sweep
  // has to run towards the other one.
  const bool mirror = honorsGridFlip()
                      && (isHorizontal() ? grid->mirrorsY() : grid->mirrorsX());

  if (isHorizontal()) {
    const int core_far = allow_out_of_core_ ? die.yMax() : core.yMax();
    const int core_near = allow_out_of_core_ ? die.yMin() : core.yMin();

    makeStraps(boundary.xMin(),
               boundary.xMax(),
               mirror ? core.yMax() : core.yMin(),
               mirror ? core_near : core_far,
               die.yMin(),
               die.yMax(),
               false,
               layer,
               avoid,
               extent);
  } else {
    const int core_far = allow_out_of_core_ ? die.xMax() : core.xMax();
    const int core_near = allow_out_of_core_ ? die.xMin() : core.xMin();

    makeStraps(boundary.yMin(),
               boundary.yMax(),
               mirror ? core.xMax() : core.xMin(),
               mirror ? core_near : core_far,
               die.xMin(),
               die.xMax(),
               true,
               layer,
               avoid,
               extent);
  }
  debugPrint(getLogger(),
             utl::PDN,
             "Straps",
             1,
             "Generated {} straps on {}",
             getShapeCount(),
             layer_->getName());
}

void Straps::makeStraps(const int extent_start,
                        const int extent_end,
                        const int pos_origin,
                        const int pos_limit,
                        const int abs_start,
                        const int abs_end,
                        const bool is_delta_x,
                        const TechLayer& layer,
                        const Shape::ObstructionTree& avoid,
                        const Region& extent)
{
  const int half_width = width_ / 2;
  int strap_count = 0;

  // pos_limit sits on the far side of pos_origin, so which way the sweep runs
  // falls out of the two bounds; when it runs backwards the pitch, the group
  // pitch and therefore the net order inside a group all invert too
  const bool mirror = pos_limit < pos_origin;
  const int step = mirror ? -1 : 1;

  const auto nets = getNets();

  const int group_pitch = spacing_ + width_;

  // true once pos has swept past pos_limit
  auto beyond_limit = [mirror, pos_limit](const int pos) {
    return mirror ? pos < pos_limit : pos > pos_limit;
  };
  // true once pos has reached pos_limit, so that a strap edge sitting exactly
  // on the limit leaves no part of the strap inside it
  auto at_or_beyond_limit = [mirror, pos_limit](const int pos) {
    return mirror ? pos <= pos_limit : pos >= pos_limit;
  };

  debugPrint(getLogger(),
             utl::PDN,
             "Straps",
             2,
             "Generating straps on {} along {} from {:.4f} with an offset of "
             "{:.4f} towards {:.4f}, spanning {:.4f} to {:.4f} and must be "
             "within {:.4f} and {:.4f}",
             layer_->getName(),
             is_delta_x ? "x" : "y",
             layer.dbuToMicron(pos_origin),
             layer.dbuToMicron(offset_),
             layer.dbuToMicron(pos_limit),
             layer.dbuToMicron(extent_start),
             layer.dbuToMicron(extent_end),
             layer.dbuToMicron(abs_start),
             layer.dbuToMicron(abs_end));

  // the track already claimed by the previous net in the group, which the next
  // one must stay clear of on whichever side the sweep is heading
  int next_track = mirror ? std::numeric_limits<int>::max()
                          : std::numeric_limits<int>::lowest();
  for (int pos = pos_origin + step * offset_; !beyond_limit(pos);
       pos += step * pitch_) {
    int group_pos = pos;
    for (auto* net : nets) {
      // snap to grid if needed
      const int org_group_pos = group_pos;
      group_pos = mirror ? layer.snapToGrid(org_group_pos,
                                            std::numeric_limits<int>::lowest(),
                                            next_track)
                         : layer.snapToGrid(org_group_pos, next_track);
      const int strap_start = group_pos - half_width;
      const int strap_end = strap_start + width_;
      debugPrint(getLogger(),
                 utl::PDN,
                 "Straps",
                 3,
                 "Snapped from {:.4f} -> {:.4f} resulting in strap from {:.4f} "
                 "to {:.4f}",
                 layer.dbuToMicron(org_group_pos),
                 layer.dbuToMicron(group_pos),
                 layer.dbuToMicron(strap_start),
                 layer.dbuToMicron(strap_end));

      if (at_or_beyond_limit(mirror ? strap_end : strap_start)) {
        // no portion of the strap is inside the limit
        return;
      }
      if (beyond_limit(group_pos)) {
        // strap center is outside of alotted area
        return;
      }

      odb::Rect strap_rect;
      if (is_delta_x) {
        strap_rect
            = odb::Rect(strap_start, extent_start, strap_end, extent_end);
      } else {
        strap_rect
            = odb::Rect(extent_start, strap_start, extent_end, strap_end);
      }
      group_pos += step * group_pitch;
      next_track = group_pos;

      if (avoid.qbegin(bgi::intersects(strap_rect)) != avoid.qend()) {
        // dont add this strap as it intersects an avoidance
        continue;
      }

      if (is_delta_x) {
        if (strap_rect.xMin() < abs_start || strap_rect.xMax() > abs_end) {
          continue;
        }
      } else {
        if (strap_rect.yMin() < abs_start || strap_rect.yMax() > abs_end) {
          continue;
        }
      }

      // A strap runs the length of the area it belongs to, which on a
      // polygon outline can be several runs rather than one.
      for (const odb::Rect& piece : clipToExtent(strap_rect, extent)) {
        addShape(std::make_unique<Shape>(
            layer_, net, piece, odb::dbWireShapeType::STRIPE));
      }
    }
    strap_count++;
    if (number_of_straps_ != 0 && strap_count == number_of_straps_) {
      // if number of straps is met, stop adding
      return;
    }
  }
}

std::vector<odb::Rect> Straps::clipToExtent(const odb::Rect& strap,
                                            const Region& extent) const
{
  if (extent.isEmpty()) {
    return {strap};
  }

  const Region clipped = Region(strap).intersect(extent);
  if (clipped.isEmpty()) {
    // The strap does not sit in the area at all.  That is not this function's
    // business to correct: where a strap sits is the sweep's decision, and
    // -allow_out_of_core exists to put one outside the core deliberately.
    return {strap};
  }

  const bool horizontal = isHorizontal();

  // Only how far the strap runs is clipped, never how wide it is or where it
  // sits, so the runs are projected onto the strap's own direction and the
  // width is put back afterwards.  A strap that overhangs the area across its
  // width -- the last one of a sweep, sitting half outside -- keeps the length
  // it always had.
  std::vector<std::pair<int, int>> runs;
  for (const odb::Rect& piece : clipped.getRects()) {
    if (horizontal) {
      runs.emplace_back(piece.xMin(), piece.xMax());
    } else {
      runs.emplace_back(piece.yMin(), piece.yMax());
    }
  }
  std::sort(runs.begin(), runs.end());

  std::vector<odb::Rect> pieces;
  for (const auto& [start, end] : runs) {
    if (!pieces.empty()) {
      // touching or overlapping runs are one run
      const int last_end
          = horizontal ? pieces.back().xMax() : pieces.back().yMax();
      if (start <= last_end) {
        if (horizontal) {
          pieces.back().set_xhi(std::max(last_end, end));
        } else {
          pieces.back().set_yhi(std::max(last_end, end));
        }
        continue;
      }
    }
    pieces.push_back(horizontal
                         ? odb::Rect(start, strap.yMin(), end, strap.yMax())
                         : odb::Rect(strap.xMin(), start, strap.xMax(), end));
  }

  return pieces;
}

void Straps::report() const
{
  auto* logger = getLogger();
  auto* block = getGrid()->getBlock();

  const double dbu_per_micron = block->getDbUnitsPerMicron();

  logger->report("  Type: {}", typeToString(type()));
  logger->report("    Layer: {}", layer_->getName());
  logger->report("    Width: {:.4f}", width_ / dbu_per_micron);
  logger->report("    Spacing: {:.4f}", spacing_ / dbu_per_micron);
  logger->report("    Pitch: {:.4f}", pitch_ / dbu_per_micron);
  logger->report("    Offset: {:.4f}", offset_ / dbu_per_micron);
  logger->report("    Snap to grid: {}", snap_);
  if (number_of_straps_ > 0) {
    logger->report("    Number of strap sets: {}", number_of_straps_);
  }
  if (getNets() != getGrid()->getNets()) {
    logger->report("    Nets: {}", getNetString());
  }
}

int Straps::getStrapGroupWidth() const
{
  const auto nets = getNets();
  const int net_count = nets.size();

  int width = net_count * width_;
  width += (net_count - 1) * spacing_;

  return width;
}

std::string Straps::getNetString() const
{
  std::string nets;

  for (auto* net : getNets()) {
    if (!nets.empty()) {
      nets += ", ";
    }
    nets += net->getName();
  }

  return nets;
}

////

namespace {

struct SiteSupplyRailSpec
{
  std::map<int, bool> rails;  // y_offset -> is_power
  bool from_target_layer = false;
};

// Extract full-width supply rail y-offsets (relative to the cell's bottom
// placement edge) and polarity (true = power) on filter_layer from a core
// master.  Power switches and multi-rail cells carry narrower internal supply
// pins that do not abut across the row, so only pins spanning the full
// placement width are treated as followpin rails.  When a pin encloses a
// rail_width strap centered on the bottom or top placement edge (as in
// asymmetric pins widened inward), keep the rail on that row boundary;
// otherwise center the rail on the pin rectangle.
std::map<int, bool> extractMasterSupplyRails(odb::dbMaster* master,
                                             odb::dbTechLayer* filter_layer,
                                             int rail_width)
{
  odb::Rect pb;
  master->getPlacementBoundary(pb);
  const int lo_half = rail_width / 2;
  const int hi_half = rail_width - lo_half;
  std::map<int, bool> rails_by_y;
  bool has_power = false;
  bool has_ground = false;
  for (auto* mterm : master->getMTerms()) {
    if (!mterm->getSigType().isSupply()) {
      continue;
    }
    const bool is_power = mterm->getSigType() == odb::dbSigType::POWER;
    for (auto* mpin : mterm->getMPins()) {
      for (auto* box : mpin->getGeometry()) {
        if (box->getTechLayer() != filter_layer) {
          continue;
        }
        const odb::Rect r = box->getBox();
        if (r.xMin() > pb.xMin() || r.xMax() < pb.xMax() || r.dx() <= r.dy()) {
          continue;
        }
        int y_off = TechLayer::snapToManufacturingGrid(filter_layer->getTech(),
                                                       r.yCenter())
                    - pb.yMin();
        if (r.yMin() <= pb.yMin() - lo_half
            && pb.yMin() + hi_half <= r.yMax()) {
          y_off = 0;
        } else if (r.yMin() <= pb.yMax() - lo_half
                   && pb.yMax() + hi_half <= r.yMax()) {
          y_off = pb.dy();
        }
        rails_by_y[y_off] = is_power;
        has_power |= is_power;
        has_ground |= !is_power;
      }
    }
  }
  return (has_power && has_ground) ? std::move(rails_by_y)
                                   : std::map<int, bool>{};
}

// Pick the qualifying site-height core master with the fewest rails (and
// lexicographically smallest offsets on ties) so library iteration order never
// changes rail placement and multi-rail specialty cells do not add extra rails.
std::map<int, bool> scanSiteMasters(const std::vector<odb::dbMaster*>& masters,
                                    odb::dbTechLayer* filter_layer,
                                    int rail_width)
{
  std::map<int, bool> best;
  for (auto* master : masters) {
    auto rails = extractMasterSupplyRails(master, filter_layer, rail_width);
    if (rails.empty()) {
      continue;
    }
    if (best.empty() || rails.size() < best.size()
        || (rails.size() == best.size() && rails < best)) {
      best = std::move(rails);
    }
  }
  return best;
}

SiteSupplyRailSpec findSiteSupplyRails(
    odb::dbDatabase* db,
    odb::dbSite* site,
    odb::dbTechLayer* target_layer,
    int rail_width,
    const odb::PtrMap<odb::dbTechLayer, int>& followpin_widths)
{
  // Multi-row macros can declare a single-height site (e.g., 2x-height cells
  // on unithd in sky130hd), so require an exact height match to avoid mapping
  // multi-row pin offsets onto a single-height row.
  const uint32_t site_h = site->getHeight();
  std::vector<odb::dbMaster*> masters;
  for (auto* lib : db->getLibs()) {
    for (auto* master : lib->getMasters()) {
      if (master->isCore() && master->getSite() == site
          && master->getHeight() == site_h) {
        masters.push_back(master);
      }
    }
  }
  if (masters.empty()) {
    return {};
  }
  if (auto rails = scanSiteMasters(masters, target_layer, rail_width);
      !rails.empty()) {
    return {.rails = std::move(rails), .from_target_layer = true};
  }
  const bool backside = target_layer->isBackside();
  for (auto* layer : target_layer->getTech()->getLayers()) {
    if (layer == target_layer
        || layer->getType() != odb::dbTechLayerType::ROUTING
        || layer->isBackside() != backside) {
      continue;
    }
    const auto width_it = followpin_widths.find(layer);
    const int layer_width
        = (width_it != followpin_widths.end()) ? width_it->second : rail_width;
    if (auto rails = scanSiteMasters(masters, layer, layer_width);
        !rails.empty()) {
      return {.rails = std::move(rails), .from_target_layer = false};
    }
  }
  return {};
}

// Drop multi-height companion rows whose footprint is completely covered by
// strictly shorter rows, while keeping partially-covered taller rows.  Rows
// that only abut add nothing to the union, so the full bounding box can be
// queried.
std::vector<odb::dbRow*> selectFollowPinRows(std::vector<odb::dbRow*> rows)
{
  const auto height
      = [](odb::dbRow* row) { return row->getSite()->getHeight(); };
  std::vector<odb::dbRow*> candidates;
  std::ranges::copy_if(
      rows, std::back_inserter(candidates), [](odb::dbRow* row) {
        return !row->getSite()->hasRowPattern();
      });
  std::ranges::stable_sort(candidates, {}, height);
  if (candidates.empty()
      || height(candidates.front()) == height(candidates.back())) {
    return rows;
  }

  bgi::rtree<odb::Rect, bgi::quadratic<16>> kept;
  odb::PtrSet<odb::dbRow> dropped;
  std::vector<odb::Rect> pending;
  uint32_t cur_height = height(candidates.front());
  for (auto* row : candidates) {
    const uint32_t row_height = height(row);
    if (row_height != cur_height) {
      kept.insert(pending.begin(), pending.end());
      pending.clear();
      cur_height = row_height;
    }
    const odb::Rect bbox = row->getBBox();
    std::vector<odb::Rect> covering;
    kept.query(bgi::intersects(bbox), std::back_inserter(covering));
    if (Region(covering).contains(Region(bbox))) {
      dropped.insert(row);
    } else {
      pending.push_back(bbox);
    }
  }
  std::erase_if(rows, [&](odb::dbRow* row) { return dropped.contains(row); });
  return rows;
}

std::vector<std::pair<int, bool>> computeRowRails(
    odb::dbRow* row,
    const SiteSupplyRailSpec& spec,
    const TechLayer& tech_layer,
    int rail_pitch,
    bool start_with_power)
{
  const odb::Rect bbox = row->getBBox();
  const odb::dbOrientType orient = row->getOrient();
  const bool up
      = orient == odb::dbOrientType::R0 || orient == odb::dbOrientType::MY;
  std::vector<std::pair<int, bool>> rails;
  if (!spec.rails.empty()) {
    rails.reserve(spec.rails.size());
    for (const auto& [y_off, is_power] : spec.rails) {
      int y = up ? (bbox.yMin() + y_off) : (bbox.yMax() - y_off);
      if (!spec.from_target_layer) {
        y = tech_layer.snapToGrid(y);
      }
      rails.emplace_back(y, is_power);
    }
    return rails;
  }
  bool do_power = start_with_power;
  for (int y = bbox.yMin(); y <= bbox.yMax(); y += rail_pitch) {
    rails.emplace_back(y, do_power);
    do_power = !do_power;
  }
  return rails;
}

}  // namespace

FollowPins::FollowPins(Grid* grid, odb::dbTechLayer* layer, int width)
    : Straps(grid, layer, width, 0), row_height_(0)
{
  if (getWidth() == 0) {
    // width not specified, so attempt to find it
    determineWidth();
  }

  // set the pitch of the straps
  determinePitch();
  if (getPitch() == 0 || row_height_ == 0) {
    getLogger()->error(
        utl::PDN, 190, "Unable to determine the pitch of the rows.");
  }
}

void FollowPins::determinePitch()
{
  std::vector<odb::dbRow*> rows;
  for (auto* row : getDomain()->getRows()) {
    if (!row->getSite()->hasRowPattern()) {
      rows.push_back(row);
    }
  }
  if (rows.empty()) {
    return;
  }

  // find the row with the smallest height, as that is the standard cell row
  const auto min_row = std::min_element(
      rows.begin(), rows.end(), [](odb::dbRow* a, odb::dbRow* b) {
        odb::dbSite* a_site = a->getSite();
        odb::dbSite* b_site = b->getSite();
        return a_site->getHeight() < b_site->getHeight();
      });

  auto* row = *min_row;
  odb::Rect bbox = row->getBBox();
  row_height_ = bbox.dy();
  setPitch(2 * row_height_);

  if (row->getDirection() == odb::dbRowDir::HORIZONTAL) {
    setDirection(odb::dbTechLayerDir::HORIZONTAL);
  } else {
    setDirection(odb::dbTechLayerDir::VERTICAL);
  }
}

std::vector<FollowPins::RowRails> FollowPins::collectRowRails() const
{
  auto* block = getBlock();
  auto* db = block->getDb();
  auto* layer = getLayer();
  const int width = getWidth();
  const int double_height = 2 * row_height_;
  TechLayer tech_layer(layer);
  if (layer->getDirection() == getDirection()
      && layer->isRightWayOnGridOnly()) {
    tech_layer.populateGrid(block, getDirection());
  }

  odb::PtrMap<odb::dbTechLayer, int> followpin_widths;
  for (const auto& strap : getGrid()->getStraps()) {
    if (strap->type() == GridComponent::kFollowpin) {
      followpin_widths.try_emplace(strap->getLayer(), strap->getWidth());
    }
  }

  std::vector<RowRails> result;
  odb::PtrMap<odb::dbSite, SiteSupplyRailSpec> site_specs;
  for (auto* row : selectFollowPinRows(getDomain()->getRows())) {
    auto* site = row->getSite();
    if (site->hasRowPattern()) {
      continue;
    }
    auto [it, inserted] = site_specs.try_emplace(site);
    if (inserted) {
      it->second
          = findSiteSupplyRails(db, site, layer, width, followpin_widths);
    }
    const int site_height = site->getHeight();
    // A row a whole number of standard cell rows tall has a rail at each of
    // those internal boundaries as well as at its own two edges.  A row whose
    // height is not a multiple of the standard cell row -- the 9-track row of
    // a 9-track/7-track hybrid pattern, say -- has no internal boundary, so
    // stepping through it would put rails over the cells and never reach its
    // upper edge.
    const int rail_pitch
        = (site_height % row_height_ == 0) ? row_height_ : site_height;
    // Only MX ("FS") and R180 ("S") invert the master's y-axis and therefore
    // swap the power and ground rails; R0 ("N") and MY ("FN") leave them
    // alone.  A row spanning an even number of standard cell rows carries the
    // same net at both of its edges, so its orientation says nothing about
    // which net that is.
    const odb::dbOrientType orient = row->getOrient();
    const bool is_right_side_up
        = orient == odb::dbOrientType::R0 || orient == odb::dbOrientType::MY;
    const bool start_with_power
        = (site_height % double_height == 0) ? false : !is_right_side_up;
    result.push_back({
        .row = row,
        .from_pins = !it->second.rails.empty(),
        .rails = computeRowRails(
            row, it->second, tech_layer, rail_pitch, start_with_power),
    });
  }
  return result;
}

int FollowPins::getMaxBoundaryOverhang() const
{
  if (max_boundary_overhang_.has_value()) {
    return *max_boundary_overhang_;
  }
  const int width = getWidth();
  int max_overhang = width / 2;
  const odb::Rect core = getDomain()->getDomainArea();
  for (const auto& entry : collectRowRails()) {
    if (!entry.from_pins) {
      continue;
    }
    const odb::Rect bbox = entry.row->getBBox();
    for (const auto& [y, _] : entry.rails) {
      const int y_lo = y - width / 2;
      const int y_hi = y_lo + width;
      max_overhang = std::max({
          max_overhang,
          core.yMin() - y_lo,
          y_hi - core.yMax(),
          bbox.yMin() - y_lo,
          y_hi - bbox.yMax(),
      });
    }
  }
  max_boundary_overhang_ = max_overhang;
  return max_overhang;
}

void FollowPins::makeShapes(const Shape::ShapeTreeMap& other_shapes)
{
  debugPrint(getLogger(),
             utl::PDN,
             "Make",
             1,
             "Follow pin start of make shapes on layer {}",
             getLayer()->getName());
  clearShapes();

  const int width = getWidth();

  auto* grid = getGrid();

  const Region domain = grid->getDomainRegion();

  // How far a rail at `band` may be run out on the side `normal` points to.
  // Every mode resolves this against what is actually beside the rail, so a
  // rail in the tall leg of an L reaches that leg's ring or that leg's die
  // edge and not the ones belonging to the wide leg.  On a rectangular core
  // there is only one of each, and this is the boundary it always was.
  const ExtensionMode mode = getExtendMode();
  const int extend_distance = getExtendDistance();
  const odb::Rect pad_ring
      = mode == kPadRing ? grid->getPadRingArea() : odb::Rect();
  const Region grid_boundary = grid->getGridBoundaryRegion();
  const auto reach = [&](const odb::Rect& band, const odb::Point& normal) {
    const bool high = normal.x() > 0;
    // the boundary edge beside this band, which nothing may run past
    const auto boundary = [&]() {
      const int margin = grid_boundary.getMarginBeyond(band, normal);
      return high ? band.xMax() + margin : band.xMin() - margin;
    };
    int target = high ? band.xMax() : band.xMin();
    switch (mode) {
      case kRings:
        target = grid->getRingReach(band, normal);
        break;
      case kBoundary:
        target = boundary();
        break;
      case kPadRing:
        target = high ? std::min(pad_ring.xMax(), boundary())
                      : std::max(pad_ring.xMin(), boundary());
        break;
      case kCore:
      case kFixed:
        // the core is where the row already ends
        break;
    }
    if (extend_distance > 0) {
      // run on past the target, but not past the boundary unless the target
      // already was
      target = high ? std::max(target,
                               std::min(target + extend_distance, boundary()))
                    : std::min(target,
                               std::max(target - extend_distance, boundary()));
    }
    return target;
  };

  odb::dbNet* power = getDomain()->getPower();
  odb::dbNet* ground = getDomain()->getGround();
  odb::dbTechLayer* layer = getLayer();

  for (const auto& entry : collectRowRails()) {
    auto* row = entry.row;
    const odb::Rect bbox = row->getBBox();

    debugPrint(getLogger(),
               utl::PDN,
               "Followpin",
               1,
               "Row {} ({}): {:.3f} to {:.3f}um, {} rail(s) ({})",
               row->getName(),
               row->getSite()->getName(),
               getBlock()->dbuToMicrons(bbox.yMin()),
               getBlock()->dbuToMicrons(bbox.yMax()),
               entry.rails.size(),
               entry.from_pins ? "from pins" : "from row edges");

    // A rail is extended off the end of its row when that end is on the edge
    // of the core, which is where the ring or the boundary it is being
    // extended to sits.  Asking the outline whether there is any core further
    // along is what says so: comparing against the bounding box instead, as
    // this did, only recognises the rows reaching the widest part of a polygon
    // core and leaves every rail in a narrower leg short of the ring beside it.
    const bool extend_low
        = domain.getMarginBeyond(bbox, odb::Point(-1, 0)) == 0;
    const bool extend_high
        = domain.getMarginBeyond(bbox, odb::Point(1, 0)) == 0;

    for (const auto& [y, do_power] : entry.rails) {
      const int y_start = y - width / 2;
      const odb::Rect band(bbox.xMin(), y_start, bbox.xMax(), y_start + width);

      int x0 = bbox.xMin();
      if (extend_low) {
        x0 = std::min(x0, reach(band, odb::Point(-1, 0)));
      }
      int x1 = bbox.xMax();
      if (extend_high) {
        x1 = std::max(x1, reach(band, odb::Point(1, 0)));
      }

      auto strap = std::make_unique<FollowPinShape>(
          layer,
          do_power ? power : ground,
          odb::Rect(x0, y_start, x1, y_start + width));
      strap->addRow(row);
      addShape(std::move(strap));
    }
  }
}

void FollowPins::determineWidth()
{
  auto* db = getBlock()->getDb();

  int width = std::numeric_limits<int>::max();
  for (auto* lib : db->getLibs()) {
    for (auto* master : lib->getMasters()) {
      if (master->isCore()) {
        // only check core cells
        debugPrint(getLogger(),
                   utl::PDN,
                   "Followpin",
                   1,
                   "Checking master {} (current width: {})",
                   master->getName(),
                   width);
        for (auto* mterm : master->getMTerms()) {
          if (!mterm->getSigType().isSupply()) {
            continue;
          }
          debugPrint(getLogger(),
                     utl::PDN,
                     "Followpin",
                     2,
                     "Checking master/pin {}/{} (current width: {})",
                     master->getName(),
                     mterm->getName(),
                     width);
          for (auto* mpin : mterm->getMPins()) {
            for (auto* box : mpin->getGeometry()) {
              auto* layer = box->getTechLayer();
              if (layer == nullptr) {
                continue;
              }
              if (layer->getType() != odb::dbTechLayerType::ROUTING) {
                continue;
              }

              width = std::min(width, static_cast<int>(box->getDY()));
              debugPrint(getLogger(),
                         utl::PDN,
                         "Followpin",
                         3,
                         "Updating based on pin: {}",
                         width);
            }
          }
        }
      }
    }
  }

  // nothing was found
  if (width == std::numeric_limits<int>::max()) {
    getLogger()->error(
        utl::PDN,
        109,
        "Unable to determine width of followpin straps from standard cells.");
  }

  setWidth(width);
}

void FollowPins::checkLayerSpecifications() const
{
  checkLayerWidth(getLayer(), getWidth(), getDirection());
}

///////////

PadDirectConnectionStraps::PadDirectConnectionStraps(
    Grid* grid,
    odb::dbITerm* iterm,
    const std::vector<odb::dbTechLayer*>& connect_pad_layers,
    std::shared_ptr<odb::PtrMap<odb::dbNet, int>>& net_to_pin_count)
    : Straps(grid, nullptr, 0, 0),
      iterm_(iterm),
      layers_(connect_pad_layers),
      net_to_pin_count_(net_to_pin_count)
{
  initialize(type_);
}

bool PadDirectConnectionStraps::canConnect() const
{
  return pad_edge_ != odb::dbDirection::NONE && !pins_.empty()
         && type_ != ConnectionType::kNone;
}

void PadDirectConnectionStraps::initialize(ConnectionType type)
{
  pins_.clear();

  auto* inst = iterm_->getInst();
  const odb::Rect inst_rect = inst->getBBox()->getBox();
  auto* block = inst->getBlock();
  const odb::Rect core_rect = block->getCoreArea();

  std::set<odb::dbDirection> pad_edges;
  if (inst_rect.yMin() > core_rect.yMax()) {
    pad_edges.insert(odb::dbDirection::NORTH);
  }
  if (inst_rect.yMax() < core_rect.yMin()) {
    pad_edges.insert(odb::dbDirection::SOUTH);
  }
  if (inst_rect.xMax() < core_rect.xMin()) {
    pad_edges.insert(odb::dbDirection::WEST);
  }
  if (inst_rect.xMin() > core_rect.xMax()) {
    pad_edges.insert(odb::dbDirection::EAST);
  }

  if (pad_edges.empty() || pad_edges.size() >= 2) {
    pad_edge_ = odb::dbDirection::NONE;
  } else {
    pad_edge_ = *pad_edges.begin();
  }

  debugPrint(getLogger(),
             utl::PDN,
             "Pad",
             1,
             "{} connecting on edge: north {}, south {}, east {}, west {}",
             getName(),
             pad_edge_ == odb::dbDirection::NORTH,
             pad_edge_ == odb::dbDirection::SOUTH,
             pad_edge_ == odb::dbDirection::EAST,
             pad_edge_ == odb::dbDirection::WEST);

  switch (type) {
    case ConnectionType::kNone:
      pins_ = getPinsFacingCore();
      if (pins_.empty()) {
        // check if pins are accessible from above
        pins_ = getPinsFormingRing();
      }
      break;
    case ConnectionType::kEdge:
      pins_ = getPinsFacingCore();
      break;
    case ConnectionType::kOverPads:
      pins_ = getPinsFormingRing();
      break;
  }

  debugPrint(getLogger(),
             utl::PDN,
             "Pad",
             2,
             "{} has {} pins",
             getName(),
             pins_.size());
}

odb::PtrMap<odb::dbTechLayer, std::vector<odb::dbBox*>>
PadDirectConnectionStraps::getPinsByLayer() const
{
  odb::PtrMap<odb::dbTechLayer, std::vector<odb::dbBox*>> pins;

  auto* mterm = iterm_->getMTerm();
  for (auto* pin : mterm->getMPins()) {
    for (auto* box : pin->getGeometry()) {
      auto* layer = box->getTechLayer();
      if (layer == nullptr) {
        continue;
      }

      // only look at routing layers
      if (layer->getType() != odb::dbTechLayerType::ROUTING) {
        continue;
      }

      pins[layer].push_back(box);
    }
  }

  return pins;
}

std::vector<odb::dbBox*> PadDirectConnectionStraps::getPinsFacingCore()
{
  auto* inst = iterm_->getInst();
  const odb::Rect inst_rect = inst->getBBox()->getBox();

  const bool is_north = pad_edge_ == odb::dbDirection::NORTH;
  const bool is_south = pad_edge_ == odb::dbDirection::SOUTH;
  const bool is_west = pad_edge_ == odb::dbDirection::WEST;
  const bool is_east = pad_edge_ == odb::dbDirection::EAST;

  const bool is_horizontal = is_west || is_east;

  auto pins_by_layer = getPinsByLayer();
  if (!layers_.empty()) {
    // remove unspecified layers
    for (auto itr = pins_by_layer.begin(); itr != pins_by_layer.end();) {
      auto layer = itr->first;
      if (std::ranges::find(layers_, layer) == layers_.end()) {
        // remove layer
        itr = pins_by_layer.erase(itr);
      } else {
        itr++;
      }
    }
  }

  const odb::dbTransform transform = inst->getTransform();

  // remove all pins that do not face the core
  std::function<bool(odb::dbBox*)> remove_func;
  if (is_north) {
    remove_func = [&inst_rect, &transform](odb::dbBox* box) {
      odb::Rect box_rect = box->getBox();
      transform.apply(box_rect);
      return inst_rect.yMin() < box_rect.yMin();
    };
  } else if (is_south) {
    remove_func = [&inst_rect, &transform](odb::dbBox* box) {
      odb::Rect box_rect = box->getBox();
      transform.apply(box_rect);
      return inst_rect.yMax() > box_rect.yMax();
    };
  } else if (is_west) {
    remove_func = [&inst_rect, &transform](odb::dbBox* box) {
      odb::Rect box_rect = box->getBox();
      transform.apply(box_rect);
      return inst_rect.xMax() > box_rect.xMax();
    };
  } else {
    remove_func = [&inst_rect, &transform](odb::dbBox* box) {
      odb::Rect box_rect = box->getBox();
      transform.apply(box_rect);
      return inst_rect.xMin() < box_rect.xMin();
    };
  }

  for (auto& [layer, layerpins] : pins_by_layer) {
    std::erase_if(layerpins, remove_func);
  }

  for (auto itr = pins_by_layer.begin(); itr != pins_by_layer.end();) {
    if (itr->second.empty()) {
      // remove empty layer
      itr = pins_by_layer.erase(itr);
    } else {
      itr++;
    }
  }

  // check for pin directions
  bool has_horizontal_pins = false;
  bool has_vertical_pins = false;
  for (const auto& [layer, layer_pins] : pins_by_layer) {
    if (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL) {
      has_horizontal_pins = true;
    }
    if (layer->getDirection() == odb::dbTechLayerDir::VERTICAL) {
      has_vertical_pins = true;
    }
  }

  const bool has_multiple_directions = has_horizontal_pins && has_vertical_pins;

  std::vector<odb::dbBox*> pins;
  for (const auto& [layer, layer_pins] : pins_by_layer) {
    if (has_multiple_directions) {
      // only add pins that would yield correct routing directions,
      // otherwise keep non-preferred directions too
      if (is_horizontal) {
        if (layer->getDirection() != odb::dbTechLayerDir::HORIZONTAL) {
          continue;
        }
      } else {
        if (layer->getDirection() != odb::dbTechLayerDir::VERTICAL) {
          continue;
        }
      }
    }
    pins.insert(pins.end(), layer_pins.begin(), layer_pins.end());
  }

  if (!pins.empty()) {
    type_ = ConnectionType::kEdge;
  }
  return pins;
}

std::vector<odb::dbBox*> PadDirectConnectionStraps::getPinsFormingRing()
{
  auto pins_by_layer = getPinsByLayer();

  // cleanup pins

  // remove pins that do not form a complete ring
  auto* master = iterm_->getInst()->getMaster();
  auto remove_filter = [&master](odb::dbBox* box) {
    const odb::Rect rect = box->getBox();
    const bool matches_x
        = rect.dx() == master->getWidth() || rect.dx() == master->getHeight();
    const bool matches_y
        = rect.dy() == master->getWidth() || rect.dy() == master->getHeight();
    return !matches_x && !matches_y;
  };
  for (auto& [layer, layer_pins] : pins_by_layer) {
    std::erase_if(layer_pins, remove_filter);
  }

  std::vector<odb::dbBox*> pins;
  odb::dbTechLayer* top_layer = nullptr;
  for (const auto& [layer, layer_pins] : pins_by_layer) {
    if (layer_pins.empty()) {
      continue;
    }

    bool use_pins = false;
    if (top_layer == nullptr) {
      use_pins = true;
    } else {
      if (top_layer->getRoutingLevel() < layer->getRoutingLevel()) {
        use_pins = true;
      }
    }
    if (use_pins) {
      pins = layer_pins;
      top_layer = layer;
    }
  }

  if (top_layer == nullptr) {
    return {};
  }

  odb::dbTechLayer* routing_layer = top_layer;
  do {
    routing_layer = routing_layer->getUpperLayer();
  } while (routing_layer != nullptr && routing_layer->getRoutingLevel() == 0);

  if (routing_layer == nullptr) {
    return {};
  }

  for (auto* obs : master->getObstructions()) {
    auto* obs_layer = obs->getTechLayer();
    if (obs_layer == nullptr) {
      continue;
    }
    if (obs_layer->getNumber() > routing_layer->getNumber()) {
      // pins will be obstructed
      return {};
    }
  }
  for (auto* mterm : master->getMTerms()) {
    for (auto* mpin : mterm->getMPins()) {
      for (auto* geo : mpin->getGeometry()) {
        auto* geo_layer = geo->getTechLayer();
        if (geo_layer == nullptr) {
          continue;
        }
        if (geo_layer->getNumber() > routing_layer->getNumber()) {
          // pins might be obstructed
          return {};
        }
        if (geo_layer->getNumber() == routing_layer->getNumber()) {
          for (auto* pin : pins) {
            if (pin->getBox().intersects(geo->getBox())) {
              // pins will be obstructed
              return {};
            }
          }
        }
      }
    }
  }

  if (pad_edge_ == odb::dbDirection::EAST
      || pad_edge_ == odb::dbDirection::WEST) {
    setDirection(odb::dbTechLayerDir::HORIZONTAL);
  } else if (pad_edge_ == odb::dbDirection::SOUTH
             || pad_edge_ == odb::dbDirection::NORTH) {
    setDirection(odb::dbTechLayerDir::VERTICAL);
  } else {
    return {};
  }
  setLayer(routing_layer);
  if (!pins.empty()) {
    type_ = ConnectionType::kOverPads;
  }
  return pins;
}

void PadDirectConnectionStraps::report() const
{
  auto* logger = getLogger();

  logger->report("  Type: {}", typeToString(type()));
  logger->report("    Pin: {}", getName());
  std::string connection_type = "Unknown";
  switch (type_) {
    case ConnectionType::kNone:
      connection_type = "None";
      break;
    case ConnectionType::kEdge:
      connection_type = "Edge";
      break;
    case ConnectionType::kOverPads:
      connection_type = "Over pads";
      break;
  }
  logger->report("    Connection type: {}", connection_type);
  if (type_ == ConnectionType::kEdge) {
    logger->report("    Edge: {}", pad_edge_.getString());
  }
  logger->report("    Net: {}", iterm_->getNet()->getName());
}

std::string PadDirectConnectionStraps::getName() const
{
  return iterm_->getName();
}

bool PadDirectConnectionStraps::isConnectHorizontal() const
{
  return pad_edge_ == odb::dbDirection::WEST
         || pad_edge_ == odb::dbDirection::EAST;
}

void PadDirectConnectionStraps::makeShapes(
    const Shape::ShapeTreeMap& other_shapes)
{
  debugPrint(getLogger(),
             utl::PDN,
             "Make",
             1,
             "Direct connect pin start of make shapes for {}",
             getName());
  target_shapes_.clear();
  target_pin_shape_.clear();
  switch (type_) {
    case ConnectionType::kNone:
      break;
    case ConnectionType::kEdge:
      makeShapesFacingCore(other_shapes);
      break;
    case ConnectionType::kOverPads:
      // connections over the pads are built as a group in make()
      break;
  }
}

ShapePtr PadDirectConnectionStraps::getClosestShape(
    const Shape::ShapeTree& search_shapes,
    const odb::Rect& pin_shape,
    odb::dbNet* net) const
{
  auto* block = iterm_->getInst()->getBlock();
  const odb::Rect die_rect = block->getDieArea();

  // generate search box
  odb::Rect search_rect = pin_shape;
  if (isConnectHorizontal()) {
    search_rect.set_xlo(die_rect.xMin());
    search_rect.set_xhi(die_rect.xMax());
  } else {
    search_rect.set_ylo(die_rect.yMin());
    search_rect.set_yhi(die_rect.yMax());
  }

  const bool is_south = pad_edge_ == odb::dbDirection::SOUTH;
  const bool is_north = pad_edge_ == odb::dbDirection::NORTH;
  const bool is_west = pad_edge_ == odb::dbDirection::WEST;
  const bool is_east = pad_edge_ == odb::dbDirection::EAST;

  if (!(is_south || is_north || is_west || is_east)) {
    return nullptr;
  }

  ShapePtr closest_shape = nullptr;
  int closest_dist = std::numeric_limits<int>::max();

  for (auto it = search_shapes.qbegin(bgi::intersects(search_rect)
                                      && bgi::satisfies([&](const auto& other) {
                                           return other->getNet() == net
                                                  && isTargetShape(other.get());
                                         }));
       it != search_shapes.qend();
       it++) {
    const auto& shape = *it;
    const auto& shape_rect = shape->getRect();

    // check if shapes will make good intersections
    if (isConnectHorizontal()) {
      if (shape_rect.dy() < shape_rect.dx()) {
        // connection needs to be a vertical shape
        continue;
      }
      const odb::Rect intersect = shape_rect.intersect(search_rect);
      if (intersect.dy() != search_rect.dy()) {
        continue;
      }
    } else {
      if (shape_rect.dx() < shape_rect.dy()) {
        // connection needs to be a horizontal shape
        continue;
      }
      const odb::Rect intersect = shape_rect.intersect(search_rect);
      if (intersect.dx() != search_rect.dx()) {
        continue;
      }
    }

    // check if shape is closer than before
    int new_dist = std::numeric_limits<int>::max();
    if (is_west) {
      new_dist = shape_rect.xMin() - pin_shape.xMax();
    } else if (is_east) {
      new_dist = pin_shape.xMin() - shape_rect.xMax();
    } else if (is_south) {
      new_dist = shape_rect.yMin() - pin_shape.yMax();
    } else if (is_north) {
      new_dist = pin_shape.yMin() - shape_rect.yMax();
    } else {
      continue;
    }

    // determine if this is closer
    if (closest_dist > new_dist) {
      closest_shape = shape;
      closest_dist = new_dist;
    }
  }

  return closest_shape;
}

void PadDirectConnectionStraps::makeShapesFacingCore(
    const Shape::ShapeTreeMap& other_shapes)
{
  if (other_shapes.empty()) {
    return;
  }

  odb::PtrSet<odb::dbTechLayer> pin_layers;
  odb::PtrMap<odb::dbTechLayer, odb::PtrSet<odb::dbTechLayer>>
      connectable_layers;
  for (const auto& [layer, shapes] : other_shapes) {
    for (const auto& shape : shapes) {
      if (isTargetShape(shape.get())) {
        const auto layers = getGrid()->connectableLayers(layer);
        pin_layers.insert(layers.begin(), layers.end());
        for (auto* clayer : layers) {
          connectable_layers[clayer].insert(layer);
        }
      }
    }
  }

  auto* inst = iterm_->getInst();
  const odb::dbTransform transform = inst->getTransform();

  const bool is_horizontal_strap = isConnectHorizontal();

  auto* net = iterm_->getNet();
  for (auto* pin : pins_) {
    odb::Rect pin_rect = pin->getBox();
    transform.apply(pin_rect);

    auto* layer = pin->getTechLayer();
    if (pin_layers.find(layer) == pin_layers.end()) {
      // layer is not connectable to a target
      continue;
    }

    const auto& connect_layers = connectable_layers[layer];

    // find nearest target
    for (const auto& [search_layer, search_shape_tree] : other_shapes) {
      if (layer == search_layer) {
        continue;
      }
      if (connect_layers.find(search_layer) == connect_layers.end()) {
        // cannot connect to this layer
        continue;
      }

      ShapePtr closest_shape
          = getClosestShape(search_shape_tree, pin_rect, net);
      if (closest_shape == nullptr) {
        continue;
      }

      debugPrint(getLogger(),
                 utl::PDN,
                 "Pad",
                 2,
                 "Connect iterm {} ({}/{}) -> {}",
                 iterm_->getName(),
                 layer->getName(),
                 pin->getName(),
                 closest_shape->getReportText());

      odb::Rect shape_rect;
      if (!snapRectToClosestShape(closest_shape, pin_rect, shape_rect)) {
        continue;
      }

      if (layer->hasMaxWidth()) {
        const int max_width = layer->getMaxWidth();
        // check max width and adjust if needed
        if (is_horizontal_strap) {
          // shape will be horizontal
          if (shape_rect.dy() > max_width) {
            // fix width to max
            shape_rect.set_yhi(shape_rect.yMin() + max_width);
          }
        } else {
          // shape will be vertical
          if (shape_rect.dx() > max_width) {
            // fix width to max
            shape_rect.set_xhi(shape_rect.xMin() + max_width);
          }
        }
      }

      auto shape = std::make_unique<Shape>(
          layer, net, shape_rect, odb::dbWireShapeType::STRIPE);
      // use intersection of pin_rect to ensure max width limitation is
      // preserved
      shape->addITermConnection(pin_rect.intersect(shape_rect));
      const auto added = addShape(std::move(shape));
      if (added == nullptr) {
        continue;
      }

      target_shapes_[added.get()] = closest_shape.get();
    }
  }
}

std::vector<PadDirectConnectionStraps*>
PadDirectConnectionStraps::getAssociatedStraps() const
{
  const odb::dbInst* inst = iterm_->getInst();
  std::vector<PadDirectConnectionStraps*> straps;
  for (const auto& strap : getGrid()->getStraps()) {
    if (strap->type() == GridComponent::kPadConnect) {
      PadDirectConnectionStraps* pad_strap
          = dynamic_cast<PadDirectConnectionStraps*>(strap.get());
      if (pad_strap != nullptr && pad_strap->getITerm()->getInst() == inst) {
        straps.push_back(pad_strap);
      }
    }
  }

  std::ranges::sort(
      straps,
      [](PadDirectConnectionStraps* lhs, PadDirectConnectionStraps* rhs) {
        std::set<odb::Rect> lhs_pins;
        std::set<odb::Rect> rhs_pins;
        for (auto* box : lhs->getPins()) {
          lhs_pins.insert(box->getBox());
        }
        for (auto* box : rhs->getPins()) {
          rhs_pins.insert(box->getBox());
        }
        return *lhs_pins.begin() < *rhs_pins.begin();
      });

  return straps;
}

bool PadDirectConnectionStraps::make(Shape::ShapeTreeMap& shapes,
                                     Shape::ObstructionTreeMap& obstructions)
{
  if (type_ != ConnectionType::kOverPads) {
    return GridComponent::make(shapes, obstructions);
  }

  // all the connections on a pad are built together, so if any of them
  // already has a shape the group has been built
  for (auto* member : getAssociatedStraps()) {
    if (member->getShapeCount() != 0) {
      return false;
    }
  }

  if (group_attempts_ >= kMaxGroupBuildAttempts) {
    return false;
  }

  return buildGroup(shapes, obstructions);
}

bool PadDirectConnectionStraps::buildGroup(
    Shape::ShapeTreeMap& shapes,
    Shape::ObstructionTreeMap& obstructions)
{
  const std::vector<PadDirectConnectionStraps*> members = getAssociatedStraps();
  const int member_count = static_cast<int>(members.size());

  int width = 0;
  int spacing = 0;
  if (!computeOverPadLanes(member_count, width, spacing)) {
    for (auto* member : members) {
      member->group_attempts_++;
    }
    return false;
  }

  for (auto* member : members) {
    member->setWidth(width);
    member->setSpacing(spacing);
    member->Straps::checkLayerSpecifications();
  }

  // the connections compete for the same space on the pad, so hand out the
  // positions one at a time to whichever net has made the fewest connections
  // so far, which interleaves the nets across the pad instead of letting one
  // net take every position
  odb::PtrMap<odb::dbNet, int> connections;
  for (auto* member : members) {
    connections[member->iterm_->getNet()] = member->getNetConnectionCount();
  }

  std::vector<bool> handled(member_count, false);
  for (int count = 0; count < member_count; count++) {
    int next = -1;
    for (int index = 0; index < member_count; index++) {
      if (handled[index]) {
        continue;
      }
      if (next == -1
          || connections[members[index]->iterm_->getNet()]
                 < connections[members[next]->iterm_->getNet()]) {
        next = index;
      }
    }

    handled[next] = true;
    auto* member = members[next];
    member->group_attempts_++;

    if (!member->buildOverPad(next, shapes, obstructions)) {
      debugPrint(getLogger(),
                 utl::PDN,
                 "Pad",
                 2,
                 "Unable to connect {} to the ring.",
                 member->getName());
      continue;
    }

    // add the strap as soon as it is placed so the connections that follow
    // are placed knowing where it ended up
    member->addNetConnection();
    member->getObstructions(obstructions);
    member->getShapes(shapes);
    connections[member->iterm_->getNet()]++;
  }

  return getShapeCount() != 0;
}

bool PadDirectConnectionStraps::buildOverPad(
    int index,
    const Shape::ShapeTreeMap& other_shapes,
    const Shape::ObstructionTreeMap& obstructions)
{
  // the strap has to stay over the pin it is connecting to
  const bool is_horizontal = isConnectHorizontal();
  const odb::Rect pin_shape = getMergedPinShape();
  const int lane_min
      = (is_horizontal ? pin_shape.yMin() : pin_shape.xMin()) + getWidth() / 2;
  const int lane_max
      = (is_horizontal ? pin_shape.yMax() : pin_shape.xMax()) - getWidth() / 2;
  if (lane_min > lane_max) {
    return false;
  }

  // build the strap where it would historically have been placed, and if
  // that does not work walk along the pad, staying as close to the original
  // position as possible
  const TechLayer layer(getLayer());
  const int preferred = getDefaultLaneOffset(index, getWidth(), getSpacing());
  const int step = layer.snapToManufacturingGrid(
      std::max(layer.getMinIncrementStep(), getWidth() / 8), true);

  std::vector<int> offsets;
  for (int offset = layer.snapToManufacturingGrid(lane_min, true);
       offset < lane_max;
       offset += step) {
    offsets.push_back(offset);
  }
  offsets.push_back(layer.snapToManufacturingGrid(lane_max, false));
  std::ranges::sort(offsets, [preferred](int lhs, int rhs) {
    return std::abs(lhs - preferred) < std::abs(rhs - preferred);
  });
  if (preferred >= lane_min && preferred <= lane_max) {
    offsets.insert(offsets.begin(), preferred);
  }

  debugPrint(getLogger(),
             utl::PDN,
             "Pad",
             4,
             "{} can be placed between {} and {} ({} positions)",
             getName(),
             layer.dbuToMicron(lane_min),
             layer.dbuToMicron(lane_max),
             offsets.size());

  for (const int offset : offsets) {
    if (buildOverPadAt(offset, other_shapes, obstructions)) {
      return true;
    }
  }

  return false;
}

bool PadDirectConnectionStraps::buildOverPadAt(
    int offset,
    const Shape::ShapeTreeMap& other_shapes,
    const Shape::ObstructionTreeMap& obstructions)
{
  clearOverPadShapes();

  if (!makeShapeOverPad(offset, other_shapes)) {
    clearOverPadShapes();
    return false;
  }

  cutShapes(obstructions);

  if (!keepShapesReachingTarget(other_shapes)) {
    clearOverPadShapes();
    return false;
  }

  return true;
}

void PadDirectConnectionStraps::clearOverPadShapes()
{
  clearShapes();
  target_shapes_.clear();
  target_pin_shape_.clear();
  target_ = nullptr;
}

bool PadDirectConnectionStraps::keepShapesReachingTarget(
    const Shape::ShapeTreeMap& other_shapes)
{
  // cutting replaces the shapes, so rebuild the mapping to the shape being
  // connected to and drop the fragments that no longer reach anything
  target_shapes_.clear();
  target_pin_shape_.clear();

  std::vector<Shape*> remove_shapes;
  for (const auto& [layer, layer_shapes] : getShapes()) {
    for (const auto& shape : layer_shapes) {
      Shape* target = findConnectableShape(shape->getRect(), other_shapes);
      if (target == nullptr) {
        remove_shapes.push_back(shape.get());
        continue;
      }

      target_shapes_[shape.get()] = target;
      target_pin_shape_[shape.get()] = target_pin_;
    }
  }

  for (auto* shape : remove_shapes) {
    removeShape(shape);
  }

  return !target_shapes_.empty();
}

Shape* PadDirectConnectionStraps::findConnectableShape(
    const odb::Rect& rect,
    const Shape::ShapeTreeMap& other_shapes) const
{
  // prefer the shape this strap was built to reach
  if (target_ != nullptr && rect.intersects(target_->getRect())) {
    return target_.get();
  }

  // cutting may have left the strap reaching a different shape on the net
  for (const auto& [layer, layer_shapes] : other_shapes) {
    for (auto itr = layer_shapes.qbegin(bgi::intersects(rect));
         itr != layer_shapes.qend();
         itr++) {
      const ShapePtr& other = *itr;
      if (other->getNet() == iterm_->getNet()) {
        return other.get();
      }
    }
  }

  return nullptr;
}

odb::Rect PadDirectConnectionStraps::getMergedPinShape() const
{
  odb::Rect pin_shape;
  pin_shape.mergeInit();
  for (auto* pin : pins_) {
    pin_shape.merge(pin->getBox());
  }
  iterm_->getInst()->getTransform().apply(pin_shape);
  return pin_shape;
}

bool PadDirectConnectionStraps::computeOverPadLanes(int group_size,
                                                    int& width,
                                                    int& spacing) const
{
  const bool is_horizontal = isConnectHorizontal();

  const odb::Rect inst_rect = iterm_->getInst()->getBBox()->getBox();
  const int inst_width = is_horizontal ? inst_rect.dy() : inst_rect.dx();

  const int max_width = inst_width / (2 * (group_size + 1));
  const TechLayer layer(getLayer());
  const int target_width = layer.snapToManufacturingGrid(max_width, false, 2);
  if (target_width < layer.getMinWidth()) {
    // dont build anything
    debugPrint(
        getLogger(),
        utl::PDN,
        "Pad",
        3,
        "Skipping because strap would be {} and needed to be atleast {}.",
        layer.dbuToMicron(target_width),
        layer.dbuToMicron(layer.getMinWidth()));
    return false;
  }

  width = std::min(target_width, layer.getMaxWidth());
  spacing = std::max(width, layer.getSpacing(width));

  return true;
}

int PadDirectConnectionStraps::getDefaultLaneOffset(int index,
                                                    int width,
                                                    int spacing) const
{
  const bool is_horizontal = isConnectHorizontal();

  const odb::Rect inst_rect = iterm_->getInst()->getBBox()->getBox();
  const int inst_offset = is_horizontal ? inst_rect.yMin() : inst_rect.xMin();

  const TechLayer layer(getLayer());
  const int target_offset
      = layer.snapToManufacturingGrid(inst_offset + spacing + width / 2, false);

  return target_offset + index * (spacing + width);
}

bool PadDirectConnectionStraps::makeShapeOverPad(
    int offset,
    const Shape::ShapeTreeMap& other_shapes)
{
  if (other_shapes.empty()) {
    return false;
  }

  const bool is_horizontal = isConnectHorizontal();
  const TechLayer layer(getLayer());

  odb::Rect pin_shape = getMergedPinShape();
  const odb::Rect org_pin_shape = pin_shape;

  if (is_horizontal) {
    pin_shape.set_ylo(offset - getWidth() / 2);
    pin_shape.set_yhi(pin_shape.yMin() + getWidth());
  } else {
    pin_shape.set_xlo(offset - getWidth() / 2);
    pin_shape.set_xhi(pin_shape.xMin() + getWidth());
  }
  debugPrint(getLogger(),
             utl::PDN,
             "Pad",
             3,
             "Connecting {} using shape: {}",
             getName(),
             Shape::getRectText(pin_shape, layer.getLefUnits()));

  ShapePtr closest_shape = nullptr;
  for (const auto& [search_layer, layer_shapes] : other_shapes) {
    ShapePtr layer_closest_shape
        = getClosestShape(layer_shapes, pin_shape, iterm_->getNet());
    if (layer_closest_shape != nullptr) {
      closest_shape = std::move(layer_closest_shape);
    }
  }
  if (closest_shape == nullptr) {
    debugPrint(getLogger(), utl::PDN, "Pad", 3, "No connecting shape found.");
    return false;
  }

  odb::Rect shape_rect;
  if (!snapRectToClosestShape(closest_shape, pin_shape, shape_rect)) {
    return false;
  }

  auto shape = std::make_unique<Shape>(
      getLayer(), iterm_->getNet(), shape_rect, odb::dbWireShapeType::STRIPE);

  if (getDirection() != getLayer()->getDirection()) {
    shape->setAllowsNonPreferredDirectionChange();
  }
  const auto added = addShape(std::move(shape));
  if (added == nullptr) {
    return false;
  }

  target_shapes_[added.get()] = closest_shape.get();
  target_pin_shape_[added.get()] = org_pin_shape;
  target_ = std::move(closest_shape);
  target_pin_ = org_pin_shape;

  return true;
}

void PadDirectConnectionStraps::reportConnectionBalance(
    const std::vector<GridComponent*>& components)
{
  odb::PtrMap<odb::dbNet, int> connections;
  utl::Logger* logger = nullptr;
  for (auto* component : components) {
    if (component->type() != GridComponent::kPadConnect) {
      continue;
    }

    auto* pad = static_cast<PadDirectConnectionStraps*>(component);
    logger = pad->getLogger();
    connections[pad->iterm_->getNet()] += pad->getShapeCount() != 0 ? 1 : 0;
  }

  if (logger == nullptr) {
    // no pads are being connected
    return;
  }

  std::string balance;
  for (const auto& [net, count] : connections) {
    if (!balance.empty()) {
      balance += ", ";
    }
    balance += fmt::format("{} = {}", net->getName(), count);
  }

  logger->report("Pad connection balance: {}", balance);
}

int PadDirectConnectionStraps::getNetConnectionCount() const
{
  if (net_to_pin_count_ == nullptr) {
    return 0;
  }

  const auto itr = net_to_pin_count_->find(iterm_->getNet());
  if (itr == net_to_pin_count_->end()) {
    return 0;
  }

  return itr->second;
}

void PadDirectConnectionStraps::addNetConnection()
{
  if (net_to_pin_count_ == nullptr) {
    return;
  }

  (*net_to_pin_count_)[iterm_->getNet()]++;
}

bool PadDirectConnectionStraps::snapRectToClosestShape(
    const ShapePtr& closest_shape,
    const odb::Rect& pin_shape,
    odb::Rect& new_shape) const
{
  new_shape = pin_shape;
  switch (pad_edge_) {
    case odb::dbDirection::WEST:
      new_shape.set_xhi(closest_shape->getRect().xMax());
      break;
    case odb::dbDirection::EAST:
      new_shape.set_xlo(closest_shape->getRect().xMin());
      break;
    case odb::dbDirection::SOUTH:
      new_shape.set_yhi(closest_shape->getRect().yMax());
      break;
    case odb::dbDirection::NORTH:
      new_shape.set_ylo(closest_shape->getRect().yMin());
      break;
    default:
      return false;
  }

  return true;
}

void PadDirectConnectionStraps::getConnectableShapes(
    Shape::ShapeTreeMap& shapes) const
{
  if (type_ != ConnectionType::kOverPads) {
    return;
  }

  odb::dbTechLayer* pin_layer = pins_[0]->getTechLayer();
  auto& pin_shapes = shapes[pin_layer];

  for (const auto& [layer, layer_pins] :
       InstanceGrid::getInstancePins(iterm_->getInst())) {
    if (layer != pin_layer) {
      continue;
    }

    for (const auto& shape : layer_pins) {
      if (shape->getNet() != iterm_->getNet()) {
        continue;
      }

      pin_shapes.insert(shape);
    }
  }
}

void PadDirectConnectionStraps::cutShapes(
    const Shape::ObstructionTreeMap& obstructions)
{
  odb::dbInst* inst = iterm_->getInst();
  const odb::Rect inst_shape = inst->getBBox()->getBox();

  if (type_ == ConnectionType::kEdge) {
    // An edge connection is its pin carried straight out of the pad and is no
    // wider than the pin, so it comes no closer to anything behind the edge it
    // leaves through than the pin already does.  The padframe there has
    // nothing to say about it: its pins are drawn to be reached and its cells
    // to abut.  It has to be left out rather than tolerated, since pads
    // commonly draw one obstruction over the whole cell with the pins carved
    // out of it, and the spacing owed to that, by the pad or by its
    // neighbour, cuts the connection off its pin.
    const auto is_behind_edge = [this, &inst_shape](const odb::Rect& rect) {
      switch (pad_edge_) {
        case odb::dbDirection::NORTH:
          return rect.yMin() >= inst_shape.yMin();
        case odb::dbDirection::SOUTH:
          return rect.yMax() <= inst_shape.yMax();
        case odb::dbDirection::EAST:
          return rect.xMin() >= inst_shape.xMin();
        case odb::dbDirection::WEST:
          return rect.xMax() <= inst_shape.xMax();
        default:
          return false;
      }
    };
    const Grid* grid = getGrid();
    const auto obs_filter = [&is_behind_edge, grid](const ShapePtr& other) {
      switch (other->shapeType()) {
        case Shape::kPadObs:
          return !is_behind_edge(other->getRect());
        case Shape::kGridObs:
          return !static_cast<GridObsShape*>(other.get())->belongsTo(grid);
        default:
          return true;
      }
    };

    std::map<Shape*, std::vector<std::unique_ptr<Shape>>> replacement_shapes;
    for (const auto& [layer, layer_shapes] : getShapes()) {
      auto it = obstructions.find(layer);
      if (it == obstructions.end()) {
        continue;
      }
      const auto& obs = it->second;
      for (const auto& shape : layer_shapes) {
        std::vector<std::unique_ptr<Shape>> replacements;
        if (shape->cut(obs, replacements, obs_filter)) {
          replacement_shapes[shape.get()] = std::move(replacements);
        }
      }
    }
    for (auto& [shape, replacements] : replacement_shapes) {
      replaceShape(shape, replacements);
    }
    return;
  }

  Straps::cutShapes(obstructions);

  if (type_ != ConnectionType::kOverPads) {
    return;
  }

  // filter out segments that are full enclosed by the pin shape (ie doesnt
  // connect to ring)
  std::vector<Shape*> remove_shapes;
  for (const auto& [layer, layer_shapes] : getShapes()) {
    for (const auto& shape : layer_shapes) {
      if (inst_shape.contains(shape->getRect())) {
        // reject shapes that only connect to pad
        remove_shapes.push_back(shape.get());
      } else if (!inst_shape.intersects(shape->getRect())) {
        // reject shapes that do not connect to pad
        remove_shapes.push_back(shape.get());
      }
    }
  }

  // remove shapes
  for (auto* shape : remove_shapes) {
    removeShape(shape);
  }
}

void PadDirectConnectionStraps::unifyConnectionTypes(
    const std::vector<PadDirectConnectionStraps*>& straps)
{
  std::set<ConnectionType> types;
  for (auto* strap : straps) {
    if (strap->getConnectionType() == ConnectionType::kNone) {
      continue;
    }
    types.insert(strap->getConnectionType());
  }

  ConnectionType global_connection = ConnectionType::kNone;
  if (types.size() == 1) {
    global_connection = *types.begin();
  } else {
    // Multiple methods found, pick Edge
    global_connection = ConnectionType::kEdge;
  }

  for (auto* strap : straps) {
    strap->setConnectionType(global_connection);
  }
}

void PadDirectConnectionStraps::setConnectionType(ConnectionType type)
{
  if (type_ == type) {
    return;
  }

  initialize(type);
}

bool PadDirectConnectionStraps::strapViaIsObstructed(
    Shape* shape,
    const Shape::ShapeTreeMap& other_shapes,
    const Shape::ObstructionTreeMap& other_obstructions,
    bool recheck) const
{
  auto find_shape = target_shapes_.find(shape);
  if (find_shape == target_shapes_.end()) {
    return false;
  }

  Shape* target = find_shape->second;
  int layer0 = target->getLayer()->getRoutingLevel();
  int layer1 = shape->getLayer()->getRoutingLevel();
  if (layer0 > layer1) {
    std::swap(layer0, layer1);
  }
  if (layer1 - layer0 <= 1) {
    return false;
  }

  if (!shape->getRect().intersects(find_shape->second->getRect())) {
    // if new shape doesn't intersects target reject
    return true;
  }

  const odb::Rect expected_via
      = shape->getRect().intersect(find_shape->second->getRect());

  auto* tech = target->getLayer()->getTech();
  for (int layer = layer0 + 1; layer < layer1; layer++) {
    auto* tech_layer = tech->findRoutingLayer(layer);

    if (!other_obstructions.contains(tech_layer)) {
      continue;
    }
    const auto& layer_shapes = other_obstructions.at(tech_layer);
    const bool has_obstruction
        = layer_shapes.qbegin(bgi::intersects(expected_via))
          != layer_shapes.qend();

    if (has_obstruction) {
      debugPrint(
          getLogger(),
          utl::PDN,
          "Pad",
          recheck ? 4 : 3,
          "Direct connect shape {} with obstruction {} using pin {} on {}",
          Shape::getRectText(expected_via, tech->getDbUnitsPerMicron()),
          tech_layer->getName(),
          Shape::getRectText(target_pin_shape_.at(shape),
                             tech->getDbUnitsPerMicron()),
          shape->getNet()->getName());
      return true;
    }
  }

  return false;
}

bool PadDirectConnectionStraps::refineShapes(
    Shape::ShapeTreeMap& all_shapes,
    Shape::ObstructionTreeMap& all_obstructions)
{
  if (type_ != ConnectionType::kOverPads) {
    return GridComponent::refineShapes(all_shapes, all_obstructions);
  }

  std::vector<ShapePtr> refine;
  for (const auto& [layer, shapes] : getShapes()) {
    for (const auto& shape : shapes) {
      if (!strapViaIsObstructed(
              shape.get(), all_shapes, all_obstructions, false)) {
        continue;
      }

      refine.push_back(shape);
    }
  }

  if (refine.empty()) {
    return false;
  }

  const auto [first, last] = std::ranges::unique(refine.begin(), refine.end());
  refine.erase(first, last);

  for (const auto& refine_shape : refine) {
    std::unique_ptr<Shape> shape(refine_shape->copy());
    const auto& target_pin = target_pin_shape_[refine_shape.get()];
    removeShape(refine_shape.get());

    // remove from all_shapes
    auto* layer = shape->getLayer();
    all_shapes[layer].remove(refine_shape);
    all_obstructions[layer].remove(refine_shape);

    const TechLayer tech_layer(layer);
    for (int width : {getWidth(), tech_layer.getMinWidth()}) {
      setWidth(width);

      if (refineShape(shape.get(), target_pin, all_shapes, all_obstructions)) {
        // add shape to all_shapes and all_obstructions
        getObstructions(all_obstructions);
        getShapes(all_shapes);
        break;
      }
    }
  }

  return true;
}

bool PadDirectConnectionStraps::refineShape(
    Shape* shape,
    const odb::Rect& pin_shape,
    const Shape::ShapeTreeMap& all_shapes,
    const Shape::ObstructionTreeMap& all_obstructions)
{
  const TechLayer tech_layer(shape->getLayer());

  const int delta = tech_layer.getMinIncrementStep();

  int search_min;
  int search_max;

  const bool horizontal = isHorizontal();

  if (horizontal) {
    search_min = pin_shape.yMin();
    search_max = pin_shape.yMax() - getWidth();
  } else {
    search_min = pin_shape.xMin();
    search_max = pin_shape.xMax() - getWidth();
  }

  for (int check_loc = search_min; check_loc <= search_max;
       check_loc += delta) {
    odb::Rect new_rect = shape->getRect();

    if (horizontal) {
      new_rect.set_ylo(check_loc);
      new_rect.set_yhi(check_loc + getWidth());
    } else {
      new_rect.set_xlo(check_loc);
      new_rect.set_xhi(check_loc + getWidth());
    }

    std::unique_ptr<Shape> new_shape(shape->copy());
    new_shape->setRect(new_rect);

    debugPrint(getLogger(),
               utl::PDN,
               "Pad",
               4,
               "Checking new shape: {} on {}",
               Shape::getRectText(
                   new_shape->getRect(),
                   new_shape->getLayer()->getTech()->getDbUnitsPerMicron()),
               new_shape->getLayer()->getName());

    // check if legal
    if (strapViaIsObstructed(
            new_shape.get(), all_shapes, all_obstructions, true)) {
      continue;
    }
    const ShapePtr& added_shape = addShape(std::move(new_shape));
    if (added_shape != nullptr) {
      added_shape->clearITermConnections();
      added_shape->addITermConnection(
          pin_shape.intersect(added_shape->getRect()));

      // shape was added
      cutShapes(all_obstructions);

      // check if shape was removed during cutting
      if (getShapeCount() == 0) {
        continue;
      }

      return true;
    }
  }

  return false;
}

bool PadDirectConnectionStraps::isTargetShape(const Shape* shape) const
{
  // Pad direct connections run from a pad pin toward the core power grid.  They
  // must not target shapes that belong to an instance (macro) grid: those
  // stripes sit inside the core over the macro, and snapping a pad connection
  // to them drags the connection deep into the core (issue #10490).  Only
  // shapes owned by core/existing grids are valid landing targets.
  const auto* component = shape->getGridComponent();
  if (component != nullptr) {
    const auto* grid = component->getGrid();
    if (grid != nullptr && grid->type() == Grid::kInstance) {
      return false;
    }
  }

  if (target_shapes_type_) {
    return shape->getType() == target_shapes_type_.value();
  }

  switch (shape->getType().getValue()) {
    case odb::dbWireShapeType::STRIPE:
    case odb::dbWireShapeType::RING:
      return true;
    case odb::dbWireShapeType::NONE:
    case odb::dbWireShapeType::PADRING:
    case odb::dbWireShapeType::BLOCKRING:
    case odb::dbWireShapeType::FOLLOWPIN:
    case odb::dbWireShapeType::IOWIRE:
    case odb::dbWireShapeType::COREWIRE:
    case odb::dbWireShapeType::BLOCKWIRE:
    case odb::dbWireShapeType::BLOCKAGEWIRE:
    case odb::dbWireShapeType::FILLWIRE:
    case odb::dbWireShapeType::DRCFILL:
      return false;
  }

  return false;
}

///////////

namespace {

// A pin reaches further by getting longer, not by getting wider, so it grows
// along its own length.  A square pin has no length to grow along and the
// direction its layer prefers is all that is left to go on; where the layer
// states none, there is nothing to go on and no answer to give.
std::optional<bool> growsVertically(const odb::Rect& pin,
                                    odb::dbTechLayer* layer)
{
  if (pin.dy() != pin.dx()) {
    return pin.dy() > pin.dx();
  }
  switch (layer->getDirection().getValue()) {
    case odb::dbTechLayerDir::VERTICAL:
      return true;
    case odb::dbTechLayerDir::HORIZONTAL:
      return false;
    case odb::dbTechLayerDir::NONE:
      break;
  }
  return std::nullopt;
}

// True for a shape this pass has already grown out of some other pin of the
// same macro.  One is on the right net and would serve, but it is also being
// invented as the pass runs, so letting it be a target would make what each
// pin connects to depend on the order the pins come out of the LEF.  A pin is
// connected to the grid, not to another pin's way out of the macro.
bool isMacroEdgeConnection(const Shape* shape)
{
  const GridComponent* component = shape->getGridComponent();
  return component != nullptr
         && component->type() == GridComponent::kMacroEdgeConnect;
}

// Whether a direction out of a macro runs along y.  Only the four compass
// values ever reach here: odb's UP and DOWN are via directions and NONE is the
// absence of one, and none of the three is a way out of a macro.
bool isVertical(const odb::Direction2D direction)
{
  return direction == odb::north || direction == odb::south;
}

const char* directionToString(const odb::Direction2D direction)
{
  switch (direction) {
    case odb::Direction2D::North:
      return "North";
    case odb::Direction2D::South:
      return "South";
    case odb::Direction2D::East:
      return "East";
    case odb::Direction2D::West:
      return "West";
  }
  return "Unknown";
}

// The nearest shape off the face of pin that direction points out of, limited
// to the ones a via could actually be dropped on: the same net, crossing the
// pin rather than running alongside it, and covering the whole of its width.  A
// shape that already overlaps the pin is not a candidate -- it has had its
// chance at a via, and growing the pin cannot give it another.
ShapePtr findLateralTarget(const Shape::ShapeTree& shapes,
                           const odb::Rect& pin,
                           const odb::Direction2D direction,
                           const odb::Rect& die,
                           odb::dbNet* net,
                           int& distance)
{
  odb::Rect band = pin;
  switch (direction) {
    case odb::Direction2D::North:
      band.set_yhi(die.yMax());
      break;
    case odb::Direction2D::South:
      band.set_ylo(die.yMin());
      break;
    case odb::Direction2D::East:
      band.set_xhi(die.xMax());
      break;
    case odb::Direction2D::West:
      band.set_xlo(die.xMin());
      break;
  }

  const bool is_vertical = isVertical(direction);

  ShapePtr closest = nullptr;
  distance = std::numeric_limits<int>::max();
  for (auto it
       = shapes.qbegin(bgi::intersects(band)
                       && bgi::satisfies([net](const ShapePtr& other) {
                            return other->getNet() == net
                                   && !isMacroEdgeConnection(other.get());
                          }));
       it != shapes.qend();
       it++) {
    const ShapePtr& shape = *it;
    const odb::Rect& rect = shape->getRect();

    const odb::Rect overlap = rect.intersect(band);
    if (is_vertical) {
      if (rect.dx() < rect.dy() || overlap.dx() != band.dx()) {
        continue;
      }
    } else {
      if (rect.dy() < rect.dx() || overlap.dy() != band.dy()) {
        continue;
      }
    }

    int new_distance = 0;
    switch (direction) {
      case odb::Direction2D::North:
        new_distance = rect.yMin() - pin.yMax();
        break;
      case odb::Direction2D::South:
        new_distance = pin.yMin() - rect.yMax();
        break;
      case odb::Direction2D::East:
        new_distance = rect.xMin() - pin.xMax();
        break;
      case odb::Direction2D::West:
        new_distance = pin.xMin() - rect.xMax();
        break;
    }

    if (new_distance <= 0 || new_distance >= distance) {
      continue;
    }

    closest = shape;
    distance = new_distance;
  }

  return closest;
}

// A way out of a pin: the end it leaves by and the nearest target off it.
struct LateralCandidate
{
  odb::Direction2D direction;
  int distance;
  ShapePtr target;
};

// How much macro stands beyond the given end of a pin -- 0 when the pin ends
// on a wall, so that end is the way out.  Region takes an outward normal as an
// odb::Point, and this is the only thing that asks it anything, so it is also
// the only place the four directions are written as offsets.
int macroBeyond(const Region& outline,
                const odb::Rect& pin,
                const odb::Direction2D direction)
{
  switch (direction) {
    case odb::Direction2D::North:
      return outline.getMarginBeyond(pin, odb::Point(0, 1));
    case odb::Direction2D::South:
      return outline.getMarginBeyond(pin, odb::Point(0, -1));
    case odb::Direction2D::East:
      return outline.getMarginBeyond(pin, odb::Point(1, 0));
    case odb::Direction2D::West:
      return outline.getMarginBeyond(pin, odb::Point(-1, 0));
  }

  return 0;
}

// The supply pin geometry of an instance in placed coordinates, keeping the
// iterm each rectangle came from.  This is InstanceGrid::getInstancePins split
// per pin rather than per layer, because a connection is grown out of one
// rectangle of one pin.
struct InstancePinRect
{
  odb::dbITerm* iterm;
  odb::dbMPin* mpin;
  odb::dbTechLayer* layer;
  odb::Rect rect;
};

std::vector<InstancePinRect> getPinRects(odb::dbITerm* iterm,
                                         const odb::dbTransform& transform)
{
  std::vector<InstancePinRect> pins;

  const auto add = [&pins, iterm, &transform](odb::dbMPin* mpin,
                                              odb::dbTechLayer* layer,
                                              const odb::Rect& rect,
                                              const odb::dbTransform& local) {
    if (layer == nullptr || layer->getType() != odb::dbTechLayerType::ROUTING) {
      return;
    }
    odb::Rect placed = rect;
    local.apply(placed);
    transform.apply(placed);
    pins.push_back(
        {.iterm = iterm, .mpin = mpin, .layer = layer, .rect = placed});
  };

  for (auto* mpin : iterm->getMTerm()->getMPins()) {
    for (auto* box : mpin->getGeometry()) {
      if (box->isVia()) {
        // a pin drawn as a via still puts metal on the routing layers
        odb::dbTechVia* tech_via = box->getTechVia();
        if (tech_via == nullptr) {
          odb::dbVia* via = box->getBlockVia();
          if (via == nullptr) {
            continue;
          }
          const odb::dbTransform via_transform(box->getViaXY());
          for (auto* via_box : via->getBoxes()) {
            add(mpin,
                via_box->getTechLayer(),
                via_box->getBox(),
                via_transform);
          }
          continue;
        }
        const odb::dbTransform via_transform(box->getViaXY());
        for (auto* via_box : tech_via->getBoxes()) {
          add(mpin, via_box->getTechLayer(), via_box->getBox(), via_transform);
        }
        continue;
      }
      add(mpin, box->getTechLayer(), box->getBox(), odb::dbTransform());
    }
  }

  return pins;
}

}  // namespace

MacroEdgeConnectionStraps::MacroEdgeConnectionStraps(
    InstanceGrid* grid,
    odb::dbITerm* iterm,
    odb::dbTechLayer* layer,
    const odb::Rect& pin,
    const odb::Direction2D direction,
    const ShapePtr& target,
    std::shared_ptr<const Shape::ObstructionTreeMap> macro_obstructions)
    // A zero pitch is what keeps Straps from deriving a spacing from it, which
    // it would do by asking for a net count this component does not have yet.
    : Straps(grid, layer, pin.minDXDY(), /* pitch */ 0),
      iterm_(iterm),
      pin_(pin),
      direction_(direction),
      target_(target),
      macro_obstructions_(std::move(macro_obstructions))
{
  // the wire runs the way the pin grows, whatever the layer prefers
  setDirection(isVertical(direction_) ? odb::dbTechLayerDir::VERTICAL
                                      : odb::dbTechLayerDir::HORIZONTAL);
}

std::string MacroEdgeConnectionStraps::getName() const
{
  return iterm_->getName();
}

std::vector<odb::dbNet*> MacroEdgeConnectionStraps::getNets() const
{
  return {iterm_->getNet()};
}

void MacroEdgeConnectionStraps::makeShapes(
    const Shape::ShapeTreeMap& /* other_shapes */)
{
  // Land on the end of the pin the strap leaves by, and run from there to the
  // far side of the target so the via has the whole of it to be placed in.
  //
  // The landing is one strap width, which is the least metal that is itself a
  // legal piece of wire.  Covering the pin outright -- which is what a pad
  // connection does, where a pin is a short stub on the edge of the cell --
  // would connect the same two things, but on a macro pin that runs the width
  // of the body it would draw a wire from one side of the macro to the other
  // to do it.
  //
  // The landing always fits: it is the pin's shorter dimension, and the pin
  // grows along its longer one.
  const int landing = getWidth();
  odb::Rect rect = pin_;
  const odb::Rect& target = target_->getRect();
  switch (direction_) {
    case odb::Direction2D::North:
      rect.set_ylo(pin_.yMax() - landing);
      rect.set_yhi(target.yMax());
      break;
    case odb::Direction2D::South:
      rect.set_yhi(pin_.yMin() + landing);
      rect.set_ylo(target.yMin());
      break;
    case odb::Direction2D::East:
      rect.set_xlo(pin_.xMax() - landing);
      rect.set_xhi(target.xMax());
      break;
    case odb::Direction2D::West:
      rect.set_xhi(pin_.xMin() + landing);
      rect.set_xlo(target.xMin());
      break;
  }

  auto* layer = getLayer();
  if (layer->hasMaxWidth()) {
    const int max_width = layer->getMaxWidth();
    if (isHorizontal()) {
      if (rect.dy() > max_width) {
        rect.set_yhi(rect.yMin() + max_width);
      }
    } else {
      if (rect.dx() > max_width) {
        rect.set_xhi(rect.xMin() + max_width);
      }
    }
  }

  auto shape = std::make_unique<Shape>(
      layer, iterm_->getNet(), rect, odb::dbWireShapeType::STRIPE);
  // the landing, not the pin: this is what trimming may not take back, and
  // the strap only ever reaches the end of the pin it leaves by
  shape->addITermConnection(pin_.intersect(rect));

  addShape(std::move(shape));
}

void MacroEdgeConnectionStraps::cutShapes(
    const Shape::ObstructionTreeMap& obstructions)
{
  GridComponent::cutShapes(obstructions);

  // The macro's own metal is published by this grid, so the pass above
  // ignores it -- but a pin with the body of its own macro in the way cannot
  // grow out of it, and that is the case this has to stop.
  GridComponent::cutShapes(*macro_obstructions_);

  // Whatever is left has to be one piece of metal joining the pin to the
  // target: a fragment that reaches only one of them connects nothing.
  std::vector<Shape*> remove;
  for (const auto& [layer, layer_shapes] : getShapes()) {
    for (const auto& shape : layer_shapes) {
      const odb::Rect& rect = shape->getRect();
      if (!rect.overlaps(pin_) || !rect.overlaps(target_->getRect())) {
        remove.push_back(shape.get());
      }
    }
  }
  for (auto* shape : remove) {
    debugPrint(getLogger(),
               utl::PDN,
               "MacroEdge",
               2,
               "{} cannot reach {} from {}",
               getName(),
               target_->getReportText(),
               Shape::getRectText(pin_, getBlock()->getDbUnitsPerMicron()));
    removeShape(shape);
  }
}

bool MacroEdgeConnectionStraps::isConnected() const
{
  return getShapeCount() != 0;
}

bool MacroEdgeConnectionStraps::hasVias() const
{
  for (const auto& [layer, layer_shapes] : getShapes()) {
    for (const auto& shape : layer_shapes) {
      if (!shape->getVias().empty()) {
        return true;
      }
    }
  }
  return false;
}

void MacroEdgeConnectionStraps::report() const
{
  auto* logger = getLogger();

  logger->report("  Type: {}", typeToString(type()));
  logger->report("    Pin: {}", getName());
  logger->report("    Net: {}", iterm_->getNet()->getName());
  logger->report("    Layer: {}", getLayer()->getName());
  logger->report("    Direction: {}", directionToString(direction_));
  logger->report("    Target: {}", target_->getReportText());
}

void MacroEdgeConnectionStraps::connectUnreachedPins(
    InstanceGrid* grid,
    const Shape::ShapeTreeMap& global_shapes,
    Shape::ObstructionTreeMap& obstructions)
{
  odb::dbInst* inst = grid->getInstance();
  if (!inst->getMaster()->isBlock()) {
    // Only a hard macro has an edge to grow out of.  A pad is served by
    // PadDirectConnectionStraps and a cover cell is reached from above.
    return;
  }

  const std::vector<odb::dbNet*> grid_nets
      = grid->getNets(grid->startsWithPower());
  if (grid_nets.empty()) {
    return;
  }

  std::vector<ViaPtr> vias;
  grid->getVias(vias);

  // What this grid can reach is its own shapes and those of the grids built
  // before it.  The two are searched as they are rather than merged into one
  // tree: the merge would be a copy of every shape on every layer of the
  // design, per macro grid, and only the layers a pin has a connect rule to
  // are ever looked at.
  const Shape::ShapeTreeMap own_shapes = grid->getShapes();

  const auto search_layer_pair
      = [&own_shapes, &global_shapes](
            odb::dbTechLayer* layer,
            const std::function<void(const Shape::ShapeTree&)>& search) {
          const auto own = own_shapes.find(layer);
          if (own != own_shapes.end()) {
            search(own->second);
          }
          const auto global = global_shapes.find(layer);
          if (global != global_shapes.end()) {
            search(global->second);
          }
        };

  // The grids built before this one publish their straps as obstructions but
  // not their vias, and a stacked via leaves metal on every layer between the
  // two it connects.  A strap over another net's stack would short to it.
  const auto crosses_other_via
      = [&global_shapes](const MacroEdgeConnectionStraps& strap) {
          for (const auto& [layer, shapes] : strap.getShapes()) {
            for (const auto& shape : shapes) {
              const odb::Rect& obs = shape->getObstruction();
              for (const auto& [other_layer, others] : global_shapes) {
                for (auto it = others.qbegin(bgi::intersects(obs));
                     it != others.qend();
                     it++) {
                  for (const ViaPtr& via : (*it)->getVias()) {
                    if (via->getNet() != shape->getNet()
                        && via->containsIntermediateLayer(layer)
                        && via->getArea().overlaps(obs)) {
                      debugPrint(strap.getLogger(),
                                 utl::PDN,
                                 "MacroEdge",
                                 2,
                                 "{} cannot reach {} across the {} via at {}",
                                 strap.getName(),
                                 strap.target_->getReportText(),
                                 via->getDisplayText(),
                                 Shape::getRectText(
                                     via->getArea(),
                                     strap.getBlock()->getDbUnitsPerMicron()));
                      return true;
                    }
                  }
                }
              }
            }
          }
          return false;
        };

  // The macro's own metal, built once for every pin of it.
  // getDetailedInstanceObstructions attributes the metal coincident with a pin
  // to that pin's net, so a pin being grown does not block itself.
  auto macro_obstructions = std::make_shared<Shape::ObstructionTreeMap>();
  for (const auto& [layer, shapes] :
       InstanceGrid::getDetailedInstanceObstructions(inst)) {
    (*macro_obstructions)[layer]
        = Shape::ObstructionTree(shapes.begin(), shapes.end());
  }

  const odb::Rect die = grid->getBlock()->getDieArea();
  const odb::dbTransform transform = inst->getTransform();
  // the real outline of the macro, so that the notch of an L, T or U shaped
  // one is what it is -- free core area the pin beside it can grow into
  const Region outline = getInstanceOutline(inst);

  std::vector<MacroEdgeConnectionStraps*> added;
  for (auto* iterm : inst->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    if (net == nullptr
        || std::ranges::find(grid_nets, net) == grid_nets.end()) {
      continue;
    }

    const std::vector<InstancePinRect> pins = getPinRects(iterm, transform);
    for (const auto& pin : pins) {
      // The connect rules are the whole of what this pin may reach: a pin on
      // a layer with no rule out of it is not this grid's to connect.
      const odb::PtrSet<odb::dbTechLayer> connectable
          = grid->connectableLayers(pin.layer);
      if (connectable.empty()) {
        continue;
      }

      // The rectangles of one port are one piece of metal, so a connection to
      // any of them is a connection to this one as well.
      bool reached = false;
      for (const auto& port_rect : pins) {
        if (reached) {
          break;
        }
        if (port_rect.mpin != pin.mpin) {
          continue;
        }
        reached = std::ranges::any_of(vias, [&](const ViaPtr& via) {
          if (via->getNet() != net) {
            return false;
          }
          if (via->getLowerLayer() != port_rect.layer
              && via->getUpperLayer() != port_rect.layer) {
            return false;
          }
          return via->getArea().overlaps(port_rect.rect);
        });
        // A strap of the grid's own that lands on the pin is a connection too,
        // made by the metal touching rather than by a via.  A macro grid with
        // straps on the layer its pins are on routinely makes one, and growing
        // a second way out of a pin that already has one would only draw a
        // wire for the strap already there to cut back off.
        if (!reached) {
          search_layer_pair(
              port_rect.layer, [&](const Shape::ShapeTree& shapes) {
                if (reached) {
                  return;
                }
                reached = shapes.qbegin(
                              bgi::intersects(port_rect.rect)
                              && bgi::satisfies([net, &port_rect](
                                                    const ShapePtr& other) {
                                   return other->getNet() == net
                                          && !isMacroEdgeConnection(other.get())
                                          && other->getRect().overlaps(
                                              port_rect.rect);
                                 }))
                          != shapes.qend();
              });
        }
      }
      if (reached) {
        debugPrint(grid->getLogger(),
                   utl::PDN,
                   "MacroEdge",
                   2,
                   "{} on {} at {} is already connected",
                   iterm->getName(),
                   pin.layer->getName(),
                   Shape::getRectText(pin.rect,
                                      grid->getBlock()->getDbUnitsPerMicron()));
        continue;
      }

      // The way out.  The pin grows along its own length, and of its two ends
      // the one with less macro beyond it is the way out -- which on an L, T
      // or U shaped macro is what sends a pin on the wall of a notch into the
      // notch rather than back through the body behind it.  The other end is
      // not a candidate at all: growing that way is growing into the macro,
      // and a pin that cannot get out this way has no way out.
      //
      // Where the pin reaches the outline at both ends -- a stub laid across
      // a narrow leg -- both are the way out, and below the nearer target
      // decides between them.
      const std::optional<bool> vertical = growsVertically(pin.rect, pin.layer);
      if (!vertical.has_value()) {
        debugPrint(grid->getLogger(),
                   utl::PDN,
                   "MacroEdge",
                   1,
                   "{} is square on {}, which states no direction, so there is "
                   "no length to grow along",
                   iterm->getName(),
                   pin.layer->getName());
        continue;
      }
      const std::array<odb::Direction2D, 2> ends
          = *vertical ? std::array<odb::Direction2D, 2>{odb::Direction2D::North,
                                                        odb::Direction2D::South}
                      : std::array<odb::Direction2D, 2>{odb::Direction2D::East,
                                                        odb::Direction2D::West};
      const std::array<int, 2> margins
          = {macroBeyond(outline, pin.rect, ends[0]),
             macroBeyond(outline, pin.rect, ends[1])};
      const int way_out = std::min(margins[0], margins[1]);

      std::vector<odb::Direction2D> directions;
      for (size_t i = 0; i < ends.size(); i++) {
        if (margins[i] == way_out) {
          directions.push_back(ends[i]);
        }
      }

      std::vector<LateralCandidate> candidates;
      for (const odb::Direction2D direction : directions) {
        ShapePtr best_target = nullptr;
        int best_distance = std::numeric_limits<int>::max();
        for (auto* search_layer : connectable) {
          search_layer_pair(search_layer, [&](const Shape::ShapeTree& shapes) {
            int distance = 0;
            const ShapePtr target = findLateralTarget(
                shapes, pin.rect, direction, die, net, distance);
            if (target == nullptr || distance >= best_distance) {
              return;
            }
            best_target = target;
            best_distance = distance;
          });
        }

        if (best_target == nullptr) {
          debugPrint(grid->getLogger(),
                     utl::PDN,
                     "MacroEdge",
                     1,
                     "No shape {} of {} on {} to reach",
                     directionToString(direction),
                     iterm->getName(),
                     pin.layer->getName());
          continue;
        }

        candidates.push_back(
            {direction, best_distance, std::move(best_target)});
      }

      std::ranges::sort(candidates, [](const auto& lhs, const auto& rhs) {
        return lhs.distance < rhs.distance;
      });

      for (const LateralCandidate& candidate : candidates) {
        auto strap
            = std::make_unique<MacroEdgeConnectionStraps>(grid,
                                                          iterm,
                                                          pin.layer,
                                                          pin.rect,
                                                          candidate.direction,
                                                          candidate.target,
                                                          macro_obstructions);
        auto* strap_ptr = strap.get();
        grid->addStrap(std::move(strap));

        // make() adds what it built to the map it is handed; nothing reads it,
        // because this pass never targets its own output.  The obstructions
        // are the ones that matter and they are passed through.
        Shape::ShapeTreeMap built;
        strap_ptr->make(built, obstructions);
        if (!strap_ptr->isConnected() || crosses_other_via(*strap_ptr)) {
          // Nothing survived.  Where the pin is out at both ends there is a
          // second candidate to fall back on; otherwise this pin has no way
          // out and is left alone.  A strap that would short to another net's
          // via is withdrawn the same way.
          strap_ptr->removeObstructions(obstructions);
          grid->removeStrap(strap_ptr);
          continue;
        }

        debugPrint(grid->getLogger(),
                   utl::PDN,
                   "MacroEdge",
                   1,
                   "Connecting {} on {} {} to {}",
                   iterm->getName(),
                   pin.layer->getName(),
                   directionToString(candidate.direction),
                   candidate.target->getReportText());
        added.push_back(strap_ptr);
        break;
      }
    }
  }

  if (added.empty()) {
    return;
  }

  grid->makeVias(global_shapes, obstructions);

  // A strap whose via was not built connects the pin to nothing, and nothing
  // downstream will take it back: the landing on the pin counts as a
  // connection, so the shape does not look floating and trimming keeps it.
  // Withdraw it here, where it is still ours to withdraw.
  for (auto* strap : added) {
    if (strap->hasVias()) {
      continue;
    }
    debugPrint(grid->getLogger(),
               utl::PDN,
               "MacroEdge",
               1,
               "Withdrawing {}: no via was built to {}",
               strap->getName(),
               strap->target_->getReportText());
    strap->removeObstructions(obstructions);
    grid->removeStrap(strap);
  }
}

////////

RepairChannelStraps::RepairChannelStraps(
    Grid* grid,
    Straps* target,
    odb::dbTechLayer* connect_to,
    const Shape::ObstructionTreeMap& other_shapes,
    const odb::PtrSet<odb::dbNet>& nets,
    const odb::Rect& area,
    const odb::Rect& available_area,
    const odb::Rect& obs_check_area)
    : Straps(grid,
             target->getLayer(),
             target->getWidth(),
             0,
             target->getSpacing(),
             1),
      nets_(nets),
      connect_to_(connect_to),
      area_(area),
      available_area_(available_area),
      obs_check_area_(obs_check_area)
{
  // use snap to grid
  setSnapToGrid(true);

  // set start and end points of straps to match area
  if (isHorizontal()) {
    setStrapStartEnd(area_.xMin(), area_.xMax());
  } else {
    setStrapStartEnd(area_.yMin(), area_.yMax());
  }

  odb::dbTechLayerDir connect_direction = connect_to->getDirection();
  // find the connecting strap and use it's direction
  for (const auto& comp : grid->getStraps()) {
    if (comp->getLayer() == connect_to) {
      connect_direction = comp->getDirection();
    }
  }

  if (connect_direction == odb::dbTechLayerDir::NONE) {
    // Assume this layer is horizontal if not set
    connect_direction = odb::dbTechLayerDir::HORIZONTAL;
  }

  if (connect_direction == getDirection()) {
    debugPrint(
        getLogger(),
        utl::PDN,
        "Channel",
        1,
        "Reject repair channel due to layer directions {} ({} / {}) -> {} ({})",
        connect_to->getName(),
        connect_to->getDirection().getString(),
        connect_direction.getString(),
        getLayer()->getName(),
        getDirection().getString());
    invalid_ = true;
  }

  if (!invalid_) {
    determineParameters(other_shapes);
  }

  if (invalid_) {
    const TechLayer layer(getLayer());
    debugPrint(getLogger(),
               utl::PDN,
               "Channel",
               1,
               "Cannot repair channel {} on {} with straps on {} for: {}",
               Shape::getRectText(area_, layer.getLefUnits()),
               connect_to_->getName(),
               layer.getName(),
               getNetString());
  }
}

int RepairChannelStraps::getMaxLength() const
{
  const odb::Rect core = getGrid()->getDomainArea();
  if (isHorizontal()) {
    return core.dx();
  }
  return core.dy();
}

bool RepairChannelStraps::isAtEndOfRepairOptions() const
{
  const TechLayer layer(getLayer());
  if (getWidth() != layer.getMinWidth()) {
    return false;
  }

  if (getSpacing() > layer.getSpacing(getWidth(), getMaxLength())) {
    return false;
  }

  return true;
}

void RepairChannelStraps::continueRepairs(
    const Shape::ObstructionTreeMap& other_shapes)
{
  if (isAtEndOfRepairOptions()) {
    // every width and spacing has been tried, so there is nothing to continue
    return;
  }

  clearShapes();

  const TechLayer layer(getLayer());
  const int min_width = layer.getMinWidth();

  // isAtEndOfRepairOptions() reports the end of the width and spacing sequence
  // that determineParameters() walks, so this must advance that sequence on
  // every call or the end is never reached. determineParameters() alone is not
  // enough: it keeps the current parameters when they already fit, which for a
  // strap already at the minimum width leaves everything unchanged and makes
  // repairGridChannels() rebuild the same strap forever.
  if (getWidth() > min_width) {
    const int next_width = getNextWidth();
    debugPrint(
        getLogger(),
        utl::PDN,
        "Channel",
        1,
        "Continue repair at {} on {} with straps on {} for {}: changing width "
        "from {} um to {} um",
        Shape::getRectText(area_, getBlock()->getDbUnitsPerMicron()),
        connect_to_->getName(),
        getLayer()->getName(),
        getNetString(),
        getWidth() / static_cast<double>(getBlock()->getDbUnitsPerMicron()),
        next_width / static_cast<double>(getBlock()->getDbUnitsPerMicron()));
    setWidth(next_width);
  } else {
    // the width is at the layer minimum, so the spacing is all that is left
    const int next_spacing = layer.getSpacing(min_width, getMaxLength());
    debugPrint(
        getLogger(),
        utl::PDN,
        "Channel",
        1,
        "Continue repair at {} on {} with straps on {} for {}: changing "
        "spacing from {} um to {} um",
        Shape::getRectText(area_, getBlock()->getDbUnitsPerMicron()),
        connect_to_->getName(),
        getLayer()->getName(),
        getNetString(),
        getSpacing() / static_cast<double>(getBlock()->getDbUnitsPerMicron()),
        next_spacing / static_cast<double>(getBlock()->getDbUnitsPerMicron()));
    setSpacing(next_spacing);
  }

  determineParameters(other_shapes);
}

void RepairChannelStraps::determineParameters(
    const Shape::ObstructionTreeMap& obstructions)
{
  debugPrint(
      getLogger(),
      utl::PDN,
      "Channel",
      1,
      "Determining channel parameters for {} on {} with straps on {} for {}",
      Shape::getRectText(area_, getBlock()->getDbUnitsPerMicron()),
      connect_to_->getName(),
      getLayer()->getName(),
      getNetString());
  const int max_length = getMaxLength();
  int area_width = 0;
  if (isHorizontal()) {
    area_width = available_area_.dy();
  } else {
    area_width = available_area_.dx();
  }

  auto check = [this, &area_width, &obstructions]() -> bool {
    const int group_width = getStrapGroupWidth();
    if (group_width > area_width) {
      debugPrint(
          getLogger(),
          utl::PDN,
          "Channel",
          2,
          "Failed on channel width check, group {:.4f} and channel {:.4f}.",
          group_width / static_cast<double>(getBlock()->getDbUnitsPerMicron()),
          area_width / static_cast<double>(getBlock()->getDbUnitsPerMicron()));
      return false;
    }
    const bool done = determineOffset(obstructions);
    debugPrint(
        getLogger(), utl::PDN, "Channel", 2, "Determine offset: {}", done);
    return done;
  };

  if (check()) {
    // straps already fit
    return;
  }

  const TechLayer layer(getLayer());

  // adjust spacing first to minimum spacing for the given width
  setSpacing(layer.getSpacing(getWidth(), max_length));

  debugPrint(getLogger(),
             utl::PDN,
             "Channel",
             2,
             "Adjust spacing to {:.4f} um.",
             layer.dbuToMicron(getSpacing()));
  if (check()) {
    // adjusting spacing works
    return;
  }

  const int min_width = layer.getMinWidth();
  while (getWidth() > min_width) {
    // adjust the width and spacing until something works
    const int new_width = getNextWidth();
    setWidth(new_width);
    setSpacing(layer.getSpacing(new_width, max_length));

    debugPrint(getLogger(),
               utl::PDN,
               "Channel",
               2,
               "Adjust width to {:.4f} um and spacing to {:.4f} um.",
               layer.dbuToMicron(getWidth()),
               layer.dbuToMicron(getSpacing()));
    if (check()) {
      return;
    }
  }

  // unable to determine how to place repair straps
  invalid_ = true;
}

bool RepairChannelStraps::determineOffset(
    const Shape::ObstructionTreeMap& obstructions,
    int extra_offset,
    int bisect_dist,
    int level)
{
  const TechLayer layer(getLayer());
  const bool is_horizontal = isHorizontal();
  const int group_width = getStrapGroupWidth();
  int offset = -group_width / 2 + extra_offset;
  if (is_horizontal) {
    offset += 0.5 * (available_area_.yMin() + available_area_.yMax());
  } else {
    offset += 0.5 * (available_area_.xMin() + available_area_.xMax());
  }
  const int half_width = getWidth() / 2;
  offset += half_width;
  offset = layer.snapToManufacturingGrid(offset);

  odb::Rect estimated_straps;
  const int strap_start = offset - half_width;
  if (is_horizontal) {
    estimated_straps = odb::Rect(available_area_.xMin(),
                                 strap_start,
                                 available_area_.xMax(),
                                 strap_start + group_width);
  } else {
    estimated_straps = odb::Rect(strap_start,
                                 available_area_.yMin(),
                                 strap_start + group_width,
                                 available_area_.yMax());
  }

  debugPrint(
      getLogger(),
      utl::PDN,
      "Channel",
      3,
      "Estimating strap to be {} within {}.",
      Shape::getRectText(estimated_straps, getBlock()->getDbUnitsPerMicron()),
      Shape::getRectText(available_area_, getBlock()->getDbUnitsPerMicron()));

  // check if straps will fit
  if (is_horizontal) {
    if (estimated_straps.dy() > available_area_.dy()) {
      return false;
    }
    if (estimated_straps.yMin() < available_area_.yMin()
        || estimated_straps.yMax() > available_area_.yMax()) {
      return false;
    }
  } else {
    if (estimated_straps.dx() > available_area_.dx()) {
      return false;
    }
    if (estimated_straps.xMin() < available_area_.xMin()
        || estimated_straps.xMax() > available_area_.xMax()) {
      return false;
    }
  }

  // check if straps will intersect anything on the layers below
  std::vector<odb::dbTechLayer*> check_layers;
  for (odb::dbTechLayer* next_layer = connect_to_->getUpperLayer();
       next_layer != getLayer();) {
    if (next_layer->getRoutingLevel() != 0) {
      check_layers.push_back(next_layer);
    }

    next_layer = next_layer->getUpperLayer();
  }
  check_layers.push_back(getLayer());

  Shape estimated_shape(getLayer(), estimated_straps, Shape::kShape);
  estimated_shape.generateObstruction();

  bool has_obs = false;
  odb::Rect obs_check = estimated_shape.getObstruction();
  if (is_horizontal) {
    obs_check.set_xlo(obs_check_area_.xMin());
    obs_check.set_xhi(obs_check_area_.xMax());
  } else {
    obs_check.set_ylo(obs_check_area_.yMin());
    obs_check.set_yhi(obs_check_area_.yMax());
  }
  auto check_obstructions
      = [&obs_check](const Shape::ObstructionTree& shapes) -> bool {
    for (auto itr = shapes.qbegin(bgi::intersects(obs_check));
         itr != shapes.qend();
         itr++) {
      const auto& shape = *itr;
      if (obs_check.overlaps(shape->getObstruction())) {
        return true;
      }
    }
    return false;
  };
  for (auto* layer : check_layers) {
    if (obstructions.contains(layer)) {
      // obstructions possible on this layer
      const auto& shapes = obstructions.at(layer);
      if (check_obstructions(shapes)) {
        has_obs = true;
        // found an obstruction, so it is safe to stop
        break;
      }
    }
  }
  if (has_obs) {
    // obstruction found, so try looking for a different offset
    int new_bisect_dist;
    if (bisect_dist == 0) {
      // first time, so use offset of width / 4
      const int width
          = is_horizontal ? available_area_.dy() : available_area_.dx();
      new_bisect_dist = width / 4;
    } else {
      // not first time, so search half the distance of the current bisection.
      new_bisect_dist = bisect_dist / 2;
    }
    new_bisect_dist = layer.snapToManufacturingGrid(new_bisect_dist);

    if (new_bisect_dist == 0) {
      // no more searches possible
      return false;
    }

    debugPrint(getLogger(),
               utl::PDN,
               "ChannelBisect",
               1,
               "Current level {}, offset {:.4f} um, group width {:.4f} um.",
               level,
               layer.dbuToMicron(extra_offset),
               layer.dbuToMicron(group_width));
    debugPrint(getLogger(),
               utl::PDN,
               "ChannelBisect",
               2,
               "  Bisect distance {:.4f} um, low {:.4f} um, high {:.4f} um.",
               layer.dbuToMicron(new_bisect_dist),
               layer.dbuToMicron(extra_offset - new_bisect_dist),
               layer.dbuToMicron(extra_offset + new_bisect_dist));
    // check lower range first
    if (determineOffset(obstructions,
                        extra_offset - new_bisect_dist,
                        new_bisect_dist,
                        level + 1)) {
      return true;
    }
    // check higher range next
    if (determineOffset(obstructions,
                        extra_offset + new_bisect_dist,
                        new_bisect_dist,
                        level + 1)) {
      return true;
    }

    // no offset found
    return false;
  }

  const odb::Rect core = getGrid()->getDomainArea();
  if (is_horizontal) {
    offset -= core.yMin();
  } else {
    offset -= core.xMin();
  }

  // apply offset found
  setOffset(offset);

  return checkLayerOffsetSpecification(false);
}

std::vector<odb::dbNet*> RepairChannelStraps::getNets() const
{
  std::vector<odb::dbNet*> nets(nets_.begin(), nets_.end());

  return nets;
}

void RepairChannelStraps::cutShapes(
    const Shape::ObstructionTreeMap& obstructions)
{
  Straps::cutShapes(obstructions);

  // filter out cut segments that do not overlap with the area
  std::vector<Shape*> remove_shapes;
  for (const auto& [layer, layer_shapes] : getShapes()) {
    for (const auto& shape : layer_shapes) {
      if (!shape->getRect().intersects(obs_check_area_)) {
        remove_shapes.push_back(shape.get());
      }
    }
  }

  // remove shapes
  for (auto* shape : remove_shapes) {
    removeShape(shape);
  }

  // determine min/max
  odb::Rect region;
  region.mergeInit();
  for (const auto& [layer, layer_shapes] : getShapes()) {
    for (const auto& shape : layer_shapes) {
      region.merge(shape->getRect());
    }
  }
  if (!region.isInverted()) {
    if (isHorizontal()) {
      setStrapStartEnd(region.xMin(), region.xMax());
    } else {
      setStrapStartEnd(region.yMin(), region.yMax());
    }
  }
}

void RepairChannelStraps::report() const
{
  Straps::report();

  auto* block = getGrid()->getBlock();
  auto* logger = getLogger();

  logger->report("    Repair area: {}",
                 Shape::getRectText(area_, block->getDbUnitsPerMicron()));
  logger->report("    Nets: {}", getNetString());
}

Straps* RepairChannelStraps::getTargetStrap(Grid* grid, odb::dbTechLayer* layer)
{
  odb::PtrSet<odb::dbTechLayer> connects_to;
  for (const auto& connect : grid->getConnect()) {
    if (connect->getLowerLayer() == layer) {
      connects_to.insert(connect->getUpperLayer());
    }
  }

  if (connects_to.empty()) {
    return nullptr;
  }

  Straps* lowest_target = nullptr;

  for (const auto& strap : grid->getStraps()) {
    if (strap->type() != GridComponent::kStrap) {
      continue;
    }

    if (connects_to.find(strap->getLayer()) != connects_to.end()) {
      if (lowest_target == nullptr) {
        lowest_target = strap.get();
      } else {
        if (strap->getLayer()->getNumber()
            < lowest_target->getLayer()->getNumber()) {
          lowest_target = strap.get();
        }
      }
    }
  }

  debugPrint(grid->getLogger(),
             utl::PDN,
             "Channel",
             2,
             "Target strap for repair on layer {} is on layer {}.",
             layer->getName(),
             lowest_target == nullptr ? "\"not found\""
                                      : lowest_target->getLayer()->getName());

  return lowest_target;
}

odb::dbTechLayer* RepairChannelStraps::getHighestStrapLayer(Grid* grid)
{
  odb::dbTechLayer* highest_layer = nullptr;
  for (const auto& strap : grid->getStraps()) {
    if (strap->type() != GridComponent::kStrap) {
      // only look for straps
      continue;
    }
    auto* strap_layer = strap->getLayer();
    if (highest_layer == nullptr) {
      highest_layer = strap_layer;
    } else {
      if (strap_layer == nullptr) {
        continue;
      }

      if (strap_layer->getRoutingLevel() > highest_layer->getRoutingLevel()) {
        highest_layer = strap_layer;
      }
    }
  }

  debugPrint(
      grid->getLogger(),
      utl::PDN,
      "Channel",
      2,
      "Highest strap layer in grid {} is: {}.",
      grid->getName(),
      highest_layer == nullptr ? "\"not found\"" : highest_layer->getName());

  return highest_layer;
}

odb::dbTechLayer* RepairChannelStraps::getFeedLayer(
    Grid* grid,
    odb::dbTechLayer* layer,
    odb::dbTechLayer* connect_to,
    bool& is_above)
{
  odb::dbTechLayer* above = nullptr;
  for (const auto& connect : grid->getConnect()) {
    if (connect->getLowerLayer() != layer) {
      continue;
    }
    auto* upper = connect->getUpperLayer();
    if (above == nullptr || upper->getNumber() < above->getNumber()) {
      above = upper;
    }
  }

  if (above != nullptr) {
    is_above = true;
    return above;
  }

  // At the top of the stack nothing can feed the strap from above, and two
  // parallel straps on the same layer never touch, so the only thing left to
  // reach is a strap on the layer below that crosses it.
  is_above = false;
  return connect_to;
}

// A repair strap only carries power if it reaches the grid that feeds it. The
// channel is derived from the shapes that need repairing, and for an isolated
// pocket of rows that is smaller than the pitch of the feeding layer, so a
// strap confined to it would connect the pocket to itself and to nothing else.
// Grow the channel along the strap direction until every net reaches the
// nearest shape of that same net that can power it, on both sides, so the
// repair is fed symmetrically the way an ordinary strap of that length would
// be.
void RepairChannelStraps::extendChannelToFeed(Grid* grid,
                                              RepairChannelArea& channel,
                                              const odb::Rect& grid_core)
{
  bool feed_is_above = false;
  odb::dbTechLayer* feed_layer = getFeedLayer(
      grid, channel.target->getLayer(), channel.connect_to, feed_is_above);
  if (feed_layer == nullptr) {
    return;
  }

  const auto& all_shapes = grid->getShapes();
  const auto feed_shapes = all_shapes.find(feed_layer);
  if (feed_shapes == all_shapes.end()) {
    return;
  }

  const bool is_horizontal = channel.target->isHorizontal();
  // the strap runs along the length axis and is crossed by the shapes feeding
  // it
  const auto len_lo = [is_horizontal](const odb::Rect& r) {
    return is_horizontal ? r.xMin() : r.yMin();
  };
  const auto len_hi = [is_horizontal](const odb::Rect& r) {
    return is_horizontal ? r.xMax() : r.yMax();
  };
  const auto cross_lo = [is_horizontal](const odb::Rect& r) {
    return is_horizontal ? r.yMin() : r.xMin();
  };
  const auto cross_hi = [is_horizontal](const odb::Rect& r) {
    return is_horizontal ? r.yMax() : r.xMax();
  };

  int extend_lo = len_lo(channel.area);
  int extend_hi = len_hi(channel.area);

  for (auto* net : channel.nets) {
    bool net_is_fed = false;
    int nearest_lo = std::numeric_limits<int>::min();
    int nearest_hi = std::numeric_limits<int>::max();

    for (const auto& shape : feed_shapes->second) {
      if (shape->getNet() != net) {
        // a strap can only be fed on its own net
        continue;
      }
      if (!feed_is_above && shape->getNumberOfConnectionsAbove() == 0) {
        // A strap below can only pass on power it already has, and one with
        // nothing above it has none. This also excludes the shapes of the
        // channel being repaired, which are on this layer and are exactly the
        // ones that need feeding.
        continue;
      }
      const odb::Rect& rect = shape->getRect();
      if (cross_hi(rect) < cross_lo(channel.area)
          || cross_lo(rect) > cross_hi(channel.area)) {
        // does not cross the strap, so the strap can never reach it
        continue;
      }
      if (len_hi(rect) >= len_lo(channel.area)
          && len_lo(rect) <= len_hi(channel.area)) {
        net_is_fed = true;
        break;
      }
      if (len_hi(rect) < len_lo(channel.area)) {
        nearest_lo = std::max(nearest_lo, len_lo(rect));
      } else {
        nearest_hi = std::min(nearest_hi, len_hi(rect));
      }
    }

    if (net_is_fed) {
      // leave channels that already reach the grid alone
      continue;
    }

    // reach the far edge of the feeding shape so the whole of it is crossed
    if (nearest_lo != std::numeric_limits<int>::min()
        && nearest_lo >= len_lo(grid_core)) {
      extend_lo = std::min(extend_lo, nearest_lo);
    }
    if (nearest_hi != std::numeric_limits<int>::max()
        && nearest_hi <= len_hi(grid_core)) {
      extend_hi = std::max(extend_hi, nearest_hi);
    }
  }

  if (is_horizontal) {
    channel.area.set_xlo(extend_lo);
    channel.area.set_xhi(extend_hi);
  } else {
    channel.area.set_ylo(extend_lo);
    channel.area.set_yhi(extend_hi);
  }
}

// A via of one grid into an area another grid has claimed is rejected by
// Grid::makeVias as obstructed, so a shape sitting inside such an area cannot
// be connected upward by this grid no matter where it puts a strap: the grid
// that owns the area is the one that connects it.  That is the ordinary
// arrangement for a core repair strap that lands under the ring of an instance
// grid -- the ring's own layers are in the way, and the instance grid, built
// afterwards, straps across it and vias down.
//
// The claim has to cover the whole shape.  One that only clips an end leaves
// the rest of it reachable, and that is a channel this grid can still repair.
bool RepairChannelStraps::isRouteUpOwnedByAnotherGrid(
    Grid* grid,
    const Shape* shape,
    odb::dbTechLayer* target,
    const Shape::ObstructionTreeMap& obstructions)
{
  // the layers a via from the shape up to the target has to pass through
  std::vector<odb::dbTechLayer*> layers;
  for (const auto& connect : grid->getConnect()) {
    if (connect->getLowerLayer() != shape->getLayer()
        || connect->getUpperLayer() != target) {
      continue;
    }
    const auto& intermediate = connect->getIntermediteRoutingLayers();
    layers.insert(layers.end(), intermediate.begin(), intermediate.end());
  }
  layers.push_back(target);

  // Layer by layer, because a via has to pass through every one of them: a
  // layer another grid has covered end to end blocks every position the via
  // could take, whichever layer it is.  The claims are taken together rather
  // than one at a time -- a grid claims its area as the rectangles of a
  // decomposition, and a shape alongside a rectilinear macro lies across
  // several of them.
  const odb::Rect& rect = shape->getRect();
  for (auto* layer : layers) {
    const auto find_layer = obstructions.find(layer);
    if (find_layer == obstructions.end()) {
      continue;
    }

    std::vector<odb::Rect> claimed;
    for (auto itr = find_layer->second.qbegin(bgi::intersects(rect));
         itr != find_layer->second.qend();
         itr++) {
      const auto& obs = *itr;
      if (obs->shapeType() != Shape::kGridObs) {
        continue;
      }
      const auto* grid_obs = static_cast<const GridObsShape*>(obs.get());
      if (grid_obs->belongsTo(grid)) {
        continue;
      }
      claimed.push_back(grid_obs->getRect());
    }

    if (!claimed.empty() && Region(claimed).contains(Region(rect))) {
      return true;
    }
  }

  return false;
}

std::vector<RepairChannelStraps::RepairChannelArea>
RepairChannelStraps::findRepairChannels(
    Grid* grid,
    const Shape::ShapeTree& shapes,
    odb::dbTechLayer* layer,
    const Shape::ObstructionTreeMap& obstructions)
{
  Straps* target = getTargetStrap(grid, layer);
  if (target == nullptr) {
    // no possible connect statements for this layer
    return {};
  }

  const auto grid_core = grid->getDomainBoundary();

  std::vector<Shape*> shapes_used;
  odb::geom::BoostPolygon90Set shape_set;
  for (const auto& shape : shapes) {
    if (shape->getNumberOfConnectionsAbove() != 0) {
      // shape already connected to something
      continue;
    }
    auto* grid_compomponent = shape->getGridComponent();
    if (!grid_compomponent->checkForRepairChannels()) {
      // only attempt to repair straps, followpins and earlier repairs
      continue;
    }

    if (shape->isFloating()) {
      // strap is floating and will be removed
      continue;
    }

    auto* grid_strap = dynamic_cast<Straps*>(grid_compomponent);
    if (grid_strap == nullptr) {
      continue;
    }

    if (isRouteUpOwnedByAnotherGrid(
            grid, shape.get(), target->getLayer(), obstructions)) {
      // not this grid's shape to connect
      continue;
    }

    // Bloat by the strap pitch across the strap, so neighboring straps merge
    // and the gaps left between them are the channels. A strap with no pitch
    // does not repeat, so the only distance that means anything is the one
    // between the straps of its own group; without it each net of the group
    // lands in a channel of its own and the repairs are then placed with no
    // knowledge of each other instead of as a spaced pair.
    int bloat = grid_strap->getPitch();
    if (bloat == 0) {
      bloat = grid_strap->getWidth() + grid_strap->getSpacing();
    }
    const odb::Rect bloated_shape = shape->getRect().bloat(
        bloat, grid_strap->isHorizontal() ? odb::vertical : odb::horizontal);

    shapes_used.push_back(shape.get());
    shape_set.insert(odb::geom::toPolygon90(bloated_shape));
  }

  // get all possible channel rects
  std::set<odb::Rect> channels_rects;
  for (const odb::Rect& area : odb::geom::extractRectangles(shape_set)) {
    if (area.intersects(grid_core)) {
      channels_rects.insert(area.intersect(grid_core));
    }
  }

  // setup channels with information needed to build
  std::vector<RepairChannelArea> channels;
  for (const auto& area : channels_rects) {
    RepairChannelArea channel{area, area, odb::Rect(), target, layer, {}};
    channel.obs_area.mergeInit();

    int followpin_count = 0;
    int strap_count = 0;
    int repair_count = 0;
    // find all the nets in a given repair area
    for (auto* shape : shapes_used) {
      const auto& shape_rect = shape->getRect();
      if (channel.area.overlaps(shape_rect)) {
        channel.area.merge(shape_rect);
        channel.obs_area.merge(shape_rect);
        channel.nets.insert(shape->getNet());
        if (shape->getType() == odb::dbWireShapeType::FOLLOWPIN) {
          followpin_count++;
        } else if (shape->getGridComponent()->type()
                   == GridComponent::kRepairChannel) {
          repair_count++;
        } else {
          strap_count++;
        }
      }
    }

    // all followpins must be repaired
    const bool channel_has_followpin = followpin_count >= 1;
    // an earlier repair that never reached the layer above leaves everything
    // it connects floating, so it is a channel even on its own
    const bool channel_has_repair = repair_count >= 1;
    // single straps can be skipped
    const bool channel_has_more_than_one_strap = strap_count > 1;
    if (channel_has_followpin || channel_has_repair
        || channel_has_more_than_one_strap) {
      if (!channel.area.intersects(grid_core)) {
        // channel is not in the core
        continue;
      }

      // ensure areas are inside the core
      channel.area = channel.area.intersect(grid_core);

      // a strap confined to the channel may not reach the grid above it
      extendChannelToFeed(grid, channel, grid_core);

      channel.available_area = channel.area;

      // trim area of channel if it is partially covered by an exisiting shape
      for (const auto& [layer, layer_shapes] : grid->getShapes()) {
        if (layer != channel.target->getLayer()) {
          continue;
        }

        for (auto itr = layer_shapes.qbegin(bgi::intersects(channel.area));
             itr != layer_shapes.qend();
             itr++) {
          const auto& shape = *itr;
          const auto& obs = shape->getObstruction();

          if (layer->getDirection() == odb::dbTechLayerDir::VERTICAL) {
            if (channel.available_area.xMax() > obs.xMin()
                && channel.available_area.xMax() <= obs.xMax()) {
              channel.available_area.set_xhi(obs.xMin());
            }
            if (channel.available_area.xMin() < obs.xMax()
                && channel.available_area.xMin() >= obs.xMin()) {
              channel.available_area.set_xlo(obs.xMax());
            }
          } else {
            if (channel.available_area.yMax() > obs.yMin()
                && channel.available_area.yMax() <= obs.yMax()) {
              channel.available_area.set_yhi(obs.yMin());
            }
            if (channel.available_area.yMin() < obs.yMax()
                && channel.available_area.yMin() >= obs.yMin()) {
              channel.available_area.set_ylo(obs.yMax());
            }
          }
        }
      }
      channel.obs_area = channel.obs_area.intersect(grid_core);

      channels.push_back(std::move(channel));
    }
  }

  // A run of unconnected straps that are not all the same length is not a
  // rectangle, so it is described both as a whole and as pieces of itself cut
  // along the run.  Repairing a piece first takes the rest of the run out of
  // the pass as overlapping it, and what is left is repaired in later passes
  // as separate straps, each stopping where its own piece did, which leaves
  // holes in what should be one strap.  Offer the whole run ahead of its
  // pieces, and keep the pieces behind it: a whole run that cannot be built
  // adds nothing to areas_repaired, so they still get their turn.  Every
  // channel here shares one target, which is what makes comparing them
  // meaningful.
  //
  // A channel that is contained but reaches further across the strap is a
  // different shape rather than a piece of one run -- the two halves of a jog,
  // say -- and repairing those separately is right.  The two are told apart by
  // the strap width, because a difference narrower than that cannot hold a
  // strap of its own and so describes the same row: across the tests the
  // difference is either none at all or several times the width, never in
  // between.
  const auto is_piece_of = [is_horizontal = target->isHorizontal(),
                            strap_width = target->getWidth()](
                               const RepairChannelArea& whole,
                               const RepairChannelArea& piece) {
    if (whole.area == piece.area || !whole.area.contains(piece.area)) {
      return false;
    }
    // non-negative, the containment above has been checked
    const int extra_low = is_horizontal ? piece.area.yMin() - whole.area.yMin()
                                        : piece.area.xMin() - whole.area.xMin();
    const int extra_high = is_horizontal
                               ? whole.area.yMax() - piece.area.yMax()
                               : whole.area.xMax() - piece.area.xMax();
    return extra_low < strap_width && extra_high < strap_width;
  };
  std::vector<bool> is_whole_run(channels.size(), true);
  for (std::size_t i = 0; i < channels.size(); i++) {
    is_whole_run[i] = std::none_of(
        channels.begin(),
        channels.end(),
        [&is_piece_of, &piece = channels[i]](const RepairChannelArea& whole) {
          return is_piece_of(whole, piece);
        });
  }

  std::vector<RepairChannelArea> ordered_channels;
  ordered_channels.reserve(channels.size());
  for (std::size_t i = 0; i < channels.size(); i++) {
    if (is_whole_run[i]) {
      ordered_channels.push_back(std::move(channels[i]));
    }
  }
  for (std::size_t i = 0; i < channels.size(); i++) {
    if (!is_whole_run[i]) {
      ordered_channels.push_back(std::move(channels[i]));
    }
  }

  return ordered_channels;
}

std::vector<RepairChannelStraps::RepairChannelArea>
RepairChannelStraps::findRepairChannels(
    Grid* grid,
    const Shape::ObstructionTreeMap& obstructions)
{
  odb::dbTechLayer* highest_layer = getHighestStrapLayer(grid);

  if (highest_layer == nullptr) {
    // no repairs possible
    return {};
  }

  std::vector<RepairChannelArea> channels;
  for (const auto& [layer, shapes] : grid->getShapes()) {
    if (highest_layer == layer) {
      // stop there are no possible connections above
      break;
    }

    auto layerchannels = findRepairChannels(grid, shapes, layer, obstructions);
    for (const auto& channel : layerchannels) {
      channels.push_back(channel);
    }
  }

  return channels;
}

bool RepairChannelStraps::testBuild(
    const Shape::ShapeTreeMap& local_shapes,
    const Shape::ObstructionTreeMap& obstructions)
{
  makeShapes(local_shapes);
  cutShapes(obstructions);
  return !isEmpty();
}

void RepairChannelStraps::repairGridChannels(
    Grid* grid,
    const Shape::ShapeTreeMap& global_shapes,
    Shape::ObstructionTreeMap& obstructions,
    bool allow,
    PDNRenderer* renderer)
{
  // create copy of shapes so they can be used to determine repair locations
  Shape::ShapeTreeMap local_shapes = global_shapes;

  std::set<odb::Rect> areas_repaired;

  const auto channels = findRepairChannels(grid, obstructions);
  debugPrint(grid->getLogger(),
             utl::PDN,
             "Channel",
             1,
             "Channels to repair {}.",
             channels.size());

  if (!channels.empty() && renderer != nullptr) {
    renderer->update();
    renderer->pause(fmt::format(
        "{} channel(s) to repair in {}", channels.size(), grid->getLongName()));
  }

  if (channels.empty()) {
    return;
  }

  // check for recurring channels
  for (const auto& channel : channels) {
    for (const auto& strap : grid->getStraps()) {
      if (strap->type() == GridComponent::kRepairChannel) {
        RepairChannelStraps* repair_strap
            = dynamic_cast<RepairChannelStraps*>(strap.get());
        if (repair_strap == nullptr) {
          continue;
        }
        if (repair_strap->getLayer() == channel.target->getLayer()
            && channel.area == repair_strap->getArea()) {
          if (!repair_strap->isAtEndOfRepairOptions()) {
            const std::set<odb::Rect> prev_shapes = strap->getShapeRects();

            repair_strap->addNets(channel.nets);
            repair_strap->removeShapes(local_shapes);
            repair_strap->removeObstructions(obstructions);
            repair_strap->continueRepairs(obstructions);

            if (repair_strap->testBuild(local_shapes, obstructions)) {
              strap->getShapes(local_shapes);  // need new shapes
              strap->getObstructions(obstructions);
              // a rebuild that reproduces the same shapes has not repaired
              // anything, and counting it would make repairGridChannels()
              // recurse on an unchanged grid
              if (strap->getShapeRects() != prev_shapes) {
                areas_repaired.insert(channel.area);
              }
            }
          }
        }
      }
    }
  }
  for (const auto& channel : channels) {
    bool dont_repair = false;
    for (const auto& other : areas_repaired) {
      if (channel.area.xMax() > other.xMin()
          && channel.area.xMin() < other.xMax()) {
        // channels cover similar x regions
        dont_repair = true;
        break;
      }
      if (channel.area.yMax() > other.yMin()
          && channel.area.yMin() < other.yMax()) {
        // channels cover similar y regions
        dont_repair = true;
        break;
      }
    }
    if (dont_repair) {
      debugPrint(grid->getLogger(),
                 utl::PDN,
                 "Channel",
                 1,
                 "Skipping repair at {} in {}.",
                 Shape::getRectText(channel.area,
                                    grid->getBlock()->getDbUnitsPerMicron()),
                 channel.target->getLayer()->getName());
      continue;
    }

    // A repair strap already at this channel that has run out of widths and
    // spacings has tried everything a new strap would try. Building another
    // one restarts that sequence and repairGridChannels() recurses on it, so
    // leave the channel to be reported as remaining instead.
    bool options_exhausted = false;
    for (const auto& strap : grid->getStraps()) {
      if (strap->type() != GridComponent::kRepairChannel) {
        continue;
      }
      auto* repair_strap = static_cast<RepairChannelStraps*>(strap.get());
      if (repair_strap->getLayer() == channel.target->getLayer()
          && repair_strap->getArea() == channel.area
          && repair_strap->isAtEndOfRepairOptions()) {
        options_exhausted = true;
        break;
      }
    }
    if (options_exhausted) {
      debugPrint(grid->getLogger(),
                 utl::PDN,
                 "Channel",
                 1,
                 "No repair options left at {} in {}.",
                 Shape::getRectText(channel.area,
                                    grid->getBlock()->getDbUnitsPerMicron()),
                 channel.target->getLayer()->getName());
      continue;
    }

    // create strap repair channel
    auto strap = std::make_unique<RepairChannelStraps>(grid,
                                                       channel.target,
                                                       channel.connect_to,
                                                       obstructions,
                                                       channel.nets,
                                                       channel.area,
                                                       channel.available_area,
                                                       channel.obs_area);

    if (!strap->isRepairValid()) {
      continue;
    }

    // build strap
    bool built_straps = strap->testBuild(local_shapes, obstructions);
    if (!built_straps) {
      if (!strap->isAtEndOfRepairOptions()) {
        // try to build the straps with next set of options (width / spacing)
        strap->continueRepairs(obstructions);
        built_straps = strap->testBuild(local_shapes, obstructions);
      }
    }
    if (!built_straps) {
      // try to build the straps without snapping to grid
      strap->setSnapToGrid(false);
      built_straps = strap->testBuild(local_shapes, obstructions);
    }

    if (!built_straps) {
      // nothing was built so move on
      continue;
    }

    strap->getShapes(local_shapes);  // need new shapes
    strap->getObstructions(obstructions);

    grid->addStrap(std::move(strap));
    areas_repaired.insert(channel.area);
  }

  // make the vias, repairing them as Grid::makeShapes() does: a repair strap
  // cut short by an obstruction can end partway across the shape it connects
  // to, where the via cannot be built until the strap is extended over it
  if (!areas_repaired.empty()) {
    grid->makeVias(global_shapes, obstructions, obstructions);
  }

  if (!areas_repaired.empty()) {
    // channels changed so try again
    repairGridChannels(grid, global_shapes, obstructions, allow, renderer);
  } else {
    const auto remaining_channels = findRepairChannels(grid, obstructions);
    if (!remaining_channels.empty()) {
      odb::dbMarkerCategory* tool_category
          = grid->getBlock()->findMarkerCategory("PDN");
      if (tool_category == nullptr) {
        tool_category = odb::dbMarkerCategory::create(grid->getBlock(), "PDN");
        tool_category->setSource("PDN");
      }
      odb::dbMarkerCategory* category = odb::dbMarkerCategory::createOrReplace(
          tool_category, "Repair channels");
      // if channels remain, report them and generate error
      const double dbu_to_microns = grid->getBlock()->getDbUnitsPerMicron();
      for (const auto& channel : remaining_channels) {
        std::string nets;
        for (auto* net : channel.nets) {
          if (!nets.empty()) {
            nets += ", ";
          }
          nets += net->getName();
        }
        grid->getLogger()->warn(
            utl::PDN,
            178,
            "Remaining channel {} on {} for nets: {}",
            Shape::getRectText(channel.area, dbu_to_microns),
            channel.connect_to->getName(),
            nets);

        odb::dbMarker* marker = odb::dbMarker::create(category);
        if (marker == nullptr) {
          continue;
        }
        marker->addShape(channel.area);
        for (auto* net : channel.nets) {
          marker->addSource(net);
        }
      }
      if (!allow) {
        grid->getLogger()->error(
            utl::PDN, 179, "Unable to repair all channels.");
      }
    }
  }
}

int RepairChannelStraps::getNextWidth() const
{
  const TechLayer layer(getLayer());

  int new_width = layer.snapToManufacturingGrid(getWidth() / 2, false, 2);

  // if new is smaller than min width use min width
  const int min_width = layer.getMinWidth();
  if (new_width <= min_width) {
    return min_width;
  }

  // check if width tables apply and use those
  for (auto* rule : layer.getLayer()->getTechLayerWidthTableRules()) {
    if (rule->isWrongDirection()) {
      if (getDirection() == layer.getLayer()->getDirection()) {
        continue;
      }
    } else {
      if (getDirection() != layer.getLayer()->getDirection()) {
        continue;
      }
    }

    const auto widths = rule->getWidthTable();
    if (!widths.empty()) {
      if (new_width > widths.back()) {
        continue;
      }

      int use_width = 0;
      for (int width : widths) {
        if (width <= new_width) {
          use_width = width;
        }
      }
      new_width = use_width;
    }
  }

  return new_width;
}

bool RepairChannelStraps::isEmpty() const
{
  const auto& shapes = getShapes();

  if (shapes.empty()) {
    return true;
  }

  for (const auto& [layer, layer_shapes] : shapes) {
    if (!layer_shapes.empty()) {
      return false;
    }
  }

  return true;
}

}  // namespace pdn
