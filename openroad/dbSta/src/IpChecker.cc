// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025, The OpenROAD Authors

#include "db_sta/IpChecker.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Units.hh"
#include "utl/Logger.h"

namespace sta {

namespace {

enum class PinDirection
{
  kInput,
  kOutput,
  kInOut,
};

static bool getLefPinDirection(odb::dbMTerm* mterm, PinDirection& direction)
{
  switch (mterm->getIoType().getValue()) {
    case odb::dbIoType::INPUT:
      direction = PinDirection::kInput;
      return true;
    case odb::dbIoType::OUTPUT:
      direction = PinDirection::kOutput;
      return true;
    case odb::dbIoType::INOUT:
      direction = PinDirection::kInOut;
      return true;
    case odb::dbIoType::FEEDTHRU:
      return false;
  }
  return false;
}

static bool getLibertyPinDirection(LibertyPort* port, PinDirection& direction)
{
  const PortDirection* port_direction = port->direction();
  if (port_direction == nullptr || port_direction->isUnknown()
      || port_direction->isPowerGround() || port_direction->isInternal()) {
    return false;
  }

  if (port_direction->isInput()) {
    direction = PinDirection::kInput;
    return true;
  }
  if (port_direction->isOutput() || port_direction->isTristate()) {
    direction = PinDirection::kOutput;
    return true;
  }
  if (port_direction->isBidirect()) {
    direction = PinDirection::kInOut;
    return true;
  }

  return false;
}

static const char* directionName(PinDirection direction)
{
  switch (direction) {
    case PinDirection::kInput:
      return "input";
    case PinDirection::kOutput:
      return "output";
    case PinDirection::kInOut:
      return "inout";
  }
  return "unknown";
}

}  // namespace

IpChecker::IpChecker(odb::dbDatabase* db, dbSta* sta, utl::Logger* logger)
    : db_(db), sta_(sta), logger_(logger)
{
}

void IpChecker::reset()
{
  warning_count_ = 0;
  max_characterized_load_ = -1.0;
}

bool IpChecker::checkMaster(const std::string& master_name)
{
  reset();

  if (!db_) {
    logger_->warn(utl::CHK, 1, "No database loaded");
    warning_count_++;
    return false;
  }

  odb::dbMaster* master = nullptr;
  for (odb::dbLib* lib : db_->getLibs()) {
    master = lib->findMaster(master_name.c_str());
    if (master) {
      break;
    }
  }

  if (!master) {
    logger_->warn(utl::CHK, 2, "Master not found: {}", master_name);
    warning_count_++;
    return false;
  }

  checkLefMaster(master);

  if (warning_count_ > 0) {
    logger_->error(
        utl::CHK, 3, "IP Check failed with {} warnings", warning_count_);
  }

  return warning_count_ == 0;
}

bool IpChecker::checkAll()
{
  reset();

  if (!db_) {
    logger_->warn(utl::CHK, 5, "No database loaded");
    warning_count_++;
    return false;
  }

  int master_count = 0;
  for (odb::dbLib* lib : db_->getLibs()) {
    for (odb::dbMaster* master : lib->getMasters()) {
      checkLefMaster(master);
      master_count++;
    }
  }

  if (master_count == 0) {
    logger_->warn(utl::CHK, 4, "No masters found in database");
    warning_count_++;
  }

  if (warning_count_ > 0) {
    logger_->error(
        utl::CHK, 6, "IP Check failed with {} warnings", warning_count_);
  }

  return warning_count_ == 0;
}

void IpChecker::checkLefMaster(odb::dbMaster* master)
{
  if (!master) {
    return;
  }
  // Only check BLOCK macros, not standard cells.
  if (!master->isBlock()) {
    logger_->info(utl::CHK,
                  8,
                  "Skipping master {} (class is not BLOCK)",
                  master->getName());
    return;
  }

  checkManufacturingGridAlignment(master);
  checkPinManufacturingGridAlignment(master);
  checkPinRoutingGridAlignment(master);
  checkPinAccessibility(master);
  checkPolygonCount(master);
  checkAntennaInfo(master);
  checkFinFetProperty(master);
  checkPinGeometryPresence(master);
  checkPinMinDimensions(master);
  checkPinMinArea(master);
  checkLibertyPins(master);
  checkLibertyTimingArcs(master);
  checkLibertyValues(master);
}

// Macro dimensions aligned to manufacturing grid
void IpChecker::checkManufacturingGridAlignment(odb::dbMaster* master)
{
  odb::dbTech* tech = db_->getTech();
  if (!tech || !tech->hasManufacturingGrid()) {
    return;
  }

  int mfg_grid = tech->getManufacturingGrid();
  uint32_t width = master->getWidth();
  uint32_t height = master->getHeight();
  std::string master_name = master->getName();

  // Convert to microns for display
  double dbu_per_micron = tech->getDbUnitsPerMicron();
  double mfg_grid_um = mfg_grid / dbu_per_micron;

  if (width % mfg_grid != 0) {
    logger_->warn(
        utl::CHK,
        10,
        "Master {} width not aligned to manufacturing grid ({:.3f} um)",
        master_name,
        mfg_grid_um);
    warning_count_++;
  }

  if (height % mfg_grid != 0) {
    logger_->warn(
        utl::CHK,
        11,
        "Master {} height not aligned to manufacturing grid ({:.3f} um)",
        master_name,
        mfg_grid_um);
    warning_count_++;
  }
}

// Pin coordinates aligned to manufacturing grid
void IpChecker::checkPinManufacturingGridAlignment(odb::dbMaster* master)
{
  odb::dbTech* tech = db_->getTech();
  if (!tech || !tech->hasManufacturingGrid()) {
    return;
  }

  int mfg_grid = tech->getManufacturingGrid();
  double dbu_per_micron = tech->getDbUnitsPerMicron();
  double mfg_grid_um = mfg_grid / dbu_per_micron;
  std::string master_name = master->getName();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::Rect rect = box->getBox();

        // Check first misaligned edge and report
        if (rect.xMin() % mfg_grid != 0 || rect.yMin() % mfg_grid != 0
            || rect.xMax() % mfg_grid != 0 || rect.yMax() % mfg_grid != 0) {
          logger_->warn(
              utl::CHK,
              20,
              "Pin {}/{} not aligned to manufacturing grid ({:.3f} um)",
              master_name,
              mterm->getName(),
              mfg_grid_um);
          warning_count_++;
          return;  // One warning per master is enough
        }
      }
    }
  }
}

