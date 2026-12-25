// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "boost/serialization/unordered_map.hpp"
#include "db/obj/frAccess.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frInst.h"
#include "db/obj/frInstTerm.h"
#include "db/obj/frMPin.h"
#include "db/obj/frVia.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "db/tech/frViaDef.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/geom.h"
#include "pa/FlexPA_unique.h"

namespace odb {
class dbDatabase;
class InstOutlines;
}  // namespace odb

namespace dst {
class Distributed;
}

namespace boost::serialization {
class access;
}

namespace drt {
namespace gtl = boost::polygon;
// not default via, upperWidth, lowerWidth, not align upper, upperArea,
// lowerArea, not align lower
using ViaRawPriorityTuple
    = std::tuple<bool, frCoord, frCoord, bool, frCoord, frCoord, bool>;

using RectCoordMap = std::pair<gtl::rectangle_data<frCoord>,
                               std::pair<std::map<frCoord, frAccessPointEnum>,
                                         std::map<frCoord, frAccessPointEnum>>>;

using LayerToRectCoordsMap = std::map<int, std::vector<RectCoordMap>>;

struct frInstLocationComp
{
  bool operator()(const frInst* lhs, const frInst* rhs) const
  {
    odb::Point lp = lhs->getBoundaryBBox().ll(),
               rp = rhs->getBoundaryBBox().ll();
    if (lp.getY() != rp.getY()) {
      return lp.getY() < rp.getY();
    }
    if (lp.getX() != rp.getX()) {
      return lp.getX() < rp.getX();
    }
    // Overlapping instances, such as a buffer inserted on top of another
    // before legalization, are ordered by id so the order does not depend
    // on where the instances were allocated.
    if (lhs->getId() != rhs->getId()) {
      return lhs->getId() < rhs->getId();
    }
    return lhs < rhs;
  }
};

using frInstLocationSet = std::set<frInst*, frInstLocationComp>;

inline constexpr int kRepeatedApCost = 1000;
inline constexpr int kViolationCost = 1000000;

class FlexPinAccessPattern;
class FlexDPNode;
class AbstractPAGraphics;
class frViaDef;
class frInstTerm;

class FlexPA
{
 public:
  // If something is not required it should be marked as true
  struct pa_requirements_met
  {
    bool sparse_points = false;
    bool far_from_edge = false;
  };

  enum PatternType
  {
    Edge,
    Commit
  };

  // One step of an instance's access pattern search: the candidates from
  // which the pattern takes exactly one access point. A step is one pin
  // (LEF port) of a term, or a whole term when one access point among its
  // weakly connected ports is enough.
  struct PatternStep
  {
    frInstTerm* inst_term = nullptr;
    std::vector<std::pair<frMPin*, frAccessPoint*>> aps;
  };

  FlexPA(frDesign* in,
         utl::Logger* logger,
         dst::Distributed* dist,
         RouterConfiguration* router_cfg);
  ~FlexPA();

  void setDebug(std::unique_ptr<AbstractPAGraphics> pa_graphics);
  void setTargetInstances(const frCollection<odb::dbInst*>& insts);
  void setDistributed(const std::string& rhost,
                      uint16_t rport,
                      const std::string& shared_vol,
                      int cloud_sz);

  void deleteInst(frInst* inst);
  void addDirtyInst(frInst* inst);
  void addAvoidViaDef(const frViaDef* via_def);
  void removeDirtyInst(frInst* inst);
  // Saves the access points inst uses before a master swap, so that
  // updateDirtyInsts() keeps them when the new master has the same ones.
  void saveSwappedInst(frInst* inst);
  void clearSwappedInst(odb::dbInst* db_inst);
  void updateDirtyInsts();
  void removeFromInstsSet(frInst* inst);
  void addToInstsSet(frInst* inst);

  int main();
  bool hasUsablePinAccess(odb::dbInst* inst,
                          const odb::Point& candidate_location);
  std::unique_ptr<FlexPA> makeQueryWorker() const;

 private:
  bool signalPinsOverlapSupply(frInst* candidate);

  frDesign* design_;
  utl::Logger* logger_;
  dst::Distributed* dist_;
  RouterConfiguration* router_cfg_;

  struct QueryContext
  {
    frInst* source;
  };
  QueryContext* query_ = nullptr;

  std::unique_ptr<AbstractPAGraphics> graphics_;
  std::string debugPinName_;

  int std_cell_pin_gen_ap_cnt_ = 0;
  int std_cell_pin_valid_planar_ap_cnt_ = 0;
  int std_cell_pin_valid_via_ap_cnt_ = 0;
  int std_cell_pin_no_ap_cnt_ = 0;
  int inst_term_valid_via_ap_cnt_ = 0;
  int macro_cell_pin_gen_ap_cnt_ = 0;
  int macro_cell_pin_valid_planar_ap_cnt_ = 0;
  int macro_cell_pin_valid_via_ap_cnt_ = 0;
  int macro_cell_pin_no_ap_cnt_ = 0;
  std::unordered_map<UniqueClass*,
                     std::vector<std::unique_ptr<FlexPinAccessPattern>>>
      unique_inst_patterns_;

