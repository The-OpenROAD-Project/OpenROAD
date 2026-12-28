// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "grid_component.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "pdn/PdnGen.hh"
#include "polygon.h"
#include "shape.h"

namespace pdn {
class Grid;
class InstanceGrid;

class Straps : public GridComponent
{
 public:
  Straps(Grid* grid,
         odb::dbTechLayer* layer,
         int width,
         int pitch,
         int spacing = 0,
         int number_of_straps = 0);

  // the nets have to be set first, since every type but kFirst depends on how
  // wide the group is
  void setOffset(int offset, StrapOffsetType type = StrapOffsetType::kFirst);
  int getOffset() const { return offset_; }
  void setSnapToGrid(bool snap);

  void setExtend(ExtensionMode mode);
  // how far past the extension target the straps run, never past the grid
  // boundary
  void setExtendDistance(int distance) { extend_distance_ = distance; }
  int getExtendDistance() const { return extend_distance_; }
  void setStrapStartEnd(int start, int end);
  int getStrapStart() const { return strap_start_; }
  int getStrapEnd() const { return strap_end_; }

  void makeShapes(const Shape::ShapeTreeMap& other_shapes) override;

  odb::dbTechLayer* getLayer() const { return layer_; }
  void setLayer(odb::dbTechLayer* layer) { layer_ = layer; }
  int getWidth() const { return width_; }
  void setWidth(int width) { width_ = width; }
  int getSpacing() const { return spacing_; }
  void setSpacing(int spacing) { spacing_ = spacing; }
  int getPitch() const { return pitch_; }
  void setPitch(int pitch) { pitch_ = pitch; }
  ExtensionMode getExtendMode() const { return extend_mode_; }
  void setDirection(const odb::dbTechLayerDir& direction)
  {
    direction_ = direction;
  }
  odb::dbTechLayerDir getDirection() const { return direction_; }
  bool isHorizontal() const
  {
    return direction_ == odb::dbTechLayerDir::HORIZONTAL;
  }
  void setAllowOutsideCoreArea(bool allow_out_of_core)
  {
    allow_out_of_core_ = allow_out_of_core;
  }

  void report() const override;
  Type type() const override { return GridComponent::kStrap; }

  void checkLayerSpecifications() const override;

  // get the width of a set of straps, useful when estimating the shape of the
  // straps.
  int getStrapGroupWidth() const;

 protected:
  bool checkLayerOffsetSpecification(bool error = false) const;
  std::string getNetString() const;

  // True when offset_ is written in the grid's as-drawn frame and therefore
  // has to be mirrored for a flipped instance.  Components that resolve their
  // own absolute position return false.
  virtual bool honorsGridFlip() const { return true; }

  // The parts of a strap that fall inside the area it belongs to, run along
  // the layer's own direction.  Only the length is clipped: where a strap sits
  // and how wide it is are the sweep's business.
  std::vector<odb::Rect> clipToExtent(const odb::Rect& strap,
                                      const Region& extent) const;

 private:
  odb::dbTechLayer* layer_;
  int width_;
  int spacing_;
  int pitch_;
  // where the center of the first strap sits, whatever point of the group the
  // offset was given for
  int offset_ = 0;
  int number_of_straps_;
  odb::dbTechLayerDir direction_;
  bool snap_ = false;
  ExtensionMode extend_mode_ = ExtensionMode::kCore;
  int extend_distance_ = 0;
  int strap_start_ = 0;
  int strap_end_ = 0;
  bool allow_out_of_core_ = false;

  // Sweep the strap positions along one axis.  extent_start/extent_end are the
  // fixed span of every strap on the other axis; offset_ is measured from
  // pos_origin and the sweep advances towards pos_limit, so pos_limit sitting
  // below pos_origin is what makes the sweep run backwards for a mirrored grid.
  void makeStraps(int extent_start,
                  int extent_end,
                  int pos_origin,
                  int pos_limit,
                  int abs_start,
                  int abs_end,
                  bool is_delta_x,
                  const TechLayer& layer,
                  const Shape::ObstructionTree& avoid,
                  const Region& extent);
};

class FollowPins : public Straps
{
 public:
  FollowPins(Grid* grid, odb::dbTechLayer* layer, int width);

  void makeShapes(const Shape::ShapeTreeMap& other_shapes) override;
  void clearShapes() override
  {
    GridComponent::clearShapes();
    max_boundary_overhang_.reset();
  }

