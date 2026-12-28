// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "pinAlignment.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace odb {

namespace {

struct LayerPins
{
  std::vector<dbTrackGrid::Pattern> patterns;
  // Pin centers across the layer direction, where its tracks are.
  std::vector<int> pin_centers;
};

using LayerToPinCentersMap = PtrMap<dbTechLayer, std::vector<int>>;

// A pin is the center of its bounding box on the layer of its first shape,
// as the macro placer aligns it.
std::vector<LayerPins> findLayerPins(dbBlock* block,
                                     const dbOrientType& orientation,
                                     const dbTechLayerDir& direction)
{
  const dbTransform transform(orientation);
  LayerToPinCentersMap layer_to_pin_centers;

  for (dbBTerm* bterm : block->getBTerms()) {
    if (!bterm->getSigType().isSupply()) {
      for (dbBPin* bpin : bterm->getBPins()) {
        dbTechLayer* layer = (*bpin->getBoxes().begin())->getTechLayer();

        if (layer->getDirection() == direction
            && layer->isRightWayOnGridOnly()) {
          // Mirrored here, as a terminal without pins has an inverted box
          // whose mirroring overflows.
          Rect bbox = bterm->getBBox();
          transform.apply(bbox);

          // Rounded down, as the macro placer's centers in positive
          // coordinates are; xCenter() rounds mirrored (negative) ones up.
          layer_to_pin_centers[layer].push_back(
              direction == dbTechLayerDir::VERTICAL
                  ? bbox.xMin() + bbox.dx() / 2
                  : bbox.yMin() + bbox.dy() / 2);
        }
      }
    }
  }

  std::vector<LayerPins> layers;

  for (auto& [layer, pin_centers] : layer_to_pin_centers) {
    dbTrackGrid* track_grid = block->findTrackGrid(layer);

    if (track_grid) {
      std::vector<dbTrackGrid::Pattern> patterns
          = track_grid->getGridPatterns(direction);

      if (!patterns.empty()) {
        layers.push_back({
            .patterns = std::move(patterns),
            .pin_centers = std::move(pin_centers),
        });
      }
    }
  }

  return layers;
}

bool areAllPinsOnTracks(const std::vector<LayerPins>& layers,
                        const int64_t shift)
{
  for (const LayerPins& layer : layers) {
    for (const int pin_center : layer.pin_centers) {
      const int64_t position = pin_center + shift;

      if (std::ranges::none_of(
              layer.patterns, [position](const dbTrackGrid::Pattern& pattern) {
                return pattern.step == 0
                           ? position == pattern.origin
                           : (position - pattern.origin) % pattern.step == 0;
              })) {
        return false;
      }
    }
  }

  return true;
}

bool canAlignAllPins(const std::vector<LayerPins>& layers)
{
  if (layers.empty()) {
    return true;
  }

  // A pattern without a step is a single track, which puts a pin on it at one
  // shift only. Alignment with the other patterns repeats every least common
  // multiple of their steps, so the shifts that put the first pin on one of
  // their tracks within one such period cover them.
  std::vector<int64_t> shifts;
  int64_t period = 1;

  for (const LayerPins& layer : layers) {
    for (const dbTrackGrid::Pattern& pattern : layer.patterns) {
      if (pattern.step == 0) {
        for (const int pin_center : layer.pin_centers) {
          shifts.push_back(int64_t{pattern.origin} - pin_center);
        }
      } else {
        period = std::lcm(period, int64_t{pattern.step});
      }
    }
  }

  const LayerPins& first_layer = layers.front();
  const int first_pin_center = first_layer.pin_centers.front();

  for (const dbTrackGrid::Pattern& pattern : first_layer.patterns) {
    if (pattern.step != 0) {
      const int64_t first_shift = int64_t{pattern.origin} - first_pin_center;

      for (int64_t shift = first_shift; shift < first_shift + period;
           shift += pattern.step) {
        shifts.push_back(shift);
      }
    }
  }

  return std::ranges::any_of(shifts, [&layers](const int64_t shift) {
    return areAllPinsOnTracks(layers, shift);
  });
}

}  // namespace

bool orientAllowsRightWayOnGridAlignment(dbBlock* block,
                                         const dbOrientType& orientation)
{
  return canAlignAllPins(
             findLayerPins(block, orientation, dbTechLayerDir::VERTICAL))
         && canAlignAllPins(
             findLayerPins(block, orientation, dbTechLayerDir::HORIZONTAL));
}

}  // namespace odb