  UniqueInsts unique_insts_;
  std::set<const frViaDef*> avoid_via_defs_;

  // helper structures
  std::vector<std::map<frCoord, frAccessPointEnum>> track_coords_;
  std::map<frLayerNum,
           std::map<int, std::map<ViaRawPriorityTuple, const frViaDef*>>>
      layer_num_to_via_defs_;
  frCollection<odb::dbInst*> target_insts_;
  frInstLocationSet insts_set_;
  frOrderedIdSet<frInst*> dirty_insts_;  // set of dirty instances
  struct SavedAccessPoint
  {
    int id;
    odb::Point point;
    frLayerNum layer;
    std::array<bool, 6> access;
    const frViaDef* via_def;
  };
  struct SavedTerm
  {
    std::string name;
    // Compared by identity only; never dereferenced.
    const frNet* net;
    // Per pin; nullopt if the pin had no access point.
    std::vector<std::optional<SavedAccessPoint>> pins;
  };
  struct SavedInst
  {
    const frMaster* master;
    odb::dbTransform transform;
    bool has_ndr;
    std::vector<SavedTerm> terms;
  };
  std::unordered_map<odb::dbInst*, SavedInst> swapped_insts_;
  std::map<std::pair<int, int>, bool> same_master_geom_cache_;
  std::string remote_host_;
  uint16_t remote_port_ = -1;
  std::string shared_vol_;
  int cloud_sz_ = -1;

  // helper functions
  frDesign* getDesign() const { return design_; }
  // Returns true if masters have identical dieBox, master type, blockages
  // (including spacing/designRuleWidth), and pin figures in DRT's parsed model.
  bool hasSameMasterGeometry(const frMaster* a, const frMaster* b);
  // Restores a swapped inst's saved access points when the new master has
  // matching geometry and identical access points at the saved PA transform;
  // returns false to fall back to row pattern generation.
  bool restoreSwappedInst(frInst* inst);
  frTechObject* getTech() const { return design_->getTech(); }
  void setDesign(frDesign* in)
  {
    design_ = in;
    unique_insts_.setDesign(in);
    swapped_insts_.clear();
    same_master_geom_cache_.clear();
  }
  void applyPatternsFile(const char* file_path);
  ViaRawPriorityTuple getViaRawPriority(const frViaDef* via_def) const;
  bool isSkipInstTermLocal(frInstTerm* in);
  bool isSkipInstTerm(frInstTerm* in);
  bool isSkipInst(frInst* inst);
  bool isDistributed() const { return !remote_host_.empty(); }

  // init
  void init();
  void initTrackCoords();
  void initViaRawPriority();
  void initAllSkipInstTerm();
  void initSkipInstTerm(UniqueClass* unique_class);
  bool updateSkipInstTerm(frInst* inst);
  // prep
  void prep();

  bool isStdCell(frInst* unique_inst);
  bool isStdCellTerm(frInstTerm* inst_term);
  bool isMacroCell(frInst* unique_inst);
  bool isMacroCellTerm(frInstTerm* inst_term);
  bool isIOTerm(frInstTerm* inst_term);
  bool isRoutableLayer(frLayerNum layer_num);
  bool hasRoutableLayerAbove(frLayerNum layer_num);
  bool hasRoutableLayerBelow(frLayerNum layer_num);

  /**
   * @brief generates all access points of a single unique instance
   *
   * @param unique_inst the unique instance
   */
  void genInstAccessPoints(frInst* unique_inst);

  /**
   * @brief generates all access points of all unique instances
   */
  void genAllAccessPoints();

  /**
   * @brief fully generates a pin's access points
   *
   * @param pin the pin (frBPin)
   * @param inst_term terminal related to the pin
   *
   * @return the number of access points generated
   */
  template <typename T>
  int genPinAccess(T* pin, frInstTerm* inst_term = nullptr);

  template <typename T>
  std::vector<std::unique_ptr<frAccessPoint>> generatePinAccess(
      T* pin,
      frInstTerm* inst_term);

  /**
   * @brief determines if the current access points are enough to say PA is done
   * with this pin.
   *
   * for the access points to be considered enough there must exist a minimum of
   * aps:
   * 1. far enough from each other greater than the minimum specified in
   * router_cfg.
   * 2. far enough from the cell edge.
   *
   * @param aps the list of candidate access points
   * @param inst_term terminal related to the pin
   *
   * @returns True if the current aps are enough for the pin
   */
  bool EnoughAccessPoints(std::vector<std::unique_ptr<frAccessPoint>>& aps,
                          frInstTerm* inst_term,
                          pa_requirements_met& reqs);

  /**
   * @brief determines if the current access points meet the minimum sparse
   * points requirement.
   * @param aps the list of candidate access points
   * @param inst_term terminal related to the pin
   *
   * @returns True if the requirement is met
   */
  bool EnoughSparsePoints(std::vector<std::unique_ptr<frAccessPoint>>& aps,
                          frInstTerm* inst_term);

