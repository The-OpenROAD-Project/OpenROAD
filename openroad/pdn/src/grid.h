// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#pragma once

#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "polygon.h"
#include "shape.h"
#include "via.h"

namespace utl {
class Logger;
}  // namespace utl

namespace pdn {
class VoltageDomain;
class Rings;
class Straps;
class Connect;
class GridComponent;
class GridSwitchedPower;
class PadDirectConnectionStraps;
class MacroEdgeConnectionStraps;

class PdnGen;

// Distances off the four edges of a cell, as -halo and -core_offsets are given.
// The values name the edges of the cell as it was drawn, so placing the cell
// moves a value to whichever edge that one becomes: the opposite edge for a
// flip, an adjacent edge for a quarter turn.  transform() does that remapping.
struct EdgeSpec
{
  int left = 0;
  int bottom = 0;
  int right = 0;
  int top = 0;

  // the wrapped PdnGen API takes these as a plain array
  static EdgeSpec fromArray(const std::array<int, 4>& values)
  {
    return {values[0], values[1], values[2], values[3]};
  }

  bool isZero() const
  {
    return left == 0 && bottom == 0 && right == 0 && top == 0;
  }

  // Remap from the cell's as-drawn frame into the frame it is placed in.
  EdgeSpec transform(odb::dbOrientType orient) const;
  // The inverse, for reporting a resolved spec back to the user in the terms
  // they wrote it in.
  EdgeSpec untransform(odb::dbOrientType orient) const;
};

class Grid
{
 public:
  enum Type
  {
    kCore,
    kInstance,
    kExisting,
    kDummy
  };

  Grid(VoltageDomain* domain,
       const std::string& name,
       bool starts_with_power,
       const std::vector<odb::dbTechLayer*>& generate_obstructions);
  virtual ~Grid();

  std::string getName() const { return name_; }
  // returns the long name of the grid.
  virtual std::string getLongName() const { return getName(); }

  void setDomain(VoltageDomain* domain) { domain_ = domain; }
  VoltageDomain* getDomain() const { return domain_; }

  virtual void report() const;
  // extra header lines for report(), printed right after the grid type
  virtual void reportHeader() const {}
  virtual Type type() const = 0;
  static std::string typeToString(Type type);

  odb::dbBlock* getBlock() const;
  utl::Logger* getLogger() const;

  virtual void addRing(std::unique_ptr<Rings> ring);
  virtual void addStrap(std::unique_ptr<Straps> strap);
  virtual void addConnect(std::unique_ptr<Connect> connect);

  void removeStrap(Straps* strap);

  odb::PtrSet<odb::dbTechLayer> connectableLayers(
      odb::dbTechLayer* layer) const;

  // specify the layers to convert to pins
  void setPinLayers(const std::vector<odb::dbTechLayer*>& layers)
  {
    pin_layers_.clear();
    pin_layers_.insert(layers.begin(), layers.end());
  }
  const odb::PtrSet<odb::dbTechLayer>& getPinLayers() const
  {
    return pin_layers_;
  }

  // make the shapes for this grid
  void makeShapes(const Shape::ShapeTreeMap& global_shapes,
                  const Shape::ObstructionTreeMap& obstructions);
  virtual Shape::ShapeTreeMap getShapes() const;

  // make the vias for the this grid
  void makeVias(const Shape::ShapeTreeMap& global_shapes,
                const Shape::ObstructionTreeMap& obstructions,
                Shape::ObstructionTreeMap& local_obstructions);
  void makeVias(const Shape::ShapeTreeMap& global_shapes,
                const Shape::ObstructionTreeMap& obstructions);
  void getVias(std::vector<ViaPtr>& vias) const;
  void clearVias() { vias_.clear(); }
  void removeVia(const ViaPtr& via);
  // remove all vias which are invalid
  void removeInvalidVias();

  bool startsWithPower() const { return starts_with_power_; }
  bool startsWithGround() const { return !startsWithPower(); }

  // Orientation of the frame the grid's user-specified offsets are written in.
  // Only instance grids can be anything but R0.
  virtual odb::dbOrientType getOrientation() const
  {
    return odb::dbOrientType::R0;
  }

  // Whether an orientation mirrors the placed x and y axes relative to the
  // orientation a grid's straps are written against -- R0 for the four
  // orientations that keep the axes, R90 for the four that swap them.
  struct AxisMirror
  {
    bool x;
    bool y;
  };
  static AxisMirror getAxisMirror(odb::dbOrientType orient);

  // True when this grid's frame is mirrored along x (y), so that an offset
  // measured from the low edge belongs at the high edge instead.  Unlike
  // EdgeSpec::transform these never account for the quarter turn itself: a
  // strap's direction comes from its layer, which does not turn with the
  // instance.
  bool mirrorsX() const;
  bool mirrorsY() const;

  void setAllowRepairChannels(bool allow) { allow_repair_channels_ = allow; }
  bool allowsRepairChannels() const { return allow_repair_channels_; }

  // returns the ordered nets for this grid.
  virtual std::vector<odb::dbNet*> getNets(bool starts_with_power) const;
  std::vector<odb::dbNet*> getNets() const
  {
    return getNets(starts_with_power_);
  };