  Type type() const override { return GridComponent::kFollowpin; }

  void checkLayerSpecifications() const override;
  int getMaxBoundaryOverhang() const;

 private:
  struct RowRails
  {
    odb::dbRow* row;
    bool from_pins;
    std::vector<std::pair<int, bool>> rails;
  };

  int row_height_;
  mutable std::optional<int> max_boundary_overhang_;

  // search for the shape of the power pins in the standard cells to determine
  // the width if possible
  void determineWidth();
  void determinePitch();
  std::vector<RowRails> collectRowRails() const;
};

class PadDirectConnectionStraps : public Straps
{
 public:
  PadDirectConnectionStraps(
      Grid* grid,
      odb::dbITerm* iterm,
      const std::vector<odb::dbTechLayer*>& connect_pad_layers,
      std::shared_ptr<odb::PtrMap<odb::dbNet, int>>& net_to_pin_count);

  // true if the iterm can be connected to a ring
  bool canConnect() const;

  void setTargetType(odb::dbWireShapeType type) { target_shapes_type_ = type; }

  bool make(Shape::ShapeTreeMap& shapes,
            Shape::ObstructionTreeMap& obstructions) override;
  void makeShapes(const Shape::ShapeTreeMap& other_shapes) override;
  bool refineShapes(Shape::ShapeTreeMap& all_shapes,
                    Shape::ObstructionTreeMap& all_obstructions) override;

  void report() const override;
  Type type() const override { return GridComponent::kPadConnect; }

  // disable layer spec checks
  void checkLayerSpecifications() const override {}

  odb::dbITerm* getITerm() const { return iterm_; }

  void getConnectableShapes(Shape::ShapeTreeMap& shapes) const override;

  // cut shapes and remove if connection to ring is not possible
  void cutShapes(const Shape::ObstructionTreeMap& obstructions) override;

  static void unifyConnectionTypes(
      const std::vector<PadDirectConnectionStraps*>& straps);

  // report how the connections made to the pads are distributed over the nets
  static void reportConnectionBalance(
      const std::vector<GridComponent*>& components);
  bool checkForRepairChannels() const override { return false; }

 private:
  enum class ConnectionType
  {
    kNone,
    kEdge,
    kOverPads
  };

  odb::dbITerm* iterm_;
  std::optional<odb::dbWireShapeType> target_shapes_type_;
  std::map<Shape*, Shape*> target_shapes_;
  std::map<Shape*, odb::Rect> target_pin_shape_;
  odb::dbDirection pad_edge_;
  ConnectionType type_ = ConnectionType::kNone;
  std::vector<odb::dbTechLayer*> layers_;

  std::vector<odb::dbBox*> pins_;

  std::shared_ptr<odb::PtrMap<odb::dbNet, int>> net_to_pin_count_;

  // shape this strap is currently attempting to reach and the pin it
  // originated from, used to check if the strap survived cutting
  ShapePtr target_;
  odb::Rect target_pin_;

  // number of times the connections on this pad have been built
  static constexpr int kMaxGroupBuildAttempts = 2;
  int group_attempts_ = 0;

  std::string getName() const;

  // find all the dbBox's to attempt to connect to
  void initialize(ConnectionType type);

  bool isConnectHorizontal() const;

  std::vector<odb::dbBox*> getPinsFacingCore();
  std::vector<odb::dbBox*> getPinsFormingRing();
  odb::PtrMap<odb::dbTechLayer, std::vector<odb::dbBox*>> getPinsByLayer()
      const;

  void makeShapesFacingCore(const Shape::ShapeTreeMap& other_shapes);

  // the connections on a pad are built together so that they can be placed
  // with knowledge of each other and balanced across the nets
  bool buildGroup(Shape::ShapeTreeMap& shapes,
                  Shape::ObstructionTreeMap& obstructions);
  // build this strap at a given position on the pad, returns true if the
  // strap survives cutting and still reaches the shape it is targeting
  bool buildOverPadAt(int offset,
                      const Shape::ShapeTreeMap& other_shapes,
                      const Shape::ObstructionTreeMap& obstructions);
  bool makeShapeOverPad(int offset, const Shape::ShapeTreeMap& other_shapes);
  // find a position on the pad where this strap can reach the ring
  bool buildOverPad(int index,
                    const Shape::ShapeTreeMap& other_shapes,
                    const Shape::ObstructionTreeMap& obstructions);
  // determine the width and spacing shared by the straps on this pad
  bool computeOverPadLanes(int group_size, int& width, int& spacing) const;
  // position the strap at index would historically have been built at
  int getDefaultLaneOffset(int index, int width, int spacing) const;
  odb::Rect getMergedPinShape() const;
  void clearOverPadShapes();
  // discard the shapes that no longer reach anything on the net after cutting
  bool keepShapesReachingTarget(const Shape::ShapeTreeMap& other_shapes);
  Shape* findConnectableShape(const odb::Rect& rect,
                              const Shape::ShapeTreeMap& other_shapes) const;