  /**
   * @brief determines if the current access points meet the minimum aps far
   * from edge requirement.
   * @param aps the list of candidate access points
   * @param inst_term terminal related to the pin
   *
   * @returns True if the requirement is met
   */
  bool EnoughPointsFarFromEdge(std::vector<std::unique_ptr<frAccessPoint>>& aps,
                               frInstTerm* inst_term);

  /**
   * @brief initializes the pin accesses of a given pin only considering a given
   * cost for both the lower and upper layer.
   *
   * @param aps access points of the pin
   * @param apset data of the access points (auxilary)
   * @param pin_shapes shapes of the pin
   * @param pin the pin
   * @param inst_term terminal
   * @param lower_type lower layer access type
   * @param upper_type upper layer access type
   *
   * @return if enough access points were found for the pin.
   */
  template <typename T>
  bool genPinAccessCostBounded(
      std::vector<std::unique_ptr<frAccessPoint>>& aps,
      std::set<std::pair<odb::Point, frLayerNum>>& apset,
      const std::vector<gtl::polygon_90_set_data<frCoord>>& pin_shapes,
      const std::vector<std::vector<gtl::polygon_90_data<frCoord>>>&
          layer_polys,
      T* pin,
      frInstTerm* inst_term,
      frAccessPointEnum lower_type,
      frAccessPointEnum upper_type,
      pa_requirements_met& reqs);

  void getViasFromMetalWidthMap(
      const odb::Point& pt,
      frLayerNum layer_num,
      const gtl::polygon_90_set_data<frCoord>& polyset,
      std::vector<const frViaDef*>& via_defs);

  /**
   * @brief Contructs a vector with all pin figures in each layer
   *
   * @param pin pin object which will have figures merged by layer
   * @param inst_term instance terminal from which to get xform
   * @param is_shrink if polygons will be shrunk
   *
   * @return A vector of pin shapes in each layer
   */
  template <typename T>
  std::vector<gtl::polygon_90_set_data<frCoord>>
  mergePinShapes(T* pin, frInstTerm* inst_term, bool is_shrink = false);

  /**
   * @brief Builds access points from the access coordinate structures
   *
   * @param layer_rect_to_coords structure with all the access coordinates from
   * that inst_term
   * @param aps access point vector where the new acc points will be inserted
   * @param apset auxilary set with all the already generated acc pts 3d
   * coordinates
   * @param inst_term instance terminal
   * @param lower_type lowest access type considered
   * @param upper_type highest access type considered
   */
  void createAPsFromLayerToRectCoordsMap(
      const LayerToRectCoordsMap& layer_rect_to_coords,
      std::vector<std::unique_ptr<frAccessPoint>>& aps,
      std::set<std::pair<odb::Point, frLayerNum>>& apset,
      frInstTerm* inst_term,
      frAccessPointEnum lower_type,
      frAccessPointEnum upper_type);

  // type 0 -- on-grid; 1 -- half-grid; 2 -- center; 3 -- via-enc-opt
  /**
   * @brief Generates all access coordinates from all pin_shapes (pin)
   *
   * @param layer_rect_to_coords structure with all the access coordinates from
   * that inst_term
   * @param inst_term instance terminal, owner of the access points
   * @param pin_shapes vector of pin shapes in every layer
   * @param lower_type lowest access type considered
   * @param upper_type highest access type considered
   */
  void genAPsFromPinShapes(
      LayerToRectCoordsMap& layer_rect_to_coords,
      frInstTerm* inst_term,
      const std::vector<gtl::polygon_90_set_data<frCoord>>& pin_shapes,
      frAccessPointEnum lower_type,
      frAccessPointEnum upper_type);

  /**
   * @brief Generates all access coordinates from all layer_shapes (pin)
   *
   * @param layer_rect_to_coords structure with all the access coordinates from
   * that inst_term
   * @param inst_term instance terminal, owner of the access points
   * @param layer_shapes pin shapes on that layer
   * @param layer_num layer in which the shapes exists
   * @param lower_type lowest access type considered
   * @param upper_type highest access type considered
   */
  void genAPsFromLayerShapes(
      LayerToRectCoordsMap& layer_rect_to_coords,
      frInstTerm* inst_term,
      const gtl::polygon_90_set_data<frCoord>& layer_shapes,
      frLayerNum layer_num,
      frAccessPointEnum lower_type,
      frAccessPointEnum upper_type);

  /**
   * @brief Generates all access coordinates from a rectangle shape (pin fig)
   *
   * @param rect the rectangle object iself
   * @param layer_num layer in which the rectangle exists
   * @param x_coords x axis access coordinates of the rectangle
   * @param y_coords y axis access coordinates of the rectangle
   * @param lower_type lowest access type considered
   * @param upper_type highest access type considered
   * @param is_macro_cell_pin if the pin belongs to a macro
   */
  void genAPsFromRect(const gtl::rectangle_data<frCoord>& rect,
                      frLayerNum layer_num,
                      std::map<frCoord, frAccessPointEnum>& x_coords,
                      std::map<frCoord, frAccessPointEnum>& y_coords,
                      frAccessPointEnum lower_type,
                      frAccessPointEnum upper_type,
                      bool is_macro_cell_pin);