// Pin routing grid alignment
void IpChecker::checkPinRoutingGridAlignment(odb::dbMaster* master)
{
  odb::dbChip* chip = db_->getChip();
  if (!chip) {
    return;
  }

  odb::dbBlock* block = chip->getBlock();
  if (!block) {
    return;
  }

  auto track_grids = block->getTrackGrids();
  if (track_grids.empty()) {
    logger_->info(utl::CHK,
                  12,
                  "Skipping pin routing grid alignment check for {} "
                  "due to no tracks present in the design.",
                  master->getName());
    return;
  }

  std::string master_name = master->getName();

  // Collect minimum-width signal pin centers grouped by layer.
  // For horizontal routing layers the center is a Y coordinate; for vertical
  // routing layers it is an X coordinate.
  odb::PtrMap<odb::dbTechLayer, std::vector<int>> layer_pin_centers;

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    if (mterm->getSigType().isSupply()) {
      continue;
    }

    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (!layer || !layer->getRoutingLevel()) {
          continue;
        }

        odb::Rect rect = box->getBox();
        uint32_t min_width = layer->getWidth();
        bool is_horizontal
            = (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL);

        // Only check minimum-width pins. Wider pins may connect to a track
        // regardless of their center offset.
        int pin_dim = is_horizontal ? rect.dy() : rect.dx();
        if (min_width > 0 && static_cast<uint32_t>(pin_dim) > min_width) {
          continue;
        }

        int center = is_horizontal ? rect.yCenter() : rect.xCenter();
        layer_pin_centers[layer].push_back(center);
      }
    }
  }

  std::vector<LayerAlignmentConstraint> constraints;

  auto positive_mod = [](int value, int modulus) {
    int result = value % modulus;
    return result < 0 ? result + modulus : result;
  };

  // First validate alignment within each layer, then keep the translation
  // congruence required by that layer for the cross-layer check below.
  for (auto& [layer, centers] : layer_pin_centers) {
    if (centers.empty()) {
      continue;
    }

    odb::dbTrackGrid* track_grid = block->findTrackGrid(layer);
    if (!track_grid) {
      continue;
    }

    bool is_horizontal
        = (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL);
    const std::vector<odb::dbTrackGrid::Pattern> patterns
        = track_grid->getGridPatterns(is_horizontal
                                          ? odb::dbTechLayerDir::HORIZONTAL
                                          : odb::dbTechLayerDir::VERTICAL);
    if (patterns.empty()) {
      continue;
    }

    std::vector<int> origins;
    int effective_pitch = 0;
    for (const odb::dbTrackGrid::Pattern& pattern : patterns) {
      if (pattern.step > 0) {
        effective_pitch = std::gcd(effective_pitch, pattern.step);
        origins.push_back(pattern.origin);
      }
    }

    for (size_t i = 1; i < origins.size(); i++) {
      int offset_diff = std::abs(origins[i] - origins[0]);
      if (offset_diff > 0) {
        effective_pitch = std::gcd(effective_pitch, offset_diff);
      }
    }

    if (effective_pitch <= 0 || origins.empty()) {
      continue;
    }

    std::ranges::sort(centers);
    int distance_gcd = 0;
    for (size_t i = 1; i < centers.size(); i++) {
      int dist = centers[i] - centers[i - 1];
      if (dist > 0) {
        distance_gcd = std::gcd(distance_gcd, dist);
      }
    }

    if (distance_gcd > 0 && distance_gcd % effective_pitch != 0) {
      logger_->warn(utl::CHK,
                    30,
                    "Master {} signal pins on layer {} cannot be aligned "
                    "to any track pattern (pin distance GCD={} is not a "
                    "multiple of effective track pitch {})",
                    master_name,
                    layer->getName(),
                    distance_gcd,
                    effective_pitch);
      warning_count_++;
      continue;
    }

    // All track-pattern origins are congruent modulo effective_pitch because
    // origin differences participate in the GCD above. A macro translation
    // must therefore satisfy this residue for this layer.
    constraints.push_back(
        {layer,
         effective_pitch,
         positive_mod(origins[0] - centers[0], effective_pitch),
         is_horizontal});
  }

  checkCrossLayerPinRoutingGridAlignment(master_name, constraints);
}

