// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include "ir_solver.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "connection.h"
#include "db_sta/dbNetwork.hh"
#include "debug_gui.h"
#include "est/EstimateParasitics.h"
#include "ir_network.h"
#include "ir_short.h"
#include "node.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "psm/pdnsim.h"
#include "shape.h"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/PowerClass.hh"
#include "sta/Sdc.hh"
#include "utl/Logger.h"
#include "utl/timer.h"

namespace psm {

namespace {

// Eigen symbols come from ir_solver.h's "Eigen/Sparse"; Eigen has no
// IWYU-mappable headers for misc-include-cleaner.
// NOLINTBEGIN(misc-include-cleaner)
using ConductanceTriplet
    = Eigen::Triplet<Connection::Conductance, ConductanceMatrix::StorageIndex>;
// NOLINTEND(misc-include-cleaner)
using Current = IRSolver::Current;
using CurrentVector = Eigen::VectorXd;
using Power = IRSolver::Power;
using Voltage = IRSolver::Voltage;
using VoltageVector = Eigen::VectorXd;

template <typename Value>
using ValueNodeMap = std::map<const Node*, Value>;

using NodeConductances
    = std::map<Node*,
               std::vector<std::pair<Connection*, Connection::Conductance>>>;

std::ifstream openSourceFile(const std::string& source_file,
                             utl::Logger* logger)
{
  std::ifstream file(source_file);
  if (!file) {
    logger->error(utl::PSM, 89, "Unable to open {}.", source_file);
  }

  logger->info(
      utl::PSM, 15, "Reading location of sources from: {}.", source_file);
  return file;
}

struct AssemblySourceLocation
{
  double x;
  double y;
  double size;
  Voltage voltage;
  std::string chiplet;
};

std::vector<AssemblySourceLocation> readAssemblySourceLocations(
    const std::string& source_file,
    utl::Logger* logger)
{
  std::ifstream vsrc = openSourceFile(source_file, logger);

  std::vector<AssemblySourceLocation> locations;
  std::string line;
  while (std::getline(vsrc, line)) {
    std::stringstream line_stream(line);
    std::vector<std::string> values;
    for (int i = 0; i < 5; ++i) {
      std::string value;
      if (!std::getline(line_stream, value, ',')) {
        logger->error(utl::PSM,
                      167,
                      "Expected x, y, size, voltage, and chiplet on line: "
                      "\"{}\"",
                      line);
      }
      values.push_back(value);
    }

    std::string chiplet = values[4];
    const auto first = chiplet.find_first_not_of(" \t");
    const auto last = chiplet.find_last_not_of(" \t\r");
    chiplet = first == std::string::npos
                  ? ""
                  : chiplet.substr(first, last - first + 1);
    locations.push_back({std::stod(values[0]),
                         std::stod(values[1]),
                         std::stod(values[2]),
                         std::stof(values[3]),
                         chiplet});
  }
  return locations;
}

struct MatrixSource
{
  std::size_t source_index;
  std::size_t node_index;
  IRSolver::Voltage voltage;
};

struct FixedVoltageSource
{
  std::size_t node_index;
  IRSolver::Voltage voltage;
};

}  // namespace

struct IRSolver::AssemblyData
{
  struct VoltageSource
  {
    Node* node;
    Voltage voltage;
  };

  std::map<Node*, std::size_t> node_index;
  ConductanceMatrix g_matrix;
  std::map<Node*, Current> sta_currents;
  double total_power = 0.0;
  odb::PtrMap<odb::dbNet, Voltage> nominal_voltages;
  CurrentVector j_vector;
  std::vector<VoltageSource> voltage_sources;
  VoltageVector voltage_vector;
};

IRSolver::IRSolver(
    odb::dbNet* net,
    bool floorplanning,
    sta::dbSta* sta,
    est::EstimateParasitics* estimate_parasitics,
    utl::Logger* logger,
    const UserVoltages& user_voltages,
    const UserPowers& user_powers,
    const PDNSim::GeneratedSourceSettings& generated_source_settings)
    : net_(net),
      logger_(logger),
      estimate_parasitics_(estimate_parasitics),
      sta_(sta),
      network_(new IRNetwork(net_, logger_, floorplanning)),
      gui_(nullptr),
      user_voltages_(user_voltages),
      user_powers_(user_powers),
      generated_source_settings_(generated_source_settings)
{
}

IRSolver::IRSolver(
    std::unique_ptr<IRNetwork> network,
    sta::dbSta* sta,
    est::EstimateParasitics* estimate_parasitics,
    utl::Logger* logger,
    const UserVoltages& user_voltages,
    const UserPowers& user_powers,
    const PDNSim::GeneratedSourceSettings& generated_source_settings)
    : net_(network->getNet()),
      logger_(logger),
      estimate_parasitics_(estimate_parasitics),
      sta_(sta),
      network_(std::move(network)),
      assembly_(network_->isAssembly() ? std::make_unique<AssemblyData>()
                                       : nullptr),
      gui_(nullptr),
      user_voltages_(user_voltages),
      user_powers_(user_powers),
      generated_source_settings_(generated_source_settings)
{
}

IRSolver::~IRSolver() = default;

void IRSolver::enableGui(bool enable)
{
  if (enable) {
    if (gui_ == nullptr) {
      gui_ = std::make_unique<DebugGui>(network_.get());
    }
    gui_->populate();
  } else {
    gui_ = nullptr;
  }
}

odb::dbBlock* IRSolver::getBlock() const
{
  return net_->getBlock();
}

odb::dbTech* IRSolver::getTech() const
{
  return getBlock()->getTech();
}

PDNSim::IRDropByPoint IRSolver::getIRDrop(odb::dbTechLayer* layer,
                                          sta::Scene* corner) const
{
  PDNSim::IRDropByPoint ir_drop;

  if (!hasSolution(corner)) {
    return ir_drop;
  }

  const auto& nodes = network_->getNodes();

  auto find_layer = nodes.find(layer);
  if (find_layer == nodes.end()) {
    return ir_drop;
  }

  const auto net_voltage = getNetVoltage(corner);
  const bool is_ground = net_voltage == 0.0;

  const auto& voltages = voltages_.at(corner);

  for (const auto& node : find_layer->second) {
    const auto node_voltage = voltages.at(node.get());
    if (is_ground) {
      ir_drop[node->getPoint()] = node_voltage;
    } else {
      ir_drop[node->getPoint()] = net_voltage - node_voltage;
    }
  }

  return ir_drop;
}

bool IRSolver::check(bool check_bterms,
                     bool check_placed,
                     const odb::dbTransform& marker_transform)
{
  const utl::DebugScopedTimer timer(logger_, utl::PSM, "timer", 1, "Check: {}");
  if (connected_.has_value()) {
    return connected_.value();
  }

  // Remove old markers
  odb::dbMarkerCategory* tool_category
      = getBlock()->findMarkerCategory(kMarkerCategory);
  if (tool_category != nullptr) {
    odb::dbMarkerCategory* net_category
        = tool_category->findMarkerCategory(net_->getName().c_str());
    if (net_category != nullptr) {
      odb::dbMarkerCategory::destroy(net_category);
    }
  }

  if (!network_->hasNodes()) {
    connected_ = false;
  } else {
    // set to true and unset if it failed
    connected_ = true;
    if (check_bterms && !checkBTerms()) {
      reportMissingBTerm();
      connected_ = false;
    }
    if (!checkOpen()) {
      reportUnconnectedNodes(marker_transform);
      connected_ = false;
    }
    if (!checkShort(check_placed)) {
      reportShortedNodes(marker_transform);
      connected_ = false;
    }
  }

  return connected_.value();
}

bool IRSolver::checkOpen()
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Check open: {}");

  network_->clearVisitedNodes();
  const std::size_t total_nodes = network_->getNodeCount(true);
  const auto connections_map = network_->getConnectionMap();

  std::queue<Node*> queue;

  // grab any node to start, choose one on the highest metal layer
  Node* start = network_->getTopLayerNodes().begin()->get();
  debugPrint(
      logger_, utl::PSM, "check", 1, "Starting at: {}", start->describe(""));
  queue.push(start);

  std::size_t visited = 0;
  const bool print_progress = logger_->debugCheck(utl::PSM, "check", 2);
  // walk nodes
  while (!queue.empty()) {
    Node* node = queue.front();
    queue.pop();
    if (node->isVisited()) {
      // already been here, so we can continue to next node
      continue;
    }

    visited++;

    if (print_progress && visited % 1000 == 0) {
      debugPrint(logger_,
                 utl::PSM,
                 "check",
                 2,
                 "Checked {} nodes of {}",
                 visited,
                 total_nodes);
    }

    node->setVisited(true);

    for (const auto* conn : connections_map.at(node)) {
      Node* next = conn->getOtherNode(node);
      if (next->isVisited()) {
        // already been here, so we do not need to add it to the queue
        continue;
      }
      queue.push(next);
    }
  }

  for (const auto& [layer, layer_nodes] : network_->getNodes()) {
    for (const auto& node : layer_nodes) {
      if (node->isVisited()) {
        continue;
      }

      return false;
    }
  }

  return true;
}

bool IRSolver::checkBTerms() const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Check bterm: {}");

  for (odb::dbBTerm* bterm : net_->getBTerms()) {
    for (odb::dbBPin* bpin : bterm->getBPins()) {
      if (bpin->getPlacementStatus().isPlaced()) {
        return true;
      }
    }
  }

  return false;
}

void IRSolver::reportMissingBTerm() const
{
  logger_->error(
      utl::PSM, 25, "{} does not contain any terminals", net_->getName());
}

IRSolver::ConnectivityResults IRSolver::getConnectivityResults() const
{
  ConnectivityResults results;

  for (const auto& [layer, nodes] : network_->getNodes()) {
    for (const auto& node : nodes) {
      if (node->isVisited()) {
        continue;
      }

      results.unconnected_nodes.insert(node.get());
    }
  }

  for (const auto& node : network_->getITermNodes()) {
    if (node->isVisited()) {
      continue;
    }

    results.unconnected_iterms.emplace(node.get());
  }

  return results;
}

void IRSolver::reportUnconnectedNodes(
    const odb::dbTransform& marker_transform) const
{
  // report unconnected nodes
  const double dbu = getBlock()->getDbUnitsPerMicron();
  const auto results = getConnectivityResults();

  if (results.unconnected_nodes.empty() && results.unconnected_iterms.empty()) {
    return;
  }

  odb::dbMarkerCategory* tool_category
      = odb::dbMarkerCategory::createOrGet(getBlock(), kMarkerCategory);
  tool_category->setSource("PSM");
  odb::dbMarkerCategory* net_category = odb::dbMarkerCategory::createOrGet(
      tool_category, net_->getName().c_str());

  if (!results.unconnected_nodes.empty()) {
    if (logger_->debugCheck(utl::PSM, "reportnodes", 1)) {
      odb::dbMarkerCategory* category = odb::dbMarkerCategory::createOrReplace(
          net_category, "Unconnected node");
      for (auto* node : results.unconnected_nodes) {
        logger_->warn(utl::PSM,
                      42,
                      "Unconnected node on net {} at location ({:4.3f}um, "
                      "{:4.3f}um), layer: {}.",
                      net_->getName(),
                      node->getPoint().getX() / dbu,
                      node->getPoint().getY() / dbu,
                      node->getLayer()->getName());

        odb::dbMarker* marker = odb::dbMarker::create(category);
        if (marker == nullptr) {
          continue;
        }
        marker->addSource(net_);
        marker->setTechLayer(node->getLayer());
        odb::Point point = node->getPoint();
        marker_transform.apply(point);
        marker->addShape(point);
      }
    }
    odb::PtrMap<odb::dbTechLayer, IRNetwork::ShapeTree> shapes;
    odb::dbMarkerCategory* category = odb::dbMarkerCategory::createOrReplace(
        net_category, "Unconnected shape");

    std::set<const Shape*> reported_shapes;
    for (auto* node : results.unconnected_nodes) {
      if (shapes.find(node->getLayer()) == shapes.end()) {
        // get tree is not found
        shapes[node->getLayer()] = network_->getShapeTree(node->getLayer());
      }
      const auto& layer_shapes = shapes[node->getLayer()];
      for (auto itr = layer_shapes.qbegin(
               boost::geometry::index::intersects(node->getPoint()));
           itr != layer_shapes.qend();
           itr++) {
        const Shape* shape = *itr;

        if (reported_shapes.find(shape) != reported_shapes.end()) {
          continue;
        }
        reported_shapes.insert(shape);

        odb::Rect rect = shape->getShape();
        logger_->warn(utl::PSM,
                      38,
                      "Unconnected shape on net {} at ({:4.3f}um, "
                      "{:4.3f}um) - ({:4.3f}um, {:4.3f}um), layer: {}.",
                      net_->getName(),
                      rect.xMin() / dbu,
                      rect.yMin() / dbu,
                      rect.xMax() / dbu,
                      rect.yMax() / dbu,
                      shape->getLayer()->getName());

        odb::dbMarker* marker = odb::dbMarker::create(category);
        if (marker == nullptr) {
          break;
        }
        marker->addSource(net_);
        marker->setTechLayer(shape->getLayer());
        marker_transform.apply(rect);
        marker->addShape(rect);
      }
    }
  }

  if (!results.unconnected_iterms.empty()) {
    odb::PtrSet<odb::dbInst> insts;
    for (const auto& node : results.unconnected_iterms) {
      insts.insert(node->getITerm()->getInst());
      logger_->warn(utl::PSM,
                    39,
                    "Unconnected instance {} at location ({:4.3f}um, "
                    "{:4.3f}um).",
                    node->getITerm()->getName(),
                    node->getPoint().getX() / dbu,
                    node->getPoint().getY() / dbu);
    }

    odb::dbMarkerCategory* category = odb::dbMarkerCategory::createOrReplace(
        net_category, "Unconnected instance");
    for (auto* inst : insts) {
      odb::dbMarker* marker = odb::dbMarker::create(category);
      if (marker == nullptr) {
        continue;
      }

      marker->addSource(inst);
      odb::Rect bbox = inst->getBBox()->getBox();
      marker_transform.apply(bbox);
      marker->addShape(bbox);
    }
  }
}