  /**
   * @brief Generates an OnGrid access coordinate (on or half track)
   *
   * @param coords map from access coordinate to their cost
   * @param track_coords all possible track coords with cost
   * @param low lower range of coordinates considered
   * @param high higher range of coordinates considered
   * @param use_nearby_grid if the associated cost should be NearbyGrid or the
   * track cost
   */
  void genAPOnTrack(std::map<frCoord, frAccessPointEnum>& coords,
                    const std::map<frCoord, frAccessPointEnum>& track_coords,
                    frCoord low,
                    frCoord high,
                    bool use_nearby_grid = false);

  /**
   * @brief If there are less than 3 OnGrid coords between low and high
   * will generate a Centered coordinate to compensate
   *
   * @param coords map from candidate access coordinate to their cost
   * @param layer_num number of the layer
   * @param low lower range of coordinates considered
   * @param high higher range of coordinates considered
   */
  void genAPCentered(std::map<frCoord, frAccessPointEnum>& coords,
                     frLayerNum layer_num,
                     frCoord low,
                     frCoord high);

  /**
   * @brief Gets a subset of the available via defs on a given layer as a
   * vector.
   *
   * @param layer_num layer in which the vias exist
   * @param inst_term optional param for when the caller wants to avoid certain
   * via_defs depending on the inst_term
   * @param max_vias maximum number of via defs to return. Callers that need
   * every via def on the layer can pass
   * std::numeric_limits<int>::max(); callers splitting a combined budget
   * across multiple calls (e.g. up vias and down vias) are responsible for
   * subtracting what earlier calls already returned.
   *
   * @return a vector of the priority vias
   */
  std::vector<const frViaDef*> getPriorityViaDefs(frLayerNum layer_num,
                                                  frInstTerm* inst_term
                                                  = nullptr,
                                                  int max_vias = 2) const;

  void genViaEnclosedCoords(std::map<frCoord, frAccessPointEnum>& coords,
                            const gtl::rectangle_data<frCoord>& rect,
                            const frViaDef* via_def,
                            frLayerNum layer_num,
                            bool is_curr_layer_horz);

  /**
   * @brief Generates an Enclosed Boundary access coordinate
   *
   * @param coords map from access coordinate to their cost
   * @param rect pin rectangle to which via is bounded
   * @param layer_num number of the layer
   */
  void genAPEnclosedBoundary(std::map<frCoord, frAccessPointEnum>& coords,
                             const gtl::rectangle_data<frCoord>& rect,
                             frLayerNum layer_num,
                             bool is_curr_layer_horz);

  /**
   * @brief Calls the other genAP functions according to the informed cost
   *
   * @param cost access point cost
   * @param coords access points cost map (will get at least one new entry)
   * @param track_coords coordinates of tracks on the layer
   * @param base_layer_num if two layers are being considered this is the lower,
   * if only one is being considered this is the layer
   * @param layer_num number of the current layer
   * @param rect rectangle representing pin shape
   * @param is_curr_layer_horz if the current layer is horizontal
   * @param offset TODO: not sure, something to do with macro cells
   */
  void genAPCosted(frAccessPointEnum cost,
                   std::map<frCoord, frAccessPointEnum>& coords,
                   const std::map<frCoord, frAccessPointEnum>& track_coords,
                   frLayerNum base_layer_num,
                   frLayerNum layer_num,
                   const gtl::rectangle_data<frCoord>& rect,
                   int offset = 0);

  bool OnlyAllowOnGridAccess(frLayerNum layer_num, bool is_macro_cell_pin);

  /**
   * @brief Creates multiple access points from the coordinates
   *
   * @param inst_term the instance terminal
   * @param aps Vector contaning the access points
   * @param apset Set containing access points data (auxilary)
   * @param rect Rect limiting where the point can be
   * @param layer_num access point layer
   * @param x_coords map of access point x coords
   * @param y_coords map of access point y coords
   * @param lower_type access cost of the lower layer
   * @param upper_type access cost of the upper layer
   */
  void createMultipleAccessPoints(
      frInstTerm* inst_term,
      std::vector<std::unique_ptr<frAccessPoint>>& aps,
      std::set<std::pair<odb::Point, frLayerNum>>& apset,
      const gtl::rectangle_data<frCoord>& rect,
      frLayerNum layer_num,
      const std::map<frCoord, frAccessPointEnum>& x_coords,
      const std::map<frCoord, frAccessPointEnum>& y_coords,
      frAccessPointEnum lower_type,
      frAccessPointEnum upper_type);