void IpChecker::checkCrossLayerPinRoutingGridAlignment(
    const std::string& master_name,
    const std::vector<LayerAlignmentConstraint>& constraints)
{
  // A single macro translation must satisfy every layer that moves on the
  // same placement axis. By the generalized Chinese Remainder Theorem,
  // t = a (mod m) and t = b (mod n) are compatible iff a-b is divisible by
  // gcd(m, n). Horizontal routing layers constrain Y; vertical layers X.
  for (size_t i = 0; i < constraints.size(); i++) {
    for (size_t j = i + 1; j < constraints.size(); j++) {
      const auto& first = constraints[i];
      const auto& second = constraints[j];
      if (first.is_horizontal != second.is_horizontal) {
        continue;
      }

      int common_pitch = std::gcd(first.pitch, second.pitch);
      if (common_pitch <= 0) {
        continue;
      }

      int offset_delta = first.required_offset - second.required_offset;
      if (offset_delta % common_pitch != 0) {
        logger_->warn(
            utl::CHK,
            31,
            "Master {} signal pins on layers {} and {} cannot be aligned "
            "simultaneously to their track grids (required offsets {} mod {} "
            "and {} mod {})",
            master_name,
            first.layer->getName(),
            second.layer->getName(),
            first.required_offset,
            first.pitch,
            second.required_offset,
            second.pitch);
        warning_count_++;
      }
    }
  }
}

