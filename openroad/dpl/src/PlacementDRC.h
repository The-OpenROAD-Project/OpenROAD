#pragma once
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "dpl/Opendp.h"
#include "infrastructure/Coordinates.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace odb {
class dbBlock;
class dbTech;
class dbOrientType;
class dbTechLayer;
}  // namespace odb

namespace dpl {
class Grid;
class Node;
class Padding;

struct EdgeSpacingEntry
{
  EdgeSpacingEntry(const int spc_in,
                   const bool is_exact_in,
                   const bool except_abutted_in)
      : spc(spc_in), is_exact(is_exact_in), except_abutted(except_abutted_in)
  {
  }
  bool operator<(const EdgeSpacingEntry& rhs) const { return spc < rhs.spc; }
  int spc;
  bool is_exact;
  bool except_abutted;
};

// Region around one fixed supply via shape where a cell shape on the same
// layer is rejected, taking the worst case over every master shape size: a
// Euclidean |spacing| from |via| plus rectangular end-of-line zones.
struct FixedSupplyViaKeepout
{
  odb::Rect via;
  int spacing{0};
  std::vector<odb::Rect> eol_zones;
};

class PlacementDRC
{
 public:
  // Constructor
  PlacementDRC(utl::Logger* logger,
               Grid* grid,
               odb::dbTech* tech,
               Padding* padding,
               bool disallow_one_site_gap);
  ~PlacementDRC();
  void initFixedSupplyVias(odb::dbBlock* block);
  void clearFixedSupplyVias();
  bool checkEdgeSpacing(const Node* cell) const;
  // Check edge spacing for a cell at a given location and orientation
  bool checkEdgeSpacing(const Node* cell,
                        GridX x,
                        GridY y,
                        const odb::dbOrientType& orient) const;
  bool checkBlockedLayers(const Node* cell) const;
  bool checkBlockedLayers(const Node* cell,
                          GridX x,
                          GridY y,
                          const odb::dbOrientType& orient) const;
  // Check blocked layers for a cell with its lower-left at (x, y)
  bool checkBlockedLayers(const Node* cell,
                          DbuX x,
                          DbuY y,
                          const odb::dbOrientType& orient) const;
  bool checkFixedSupplyVias(const Node* cell) const;
  bool checkFixedSupplyVias(const Node* cell,
                            GridX x,
                            GridY y,
                            const odb::dbOrientType& orient) const;
  // Keepouts of the fixed supply via shapes on |layer| that reach |region|,
  // for debug drawing.
  std::vector<FixedSupplyViaKeepout> fixedSupplyViaKeepouts(
      odb::dbTechLayer* layer,
      const odb::Rect& region) const;
  // Check shared padding spacing conflicts
  bool checkPadding(const Node* cell) const;
  bool checkPadding(const Node* cell, GridX x, GridY y) const;

  // Check one site gap
  bool checkOneSiteGap(const Node* cell) const;
  bool checkOneSiteGap(const Node* cell, GridX x, GridY y) const;

  // aggregate function to check against all DRC types
  bool checkDRC(const Node* cell) const;
  bool checkDRC(const Node* cell,
                GridX x,
                GridY y,
                const odb::dbOrientType& orient) const;

  // Number of core DRC checks counted by countDRCViolations when
  // include_fixed_supply_vias is false.
  static const int kNumCoreDrcChecks;

  // Count the number of DRC check categories that fail (0-5)
  int countDRCViolations(const Node* cell) const;
  int countDRCViolations(const Node* cell,
                         GridX x,
                         GridY y,
                         const odb::dbOrientType& orient,
                         bool include_fixed_supply_vias = true,
                         int max_violations
                         = std::numeric_limits<int>::max()) const;

  int getEdgeTypeIdx(const std::string& edge_type) const;
  bool hasCellEdgeSpacingTable() const;
  int getMaxSpacing(int edge_type_idx) const;
  int getMaxSpacing() const { return max_spacing_; }
  const Padding* getPadding() const { return padding_; }

 private:
  class FixedSupplyVias;

  // Member variables
  utl::Logger* logger_{nullptr};
  Grid* grid_{nullptr};        // Pointer to the grid for placement
  Padding* padding_{nullptr};  // Pointer to the padding
  std::unordered_map<std::string, int> edge_types_indices_;
  std::vector<std::vector<EdgeSpacingEntry>>
      edge_spacing_table_;  // LEF58_CELLEDGESPACINGTABLE between edge type
                            // pairs [from_idx][to_idx]
  std::vector<int> max_edge_spacing_;
  int max_spacing_{0};
  bool disallow_one_site_gap_{false};
  std::unique_ptr<FixedSupplyVias> fixed_supply_vias_;

  // Helper functions
  DbuX gridToDbu(GridX grid_x, DbuX site_width) const;
  void makeCellEdgeSpacingTable(odb::dbTech* tech);
  bool hasPaddingConflict(const Node* cell, const Node* padding_cell) const;
  // Padding check over the cell's footprint in grid coordinates.
  bool checkPadding(const Node* cell, const GridRect& rect) const;
};

}  // namespace dpl