  /**
   * @brief Creates an access point object from x,y and layer num and adds it to
   * aps and apset. Also sets its initial accesses which will be filtered later
   *
   * @param aps Vector containing the access points
   * @param apset Set containing access points data (auxilary)
   * @param maxrect Rect limiting where the point can be
   * @param x access point x coord
   * @param y access point y coord
   * @param layer_num access point layer
   * @param lower_type lowest access cost considered
   * @param upper_type highest access cost considered
   */
  void createSingleAccessPoint(
      std::vector<std::unique_ptr<frAccessPoint>>& aps,
      std::set<std::pair<odb::Point, frLayerNum>>& apset,
      const gtl::rectangle_data<frCoord>& maxrect,
      frCoord x,
      frCoord y,
      frLayerNum layer_num,
      bool allow_planar,
      bool allow_via,
      frAccessPointEnum lower_type,
      frAccessPointEnum upper_type);

  /**
   * @brief Filters the accesses of all access points
   *
   * @details Receives every access point with their default
   * accesses to every direction. It will check if any access set as true is
   * valid, e.g. not cause DRVs. If it finds it to be invalid it will set that
   * access as false. If all accesses of an access point are found to be false
   * it will be deleted/disconsidered by the function that calls this.
   *
   * @param aps vector of access points of the pin
   * @param pin_shapes vector of pin shapes of the pin
   * @param pin the pin
   * @param inst_term terminal
   * @param is_std_cell_pin if the pin if from a standard cell
   */
  template <typename T>
  void filterMultipleAPAccesses(
      std::vector<std::unique_ptr<frAccessPoint>>& aps,
      const std::vector<gtl::polygon_90_set_data<frCoord>>& pin_shapes,
      T* pin,
      frInstTerm* inst_term,
      const bool& is_std_cell_pin);

  /**
   * @brief Filters access in a given planar direction.
   *
   * @param ap access point
   * @param layer_polys vector of pin polygons on every layer
   * @param dir candidate dir to the access
   * @param pin access pin
   * @param inst_term terminal
   *
   * @returns True if the access points can use planar access.
   */
  template <typename T>
  bool filterPlanarAccess(
      frAccessPoint* ap,
      const std::vector<gtl::polygon_90_data<frCoord>>& layer_polys,
      frDirEnum dir,
      T* pin,
      frInstTerm* inst_term);

  /**
   * @brief Determines if an access on the given direction would cause a DRV.
   *
   * @param ap access point
   * @param pin access pin
   * @param ps virtual path segment that would need to exist for this access
   * @param point access point coordinates
   * @param layer access layer
   */
  template <typename T>
  bool isPlanarViolationFree(frAccessPoint* ap,
                             T* pin,
                             frPathSeg* ps,
                             frInstTerm* inst_term,
                             odb::Point point,
                             frLayer* layer);

  /**
   * @brief Generates an end_point given an begin_point in the direction
   *
   * @param layer_polys Pin Polygons on the layer (used for a check)
   * TODO: maybe the check can be moves to isPointOusideShapes, but not sure
   * @param begin_point The begin reference point
   * @param layer_num layer where the point is being created
   * @param dir direction where the point will be created
   * @param is_block whether the begin_point is from a macro block
   *
   * @returns the generated end point
   */
  odb::Point genEndPoint(
      const std::vector<gtl::polygon_90_data<frCoord>>& layer_polys,
      const odb::Point& begin_point,
      frLayerNum layer_num,
      frDirEnum dir,
      bool is_block);

  /**
   * @brief Checks if a point is outside the layer_polygons
   *
   * @return if the point is outside the pin shapes
   */
  bool isPointOutsideShapes(
      const odb::Point& point,
      const std::vector<gtl::polygon_90_data<frCoord>>& layer_polys);

  /**
   * @brief Calculates the maximum extension a via has overhang on pin shapes
   *
   * @param inst_term the term representing the pin
   * @param ap the access point the via is centered on
   * @param polyset the polygon set representing pin shapes
   * @param via_def the via def
   *
   * @returns the maximum extension
   */
  frCoord viaMaxExt(frInstTerm* inst_term,
                    frAccessPoint* ap,
                    const gtl::polygon_90_set_data<frCoord>& polyset,
                    const frViaDef* via_def);

  /**
   * @brief Filters access through via on the access point
   *
   * @details Besides checking if the via can even exist, this will also check
   * later if a planar access can be done on upper layer to reach the via.
   * Access through only 1 of the cardinal directions is enough.
   *
   * @param ap access point
   * @param layer_polys Pin Polygons on the layer (used for a check)
   * @param polyset polys auxilary set (same information as polys)
   * @param pin access pin
   * @param inst_term instance terminal
   * @param try_all_vias If all vias will be tested instead of only the priority
   * ones
   */
  template <typename T>
  void filterViaAccess(
      frAccessPoint* ap,
      const std::vector<gtl::polygon_90_data<frCoord>>& layer_polys,
      const gtl::polygon_90_set_data<frCoord>& polyset,
      T* pin,
      frInstTerm* inst_term,
      bool try_all_vias = false);

  /**
   * @brief checks if an access point can have planar access, alters the point
   * to allow it and returns true if planar access is valid.
   *
   * @param ap Access point
   * @param layer_polys A vector of polygons organized by layer
   * @param pin Pin
   * @param inst_term the instance terminal object
   *
   * @returns True if the point can have planar access.
   */
  template <typename T>
  bool validateAPForPlanarAccess(
      frAccessPoint* ap,
      const std::vector<std::vector<gtl::polygon_90_data<frCoord>>>&
          layer_polys,
      T* pin,
      frInstTerm* inst_term);