// Helper: Check if a pin has at least one accessible path
// Access can come from:
//   1. Same-layer routing (at least one edge not blocked by same-layer OBS)
//   2. Via from above (pin area not fully covered by OBS on layer above)
//   3. Via from below (pin area not fully covered by OBS on layer below)
bool IpChecker::hasAccessibleEdge(odb::dbMaster* master,
                                  const odb::Rect& pin_rect,
                                  odb::dbTechLayer* layer)
{
  int pin_routing_level = layer->getRoutingLevel();

  // Collect obstructions by relationship to pin layer
  std::vector<odb::Rect> same_layer_obs;
  std::vector<odb::Rect> above_layer_obs;
  std::vector<odb::Rect> below_layer_obs;

  for (odb::dbBox* obs : master->getObstructions()) {
    odb::dbTechLayer* obs_layer = obs->getTechLayer();
    if (!obs_layer) {
      continue;
    }
    int obs_level = obs_layer->getRoutingLevel();
    odb::Rect obs_rect = obs->getBox();

    if (obs_level == pin_routing_level) {
      same_layer_obs.push_back(obs_rect);
    } else if (obs_level == pin_routing_level + 1) {
      above_layer_obs.push_back(obs_rect);
    } else if (obs_level == pin_routing_level - 1) {
      below_layer_obs.push_back(obs_rect);
    }
  }

  // Check 1: Same-layer edge access
  // If any edge of the pin is not blocked, routing can reach it.
  // A pin edge on the macro boundary is always accessible from outside.
  if (same_layer_obs.empty()) {
    return true;  // No same-layer obstructions, all edges accessible
  }

  // Get macro bounding box (origin is always 0,0 in master coords)
  int macro_width = static_cast<int>(master->getWidth());
  int macro_height = static_cast<int>(master->getHeight());

  // An edge touching the macro boundary is accessible from outside
  bool north_on_boundary = (pin_rect.yMax() >= macro_height);
  bool south_on_boundary = (pin_rect.yMin() <= 0);
  bool east_on_boundary = (pin_rect.xMax() >= macro_width);
  bool west_on_boundary = (pin_rect.xMin() <= 0);

  if (north_on_boundary || south_on_boundary || east_on_boundary
      || west_on_boundary) {
    return true;  // Pin extends to macro boundary, accessible from outside
  }

  // For interior pins, check if any edge is free from obstructions.
  odb::Rect north_edge(
      pin_rect.xMin(), pin_rect.yMax(), pin_rect.xMax(), pin_rect.yMax() + 1);
  odb::Rect south_edge(
      pin_rect.xMin(), pin_rect.yMin() - 1, pin_rect.xMax(), pin_rect.yMin());
  odb::Rect east_edge(
      pin_rect.xMax(), pin_rect.yMin(), pin_rect.xMax() + 1, pin_rect.yMax());
  odb::Rect west_edge(
      pin_rect.xMin() - 1, pin_rect.yMin(), pin_rect.xMin(), pin_rect.yMax());

  bool north_blocked = false;
  bool south_blocked = false;
  bool east_blocked = false;
  bool west_blocked = false;

  for (const auto& obs_rect : same_layer_obs) {
    if (obs_rect.overlaps(north_edge)) {
      north_blocked = true;
    }
    if (obs_rect.overlaps(south_edge)) {
      south_blocked = true;
    }
    if (obs_rect.overlaps(east_edge)) {
      east_blocked = true;
    }
    if (obs_rect.overlaps(west_edge)) {
      west_blocked = true;
    }
  }

  if (!north_blocked || !south_blocked || !east_blocked || !west_blocked) {
    return true;  // At least one edge is accessible on the same layer
  }

  // All edges blocked on same layer. Check via access from above/below.

  // Check 2: Access from above — pin area must NOT be fully covered
  // by obstructions on the layer above
  bool above_blocked = false;
  for (const auto& obs_rect : above_layer_obs) {
    if (obs_rect.contains(pin_rect)) {
      above_blocked = true;
      break;
    }
  }
  if (!above_blocked && pin_routing_level > 0) {
    return true;  // Can drop a via from above
  }

  // Check 3: Access from below — pin area must NOT be fully covered
  // by obstructions on the layer below
  bool below_blocked = false;
  for (const auto& obs_rect : below_layer_obs) {
    if (obs_rect.contains(pin_rect)) {
      below_blocked = true;
      break;
    }
  }
  // Can access via from below ?
  return !below_blocked && pin_routing_level > 1;
}