const IRNetwork::ShapeTree* IRSolver::getShortCheckTree(
    odb::dbTechLayer* layer) const
{
  const auto find_tree = short_check_trees_.find(layer);
  if (find_tree == short_check_trees_.end()) {
    return nullptr;
  }

  return &find_tree->second;
}

std::vector<odb::Polygon> IRSolver::determineShortShapes(
    odb::dbTechLayer* layer,
    const odb::Rect& rect) const
{
  std::vector<odb::Polygon> short_shapes;

  const IRNetwork::ShapeTree* check_tree = getShortCheckTree(layer);
  if (check_tree == nullptr) {
    return short_shapes;
  }

  auto check_short
      = check_tree->qbegin(boost::geometry::index::intersects(rect));
  for (; check_short != check_tree->qend(); check_short++) {
    const Shape* shape = *check_short;
    const odb::Rect& check = shape->getShape();
    if (!check.overlaps(rect)) {
      // the rtree reports shapes that only touch the rect too, those
      // intersect in a zero area rect and are not shorted
      continue;
    }
    if (const odb::Polygon* polygon = shape->getPolygon()) {
      // a shape with 45 degree edges does not fill its box
      using boost::polygon::operators::operator&;
      const odb::geom::BoostPolygonSet overlap_set
          = odb::geom::toPolygonSet(*polygon) & rect;
      std::vector<odb::Polygon> overlaps
          = odb::geom::extractPolygons(overlap_set);
      short_shapes.insert(short_shapes.end(),
                          std::make_move_iterator(overlaps.begin()),
                          std::make_move_iterator(overlaps.end()));
      continue;
    }
    short_shapes.emplace_back(check.intersect(rect));
  }

  return short_shapes;
}

std::vector<odb::Polygon> IRSolver::determineShortShapes(
    odb::dbTechLayer* layer,
    const odb::Polygon& polygon,
    bool require_overlap) const
{
  using boost::polygon::operators::operator&;

  std::vector<odb::Polygon> short_shapes;

  const IRNetwork::ShapeTree* check_tree = getShortCheckTree(layer);
  if (check_tree == nullptr) {
    return short_shapes;
  }

  auto check_short = check_tree->qbegin(
      boost::geometry::index::intersects(polygon.getEnclosingRect()));
  if (check_short == check_tree->qend()) {
    // nothing for the polygon to short against, so skip converting it
    return short_shapes;
  }

  // odb::Polygon cannot be written by boost, so the overlap is computed as
  // a polygon set. The polygon is converted once and held for every shape
  // it is checked against.
  const odb::geom::BoostPolygonSet check_polygon
      = odb::geom::toPolygonSet(polygon);

  for (; check_short != check_tree->qend(); check_short++) {
    const Shape* shape = *check_short;

    // odb::Rect is a boost rectangle, so it intersects the set as-is rather
    // than being built into a polygon set of its own for every shape.
    odb::geom::BoostPolygonSet overlap_set;
    if (const odb::Polygon* shape_polygon = shape->getPolygon()) {
      // a shape with 45 degree edges does not fill its box
      overlap_set = check_polygon & odb::geom::toPolygonSet(*shape_polygon);
    } else {
      overlap_set = check_polygon & shape->getShape();
    }
    if (overlap_set.empty()) {
      continue;
    }

    if (require_overlap
        && !shape->getShape().overlaps(
            odb::geom::getEnclosingRect(overlap_set))) {
      // shapes that only touch intersect in a zero area polygon and are
      // not shorted
      continue;
    }

    std::vector<odb::Polygon> overlaps
        = odb::geom::extractPolygons(overlap_set);
    short_shapes.insert(short_shapes.end(),
                        std::make_move_iterator(overlaps.begin()),
                        std::make_move_iterator(overlaps.end()));
  }

  return short_shapes;
}

void IRSolver::reportShortedNodes(
    const odb::dbTransform& marker_transform) const
{
  if (shorts_.empty()) {
    return;
  }
  const double dbu = getBlock()->getDbUnitsPerMicron();

  odb::dbMarkerCategory* tool_category
      = odb::dbMarkerCategory::createOrGet(getBlock(), kMarkerCategory);
  tool_category->setSource("PSM");
  odb::dbMarkerCategory* net_category = odb::dbMarkerCategory::createOrGet(
      tool_category, net_->getName().c_str());

  odb::dbMarkerCategory* category
      = odb::dbMarkerCategory::createOrReplace(net_category, "Shorts");

  for (const auto& shorted : shorts_) {
    shorted->report(net_, logger_, dbu);
    shorted->commit(net_, category, marker_transform);
  }
}

bool IRSolver::addShort(std::unique_ptr<IRShort> short_entry)
{
  if (shorts_.size() >= kMaxShortEntries) {
    return false;
  }

  shorts_.push_back(std::move(short_entry));

  return true;
}

bool IRSolver::checkShort(bool check_placed)
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Check short: {}");

  shorts_.clear();

  // Build the tree of every layer the net holds shapes on up front, a
  // layer without a tree has nothing for the objects below to short to
  short_check_trees_.clear();
  for (const auto& [layer, layer_shapes] : network_->getShapes()) {
    short_check_trees_.try_emplace(layer, network_->getShapeTree(layer));
  }

  if (!findShorts(check_placed)) {
    logger_->warn(utl::PSM,
                  44,
                  "Stopped checking {} after {} shorted shapes, the design "
                  "holds more than this reports.",
                  net_->getName(),
                  shorts_.size());
  }

  // the trees are only needed while the objects are walked
  short_check_trees_.clear();
  inst_pin_trees_.reset();

  return shorts_.empty();
}

bool IRSolver::checkShortBPinBox(odb::dbBPin* bpin, odb::dbBox* box)
{
  if (box->isVia()) {
    std::vector<odb::dbShape> via_boxes;
    box->getViaBoxes(via_boxes);
    for (const odb::dbShape& via_box : via_boxes) {
      odb::dbTechLayer* layer = via_box.getTechLayer();
      if (layer == nullptr) {
        // via box
        continue;
      }
      for (const auto& overlap :
           determineShortShapes(layer, via_box.getBox())) {
        if (!addShort(std::make_unique<IRShortBPin>(layer, overlap, bpin))) {
          return false;
        }
      }
    }

    return true;
  }

  odb::dbTechLayer* layer = box->getTechLayer();
  for (const auto& overlap : determineShortShapes(layer, box->getBox())) {
    if (!addShort(std::make_unique<IRShortBPin>(layer, overlap, bpin))) {
      return false;
    }
  }

  return true;
}

bool IRSolver::checkShortNetBox(odb::dbNet* net, odb::dbBox* box)
{
  if (box->isVia()) {
    std::vector<odb::dbShape> via_boxes;
    box->getViaBoxes(via_boxes);
    for (const odb::dbShape& via_box : via_boxes) {
      odb::dbTechLayer* layer = via_box.getTechLayer();
      if (layer == nullptr) {
        // via box
        continue;
      }
      for (const auto& overlap :
           determineShortShapes(layer, via_box.getBox())) {
        if (!addShort(std::make_unique<IRShortNet>(layer, overlap, net))) {
          return false;
        }
      }
    }

    return true;
  }

  odb::dbTechLayer* layer = box->getTechLayer();
  for (const auto& overlap : determineShortShapes(layer, box->getBox())) {
    if (!addShort(std::make_unique<IRShortNet>(layer, overlap, net))) {
      return false;
    }
  }

  return true;
}

bool IRSolver::checkShortNetShape(odb::dbNet* net, const odb::dbShape& shape)
{
  if (shape.isVia()) {
    std::vector<odb::dbShape> via_boxes;
    odb::dbShape::getViaBoxes(shape, via_boxes);
    for (const odb::dbShape& via_box : via_boxes) {
      odb::dbTechLayer* layer = via_box.getTechLayer();
      if (layer == nullptr) {
        // via box
        continue;
      }
      for (const auto& overlap :
           determineShortShapes(layer, via_box.getBox())) {
        if (!addShort(std::make_unique<IRShortNet>(layer, overlap, net))) {
          return false;
        }
      }
    }

    return true;
  }

  odb::dbTechLayer* layer = shape.getTechLayer();
  for (const auto& overlap : determineShortShapes(layer, shape.getBox())) {
    if (!addShort(std::make_unique<IRShortNet>(layer, overlap, net))) {
      return false;
    }
  }

  return true;
}

IRSolver::LayerPolygons IRSolver::getMasterTerms(odb::dbMTerm* mterm) const
{
  odb::PtrMap<odb::dbTechLayer, odb::geom::BoostPolygonSet> terms;
  for (odb::dbMPin* mpin : mterm->getMPins()) {
    for (odb::dbPolygon* pin : mpin->getPolygonGeometry()) {
      terms[pin->getTechLayer()].insert(
          odb::geom::toPolygonSet(pin->getPolygon()));
    }
    for (odb::dbBox* pin : mpin->getGeometry(false)) {
      if (pin->isVia()) {
        // a via has no layer of its own, expand it into the boxes it
        // holds on each layer
        std::vector<odb::dbShape> via_boxes;
        pin->getViaBoxes(via_boxes);
        for (const odb::dbShape& via_box : via_boxes) {
          odb::dbTechLayer* layer = via_box.getTechLayer();
          if (layer == nullptr) {
            // via box
            continue;
          }
          terms[layer].insert(odb::geom::toPolygonSet(via_box.getBox()));
        }
        continue;
      }
      terms[pin->getTechLayer()].insert(odb::geom::toPolygonSet(pin->getBox()));
    }
  }

  LayerPolygons mterms;
  for (auto& [layer, layer_term] : terms) {
    mterms[layer] = odb::geom::extractPolygons(layer_term);
  }

  return mterms;
}

