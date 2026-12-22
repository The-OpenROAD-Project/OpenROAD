// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2021-2025, The OpenROAD Authors

#include "snapper.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numeric>
#include <set>
#include <utility>
#include <vector>

#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "shapes.h"
#include "utl/Logger.h"

namespace mpl {

namespace {

constexpr int kTrackSearchAttemptsLimit = 100;

// Offsets 0, +1, -1, +2, -2, ... so that the search spreads from the start.
int alternatingOffset(const int attempt)
{
  return (attempt % 2 == 1) ? (attempt + 1) / 2 : -(attempt / 2);
}

bool isCoreRow(odb::dbRow* row)
{
  return row->getDirection() == odb::dbRowDir::HORIZONTAL
         && row->getSite()->getClass() == odb::dbSiteClass::CORE;
}

}  // namespace

Snapper::Snapper(utl::Logger* logger) : logger_(logger), inst_(nullptr)
{
}

Snapper::Snapper(utl::Logger* logger, odb::dbInst* inst)
    : logger_(logger), inst_(inst)
{
}

void Snapper::snapMacro()
{
  // Fetch layer data and obstacles beforehand so we only have to do it once.
  vertical_layers_ = computeLayerDataList(odb::dbTechLayerDir::VERTICAL);
  horizontal_layers_ = computeLayerDataList(odb::dbTechLayerDir::HORIZONTAL);
  obstacles_ = findObstacles();

  if (snap_to_site_grid_ && hasMultiHeightRows()) {
    logger_->warn(utl::MPL,
                  84,
                  "Could not snap {} to the site grid. Multi-height rows are "
                  "not supported. Snapping it to the track-grid only.",
                  inst_->getName());
    snapToTracks();
  } else if (snap_to_site_grid_) {
    site_grid_ = findSiteGrid();
    snapToSites();
  } else {
    snapToTracks();
  }
}

void Snapper::setSnapToSiteGrid(const bool snap_to_site_grid)
{
  snap_to_site_grid_ = snap_to_site_grid;
}

void Snapper::setAllowOverlap(const bool allow_overlap)
{
  allow_overlap_ = allow_overlap;
}

void Snapper::snapToSites()
{
  snapToSites(odb::dbTechLayerDir::VERTICAL);
  snapToSites(odb::dbTechLayerDir::HORIZONTAL);
}

// Snaps to the site position that aligns the largest number of pins. We
// first snap the origin to its nearest site and then jump from site to site
// around it looking for the optimal position. When no site position aligns
// any pin, the track-grid snap takes over.
// We compute a "search window" per direction whose size guarantees a position
// where the lowest layer's pins are on track. If a layer has several patterns,
// we use the pattern with the smallest period.
// The period is defined as LCM(site pitch, track step of the lowest pin layer),
// As the macro may lie on the edge of the die or close to another
// macro/blockage, we search a full period on each side.
void Snapper::snapToSites(const odb::dbTechLayerDir& target_direction)
{
  const LayerDataList& layers_data_list = layerDataList(target_direction);
  const int total_pins = totalPins(layers_data_list);
  const int pitch = sitePitch(target_direction);
  const int origin = getOrigin(target_direction);
  const int start = nearestSitePosition(target_direction);
  const int window = computeSiteSearchWindow(target_direction);
  const Interval legal_range = computeLegalOriginRange(target_direction);

  std::vector<int> candidates;
  if (legal_range.min <= legal_range.max) {
    candidates.reserve(
        std::min(window, (legal_range.max - legal_range.min) / pitch + 1));
    for (int attempt = 0; attempt < window; attempt++) {
      const int position = start + alternatingOffset(attempt) * pitch;
      if (position >= legal_range.min && position <= legal_range.max) {
        candidates.push_back(position);
      }
    }
  }

  const Result best
      = findBestOrigin(candidates, layers_data_list, target_direction, true);

  if (best.origin) {
    setOrigin(*best.origin, target_direction);
    reportUnalignedPins(
        layers_data_list, target_direction, best.aligned_pins, total_pins);
  } else {
    logger_->warn(
        utl::MPL,
        82,
        "Could not snap {} to the site grid in {}. No site position around "
        "it keeps it inside the core, off other macros and blockages, and "
        "with pins on the track-grid. Snapping it to the track-grid only.",
        inst_->getName(),
        target_direction == odb::dbTechLayerDir::VERTICAL ? "x" : "y");

    setOrigin(origin, target_direction);
    snapToTracks(target_direction);
  }
}

int Snapper::nearestSitePosition(const odb::dbTechLayerDir& direction) const
{
  const int grid_origin = direction == odb::dbTechLayerDir::VERTICAL
                              ? site_grid_.origin.x()
                              : site_grid_.origin.y();
  const int pitch = sitePitch(direction);
  const double sites
      = (getOrigin(direction) - grid_origin) / static_cast<double>(pitch);

  return grid_origin + std::lround(sites) * pitch;
}

int Snapper::computeSiteSearchWindow(const odb::dbTechLayerDir& direction) const
{
  const LayerDataList& layers_data_list = layerDataList(direction);
  const int pitch = sitePitch(direction);

  int sites_per_period = 1;
  if (!layers_data_list.empty()) {
    odb::dbTrackGrid* track_grid = layers_data_list[0].track_grid;
    const int pattern_count = direction == odb::dbTechLayerDir::VERTICAL
                                  ? track_grid->getNumGridPatternsX()
                                  : track_grid->getNumGridPatternsY();

    // A grid without patterns in this direction keeps the one-site period.
    for (int i = 0; i < pattern_count; i++) {
      const int step = getTrackGridPattern(track_grid, i, direction).step;
      const int period = std::lcm(pitch, step) / pitch;
      sites_per_period = i == 0 ? period : std::min(sites_per_period, period);
    }
  }

  // One period on each side of the start, plus the start itself.
  return 2 * sites_per_period + 1;
}

void Snapper::snapToTracks()
{
  snapToTracks(odb::dbTechLayerDir::VERTICAL);
  snapToTracks(odb::dbTechLayerDir::HORIZONTAL);
}

// Snaps to the location that aligns the largest number of pins. We first align
// the lowest pin, which is closest to the origin, with its nearest track and
// then jump from track to track around it looking for the optimal location.
void Snapper::snapToTracks(const odb::dbTechLayerDir& target_direction)
{
  const LayerDataList& layers_data_list = layerDataList(target_direction);
  if (layers_data_list.empty()) {
    snapToManufacturingGrid(target_direction);
    return;
  }

  const std::vector<int>& lowest_grid_positions
      = layers_data_list[0].available_positions;
  odb::dbITerm* lowest_grid_pin = layers_data_list[0].pins[0];

  const int lowest_pin_center_pos
      = getOrigin(target_direction)
        + getPinOffset(lowest_grid_pin, target_direction);

  auto closest_pos
      = std::ranges::lower_bound(lowest_grid_positions, lowest_pin_center_pos);

  int starting_position_index
      = std::distance(lowest_grid_positions.begin(), closest_pos);
  if (starting_position_index == lowest_grid_positions.size()) {
    starting_position_index -= 1;
  }

  attemptSnapToExtraPatterns(
      starting_position_index, layers_data_list, target_direction);
}

void Snapper::snapToManufacturingGrid(const odb::dbTechLayerDir& direction)
{
  const Interval legal_range = computeLegalOriginRange(direction);
  if (legal_range.min > legal_range.max) {
    return;
  }

  const int origin
      = std::clamp(getOrigin(direction), legal_range.min, legal_range.max);
  const int manufacturing_grid
      = inst_->getDb()->getTech()->getManufacturingGrid();
  const int snapped_origin = nearestManufacturingGridPosition(origin);

  if (snapped_origin >= legal_range.min && snapped_origin <= legal_range.max) {
    setOrigin(snapped_origin, direction);
    return;
  }

  const int neighbor = snapped_origin >= origin
                           ? snapped_origin - manufacturing_grid
                           : snapped_origin + manufacturing_grid;
  if (neighbor >= legal_range.min && neighbor <= legal_range.max) {
    setOrigin(neighbor, direction);
  }
}

int Snapper::nearestManufacturingGridPosition(const int position) const
{
  const int manufacturing_grid
      = inst_->getDb()->getTech()->getManufacturingGrid();

  return std::round(position / static_cast<double>(manufacturing_grid))
         * manufacturing_grid;
}

// Site-grid snapping needs all core rows to have the same height, so that
// rotation and row offset can be ignored.
bool Snapper::hasMultiHeightRows() const
{
  std::set<int> heights;
  for (odb::dbRow* row : inst_->getBlock()->getRows()) {
    if (isCoreRow(row)) {
      heights.insert(row->getSite()->getHeight());
    }
  }

  return heights.size() > 1;
}

// The site grid of the core rows. The first core row defines it because
// multi-height rows are ruled out beforehand.
Snapper::SiteGrid Snapper::findSiteGrid()
{
  for (odb::dbRow* row : inst_->getBlock()->getRows()) {
    if (isCoreRow(row)) {
      return {.origin = row->getOrigin(), .site = row->getSite()};
    }
  }

  logger_->error(utl::MPL,
                 83,
                 "Could not snap {} to the site grid. The block has no core "
                 "rows.",
                 inst_->getName());
}

int Snapper::sitePitch(const odb::dbTechLayerDir& direction) const
{
  return direction == odb::dbTechLayerDir::VERTICAL
             ? site_grid_.site->getWidth()
             : site_grid_.site->getHeight();
}

// The other placed macros and the hard placement blockages.
std::vector<odb::Rect> Snapper::findObstacles() const
{
  std::vector<odb::Rect> obstacles;
  odb::dbBlock* block = inst_->getBlock();

  if (!allow_overlap_) {
    for (odb::dbInst* inst : block->getInsts()) {
      if (inst != inst_ && inst->isBlock() && inst->isPlaced()) {
        obstacles.push_back(inst->getBBox()->getBox());
      }
    }
  }

  for (odb::dbBlockage* blockage : block->getBlockages()) {
    if (!blockage->isSoft()) {
      obstacles.push_back(blockage->getBBox()->getBox());
    }
  }

  return obstacles;
}

Interval Snapper::computeLegalOriginRange(
    const odb::dbTechLayerDir& direction) const
{
  const bool vertical = direction == odb::dbTechLayerDir::VERTICAL;
  const odb::Rect core = inst_->getBlock()->getCoreArea();
  const odb::Rect bbox = inst_->getBBox()->getBox();

  const int macro_min = vertical ? bbox.xMin() : bbox.yMin();
  const int macro_max = vertical ? bbox.xMax() : bbox.yMax();
  const int macro_size = macro_max - macro_min;
  const int perp_min = vertical ? bbox.yMin() : bbox.xMin();
  const int perp_max = vertical ? bbox.yMax() : bbox.xMax();

  int min_ll = vertical ? core.xMin() : core.yMin();
  int max_ll = (vertical ? core.xMax() : core.yMax()) - macro_size;

  for (const odb::Rect& obstacle : obstacles_) {
    const int obs_perp_min = vertical ? obstacle.yMin() : obstacle.xMin();
    const int obs_perp_max = vertical ? obstacle.yMax() : obstacle.xMax();
    if (obs_perp_max <= perp_min || obs_perp_min >= perp_max) {
      continue;
    }

    const int obs_min = vertical ? obstacle.xMin() : obstacle.yMin();
    const int obs_max = vertical ? obstacle.xMax() : obstacle.yMax();

    // Clamp whichever side avoids the obstacle (or needs the smaller push if
    // already overlapping).
    if (obs_max - macro_min <= macro_max - obs_min) {
      min_ll = std::max(min_ll, obs_max);
    } else {
      max_ll = std::min(max_ll, obs_min - macro_size);
    }
  }

  // Shift bbox lower-left bounds to origin coordinates for the macro's
  // orientation (MY, MX, R180 place the origin on the far edge).
  const int origin_offset = getOrigin(direction) - macro_min;
  return {min_ll + origin_offset, max_ll + origin_offset};
}

Snapper::Result Snapper::findBestOrigin(const std::vector<int>& candidates,
                                        const LayerDataList& layers_data_list,
                                        const odb::dbTechLayerDir& direction,
                                        const bool require_pin_alignment)
{
  const int total_pins = totalPins(layers_data_list);
  Result best;

  for (const int position : candidates) {
    setOrigin(position, direction);

    // When pin alignment is required, a pinless macro still takes the first
    // legal position (aligned_pins == total_pins == 0).
    const int aligned_pins = totalAlignedPins(layers_data_list, direction);
    const bool is_better
        = aligned_pins > best.aligned_pins
          || (!require_pin_alignment && !best.origin)
          || (require_pin_alignment && aligned_pins == total_pins);
    if (is_better) {
      best.aligned_pins = aligned_pins;
      best.origin = position;
      if (best.aligned_pins == total_pins) {
        break;
      }
    }
  }

  return best;
}

const Snapper::LayerDataList& Snapper::layerDataList(
    const odb::dbTechLayerDir& direction) const
{
  return direction == odb::dbTechLayerDir::VERTICAL ? vertical_layers_
                                                    : horizontal_layers_;
}

int Snapper::getOrigin(const odb::dbTechLayerDir& direction) const
{
  return direction == odb::dbTechLayerDir::VERTICAL ? inst_->getOrigin().x()
                                                    : inst_->getOrigin().y();
}

void Snapper::setOrigin(const int origin,
                        const odb::dbTechLayerDir& target_direction)
{
  if (target_direction == odb::dbTechLayerDir::VERTICAL) {
    inst_->setOrigin(origin, inst_->getOrigin().y());
  } else {
    inst_->setOrigin(inst_->getOrigin().x(), origin);
  }
}

Snapper::LayerDataList Snapper::computeLayerDataList(
    const odb::dbTechLayerDir& target_direction)
{
  TrackGridToPinListMap track_grid_to_pin_list;

  odb::dbBlock* block = inst_->getBlock();

  for (odb::dbITerm* iterm : inst_->getITerms()) {
    if (iterm->getSigType().isSupply()) {
      continue;
    }

    for (odb::dbMPin* mpin : iterm->getMTerm()->getMPins()) {
      odb::dbTechLayer* layer = getPinLayer(mpin);

      if (layer->getDirection() != target_direction) {
        continue;
      }

      odb::dbTrackGrid* track_grid = block->findTrackGrid(layer);
      if (track_grid == nullptr) {
        logger_->error(
            utl::MPL, 39, "No track-grid found for layer {}", layer->getName());
      }

      track_grid_to_pin_list[track_grid].push_back(iterm);
    }
  }

  auto compare_pin_center = [&](odb::dbITerm* pin1, odb::dbITerm* pin2) {
    return (target_direction == odb::dbTechLayerDir::VERTICAL
                ? pin1->getBBox().xCenter() < pin2->getBBox().xCenter()
                : pin1->getBBox().yCenter() < pin2->getBBox().yCenter());
  };

  LayerDataList layers_data;
  for (auto& [track_grid, pins] : track_grid_to_pin_list) {
    std::vector<int> positions;
    if (target_direction == odb::dbTechLayerDir::VERTICAL) {
      track_grid->getGridX(positions);
    } else {
      track_grid->getGridY(positions);
    }
    // Pins can't align to a grid without tracks in the target direction.
    if (positions.empty()) {
      continue;
    }
    std::ranges::sort(pins, compare_pin_center);
    layers_data.push_back(LayerData{.track_grid = track_grid,
                                    .available_positions = std::move(positions),
                                    .pins = pins});
  }

  auto compare_layer_number = [](LayerData data1, LayerData data2) {
    return (data1.track_grid->getTechLayer()->getNumber()
            < data2.track_grid->getTechLayer()->getNumber());
  };
  std::ranges::sort(layers_data, compare_layer_number);

  return layers_data;
}

odb::dbTechLayer* Snapper::getPinLayer(odb::dbMPin* pin)
{
  return (*pin->getGeometry().begin())->getTechLayer();
}

int Snapper::getPinOffset(odb::dbITerm* pin,
                          const odb::dbTechLayerDir& direction) const
{
  int pin_width = 0;
  if (direction == odb::dbTechLayerDir::VERTICAL) {
    pin_width = pin->getBBox().dx();
  } else {
    pin_width = pin->getBBox().dy();
  }

  int pin_to_origin = 0;
  odb::dbMTerm* mterm = pin->getMTerm();
  if (direction == odb::dbTechLayerDir::VERTICAL) {
    pin_to_origin = mterm->getBBox().xMin();
  } else {
    pin_to_origin = mterm->getBBox().yMin();
  }

  int pin_offset = pin_to_origin + (pin_width / 2);

  const odb::dbOrientType& orientation = inst_->getOrient();
  if (direction == odb::dbTechLayerDir::VERTICAL) {
    if (orientation == odb::dbOrientType::MY
        || orientation == odb::dbOrientType::R180) {
      pin_offset = -pin_offset;
    }
  } else {
    if (orientation == odb::dbOrientType::MX
        || orientation == odb::dbOrientType::R180) {
      pin_offset = -pin_offset;
    }
  }

  return pin_offset;
}

Snapper::GridPattern Snapper::getTrackGridPattern(
    odb::dbTrackGrid* track_grid,
    const int pattern_idx,
    const odb::dbTechLayerDir& target_direction)
{
  GridPattern pattern;
  if (target_direction == odb::dbTechLayerDir::VERTICAL) {
    track_grid->getGridPatternX(
        pattern_idx, pattern.origin, pattern.count, pattern.step);
  } else {
    track_grid->getGridPatternY(
        pattern_idx, pattern.origin, pattern.count, pattern.step);
  }
  return pattern;
}

void Snapper::attemptSnapToExtraPatterns(
    const int start_index,
    const LayerDataList& layers_data_list,
    const odb::dbTechLayerDir& target_direction)
{
  const int origin = getOrigin(target_direction);
  const int total_pins = totalPins(layers_data_list);
  const int pin_offset
      = getPinOffset(layers_data_list[0].pins[0], target_direction);
  const std::vector<int>& positions = layers_data_list[0].available_positions;
  const Interval legal_range = computeLegalOriginRange(target_direction);

  std::vector<int> candidates;
  if (legal_range.min <= legal_range.max) {
    candidates.reserve(kTrackSearchAttemptsLimit + 1);
    for (int i = 0; i <= kTrackSearchAttemptsLimit; i++) {
      const int index = start_index + alternatingOffset(i);
      if (index < 0 || std::cmp_greater_equal(index, positions.size())) {
        continue;
      }
      const int candidate_origin
          = nearestManufacturingGridPosition(positions[index] - pin_offset);
      if (candidate_origin >= legal_range.min
          && candidate_origin <= legal_range.max) {
        candidates.push_back(candidate_origin);
      }
    }
  }

  Result best
      = findBestOrigin(candidates, layers_data_list, target_direction, false);

  if (best.origin) {
    setOrigin(*best.origin, target_direction);
  } else {
    setOrigin(origin, target_direction);
    snapToManufacturingGrid(target_direction);
    best.aligned_pins = totalAlignedPins(layers_data_list, target_direction);
  }
  reportUnalignedPins(
      layers_data_list, target_direction, best.aligned_pins, total_pins);
}

int Snapper::totalPins(const LayerDataList& layers_data_list)
{
  int total_pins = 0;
  for (const LayerData& data : layers_data_list) {
    total_pins += data.pins.size();
  }
  return total_pins;
}

int Snapper::totalAlignedPins(const LayerDataList& layers_data_list,
                              const odb::dbTechLayerDir& direction,
                              bool error_unaligned_right_way_on_grid)
{
  int pins_aligned = 0;

  for (auto& data : layers_data_list) {
    std::vector<int> pin_centers;
    pin_centers.reserve(data.pins.size());

    for (auto& pin : data.pins) {
      pin_centers.push_back(direction == odb::dbTechLayerDir::VERTICAL
                                ? pin->getBBox().xCenter()
                                : pin->getBBox().yCenter());
    }

    int i = 0, j = 0;
    while (i < pin_centers.size() && j < data.available_positions.size()) {
      if (pin_centers[i] == data.available_positions[j]) {
        pins_aligned++;
        i++;
      } else if (pin_centers[i] < data.available_positions[j]) {
        if (error_unaligned_right_way_on_grid
            && data.track_grid->getTechLayer()->isRightWayOnGridOnly()) {
          logger_->error(utl::MPL,
                         5,
                         "Couldn't align pin {} from the RightWayOnGridOnly "
                         "layer {} with the track-grid.",
                         data.pins[i]->getName(),
                         data.track_grid->getTechLayer()->getName());
        }

        i++;
      } else {
        j++;
      }
    }
  }
  return pins_aligned;
}

void Snapper::reportUnalignedPins(const LayerDataList& layers_data_list,
                                  const odb::dbTechLayerDir& direction,
                                  const int aligned_pins,
                                  const int total_pins)
{
  if (aligned_pins == total_pins) {
    return;
  }

  totalAlignedPins(layers_data_list, direction, true);

  logger_->warn(utl::MPL,
                2,
                "Could not align all pins of the macro {} to the track-grid. "
                "{} out of {} pins were aligned.",
                inst_->getName(),
                aligned_pins,
                total_pins);
}

}  // namespace mpl