// Pin accessibility (signal and power)
// A pin is considered accessible if at least one of its shapes has
// an accessible edge on its layer.
void IpChecker::checkPinAccessibility(odb::dbMaster* master)
{
  std::string master_name = master->getName();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    bool any_shape_accessible = false;
    bool has_shapes = false;

    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (!layer) {
          continue;
        }

        has_shapes = true;
        odb::Rect pin_rect = box->getBox();
        if (hasAccessibleEdge(master, pin_rect, layer)) {
          any_shape_accessible = true;
          break;
        }
      }

      if (any_shape_accessible) {
        break;
      }
    }

    if (has_shapes && !any_shape_accessible) {
      bool is_power = mterm->getSigType().isSupply();
      logger_->warn(utl::CHK,
                    40,
                    "{} pin {}/{} has no accessible edge on any shape",
                    is_power ? "Power" : "Signal",
                    master_name,
                    mterm->getName());
      warning_count_++;
    }
  }
}

// Polygon count
void IpChecker::checkPolygonCount(odb::dbMaster* master)
{
  std::string master_name = master->getName();

  int polygon_count = 0;

  for (odb::dbBox* obs : master->getObstructions()) {
    polygon_count++;
    (void) obs;
  }

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      polygon_count += mpin->getGeometry().size();
    }
  }

  if (polygon_count > max_polygons_) {
    logger_->warn(utl::CHK,
                  60,
                  "Master {} has more than {} polygons, "
                  "which will significantly slow down processes",
                  master_name,
                  max_polygons_);
    warning_count_++;
  }
}

// Antenna information present
void IpChecker::checkAntennaInfo(odb::dbMaster* master)
{
  std::string master_name = master->getName();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    odb::dbSigType sig_type = mterm->getSigType();
    if (sig_type == odb::dbSigType::POWER
        || sig_type == odb::dbSigType::GROUND) {
      continue;
    }

    if (!mterm->hasDefaultAntennaModel()) {
      logger_->warn(utl::CHK,
                    70,
                    "Pin {}/{} missing antenna model",
                    master_name,
                    mterm->getName());
      warning_count_++;
    }
  }
}

// FinFET property (info only)
void IpChecker::checkFinFetProperty(odb::dbMaster* master)
{
  if (!verbose_) {
    return;
  }

  odb::dbTech* tech = db_->getTech();
  if (!tech) {
    return;
  }

  for (odb::dbTechLayer* layer : tech->getLayers()) {
    std::string layer_name_lower = layer->getName();
    std::ranges::transform(layer_name_lower.begin(),
                           layer_name_lower.end(),
                           layer_name_lower.begin(),
                           [](unsigned char c) { return std::tolower(c); });
    if (layer_name_lower.find("fin") != std::string::npos) {
      logger_->info(
          utl::CHK, 80, "FinFET technology detected for {}", master->getName());
      return;
    }
  }
}

// Pin geometry presence
void IpChecker::checkPinGeometryPresence(odb::dbMaster* master)
{
  std::string master_name = master->getName();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    bool has_geometry = false;

    for (odb::dbMPin* mpin : mterm->getMPins()) {
      if (!mpin->getGeometry().empty()) {
        has_geometry = true;
        break;
      }
    }

    if (!has_geometry) {
      logger_->warn(utl::CHK,
                    90,
                    "Pin {}/{} has no geometry",
                    master_name,
                    mterm->getName());
      warning_count_++;
    }
  }
}

// Pin minimum width (perpendicular to routing direction)
// Width is the dimension perpendicular to the preferred routing direction.
// For a HORIZONTAL layer, width = dx. For VERTICAL, width = dy.
void IpChecker::checkPinMinDimensions(odb::dbMaster* master)
{
  std::string master_name = master->getName();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (!layer) {
          continue;
        }

        uint32_t min_width = layer->getWidth();
        if (min_width == 0) {
          continue;
        }

        odb::Rect rect = box->getBox();

        // Width is perpendicular to routing direction
        int shape_width;
        if (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL) {
          shape_width = rect.dy();  // height is the "width" for horizontal
        } else {
          shape_width = rect.dx();  // width is the "width" for vertical
        }

        if (static_cast<uint32_t>(shape_width) < min_width) {
          logger_->warn(utl::CHK,
                        100,
                        "Pin {}/{} on layer {} has width {} perpendicular "
                        "to routing direction, less than layer min width {}",
                        master_name,
                        mterm->getName(),
                        layer->getName(),
                        shape_width,
                        min_width);
          warning_count_++;
        }
      }
    }
  }
}