IRSolver::LayerPolygons IRSolver::getMasterObstructions(
    odb::dbMaster* master) const
{
  odb::Rect boundary;
  master->getPlacementBoundary(boundary);

  using boost::polygon::operators::operator+;
  using boost::polygon::operators::operator-=;
  using boost::polygon::operators::operator&=;

  // Every obstruction of a layer goes into one set, so the shapes are
  // converted to boost once here and back to odb once at the end, with the
  // clip and the pin removal done on the set in between.
  odb::PtrMap<odb::dbTechLayer, odb::geom::BoostPolygonSet> obstructions;
  for (odb::dbPolygon* obs : master->getPolygonObstructions()) {
    obstructions[obs->getTechLayer()].insert(
        odb::geom::toPolygonSet(obs->getPolygon()));
  }
  for (odb::dbBox* obs : master->getObstructions(false)) {
    obstructions[obs->getTechLayer()].insert(
        odb::geom::toPolygonSet(obs->getBox()));
  }

  // Get the pins, bloated by one dbu so an obstruction does not come out of
  // the difference below ending flush with a pin and short on that edge
  // alone
  odb::PtrMap<odb::dbTechLayer, odb::geom::BoostPolygonSet> pins;
  for (odb::dbMTerm* mterm : master->getMTerms()) {
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbPolygon* geom : mpin->getPolygonGeometry()) {
        // bloating the set is the same as Polygon::bloat, without the trip
        // back into odb only to convert it here again
        pins[geom->getTechLayer()].insert(
            odb::geom::toPolygonSet(geom->getPolygon()) + 1);
      }
      for (odb::dbBox* geom : mpin->getGeometry(false)) {
        if (geom->isVia()) {
          // a via has no layer of its own, expand it into the boxes it
          // holds on each layer so its enclosures come out of the
          // obstructions too
          std::vector<odb::dbShape> via_boxes;
          geom->getViaBoxes(via_boxes);
          for (const odb::dbShape& via_box : via_boxes) {
            odb::dbTechLayer* layer = via_box.getTechLayer();
            if (layer == nullptr) {
              // via box
              continue;
            }
            odb::Rect pin;
            via_box.getBox().bloat(1, pin);
            pins[layer].insert(odb::geom::toPolygonSet(pin));
          }
          continue;
        }
        odb::Rect pin;
        geom->getBox().bloat(1, pin);
        pins[geom->getTechLayer()].insert(odb::geom::toPolygonSet(pin));
      }
    }
  }

  const odb::geom::BoostPolygonSet cell = odb::geom::toPolygonSet(boundary);

  LayerPolygons filtered_obstructions;
  for (auto& [layer, layer_obstructions] : obstructions) {
    // Obstructions are clipped to the cell, a master that claims metal
    // outside of its own area is claiming metal of whatever is placed next
    // to it. Pad cells do this to keep the router away from the ring they
    // abut into, which is not metal this instance holds.
    layer_obstructions &= cell;

    // Remove the pins from the obstructions, a master is allowed to cover
    // its own pins and those are checked as iterms of their own. The set
    // holds the union of every pin on the layer, so each pin comes out of
    // what the others left.
    const auto find_pins = pins.find(layer);
    if (find_pins != pins.end()) {
      layer_obstructions -= find_pins->second;
    }

    if (layer_obstructions.empty()) {
      continue;
    }

    filtered_obstructions[layer]
        = odb::geom::extractPolygons(layer_obstructions);
  }

  return filtered_obstructions;
}

odb::PtrMap<odb::dbTechLayer, IRSolver::InstPinTree>
IRSolver::buildInstPinTrees(const bool check_placed) const
{
  odb::PtrMap<odb::dbMTerm, LayerPolygons> master_terms;
  odb::PtrMap<odb::dbTechLayer, std::vector<std::pair<odb::Rect, InstPinShape>>>
      pins;
  for (odb::dbITerm* iterm : net_->getITerms()) {
    odb::dbInst* inst = iterm->getInst();
    const odb::dbPlacementStatus status = inst->getPlacementStatus();
    if (check_placed ? !status.isPlaced() : !status.isFixed()) {
      continue;
    }

    odb::dbMTerm* mterm = iterm->getMTerm();
    if (!master_terms.contains(mterm)) {
      master_terms[mterm] = getMasterTerms(mterm);
    }

    const odb::dbTransform xform = inst->getTransform();
    for (const auto& [layer, polygons] : master_terms[mterm]) {
      if (layer->getRoutingLevel() == 0) {
        continue;
      }
      for (odb::Polygon polygon : polygons) {
        xform.apply(polygon);
        pins[layer].emplace_back(
            polygon.getEnclosingRect(),
            InstPinShape{.inst = inst, .polygon = polygon});
      }
    }
  }

  odb::PtrMap<odb::dbTechLayer, InstPinTree> trees;
  for (const auto& [layer, layer_pins] : pins) {
    trees[layer] = InstPinTree(layer_pins.begin(), layer_pins.end());
  }
  return trees;
}

std::vector<odb::Polygon> IRSolver::removeAbuttedPins(
    odb::dbInst* inst,
    odb::dbTechLayer* layer,
    const odb::Polygon& overlap,
    const bool check_placed)
{
  using boost::polygon::operators::operator&=;
  using boost::polygon::operators::operator-=;

  if (!inst_pin_trees_) {
    inst_pin_trees_ = buildInstPinTrees(check_placed);
  }
  const auto find_tree = inst_pin_trees_->find(layer);
  if (find_tree == inst_pin_trees_->end()) {
    return {overlap};
  }

  odb::geom::BoostPolygonSet abutted;
  const InstPinTree& tree = find_tree->second;
  for (auto pin = tree.qbegin(
           boost::geometry::index::intersects(overlap.getEnclosingRect()));
       pin != tree.qend();
       pin++) {
    if (pin->second.inst != inst) {
      abutted.insert(odb::geom::toPolygonSet(pin->second.polygon));
    }
  }
  if (abutted.empty()) {
    return {overlap};
  }

  // Only a pin on the next routing layer shows where the rail of the instance
  // is. Wells are pins too and cover half of the cell, and a pin further up
  // can cover metal that has nothing to do with it. A pin without a net does
  // not count, it has to be connected for the rail to be on the net.
  odb::geom::BoostPolygonSet own_pins;
  const odb::dbTransform xform = inst->getTransform();
  for (odb::dbITerm* iterm : inst->getITerms()) {
    if (iterm->getNet() != net_) {
      continue;
    }
    for (const auto& [pin_layer, polygons] :
         getMasterTerms(iterm->getMTerm())) {
      if (pin_layer->getRoutingLevel() == 0
          || pin_layer->isBackside() != layer->isBackside()
          || std::abs(pin_layer->getRoutingLevel() - layer->getRoutingLevel())
                 != 1) {
        continue;
      }
      for (odb::Polygon polygon : polygons) {
        xform.apply(polygon);
        own_pins.insert(odb::geom::toPolygonSet(polygon));
      }
    }
  }

  abutted &= own_pins;
  odb::geom::BoostPolygonSet shorted = odb::geom::toPolygonSet(overlap);
  shorted -= abutted;
  return odb::geom::extractPolygons(shorted);
}

bool IRSolver::findShorts(bool check_placed)
{
  // Check nets
  for (odb::dbNet* net : getBlock()->getNets()) {
    if (net == net_) {
      continue;
    }

    for (odb::dbBTerm* bterm : net->getBTerms()) {
      for (odb::dbBPin* bpin : bterm->getBPins()) {
        if (check_placed) {
          if (!bpin->getPlacementStatus().isPlaced()) {
            continue;
          }
        } else {
          if (!bpin->getPlacementStatus().isFixed()) {
            continue;
          }
        }

        for (odb::dbBox* geom : bpin->getBoxes()) {
          // Check if the box intersects with any of the shapes in the power net
          if (!checkShortBPinBox(bpin, geom)) {
            return false;
          }
        }
      }
    }

    for (odb::dbSWire* swire : net->getSWires()) {
      for (odb::dbSBox* sbox : swire->getWires()) {
        // Check if the sbox intersects with any of the shapes in the power net
        if (sbox->getDirection() == odb::dbSBox::OCTILINEAR) {
          odb::dbTechLayer* layer = sbox->getTechLayer();
          for (const auto& overlap :
               determineShortShapes(layer, sbox->getOct())) {
            if (!addShort(std::make_unique<IRShortNet>(layer, overlap, net))) {
              return false;
            }
          }
        } else if (!checkShortNetBox(net, static_cast<odb::dbBox*>(sbox))) {
          return false;
        }
      }
    }

    odb::dbWire* wire = net->getWire();
    if (wire != nullptr) {
      odb::dbWireShapeItr itr;
      itr.begin(wire);
      odb::dbShape shape;
      while (itr.next(shape)) {
        // Check if the wire shape intersects with any of the shapes in the
        // power net, vias are expanded into the boxes of each layer
        if (!checkShortNetShape(net, shape)) {
          return false;
        }
      }
    }
  }

  // Check instances (honor floorplanning flag)
  odb::PtrMap<odb::dbMaster, LayerPolygons> master_obstructions;
  odb::PtrMap<odb::dbMTerm, LayerPolygons> master_terms;
  for (odb::dbInst* inst : getBlock()->getInsts()) {
    if (check_placed) {
      if (!inst->getPlacementStatus().isPlaced()) {
        continue;
      }
    } else {
      if (!inst->getPlacementStatus().isFixed()) {
        continue;
      }
    }

    odb::dbMaster* master = inst->getMaster();
    const odb::dbTransform xform = inst->getTransform();
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (iterm->getNet() == net_) {
        continue;
      }

      if (iterm->getNet() == nullptr
          && iterm->getSigType() == net_->getSigType()) {
        // A supply pin with no net that lands on a supply of the same type
        // is connected to it by abutment, the netlist just does not hold
        // that connection. Tap and filler cells are placed this way. A pin
        // of the other supply, or a signal pin, is still a short.
        continue;
      }

      odb::dbMTerm* mterm = iterm->getMTerm();
      if (master_terms.find(mterm) == master_terms.end()) {
        master_terms[mterm] = getMasterTerms(mterm);
      }
      const LayerPolygons& terms = master_terms[mterm];
      if (terms.empty()) {
        continue;
      }

      // Check if the iterm intersects with any of the shapes in the power net
      for (const auto& [layer, layer_terms] : terms) {
        for (const auto& layer_term : layer_terms) {
          odb::Polygon transformed_term = layer_term;
          xform.apply(transformed_term);

          for (const auto& overlap :
               determineShortShapes(layer, transformed_term)) {
            if (!addShort(
                    std::make_unique<IRShortITerm>(layer, overlap, iterm))) {
              return false;
            }
          }
        }
      }
    }

    // The obstructions only depend on the master, so they are held for the
    // next instance of it
    if (master_obstructions.find(master) == master_obstructions.end()) {
      master_obstructions[master] = getMasterObstructions(master);
    }
    const LayerPolygons& obstructions = master_obstructions[master];
    if (obstructions.empty()) {
      continue;
    }

    for (const auto& [layer, layer_obstructions] : obstructions) {
      for (const auto& obs : layer_obstructions) {
        odb::Polygon transformed_obs = obs;
        xform.apply(transformed_obs);
        for (const auto& overlap :
             determineShortShapes(layer, transformed_obs, true)) {
          for (const auto& shorted :
               removeAbuttedPins(inst, layer, overlap, check_placed)) {
            if (!addShort(
                    std::make_unique<IRShortInst>(layer, shorted, inst))) {
              return false;
            }
          }
        }
      }
    }
  }

  // check obs / blockages
  for (odb::dbObstruction* obs : getBlock()->getObstructions()) {
    // Check if the obstruction intersects with any of the shapes in the power
    // net
    if (obs->isExceptPGNetsObstruction() || obs->isSlotObstruction()
        || obs->isFillObstruction()) {
      continue;
    }
    odb::dbBox* box = obs->getBBox();
    odb::dbTechLayer* layer = box->getTechLayer();
    for (const auto& overlap : determineShortShapes(layer, box->getBox())) {
      if (!addShort(
              std::make_unique<IRShortObstruction>(layer, overlap, obs))) {
        return false;
      }
    }
  }

  // Check fill
  for (odb::dbFill* fill : getBlock()->getFills()) {
    // Check if the fill intersects with any of the shapes in the power net
    odb::Rect fill_rect;
    fill->getRect(fill_rect);
    for (const auto& overlap :
         determineShortShapes(fill->getTechLayer(), fill_rect)) {
      if (!addShort(std::make_unique<IRShortFill>(overlap, fill))) {
        return false;
      }
    }
  }

  return true;
}

void IRSolver::assertResistanceMap(sta::Scene* corner) const
{
  const auto required_layers = network_->getLayers();
  bool error = false;
  for (const auto& [layer, res] : getResistanceMap(corner)) {
    if (required_layers.find(layer) == required_layers.end()) {
      continue;
    }

    if (res == 0.0
        && (layer->getType() == odb::dbTechLayerType::CUT
            || layer->getType() == odb::dbTechLayerType::ROUTING)) {
      logger_->warn(utl::PSM, 20, "{} has zero resistance.", layer->getName());
      error = true;
    }
  }

  if (error) {
    logger_->error(utl::PSM, 21, "Resistance map constains invalid values.");
  }
}

