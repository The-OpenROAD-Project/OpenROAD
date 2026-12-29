// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "ppl/Parameters.h"
#include "utl/Logger.h"
#include "utl/validation.h"

namespace odb {
class dbBTerm;
class dbBlock;
class dbDatabase;
class dbTech;
class dbTechLayer;
}  // namespace odb

namespace ppl {
class AbstractIOPlacerRenderer;
class Core;
class Interval;
class IOPin;
class Netlist;
class SimulatedAnnealing;
struct Constraint;
struct Section;
struct Slot;

// A list of pins that will be placed together in the die boundary
using PinSet = odb::PtrSet<odb::dbBTerm>;
using PinList = std::vector<odb::dbBTerm*>;

struct PinGroupByIndex
{
  std::vector<int> pin_indices;
  bool order;
};

// the width along the die edge and the length into the die of a pin
struct PinSize
{
  int half_width = 0;
  int height = 0;
};

// a shape blocking pins, with the DEF SPACING and DESIGNRULEWIDTH overrides
// it carries; -1 when the shape has none
struct BlockingShape
{
  odb::Rect rect;
  int min_spacing = -1;
  int effective_width = -1;
};

// the arguments that select a spacing value in a layer spacing table
struct SpacingKey
{
  int layer = 0;
  int shape_width = 0;
  int parallel_length = 0;

  bool operator<(const SpacingKey& other) const
  {
    return std::tie(layer, shape_width, parallel_length)
           < std::tie(other.layer, other.shape_width, other.parallel_length);
  }
};

struct FallbackPins
{
  std::vector<std::pair<std::vector<int>, bool>> groups;
  std::vector<int> pins;
};

enum class Edge
{
  top,
  bottom,
  left,
  right,
  invalid,
  polygonEdge,
};

inline bool hasVerticalPins(Edge edge)
{
  return edge == Edge::top || edge == Edge::bottom;
}

struct SlotPosition
{
  odb::Point pos;
  int layer;
  Edge edge;
  bool blocked;
};

// Set by set_placer_config, which stores it in block properties.
struct PinPlacementSettings
{
  std::set<int> hor_layers;
  std::set<int> ver_layers;
  int corner_avoidance = -1;
  int min_distance = 0;
  bool min_distance_in_tracks = false;
  std::map<int, int> layer_min_distance;
  bool layer_min_distance_in_tracks = false;
};

enum class Direction
{
  input,
  output,
  inout,
  feedthru,
  invalid
};

using int64 = std::int64_t;

class IOPlacer
{
 public:
  IOPlacer(odb::dbDatabase* db, utl::Logger* logger);
  ~IOPlacer();
  void clear();
  void clearConstraints();
  void runHungarianMatching(bool minimize_displacement = false);
  void runAnnealing(bool minimize_displacement = false);
  Parameters* getParameters() { return parms_.get(); }
  int64 computeIONetsHPWL();
  void excludeInterval(Edge edge, int begin, int end);
  void addHorLayer(odb::dbTechLayer* layer);
  void addVerLayer(odb::dbTechLayer* layer);
  PinPlacementSettings getSettings() const;
  std::vector<SlotPosition> buildSlotGrid();
  void placePin(odb::dbBTerm* bterm,
                odb::dbTechLayer* layer,
                int x,
                int y,
                int width,
                int height,
                bool force_to_die_bound,
                bool placed_status);

  void setAnnealingConfig(float temperature,
                          int max_iterations,
                          int perturb_per_iter,
                          float alpha);

  void setRenderer(std::unique_ptr<AbstractIOPlacerRenderer> ioplacer_renderer);
  AbstractIOPlacerRenderer* getRenderer();

  // annealing debug functions
  void setAnnealingDebugOn();
  bool isAnnealingDebugOn() const;

  void setAnnealingDebugPaintInterval(int iters_between_paintings);
  void setAnnealingDebugNoPauseMode(bool no_pause_mode);

  void writePinPlacement(const char* file_name, bool placed);

  static Direction getDirection(const std::string& direction);
  static Edge getEdge(const std::string& edge);

 private:
  // temporary blocking state used by one place_pin call
  struct ManualPinBlocking;
  class BoundaryBlockingObserver;
  // private so SWIG doesn't wrap it: copying it needs the complete Interval
  struct BoundaryBlocking
  {
    std::vector<Interval> intervals;
    std::vector<odb::Rect> polygon_shapes;
  };
  struct BoundaryBlockingKey
  {
    int layer;
    int pin_width;
    int pin_height;

    bool operator<(const BoundaryBlockingKey& other) const
    {
      return std::tie(layer, pin_width, pin_height)
             < std::tie(other.layer, other.pin_width, other.pin_height);
    }
  };