// Pin minimum area
void IpChecker::checkPinMinArea(odb::dbMaster* master)
{
  std::string master_name = master->getName();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (!layer || !layer->hasArea()) {
          continue;
        }

        // getArea() returns DBU^2
        const int64_t min_area_dbu2 = layer->getArea();

        odb::Rect rect = box->getBox();
        int64_t shape_area
            = static_cast<int64_t>(rect.dx()) * static_cast<int64_t>(rect.dy());

        if (shape_area < min_area_dbu2) {
          logger_->warn(utl::CHK,
                        110,
                        "Pin {}/{} on layer {} has area {} less than "
                        "layer minimum area {}",
                        master_name,
                        mterm->getName(),
                        layer->getName(),
                        shape_area,
                        min_area_dbu2);
          warning_count_++;
        }
      }
    }
  }
}

// Check Liberty pin presence, direction, and area
void IpChecker::checkLibertyPins(odb::dbMaster* master)
{
  if (sta_ == nullptr) {
    return;
  }

  dbNetwork* network = sta_->getDbNetwork();
  if (network == nullptr) {
    return;
  }

  std::unique_ptr<LibertyLibraryIterator> lib_iter{
      network->libertyLibraryIterator()};
  if (!lib_iter->hasNext()) {
    return;
  }

  const std::string master_name = master->getName();
  LibertyCell* liberty_cell = network->findLibertyCell(master_name);
  if (liberty_cell == nullptr) {
    logger_->warn(
        utl::CHK, 120, "LEF macro {} missing Liberty cell", master_name);
    warning_count_++;
    return;
  }

  odb::dbTech* tech = db_->getTech();
  if (tech != nullptr) {
    const double dbu_per_micron = tech->getDbUnitsPerMicron();
    const double lef_area = static_cast<double>(master->getWidth())
                            * master->getHeight()
                            / (dbu_per_micron * dbu_per_micron);
    const double liberty_area = liberty_cell->area();
    const double area_tolerance = std::max(1e-6, lef_area * 1e-3);

    if (std::abs(lef_area - liberty_area) > area_tolerance) {
      logger_->warn(utl::CHK,
                    122,
                    "Master {} area mismatch between LEF ({:.6f}) and "
                    "Liberty ({:.6f})",
                    master_name,
                    lef_area,
                    liberty_area);
      warning_count_++;
    }
  }

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    if (mterm->getSigType().isSupply()) {
      continue;
    }

    LibertyPort* liberty_port = liberty_cell->findLibertyPort(mterm->getName());
    if (liberty_port == nullptr) {
      logger_->warn(utl::CHK,
                    121,
                    "Pin {}/{} missing from Liberty cell {}",
                    master_name,
                    mterm->getName(),
                    liberty_cell->name());
      warning_count_++;
      continue;
    }

    PinDirection lef_direction;
    if (!getLefPinDirection(mterm, lef_direction)) {
      continue;
    }

    PinDirection liberty_direction;
    if (!getLibertyPinDirection(liberty_port, liberty_direction)) {
      continue;
    }

    if (lef_direction != liberty_direction) {
      logger_->warn(utl::CHK,
                    111,
                    "Pin {}/{} direction mismatch between LEF ({}) and "
                    "Liberty ({})",
                    master_name,
                    mterm->getName(),
                    directionName(lef_direction),
                    directionName(liberty_direction));
      warning_count_++;
    }
  }
}

// Every LEF signal pin has Liberty timing arcs. Missing cells and pins
// are reported by checkLibertyPins.
void IpChecker::checkLibertyTimingArcs(odb::dbMaster* master)
{
  if (sta_ == nullptr) {
    return;
  }

  dbNetwork* network = sta_->getDbNetwork();
  if (network == nullptr) {
    return;
  }

  const std::string master_name = master->getName();
  const LibertyCell* liberty_cell = network->findLibertyCell(master_name);
  if (liberty_cell == nullptr) {
    return;
  }

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    if (mterm->getSigType().isSupply()) {
      continue;
    }

    LibertyPort* liberty_port = liberty_cell->findLibertyPort(mterm->getName());
    if (liberty_port == nullptr) {
      continue;
    }

    if (!liberty_cell->hasTimingArcs(liberty_port)) {
      logger_->warn(utl::CHK,
                    123,
                    "Pin {}/{} has no timing arcs in Liberty cell {}",
                    master_name,
                    mterm->getName(),
                    liberty_cell->name());
      warning_count_++;
    }
  }
}