  int getNetConnectionCount() const;
  void addNetConnection();

  std::vector<PadDirectConnectionStraps*> getAssociatedStraps() const;
  const std::vector<odb::dbBox*>& getPins() const { return pins_; }

  ShapePtr getClosestShape(const Shape::ShapeTree& search_shapes,
                           const odb::Rect& pin_shape,
                           odb::dbNet* net) const;
  bool snapRectToClosestShape(const ShapePtr& closest_shape,
                              const odb::Rect& pin_shape,
                              odb::Rect& new_shape) const;

  bool strapViaIsObstructed(Shape* shape,
                            const Shape::ShapeTreeMap& other_shapes,
                            const Shape::ObstructionTreeMap& other_obstructions,
                            bool recheck) const;

  void setConnectionType(ConnectionType type);
  ConnectionType getConnectionType() const { return type_; }

  bool refineShape(Shape* shape,
                   const odb::Rect& pin_shape,
                   const Shape::ShapeTreeMap& all_shapes,
                   const Shape::ObstructionTreeMap& all_obstructions);
  bool isTargetShape(const Shape* shape) const;
};

// Connects a macro supply pin to the grid beside it rather than above it.
//
// Every connection PDN makes is a via, and a via needs two shapes on
// different layers to overlap, so a macro pin that nothing crosses cannot be
// reached however close a strap runs past the macro.  This grows the pin
// along its own layer and out of the macro until it reaches a shape it has a
// connect rule to, which is what PadDirectConnectionStraps does for a pad
// cell -- with the outline of the macro in place of the core area, so that a
// pin in the notch of an L, T or U shaped macro grows out of the notch.
//
// It is built after the vias, on the pins none of them reached, so a pin the
// ordinary top-down flow already connected is left exactly as it was.
class MacroEdgeConnectionStraps : public Straps
{
 public:
  MacroEdgeConnectionStraps(
      InstanceGrid* grid,
      odb::dbITerm* iterm,
      odb::dbTechLayer* layer,
      const odb::Rect& pin,
      odb::Direction2D direction,
      const ShapePtr& target,
      std::shared_ptr<const Shape::ObstructionTreeMap> macro_obstructions);

  void makeShapes(const Shape::ShapeTreeMap& other_shapes) override;
  void cutShapes(const Shape::ObstructionTreeMap& obstructions) override;

  void report() const override;
  Type type() const override { return GridComponent::kMacroEdgeConnect; }

  // the layer, width and direction all come from the pin
  void checkLayerSpecifications() const override {}

  std::vector<odb::dbNet*> getNets() const override;

  bool isAutoInserted() const override { return true; }
  // this is a connection to a pin, not a strap in need of one
  bool checkForRepairChannels() const override { return false; }
  bool allowDbPins() const override { return false; }

  // True once the strap survived cutting and still joins the pin to the shape
  // it was built to reach.
  bool isConnected() const;
  // True once a via has been built on it.  Without one it reaches the shape it
  // was grown to and connects to nothing.
  bool hasVias() const;

  // Grow every supply pin of the macro that no via reached out to the nearest
  // shape it has a connect rule to, and rebuild the vias if anything was
  // added.
  static void connectUnreachedPins(InstanceGrid* grid,
                                   const Shape::ShapeTreeMap& global_shapes,
                                   Shape::ObstructionTreeMap& obstructions);

 private:
  odb::dbITerm* iterm_;
  odb::Rect pin_;
  // the end of the pin the strap leaves by: one of NORTH, SOUTH, EAST or WEST
  odb::Direction2D direction_;
  ShapePtr target_;
  // the macro's own metal, shared by every strap grown out of it
  std::shared_ptr<const Shape::ObstructionTreeMap> macro_obstructions_;