namespace {

Connection::ResistanceMap getLayerResistanceMap(
    odb::dbNet* net,
    sta::Scene* corner,
    est::EstimateParasitics* estimate_parasitics,
    utl::Logger* logger)
{
  Connection::ResistanceMap resistance;

  odb::dbBlock* block = net->getBlock();
  const double dbus = block->getDbUnitsPerMicron();
  odb::dbTech* tech = block->getTech();

  for (auto* layer : tech->getLayers()) {
    Connection::Resistance res = 0.0;

    switch (layer->getType()) {
      case odb::dbTechLayerType::ROUTING: {
        double r_per_meter, cap_per_meter;
        estimate_parasitics->layerRC(layer, corner, r_per_meter, cap_per_meter);
        const double width_meter
            = static_cast<double>(layer->getWidth()) / dbus * 1e-6;
        res = r_per_meter * width_meter;
        break;
      }
      case odb::dbTechLayerType::CUT: {
        double cap;
        estimate_parasitics->layerRC(layer, corner, res, cap);
        break;
      }
      default:
        break;
    }

    debugPrint(logger,
               utl::PSM,
               "resistance",
               2,
               "Estimate parasitics resistance for {} = {}",
               layer->getName(),
               res);
    if (res == 0.0) {
      // Get database resistance
      res = layer->getResistance();
      debugPrint(logger,
                 utl::PSM,
                 "resistance",
                 2,
                 "Database resistance for {} = {}",
                 layer->getName(),
                 res);
    }

    resistance[layer] = res;
  }

  if (logger->debugCheck(utl::PSM, "resistance", 1)) {
    logger->report("Layer resistance:");
    for (const auto& [layer, res] : resistance) {
      if (layer->getRoutingLevel() == 0) {
        logger->report("  {}: {} Ohm per cut", layer->getName(), res);
      } else {
        logger->report("  {}: {} Ohm per square", layer->getName(), res);
      }
    }
  }

  return resistance;
}

}  // namespace

Connection::ResistanceMap IRSolver::getResistanceMap(sta::Scene* corner) const
{
  Connection::ResistanceMap resistance;
  for (odb::dbNet* net : network_->getNets()) {
    const auto local
        = getLayerResistanceMap(net, corner, estimate_parasitics_, logger_);
    resistance.insert(local.begin(), local.end());
  }
  // Read the resolved value from each connection so this also works when the
  // resistance comes from the PDK.
  if (network_->isAssembly()
      && logger_->debugCheck(utl::PSM, "resistance", 1)) {
    logger_->report("Inter-chip resistance:");
    for (const auto& connection : network_->getInterDieConnections()) {
      logger_->report("  {} Ohm", connection->getResistance(resistance));
    }
  }
  return resistance;
}

Connection::ConnectionMap<Connection::Conductance>
IRSolver::generateConductanceMap(sta::Scene* corner,
                                 const Connections& connections) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Generate conductance map: {}");

  const Connection::ResistanceMap resistance = getResistanceMap(corner);

  Connection::ConnectionMap<Connection::Conductance> conductance;
  for (const auto& conn : connections) {
    const auto res = conn->getResistance(resistance);
    conductance[conn.get()] = 1.0 / res;
  }

  return conductance;
}

IRSolver::Voltage IRSolver::generateSourceNodes(GeneratedSourceType source_type,
                                                const std::string& source_file,
                                                sta::Scene* corner,
                                                SourceNodes& sources) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Generate source nodes: {}");
  sources.clear();

  Voltage src_voltage = getNetVoltage(corner);
  if (!source_file.empty()) {
    src_voltage
        = generateSourceNodesFromSourceFile(source_file, corner, sources);
  } else {
    sources = generateSourceNodesFromBTerms();

    if (sources.empty()) {
      switch (source_type) {
        case GeneratedSourceType::kFull:
          sources = generateSourceNodesGenericFull();
          break;
        case GeneratedSourceType::kStraps:
          sources = generateSourceNodesGenericStraps();
          break;
        case GeneratedSourceType::kBumps:
          sources = generateSourceNodesGenericBumps();
          break;
      }
    }
  }
  if (gui_) {
    gui_->setSources(sources);
  }

  if (logger_->debugCheck(utl::PSM, "solve", 3)) {
    logger_->report("Source nodes: {}", sources.size());
  }

  if (sources.empty()) {
    logger_->error(utl::PSM, 70, "Unable to map source nodes into power grid");
  }

  return src_voltage;
}

SourceNodes IRSolver::generateSourceNodesFromBTerms() const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Generate source nodes from bterms: {}");

  SourceNodes src_nodes;

  for (Node* root_node : network_->getBPinShapeNodes()) {
    src_nodes.push_back(std::make_unique<SourceNode>(root_node));
  }

  return src_nodes;
}

SourceNodes IRSolver::generateSourceNodesGenericFull() const
{
  SourceNodes src_nodes;

  logger_->info(utl::PSM,
                71,
                "Using all nodes on {} as sources.",
                network_->getTopLayer()->getName());
  for (const auto& root_node : network_->getTopLayerNodes()) {
    src_nodes.push_back(std::make_unique<SourceNode>(root_node.get()));
  }

  return src_nodes;
}

SourceNodes IRSolver::generateSourceNodesGenericStraps() const
{
  odb::dbTechLayer* top_layer = network_->getTopLayer();
  // The connect layer is the routing layer immediately outside the source
  // layer, it sets the pitch and width of the generated strap pattern.
  // Backside layers are declared outermost-first, so their routing level
  // grows toward the substrate and the layer outside this one is at
  // level - 1 rather than level + 1.
  const int connect_level
      = top_layer->getRoutingLevel() + (top_layer->isBackside() ? -1 : 1);
  // Routing levels are 1-based, a level of 0 would match the non-routing
  // layers rather than miss.
  odb::dbTechLayer* connect_layer
      = connect_level > 0 ? getTech()->findRoutingLayer(connect_level)
                          : nullptr;
  if (connect_layer == nullptr) {
    connect_layer = top_layer;
  }
  const int pitch = generated_source_settings_.strap_track_pitch
                    * connect_layer->getPitch();
  if (pitch <= 0) {
    logger_->error(utl::PSM, 76, "Invalid pitch for strap generation.");
  }
  const int offset = pitch / 2;
  const int width = connect_layer->getWidth();

  const double dbus = getBlock()->getDbUnitsPerMicron();
  // The sources land on the top layer, connect_layer only sets the pitch
  // and width of the pattern, so name both.
  logger_->info(utl::PSM,
                72,
                "Using strap pattern on {} with {} pitch {:.4f}um and offset "
                "{:.4f}um.",
                top_layer->getName(),
                connect_layer->getName(),
                pitch / dbus,
                offset / dbus);

  const odb::Rect core_area = getBlock()->getCoreArea();
  const odb::Rect die_area = getBlock()->getDieArea();
  std::set<odb::Rect> straps;
  if (top_layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL) {
    for (int x_low = core_area.xMin() + offset; x_low < core_area.xMax();
         x_low += pitch) {
      straps.emplace(x_low, die_area.yMin(), x_low + width, die_area.yMax());
    }
  } else {
    for (int y_low = core_area.yMin() + offset; y_low < core_area.yMax();
         y_low += pitch) {
      straps.emplace(die_area.xMin(), y_low, die_area.xMax(), y_low + width);
    }
  }

  if (straps.empty()) {
    const odb::Point center_shift(core_area.xCenter() - width / 2,
                                  core_area.yCenter() - width / 2);
    if (top_layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL) {
      straps.emplace(center_shift.x(),
                     die_area.yMin(),
                     center_shift.x() + width,
                     die_area.yMax());
    } else {
      straps.emplace(die_area.xMin(),
                     center_shift.y(),
                     die_area.xMax(),
                     center_shift.y() + width);
    }
  }

  return generateSourceNodesFromShapes(straps);
}

SourceNodes IRSolver::generateSourceNodesGenericBumps() const
{
  const double dbus = getBlock()->getDbUnitsPerMicron();

  const int dx = generated_source_settings_.bump_dx * dbus;
  const int dy = generated_source_settings_.bump_dy * dbus;
  const int size = generated_source_settings_.bump_size * dbus;

  logger_->info(utl::PSM,
                73,
                "Using bump pattern on {} with x-pitch {:.4f}um, y-pitch "
                "{:.4f}um, and size {:.4f}um with a reduction factor of {}x.",
                network_->getTopLayer()->getName(),
                dx / dbus,
                dy / dbus,
                size / dbus,
                generated_source_settings_.bump_interval);

  const odb::Rect die_area = getBlock()->getDieArea();
  std::set<odb::Rect> bumps;
  int row_count = 0;
  for (int x = die_area.xMin() + dx / 2; x < die_area.xMax(); x += dx) {
    const int col_offset = row_count % generated_source_settings_.bump_interval;
    int col_count = 0;
    for (int y = die_area.yMin() + dy / 2; y < die_area.yMax(); y += dy) {
      if ((col_offset + col_count) % generated_source_settings_.bump_interval
          == 0) {
        bumps.emplace(x - size / 2, y - size / 2, x + size / 2, y + size / 2);
      }
      col_count++;
    }
    row_count++;
  }

  if (bumps.empty()) {
    const odb::Point die_center = die_area.center();
    bumps.emplace(die_center.x() - size / 2,
                  die_center.y() - size / 2,
                  die_center.x() + size / 2,
                  die_center.y() + size / 2);
  }

  return generateSourceNodesFromShapes(bumps);
}

SourceNodes IRSolver::generateSourceNodesFromShapes(
    const std::set<odb::Rect>& shapes) const
{
  return generateSourceNodesFromShapes(network_.get(), shapes);
}

SourceNodes IRSolver::generateSourceNodesFromShapes(
    IRNetwork* network,
    const std::set<odb::Rect>& shapes) const
{
  std::set<odb::Rect> intersect_shapes;
  const auto& top_shapes = network->getShapes().at(network->getTopLayer());
  for (const auto& shape : shapes) {
    bool used = false;
    for (const auto& top_shape : top_shapes) {
      if (shape.intersects(top_shape->getShape())) {
        used = true;
        intersect_shapes.insert(shape.intersect(top_shape->getShape()));
      }
    }
    if (!used) {
      intersect_shapes.insert(shape);
    }
  }

  std::map<odb::Point, SourceNodes> source_nodes;
  const double dbus = network->getNet()->getBlock()->getDbUnitsPerMicron();

  const auto top_nodes = network->getTopLayerNodeTree();
  for (const auto& shape : intersect_shapes) {
    debugPrint(
        logger_,
        utl::PSM,
        "solve",
        3,
        "Searching for source nodes in ({:.4f}, {:.4f}) - ({:.4f}, {:.4f})",
        shape.xMin() / dbus,
        shape.yMin() / dbus,
        shape.xMax() / dbus,
        shape.yMax() / dbus);
    bool found = false;
    for (auto itr = top_nodes.qbegin(boost::geometry::index::intersects(shape));
         itr != top_nodes.qend();
         itr++) {
      source_nodes[(*itr)->getPoint()].push_back(
          std::make_unique<SourceNode>(*itr));
      found = true;
    }

    if (!found) {
      // Since the shape didn't intersect anything, we need to pick the nearest
      // node
      std::vector<Node*> returned_nodes;
      top_nodes.query(boost::geometry::index::nearest(shape.center(), 1),
                      std::back_inserter(returned_nodes));

      for (Node* node : returned_nodes) {
        source_nodes[node->getPoint()].push_back(
            std::make_unique<SourceNode>(node));
      }
    }
  }

  SourceNodes src_nodes;
  src_nodes.reserve(source_nodes.size());
  for (auto& [pt, nodes] : source_nodes) {
    // ensure nodes are unique
    src_nodes.push_back(std::move(nodes[0]));
  }

  if (gui_ && network == network_.get()) {
    gui_->setSourceShapes(network->getTopLayer(), shapes);
  }

  return src_nodes;
}

IRSolver::Voltage IRSolver::generateSourceNodesFromSourceFile(
    const std::string& source_file,
    sta::Scene* corner,
    SourceNodes& sources) const
{
  const utl::DebugScopedTimer timer(
      logger_,
      utl::PSM,
      "timer",
      1,
      "Generate source nodes from voltage source file: {}");

  sources.clear();

  struct Record
  {
    int x = 0.0;
    int y = 0.0;
    int size = 0.0;
    Voltage voltage = 0.0;
  };

  std::ifstream vsrc = openSourceFile(source_file, logger_);

  std::vector<Record> source_info;

  const int dbus = getBlock()->getDbUnitsPerMicron();
  std::string line;
  // Iterate through each line and split the content using delimiter
  while (std::getline(vsrc, line)) {
    std::stringstream line_stream(line);
    std::string value;

    double x = 0.0;
    double y = 0.0;
    double size = 0.0;
    Voltage voltage = 0.0;

    for (int i = 0; i < 4; ++i) {
      if (line_stream.eof()) {
        logger_->error(
            utl::PSM, 75, "Expected four values on line: \"{}\"", line);
      }
      std::getline(line_stream, value, ',');
      if (i == 0) {
        x = std::stod(value);
      } else if (i == 1) {
        y = std::stod(value);
      } else if (i == 2) {
        size = std::stod(value);
      } else {
        voltage = std::stof(value);
      }
    }

    source_info.emplace_back(Record{static_cast<int>(dbus * x),
                                    static_cast<int>(dbus * y),
                                    static_cast<int>(dbus * size),
                                    voltage});
  }

  const Voltage src_voltage = source_info.begin()->voltage;
  for (const auto& info : source_info) {
    if (src_voltage != info.voltage) {
      logger_->error(utl::PSM, 80, "Source voltage cannot be different");
    }
  }

  std::set<odb::Rect> source_shapes;

  for (const auto& info : source_info) {
    const odb::Rect check_area(info.x - info.size / 2,
                               info.y - info.size / 2,
                               info.x + info.size / 2,
                               info.y + info.size / 2);
    source_shapes.insert(check_area);
  }

  sources = generateSourceNodesFromShapes(source_shapes);

  return src_voltage;
}

