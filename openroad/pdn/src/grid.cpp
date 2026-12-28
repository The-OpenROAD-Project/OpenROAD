// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "grid.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "connect.h"
#include "domain.h"
#include "grid_component.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "odb/isotropy.h"
#include "polygon.h"
#include "power_cells.h"
#include "rings.h"
#include "shape.h"
#include "straps.h"
#include "techlayer.h"
#include "utl/Logger.h"
#include "via.h"

namespace pdn {

namespace bgi = boost::geometry::index;

namespace {

bool hasRoutingOrCutObs(odb::dbMaster* master)
{
  return std::ranges::any_of(master->getObstructions(), [](odb::dbBox* ob) {
    auto* lyr = ob->getTechLayer();
    return lyr != nullptr
           && (lyr->getType() == odb::dbTechLayerType::ROUTING
               || lyr->getType() == odb::dbTechLayerType::CUT);
  });
}

// Standard-cell libraries frequently declare boundary cells, tapcells, and
// fillers as plain CLASS CORE (without WELLTAP or ENDCAP subtypes) carrying
// only supply pins or no pins at all.  Combined with inst->isFixed(), this
// identifies pre-placed row cells whose internal routing/cut OBS should
// obstruct PDN outside their supply pins.
bool isPhysicalOnlyStdCell(odb::dbMaster* master)
{
  if (!hasRoutingOrCutObs(master)) {
    return false;
  }
  auto mterms = master->getMTerms();
  return std::ranges::all_of(
      mterms, [](odb::dbMTerm* m) { return m->getSigType().isSupply(); });
}

bool skipRowCell(odb::dbInst* inst)
{
  return !inst->isFixed() || !isPhysicalOnlyStdCell(inst->getMaster());
}

// Replaces each shape with its replacement and updates obstructions to match,
// so later repairs, which may see the grid's own shapes only through
// obstructions, see the new shapes and not the old ones. A replacement can
// merge with the shapes of its component that it overlaps, so the obstructions
// of all the component's shapes it overlaps are swapped.
void replaceShapes(std::map<ShapePtr, std::unique_ptr<Shape>>& replacements,
                   Shape::ObstructionTreeMap& obstructions)
{
  for (auto& [old_shape, new_shape] : replacements) {
    GridComponent* component = old_shape->getGridComponent();
    odb::dbTechLayer* layer = old_shape->getLayer();
    const odb::Rect area = new_shape->getRect();
    const auto overlapping_shapes = [component, layer, &area] {
      std::vector<ShapePtr> overlapping;
      const Shape::ShapeTreeMap& shapes = component->getShapes();
      const auto it = shapes.find(layer);
      if (it != shapes.end()) {
        it->second.query(bgi::intersects(area),
                         std::back_inserter(overlapping));
      }
      return overlapping;
    };

    Shape::ObstructionTree& layer_obstructions = obstructions[layer];
    for (const ShapePtr& shape : overlapping_shapes()) {
      layer_obstructions.remove(shape);
    }
    component->replaceShape(old_shape.get(), std::move(new_shape));
    for (const ShapePtr& shape : overlapping_shapes()) {
      layer_obstructions.insert(shape);
    }
  }
}

}  // namespace

Grid::Grid(VoltageDomain* domain,
           const std::string& name,
           bool starts_with_power,
           const std::vector<odb::dbTechLayer*>& generate_obstructions)
    : domain_(domain), name_(name), starts_with_power_(starts_with_power)
{
  obstruction_layers_ = generate_obstructions;
}

Grid::~Grid() = default;

// Where each drawn edge ends up once the cell is placed.
//
// dbTransform rotates as well as mirrors, so the right-angle orientations
// cycle the edge labels -- R90 puts the drawn left edge on the placed bottom --
// rather than merely swapping opposite pairs.  An EdgeSpec is a set of
// distances off the four edges with no direction of its own, so the whole
// transform applies to it; this matches dbInst::getTransformedHalo, which
// remaps a DEF halo the same way.
EdgeSpec EdgeSpec::transform(const odb::dbOrientType orient) const
{
  switch (orient) {
    // axis preserving: opposite edges swap
    case odb::dbOrientType::R0:  // N
      return {left, bottom, right, top};
    case odb::dbOrientType::MY:  // FN
      return {right, bottom, left, top};
    case odb::dbOrientType::MX:  // FS
      return {left, top, right, bottom};
    case odb::dbOrientType::R180:  // S
      return {right, top, left, bottom};
    // axis swapping: the edge labels turn with the cell
    case odb::dbOrientType::R90:  // W
      return {top, left, bottom, right};
    case odb::dbOrientType::MXR90:  // FW
      return {bottom, left, top, right};
    case odb::dbOrientType::MYR90:  // FE
      return {top, right, bottom, left};
    case odb::dbOrientType::R270:  // E
      return {bottom, right, top, left};
  }
  return *this;
}

EdgeSpec EdgeSpec::untransform(const odb::dbOrientType orient) const
{
  // Six of the eight remappings are a pair of edge swaps and so are their own
  // inverse; the two quarter turns invert into each other.
  switch (orient) {
    case odb::dbOrientType::R90:
      return transform(odb::dbOrientType::R270);
    case odb::dbOrientType::R270:
      return transform(odb::dbOrientType::R90);
    default:
      return transform(orient);
  }
}

// Sign flips of a placed orientation relative to the orientation the grid's
// straps are written against: R0 for the four that keep the axes, R90 for the
// four that swap them.
//
// A strap pattern cannot turn with the instance the way an EdgeSpec does,
// because a strap's direction comes from its layer and layers are fixed in the
// die frame.  A grid on a right-angle instance therefore has to be written in
// the rotated frame to begin with, and R90 is that frame.  Measured that way
// each group holds the same four axis-preserving transforms of its own
// reference -- identity, mirror x, mirror y, both -- so a grid written for N
// covers S, FN and FS, and one written for W covers E, FW and FE, without
// being rewritten per orientation.
Grid::AxisMirror Grid::getAxisMirror(const odb::dbOrientType orient)
{
  switch (orient) {
    // axis preserving, measured against R0
    case odb::dbOrientType::R0:  // N
      return {false, false};
    case odb::dbOrientType::MY:  // FN
      return {true, false};
    case odb::dbOrientType::MX:  // FS
      return {false, true};
    case odb::dbOrientType::R180:  // S
      return {true, true};
    // axis swapping, measured against R90
    case odb::dbOrientType::R90:  // W
      return {false, false};
    case odb::dbOrientType::MXR90:  // FW, R90 with the placed x mirrored
      return {true, false};
    case odb::dbOrientType::MYR90:  // FE, R90 with the placed y mirrored
      return {false, true};
    case odb::dbOrientType::R270:  // E, R90 turned 180, so both mirror
      return {true, true};
  }
  return {false, false};
}

bool Grid::mirrorsX() const
{
  return getAxisMirror(getOrientation()).x;
}

bool Grid::mirrorsY() const
{
  return getAxisMirror(getOrientation()).y;
}

odb::dbBlock* Grid::getBlock() const
{
  return domain_->getBlock();
}

utl::Logger* Grid::getLogger() const
{
  return domain_->getLogger();
}

std::vector<odb::dbNet*> Grid::getNets(bool starts_with_power) const
{
  return domain_->getNets(starts_with_power);
}

std::string Grid::typeToString(Type type)
{
  switch (type) {
    case kCore:
      return "Core";
    case kInstance:
      return "Instance";
    case kExisting:
      return "Existing";
    case kDummy:
      return "Dummy";
  }

  return "Unknown";
}

void Grid::addRing(std::unique_ptr<Rings> ring)
{
  if (ring != nullptr) {
    ring->setGrid(this);
    ring->checkLayerSpecifications();
    rings_.push_back(std::move(ring));
  }
}

void Grid::addStrap(std::unique_ptr<Straps> strap)
{
  if (strap != nullptr) {
    strap->setGrid(this);
    strap->checkLayerSpecifications();
    straps_.push_back(std::move(strap));
  }
}

void Grid::addConnect(std::unique_ptr<Connect> connect)
{
  if (connect != nullptr) {
    for (const auto& conn : connect_) {
      if (conn->getLowerLayer() == connect->getLowerLayer()
          && conn->getUpperLayer() == connect->getUpperLayer()) {
        getLogger()->error(
            utl::PDN,
            186,
            "Connect between layers {} and {} already exists in \"{}\".",
            connect->getLowerLayer()->getName(),
            connect->getUpperLayer()->getName(),
            getLongName());
      }
    }
    connect->setGrid(this);
    connect_.push_back(std::move(connect));
  }
}

void Grid::makeShapes(const Shape::ShapeTreeMap& global_shapes,
                      const Shape::ObstructionTreeMap& obstructions)
{
  auto* logger = getLogger();
  logger->info(utl::PDN, 1, "Inserting grid: {}", getLongName());

  // copy obstructions
  Shape::ObstructionTreeMap local_obstructions = obstructions;

  Shape::ShapeTreeMap local_shapes = global_shapes;
  // make shapes
  std::vector<GridComponent*> deferred;
  for (auto* component : getGridComponents()) {
    if (!component->make(local_shapes, local_obstructions)) {
      debugPrint(logger,
                 utl::PDN,
                 "Make",
                 2,
                 "Deferring shape creation for component in \"{}\".",
                 getName());
      deferred.push_back(component);
    }
  }
  // make deferred components
  for (auto* component : deferred) {
    component->make(local_shapes, local_obstructions);
  }

  // refine shapes
  bool modified = false;
  do {
    modified = false;
    for (auto* component : getGridComponents()) {
      // attempt to refine shapes
      const bool comp_modified
          = component->refineShapes(local_shapes, local_obstructions);

      modified |= comp_modified;
    }
  } while (modified);

  Shape::ShapeTreeMap all_shapes = global_shapes;
  // insert power switches
  if (switched_power_cell_ != nullptr) {
    switched_power_cell_->build();
    for (const auto& [layer, cell_shapes] : switched_power_cell_->getShapes()) {
      auto& layer_shapes = all_shapes[layer];
      layer_shapes.insert(cell_shapes.begin(), cell_shapes.end());
    }
  }

  // Remove any poorly formed shapes
  cleanupShapes();

  // make vias
  makeVias(all_shapes, obstructions, local_obstructions);

  // connect anything the vias could not reach
  connectUnreachedPins(all_shapes, local_obstructions);

  // find and repair disconnected channels
  RepairChannelStraps::repairGridChannels(
      this,
      all_shapes,
      local_obstructions,
      allow_repair_channels_,
      domain_->getPDNGen()->getDebugRenderer());

  if (logger->debugCheck(utl::PDN, "Pad", 1)) {
    PadDirectConnectionStraps::reportConnectionBalance(getGridComponents());
  }
}

void Grid::makeRoutingObstructions(odb::dbBlock* block) const
{
  if (obstruction_layers_.empty()) {
    return;
  }

  const auto shapes = getShapes();
  for (auto* layer : obstruction_layers_) {
    auto itr = shapes.find(layer);
    if (itr == shapes.end()) {
      continue;
    }

    TechLayer techlayer(layer);
    techlayer.populateGrid(block);
    const bool is_horizontal
        = layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL;
    const int min_width = techlayer.getMinWidth();
    const int min_spacing = techlayer.getSpacing(0);

    std::vector<ShapePtr> all_shapes;
    for (const auto& shape_value : itr->second) {
      all_shapes.push_back(shape_value);
    }

    // sort shapes so they get written to db in the same order.  Shapes
    // are non-overlapping so comparing one corner should be a total order.
    std::ranges::sort(all_shapes, [](const auto& l, const auto& r) {
      auto lc = l->getRect().ll();
      auto rc = r->getRect().ll();
      return lc < rc;
    });

    for (const auto& shape : all_shapes) {
      const auto& rect = shape->getRect();
      // bloat to block routing based on spacing
      const int width = is_horizontal ? rect.dy() : rect.dx();
      const int length = is_horizontal ? rect.dx() : rect.dy();

      const int width_spacing = techlayer.getSpacing(width, length);
      const int length_spacing = techlayer.getSpacing(length, width);

      int delta_x = is_horizontal ? length_spacing : width_spacing;
      int delta_y = is_horizontal ? width_spacing : length_spacing;

      if (is_horizontal) {
        delta_x -= min_spacing;
        delta_y += min_width;
      } else {
        delta_x += min_width;
        delta_y -= min_spacing;
      }

      const odb::Rect obs(rect.xMin() - delta_x,
                          rect.yMin() - delta_y,
                          rect.xMax() + delta_x,
                          rect.yMax() + delta_y);

      if (techlayer.hasGrid()) {
        std::vector<int> grid = techlayer.getGrid();
        std::erase_if(grid, [&obs, is_horizontal](int pos) {
          if (is_horizontal) {
            return obs.yMin() > pos || pos > obs.yMax();
          }
          return obs.xMin() > pos || pos > obs.xMax();
        });
        // add by tracks
        const int min_width = techlayer.getMinWidth();
        const int half0_min_width = min_width / 2;
        const int half1_min_width = min_width - half0_min_width;
        for (int track : grid) {
          const int low = track - half0_min_width;
          const int high = track + half1_min_width;
          odb::Rect new_obs = obs;
          if (is_horizontal) {
            new_obs.set_ylo(low);
            new_obs.set_yhi(high);
          } else {
            new_obs.set_xlo(low);
            new_obs.set_xhi(high);
          }
          odb::dbObstruction::create(block, layer, new_obs);
        }
      } else {
        // add blob
        odb::dbObstruction::create(block, layer, obs);
      }
    }
  }
}

bool Grid::repairVias(const Shape::ShapeTreeMap& global_shapes,
                      Shape::ObstructionTreeMap& obstructions)
{
  debugPrint(getLogger(),
             utl::PDN,
             "ViaRepair",
             1,
             "Start via repair: {}",
             getLongName());
  // find vias that do not overlap completely
  // attempt to extend straps to fit (if owned by grid)
  Shape::ShapeTreeMap search_shapes = getShapes();

  odb::Rect search_area = getDomainBoundary();
  for (const auto& [layer, shapes] : search_shapes) {
    for (const auto& shape : shapes) {
      search_area.merge(shape->getRect());
    }
  }

  // populate shapes and obstructions
  for (auto& [layer, layer_global_shape] : global_shapes) {
    auto& shapes = search_shapes[layer];
    for (auto it = layer_global_shape.qbegin(bgi::intersects(search_area));
         it != layer_global_shape.qend();
         it++) {
      shapes.insert(*it);
    }
  }

  auto obs_filter = [this](const ShapePtr& other) -> bool {
    if (other->shapeType() != Shape::kGridObs) {
      return true;
    }
    const GridObsShape* shape = static_cast<GridObsShape*>(other.get());
    return !shape->belongsTo(this);
  };

  // keyed by the shared pointer so an old shape stays alive until it is
  // replaced, even after a merge has removed it from its component
  std::map<ShapePtr, std::unique_ptr<Shape>> replace_shapes;
  for (const auto& via : vias_) {
    // ensure shapes belong to something
    const auto& lower_shape = via->getLowerShape();
    if (lower_shape->getGridComponent() == nullptr) {
      continue;
    }
    const auto& upper_shape = via->getUpperShape();
    if (upper_shape->getGridComponent() == nullptr) {
      continue;
    }
    // ensure atleast one shape belongs to this grid
    const bool lower_belongs_to_grid
        = lower_shape->getGridComponent()->getGrid() == this;
    const bool upper_belongs_to_grid
        = upper_shape->getGridComponent()->getGrid() == this;
    if (!lower_belongs_to_grid && !upper_belongs_to_grid) {
      continue;
    }

    if (lower_belongs_to_grid && lower_shape->isModifiable()) {
      Shape* extend_test = lower_shape.get();
      auto find_replace = replace_shapes.find(lower_shape);
      if (find_replace != replace_shapes.end()) {
        extend_test = find_replace->second.get();
      }
      auto new_lower
          = extend_test->extendTo(upper_shape->getRect(),
                                  search_shapes[extend_test->getLayer()],
                                  obstructions[extend_test->getLayer()],
                                  lower_shape.get(),
                                  obs_filter);
      if (new_lower != nullptr) {
        replace_shapes[lower_shape] = std::move(new_lower);
      }
    }
    if (upper_belongs_to_grid && upper_shape->isModifiable()) {
      Shape* extend_test = upper_shape.get();
      auto find_replace = replace_shapes.find(upper_shape);
      if (find_replace != replace_shapes.end()) {
        extend_test = find_replace->second.get();
      }
      auto new_upper
          = extend_test->extendTo(lower_shape->getRect(),
                                  search_shapes[extend_test->getLayer()],
                                  obstructions[extend_test->getLayer()],
                                  upper_shape.get(),
                                  obs_filter);
      if (new_upper != nullptr) {
        replace_shapes[upper_shape] = std::move(new_upper);
      }
    }
  }

  replaceShapes(replace_shapes, obstructions);

  debugPrint(getLogger(),
             utl::PDN,
             "ViaRepair",
             1,
             "End via repair: {}",
             getLongName());
  return !replace_shapes.empty();
}

Shape::ShapeTreeMap Grid::getShapes() const
{
  ShapeVectorMap shapes;

  for (auto* component : getGridComponents()) {
    for (const auto& [layer, component_shapes] : component->getShapes()) {
      shapes[layer].insert(shapes[layer].end(),
                           component_shapes.begin(),
                           component_shapes.end());
    }
  }

  return Shape::convertVectorToTree(shapes);
}

odb::Rect Grid::getDomainArea() const
{
  return domain_->getDomainArea();
}

odb::Rect Grid::getDomainBoundary() const
{
  return getDomainArea();
}

odb::Rect Grid::getGridArea() const
{
  if (getBlock() == nullptr) {
    return odb::Rect();
  }

  odb::Rect rect = getBlock()->getDieArea();
  return rect;
}

odb::Rect Grid::getGridBoundary() const
{
  return getGridArea();
}

odb::Rect Grid::getPadRingArea() const
{
  const odb::Rect boundary = getGridBoundary();
  const std::optional<odb::Rect> pads = getDomain()->getPadRingInnerArea();
  if (!pads) {
    return boundary;
  }
  return boundary.intersect(*pads);
}

Region Grid::getDomainRegion() const
{
  // Whatever the subclass calls its domain.  Only CoreGrid, which really does
  // sit on the core, follows the core outline; every other grid keeps to the
  // rectangle it already used.
  return Region(getDomainArea());
}

Region Grid::getGridRegion() const
{
  if (getBlock() == nullptr) {
    return Region();
  }

  return Region(getBlock()->getDieAreaPolygon());
}

Region Grid::getDomainBoundaryRegion() const
{
  return getDomainRegion();
}

Region Grid::getGridBoundaryRegion() const
{
  return getGridRegion();
}

int Grid::getRingReach(const odb::Rect& band, const odb::Point& normal) const
{
  // The furthest edge of any ring lying beside this band, on the side the
  // normal points to.  getRingArea() answers the same question for the grid as
  // a whole, which on a polygon core is the wrong answer for any leg narrower
  // than the widest: it would send a shape in the tall leg of an L out to
  // where the ring around the wide leg is, crossing the core-to-die margin to
  // get there.
  const bool horizontal_reach = normal.x() != 0;
  const bool towards_high = horizontal_reach ? normal.x() > 0 : normal.y() > 0;

  const int origin = horizontal_reach
                         ? (towards_high ? band.xMax() : band.xMin())
                         : (towards_high ? band.yMax() : band.yMin());
  int reach = origin;

  for (const auto& ring : rings_) {
    int hor_size;
    int ver_size;
    ring->getTotalWidth(hor_size, ver_size);
    const EdgeSpec& offset = ring->getOffset();

    // How far out of the domain this ring reaches on this side.  Nothing
    // extended to the ring needs to go further, and nothing may: past it lies
    // whatever else the design put there, and on a polygon domain that
    // includes the ring belonging to a different edge of the same core.  The
    // side facing across a notch is beside the band just as its own side is,
    // so distance is the only thing that tells them apart.
    const int limit
        = horizontal_reach
              ? (towards_high ? offset.right : offset.left) + ver_size
              : (towards_high ? offset.top : offset.bottom) + hor_size;

    for (const auto& [layer, shapes] : ring->getShapes()) {
      for (const auto& shape : shapes) {
        const odb::Rect& ring_shape = shape->getRect();

        // Which shapes bound which axis is decided the same way
        // getRingArea() decides it: a side only bounds the axis it is thin
        // along, and a square corner piece bounds both.
        const bool square = ring_shape.dx() == ring_shape.dy();
        const bool bounds
            = square
              || (horizontal_reach ? ring_shape.dx() < ring_shape.dy()
                                   : ring_shape.dx() > ring_shape.dy());
        if (!bounds) {
          continue;
        }

        // only a side actually alongside the band can be reached
        if (horizontal_reach) {
          if (ring_shape.yMax() <= band.yMin()
              || ring_shape.yMin() >= band.yMax()) {
            continue;
          }
        } else {
          if (ring_shape.xMax() <= band.xMin()
              || ring_shape.xMin() >= band.xMax()) {
            continue;
          }
        }

        const int far
            = horizontal_reach
                  ? (towards_high ? ring_shape.xMax() : ring_shape.xMin())
                  : (towards_high ? ring_shape.yMax() : ring_shape.yMin());
        const int distance = towards_high ? far - origin : origin - far;
        if (distance <= 0 || distance > limit) {
          continue;
        }

        reach = towards_high ? std::max(reach, far) : std::min(reach, far);
      }
    }
  }

  return reach;
}

odb::Rect Grid::getRingArea() const
{
  if (getBlock() == nullptr) {
    return odb::Rect();
  }

  // get the outline of the rings
  odb::Rect rect = getDomainBoundary();
  for (const auto& ring : rings_) {
    for (const auto& [layer, shapes] : ring->getShapes()) {
      for (const auto& shape : shapes) {
        const odb::Rect& ring_shape = shape->getRect();
        if (ring_shape.dx() == ring_shape.dy()) {
          rect.merge(ring_shape);
        } else if (ring_shape.dx() > ring_shape.dy()) {
          if (ring_shape.yMin() < rect.yMin()) {
            rect.set_ylo(ring_shape.yMin());
          }
          if (ring_shape.yMax() > rect.yMax()) {
            rect.set_yhi(ring_shape.yMax());
          }
        } else {
          if (ring_shape.xMin() < rect.xMin()) {
            rect.set_xlo(ring_shape.xMin());
          }
          if (ring_shape.xMax() > rect.xMax()) {
            rect.set_xhi(ring_shape.xMax());
          }
        }
      }
    }
  }

  return rect;
}

void Grid::report() const
{
  auto* logger = getLogger();
  logger->report("Grid name: {}", getLongName());
  logger->report("Type: {}", typeToString(type()));
  reportHeader();

  if (!rings_.empty()) {
    logger->report("Rings:");
    for (const auto& ring : rings_) {
      ring->report();
    }
  }
  if (!straps_.empty()) {
    logger->report("Straps:");
    for (const auto& strap : straps_) {
      strap->report();
    }
  }
  if (!connect_.empty()) {
    std::vector<Connect*> connect;
    connect.reserve(connect_.size());
    for (const auto& conn : connect_) {
      connect.push_back(conn.get());
    }
    std::ranges::sort(connect, [](const Connect* l, const Connect* r) {
      int l_lower = l->getLowerLayer()->getRoutingLevel();
      int l_upper = l->getUpperLayer()->getRoutingLevel();
      int r_lower = r->getLowerLayer()->getRoutingLevel();
      int r_upper = r->getUpperLayer()->getRoutingLevel();
      return std::tie(l_lower, l_upper) < std::tie(r_lower, r_upper);
    });
    logger->report("Connect:");
    for (Connect* conn : connect) {
      conn->report();
    }
  }
  if (!pin_layers_.empty()) {
    std::string layers;
    for (auto* layer : pin_layers_) {
      if (!layers.empty()) {
        layers += " ";
      }
      layers += layer->getName();
    }
    logger->report("Pin layers: {}", layers);
  }
  if (!obstruction_layers_.empty()) {
    std::string layers;
    for (auto* layer : pin_layers_) {
      if (!layers.empty()) {
        layers += " ";
      }
      layers += layer->getName();
    }
    logger->report("Routing obstruction layers: {}", layers);
  }
  if (switched_power_cell_ != nullptr) {
    switched_power_cell_->report();
  }
}

void Grid::getIntersections(std::vector<ViaPtr>& shape_intersections,
                            const Shape::ShapeTreeMap& search_shapes) const
{
  debugPrint(getLogger(),
             utl::PDN,
             "Via",
             1,
             "Getting via intersections in \"{}\" - start",
             name_);

  Shape::ShapeTreeMap shapes = search_shapes;
  // Populate with additional shapes from grid components
  for (auto* comp : getGridComponents()) {
    comp->getConnectableShapes(shapes);
  }

  // loop over connect statements
  for (const auto& connect : connect_) {
    odb::dbTechLayer* lower_layer = connect->getLowerLayer();
    odb::dbTechLayer* upper_layer = connect->getUpperLayer();

    // check if both layers have shapes
    if (!shapes.contains(lower_layer)) {
      continue;
    }
    if (!shapes.contains(upper_layer)) {
      continue;
    }

    const auto& lower_shapes = shapes.at(lower_layer);
    const auto& upper_shapes = shapes.at(upper_layer);

    debugPrint(getLogger(),
               utl::PDN,
               "Via",
               2,
               "Getting via intersections in \"{}\" - layers {} ({} shapes) - "
               "{} ({} shapes)",
               name_,
               lower_layer->getName(),
               lower_shapes.size(),
               upper_layer->getName(),
               upper_shapes.size());

    // loop over lower layer shapes
    for (const auto& lower_shape : lower_shapes) {
      auto* lower_net = lower_shape->getNet();
      // check for intersections in higher layer shapes
      for (auto it = upper_shapes.qbegin(
               bgi::intersects(lower_shape->getRect())
               && bgi::satisfies([lower_net](const auto& other) {
                    // not the same net, so ignore
                    return lower_net == other->getNet();
                  }));
           it != upper_shapes.qend();
           it++) {
        const auto& upper_shape = *it;
        if (!lower_shape->getRect().overlaps(upper_shape->getRect())) {
          // no overlap, so ignore
          continue;
        }

        const odb::Rect via_rect
            = lower_shape->getRect().intersect(upper_shape->getRect());
        auto* via = new Via(connect.get(),
                            lower_shape->getNet(),
                            via_rect,
                            lower_shape,
                            upper_shape);
        shape_intersections.push_back(ViaPtr(via));
      }
    }
  }
  debugPrint(getLogger(),
             utl::PDN,
             "Via",
             1,
             "Getting via intersections in \"{}\" - end",
             name_);
}

void Grid::resetShapes()
{
  vias_.clear();
  std::set<GridComponent*> remove;
  for (auto* component : getGridComponents()) {
    component->clearShapes();

    if (component->isAutoInserted()) {
      remove.insert(component);
    }
  }

  for (auto* component : remove) {
    removeGridComponent(component);
  }

  for (const auto& connect : connect_) {
    connect->clearShapes();
  }
}

void Grid::ripup()
{
  if (switched_power_cell_ != nullptr) {
    switched_power_cell_->ripup();
  }
}

void Grid::checkSetup() const
{
  // check if follow pins have connect statements
  odb::PtrSet<odb::dbTechLayer> follow_pin_layers;
  for (const auto& strap : straps_) {
    if (strap->type() == Straps::kFollowpin) {
      follow_pin_layers.insert(strap->getLayer());
    }
  }
  if (follow_pin_layers.empty()) {
    return;
  }
  std::set<Connect*> follow_pin_connect;
  for (auto* lower : follow_pin_layers) {
    for (const auto& connect : connect_) {
      if (connect->getLowerLayer() != lower) {
        continue;
      }
      for (auto* upper : follow_pin_layers) {
        if (connect->getUpperLayer() == upper) {
          follow_pin_connect.insert(connect.get());
          break;
        }
      }
    }
  }

  if (follow_pin_layers.size() > 1 && follow_pin_connect.empty()) {
    // found no connect statements between followpins
    getLogger()->error(utl::PDN,
                       192,
                       "There are multiple ({}) followpin definitions in {}, "
                       "but no connect statements between them.",
                       follow_pin_layers.size(),
                       getName());
  }
  if (follow_pin_layers.size() - 1 != follow_pin_connect.size()) {
    getLogger()->error(utl::PDN,
                       193,
                       "There are only ({}) followpin connect statements when "
                       "{} is/are required.",
                       follow_pin_connect.size(),
                       follow_pin_layers.size() - 1);
  }

  for (auto* connect0 : follow_pin_connect) {
    for (auto* connect1 : follow_pin_connect) {
      if (connect0 == connect1) {
        continue;
      }

      // ensure order of connects is consistent
      const int c0_lower = connect0->getLowerLayer()->getRoutingLevel();
      const int c0_upper = connect0->getUpperLayer()->getRoutingLevel();
      const int c1_lower = connect1->getLowerLayer()->getRoutingLevel();
      const int c1_upper = connect1->getUpperLayer()->getRoutingLevel();
      if (std::tie(c0_lower, c0_upper) > std::tie(c1_lower, c1_upper)) {
        std::swap(connect0, connect1);
      }

      if (connect0->overlaps(connect1) || connect1->overlaps(connect0)) {
        getLogger()->error(utl::PDN,
                           194,
                           "Connect statements for followpins overlap between "
                           "layers: {} -> {} and {} -> {}",
                           connect0->getLowerLayer()->getName(),
                           connect0->getUpperLayer()->getName(),
                           connect1->getLowerLayer()->getName(),
                           connect1->getUpperLayer()->getName());
      }
    }
  }

  // Check connectivity
  odb::PtrSet<odb::dbTechLayer> check_layers;
  for (const auto& ring : rings_) {
    for (auto* layer : ring->getLayers()) {
      check_layers.insert(layer);
    }
  }
  for (const auto& strap : straps_) {
    check_layers.insert(strap->getLayer());
  }

  // Check that pin layers actually exists in stack
  for (auto* layer : pin_layers_) {
    if (check_layers.find(layer) == check_layers.end()) {
      getLogger()->error(utl::PDN,
                         111,
                         "Pin layer {} is not a valid shape in {}",
                         layer->getName(),
                         name_);
    }
  }

  // add instance layers
  const auto nets_vec = getNets();
  const odb::PtrSet<odb::dbNet> nets(nets_vec.begin(), nets_vec.end());

  for (auto* inst : getInstances()) {
    if (!inst->isFixed()) {
      continue;
    }
    for (auto* iterm : inst->getITerms()) {
      if (nets.find(iterm->getNet()) != nets.end()) {
        for (const auto& [layer, shape] : iterm->getGeometries()) {
          check_layers.insert(layer);
        }
      }
    }
  }
  if (domain_->hasSwitchedPower()) {
    for (const auto& powercell :
         domain_->getPDNGen()->getSwitchedPowerCells()) {
      for (auto* mterm : powercell->getMaster()->getMTerms()) {
        for (auto* mpin : mterm->getMPins()) {
          for (auto* box : mpin->getGeometry()) {
            auto* layer = box->getTechLayer();
            if (layer) {
              check_layers.insert(layer);
            }
          }
        }
      }
    }
  }

  // add bterms and exisiting routing
  for (auto* net : nets) {
    for (auto* swire : net->getSWires()) {
      for (auto* box : swire->getWires()) {
        auto* layer = box->getTechLayer();
        if (layer) {
          check_layers.insert(layer);
        }
      }
    }
    for (auto* bterm : net->getBTerms()) {
      for (auto* bpin : bterm->getBPins()) {
        if (!bpin->getPlacementStatus().isFixed()) {
          continue;
        }
        for (auto* box : bpin->getBoxes()) {
          auto* layer = box->getTechLayer();
          if (layer) {
            check_layers.insert(layer);
          }
        }
      }
    }
  }

  // Check that connect statement actually point to something
  for (const auto& connect : connect_) {
    if (check_layers.find(connect->getLowerLayer()) == check_layers.end()) {
      getLogger()->error(utl::PDN,
                         112,
                         "Cannot find shapes to connect to on {}",
                         connect->getLowerLayer()->getName());
    }
    if (check_layers.find(connect->getUpperLayer()) == check_layers.end()) {
      getLogger()->error(utl::PDN,
                         113,
                         "Cannot find shapes to connect to on {}",
                         connect->getUpperLayer()->getName());
    }
  }
}

void Grid::getObstructions(Shape::ObstructionTreeMap& obstructions) const
{
  for (const auto& [layer, shapes] : getShapes()) {
    auto& obs = obstructions[layer];
    obs.insert(shapes.begin(), shapes.end());
  }
}

void Grid::makeVias(const Shape::ShapeTreeMap& global_shapes,
                    const Shape::ObstructionTreeMap& obstructions,
                    Shape::ObstructionTreeMap& local_obstructions)
{
  makeVias(global_shapes, obstructions);

  // repair vias that are only partially overlapping straps
  if (repairVias(global_shapes, local_obstructions)) {
    // rebuild vias since shapes changed
    makeVias(global_shapes, obstructions);
  }
}

void Grid::makeVias(const Shape::ShapeTreeMap& global_shapes,
                    const Shape::ObstructionTreeMap& obstructions)
{
  debugPrint(
      getLogger(), utl::PDN, "Make", 1, "Making vias in \"{}\" - start", name_);
  Shape::ShapeTreeMap search_shapes = getShapes();

  odb::Rect search_area = getDomainBoundary();
  for (const auto& [layer, shapes] : search_shapes) {
    for (const auto& shape : shapes) {
      search_area.merge(shape->getRect());
    }
  }

  // populate shapes and obstructions
  for (auto& [layer, layer_global_shape] : global_shapes) {
    auto& shapes = search_shapes[layer];
    for (auto it = layer_global_shape.qbegin(bgi::intersects(search_area));
         it != layer_global_shape.qend();
         it++) {
      shapes.insert(*it);
    }
  }

  Shape::ObstructionTreeMap search_obstructions = obstructions;
  for (const auto& [layer, shapes] : search_shapes) {
    auto& obs = search_obstructions[layer];
    for (auto& search_shape : shapes) {
      obs.insert(search_shape);
    }
  }

  // get possible vias
  std::vector<ViaPtr> vias;
  getIntersections(vias, search_shapes);

  auto remove_set_of_vias = [&vias](std::set<ViaPtr>& remove_vias) {
    std::erase_if(vias,
                  [&](const ViaPtr& via) { return remove_vias.contains(via); });
    remove_vias.clear();
  };

  std::set<ViaPtr> remove_vias;
  // remove vias with obstructions in their stack
  for (const auto& via : vias) {
    for (auto* layer : via->getConnect()->getIntermediteLayers()) {
      const auto& search_obs = search_obstructions[layer];
      if (search_obs.qbegin(
              bgi::intersects(via->getArea())
              && bgi::satisfies(
                  [this, layer, via](const ShapePtr& other) -> bool {
                    if (other->shapeType() == Shape::kPadObs
                        && other->getNet() != nullptr
                        && other->getNet() == via->getNet()) {
                      // the pad metal this via is landing on
                      return false;
                    }
                    if (other->shapeType() != Shape::kGridObs) {
                      return true;
                    }
                    // only consider obstructions on routing layers as blocking
                    // for grid obstructions
                    if (layer->getType() != odb::dbTechLayerType::ROUTING) {
                      return false;
                    }
                    const GridObsShape* shape
                        = static_cast<GridObsShape*>(other.get());
                    return !shape->belongsTo(this);
                  }))
          != search_obs.qend()) {
        remove_vias.insert(via);
        via->markFailed(FailedViaReason::kObstructed);
        break;
      }
    }
  }
  debugPrint(getLogger(),
             utl::PDN,
             "Via",
             2,
             "Removing {} vias due to obstructions.",
             remove_vias.size());
  remove_set_of_vias(remove_vias);

  // Remove overlapping vias and keep largest. Build the tree in one go:
  // the packing constructor is far cheaper than inserting millions of
  // vias one at a time, and nothing queries the tree while it is built.
  Via::ViaTree overlapping_via_tree(vias.begin(), vias.end());
  for (const auto& via : vias) {
    if (via->isFailed()) {
      continue;
    }
    if (overlapping_via_tree.qbegin(
            bgi::intersects(via->getArea())
            && bgi::satisfies([&via](const ViaPtr& other) -> bool {
                 if (via == other) {
                   // ignore the same via
                   return false;
                 }

                 if (other->isFailed()) {
                   return false;
                 }

                 if (via->getLowerLayer() != other->getLowerLayer()) {
                   return false;
                 }

                 if (via->getUpperLayer() != other->getUpperLayer()) {
                   return false;
                 }

                 // Remove the smaller of the two vias
                 return via->getArea().area() <= other->getArea().area();
               }))
        != overlapping_via_tree.qend()) {
      remove_vias.insert(via);
      via->markFailed(FailedViaReason::kOverlapping);
    }
  }
  debugPrint(getLogger(),
             utl::PDN,
             "Via",
             2,
             "Removing {} vias due to overlaps.",
             remove_vias.size());
  remove_set_of_vias(remove_vias);

  // Drop the vias this grid made last time from the shapes they attach to.
  // They are about to be replaced, and a shape that kept them would hold
  // every earlier generation's vias: findRepairChannels would count stale
  // connections, and the lists (and the vias they keep alive) grew with
  // every repair pass -- on a large die, to tens of gigabytes.
  {
    std::set<Via*> old_vias;
    std::set<Shape*> touched;
    for (const auto& via : vias_) {
      old_vias.insert(via.get());
      for (const auto& shape : {via->getLowerShape(), via->getUpperShape()}) {
        if (shape != nullptr) {
          touched.insert(shape.get());
        }
      }
    }
    for (Shape* shape : touched) {
      shape->removeVias(old_vias);
    }
  }

  // build via tree
  vias_ = Via::ViaTree(vias.begin(), vias.end());
  for (auto& via : vias) {
    via->getLowerShape()->addVia(via);
    via->getUpperShape()->addVia(via);
  }
  debugPrint(
      getLogger(), utl::PDN, "Make", 1, "Making vias in \"{}\" - end", name_);
}

void Grid::getVias(std::vector<ViaPtr>& vias) const
{
  for (const auto& via : vias_) {
    vias.push_back(via);
  }
}

void Grid::removeVia(const ViaPtr& via)
{
  auto find
      = std::ranges::find_if(vias_,

                             [via](const auto& other) { return via == other; });
  if (find != vias_.end()) {
    vias_.remove(*find);
  }
}

void Grid::removeInvalidVias()
{
  std::vector<ViaPtr> remove_vias;
  for (const auto& via : vias_) {
    if (!via->isValid()) {
      remove_vias.push_back(via);
    }
  }
  for (const auto& remove_via : remove_vias) {
    vias_.remove(remove_via);
  }
}

std::vector<GridComponent*> Grid::getGridComponents() const
{
  std::vector<GridComponent*> components;
  components.reserve(rings_.size() + straps_.size());
  for (const auto& ring : rings_) {
    components.push_back(ring.get());
  }

  for (const auto& strap : straps_) {
    components.push_back(strap.get());
  }

  return components;
}

void Grid::removeGridComponent(GridComponent* component)
{
  for (auto itr = rings_.begin(); itr != rings_.end();) {
    if (itr->get() == component) {
      itr = rings_.erase(itr);
    } else {
      itr++;
    }
  }

  for (auto itr = straps_.begin(); itr != straps_.end();) {
    if (itr->get() == component) {
      itr = straps_.erase(itr);
    } else {
      itr++;
    }
  }
}

std::map<Shape*, std::vector<odb::dbBox*>> Grid::writeToDb(
    const odb::PtrMap<odb::dbNet, odb::dbSWire*>& net_map,
    const odb::PtrMap<odb::dbNet, odb::dbBTerm*>& bterm_map,
    const Shape::ObstructionTreeMap& obstructions) const
{
  // write vias first do shapes can be adjusted if needed
  std::vector<ViaPtr> vias;
  getVias(vias);
  // sort the vias so they are written to db in the same order
  std::ranges::sort(vias, [](const auto& l, const auto& r) {
    auto* l_low_layer = l->getLowerLayer();
    int l_low_level = l_low_layer->getNumber();
    auto* l_high_layer = l->getUpperLayer();
    int l_high_level = l_high_layer->getNumber();
    const odb::Rect l_area = l->getArea();

    auto* r_low_layer = r->getLowerLayer();
    int r_low_level = r_low_layer->getNumber();
    auto* r_high_layer = r->getUpperLayer();
    int r_high_level = r_high_layer->getNumber();
    const odb::Rect r_area = r->getArea();

    return std::tie(l_low_level, l_high_level, l_area)
           < std::tie(r_low_level, r_high_level, r_area);
  });
  for (const auto& via : vias) {
    auto net = net_map.find(via->getNet());
    if (net == net_map.end()) {
      continue;
    }
    via->writeToDb(net->second, getBlock(), obstructions);
  }
  for (const auto& connect : connect_) {
    connect->printViaReport();
  }

  std::map<Shape*, std::vector<odb::dbBox*>> shape_map;

  odb::PtrSet<odb::dbTechLayer> pin_layers(pin_layers_.begin(),
                                           pin_layers_.end());
  for (auto* component : getGridComponents()) {
    const auto db_shapes = component->writeToDb(net_map, bterm_map, pin_layers);
    shape_map.insert(db_shapes.begin(), db_shapes.end());
  }

  return shape_map;
}

void Grid::getGridLevelObstructions(ShapeVectorMap& obstructions) const
{
  debugPrint(getLogger(),
             utl::PDN,
             "Obs",
             1,
             "Collecting grid obstructions from: {}",
             getLongName());

  odb::PtrSet<odb::dbTechLayer> layers;

  for (const auto& strap : straps_) {
    layers.insert(strap->getLayer());
  }

  for (const auto& connect : connect_) {
    for (auto* layer : connect->getIntermediteRoutingLayers()) {
      layers.insert(layer);
    }
  }

  // The area this grid claims on the layers it uses, so that other grids keep
  // off it -- and so that a via of theirs whose stack passes through one of
  // those layers is rejected.  This has to be the outline: as the bounding box
  // it also rejects the vias another grid is entitled to build in the notch of
  // a polygon domain, where this grid is not.
  for (const odb::Rect& area : getDomainRegion().getRects()) {
    for (auto* layer : layers) {
      auto obs = std::make_shared<GridObsShape>(layer, area, this);
      debugPrint(getLogger(),
                 utl::PDN,
                 "Obs",
                 2,
                 "Adding obstruction on layer {} covering {}",
                 layer->getName(),
                 Shape::getRectText(area, getBlock()->getDbUnitsPerMicron()));
      obstructions[layer].push_back(obs);
    }
  }

  for (const auto& ring : rings_) {
    int hor_size, ver_size;
    ring->getTotalWidth(hor_size, ver_size);
    const EdgeSpec& offset = ring->getOffset();

    // A ring reaches out of the domain by its offset plus its width on each
    // side, so the area it claims is the outline grown by those amounts.  As
    // the bounding box grown by them it would also claim the notch of a
    // polygon domain -- where this grid has no ring, and where another grid is
    // entitled to its vias.
    const Region ring_region = getDomainRegion().bloat({
        .left = ver_size + offset.left,
        .bottom = hor_size + offset.bottom,
        .right = ver_size + offset.right,
        .top = hor_size + offset.top,
    });
    for (const odb::Rect& ring_rect : ring_region.getRects()) {
      for (auto* layer : ring->getLayers()) {
        auto obs = std::make_shared<GridObsShape>(layer, ring_rect, this);
        obs->generateObstruction();
        debugPrint(
            getLogger(),
            utl::PDN,
            "Obs",
            2,
            "Adding obstruction on layer {} covering {}",
            layer->getName(),
            Shape::getRectText(ring_rect, getBlock()->getDbUnitsPerMicron()));
        obstructions[layer].push_back(obs);
      }
    }
  }
}

void Grid::makeInitialObstructions(odb::dbBlock* block,
                                   ShapeVectorMap& obs,
                                   const odb::PtrSet<odb::dbInst>& skip_insts,
                                   const odb::PtrSet<odb::dbNet>& skip_nets,
                                   utl::Logger* logger)
{
  debugPrint(logger, utl::PDN, "Make", 2, "Get initial obstructions - begin");
  // routing obs
  for (auto* ob : block->getObstructions()) {
    if (ob->isSlotObstruction() || ob->isFillObstruction()) {
      continue;
    }

    auto* box = ob->getBBox();
    odb::Rect obs_rect = box->getBox();
    if (ob->hasMinSpacing()) {
      obs_rect.bloat(ob->getMinSpacing(), obs_rect);
    }

    // A system-reserved obstruction is odb's marker for the part of the
    // bounding box a polygon die does not cover, so it is an absence of die
    // rather than metal to keep clear of.
    const bool die_absence = ob->isSystemReserved();

    if (box->getTechLayer() == nullptr) {
      for (auto* layer : block->getDb()->getTech()->getLayers()) {
        auto shape = std::make_shared<Shape>(layer, obs_rect, Shape::kBlockObs);
        if (die_absence) {
          shape->setIsDieAbsence();
        }
        obs[layer].push_back(std::move(shape));
      }
    } else {
      auto shape = std::make_shared<Shape>(
          box->getTechLayer(), obs_rect, Shape::kBlockObs);
      if (die_absence) {
        shape->setIsDieAbsence();
      }
      obs[box->getTechLayer()].push_back(std::move(shape));
    }
  }

  // placed instances obs
  for (auto* inst : block->getInsts()) {
    auto* master = inst->getMaster();

    if (master->isCore() && skipRowCell(inst)) {
      continue;
    }
    bool is_padframe = master->isPad();
    if (master->isEndCap()) {
      switch (master->getType()) {
        case odb::dbMasterType::ENDCAP_TOPLEFT:
        case odb::dbMasterType::ENDCAP_TOPRIGHT:
        case odb::dbMasterType::ENDCAP_BOTTOMLEFT:
        case odb::dbMasterType::ENDCAP_BOTTOMRIGHT:
          // Master is a pad corner
          is_padframe = true;
          break;
        default:
          // Master is a std cell endcap
          if (skipRowCell(inst)) {
            continue;
          }
      }
    }

    // A padring is routinely handed over PLACED rather than FIXED, and
    // CoreGrid::setupDirectConnect will happily connect to it, so a padframe
    // cell must obstruct as soon as it has a location.
    const bool is_positioned
        = is_padframe ? inst->getPlacementStatus().isPlaced() : inst->isFixed();
    if (!is_positioned) {
      continue;
    }

    if (skip_insts.find(inst) != skip_insts.end()) {
      continue;
    }

    debugPrint(logger,
               utl::PDN,
               "Make",
               3,
               "Get instance {} obstructions",
               inst->getName());

    // A pad (and a FIXED supply-only cell's OBS) is a cell the grid is expected
    // to reach into, so its obstructions are described honestly - real metal in
    // the rect and the spacing in the obstruction box - and the metal that sits
    // under one of the pad's own pins is attributed to that pin's net.
    const bool is_row_cell
        = !is_padframe && (master->isCore() || master->isEndCap());
    const ShapeVectorMap inst_obs
        = (is_padframe || is_row_cell)
              ? InstanceGrid::getDetailedInstanceObstructions(inst, is_padframe)
              : InstanceGrid::getInstanceObstructions(inst);
    for (const auto& [layer, shapes] : inst_obs) {
      obs[layer].insert(obs[layer].end(), shapes.begin(), shapes.end());
    }
  }

  // fixed pins obs
  for (auto* bterm : block->getBTerms()) {
    if (skip_nets.find(bterm->getNet()) != skip_nets.end()) {
      // these shapes will be collected as existing to the grid.
      continue;
    }

    for (auto* bpin : bterm->getBPins()) {
      if (!bpin->getPlacementStatus().isFixed()) {
        continue;
      }

      for (auto* geom : bpin->getBoxes()) {
        auto* layer = geom->getTechLayer();
        auto shape
            = std::make_shared<Shape>(layer, geom->getBox(), Shape::kBlockObs);
        shape->generateObstruction();
        shape->setRect(shape->getRect());
        obs[layer].push_back(std::move(shape));
      }
    }
  }

  debugPrint(logger, utl::PDN, "Make", 2, "Get initial obstructions - end");
}

void Grid::makeInitialShapes(odb::dbBlock* block,
                             ShapeVectorMap& shapes,
                             utl::Logger* logger)
{
  debugPrint(logger, utl::PDN, "Make", 2, "Get initial shapes - start");
  for (auto* net : block->getNets()) {
    Shape::populateMapFromDb(net, shapes);
  }
  debugPrint(logger, utl::PDN, "Make", 2, "Get initial shapes - end");
}

odb::PtrSet<odb::dbTechLayer> Grid::connectableLayers(
    odb::dbTechLayer* layer) const
{
  odb::PtrSet<odb::dbTechLayer> layers;

  for (const auto& connect : connect_) {
    if (connect->getLowerLayer() == layer) {
      layers.insert(connect->getUpperLayer());
    } else if (connect->getUpperLayer() == layer) {
      layers.insert(connect->getLowerLayer());
    }
  }
  return layers;
}

void Grid::setSwitchedPower(GridSwitchedPower* cell)
{
  switched_power_cell_ = std::unique_ptr<GridSwitchedPower>(cell);
  cell->setGrid(this);
}

odb::PtrSet<odb::dbInst> Grid::getInstances() const
{
  odb::PtrSet<odb::dbInst> insts;

  for (auto* comp : getGridComponents()) {
    if (comp->type() == GridComponent::kPadConnect) {
      auto* pad_connect = dynamic_cast<PadDirectConnectionStraps*>(comp);
      if (pad_connect != nullptr) {
        insts.insert(pad_connect->getITerm()->getInst());
      }
    }
  }

  return insts;
}

void Grid::removeStrap(Straps* strap)
{
  straps_.erase(std::ranges::find_if(
      straps_, [strap](const std::unique_ptr<Straps>& other) {
        return strap == other.get();
      }));
}

bool Grid::hasShapes() const
{
  for (const auto& [layer, shapes] : getShapes()) {
    if (!shapes.empty()) {
      return true;
    }
  }
  return false;
}

bool Grid::hasVias() const
{
  return !vias_.empty();
}

///////////////

CoreGrid::CoreGrid(VoltageDomain* domain,
                   const std::string& name,
                   bool start_with_power,
                   const std::vector<odb::dbTechLayer*>& generate_obstructions)
    : Grid(domain, name, start_with_power, generate_obstructions)
{
}

int CoreGrid::getFollowPinOverhang() const
{
  int overhang = 0;
  for (const auto& strap : getStraps()) {
    if (strap->type() == GridComponent::kFollowpin) {
      const auto* fp = static_cast<const FollowPins*>(strap.get());
      overhang = std::max(overhang, fp->getMaxBoundaryOverhang());
    }
  }
  return overhang;
}

Region CoreGrid::getDomainRegion() const
{
  return getDomain()->getDomainRegion();
}

odb::Rect CoreGrid::getDomainBoundary() const
{
  // account for the width/overhang of the follow pins for straps
  const odb::Rect core = Grid::getDomainBoundary();

  return core.bloat(getFollowPinOverhang(), odb::Orientation2D::Vertical);
}

Region CoreGrid::getDomainBoundaryRegion() const
{
  const int allowance = getFollowPinOverhang();
  return Grid::getDomainBoundaryRegion().bloat({0, allowance, 0, allowance});
}

void CoreGrid::setupDirectConnect(
    const std::vector<odb::dbTechLayer*>& connect_pad_layers)
{
  auto net_map = std::make_shared<odb::PtrMap<odb::dbNet, int>>();
  std::vector<PadDirectConnectionStraps*> straps;
  // look for pads that need to be connected
  for (auto* net : getNets()) {
    (*net_map)[net] = 0;
    std::vector<odb::dbITerm*> iterms;
    for (auto* iterm : net->getITerms()) {
      auto* inst = iterm->getInst();
      if (!inst->getPlacementStatus().isPlaced()) {
        continue;
      }

      if (!inst->getMaster()->isPad()) {
        continue;
      }

      iterms.push_back(iterm);
    }

    for (auto* iterm : iterms) {
      auto pad_connect = std::make_unique<PadDirectConnectionStraps>(
          this, iterm, connect_pad_layers, net_map);
      if (pad_connect->canConnect()) {
        straps.push_back(pad_connect.get());
        addStrap(std::move(pad_connect));
      } else {
        debugPrint(getLogger(),
                   utl::PDN,
                   "Pad",
                   2,
                   "Rejecting pad cell pin {} due to lack of connectivity",
                   iterm->getName())
      }
    }
  }

  PadDirectConnectionStraps::unifyConnectionTypes(straps);
  // check if unified connections are still connectable and remove if not
  for (auto* strap : straps) {
    if (!strap->canConnect()) {
      removeStrap(strap);
    }
  }
}

void CoreGrid::getGridLevelObstructions(ShapeVectorMap& obstructions) const
{
  if (getDomain()->hasRegion()) {
    // core grids only have grid level obstructions if they have a region
    Grid::getGridLevelObstructions(obstructions);
  }
}

void CoreGrid::cleanupShapes()
{
  // Remove shapes that are wholly contained inside a macro.
  //
  // Containment is measured against the outline of the macro rather than its
  // bounding box.  A shape in the notch of an L-shaped macro is in ordinary
  // core area, over rows and connected to them, and deleting it would take the
  // followpins of the notch with it.  The bounding box is kept as a cheap
  // first test, which is the whole test for a rectangular macro.
  struct Macro
  {
    odb::Rect bbox;
    Region outline;
    odb::PtrSet<odb::dbTechLayer> layers;
  };

  std::vector<Macro> macros;
  for (auto* inst : getBlock()->getInsts()) {
    if (!inst->isFixed()) {
      continue;
    }

    Macro macro;
    macro.outline = getInstanceOutline(inst);
    macro.bbox = macro.outline.getEnclosingRect();

    for (auto* obs : inst->getMaster()->getObstructions()) {
      macro.layers.insert(obs->getTechLayer());
    }
    for (auto* term : inst->getMaster()->getMTerms()) {
      for (auto* pin : term->getMPins()) {
        for (auto* geom : pin->getGeometry()) {
          macro.layers.insert(geom->getTechLayer());
        }
      }
    }

    macros.push_back(std::move(macro));
  }

  // Every fixed instance is a candidate, standard cells included, so a
  // design with many placed cells has millions of them; a shape is tested
  // only against the instances on its layer whose box can hold it, found
  // through one tree per layer. The tree narrows the search and decides
  // nothing: each candidate still passes the bounding-box and outline tests
  // below, and whether any candidate contains the shape does not depend on
  // the order the tree returns them in.
  using MacroBox = std::pair<odb::Rect, std::size_t>;
  using MacroTree = bgi::rtree<MacroBox, bgi::quadratic<16>>;
  odb::PtrMap<odb::dbTechLayer, std::vector<MacroBox>> boxes;
  for (std::size_t i = 0; i < macros.size(); i++) {
    for (auto* layer : macros[i].layers) {
      boxes[layer].emplace_back(macros[i].bbox, i);
    }
  }
  odb::PtrMap<odb::dbTechLayer, MacroTree> trees;
  for (auto& [layer, layer_boxes] : boxes) {
    trees.emplace(layer, MacroTree(layer_boxes.begin(), layer_boxes.end()));
  }

  std::set<Shape*> remove;
  for (const auto& [layer, shapes] : getShapes()) {
    auto tree = trees.find(layer);
    if (tree == trees.end()) {
      continue;
    }
    for (const auto& shape : shapes) {
      const odb::Rect& rect = shape->getRect();
      for (auto it = tree->second.qbegin(bgi::intersects(rect));
           it != tree->second.qend();
           ++it) {
        const Macro& macro = macros[it->second];
        if (!macro.bbox.contains(rect)) {
          continue;
        }
        if (macro.outline.contains(Region(rect))) {
          remove.insert(shape.get());
          break;
        }
      }
    }
  }

  for (auto* shape : remove) {
    auto* grid_comp = shape->getGridComponent();
    grid_comp->removeShape(shape);
  }
}

///////////////

InstanceGrid::InstanceGrid(
    VoltageDomain* domain,
    const std::string& name,
    bool start_with_power,
    odb::dbInst* inst,
    const std::vector<odb::dbTechLayer*>& generate_obstructions)
    : Grid(domain, name, start_with_power, generate_obstructions), inst_(inst)
{
  auto* halo = inst->getHalo();
  if (halo != nullptr && !halo->isSoft()) {
    // getTransformedHalo has already mapped the halo onto the placed
    // instance, so it is assigned rather than passed through addHalo
    const odb::Rect halo_box = inst->getTransformedHalo();

    halos_
        = {halo_box.xMin(), halo_box.yMin(), halo_box.xMax(), halo_box.yMax()};
  }
}

std::string InstanceGrid::getLongName() const
{
  return getName() + " - " + inst_->getName();
}

void InstanceGrid::addHalo(const Halo& halos)
{
  halos_ = halos.transform(getOrientation());
}

void InstanceGrid::setGridToBoundary(bool value)
{
  grid_to_boundary_ = value;
}

odb::Rect InstanceGrid::getDomainArea() const
{
  auto* bbox = inst_->getBBox();
  odb::Rect inst_box = bbox->getBox();

  return inst_box;
}

odb::Rect InstanceGrid::getDomainBoundary() const
{
  if (grid_to_boundary_) {
    // use instance boundary
    return getDomainArea();
  }

  // find the outline of the supply pins
  odb::Rect pin_box;
  pin_box.mergeInit();

  const odb::dbTransform transform = inst_->getTransform();

  for (auto* pin : inst_->getMaster()->getMTerms()) {
    if (!pin->getSigType().isSupply()) {
      continue;
    }

    pin_box.merge(pin->getBBox());
  }

  transform.apply(pin_box);

  return pin_box;
}

odb::Rect InstanceGrid::getGridArea() const
{
  return applyHalo(getDomainArea(), false, true, true);
}

Region InstanceGrid::getDomainRegion() const
{
  // The real outline of the macro rather than its placement bounding box.  For
  // a rectangular macro -- which is any macro that does not declare an
  // OVERLAP-layer obstruction -- these are the same thing.
  return getInstanceOutline(inst_);
}

Region InstanceGrid::getGridRegion() const
{
  return getDomainRegion().bloat(
      {halos_.left, halos_.bottom, halos_.right, halos_.top});
}

Region InstanceGrid::getDomainBoundaryRegion() const
{
  // Take away the part of the bounding box that is not the macro, and nothing
  // else.  Intersecting with the outline instead would also cut off the
  // overhang the boundary legitimately has: the supply rails of a standard
  // cell run half a width past the cell on each side, and a grid defined over
  // those pins is meant to reach them.
  const Region notch = Region(getDomainArea()).subtract(getDomainRegion());

  return Region(getDomainBoundary()).subtract(notch);
}

Region InstanceGrid::getGridBoundaryRegion() const
{
  return getDomainBoundaryRegion();
}

odb::Rect InstanceGrid::applyHalo(const odb::Rect& rect,
                                  bool rect_is_min,
                                  bool apply_horizontal,
                                  bool apply_vertical) const
{
  return applyHalo(rect, halos_, rect_is_min, apply_horizontal, apply_vertical);
}

odb::Rect InstanceGrid::applyHalo(const odb::Rect& rect,
                                  const InstanceGrid::Halo& halo,
                                  bool rect_is_min,
                                  bool apply_horizontal,
                                  bool apply_vertical)
{
  odb::Rect halo_rect = rect;
  if (apply_horizontal) {
    halo_rect.set_xlo(halo_rect.xMin() - halo.left);
    halo_rect.set_xhi(halo_rect.xMax() + halo.right);
  }
  if (apply_vertical) {
    halo_rect.set_ylo(halo_rect.yMin() - halo.bottom);
    halo_rect.set_yhi(halo_rect.yMax() + halo.top);
  }
  if (rect_is_min) {
    halo_rect.merge(rect);
  }
  return halo_rect;
}

odb::Rect InstanceGrid::getGridBoundary() const
{
  return getDomainBoundary();
}

ShapeVectorMap InstanceGrid::getDetailedInstanceObstructions(odb::dbInst* inst,
                                                             bool include_pins)
{
  using boost::polygon::operators::operator&=;
  using boost::polygon::operators::operator-=;

  ShapeVectorMap obs;

  const odb::dbTransform transform = inst->getTransform();
  auto* master = inst->getMaster();

  // Pin metal of the instance, in master coordinates, kept per net and as a
  // union. Only routing geometry is considered: an obstruction on a cut layer
  // is never coincident with a pin in any useful sense.
  odb::PtrMap<odb::dbTechLayer,
              odb::PtrMap<odb::dbNet, odb::geom::BoostPolygon90Set>>
      pin_metal;
  odb::PtrMap<odb::dbTechLayer, odb::geom::BoostPolygon90Set> all_pin_metal;
  for (auto* iterm : inst->getITerms()) {
    auto* net = iterm->getNet();
    if (net == nullptr && include_pins) {
      // metal that belongs to nothing the grid can claim stays opaque
      continue;
    }
    auto add_pin_metal
        = [&pin_metal, &all_pin_metal, net](odb::dbTechLayer* pin_layer,
                                            const odb::Rect& rect) {
            if (pin_layer == nullptr) {
              return;
            }
            const auto pin_poly = odb::geom::toPolygon90(rect);
            if (net != nullptr) {
              pin_metal[pin_layer][net].insert(pin_poly);
            }
            all_pin_metal[pin_layer].insert(pin_poly);
          };

    for (auto* mpin : iterm->getMTerm()->getMPins()) {
      for (auto* box : mpin->getGeometry()) {
        if (box->isVia()) {
          // a pin drawn as a via still puts metal on the routing layers
          auto* tech_via = box->getTechVia();
          if (tech_via == nullptr) {
            continue;
          }
          const odb::dbTransform via_transform(box->getViaXY());
          for (auto* via_box : tech_via->getBoxes()) {
            odb::Rect via_rect = via_box->getBox();
            via_transform.apply(via_rect);
            add_pin_metal(via_box->getTechLayer(), via_rect);
          }
          continue;
        }
        add_pin_metal(box->getTechLayer(), box->getBox());
      }
    }
  }

  auto add_shape = [&obs, &transform](odb::dbTechLayer* layer,
                                      const odb::Rect& rect,
                                      odb::dbNet* net) {
    odb::Rect placed = rect;
    transform.apply(placed);
    auto shape = net == nullptr
                     ? std::make_shared<Shape>(layer, placed, Shape::kPadObs)
                     : std::make_shared<Shape>(layer, net, placed);
    shape->setShapeType(Shape::kPadObs);
    // rect_ stays the real metal and obs_ carries one spacing, so a shape
    // tested against this obstruction is charged the spacing once rather than
    // twice.
    shape->generateObstruction();
    obs[layer].push_back(std::move(shape));
  };

  for (auto* ob : master->getObstructions()) {
    auto* layer = ob->getTechLayer();
    if (layer == nullptr) {
      continue;
    }
    if (!include_pins && layer->getType() != odb::dbTechLayerType::ROUTING
        && layer->getType() != odb::dbTechLayerType::CUT) {
      continue;
    }
    const odb::Rect obs_rect = ob->getBox();

    const auto pins = all_pin_metal.find(layer);
    if (pins == all_pin_metal.end()) {
      add_shape(layer, obs_rect, nullptr);
      continue;
    }

    // the part of the obstruction that no pin covers blocks every net
    odb::geom::BoostPolygon90Set blocking = odb::geom::toPolygonSet90(obs_rect);
    blocking -= pins->second;
    for (const odb::Rect& rect : odb::geom::extractRectangles(blocking)) {
      add_shape(layer, rect, nullptr);
    }
    if (!include_pins) {
      continue;
    }

    // the part coincident with a pin is that net's own metal
    for (const auto& [net, net_pins] : pin_metal[layer]) {
      odb::geom::BoostPolygon90Set owned = odb::geom::toPolygonSet90(obs_rect);
      owned &= net_pins;
      for (const odb::Rect& rect : odb::geom::extractRectangles(owned)) {
        add_shape(layer, rect, net);
      }
    }
  }

  if (include_pins) {
    // the pins themselves obstruct every net but their own
    for (const auto& [layer, pin_shapes] : getInstancePins(inst)) {
      for (const auto& pin_shape : pin_shapes) {
        pin_shape->setShapeType(Shape::kPadObs);
        pin_shape->generateObstruction();
        obs[layer].push_back(pin_shape);
      }
    }
  }

  return obs;
}

ShapeVectorMap InstanceGrid::getInstanceObstructions(
    odb::dbInst* inst,
    const InstanceGrid::Halo& halo)
{
  ShapeVectorMap obs;

  const odb::dbTransform transform = inst->getTransform();

  auto* master = inst->getMaster();

  for (auto* ob : master->getObstructions()) {
    odb::Rect obs_rect = ob->getBox();

    // add max of min spacing and the halo
    auto* layer = ob->getTechLayer();
    odb::Rect spacing_rect;
    obs_rect.bloat(layer->getSpacing(), spacing_rect);

    // the halo is held in the placed frame, so it has to be applied after the
    // obstruction has been moved there; this matches the pin shapes below,
    // which are already transformed by getInstancePins
    transform.apply(obs_rect);
    transform.apply(spacing_rect);
    obs_rect = applyHalo(obs_rect, halo, true, true, true);
    obs_rect.merge(spacing_rect);

    auto shape = std::make_shared<Shape>(layer, obs_rect, Shape::kBlockObs);

    obs[layer].push_back(std::move(shape));
  }

  // generate obstructions based on pins
  for (const auto& [layer, pin_shapes] : getInstancePins(inst)) {
    const bool is_horizontal
        = layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL;
    const bool is_vertical
        = layer->getDirection() == odb::dbTechLayerDir::VERTICAL;
    for (const auto& pin_shape : pin_shapes) {
      pin_shape->setShapeType(Shape::kBlockObs);
      pin_shape->generateObstruction();
      pin_shape->setRect(applyHalo(
          pin_shape->getObstruction(), halo, true, is_horizontal, is_vertical));
      pin_shape->setObstruction(pin_shape->getRect());
      obs[layer].push_back(pin_shape);
    }
  }

  return obs;
}

void InstanceGrid::getGridLevelObstructions(ShapeVectorMap& obstructions) const
{
  ShapeVectorMap local_obs;
  Grid::getGridLevelObstructions(local_obs);

  // The outline of the macro plus its halo, not the bounding box: the notch of
  // an L-shaped macro is ordinary core area and the core grid is entitled to
  // it, vias included.
  const std::vector<odb::Rect> inst_boxes = getGridRegion().getRects();

  // copy layer obs
  for (const auto& [layer, shapes] : local_obs) {
    for (const odb::Rect& inst_box : inst_boxes) {
      local_obs[layer].push_back(
          std::make_shared<GridObsShape>(layer, inst_box, this));
    }
  }

  // copy instance obstructions
  for (const auto& [layer, shapes] : getInstanceObstructions(inst_, halos_)) {
    for (const auto& shape : shapes) {
      auto obs = std::make_shared<GridObsShape>(layer, shape->getRect(), this);
      local_obs[layer].push_back(obs);
    }
  }

  // merge local and global obs
  for (const auto& [layer, obs] : local_obs) {
    obstructions[layer].insert(
        obstructions[layer].end(), obs.begin(), obs.end());
  }
}

ShapeVectorMap InstanceGrid::getInstancePins(odb::dbInst* inst)
{
  // add instance pins
  std::vector<ShapePtr> pins;
  const odb::dbTransform transform = inst->getTransform();
  for (auto* iterm : inst->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    for (auto* mpin : iterm->getMTerm()->getMPins()) {
      for (auto* box : mpin->getGeometry()) {
        if (box->isVia()) {
          odb::dbTechVia* tech_via = box->getTechVia();
          if (tech_via == nullptr) {
            continue;
          }

          const odb::dbTransform via_transform(box->getViaXY());
          for (auto* via_box : tech_via->getBoxes()) {
            odb::Rect box_rect = via_box->getBox();
            via_transform.apply(box_rect);
            transform.apply(box_rect);
            auto shape = std::make_shared<Shape>(
                via_box->getTechLayer(), net, box_rect);
            shape->setShapeType(Shape::kFixed);
            pins.push_back(std::move(shape));
          }
        } else {
          odb::Rect box_rect = box->getBox();
          transform.apply(box_rect);
          auto shape
              = std::make_shared<Shape>(box->getTechLayer(), net, box_rect);
          shape->setShapeType(Shape::kFixed);
          pins.push_back(std::move(shape));
        }
      }
    }
  }

  ShapeVectorMap shapes;
  for (auto& pin : pins) {
    shapes[pin->getLayer()].push_back(pin);
  }

  return shapes;
}

void InstanceGrid::getIntersections(std::vector<ViaPtr>& vias,
                                    const Shape::ShapeTreeMap& shapes) const
{
  // add instance pins
  Shape::ShapeTreeMap inst_shapes = shapes;
  for (auto* net : getNets(false)) {
    for (const auto& [layer, shapes_on_layer] : getInstancePins(inst_)) {
      auto& layer_shapes = inst_shapes[layer];
      for (const auto& shape : shapes_on_layer) {
        if (shape->getNet() == net) {
          layer_shapes.insert(shape);
        }
      }
    }
  }

  Grid::getIntersections(vias, inst_shapes);
}

void InstanceGrid::connectUnreachedPins(
    const Shape::ShapeTreeMap& global_shapes,
    Shape::ObstructionTreeMap& obstructions)
{
  MacroEdgeConnectionStraps::connectUnreachedPins(
      this, global_shapes, obstructions);
}

std::vector<odb::dbNet*> InstanceGrid::getNets(bool starts_with_power) const
{
  auto nets = Grid::getNets(starts_with_power);

  odb::PtrSet<odb::dbNet> connected_nets;
  for (auto* iterm : inst_->getITerms()) {
    auto* net = iterm->getNet();
    if (net != nullptr) {
      connected_nets.insert(net);
    }
  }

  std::erase_if(nets, [&connected_nets](odb::dbNet* net) {
    return connected_nets.find(net) == connected_nets.end();
  });

  return nets;
}

void InstanceGrid::reportHeader() const
{
  // the offsets and halo reported below are all resolved against this
  getLogger()->report("Orientation: {}", getOrientation().getString());
}

void InstanceGrid::report() const
{
  Grid::report();
  auto* logger = getLogger();

  const double units = getDomain()->getBlock()->getDbUnitsPerMicron();
  logger->report("Halo:");
  logger->report("  Left: {:.4f}", halos_.left / units);
  logger->report("  Bottom: {:.4f}", halos_.bottom / units);
  logger->report("  Right: {:.4f}", halos_.right / units);
  logger->report("  Top: {:.4f}", halos_.top / units);
}

bool InstanceGrid::isValid() const
{
  if (getNets(startsWithPower()).empty()) {
    if (!inst_->getITerms().empty()) {
      // only warn when instance has something that could be connected to
      getLogger()->warn(utl::PDN,
                        231,
                        "{} is not connected to any power/ground nets.",
                        inst_->getName());
    }
    return false;
  }
  return true;
}

bool InstanceGrid::hasHalo() const
{
  return !halos_.isZero();
}

InstanceGrid::Halo InstanceGrid::suggestHalo(
    const std::vector<odb::Rect>& rows) const
{
  const odb::Rect inst_box = inst_->getBBox()->getBox();
  const odb::Rect inst_halo = applyHalo(inst_box, halos_, true, true, true);

  // Whether a row shares the instance's horizontal/vertical extent.  A row
  // that does not overlap the instance shares at most one of the two, so it
  // can always be separated from the instance along the other axis.
  auto overlaps_x = [&inst_box](const odb::Rect& row) {
    return row.xMax() > inst_box.xMin() && row.xMin() < inst_box.xMax();
  };
  auto overlaps_y = [&inst_box](const odb::Rect& row) {
    return row.yMax() > inst_box.yMin() && row.yMin() < inst_box.yMax();
  };

  Halo suggested = halos_;

  // First pass: rows beside the instance (sharing its vertical extent) can
  // only be cleared horizontally; rows above/below it (sharing its horizontal
  // extent) can only be cleared vertically.  Apply these forced reductions.
  std::vector<odb::Rect> corner_rows;
  for (const odb::Rect& row : rows) {
    if (overlaps_y(row)) {
      if (row.xMin() >= inst_box.xMax()) {  // right of the instance
        suggested.right
            = std::min(suggested.right, row.xMin() - inst_box.xMax());
      } else {  // left of the instance
        suggested.left = std::min(suggested.left, inst_box.xMin() - row.xMax());
      }
    } else if (overlaps_x(row)) {
      if (row.yMin() >= inst_box.yMax()) {  // above the instance
        suggested.top = std::min(suggested.top, row.yMin() - inst_box.yMax());
      } else {  // below the instance
        suggested.bottom
            = std::min(suggested.bottom, inst_box.yMin() - row.yMax());
      }
    } else {
      corner_rows.push_back(row);
    }
  }

  // Second pass: corner rows can be cleared on either axis.  Many are already
  // cleared by the forced reductions above; for any that remain, retract
  // whichever side has to move the least.
  for (const odb::Rect& row : corner_rows) {
    if (!inst_halo.overlaps(row)) {
      continue;
    }
    const bool right = row.xMin() >= inst_box.xMax();
    int& x_edge = right ? suggested.right : suggested.left;
    const int x_halo
        = right ? row.xMin() - inst_box.xMax() : inst_box.xMin() - row.xMax();
    const bool above = row.yMin() >= inst_box.yMax();
    int& y_edge = above ? suggested.top : suggested.bottom;
    const int y_halo
        = above ? row.yMin() - inst_box.yMax() : inst_box.yMin() - row.yMax();
    if (x_edge - x_halo <= y_edge - y_halo) {
      x_edge = std::min(x_edge, x_halo);
    } else {
      y_edge = std::min(y_edge, y_halo);
    }
  }

  return suggested;
}

void InstanceGrid::checkHalo() const
{
  if (!hasHalo() || inst_->getMaster()->isCover()) {
    return;
  }

  // The outline and the outline plus the halo, not their bounding boxes: on a
  // non-rectangular macro the bounding box covers the notch, so measuring
  // against it flags the rows alongside the notch -- which the macro is
  // nowhere near -- and demands a halo of zero to clear rows it never touches.
  const Region outline = getDomainRegion();
  const Region halo_region = getGridRegion();

  const auto touches = [](const Region& region, const odb::Rect& box) {
    return !Region(box).intersect(region).isEmpty();
  };

  // Collect rows the halo intrudes into.  Rows the instance footprint itself
  // overlaps are skipped: no halo adjustment can clear those (the instance is
  // placed on top of them), so they are out of scope here.
  std::vector<odb::Rect> overlapping_rows;
  std::string first_row;
  for (auto* row : getBlock()->getRows()) {
    const odb::Rect row_box = row->getBBox();
    if (!touches(halo_region, row_box) || touches(outline, row_box)) {
      continue;
    }
    if (overlapping_rows.empty()) {
      first_row = row->getName();
    }
    overlapping_rows.push_back(row_box);
  }

  if (overlapping_rows.empty()) {
    return;
  }

  // suggestHalo works in the placed frame; report the suggestion in the
  // master's frame so the user can type it back into -halo unchanged
  const Halo suggested
      = suggestHalo(overlapping_rows).untransform(getOrientation());

  const double dbus = getBlock()->getDbUnitsPerMicron();
  getLogger()->error(
      utl::PDN,
      8,
      "{} halo overlaps row {} (and {} other row(s)); reduce the halo to at "
      "most \"{:.4f} {:.4f} {:.4f} {:.4f}\".",
      getLongName(),
      first_row,
      overlapping_rows.size() - 1,
      suggested.left / dbus,
      suggested.bottom / dbus,
      suggested.right / dbus,
      suggested.top / dbus);
}

void InstanceGrid::checkSetup() const
{
  Grid::checkSetup();

  checkHalo();

  // check blockages outside pins (above, or below for backside pins)
  const auto nets = getNets(startsWithPower());
  for (auto* iterm : inst_->getITerms()) {
    if (std::ranges::find(nets, iterm->getNet()) == nets.end()) {
      continue;
    }
    odb::dbTechLayer* top = nullptr;
    std::set<odb::Rect> boxes;
    for (auto* mpin : iterm->getMTerm()->getMPins()) {
      for (auto* box : mpin->getGeometry()) {
        auto* layer = box->getTechLayer();
        if (layer == nullptr) {
          continue;
        }
        if (top == nullptr
            || top->getRoutingLevel() < layer->getRoutingLevel()) {
          top = layer;
          boxes.clear();
        }
        if (layer == top) {
          boxes.insert(box->getBox());
        }
      }
    }

    if (top != nullptr) {
      const int top_idx = top->getNumber();
      std::map<odb::Rect, int64_t> overlap_area;
      odb::PtrSet<odb::dbTechLayer> layers;
      for (auto* master_obs : inst_->getMaster()->getObstructions()) {
        auto* obs_layer = master_obs->getTechLayer();
        if (obs_layer == nullptr) {
          continue;
        }
        if (obs_layer->getType() != odb::dbTechLayerType::ROUTING) {
          continue;
        }
        // Only obstructions outside the pin, on the side the grid reaches it
        // from, block it: above a front-side pin, and for a backside pin the
        // backside layers further from the substrate, which are declared
        // outermost-first and so have the lower layer numbers.
        const bool outside
            = top->isBackside()
                  ? obs_layer->isBackside() && obs_layer->getNumber() < top_idx
                  : obs_layer->getNumber() > top_idx;
        if (outside) {
          for (const auto& pin : boxes) {
            const odb::Rect mobs = master_obs->getBox();

            if (mobs.intersects(pin)) {
              // Determine level of obstruction
              const odb::Rect overlap = mobs.intersect(pin);
              overlap_area[pin] += overlap.area();
              layers.insert(obs_layer);
            }
          }
        }
      }

      if (!overlap_area.empty()) {
        int64_t total_pin_area = 0;
        int64_t total_overlap = 0;
        std::string layer_txt;
        for (const auto* layer : layers) {
          if (!layer_txt.empty()) {
            layer_txt += ", ";
          }
          layer_txt += layer->getName();
        }
        for (const auto& [pin, overlap] : overlap_area) {
          const int64_t pinarea = pin.area();
          total_overlap += overlap;
          total_pin_area += pinarea;

          if (overlap >= pinarea) {
            // pin completely obstructed
            getLogger()->error(
                utl::PDN,
                6,
                "{} on {} is blocked by obstructions on {} for {}",
                iterm->getMTerm()->getName(),
                top->getName(),
                layer_txt,
                inst_->getName());
          }
        }

        if (total_pin_area == 0) {
          // should not occur, implies all blocked pins have 0 area
          continue;
        }

        const float pct
            = 100 * static_cast<float>(total_overlap) / total_pin_area;
        getLogger()->warn(utl::PDN,
                          7,
                          "{} on {} is partially blocked ({:.1f}%) by "
                          "obstructions on {} for {}",
                          iterm->getMTerm()->getName(),
                          top->getName(),
                          pct,
                          layer_txt,
                          inst_->getName());
      }
    }
  }
}

////////

DummyInstanceGrid::DummyInstanceGrid(VoltageDomain* domain,
                                     const std::string& name)
    : Grid(domain, name, true, {})
{
}

std::string DummyInstanceGrid::getLongName() const
{
  return getName() + " - Dummy";
}

////////

BumpGrid::BumpGrid(VoltageDomain* domain,
                   const std::string& name,
                   odb::dbInst* inst)
    : InstanceGrid(domain, name, true, inst, {})
{
}

bool BumpGrid::isValid() const
{
  if (!InstanceGrid::isValid()) {
    return false;
  }

  const auto nets = getNets(startsWithPower());
  const int net_count = nets.size();
  if (net_count > 1) {
    getLogger()->warn(utl::PDN,
                      241,
                      "Bump grid for {} is connected to {} power nets",
                      getInstance()->getName(),
                      net_count);
    return false;
  }

  return !isRouted();
}

bool BumpGrid::isRouted() const
{
  odb::dbNet* net = *getNets(startsWithPower()).begin();

  auto inst_pins = InstanceGrid::getInstancePins(getInstance());
  const auto pins = Shape::convertVectorToTree(inst_pins);

  for (auto* swire : net->getSWires()) {
    for (auto* sbox : swire->getWires()) {
      if (sbox->isVia()) {
        std::vector<odb::dbShape> shapes;
        sbox->getViaBoxes(shapes);
        for (const auto& shape : shapes) {
          auto* layer = shape.getTechLayer();

          auto find_layer = pins.find(layer);
          if (find_layer == pins.end()) {
            continue;
          }

          const odb::Rect rect = shape.getBox();
          const auto& layer_pins = find_layer->second;
          if (layer_pins.qbegin(bgi::intersects(rect)) != layer_pins.qend()) {
            return true;
          }
        }
      } else {
        auto* layer = sbox->getTechLayer();

        auto find_layer = pins.find(layer);
        if (find_layer == pins.end()) {
          continue;
        }

        const odb::Rect rect = sbox->getBox();
        const auto& layer_pins = find_layer->second;
        if (layer_pins.qbegin(bgi::intersects(rect)) != layer_pins.qend()) {
          return true;
        }
      }
    }
  }

  return false;
}

////////

ExistingGrid::ExistingGrid(
    PdnGen* pdngen,
    odb::dbBlock* block,
    utl::Logger* logger,
    const std::string& name,
    const std::vector<odb::dbTechLayer*>& generate_obstructions)
    : Grid(nullptr, name, false, generate_obstructions), domain_(nullptr)
{
  odb::PtrSet<odb::dbNet> nets;

  for (odb::dbNet* net : block->getNets()) {
    if (!net->getSigType().isSupply()) {
      continue;
    }

    nets.insert(net);
  }

  odb::dbNet* power = nullptr;
  odb::dbNet* ground = nullptr;

  // find a power and ground net for the domain
  for (auto* net : nets) {
    if (power == nullptr) {
      if (net->getSigType() == odb::dbSigType::POWER) {
        power = net;
      }
    }
    if (ground == nullptr) {
      if (net->getSigType() == odb::dbSigType::GROUND) {
        ground = net;
      }
    }
  }
  if (power != nullptr) {
    nets.erase(power);
  }
  if (ground != nullptr) {
    nets.erase(ground);
  }

  std::vector<odb::dbNet*> nets_vec;
  nets_vec.insert(nets_vec.end(), nets.begin(), nets.end());
  domain_ = std::make_unique<VoltageDomain>(
      pdngen, block, power, ground, nets_vec, logger);

  setDomain(domain_.get());

  populate();
}

void ExistingGrid::populate()
{
  ShapeVectorMap shapes;
  Grid::makeInitialShapes(domain_->getBlock(), shapes, getLogger());

  for (auto* inst : getBlock()->getInsts()) {
    if (inst->getPlacementStatus().isFixed()) {
      for (const auto& [layer, inst_shapes] :
           InstanceGrid::getInstancePins(inst)) {
        shapes[layer].insert(
            shapes[layer].end(), inst_shapes.begin(), inst_shapes.end());
      }
    }
  }

  shapes_ = Shape::convertVectorToTree(shapes);
}

void ExistingGrid::addRing(std::unique_ptr<Rings> ring)
{
  addGridComponent(ring.get());
}

void ExistingGrid::addStrap(std::unique_ptr<Straps> strap)
{
  addGridComponent(strap.get());
}

void ExistingGrid::addGridComponent(GridComponent* component) const
{
  getLogger()->error(utl::PDN,
                     188,
                     "Existing grid does not support adding {}.",
                     GridComponent::typeToString(component->type()));
}

}  // namespace pdn