  /**
   * @brief Checks if a Via has at least one valid planar access
   *
   * @param ap Access odb::Point
   * @param via Via checked
   * @param pin Pin checked
   * @param inst_term Instance Terminal
   * @param layer_polys The Pin polygons in the pertinent layer
   *
   * @return If the Via Access odb::Point is legal
   */
  template <typename T>
  bool checkViaPlanarAccess(
      frAccessPoint* ap,
      frVia* via,
      T* pin,
      frInstTerm* inst_term,
      const std::vector<gtl::polygon_90_data<frCoord>>& layer_polys);

  /**
   * @brief Checks if a the Via Access can be accessed from a given dir
   *
   * @param ap Access odb::Point
   * @param via Via checked
   * @param pin Pin checked
   * @param inst_term Instance Terminal
   * @param layer_polys The Pin polygons in the access point layer
   * @param dir The dir that the via will be accessed
   *
   * @return If an access from that direction causes no DRV
   */
  template <typename T>
  bool checkDirectionalViaAccess(
      frAccessPoint* ap,
      frVia* via,
      T* pin,
      frInstTerm* inst_term,
      const std::vector<gtl::polygon_90_data<frCoord>>& layer_polys,
      frDirEnum dir);

  /**
   * @brief Determines if a Via would cause a DRV.
   */
  template <typename T>
  bool isViaViolationFree(frAccessPoint* ap,
                          frVia* via,
                          T* pin,
                          frPathSeg* ps,
                          frInstTerm* inst_term,
                          odb::Point point);

  /**
   * @brief Serially updates some of general pin stats
   */
  void updatePinStats(
      const std::vector<std::unique_ptr<frAccessPoint>>& tmp_aps,
      frInstTerm* inst_term);

  /**
   * @brief Adjusts the coordinates for all access points of an instance
   *
   * @details access points are created with their coordinates relative to the
   * chip. They have to have their coordinates altered to be relative to their
   * instances, including rotation.
   */
  void revertAccessPoints(frInst* inst);

  /**
   * @brief Adjusts the coordinates for all access points of all instances
   *
   * @details call revertAccessPoints for all instances.
   */
  void revertAccessPoints();

  void prepPattern();

  /**
   * @brief Calls setEdgePrefAccessPoints for every pad and macro instance.
   */
  void prepEdgePrefAccessPoints();

  /**
   * @brief Prefers the access points closest to the cell edge each pin of a
   * pad or macro instance lies on.
   *
   * @details Global routing connects these pins at the same edge (see
   * odb/pinGeometry.h). A pin whose access points all lie farther from the
   * edge than another pin of the same term gets no preferred access point.
   *
   * @param inst pad or macro instance
   * @param outlines cache of instance outlines
   */
  void setEdgePrefAccessPoints(frInst* inst, odb::InstOutlines& outlines);

  /**
   * @brief generates valid access patterns for the unique inst, considers both
   * x and y of prepPatternInstHelper.
   *
   * @details The ports of a term are only weakly connected, so a term needs
   * one access point, not one per port. When no pattern gives every port an
   * access point, the search is retried with one access point per term.
   *
   * @param unique_inst unique inst
   */
  void prepPatternInst(frInst* unique_inst);

  /**
   * @brief whether a term of the unique inst has access points on more than
   * one of its pins (ports)
   */
  bool hasMultiPortTerm(frInst* unique_inst);

  /**
   * @brief generates valid access patterns for the unique inst
   *
   * @param unique_inst unique inst
   * @param use_x whether the x or y average coordinate of the access points of
   * a pin will be used for sorting it.
   * @param allow_planar when true, access points with valid planar access do
   * not require placing an up-via during pattern DRC checking.
   * @param one_ap_per_term when true, a pattern has one access point per
   * term instead of one per pin of the term.
   *
   * @returns the number of access patterns found.
   */
  int prepPatternInstHelper(frInst* unique_inst,
                            bool use_x,
                            bool allow_planar = false,
                            bool one_ap_per_term = false);

  int genPatterns(frInst* unique_inst,
                  const std::vector<PatternStep>& steps,
                  bool allow_planar = false);

  int genPatternsHelper(frInst* unique_inst,
                        const std::vector<PatternStep>& steps,
                        std::set<std::vector<int>>& inst_access_patterns,
                        std::set<std::pair<int, int>>& used_access_points,
                        std::set<std::pair<int, int>>& viol_access_points,
                        int max_access_point_size,
                        bool allow_planar = false);

  /**
   * @brief Initializes the nodes' data structures that will be used to solve
   * the DP problem
   */
  void genPatternsInit(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps,
      std::set<std::vector<int>>& inst_access_patterns,
      std::set<std::pair<int, int>>& used_access_points,
      std::set<std::pair<int, int>>& viol_access_points);