void IRSolver::addAssemblyVoltageSourcesFromFile(const std::string& source_file)
{
  const auto source_info = readAssemblySourceLocations(source_file, logger_);
  const auto chiplet_nets = network_->getChipletNets();
  for (const auto& info : source_info) {
    const auto chiplet
        = std::ranges::find_if(chiplet_nets, [&info](const auto& chiplet_net) {
            return chiplet_net.first->getName() == info.chiplet;
          });
    if (chiplet == chiplet_nets.end()) {
      logger_->error(
          utl::PSM, 125, "Cannot find source chiplet {}.", info.chiplet);
    }
    IRNetwork* local_network = network_->getChipletNetwork(chiplet->first);
    const int dbus = local_network->getNet()->getBlock()->getDbUnitsPerMicron();
    const int x = dbus * info.x;
    const int y = dbus * info.y;
    const int size = dbus * info.size;
    const std::set<odb::Rect> source_shapes{
        odb::Rect(x - size / 2, y - size / 2, x + size / 2, y + size / 2)};
    auto sources = generateSourceNodesFromShapes(local_network, source_shapes);
    for (const auto& source : sources) {
      assembly_->voltage_sources.push_back({source->getSource(), info.voltage});
    }
  }
  assembly_->voltage_vector.resize(0);
}

bool IRSolver::buildSourceMap(std::map<std::size_t, Voltage>& sources) const
{
  sources.clear();
  for (const AssemblyData::VoltageSource& source : assembly_->voltage_sources) {
    if (!std::isfinite(source.voltage)
        || source.voltage != assembly_->voltage_sources.front().voltage) {
      return false;
    }
    if (source.node == nullptr) {
      return false;
    }
    sources.emplace(assembly_->node_index.at(source.node), source.voltage);
  }
  return !sources.empty();
}

namespace {

odb::PtrMap<odb::dbInst, IRSolver::Power> mapInstanceCurrents(
    const odb::PtrMap<odb::dbInst, Node::NodeSet>& inst_nodes,
    const odb::PtrMap<odb::dbInst, Power>& powers,
    Voltage power_voltage,
    ValueNodeMap<Current>& currents)
{
  odb::PtrMap<odb::dbInst, Power> instance_powers;
  for (const auto& [inst, power] : powers) {
    auto find_inst = inst_nodes.find(inst);
    if (find_inst == inst_nodes.end()) {
      continue;
    }
    instance_powers[inst] = power;
    const Current current = power / power_voltage;
    const auto& nodes = find_inst->second;
    for (auto* node : nodes) {
      currents[node] += current / nodes.size();
    }
  }
  return instance_powers;
}

}  // namespace

IRSolver::Power IRSolver::buildNodeCurrentMap(
    sta::Scene* corner,
    ValueNodeMap<Current>& currents) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Build node/current map: {}");
  // Build power map
  odb::PtrMap<odb::dbInst, Power> instance_powers;
  const auto inst_nodes = network_->getInstanceNodeMapping();
  const Voltage power_voltage = getPowerNetVoltage(corner);
  if (power_voltage == 0) {
    logger_->error(utl::PSM, 74, "Unable to determine voltage for power nets.");
  }
  for (const auto& [inst, power] : getInstancePower(corner)) {
    auto find_inst = inst_nodes.find(inst);
    if (find_inst == inst_nodes.end()) {
      continue;
    }
    instance_powers[inst] = power;
    const Current current = power / power_voltage;
    const auto& nodes = find_inst->second;
    for (auto* node : nodes) {
      currents[node] += current / nodes.size();
    }
  }

  for (const auto& [inst, powers] : user_powers_) {
    auto find_inst = inst_nodes.find(inst);
    if (find_inst == inst_nodes.end()) {
      continue;
    }

    auto find_power = powers.find(corner);
    if (find_power == powers.end()) {
      find_power = powers.find(nullptr);
    }

    if (find_power == powers.end()) {
      continue;
    }

    instance_powers[inst] = find_power->second;
    const Current current = find_power->second / power_voltage;
    const auto& nodes = find_inst->second;
    for (auto* node : nodes) {
      currents[node] += current / nodes.size();
    }
  }

  Power total_power = 0.0;
  for (const auto& [inst, power] : instance_powers) {
    total_power += power;
  }
  return total_power;
}

std::map<Node*, Connection::ConnectionSet> IRSolver::getNodeConnectionMap(
    const Connection::ConnectionMap<Connection::Conductance>& conductance) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Build node/connection mapping: {}");

  std::map<Node*, Connection::ConnectionSet> node_connections;
  for (const auto& [connection, cond] : conductance) {
    Node* node0 = connection->getNode0();
    Node* node1 = connection->getNode1();

    node_connections[node0].insert(connection);
    node_connections[node1].insert(connection);
  }

  return node_connections;
}

std::map<Node*, std::size_t> IRSolver::assignNodeIDs(const Node::NodeSet& nodes,
                                                     std::size_t start) const
{
  std::size_t idx = start;
  std::map<Node*, std::size_t> node_index;
  for (auto* node : nodes) {
    node_index[node] = idx++;
  }
  return node_index;
}

std::map<Node*, std::size_t> IRSolver::assignNodeIDs(const SourceNodes& nodes,
                                                     std::size_t start) const
{
  Node::NodeSet node_set;
  for (const auto& node : nodes) {
    node_set.insert(node.get());
  }
  return assignNodeIDs(node_set, start);
}

void IRSolver::buildCondMatrixAndVoltages(
    bool is_ground,
    const std::map<Node*, Connection::ConnectionSet>& node_connections,
    const ValueNodeMap<Current>& currents,
    const Connection::ConnectionMap<Connection::Conductance>& conductance,
    const std::map<Node*, std::size_t>& node_index,
    ConductanceMatrix& g_matrix,
    Eigen::VectorXd& j_vector) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Build G and J: {}");

  const bool print_progress = logger_->debugCheck(utl::PSM, "progress", 1);
  std::size_t count = 0;
  std::vector<ConductanceTriplet> cond_values;
  for (const auto& [node, connections] : node_connections) {
    const std::size_t node_idx = node_index.at(node);

    auto find_node = currents.find(node);
    if (find_node == currents.end()) {
      j_vector[node_idx] = 0;
    } else {
      j_vector[node_idx] = find_node->second;
    }

    Connection::Conductance node_cond = 0.0;
    for (auto* conn : connections) {
      Node* other = conn->getOtherNode(node);
      const std::size_t other_idx = node_index.at(other);

      const Connection::Conductance cond = conductance.at(conn);
      node_cond += cond;

      cond_values.emplace_back(node_idx, other_idx, -cond);
    }
    cond_values.emplace_back(node_idx, node_idx, node_cond);
    if (print_progress && count % 1000 == 0) {
      logger_->report(
          "Processed nodes: {} of {}", count, node_connections.size());
    }
    count++;
  }
  g_matrix.setFromTriplets(cond_values.begin(), cond_values.end());
  if (!is_ground) {
    for (auto& j : j_vector) {
      j = -j;
    }
  }
  cond_values.clear();
}

void IRSolver::addSourcesToMatrixAndVoltages(
    Voltage src_voltage,
    const SourceNodes& sources,
    const std::map<Node*, std::size_t>& node_index,
    ConductanceMatrix& g_matrix,
    Eigen::VectorXd& j_vector) const
{
  // Attach sources as current sources through a 1 ohm resistor
  const Connection::Resistance src_res = 1.0;
  const Connection::Conductance src_cond = 1.0 / src_res;

  for (const auto& src_node : sources) {
    const std::size_t idx = node_index.at(src_node.get());

    j_vector[idx] = src_voltage / src_res;

    Node* real_node = src_node->getSource();

    const std::size_t real_node_idx = node_index.at(real_node);

    debugPrint(logger_,
               utl::PSM,
               "solve",
               2,
               "Adding source node {} to {}",
               idx,
               real_node_idx);

    g_matrix.insert(idx, real_node_idx) = src_cond;
    g_matrix.insert(real_node_idx, idx) = src_cond;
  }
}

void IRSolver::addAssemblyLoads(odb::dbNet* net,
                                const odb::PtrMap<odb::dbInst, float>& powers,
                                Voltage power_voltage)
{
  if (!std::isfinite(power_voltage) || power_voltage <= 0.0) {
    logger_->error(
        utl::PSM,
        147,
        "Loads on {} require a positive and finite supply voltage: {}.",
        net->getName(),
        power_voltage);
  }
  const double sign = net->getSigType() == odb::dbSigType::GROUND ? 1.0 : -1.0;
  const auto inst_nodes = network_->getInstanceNodeMapping(net);
  ValueNodeMap<Current> currents;
  const auto instance_powers
      = mapInstanceCurrents(inst_nodes, powers, power_voltage, currents);
  for (const auto& [inst, power] : instance_powers) {
    assembly_->total_power += power;
    for (Node* node : inst_nodes.at(inst)) {
      assembly_->sta_currents[node] = sign * currents.at(node);
    }
  }
  assembly_->nominal_voltages[net] = power_voltage;
  assembly_->voltage_vector.resize(0);
}

namespace {

void buildCondMatrixAndVoltages(bool negate_currents,
                                const NodeConductances& node_connections,
                                const ValueNodeMap<Current>& currents,
                                const std::map<Node*, std::size_t>& node_index,
                                ConductanceMatrix& g_matrix,
                                Eigen::VectorXd& j_vector,
                                utl::Logger* logger)
{
  const utl::DebugScopedTimer timer(
      logger, utl::PSM, "timer", 1, "Build G and J: {}");

  const bool print_progress = logger->debugCheck(utl::PSM, "progress", 1);
  std::size_t count = 0;
  std::vector<ConductanceTriplet> cond_values;
  for (const auto& [node, connections] : node_connections) {
    const std::size_t node_idx = node_index.at(node);

    auto find_node = currents.find(node);
    if (find_node == currents.end()) {
      j_vector[node_idx] = 0;
    } else {
      j_vector[node_idx] = find_node->second;
    }

    Connection::Conductance node_cond = 0.0;
    for (const auto& [conn, cond] : connections) {
      Node* other = conn->getOtherNode(node);
      const std::size_t other_idx = node_index.at(other);

      node_cond += cond;

      cond_values.emplace_back(node_idx, other_idx, -cond);
    }
    cond_values.emplace_back(node_idx, node_idx, node_cond);
    if (print_progress && count % 1000 == 0) {
      logger->report(
          "Processed nodes: {} of {}", count, node_connections.size());
    }
    count++;
  }
  g_matrix.setFromTriplets(cond_values.begin(), cond_values.end());
  if (negate_currents) {
    for (auto& j : j_vector) {
      j = -j;
    }
  }
  cond_values.clear();
}

void buildLinearSystem(const std::vector<Node*>& nodes,
                       const std::vector<Connection*>& connections,
                       const Connection::ResistanceMap& resistance,
                       const ValueNodeMap<IRSolver::Current>& currents,
                       bool negate_currents,
                       std::map<Node*, std::size_t>& node_index,
                       ConductanceMatrix& g_matrix,
                       CurrentVector& j_vector,
                       utl::Logger* logger)
{
  node_index.clear();
  std::size_t index = 0;
  for (Node* node : nodes) {
    node_index[node] = index++;
  }

  NodeConductances node_connections;
  for (Connection* connection : connections) {
    const Connection::Conductance conductance
        = 1.0 / connection->getResistance(resistance);
    node_connections[connection->getNode0()].emplace_back(connection,
                                                          conductance);
    node_connections[connection->getNode1()].emplace_back(connection,
                                                          conductance);
  }

  g_matrix.resize(node_index.size(), node_index.size());
  j_vector = CurrentVector::Zero(node_index.size());
  buildCondMatrixAndVoltages(negate_currents,
                             node_connections,
                             currents,
                             node_index,
                             g_matrix,
                             j_vector,
                             logger);
}

}  // namespace