  std::string getName() const;
};

class RepairChannelStraps : public Straps
{
 public:
  RepairChannelStraps(Grid* grid,
                      Straps* target,
                      odb::dbTechLayer* connect_to,
                      const Shape::ObstructionTreeMap& other_shapes,
                      const odb::PtrSet<odb::dbNet>& nets,
                      const odb::Rect& area,
                      const odb::Rect& available_area,
                      const odb::Rect& obs_check_area);

  Type type() const override { return GridComponent::kRepairChannel; }

  void report() const override;

  // returns only the nets that need to be repaired.
  std::vector<odb::dbNet*> getNets() const override;

  // cut shapes and remove any segments outside of the area
  void cutShapes(const Shape::ObstructionTreeMap& obstructions) override;

  bool isRepairValid() const { return !invalid_; }

  bool isAtEndOfRepairOptions() const;
  void continueRepairs(const Shape::ObstructionTreeMap& other_shapes);
  bool testBuild(const Shape::ShapeTreeMap& local_shapes,
                 const Shape::ObstructionTreeMap& obstructions);
  bool isEmpty() const;

  bool isAutoInserted() const override { return true; }

  void addNets(const odb::PtrSet<odb::dbNet>& nets)
  {
    nets_.insert(nets.begin(), nets.end());
  }
  const odb::Rect& getArea() const { return area_; }

  // static functions to help build repair channels
  // repair unconnected straps by adding repair channel straps
  static void repairGridChannels(Grid* grid,
                                 const Shape::ShapeTreeMap& global_shapes,
                                 Shape::ObstructionTreeMap& obstructions,
                                 bool allow,
                                 PDNRenderer* renderer);

  struct RepairChannelArea
  {
    odb::Rect area;
    odb::Rect available_area;
    odb::Rect obs_area;
    Straps* target;
    odb::dbTechLayer* connect_to;
    odb::PtrSet<odb::dbNet> nets;
  };
  // find all straps in grid that are not connected for anything
  //
  // obstructions are only needed to tell a shape this grid cannot reach from
  // one it has simply not reached yet; left out, nothing is known to be owned
  // by another grid and every unconnected shape is reported, which is what the
  // debug renderer wants to draw.
  static std::vector<RepairChannelArea> findRepairChannels(
      Grid* grid,
      const Shape::ObstructionTreeMap& obstructions = {});
  bool allowDbPins() const override { return false; }

 protected:
  // determineOffset resolves an absolute position from the channel geometry and
  // converts it to a low-edge offset, so it is already in the placed frame and
  // must not be mirrored again
  bool honorsGridFlip() const override { return false; }

 private:
  odb::PtrSet<odb::dbNet> nets_;
  odb::dbTechLayer* connect_to_;
  odb::Rect area_;
  odb::Rect available_area_;
  odb::Rect obs_check_area_;

  bool invalid_ = false;

  // search for the right width, spacing, and offset to connect to the channel
  void determineParameters(const Shape::ObstructionTreeMap& obstructions);
  bool determineOffset(const Shape::ObstructionTreeMap& obstructions,
                       int extra_offset = 0,
                       int bisect_dist = 0,
                       int level = 0);

  static std::vector<RepairChannelArea> findRepairChannels(
      Grid* grid,
      const Shape::ShapeTree& shapes,
      odb::dbTechLayer* layer,
      const Shape::ObstructionTreeMap& obstructions);
  // whether the area a via out of shape would need is claimed by a different
  // grid all the way along it, so that this grid cannot connect the shape
  // upward wherever it tries
  static bool isRouteUpOwnedByAnotherGrid(
      Grid* grid,
      const Shape* shape,
      odb::dbTechLayer* target,
      const Shape::ObstructionTreeMap& obstructions);
  static Straps* getTargetStrap(Grid* grid, odb::dbTechLayer* layer);
  static odb::dbTechLayer* getHighestStrapLayer(Grid* grid);

  // the layer a repair strap on layer is powered from, and whether that layer
  // is above it
  static odb::dbTechLayer* getFeedLayer(Grid* grid,
                                        odb::dbTechLayer* layer,
                                        odb::dbTechLayer* connect_to,
                                        bool& is_above);
  // grow the channel along the strap direction until every net reaches a shape
  // of its own net that can power it
  static void extendChannelToFeed(Grid* grid,
                                  RepairChannelArea& channel,
                                  const odb::Rect& grid_core);

  int getNextWidth() const;
  int getMaxLength() const;
};

}  // namespace pdn
