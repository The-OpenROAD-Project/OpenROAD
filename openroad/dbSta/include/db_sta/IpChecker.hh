// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "odb/db.h"
#include "odb/geom.h"

namespace sta {
class dbSta;
class LibertyCell;
class LibertyLibrary;
}  // namespace sta

namespace utl {
class Logger;
}  // namespace utl

namespace sta {

// IP Checker: Currently validates LEF macro definitions
// Checks performed:
// 1. Macro dimensions aligned to manufacturing grid
// 2. Pin coordinates aligned to manufacturing grid
// 3. Pin routing grid alignment, including cross-layer compatibility
// 4. Pin accessibility (signal and power)
// 5. Polygon count
// 6. Antenna information present
// 7. FinFET technology detection (info only)
// 8. Pin geometry presence
// 9. Pin minimum width (perpendicular to routing direction)
// 10. Pin minimum area
// 11. Pin direction matches Liberty
// 12. LEF macros and signal pins exist in Liberty
// 13. LEF and Liberty cell areas match
// 14. Every LEF signal pin has Liberty timing arcs
// 15. Liberty transition tables hold sane values
// 16. Liberty input pin capacitance within the characterized load

class IpChecker
{
 public:
  IpChecker(odb::dbDatabase* db, dbSta* sta, utl::Logger* logger);

  // Configuration
  void setMaxPolygons(int max) { max_polygons_ = max; }
  // Transition/capacitance limits. Zero means derive the limit from the
  // loaded Liberty libraries.
  void setMaxTransition(float max) { max_transition_ = max; }
  void setMaxCapacitance(float max) { max_capacitance_ = max; }
  void setVerbose(bool verbose) { verbose_ = verbose; }

  // Check a specific macro by name
  // Returns true if no warnings found
  bool checkMaster(const std::string& master_name);

  // Check all macros in loaded libraries
  // Returns true if no warnings found
  bool checkAll();

  // Get warning count from last check
  int getWarningCount() const { return warning_count_; }

 private:
  struct LayerAlignmentConstraint
  {
    odb::dbTechLayer* layer;
    int pitch;
    int required_offset;
    bool is_horizontal;
  };

  // Reset warning counter before a new check
  void reset();

  // LEF checks - run on a single dbMaster
  void checkLefMaster(odb::dbMaster* master);

  // Macro dimensions aligned to manufacturing grid
  void checkManufacturingGridAlignment(odb::dbMaster* master);

  // Pin coordinates aligned to manufacturing grid
  void checkPinManufacturingGridAlignment(odb::dbMaster* master);

  // Pin routing grid alignment, including cross-layer compatibility
  void checkPinRoutingGridAlignment(odb::dbMaster* master);
  void checkCrossLayerPinRoutingGridAlignment(
      const std::string& master_name,
      const std::vector<LayerAlignmentConstraint>& constraints);

  // Pin accessibility (signal and power)
  void checkPinAccessibility(odb::dbMaster* master);

  // Polygon count
  void checkPolygonCount(odb::dbMaster* master);

  // Antenna information present
  void checkAntennaInfo(odb::dbMaster* master);

  // FinFET property (info only)
  void checkFinFetProperty(odb::dbMaster* master);

  // Pin geometry presence
  void checkPinGeometryPresence(odb::dbMaster* master);

  // Pin minimum width (perpendicular to routing direction)
  void checkPinMinDimensions(odb::dbMaster* master);

  // Pin minimum area
  void checkPinMinArea(odb::dbMaster* master);

  // Check Liberty pin presence, direction, and area
  void checkLibertyPins(odb::dbMaster* master);

  // Check every signal pin has Liberty timing arcs
  void checkLibertyTimingArcs(odb::dbMaster* master);

  // Check Liberty transition tables and input capacitance
  void checkLibertyValues(odb::dbMaster* master);
  void checkLibertyCellValues(odb::dbMaster* master,
                              LibertyLibrary* library,
                              LibertyCell* liberty_cell);

  // Largest output load any loaded Liberty library is characterized for.
  // Zero when no table declares a load axis.
  float maxCharacterizedLoad();

  // Helper: Check if a pin shape has at least one accessible edge
  bool hasAccessibleEdge(odb::dbMaster* master,
                         const odb::Rect& pin_rect,
                         odb::dbTechLayer* layer);

  // Member variables
  odb::dbDatabase* db_;
  dbSta* sta_;
  utl::Logger* logger_;

  // Configuration
  int max_polygons_ = 10000;
  float max_transition_ = 0.0;
  float max_capacitance_ = 0.0;
  float max_characterized_load_ = -1.0;
  static constexpr float transition_tolerance_ = 1e-4;
  bool verbose_ = false;

  // Warning counter
  int warning_count_ = 0;
};

}  // namespace sta