namespace {

void dumpVector(const Eigen::VectorXd& vector,
                const std::string& name,
                utl::Logger* logger)
{
  const std::string report_file = fmt::format("psm_{}.txt", name);
  std::ofstream report(report_file);
  if (!report) {
    logger->report("Failed to open {} for {}", report_file, name);
    return;
  }
  for (std::size_t i = 0; i < vector.size(); i++) {
    report << fmt::format("{}[{}] = {:.15e}", name, i, vector[i]) << '\n';
  }
}

void dumpMatrix(const ConductanceMatrix& matrix,
                const std::string& name,
                utl::Logger* logger)
{
  const std::string report_file = fmt::format("psm_{}.txt", name);
  std::ofstream report(report_file);
  if (!report) {
    logger->report("Failed to open {} for {}", report_file, name);
    return;
  }
  for (int k = 0; k < matrix.outerSize(); k++) {
    for (ConductanceMatrix::InnerIterator it(matrix, k); it; ++it) {
      report << fmt::format(
          "{}[{}, {}] = {:.15e}", name, it.col(), it.row(), it.value())
             << '\n';
    }
  }
}

}  // namespace

namespace {

VoltageVector solve(ConductanceMatrix& g_matrix,
                    const Eigen::VectorXd& j_vector,
                    utl::Logger* logger,
                    const std::map<Node*, std::size_t>& node_index,
                    IRNetwork* debug_network)
{
  // NOLINTNEXTLINE(misc-include-cleaner)
  Eigen::SparseLU<ConductanceMatrix> eigen_solver;

  debugPrint(logger, utl::PSM, "solve", 1, "Factorizing the G matrix");
  eigen_solver.compute(g_matrix);
  if (eigen_solver.info() != Eigen::ComputationInfo::Success) {
    // decomposition failed
    if (logger->debugCheck(utl::PSM, "dump", 1)) {
      if (debug_network != nullptr) {
        debug_network->dumpNodes(node_index);
      }
      dumpMatrix(g_matrix, "G", logger);
      dumpVector(j_vector, "J", logger);
    }
    logger->error(
        utl::PSM,
        168,
        "LU factorization of the G matrix failed. SparseLU solver message: "
        "{}.",
        eigen_solver.lastErrorMessage());
  }

  debugPrint(logger, utl::PSM, "solve", 1, "Solving system of equations GV=J");
  const Eigen::VectorXd v_vector = eigen_solver.solve(j_vector);
  if (eigen_solver.info() != Eigen::ComputationInfo::Success) {
    // solving failed
    if (logger->debugCheck(utl::PSM, "dump", 1)) {
      if (debug_network != nullptr) {
        debug_network->dumpNodes(node_index);
      }
      dumpMatrix(g_matrix, "G", logger);
      dumpVector(j_vector, "J", logger);
    }
    logger->error(utl::PSM, 169, "Solving V = inv(G)*J failed.");
  }
  debugPrint(logger,
             utl::PSM,
             "solve",
             1,
             "Solving system of equations GV=J complete");

  if (logger->debugCheck(utl::PSM, "dump", 2)) {
    if (debug_network != nullptr) {
      debug_network->dumpNodes(node_index);
    }
    dumpMatrix(g_matrix, "G", logger);
    dumpVector(j_vector, "J", logger);
    dumpVector(v_vector, "V", logger);
  }
  return v_vector;
}

}  // namespace

namespace {

void addSourcesToMatrixAndVoltages(const std::vector<MatrixSource>& sources,
                                   ConductanceMatrix& g_matrix,
                                   Eigen::VectorXd& j_vector,
                                   utl::Logger* logger)
{
  // Add an auxiliary current unknown and a fixed-voltage equation per source.
  const Connection::Resistance src_res = 1.0;
  const Connection::Conductance src_cond = 1.0 / src_res;

  for (const auto& source : sources) {
    const std::size_t idx = source.source_index;

    j_vector[idx] = source.voltage / src_res;

    const std::size_t real_node_idx = source.node_index;

    debugPrint(logger,
               utl::PSM,
               "solve",
               2,
               "Adding source node {} to {}",
               idx,
               real_node_idx);

    g_matrix.insert(idx, real_node_idx) = src_cond;
    g_matrix.insert(real_node_idx, idx) = src_cond;
  }
}

VoltageVector solveLinearSystem(const ConductanceMatrix& g_matrix,
                                const CurrentVector& j_vector,
                                const std::map<Node*, std::size_t>& node_index,
                                const std::vector<FixedVoltageSource>& sources,
                                utl::Logger* logger,
                                IRNetwork* debug_network)
{
  const std::size_t node_count = node_index.size();
  const std::size_t matrix_size = node_count + sources.size();

  ConductanceMatrix matrix = g_matrix;
  matrix.conservativeResize(matrix_size, matrix_size);
  CurrentVector currents = CurrentVector::Zero(matrix_size);
  currents.head(node_count) = j_vector;

  std::vector<MatrixSource> matrix_sources;
  matrix_sources.reserve(sources.size());
  for (const FixedVoltageSource& source : sources) {
    matrix_sources.push_back({node_count + matrix_sources.size(),
                              source.node_index,
                              source.voltage});
  }
  addSourcesToMatrixAndVoltages(matrix_sources, matrix, currents, logger);

  return solve(matrix, currents, logger, node_index, debug_network)
      .head(node_count);
}

}  // namespace

void IRSolver::solve(sta::Scene* corner,
                     GeneratedSourceType source_type,
                     const std::string& source_file)
{
  const utl::DebugScopedTimer timer(logger_, utl::PSM, "timer", 1, "Solve: {}");

  if (network_->isAssembly()) {
    solveAssembly(corner, source_file);
    return;
  }

  if (network_->isFloorplanningOnly()) {
    network_->setFloorplanning(false);
    network_->construct();
  }

  // Reset; the previous solution voltage must not feed the source voltage
  clearSolution(corner);

  if (!network_->hasNodes()) {
    return;
  }

  assertResistanceMap(corner);

  auto& voltages = voltages_[corner];
  auto& currents = currents_[corner];

  // Build source map
  SourceNodes real_src_nodes;
  Voltage src_voltage
      = generateSourceNodes(source_type, source_file, corner, real_src_nodes);

  SourceNodes src_nodes;
  Connections src_conns;
  // If resistance is set, add connection from source nodes to new source and
  // connect
  if (generated_source_settings_.resistance > 0) {
    src_nodes.reserve(real_src_nodes.size());
    src_conns.reserve(real_src_nodes.size());
    for (const auto& real_src_node : real_src_nodes) {
      src_conns.push_back(std::make_unique<FixedResistanceConnection>(
          real_src_node->getSource(),
          real_src_node.get(),
          generated_source_settings_.resistance));
      src_nodes.push_back(std::make_unique<SourceNode>(real_src_node.get()));
    }
  } else {
    src_nodes = std::move(real_src_nodes);
    real_src_nodes.clear();
  }

  // Build conductance map
  Connection::ConnectionMap<Connection::Conductance> conductance
      = generateConductanceMap(corner, network_->getConnections());
  debugPrint(logger_,
             utl::PSM,
             "stats",
             1,
             "Connections in conductance map: {}",
             conductance.size());

  if (logger_->debugCheck(utl::PSM, "dump", 2)) {
    dumpConductance(conductance, "cond");
  }

  std::map<Node*, Connection::ConnectionSet> node_connections
      = getNodeConnectionMap(conductance);
  Node::NodeSet all_nodes;
  for (const auto& [node, conns] : node_connections) {
    all_nodes.insert(node);
  }

  // Add source conductance
  if (!src_conns.empty()) {
    const auto src_conductance = generateConductanceMap(corner, src_conns);
    for (const auto& [conn, cond] : src_conductance) {
      conductance[conn] = cond;
    }
    for (const auto& [node, conns] : getNodeConnectionMap(src_conductance)) {
      node_connections[node].insert(conns.begin(), conns.end());
    }
  }

  const Power total_power = buildNodeCurrentMap(corner, currents);

  // Solve
  // create vector of nodes
  std::map<Node*, std::size_t> node_index = assignNodeIDs(all_nodes);
  const std::map<Node*, std::size_t> real_node_index = node_index;
  for (const auto& [node, id] :
       assignNodeIDs(real_src_nodes, node_index.size())) {
    node_index[node] = id;
  }
  for (const auto& [node, id] : assignNodeIDs(src_nodes, node_index.size())) {
    node_index[node] = id;
  }

  const std::size_t num_nodes = node_index.size();

  debugPrint(logger_,
             utl::PSM,
             "stats",
             1,
             "Nodes in all nodes: {}",
             all_nodes.size());
  debugPrint(logger_, utl::PSM, "stats", 1, "Nodes in matrix: {}", num_nodes);

  // create sparse matrix and vector
  ConductanceMatrix g_matrix(num_nodes, num_nodes);
  Eigen::VectorXd j_vector(num_nodes);

  // Build G and J
  buildCondMatrixAndVoltages(src_voltage == 0.0,
                             node_connections,
                             currents,
                             conductance,
                             node_index,
                             g_matrix,
                             j_vector);
  addSourcesToMatrixAndVoltages(
      src_voltage, src_nodes, node_index, g_matrix, j_vector);

  // NOLINTNEXTLINE(misc-include-cleaner)
  Eigen::SparseLU<ConductanceMatrix> eigen_solver;

  debugPrint(logger_, utl::PSM, "solve", 1, "Factorizing the G matrix");
  eigen_solver.compute(g_matrix);
  if (eigen_solver.info() != Eigen::ComputationInfo::Success) {
    // decomposition failed
    if (logger_->debugCheck(utl::PSM, "dump", 1)) {
      network_->dumpNodes(node_index);
      dumpMatrix(g_matrix, "G");
      dumpVector(j_vector, "J");
    }
    logger_->error(
        utl::PSM,
        10,
        "LU factorization of the G Matrix failed. SparseLU solver message: {}.",
        eigen_solver.lastErrorMessage());
  }

  debugPrint(logger_, utl::PSM, "solve", 1, "Solving system of equations GV=J");
  const Eigen::VectorXd v_vector = eigen_solver.solve(j_vector);
  if (eigen_solver.info() != Eigen::ComputationInfo::Success) {
    // solving failed
    if (logger_->debugCheck(utl::PSM, "dump", 1)) {
      network_->dumpNodes(node_index);
      dumpMatrix(g_matrix, "G");
      dumpVector(j_vector, "J");
    }
    logger_->error(utl::PSM, 12, "Solving V = inv(G)*J failed.");
  }
  debugPrint(logger_,
             utl::PSM,
             "solve",
             1,
             "Solving system of equations GV=J complete");

  if (logger_->debugCheck(utl::PSM, "dump", 2)) {
    network_->dumpNodes(node_index);
    dumpMatrix(g_matrix, "G");
    dumpVector(j_vector, "J");
    dumpVector(v_vector, "V");
  }
  for (const auto& [node, node_idx] : real_node_index) {
    voltages[node] = v_vector[node_idx];
  }
  solution_voltages_[corner] = src_voltage;
  solution_power_[corner] = total_power;
}

odb::PtrMap<odb::dbInst, IRSolver::Power> IRSolver::getInstancePower(
    sta::Scene* corner) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "Power calculation: {}");

  odb::PtrMap<odb::dbInst, IRSolver::Power> inst_power;

  sta::dbNetwork* network = sta_->getDbNetwork();
  std::unique_ptr<sta::LeafInstanceIterator> inst_iter(
      network->leafInstanceIterator());
  while (inst_iter->hasNext()) {
    sta::Instance* inst = inst_iter->next();
    odb::dbInst* db_inst = network->staToDb(inst);

    sta::LibertyCell* cell = network->libertyCell(inst);
    if (cell != nullptr) {
      const sta::PowerResult power = sta_->power(inst, corner);

      inst_power[db_inst] = power.total();
      debugPrint(logger_,
                 utl::PSM,
                 "power",
                 1,
                 "Power of instance {} is {}",
                 db_inst->getName(),
                 power.total());
    }
  }

  return inst_power;
}

std::optional<IRSolver::Voltage> IRSolver::getSDCVoltage(sta::Scene* corner,
                                                         odb::dbNet* net) const
{
  const auto max = sta::MinMax::max();
  const sta::dbNetwork* network = sta_->getDbNetwork();

  sta::Sdc* sdc = corner->sdc();
  bool exists;
  float sdc_voltage;
  sdc->voltage(network->dbToSta(net), max, sdc_voltage, exists);
  if (exists) {
    return sdc_voltage;
  }

  sdc->voltage(max, sdc_voltage, exists);
  if (exists) {
    return sdc_voltage;
  }

  return {};
}