  // returns the core area of the grid
  virtual odb::Rect getDomainArea() const;
  // returns the largest boundary for the grid
  virtual odb::Rect getGridArea() const;
  // returns the outline of the rings
  virtual odb::Rect getRingArea() const;
  // returns the core area to use for extending straps
  virtual odb::Rect getDomainBoundary() const;
  // returns the  largest boundary to use for extending straps
  virtual odb::Rect getGridBoundary() const;
  // returns the grid boundary pulled in to the inner edge of the pad ring
  odb::Rect getPadRingArea() const;
  // returns the die pulled in to the inner edge of the placed pads on each
  // side that has them, or nothing when no pads are placed

  // The same areas as outlines.  Each mirrors exactly one of the rectangles
  // above, including where a subclass redefines what that rectangle means: on
  // a rectangular floorplan a caller written against these behaves
  // identically, and on a polygon one they follow the real outline.
  virtual Region getDomainRegion() const;
  virtual Region getGridRegion() const;
  virtual Region getDomainBoundaryRegion() const;
  virtual Region getGridBoundaryRegion() const;

  // How far a band can be run outwards to reach the ring beside it.  Falls
  // back to the band's own edge when no ring is there.
  int getRingReach(const odb::Rect& band, const odb::Point& normal) const;

  const std::vector<std::unique_ptr<Rings>>& getRings() const { return rings_; }
  const std::vector<std::unique_ptr<Straps>>& getStraps() const
  {
    return straps_;
  }
  const std::vector<std::unique_ptr<Connect>>& getConnect() const
  {
    return connect_;
  }

  // returns the obstructions the other grids should be aware of,
  // such as the outline of an instance or layers in use
  virtual void getGridLevelObstructions(ShapeVectorMap& obstructions) const;
  void getObstructions(Shape::ObstructionTreeMap& obstructions) const;

  void resetShapes();

  std::map<Shape*, std::vector<odb::dbBox*>> writeToDb(
      const odb::PtrMap<odb::dbNet, odb::dbSWire*>& net_map,
      const odb::PtrMap<odb::dbNet, odb::dbBTerm*>& bterm_map,
      const Shape::ObstructionTreeMap& obstructions) const;
  void makeRoutingObstructions(odb::dbBlock* block) const;

  static void makeInitialObstructions(
      odb::dbBlock* block,
      ShapeVectorMap& obs,
      const odb::PtrSet<odb::dbInst>& skip_insts,
      const odb::PtrSet<odb::dbNet>& skip_nets,
      utl::Logger* logger);
  static void makeInitialShapes(odb::dbBlock* block,
                                ShapeVectorMap& shapes,
                                utl::Logger* logger);

  virtual bool isReplaceable() const { return false; }

  virtual void checkSetup() const;

  void setSwitchedPower(GridSwitchedPower* cell);

  void ripup();

  virtual odb::PtrSet<odb::dbInst> getInstances() const;
  // Instances whose obstructions this grid republishes itself and which
  // must therefore not be collected as block level obstructions.
  virtual odb::PtrSet<odb::dbInst> getObstructionExemptInstances() const
  {
    return {};
  }

  bool hasShapes() const;
  bool hasVias() const;

 protected:
  // find all intersections in the shapes which may become vias
  virtual void getIntersections(std::vector<ViaPtr>& intersections,
                                const Shape::ShapeTreeMap& shapes) const;

  // Connect anything this grid owns that no via reached.  Called after the
  // vias are made, so whatever the ordinary top-down flow already connected
  // is left exactly as it was.
  virtual void connectUnreachedPins(const Shape::ShapeTreeMap& global_shapes,
                                    Shape::ObstructionTreeMap& obstructions)
  {
  }

  virtual void cleanupShapes() {}

 private:
  VoltageDomain* domain_;
  std::string name_;
  bool starts_with_power_;

  std::unique_ptr<GridSwitchedPower> switched_power_cell_;

  bool allow_repair_channels_ = false;

  std::vector<std::unique_ptr<Rings>> rings_;
  std::vector<std::unique_ptr<Straps>> straps_;
  std::vector<std::unique_ptr<Connect>> connect_;

  odb::PtrSet<odb::dbTechLayer> pin_layers_;
  std::vector<odb::dbTechLayer*> obstruction_layers_;

  Via::ViaTree vias_;

  std::vector<GridComponent*> getGridComponents() const;
  void removeGridComponent(GridComponent* component);
  bool repairVias(const Shape::ShapeTreeMap& global_shapes,
                  Shape::ObstructionTreeMap& obstructions);
};

class CoreGrid : public Grid
{
 public:
  CoreGrid(VoltageDomain* domain,
           const std::string& name,
           bool start_with_power,
           const std::vector<odb::dbTechLayer*>& generate_obstructions);

  Type type() const override { return Grid::kCore; }

  odb::Rect getDomainBoundary() const override;
  Region getDomainRegion() const override;
  Region getDomainBoundaryRegion() const override;