  void applySettings();
  void checkPinPlacement();
  bool checkPinConstraints();
  bool checkMirroredPins();
  void reportHPWL();
  void printConfig(bool annealing = false);
  void reportMinDistances();
  void initNetlistAndCore(const std::set<int>& hor_layer_idx,
                          const std::set<int>& ver_layer_idx);
  std::vector<int> getValidSlots(int first, int last, bool top_layer);
  std::vector<int> findValidSlots(const Constraint& constraint, bool top_layer);
  std::string getSlotsLocation(Edge edge, bool top_layer);
  int placeFallbackPins();
  void assignMirroredPins(IOPin& io_pin, std::vector<IOPin>& assignment);
  int getSlotIdxByPosition(const odb::Point& position,
                           int layer,
                           std::vector<Slot>& slots);
  int getFirstSlotToPlaceGroup(int first_slot,
                               int last_slot,
                               int group_size,
                               bool check_mirrored,
                               IOPin& first_pin);
  void placeFallbackGroup(const std::pair<std::vector<int>, bool>& group,
                          int place_slot);
  void placeFallbackGroupsFirstFit();
  void placeFallbackGroupsNearInitial();
  int findGroupSlotNearInitial(const std::vector<int>& group,
                               int first_slot,
                               int last_slot,
                               bool check_mirrored);
  void findSlots(const std::set<int>& layers,
                 Edge edge,
                 odb::Line line,
                 bool is_die_polygon);
  std::vector<odb::Point> findLayerSlots(int layer,
                                         Edge edge,
                                         odb::Line line,
                                         bool is_die_polygon);
  void initTopLayerGrid();
  void findSlotsForTopLayer();
  void filterObstructedSlotsForTopLayer();
  std::vector<Section> findSectionsForTopLayer(const odb::Rect& region);
  void defineSlots();
  void findSections(int begin,
                    int end,
                    Edge edge,
                    std::vector<Section>& sections);
  std::vector<Section> createSectionsPerConstraint(Constraint& constraint);
  void getPinsFromDirectionConstraint(Constraint& constraint);
  void initMirroredPins(bool annealing = false);
  void initExcludedIntervals();
  Interval findIntervalFromRect(const odb::Rect& rect);
  void getConstraintsFromDB();
  void initConstraints(bool annealing = false);
  void sortConstraints();
  void checkPinsInMultipleConstraints();
  void checkPinsInMultipleGroups();
  bool overlappingConstraints(const Constraint& c1, const Constraint& c2);
  void createSectionsPerEdge(Edge edge, const std::set<int>& layers);
  void createSectionsPerEdgePolygon(odb::Line poly_edge,
                                    const std::set<int>& layers);
  bool isPointOnLine(const odb::Point& point, const odb::Line& line) const;
  void createSections();
  void createSectionsPolygon();
  void addGroupToFallback(const std::vector<int>& pin_group, bool order);
  int placeMirroredPins();
  bool assignPinsToSections(int assigned_pins_count);
  bool assignPinsToSectionsPolygon(int assigned_pins_count);
  bool assignPinToSection(IOPin& io_pin,
                          int idx,
                          std::vector<Section>& sections);
  void assignMirroredPinToSection(IOPin& io_pin);
  odb::Point nearestFreeSlot(const Section& section, const odb::Point& p) const;
  int getMirroredPinCost(IOPin& io_pin, const odb::Point& position);
  int assignGroupsToSections(int& mirrored_pins_cnt);
  int updateSection(Section& section, std::vector<Slot>& slots);
  int updateConstraintSections(Constraint& constraint);
  void assignConstrainedGroupsToSections(Constraint& constraint,
                                         std::vector<Section>& sections,
                                         int& mirrored_pins_cnt,
                                         bool mirrored_only);
  bool groupHasMirroredPin(const std::vector<int>& group);
  int assignGroupToSection(const std::vector<int>& io_group,
                           std::vector<Section>& sections,
                           bool order);
  std::vector<Section> assignConstrainedPinsToSections(Constraint& constraint,
                                                       int& mirrored_pins_cnt,
                                                       bool mirrored_only);
  std::vector<int> findPinsForConstraint(const Constraint& constraint,
                                         Netlist* netlist,
                                         bool mirrored_only);
  int64 computeIONetsHPWL(Netlist* netlist);
  void findPinAssignment(std::vector<Section>& sections,
                         bool mirrored_groups_only);
  void updateSlots();
  void excludeInterval(Interval interval);