  /**
   * @brief Resets the nodes' data structures that will be used to solve the
   * DP problem
   */
  void genPatternsReset(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps);

  /**
   * @brief Determines the value of all the paths of the DP problem
   */
  void genPatternsPerform(
      frInst* unique_inst,
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps,
      std::vector<int>& vio_edges,
      const std::set<std::pair<int, int>>& used_access_points,
      const std::set<std::pair<int, int>>& viol_access_points,
      int max_access_point_size,
      bool allow_planar = false);

  /**
   * @brief Determines the edge cost between two DP nodes
   */
  int getEdgeCost(frInst* unique_inst,
                  FlexDPNode* prev_node,
                  FlexDPNode* curr_node,
                  const std::vector<PatternStep>& steps,
                  std::vector<int>& vio_edges,
                  const std::set<std::pair<int, int>>& used_access_points,
                  const std::set<std::pair<int, int>>& viol_access_points,
                  int max_access_point_size,
                  bool allow_planar,
                  bool lower_bound);

  /**
   * @brief Extracts the access patterns given the graph nodes composing the
   * access points relationship
   *
   * @param inst instance
   * @param nodes {step,access_point} nodes of the access pattern graph
   * @param steps steps of the access pattern search
   * @param used_access_points a set of all used access points
   *
   * @returns a vector of ints representing the access pattern in the form:
   * access_pattern[step_idx] = index of the step's chosen access point
   */
  std::vector<int> extractAccessPatternFromNodes(
      frInst* inst,
      const std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps,
      std::set<std::pair<int, int>>& used_access_points);

  /**
   * @brief Commits to the best path (solution) on the DP graph
   */
  bool genPatternsCommit(
      frInst* unique_inst,
      const std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps,
      bool& is_valid,
      std::set<std::vector<int>>& inst_access_patterns,
      std::set<std::pair<int, int>>& used_access_points,
      std::set<std::pair<int, int>>& viol_access_points,
      int max_access_point_size,
      bool allow_planar = false);

  /**
   * @brief Auxilary function for debugging
   */
  void genPatternsPrintDebug(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps);

  /**
   * @brief Auxilary function for debugging
   */
  void genPatternsPrint(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<PatternStep>& steps);

  /**
   * @brief Converts a nested indexing system of edges to a flat one
   */
  int getFlatEdgeIdx(int prev_idx_1,
                     int prev_idx_2,
                     int curr_idx_2,
                     int idx_2_dim);

  /**
   * @brief Checks for any DRVs.
   *
   * @returns false if any DRVs.
   */
  bool genPatternsGC(
      const std::set<frBlockObject*>& target_objs,
      const std::vector<std::pair<frConnFig*, frBlockObject*>>& objs,
      PatternType pattern_type,
      std::set<frBlockObject*>* owners = nullptr);

  /**
   * @brief populates the insts_set_ data structure
   */
  void buildInstsSet();

  /**
   * @brief organizes all the insts in a vector of clusters, each cluster being
   * a vector of insts a adjacent insts
   *
   * @returns the vector of vectors of insts
   */
  std::vector<std::vector<frInst*>> computeInstRows();

  /**
   * @brief Verifies if both instances are abuting
   *
   * @returns true if the instances abute
   */
  bool instancesAreAbuting(frInst* inst_1, frInst* inst_2) const;

  /**
   * @brief Find a cluster of instances that are touching the passed instance
   *
   * @returns a vector of the clusters of touching insts
   */
  std::vector<frInst*> getAdjacentInstancesCluster(frInst* inst) const;

  void prepPatternInstRows(std::vector<std::vector<frInst*>> inst_rows);

  /**
   * @brief determines the access patterns for all the instances on a row
   *
   * @details uses the DP graph approach described in TAO of PAO paper to
   * determine the access patters.
   *
   * @param insts instances on the row
   */
  void genInstRowPattern(std::vector<frInst*>& insts);

  /**
   * @brief initializes the nodes data strucutes that will be used to solve the
   * DP problem
   *
   * @param nodes the empy nodes data structure
   * @param insts instances on the row
   */
  void genInstRowPatternInit(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<frInst*>& insts);

  /**
   * @brief Determines the value of all the paths of the DP problem
   *
   * @param nodes the nodes data structure
   * @param insts instances on the row
   */
  void genInstRowPatternPerform(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<frInst*>& insts);

  /**
   * @brief Commits to the best path (solution) on the DP graph
   *
   * @param nodes the nodes data structure
   * @param insts instances on the row
   */
  void genInstRowPatternCommit(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<frInst*>& insts);

  /**
   * @brief Auxilary function for debugging
   *
   * @param nodes the nodes data structure
   * @param insts instances on the row
   */
  void genInstRowPatternPrint(
      std::vector<std::vector<std::unique_ptr<FlexDPNode>>>& nodes,
      const std::vector<frInst*>& insts);

  /**
   * @brief Determines the edge cost between two nodes
   */
  int getEdgeCost(FlexDPNode* prev_node,
                  FlexDPNode* curr_node,
                  const std::vector<frInst*>& insts,
                  bool lower_bound);

