// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2021-2025, The OpenROAD Authors

#include "infrastructure/network.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "PlacementDRC.h"
#include "dpl/Opendp.h"
#include "infrastructure/Grid.h"
#include "infrastructure/Objects.h"
#include "infrastructure/architecture.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "utl/Logger.h"
namespace dpl {

////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
Node* Network::getNode(odb::dbInst* inst)
{
  auto it = inst_to_node_idx_.find(inst);
  if (it == inst_to_node_idx_.end()) {
    return nullptr;
  }
  return nodes_[it->second].get();
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
Node* Network::getNode(odb::dbBTerm* term)
{
  auto it = term_to_node_idx_.find(term);
  if (it == term_to_node_idx_.end()) {
    return nullptr;
  }
  return nodes_[it->second].get();
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
Edge* Network::getEdge(odb::dbNet* net) const
{
  auto it = net_to_edge_idx_.find(net);
  if (it == net_to_edge_idx_.end()) {
    return nullptr;
  }
  return edges_[it->second].get();
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
Master* Network::getMaster(odb::dbMaster* db_master)
{
  auto it = master_to_idx_.find(db_master);
  if (it == master_to_idx_.end()) {
    return nullptr;
  }
  return masters_[it->second].get();
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
Pin* Network::addPin(odb::dbITerm* term)
{
  auto upin = std::make_unique<Pin>();
  Pin* ptr = upin.get();
  auto mTerm = term->getMTerm();
  auto master = mTerm->getMaster();
  // Due to old bookshelf, my offsets are from the
  // center of the cell whereas in DEF, it's from
  // the bottom corner.
  auto ww = mTerm->getBBox().dx();
  auto hh = mTerm->getBBox().dy();
  auto xx = mTerm->getBBox().xCenter();
  auto yy = mTerm->getBBox().yCenter();
  auto dx = xx - ((int) master->getWidth() / 2);
  auto dy = yy - ((int) master->getHeight() / 2);

  upin->setOffsetX(DbuX{dx});
  upin->setOffsetY(DbuY{dy});
  upin->setPinHeight(DbuY{hh});
  upin->setPinWidth(DbuX{ww});
  upin->setPinLayer(0);  // Set to zero since not currently used.
  pins_.emplace_back(std::move(upin));
  return ptr;
}
Pin* Network::addPin(odb::dbBTerm* term)
{
  auto upin = std::make_unique<Pin>();
  Pin* ptr = upin.get();
  pins_.emplace_back(std::move(upin));
  return ptr;
}
void Network::connect(Pin* pin, Node* node)
{
  pin->setNode(node);
  node->addPin(pin);
}
void Network::connect(Pin* pin, Edge* edge)
{
  pin->setEdge(edge);
  edge->addPin(pin);
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
void Network::addEdge(odb::dbNet* net)
{
  // Just allocate an edge, append it and give it the id
  // that corresponds to its index.
  const int id = (int) edges_.size();
  auto uedge = std::make_unique<Edge>();
  uedge->setId(id);
  Edge* edge = uedge.get();
  ////////////////////////
  net_to_edge_idx_[net] = id;
  // Name of edge.
  setEdgeName(id, net->getName());

  for (auto iterm : net->getITerms()) {
    if (!iterm->getInst()->getMaster()->isCoreAutoPlaceable()) {
      continue;
    }
    Node* node = getNode(iterm->getInst());
    if (node == nullptr) {
      continue;
    }
    Pin* ptr = addPin(iterm);
    connect(ptr, node);
    connect(ptr, edge);
  }
  for (auto bterm : net->getBTerms()) {
    if (!bterm->getFirstPinPlacementStatus().isPlaced()) {
      // skip unplaced terminals
      continue;
    }
    Pin* ptr = addPin(bterm);
    connect(ptr, getNode(bterm));
    connect(ptr, edge);
  }

  ////////////////////////
  edges_.emplace_back(std::move(uedge));
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
namespace {
/**
 * @brief Calculates the difference between the passed parent_segment and the
 * vector segs The parent segment containts all the segments in the segs vector.
 * This function computes the difference between the parent segment and the
 * child segments. It first sorts the segs vector and merges intersecting ones.
 * Then it calculates the difference and returns a list of segments.
 */
std::vector<odb::Rect> difference(const odb::Rect& parent_segment,
                                  const std::vector<odb::Rect>& segs)
{
  if (segs.empty()) {
    return {parent_segment};
  }
  bool is_horizontal = parent_segment.yMin() == parent_segment.yMax();
  std::vector<odb::Rect> sorted_segs = segs;
  // Sort segments by start coordinate
  std::ranges::sort(
      sorted_segs,

      [is_horizontal](const odb::Rect& a, const odb::Rect& b) {
        return (is_horizontal ? a.xMin() < b.xMin() : a.yMin() < b.yMin());
      });
  // Merge overlapping segments
  auto prev_seg = sorted_segs.begin();
  auto curr_seg = prev_seg;
  for (++curr_seg; curr_seg != sorted_segs.end();) {
    if (curr_seg->intersects(*prev_seg)) {
      prev_seg->merge(*curr_seg);
      curr_seg = sorted_segs.erase(curr_seg);
    } else {
      prev_seg = curr_seg++;
    }
  }
  // Get the difference
  const int start
      = is_horizontal ? parent_segment.xMin() : parent_segment.yMin();
  const int end = is_horizontal ? parent_segment.xMax() : parent_segment.yMax();
  int current_pos = start;
  std::vector<odb::Rect> result;
  for (const odb::Rect& seg : sorted_segs) {
    int seg_start = is_horizontal ? seg.xMin() : seg.yMin();
    int seg_end = is_horizontal ? seg.xMax() : seg.yMax();
    if (seg_start > current_pos) {
      if (is_horizontal) {
        result.emplace_back(current_pos,
                            parent_segment.yMin(),
                            seg_start,
                            parent_segment.yMax());
      } else {
        result.emplace_back(parent_segment.xMin(),
                            current_pos,
                            parent_segment.xMax(),
                            seg_start);
      }
    }
    current_pos = seg_end;
  }
  // Add the remaining end segment if it exists
  if (current_pos < end) {
    if (is_horizontal) {
      result.emplace_back(
          current_pos, parent_segment.yMin(), end, parent_segment.yMax());
    } else {
      result.emplace_back(
          parent_segment.xMin(), current_pos, parent_segment.xMax(), end);
    }
  }

  return result;
}

odb::Rect getBoundarySegment(const odb::Rect& bbox,
                             const odb::dbMasterEdgeType::EdgeDir dir)
{
  odb::Rect segment(bbox);
  switch (dir) {
    case odb::dbMasterEdgeType::RIGHT:
      segment.set_xlo(bbox.xMax());
      break;
    case odb::dbMasterEdgeType::LEFT:
      segment.set_xhi(bbox.xMin());
      break;
    case odb::dbMasterEdgeType::TOP:
      segment.set_ylo(bbox.yMax());
      break;
    case odb::dbMasterEdgeType::BOTTOM:
      segment.set_yhi(bbox.yMin());
      break;
  }
  return segment;
}

std::pair<int, int> getMasterPwrs(odb::dbMaster* master)
{
  odb::Rect bbox;
  master->getPlacementBoundary(bbox);
  const int y_bot = bbox.yMin();
  const int y_top = bbox.yMax();

  // Range of the shapes' y-centers per supply.
  int max_pwr = std::numeric_limits<int>::min();
  int min_pwr = std::numeric_limits<int>::max();
  int max_gnd = std::numeric_limits<int>::min();
  int min_gnd = std::numeric_limits<int>::max();

  // Full y-extent of the shapes per supply.
  int pwr_hi = std::numeric_limits<int>::min();
  int pwr_lo = std::numeric_limits<int>::max();
  int gnd_hi = std::numeric_limits<int>::min();
  int gnd_lo = std::numeric_limits<int>::max();

  for (odb::dbMTerm* mterm : master->getMTerms()) {
    const odb::dbSigType st = mterm->getSigType();
    const bool is_pwr = (st == odb::dbSigType::POWER);
    const bool is_gnd = (st == odb::dbSigType::GROUND);

    if (!is_pwr && !is_gnd) {
      continue;
    }

    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        auto* layer = box->getTechLayer();
        // Skip wells, implants, cuts, and null layers
        if (layer == nullptr
            || layer->getType() != odb::dbTechLayerType::ROUTING) {
          continue;
        }

        const odb::Rect rect = box->getBox();
        const int y = rect.yCenter();
        if (is_pwr) {
          min_pwr = std::min(min_pwr, y);
          max_pwr = std::max(max_pwr, y);
          pwr_lo = std::min(pwr_lo, rect.yMin());
          pwr_hi = std::max(pwr_hi, rect.yMax());
        } else {
          min_gnd = std::min(min_gnd, y);
          max_gnd = std::max(max_gnd, y);
          gnd_lo = std::min(gnd_lo, rect.yMin());
          gnd_hi = std::max(gnd_hi, rect.yMax());
        }
      }
    }
  }

  int top_pwr = Architecture::Row::Power_UNK;
  int bot_pwr = Architecture::Row::Power_UNK;

  // Centers pick the outermost supply, so full-height straps don't hide the
  // rails.  That supply is a rail only if it reaches the cell edge.
  const bool top_is_vdd = max_pwr > max_gnd;
  const bool bot_is_vdd = min_pwr < min_gnd;
  if ((top_is_vdd ? pwr_hi : gnd_hi) >= y_top) {
    top_pwr = top_is_vdd ? Architecture::Row::Power_VDD
                         : Architecture::Row::Power_VSS;
  }
  if ((bot_is_vdd ? pwr_lo : gnd_lo) <= y_bot) {
    bot_pwr = bot_is_vdd ? Architecture::Row::Power_VDD
                         : Architecture::Row::Power_VSS;
  }
  return {top_pwr, bot_pwr};
}

}  // namespace

int Network::getCellRowUnit(odb::dbLib* lib, const Grid* grid)
{
  if (const auto it = lib_cell_row_unit_.find(lib);
      it != lib_cell_row_unit_.end()) {
    return it->second;
  }
  const auto& row_heights = grid->getRowSiteHeights();
  if (grid->hasHybridRows() || row_heights.size() <= 1) {
    lib_cell_row_unit_[lib] = 0;
    return 0;
  }
  int unit = 0;
  for (odb::dbMaster* master : lib->getMasters()) {
    if (const odb::dbSite* site = master->getSite();
        site && site->hasRowPattern()) {
      continue;
    }
    int max_cell_row = 0;
    for (const auto* edge : master->getEdgeTypes()) {
      max_cell_row = std::max(
          {max_cell_row, edge->getCellRow(), (edge->getHalfRow() + 1) / 2});
    }
    // Require >= 2 declared rows; CELLROW 1 / HALFROW 1..2 is ambiguous
    // between half-height cells and partially declared multi-row cells.
    if (max_cell_row < 2) {
      continue;
    }
    odb::Rect bbox;
    master->getPlacementBoundary(bbox);
    const int dy = bbox.dy();
    if (dy > 0 && dy % max_cell_row == 0) {
      const int candidate = dy / max_cell_row;
      if (row_heights.contains(candidate)) {
        unit = (unit == 0) ? candidate : std::min(unit, candidate);
      }
    }
  }
  if (unit > 0) {
    const auto uniform_row_h = grid->getUniformRowHeight();
    if (uniform_row_h && unit != uniform_row_h->v) {
      logger_->warn(utl::DPL,
                    1282,
                    "Library {} inferred CELLROW height ({} DBU) differs from "
                    "grid row height ({} DBU); using {} DBU for "
                    "CELLROW/HALFROW edges.",
                    lib->getConstName(),
                    unit,
                    uniform_row_h->v,
                    unit);
    }
  }
  lib_cell_row_unit_[lib] = unit;
  return unit;
}

Master* Network::addMaster(odb::dbMaster* db_master,
                           const Grid* grid,
                           const PlacementDRC* drc_engine)
{
  const auto it = master_to_idx_.find(db_master);
  if (it != master_to_idx_.end()) {
    return masters_[it->second].get();
  }
  auto umaster = std::make_unique<Master>();
  auto master = umaster.get();
  const int id = masters_.size();
  masters_.emplace_back(std::move(umaster));
  master_to_idx_[db_master] = id;
  master->setDbMaster(db_master);
  odb::Rect bbox;
  db_master->getPlacementBoundary(bbox);
  master->setBBox(bbox);
  master->setMultiRow(grid->isMultiHeight(db_master));
  auto master_pwrs = getMasterPwrs(db_master);
  master->setTopPowerType(master_pwrs.first);
  master->setBottomPowerType(master_pwrs.second);
  // Pin shapes can short to power metal whether or not they are connected
  for (odb::dbMTerm* mterm : db_master->getMTerms()) {
    if (mterm->getSigType().isSupply()) {
      continue;
    }
    for (odb::dbMPin* mpin : mterm->getMPins()) {
      for (odb::dbBox* box : mpin->getGeometry()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (layer == nullptr
            || layer->getType() != odb::dbTechLayerType::Value::ROUTING
            || layer->getRoutingLevel() > kMaxPinLevel) {
          continue;
        }
        master->addPinShape(layer->getRoutingLevel(), box->getBox(), mterm);
      }
    }
  }
  debugPrint(logger_,
             utl::DPL,
             "rail_align",
             1,
             "{}, height: {}, return: top_pwr:{} bot_pwr:{}",
             db_master->getConstName(),
             db_master->getHeight(),
             master_pwrs.first,
             master_pwrs.second);
  if (master_pwrs.first == Architecture::Row::Power_UNK
      || master_pwrs.second == Architecture::Row::Power_UNK) {
    debugPrint(logger_,
               utl::DPL,
               "rail_align",
               1,
               "Master {} (type:{}, macro:{}, height:{}, multi-row:{}) has "
               "an undetermined power rail (top:{} bot:{}); its cells will "
               "not be power-aligned.",
               db_master->getConstName(),
               db_master->getType().getString(),
               db_master->isBlock(),
               db_master->getHeight(),
               master->isMultiRow(),
               master_pwrs.first,
               master_pwrs.second);
  }
  master->clearEdges();
  if (!drc_engine->hasCellEdgeSpacingTable()) {
    return master;
  }
  if (db_master->getType()
      == odb::dbMasterType::CORE_SPACER) {  // Skip fillcells
    return master;
  }
  std::map<odb::dbMasterEdgeType::EdgeDir, std::vector<odb::Rect>> typed_segs;
  // Grid::gridHeight() counts the shortest row site in the floorplan.
  const int grid_rows = grid->gridHeight(db_master).v;
  int num_rows = grid_rows;
  const odb::dbSite* master_site = db_master->getSite();
  const int cell_row_unit = (master_site && master_site->hasRowPattern())
                                ? 0
                                : getCellRowUnit(db_master->getLib(), grid);
  const int master_dy = bbox.dy();
  if (cell_row_unit > 0 && master_dy > 0 && master_dy % cell_row_unit == 0) {
    const int inferred_rows = master_dy / cell_row_unit;
    if (inferred_rows == 1 && grid_rows > 1 && master_site
        && master_site->getHeight() < master_dy) {
      logger_->warn(utl::DPL,
                    1283,
                    "Inferred CELLROW height ({} DBU) yields 1 row for "
                    "multi-row master {} (grid height {}); falling back to "
                    "grid row count.",
                    cell_row_unit,
                    db_master->getConstName(),
                    grid_rows);
    } else {
      num_rows = inferred_rows;
    }
  }
  for (const auto* edge : db_master->getEdgeTypes()) {
    auto dir = edge->getEdgeDir();
    odb::Rect edge_rect = getBoundarySegment(bbox, dir);
    if (dir == odb::dbMasterEdgeType::TOP
        || dir == odb::dbMasterEdgeType::BOTTOM) {
      if (edge->getRangeBegin() != -1) {
        edge_rect.set_xlo(edge_rect.xMin() + edge->getRangeBegin());
        edge_rect.set_xhi(edge_rect.xMin() + edge->getRangeEnd());
      }
    } else {
      auto dy = edge_rect.dy();
      auto row_height = dy / num_rows;
      auto half_row_height = row_height / 2;
      if (edge->getCellRow() != -1) {
        edge_rect.set_ylo(edge_rect.yMin()
                          + (edge->getCellRow() - 1) * row_height);
        edge_rect.set_yhi(
            std::min(edge_rect.yMax(), edge_rect.yMin() + row_height));
      } else if (edge->getHalfRow() != -1) {
        edge_rect.set_ylo(edge_rect.yMin()
                          + (edge->getHalfRow() - 1) * half_row_height);
        edge_rect.set_yhi(
            std::min(edge_rect.yMax(), edge_rect.yMin() + half_row_height));
      }
    }
    typed_segs[dir].push_back(edge_rect);
    const auto edge_type_idx = drc_engine->getEdgeTypeIdx(edge->getEdgeType());
    if (edge_type_idx != -1) {
      // consider only edge types defined in the spacing table
      master->addEdge(dpl::MasterEdge(edge_type_idx, edge_rect));
    }
  }
  const auto default_edge_type_idx = drc_engine->getEdgeTypeIdx("DEFAULT");
  if (default_edge_type_idx == -1) {
    return master;
  }
  // Add the remaining DEFAULT un-typed segments
  for (size_t dir_idx = 0; dir_idx <= 3; dir_idx++) {
    const auto dir = (odb::dbMasterEdgeType::EdgeDir) dir_idx;
    const auto parent_seg = getBoundarySegment(bbox, dir);
    const auto default_segs = difference(parent_seg, typed_segs[dir]);
    for (const auto& seg : default_segs) {
      master->addEdge(dpl::MasterEdge(default_edge_type_idx, seg));
    }
  }
  return master;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
void Network::addNode(odb::dbInst* inst)
{
  Node ndi;
  const int id = nodes_.size();
  ndi.setId(id);
  ndi.setDbInst(inst);
  ndi.setType(Node::CELL);
  auto master = getMaster(inst->getMaster());
  ndi.setMaster(master);
  ndi.setFixed(inst->isFixed());
  ndi.setPlaced(inst->isPlaced());

  ndi.setOrient(odb::dbOrientType::R0);
  ndi.setHeight(DbuY{(int) inst->getMaster()->getHeight()});
  ndi.setWidth(DbuX{(int) inst->getMaster()->getWidth()});
  ndi.setOrigLeft(DbuX{inst->getBBox()->xMin() - core_.xMin()});
  ndi.setOrigBottom(DbuY{inst->getBBox()->yMin() - core_.yMin()});
  ndi.setLeft(ndi.getOrigLeft());
  ndi.setBottom(ndi.getOrigBottom());
  ndi.setBottomPower(master->getBottomPowerType());
  ndi.setTopPower(master->getTopPowerType());
  for (int level = 1; level <= kMaxPinLevel; level++) {
    if (!master->getPinShapes(level).empty()) {
      ndi.addPinLayer(level);
    }
  }
  // Collect pin-access layers even when fixed-only checks skip connectivity.
  for (odb::dbITerm* term : inst->getITerms()) {
    odb::dbNet* net = term->getNet();
    if (net == nullptr || net->getSigType().isSupply()) {
      continue;
    }
    for (odb::dbMPin* pin : term->getMTerm()->getMPins()) {
      for (odb::dbBox* box : pin->getGeometry()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (layer->getType() != odb::dbTechLayerType::Value::ROUTING) {
          continue;
        }
        if (layer->getRoutingLevel() > kMaxPinLevel) {
          continue;
        }
        ndi.addUsedLayer(layer->getRoutingLevel());
        ndi.addUsedLayer(layer->getRoutingLevel()
                         + 1);  // for via access from above
      }
    }
  }
  nodes_.emplace_back(std::make_unique<Node>(ndi));
  inst_to_node_idx_[inst] = id;
  ++cells_cnt_;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
void Network::addNode(odb::dbBTerm* bterm)
{
  // The node's id is its index.
  const int id = nodes_.size();
  term_to_node_idx_[bterm] = id;
  nodes_.emplace_back(
      std::make_unique<Node>(Node::makeTerminal(id, bterm, core_)));
  ++terminals_cnt_;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
void Network::createAndAddBlockage(const odb::Rect& bounds)
{
  blockages_.emplace_back(bounds);
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
void Network::addFillerNode(const DbuX left,
                            const DbuY bottom,
                            const DbuX width,
                            const DbuY height)
{
  const int id = static_cast<int>(nodes_.size());
  nodes_.emplace_back(std::make_unique<Node>(
      Node::makeFiller(id, left, bottom, width, height)));
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
odb::Rect Network::instBBox(odb::dbInst* inst) const
{
  const odb::dbMaster* master = inst->getMaster();
  const odb::Point loc = inst->getLocation();
  int width = master->getWidth();
  int height = master->getHeight();
  if (inst->getOrient().isRightAngleRotation()) {
    std::swap(width, height);
  }
  const int x = loc.x() - core_.xMin();
  const int y = loc.y() - core_.yMin();
  return {x, y, x + width, y + height};
}

void Network::clear()
{
  nodes_.clear();
  masters_.clear();
  edges_.clear();
  pins_.clear();
  blockages_.clear();
  edgeNames_.clear();
  inst_to_node_idx_.clear();
  term_to_node_idx_.clear();
  master_to_idx_.clear();
  net_to_edge_idx_.clear();
  lib_cell_row_unit_.clear();
  cells_cnt_ = 0;
  terminals_cnt_ = 0;
  has_connectivity_ = false;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////

}  // namespace dpl