  void updateOrientation(IOPin& pin);
  bool isPointInsidePolygon(odb::Point point, const odb::Polygon& polygon);
  void updateOrientationPolygon(IOPin& pin);
  void updatePinArea(IOPin& pin);
  void movePinToTrack(odb::Point& pos, int layer);
  Interval getIntervalFromPin(IOPin& io_pin, const odb::Rect& die_boundary);
  bool checkBlocked(Edge edge, odb::Line, const odb::Point& pos, int layer);
  std::vector<Interval> findBlockedIntervals(const odb::Rect& die_area,
                                             const odb::Rect& box);
  int roundUpToMfgGrid(int dim);
  int roundUpToEvenMfgGrid(int dim);
  PinSize computePinSize(int layer);
  int computeShapeSpacing(odb::dbTechLayer* tech_layer,
                          const BlockingShape& shape,
                          int pin_width,
                          int pin_length);
  odb::Rect computePinKeepout(const BlockingShape& shape,
                              odb::dbTechLayer* tech_layer);
  // Routing level of the bterm's first pin shape, -1 if it has none.
  int getFirstPinLayer(odb::dbBTerm* bterm) const;
  void addFixedPinKeepouts(odb::dbBTerm* bterm);
  void forEachSpecialNetShape(
      const std::function<void(odb::dbTechLayer*, const odb::Rect&)>& callback);
  void excludeBoundaryShape(const BlockingShape& shape,
                            odb::dbTechLayer* tech_layer,
                            const odb::Rect& die_area);
  void getBlockedRegions();
  void addPlacePinBoundaryBlocking(odb::dbTechLayer* layer,
                                   int width,
                                   int height);
  void getBlockedRegionsFromPDN();
  void getBlockedRegionsFromMacros();
  void getBlockedRegionsFromDbObstructions();
  Edge getMirroredEdge(const Edge& edge);
  void computeRegionIncrease(const Interval& interval,
                             int num_pins,
                             int& new_begin,
                             int& new_end);
  int getMinDistanceForInterval(const Interval& interval);
  int getTechMinDistance(int layer) const;
  int getMinDistanceInTracks(int layer) const;
  int getSlotPitch(int layer) const;
  int64_t computeIncrease(int min_dist, int64_t num_pins, int64_t curr_length);

  // db functions
  void findConstraintRegion(const Interval& interval,
                            const odb::Rect& constraint_box,
                            odb::Rect& region);
  void commitIOPlacementToDB(std::vector<IOPin>& assignment);
  void commitIOPinToDB(const IOPin& pin);
  void initCore(const std::set<int>& hor_layer_idxs,
                const std::set<int>& ver_layer_idxs);
  void initNetlist();
  void initTracks();
  odb::dbBlock* getBlock() const;
  odb::dbTech* getTech() const;
  std::string getEdgeString(Edge edge);
  std::string getDirectionString(Direction direction);
  template <class PinSetOrList>
  std::string getPinSetOrListString(const PinSetOrList& group);

  std::unique_ptr<Netlist> netlist_;
  std::unique_ptr<Core> core_;
  std::vector<IOPin> assignment_;

  int slots_per_section_ = 0;
  int top_layer_pins_count_ = 0;
  // set the offset on tracks as 15 to approximate the size of a GCell in global
  // router
  const int num_tracks_offset_ = 15;
  const int pins_per_report_ = 5;
  const int default_min_dist_ = 2;
  int corner_avoidance_ = 0;

  std::vector<Interval> excluded_intervals_;
  std::vector<Constraint> constraints_;
  FallbackPins fallback_pins_;
  // fixed pin shapes padded by the pin size and spacing, per layer
  std::map<int, std::vector<odb::Rect>> layer_fixed_pins_keepouts_;
  // padded boundary shapes blocking polygon die slots, per layer
  std::map<int, std::vector<odb::Rect>> layer_blocked_shapes_;
  // die edges for one place_pin call, which never runs initCore
  std::vector<odb::Line> place_pin_die_edges_;
  std::map<BoundaryBlockingKey, BoundaryBlocking> place_pin_blocking_cache_;
  std::unique_ptr<BoundaryBlockingObserver> blocking_observer_;
  // a pin size only depends on its layer, wrong way pins are rejected
  std::map<int, PinSize> pin_size_cache_;
  // dbTechLayer::getSpacing(w, l) copies the whole spacing table per call
  std::map<SpacingKey, int> spacing_cache_;

  utl::Logger* logger_ = nullptr;
  std::unique_ptr<utl::Validator> validator_;
  std::unique_ptr<Parameters> parms_;
  std::vector<Slot> slots_;
  std::vector<Slot> top_layer_slots_;
  std::vector<Section> sections_;
  std::vector<IOPin> zero_sink_ios_;
  std::set<int> hor_layers_;
  std::set<int> ver_layers_;
  std::unique_ptr<odb::dbBlock::dbBTermTopLayerGrid> top_grid_;

  std::unique_ptr<AbstractIOPlacerRenderer> ioplacer_renderer_;

  // simulated annealing variables
  float init_temperature_ = 0;
  int max_iterations_ = 0;
  int perturb_per_iter_ = 0;
  float alpha_ = 0;

  // simulated annealing debugger variables
  bool annealing_debug_mode_ = false;

  // db variables
  odb::dbDatabase* db_ = nullptr;
};

}  // namespace ppl