  /**
   * @brief Auxilary to determine DRVs.
   *
   * @param inst unique instance
   * @param access_pattern access pattern
   * @param objs TODO: not sure why this is a parameter at all
   * @param vias TODO: ditto
   * @param isPrev whether this is the previous or current node
   */
  void addAccessPatternObj(
      frInst* inst,
      FlexPinAccessPattern* access_pattern,
      std::vector<std::pair<frConnFig*, frBlockObject*>>& objs,
      std::vector<std::unique_ptr<frVia>>& vias,
      bool isPrev);

  friend class ViaInPinTest;
  friend class RoutingCallBack;
  friend class GetEdgeCostLowerBoundTest;
};

class FlexPinAccessPattern
{
 public:
  // getter
  const std::vector<frAccessPoint*>& getPattern() const { return pattern_; }
  frAccessPoint* getBoundaryAP(bool isLeft) const
  {
    return isLeft ? left_ : right_;
  }
  int getCost() const { return cost_; }
  // setter
  void addAccessPoint(frAccessPoint* in) { pattern_.push_back(in); }
  void setBoundaryAP(bool isLeft, frAccessPoint* in)
  {
    if (isLeft) {
      left_ = in;
    } else {
      right_ = in;
    }
  }
  void updateCost()
  {
    cost_ = 0;
    for (auto& ap : pattern_) {
      if (ap) {
        cost_ += ap->getCost();
      }
    }
  }

 private:
  std::vector<frAccessPoint*> pattern_;
  frAccessPoint* left_ = nullptr;
  frAccessPoint* right_ = nullptr;
  int cost_ = std::numeric_limits<int>::max();
  template <class Archive>
  void serialize(Archive& ar, unsigned int version);
  friend class boost::serialization::access;
};

// dynamic programming related
class FlexDPNode
{
 public:
  // getters
  int getPathCost() const { return pathCost_; }
  int getNodeCost() const { return nodeCost_; }
  FlexDPNode* getPrevNode() const { return prev_node_; }
  std::pair<int, int> getIdx() const { return idx_; }
  bool isSource() const { return virtual_source_; }
  bool isSink() const { return virtual_sink_; }
  bool isVirtual() const { return (virtual_source_ || virtual_sink_); }

  // setters
  void setPathCost(int in) { pathCost_ = in; }
  void setNodeCost(int in) { nodeCost_ = in; }
  void setPrevNode(FlexDPNode* in) { prev_node_ = in; }
  void setIdx(std::pair<int, int> in) { idx_ = std::move(in); }
  void setAsSource() { virtual_source_ = true; }
  void setAsSink() { virtual_sink_ = true; }

  bool hasPrevNode() const { return prev_node_ != nullptr; }

 private:
  bool virtual_source_ = false;
  bool virtual_sink_ = false;
  int pathCost_ = std::numeric_limits<int>::max();
  int nodeCost_ = std::numeric_limits<int>::max();
  /*either {pin_idx, acc_point_idx} or {inst_idx, acc_pattern_idx} depending on
   * context*/
  std::pair<int, int> idx_ = {-1, -1};
  FlexDPNode* prev_node_ = nullptr;
};

template <typename MinEdgeCostFn, typename EvalEdgeCostFn>
void relaxDPNodeWithLowerBound(
    const std::vector<std::unique_ptr<FlexDPNode>>& prev_nodes,
    FlexDPNode* curr_node,
    MinEdgeCostFn&& min_edge_cost,
    EvalEdgeCostFn&& eval_edge_cost)
{
  struct Candidate
  {
    int min_cost;
    int prev_idx;
    FlexDPNode* node;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(prev_nodes.size());
  for (int prev_idx = 0; prev_idx < static_cast<int>(prev_nodes.size());
       ++prev_idx) {
    FlexDPNode* prev_node = prev_nodes[prev_idx].get();
    if (prev_node->getPathCost() == std::numeric_limits<int>::max()) {
      continue;
    }
    candidates.push_back(
        {prev_node->getPathCost() + min_edge_cost(prev_idx, prev_node),
         prev_idx,
         prev_node});
  }
  std::sort(candidates.begin(),
            candidates.end(),
            [](const Candidate& a, const Candidate& b) {
              return std::tie(a.min_cost, a.prev_idx)
                     < std::tie(b.min_cost, b.prev_idx);
            });

  int best_cost = std::numeric_limits<int>::max();
  int best_prev_idx = std::numeric_limits<int>::max();
  for (const Candidate& cand : candidates) {
    if (cand.min_cost > best_cost
        || (cand.min_cost == best_cost && cand.prev_idx >= best_prev_idx)) {
      break;
    }
    const int total_cost = cand.node->getPathCost() + eval_edge_cost(cand.node);
    if (total_cost < best_cost
        || (total_cost == best_cost && cand.prev_idx < best_prev_idx)) {
      best_cost = total_cost;
      best_prev_idx = cand.prev_idx;
      curr_node->setPathCost(total_cost);
      curr_node->setPrevNode(cand.node);
    }
  }
}
}  // namespace drt