  // the widest followpin rail on this grid, which overhangs the core by half
  // its width at the top and bottom rows
  int getFollowPinWidth() const;

  // finds all pad instances and adds connection straps to grid
  void setupDirectConnect(
      const std::vector<odb::dbTechLayer*>& connect_pad_layers);

  void getGridLevelObstructions(ShapeVectorMap& obstructions) const override;

 protected:
  void cleanupShapes() override;
};

class InstanceGrid : public Grid
{
 public:
  InstanceGrid(VoltageDomain* domain,
               const std::string& name,
               bool start_with_power,
               odb::dbInst* inst,
               const std::vector<odb::dbTechLayer*>& generate_obstructions);

  std::string getLongName() const override;

  void report() const override;
  void reportHeader() const override;
  Type type() const override { return Grid::kInstance; }

  odb::dbInst* getInstance() const { return inst_; }
  odb::PtrSet<odb::dbInst> getInstances() const override { return {inst_}; }
  odb::PtrSet<odb::dbInst> getObstructionExemptInstances() const override
  {
    return {inst_};
  }

  odb::dbOrientType getOrientation() const override
  {
    return inst_->getOrient();
  }

  std::vector<odb::dbNet*> getNets(bool starts_with_power) const override;

  using Halo = EdgeSpec;
  // halos are given in the master's as-drawn frame and are remapped onto the
  // placed instance; halos_ is always in the placed frame.
  void addHalo(const Halo& halos);
  void setGridToBoundary(bool value);

  odb::Rect getDomainArea() const override;
  odb::Rect getGridArea() const override;
  odb::Rect getDomainBoundary() const override;
  odb::Rect getGridBoundary() const override;
  Region getDomainRegion() const override;
  Region getGridRegion() const override;
  Region getDomainBoundaryRegion() const override;
  Region getGridBoundaryRegion() const override;

  void getGridLevelObstructions(ShapeVectorMap& obstructions) const override;

  void setReplaceable(bool replaceable) { replaceable_ = replaceable; }
  bool isReplaceable() const override { return replaceable_; }

  virtual bool isValid() const;
  void checkSetup() const override;

  // Detailed per-geometry obstructions of an instance (pads, macros, or with
  // include_pins = false, the non-pin routing/cut OBS of a fixed supply-only
  // row cell), split so metal under a pin does not block that pin's net.
  static ShapeVectorMap getDetailedInstanceObstructions(odb::dbInst* inst,
                                                        bool include_pins
                                                        = true);
  static ShapeVectorMap getInstanceObstructions(odb::dbInst* inst,
                                                const Halo& halo
                                                = {0, 0, 0, 0});
  static ShapeVectorMap getInstancePins(odb::dbInst* inst);

 protected:
  // find all intersections that also overlap with the power/ground pins based
  // on connectivity
  void getIntersections(std::vector<ViaPtr>& vias,
                        const Shape::ShapeTreeMap& shapes) const override;

  // grow the macro's supply pins sideways to the grid beside it when no via
  // landed on them
  void connectUnreachedPins(const Shape::ShapeTreeMap& global_shapes,
                            Shape::ObstructionTreeMap& obstructions) override;

 private:
  odb::dbInst* inst_;
  Halo halos_ = {0, 0, 0, 0};
  bool grid_to_boundary_ = false;

  bool replaceable_ = false;

  odb::Rect applyHalo(const odb::Rect& rect,
                      bool rect_is_min,
                      bool apply_horizontal,
                      bool apply_vertical) const;
  static odb::Rect applyHalo(const odb::Rect& rect,
                             const Halo& halo,
                             bool rect_is_min,
                             bool apply_horizontal,
                             bool apply_vertical);
  bool hasHalo() const;
  void checkHalo() const;
  Halo suggestHalo(const std::vector<odb::Rect>& rows) const;
};

class DummyInstanceGrid : public Grid
{
 public:
  DummyInstanceGrid(VoltageDomain* domain, const std::string& name);

  std::string getLongName() const override;

  Type type() const override { return Grid::kDummy; }

  odb::PtrSet<odb::dbInst> getInstances() const override { return {}; }

  bool isReplaceable() const override { return true; }
  void checkSetup() const override {};
};

class BumpGrid : public InstanceGrid
{
 public:
  BumpGrid(VoltageDomain* domain, const std::string& name, odb::dbInst* inst);

  bool isValid() const override;

 private:
  bool isRouted() const;
};

class ExistingGrid : public Grid
{
 public:
  ExistingGrid(PdnGen* pdngen,
               odb::dbBlock* block,
               utl::Logger* logger,
               const std::string& name,
               const std::vector<odb::dbTechLayer*>& generate_obstructions);

  Type type() const override { return Grid::kExisting; }

  Shape::ShapeTreeMap getShapes() const override { return shapes_; };

  void addRing(std::unique_ptr<Rings> ring) override;
  void addStrap(std::unique_ptr<Straps> strap) override;

 private:
  Shape::ShapeTreeMap shapes_;

  std::unique_ptr<VoltageDomain> domain_;

  void populate();

  void addGridComponent(GridComponent* component) const;
};

}  // namespace pdn