// A transition table that holds a zero or negative value claims
// the output switches instantaneously. A table whose smallest load already
// produces a transition above the pin's max_transition describes a cell that
// cannot meet its own limit under any load. Libraries are characterized past
// max_transition on purpose, so entries at larger loads are not checked.
void IpChecker::checkLibertyValues(odb::dbMaster* master)
{
  if (sta_ == nullptr) {
    return;
  }

  dbNetwork* network = sta_->getDbNetwork();
  if (network == nullptr) {
    return;
  }

  const std::string master_name = master->getName();
  std::unique_ptr<LibertyLibraryIterator> lib_iter{
      network->libertyLibraryIterator()};
  while (lib_iter->hasNext()) {
    LibertyLibrary* library = lib_iter->next();
    LibertyCell* liberty_cell = library->findLibertyCell(master_name);
    if (liberty_cell != nullptr) {
      checkLibertyCellValues(master, library, liberty_cell);
    }
  }
}

void IpChecker::checkLibertyCellValues(odb::dbMaster* master,
                                       LibertyLibrary* library,
                                       LibertyCell* liberty_cell)
{
  const std::string master_name = master->getName();
  Units* units = library->units();
  Unit* time_unit = units->timeUnit();
  Unit* cap_unit = units->capacitanceUnit();

  // A -max_transition override applies to every pin. Otherwise each output
  // pin's own max_transition applies, with the library default as fallback.
  float default_max_slew = max_transition_;
  bool has_default_max_slew = default_max_slew > 0.0;
  if (!has_default_max_slew) {
    library->defaultMaxSlew(default_max_slew, has_default_max_slew);
  }

  // The arcs of one Liberty timing group share their models, and a group
  // inside a bus or a pin group makes arcs to several output pins. Check each
  // table once per output pin so every pin is held to its own limit.
  std::set<std::pair<const LibertyPort*, const TableModel*>> checked;
  for (TimingArcSet* arc_set : liberty_cell->timingArcSets()) {
    const TimingRole* role = arc_set->role();
    if (role->isTimingCheck() || role == TimingRole::tristateDisable()) {
      continue;
    }

    const LibertyPort* from = arc_set->from();
    const LibertyPort* to = arc_set->to();

    float max_slew = default_max_slew;
    bool has_max_slew = has_default_max_slew;
    if (max_transition_ <= 0.0 && to != nullptr) {
      float pin_max_slew = 0.0;
      bool has_pin_max_slew = false;
      to->slewLimit(MinMax::max(), pin_max_slew, has_pin_max_slew);
      if (has_pin_max_slew) {
        max_slew = pin_max_slew;
        has_max_slew = true;
      }
    }

    for (TimingArc* arc : arc_set->arcs()) {
      GateTableModel* gate_model = arc->gateTableModel();
      if (gate_model == nullptr) {
        continue;
      }

      const TableModel* slew_model = gate_model->slewModel();
      if (slew_model == nullptr || !checked.insert({to, slew_model}).second) {
        continue;
      }

      const TableAxis* axes[3]
          = {slew_model->axis1(), slew_model->axis2(), slew_model->axis3()};
      size_t sizes[3];
      int load_axis = -1;
      for (int a = 0; a < 3; a++) {
        sizes[a] = axes[a] ? axes[a]->size() : 1;
        if (axes[a] != nullptr
            && axes[a]->variable()
                   == TableAxisVariable::total_output_net_capacitance) {
          load_axis = a;
        }
      }

      float min_slew = std::numeric_limits<float>::max();
      float min_load_slew = std::numeric_limits<float>::max();
      for (size_t i = 0; i < sizes[0]; i++) {
        for (size_t j = 0; j < sizes[1]; j++) {
          for (size_t k = 0; k < sizes[2]; k++) {
            const float slew = slew_model->value(i, j, k);
            min_slew = std::min(min_slew, slew);
            const size_t index[3] = {i, j, k};
            if (load_axis < 0 || index[load_axis] == 0) {
              min_load_slew = std::min(min_load_slew, slew);
            }
          }
        }
      }

      const std::string arc_name = std::string(from ? from->name() : "?")
                                   + " -> " + std::string(to ? to->name() : "?")
                                   + " "
                                   + std::string(arc->toEdge()->to_string());

      if (min_slew <= 0.0) {
        logger_->warn(utl::CHK,
                      140,
                      "Cell {} in library {} arc {} has a transition of {} "
                      "{}, an instantaneous switch",
                      master_name,
                      library->name(),
                      arc_name,
                      time_unit->asString(min_slew),
                      time_unit->scaleAbbrevSuffix());
        warning_count_++;
      }

      const float tolerance = max_slew * transition_tolerance_;
      if (has_max_slew && min_load_slew > max_slew + tolerance) {
        const int digits = time_unit->digits() + 3;
        logger_->warn(utl::CHK,
                      141,
                      "Cell {} in library {} arc {} has a transition of {} "
                      "{} at its smallest load, {} {} above the limit of {} {}",
                      master_name,
                      library->name(),
                      arc_name,
                      time_unit->asString(min_load_slew, digits),
                      time_unit->scaleAbbrevSuffix(),
                      time_unit->asString(min_load_slew - max_slew, digits),
                      time_unit->scaleAbbrevSuffix(),
                      time_unit->asString(max_slew, digits),
                      time_unit->scaleAbbrevSuffix());
        warning_count_++;
      }
    }
  }

  // OpenSTA does not read default_max_capacitance, so fall back
  // to the largest load the loaded libraries are characterized for.
  float max_cap = max_capacitance_;
  if (max_cap <= 0.0) {
    max_cap = maxCharacterizedLoad();
  }
  if (max_cap <= 0.0) {
    return;
  }

  // An input or inout pin above that load cannot be driven by any
  // characterized cell.
  for (odb::dbMTerm* mterm : master->getMTerms()) {
    const odb::dbIoType io_type = mterm->getIoType();
    if (mterm->getSigType().isSupply()
        || (io_type != odb::dbIoType::INPUT
            && io_type != odb::dbIoType::INOUT)) {
      continue;
    }

    LibertyPort* port = liberty_cell->findLibertyPort(mterm->getName());
    if (port == nullptr) {
      continue;
    }

    const float cap = port->capacitance();
    if (cap > max_cap) {
      logger_->warn(utl::CHK,
                    150,
                    "Pin {}/{} capacitance {} {} in library {} is above {} {}, "
                    "{}",
                    master_name,
                    mterm->getName(),
                    cap_unit->asString(cap),
                    cap_unit->scaleAbbrevSuffix(),
                    library->name(),
                    cap_unit->asString(max_cap),
                    cap_unit->scaleAbbrevSuffix(),
                    max_capacitance_ > 0.0
                        ? "the -max_capacitance limit"
                        : "the largest load characterized in any loaded "
                          "library; use -max_capacitance to set the limit");
      warning_count_++;
    }
  }
}