std::optional<IRSolver::Voltage> IRSolver::getPVTVoltage(
    sta::Scene* corner) const
{
  const auto max = sta::MinMax::max();
  const sta::dbNetwork* network = sta_->getDbNetwork();

  const sta::Pvt* pvt = corner->sdc()->operatingConditions(max);
  if (pvt == nullptr) {
    const sta::LibertyLibrary* default_library
        = network->defaultLibertyLibrary();

    if (default_library != nullptr) {
      pvt = default_library->defaultOperatingConditions();
    }
  }
  if (pvt) {
    return pvt->voltage();
  }

  return {};
}

std::optional<IRSolver::Voltage> IRSolver::getUserVoltage(sta::Scene* corner,
                                                          odb::dbNet* net) const
{
  auto find_net = user_voltages_.find(net);
  if (find_net == user_voltages_.end()) {
    return {};
  }

  const auto& voltages = find_net->second;

  auto find_corner = voltages.find(corner);
  if (find_corner != voltages.end()) {
    return find_corner->second;
  }

  auto find_default = voltages.find(nullptr);
  if (find_default != voltages.end()) {
    return find_default->second;
  }

  return {};
}

std::optional<IRSolver::Voltage> IRSolver::getSolutionVoltage(
    sta::Scene* corner) const
{
  auto find_corner = solution_voltages_.find(corner);
  if (find_corner != solution_voltages_.end()) {
    return find_corner->second;
  }

  return {};
}

namespace {

odb::dbNet* findPowerNet(odb::dbNet* query_net,
                         const IRSolver::UserVoltages& user_voltages)
{
  if (query_net->getSigType() == odb::dbSigType::POWER) {
    return query_net;
  }

  for (const auto& [net, voltages] : user_voltages) {
    if (net->getBlock() == query_net->getBlock()
        && net->getSigType() == odb::dbSigType::POWER) {
      return net;
    }
  }

  return nullptr;
}

}  // namespace

odb::dbNet* IRSolver::getPowerNet() const
{
  if (net_->getSigType() == odb::dbSigType::POWER) {
    return net_;
  }

  for (const auto& [net, voltages] : user_voltages_) {
    if (net->getSigType() == odb::dbSigType::POWER) {
      return net;
    }
  }

  return nullptr;
}

IRSolver::Voltage IRSolver::getPowerNetVoltage(sta::Scene* corner) const
{
  odb::dbNet* net = getPowerNet();

  if (net == net_) {
    const auto solution_voltage = getSolutionVoltage(corner);
    if (solution_voltage.has_value()) {
      return solution_voltage.value();
    }
  }

  if (net != nullptr) {
    const auto user_voltage = getUserVoltage(corner, net);
    if (user_voltage.has_value()) {
      return user_voltage.value();
    }

    const auto sdc_voltage = getSDCVoltage(corner, net);
    if (sdc_voltage.has_value()) {
      return sdc_voltage.value();
    }
  }

  const auto pvt_voltage = getPVTVoltage(corner);
  if (pvt_voltage.has_value()) {
    return pvt_voltage.value();
  }

  logger_->error(utl::PSM,
                 79,
                 "Cannot determine the supply voltage for {}.",
                 net_->getName());

  return 0.0;
}

IRSolver::Voltage IRSolver::getNominalVoltage(sta::Scene* corner,
                                              odb::dbNet* query_net) const
{
  odb::dbNet* net = findPowerNet(query_net, user_voltages_);
  if (net != nullptr) {
    const auto user_voltage = getUserVoltage(corner, net);
    if (user_voltage.has_value()) {
      return user_voltage.value();
    }

    const auto sdc_voltage = getSDCVoltage(corner, net);
    if (sdc_voltage.has_value()) {
      return sdc_voltage.value();
    }
  }

  const auto pvt_voltage = getPVTVoltage(corner);
  if (pvt_voltage.has_value()) {
    return pvt_voltage.value();
  }

  logger_->error(utl::PSM,
                 172,
                 "Cannot determine the supply voltage for {}.",
                 query_net->getName());

  return 0.0;
}

void IRSolver::solveAssembly(sta::Scene* corner, const std::string& source_file)
{
  assembly_->node_index.clear();
  assembly_->g_matrix.resize(0, 0);
  assembly_->j_vector.resize(0);
  assembly_->voltage_vector.resize(0);
  assembly_->sta_currents.clear();
  assembly_->nominal_voltages.clear();
  assembly_->total_power = 0.0;

  clearSolution(corner);

  if (!source_file.empty()) {
    addAssemblyVoltageSourcesFromFile(source_file);
  }

  auto powers = getInstancePower(corner);
  for (const auto& [inst, user_power] : user_powers_) {
    auto power = user_power.find(corner);
    if (power == user_power.end()) {
      power = user_power.find(nullptr);
    }
    if (power != user_power.end()) {
      powers[inst] = power->second;
    }
  }
  for (auto* local_net : network_->getNets()) {
    const Voltage voltage = getNominalVoltage(corner, local_net);
    addAssemblyLoads(local_net, powers, voltage);
  }

  const Connection::ResistanceMap resistance_map = getResistanceMap(corner);
  const std::vector<Connection*> connections = network_->getAllConnections();

  ValueNodeMap<Current> currents(assembly_->sta_currents.begin(),
                                 assembly_->sta_currents.end());
  const IRNetwork::Nodes network_nodes = network_->getAllNodes();
  std::vector<Node*> nodes(network_nodes.begin(), network_nodes.end());
  const auto node_chiplets = network_->getNodeChiplets();
  std::ranges::sort(nodes, [&node_chiplets](Node* lhs, Node* rhs) {
    const auto lhs_chip_id = node_chiplets.at(lhs)->getId();
    const auto rhs_chip_id = node_chiplets.at(rhs)->getId();
    return lhs_chip_id == rhs_chip_id ? lhs->compare(rhs) < 0
                                      : lhs_chip_id < rhs_chip_id;
  });
  buildLinearSystem(nodes,
                    connections,
                    resistance_map,
                    currents,
                    false,
                    assembly_->node_index,
                    assembly_->g_matrix,
                    assembly_->j_vector,
                    logger_);
  currents_[corner] = std::move(currents);

  if (assembly_->voltage_sources.empty()) {
    logger_->error(utl::PSM,
                   138,
                   "No voltage source is defined for net {}.",
                   network_->getChipNet()->getName());
  }

  std::map<std::size_t, Voltage> sources;
  if (!buildSourceMap(sources)) {
    logger_->error(
        utl::PSM,
        139,
        "The grid for {} requires valid sources with identical voltages.",
        network_->getChipNet()->getName());
  }
  std::vector<FixedVoltageSource> fixed_sources;
  fixed_sources.reserve(sources.size());
  for (const auto& [node_index, voltage] : sources) {
    fixed_sources.push_back({node_index, voltage});
  }
  assembly_->voltage_vector = solveLinearSystem(assembly_->g_matrix,
                                                assembly_->j_vector,
                                                assembly_->node_index,
                                                fixed_sources,
                                                logger_,
                                                network_.get());
  for (const auto& [node_index, voltage] : sources) {
    assembly_->voltage_vector[node_index] = voltage;
  }

  auto& voltages = voltages_[corner];
  for (const auto& [node, index] : assembly_->node_index) {
    voltages[node] = assembly_->voltage_vector[index];
  }
  solution_voltages_[corner] = sources.begin()->second;
  solution_power_[corner] = assembly_->total_power;
}

IRSolver::Voltage IRSolver::getNetVoltage(sta::Scene* corner) const
{
  if (net_->getSigType() == odb::dbSigType::GROUND) {
    return 0.0;
  }

  return getPowerNetVoltage(corner);
}

bool IRSolver::hasSolution(sta::Scene* corner) const
{
  const bool has_voltages = voltages_.find(corner) != voltages_.end();
  const bool has_currents = currents_.find(corner) != currents_.end();

  if (has_voltages && has_currents) {
    return !voltages_.at(corner).empty() && !currents_.at(corner).empty();
  }
  return false;
}

void IRSolver::reportNoSolution(sta::Scene* corner) const
{
  logger_->error(utl::PSM,
                 92,
                 "No solution available for {} on corner {}. Run "
                 "analyze_power_grid first.",
                 getAnalysisNetName(),
                 corner != nullptr ? corner->name() : "default");
}

std::vector<Node*> IRSolver::getReportNodes() const
{
  std::vector<Node*> nodes;
  if (network_->isAssembly()) {
    for (const auto& [node, chiplet] : network_->getNodeChiplets()) {
      if (dynamic_cast<TerminalNode*>(node) == nullptr) {
        nodes.push_back(node);
      }
    }
    return nodes;
  }

  for (const auto& [layer, layer_nodes] : network_->getNodes()) {
    for (const auto& node : layer_nodes) {
      nodes.push_back(node.get());
    }
  }
  return nodes;
}

std::string IRSolver::getAnalysisNetName() const
{
  return network_->isAssembly() ? network_->getChipNet()->getName()
                                : net_->getName();
}

IRSolver::Results IRSolver::getSolution(sta::Scene* corner) const
{
  Results results;
  if (!hasSolution(corner)) {
    return results;
  }

  results.net_voltage = solution_voltages_.at(corner);
  results.total_power = solution_power_.at(corner);

  const bool is_ground = results.net_voltage == 0.0;
  auto worst_calc = [is_ground](Voltage& worst, Voltage check) {
    if (is_ground) {
      worst = std::max(worst, check);
    } else {
      worst = std::min(worst, check);
    }
  };

  double all_voltage = 0.0;
  int node_count = 0;
  Voltage worst_voltage = results.net_voltage;
  const auto& corner_voltages = voltages_.at(corner);

  for (Node* node : getReportNodes()) {
    const Voltage node_voltage = corner_voltages.at(node);
    all_voltage += node_voltage;
    node_count++;
    worst_calc(worst_voltage, node_voltage);
  }

  if (node_count == 0) {
    return results;
  }

  results.worst_voltage = worst_voltage;
  results.avg_voltage = all_voltage / node_count;

  if (results.net_voltage == 0.0) {
    results.worst_ir_drop = results.worst_voltage;
    results.avg_ir_drop = results.avg_voltage;
  } else {
    results.worst_ir_drop = results.net_voltage - results.worst_voltage;
    results.avg_ir_drop = results.net_voltage - results.avg_voltage;
  }

  if (network_->isAssembly() && is_ground) {
    const auto owners = network_->getNodeChiplets();
    for (Node* node : getReportNodes()) {
      odb::dbNet* local_net = nullptr;
      for (const auto& [chiplet, net] : network_->getChipletNets()) {
        if (chiplet == owners.at(node)) {
          local_net = net;
          break;
        }
      }
      const auto nominal = assembly_->nominal_voltages.find(local_net);
      if (nominal != assembly_->nominal_voltages.end()
          && nominal->second > 0.0) {
        results.max_percent
            = std::max(results.max_percent,
                       static_cast<float>(100.0 * corner_voltages.at(node)
                                          / nominal->second));
      }
    }
  } else {
    const Voltage power_voltage = network_->isAssembly()
                                      ? results.net_voltage
                                      : getPowerNetVoltage(corner);
    results.max_percent = 100 * results.worst_ir_drop / power_voltage;
  }

  return results;
}

IRSolver::EMResults IRSolver::getEMSolution(sta::Scene* corner) const
{
  const utl::DebugScopedTimer timer(
      logger_, utl::PSM, "timer", 1, "EM solution: {}");

  EMResults results;
  if (!hasSolution(corner)) {
    return results;
  }

  Current total_current = 0.0;
  for (const auto& [connection, current] : generateCurrentMap(corner)) {
    results.resistors++;
    total_current += current;
    results.max_current = std::max(results.max_current, current);
  }

  if (results.resistors > 0) {
    results.avg_current = total_current / results.resistors;
  }

  return results;
}

std::string IRSolver::getMetricKey(const std::string& key,
                                   sta::Scene* corner) const
{
  const std::string corner_name
      = corner != nullptr ? corner->name() : "default";
  const std::string metric_suffix
      = fmt::format("__net:{}__corner:{}", net_->getName(), corner_name);

  return key + metric_suffix;
}