// The largest total_output_net_capacitance any timing table is characterized
// for, over every loaded library. A load above it is outside the data the
// delay calculator has to work with.
float IpChecker::maxCharacterizedLoad()
{
  if (max_characterized_load_ >= 0.0) {
    return max_characterized_load_;
  }

  max_characterized_load_ = 0.0;

  dbNetwork* network = sta_->getDbNetwork();
  std::unique_ptr<LibertyLibraryIterator> lib_iter{
      network->libertyLibraryIterator()};
  while (lib_iter->hasNext()) {
    LibertyLibrary* library = lib_iter->next();
    LibertyCellIterator cell_iter(library);
    while (cell_iter.hasNext()) {
      LibertyCell* cell = cell_iter.next();
      for (TimingArcSet* arc_set : cell->timingArcSets()) {
        for (TimingArc* arc : arc_set->arcs()) {
          GateTableModel* gate_model = arc->gateTableModel();
          if (gate_model == nullptr) {
            continue;
          }

          for (const TableModel* model :
               {gate_model->delayModel(), gate_model->slewModel()}) {
            if (model == nullptr) {
              continue;
            }
            for (const TableAxis* axis :
                 {model->axis1(), model->axis2(), model->axis3()}) {
              if (axis != nullptr
                  && axis->variable()
                         == TableAxisVariable::total_output_net_capacitance) {
                max_characterized_load_
                    = std::max(max_characterized_load_, axis->max());
              }
            }
          }
        }
      }
    }
  }

  return max_characterized_load_;
}

}  // namespace sta