void IRSolver::report(sta::Scene* corner) const
{
  const auto results = getSolution(corner);

  logger_->report("########## IR report #################");
  logger_->report("Net              : {}", getAnalysisNetName());
  logger_->report("Corner           : {}", corner->name());
  logger_->report("Total power      : {:3.2e} W", results.total_power);
  logger_->report("Supply voltage   : {:3.2e} V", results.net_voltage);
  logger_->report("Worstcase voltage: {:3.2e} V", results.worst_voltage);
  logger_->report("Average voltage  : {:3.2e} V", results.avg_voltage);
  logger_->report("Average IR drop  : {:3.2e} V", results.avg_ir_drop);
  logger_->report("Worstcase IR drop: {:3.2e} V", results.worst_ir_drop);
  logger_->report("Percentage drop  : {:3.2f} %", results.max_percent);
  logger_->report("######################################");

  if (!network_->isAssembly()) {
    logger_->metric(getMetricKey("design_powergrid__voltage__worst", corner),
                    results.worst_voltage);
    logger_->metric(getMetricKey("design_powergrid__voltage__average", corner),
                    results.avg_voltage);
    logger_->metric(getMetricKey("design_powergrid__drop__average", corner),
                    results.avg_ir_drop);
    logger_->metric(getMetricKey("design_powergrid__drop__worst", corner),
                    results.worst_ir_drop);
  }
}

void IRSolver::reportEM(sta::Scene* corner) const
{
  const auto results = getEMSolution(corner);

  logger_->report("########## EM analysis ###############");
  logger_->report("Net                : {}", getAnalysisNetName());
  logger_->report("Corner             : {}", corner->name());
  logger_->report("Maximum current    : {:3.2e} A", results.max_current);
  logger_->report("Average current    : {:3.2e} A", results.avg_current);
  logger_->report("Number of resistors: {}", results.resistors);
  logger_->report("######################################");

  if (!network_->isAssembly()) {
    logger_->metric(getMetricKey("design_powergrid__current__max", corner),
                    results.max_current);
    logger_->metric(getMetricKey("design_powergrid__current__average", corner),
                    results.avg_current);
  }
}

void IRSolver::writeErrorFile(const std::string& error_file) const
{
  if (error_file.empty()) {
    return;
  }

  odb::dbMarkerCategory* group
      = getBlock()->findMarkerCategory(kMarkerCategory);
  if (group == nullptr) {
    return;
  }

  group = group->findMarkerCategory(net_->getName().c_str());
  if (group == nullptr) {
    return;
  }

  group->writeTR(error_file);
}

void IRSolver::writeErrorFile(std::ofstream& report) const
{
  odb::dbMarkerCategory* group
      = getBlock()->findMarkerCategory(kMarkerCategory);
  if (group == nullptr) {
    return;
  }

  group = group->findMarkerCategory(net_->getName().c_str());
  if (group == nullptr) {
    return;
  }

  group->writeTR(report);
}

void IRSolver::writeInstanceVoltageFile(const std::string& voltage_file,
                                        sta::Scene* corner) const
{
  if (voltage_file.empty()) {
    return;
  }

  if (voltages_.find(corner) == voltages_.end()) {
    reportNoSolution(corner);
  }

  std::ofstream report(voltage_file);
  if (!report) {
    logger_->error(utl::PSM,
                   90,
                   "Unable to open {} to write instance voltage file",
                   voltage_file);
  }

  report << "Instance,Terminal,Layer,X location,Y location,Voltage\n";

  const auto& voltages = voltages_.at(corner);

  if (network_->isAssembly()) {
    for (const auto& [chiplet, node] : network_->getChipletITermNodes()) {
      odb::dbITerm* iterm = node->getITerm();
      odb::dbInst* inst = iterm->getInst();
      odb::dbMTerm* term = iterm->getMTerm();
      const odb::Point& pt = node->getPoint();
      const double dbus = inst->getBlock()->getDbUnitsPerMicron();

      report << chiplet->getName() << "/" << inst->getName() << ",";
      report << term->getName() << ",";
      report << node->getLayer()->getName() << ",";
      report << fmt::format("{:.4f}", pt.getX() / dbus) << ",";
      report << fmt::format("{:.4f}", pt.getY() / dbus) << ",";
      report << fmt::format("{:.6f}", voltages.at(node)) << '\n';
    }
    return;
  }

  const double dbus = getBlock()->getDbUnitsPerMicron();
  for (const auto& node : network_->getITermNodes()) {
    const auto& pt = node->getPoint();
    odb::dbTechLayer* layer = node->getLayer();

    const std::string x_loc = fmt::format("{:.4f}", pt.getX() / dbus);
    const std::string y_loc = fmt::format("{:.4f}", pt.getY() / dbus);
    const std::string voltage = fmt::format("{:.6f}", voltages.at(node.get()));

    odb::dbITerm* iterm = node->getITerm();
    odb::dbInst* inst = iterm->getInst();
    odb::dbMTerm* term = iterm->getMTerm();

    report << inst->getName() << ",";
    report << term->getName() << ",";
    report << layer->getName() << ",";
    report << x_loc << ",";
    report << y_loc << ",";
    report << voltage << '\n';
  }
}

void IRSolver::writeEMFile(const std::string& em_file, sta::Scene* corner) const
{
  if (em_file.empty()) {
    return;
  }

  // generateCurrentMap() below derives per-connection current from the node
  // voltages, so voltages are what this writer requires.
  if (voltages_.find(corner) == voltages_.end()) {
    reportNoSolution(corner);
  }

  std::ofstream report(em_file);
  if (!report) {
    logger_->error(utl::PSM, 91, "Unable to open {} to write EM file", em_file);
  }

  report << "Node0 Layer,Node0 X location,Node0 Y location,Node1 Layer,Node1 X "
            "location,Node1 Y location,Current\n";

  for (const auto& [connection, current] : generateCurrentMap(corner)) {
    const Node* node0 = connection->getNode0();
    const Node* node1 = connection->getNode1();
    // A 3D assembly has no single dbNet or block, so use each endpoint's
    // technology units.
    const double node0_dbus
        = node0->getLayer()->getTech()->getDbUnitsPerMicron();
    const double node1_dbus
        = node1->getLayer()->getTech()->getDbUnitsPerMicron();

    const odb::Point& node0_pt = node0->getPoint();
    const odb::Point& node1_pt = node1->getPoint();

    report << node0->getLayer()->getName() << ",";
    report << fmt::format("{:.4f}", node0_pt.getX() / node0_dbus) << ",";
    report << fmt::format("{:.4f}", node0_pt.getY() / node0_dbus) << ",";
    report << node1->getLayer()->getName() << ",";
    report << fmt::format("{:.4f}", node1_pt.getX() / node1_dbus) << ",";
    report << fmt::format("{:.4f}", node1_pt.getY() / node1_dbus) << ",";
    report << fmt::format("{:.3e}", current) << '\n';
  }
}

void IRSolver::writeSpiceFile(GeneratedSourceType source_type,
                              const std::string& spice_file,
                              sta::Scene* corner,
                              const std::string& voltage_source_file) const
{
  if (currents_.find(corner) == currents_.end()) {
    reportNoSolution(corner);
  }

  std::ofstream spice(spice_file);
  if (!spice.is_open()) {
    logger_->error(
        utl::PSM, 41, "Could not open {} to write spice file", spice_file);
  }

  const auto res_map = getResistanceMap(corner);

  spice << "* Netlist for " << net_->getName() << " on " << corner->name()
        << "\n\n";

  // Add resistive network
  spice << "* Resistive network\n";
  std::size_t res_num = 0;
  for (const auto& conn : network_->getConnections()) {
    const std::string res_name = fmt::format("R{}", res_num++);

    const std::string resistance
        = fmt::format("{:.6e}", conn->getResistance(res_map));

    spice << res_name << " " << conn->getNode0()->getName() << " "
          << conn->getNode1()->getName() << " R=" << resistance << '\n';
  }

  // Add current sinks
  spice << '\n';
  spice << "* Sinks" << '\n';
  const auto& currents = currents_.at(corner);
  std::size_t current_number = 0;
  for (const auto& node : network_->getITermNodes()) {
    // The current map only holds nodes of instances that draw power, so an
    // instance with none -- a filler, tap or decap -- has no entry at all.
    const auto find_current = currents.find(node.get());
    if (find_current == currents.end()) {
      continue;
    }
    const auto current = find_current->second;
    if (std::abs(current) < kSpiceFileMinCurrent) {
      continue;
    }

    spice << "* Sink for " << node->getITerm()->getName() << '\n';

    const std::string current_name = fmt::format("I{}", current_number++);
    const std::string node_current = fmt::format("{:.3e}", current);

    spice << current_name << " " << node->getName() << " 0 DC " << node_current
          << '\n';
  }

  // Add sources
  spice << '\n';
  spice << "* Sources\n";
  SourceNodes src_nodes;
  const Voltage src_voltage = generateSourceNodes(
      source_type, voltage_source_file, corner, src_nodes);

  std::size_t volt_number = 0;
  for (const auto& src_node : src_nodes) {
    auto* node = src_node->getSource();
    const std::string volt_name = fmt::format("V{}", volt_number++);
    const std::string node_voltage = fmt::format("{:.6f}", src_voltage);

    spice << volt_name << " " << node->getName() << " 0 DC " << node_voltage
          << '\n';
  }

  spice << '\n';
  spice << "* Footer\n";
  spice << ".OPTION NUMDGT=6\n";
  spice << ".OP\n";
  spice << ".SAVE TYPE=IC FILE=compare.ic\n";
  spice << ".END\n\n";
}

std::vector<std::pair<Connection*, IRSolver::Current>>
IRSolver::generateCurrentMap(sta::Scene* corner) const
{
  const auto& voltages = voltages_.at(corner);
  const Connection::ResistanceMap resistance = getResistanceMap(corner);
  std::vector<std::pair<Connection*, IRSolver::Current>> currents;
  for (Connection* connection : network_->getAllConnections()) {
    if ((connection->hasITermNode() || connection->hasBPinNode())
        && dynamic_cast<FixedResistanceConnection*>(connection) == nullptr) {
      continue;
    }

    const Voltage node0_v = voltages.at(connection->getNode0());
    const Voltage node1_v = voltages.at(connection->getNode1());
    const Voltage voltage_drop = std::abs(node0_v - node1_v);
    currents.emplace_back(connection,
                          voltage_drop / connection->getResistance(resistance));
  }
  return currents;
}

void IRSolver::dumpVector(const Eigen::VectorXd& vector,
                          const std::string& name) const
{
  const std::string report_file = fmt::format("psm_{}.txt", name);
  std::ofstream report(report_file);
  if (!report) {
    logger_->report("Failed to open {} for {}", report_file, name);
    return;
  }
  for (std::size_t i = 0; i < vector.size(); i++) {
    report << fmt::format("{}[{}] = {:.15e}", name, i, vector[i]) << '\n';
  }
}

void IRSolver::dumpMatrix(const ConductanceMatrix& matrix,
                          const std::string& name) const
{
  const std::string report_file = fmt::format("psm_{}.txt", name);
  std::ofstream report(report_file);
  if (!report) {
    logger_->report("Failed to open {} for {}", report_file, name);
    return;
  }
  for (int k = 0; k < matrix.outerSize(); k++) {
    for (ConductanceMatrix::InnerIterator it(matrix, k); it; ++it) {
      report << fmt::format(
          "{}[{}, {}] = {:.15e}", name, it.col(), it.row(), it.value())
             << '\n';
    }
  }
}

void IRSolver::dumpConductance(
    const Connection::ConnectionMap<Connection::Conductance>& cond,
    const std::string& name) const
{
  const std::string report_file = fmt::format("psm_{}.txt", name);
  std::ofstream report(report_file);
  if (!report) {
    logger_->report("Failed to open {} for {}", report_file, name);
    return;
  }

  for (const auto& [connection, conductance] : cond) {
    const Node* node0 = connection->getNode0();
    const Node* node1 = connection->getNode1();
    report << fmt::format("{} -> {}: {:.15e}",
                          node0->describe(""),
                          node1->describe(""),
                          conductance)
           << '\n';
  }
}

bool IRSolver::belongsTo(Node* node) const
{
  return network_->belongsTo(node);
}

bool IRSolver::belongsTo(Connection* connection) const
{
  return network_->belongsTo(connection);
}

std::vector<sta::Scene*> IRSolver::getCorners() const
{
  std::vector<sta::Scene*> corners;
  corners.reserve(voltages_.size());

  for (const auto& [corner, nodes] : voltages_) {
    corners.push_back(corner);
  }

  return corners;
}

std::optional<IRSolver::Voltage> IRSolver::getVoltage(sta::Scene* corner,
                                                      Node* node) const
{
  auto find_c = voltages_.find(corner);

  if (find_c == voltages_.end()) {
    return {};
  }

  auto& nodes = find_c->second;
  auto find_n = nodes.find(node);

  if (find_n == nodes.end()) {
    return {};
  }

  return find_n->second;
}

void IRSolver::clearSolution(sta::Scene* corner)
{
  voltages_.erase(corner);
  currents_.erase(corner);
  solution_voltages_.erase(corner);
  solution_power_.erase(corner);
}

}  // namespace psm
