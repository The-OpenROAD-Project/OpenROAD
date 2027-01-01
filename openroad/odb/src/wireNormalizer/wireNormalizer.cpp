// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "wireNormalizer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <vector>

#include "connectionGraph.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "shapeSearch.h"
#include "utl/Logger.h"

namespace odb {

using utl::ODB;

namespace {
constexpr int kMaxNumOfWireSections = 10000;
}  // namespace

void Terminal::addPoint(WirePoint* point)
{
  WirePoint* tpt = pt;
  WirePoint* ptpt = nullptr;
  while (tpt
         && (point->x > tpt->x || (point->x == tpt->x && point->y > tpt->y))) {
    ptpt = tpt;
    tpt = tpt->next_terminal_point;
  }
  if (ptpt) {
    ptpt->next_terminal_point = point;
  } else {
    pt = point;
  }
  point->next_terminal_point = tpt;
}

void Terminal::removePoint(WirePoint* point)
{
  if (pt == point) {
    pt = point->next_terminal_point;
    point->next_terminal_point = nullptr;
    return;
  }
  WirePoint* ptpt = nullptr;
  WirePoint* tpt;
  for (tpt = pt; tpt; tpt = tpt->next_terminal_point) {
    if (tpt == point) {
      break;
    }
    ptpt = tpt;
  }
  if (!tpt) {
    return;  // error, not found
  }
  ptpt->next_terminal_point = tpt->next_terminal_point;
  point->next_terminal_point = nullptr;
}

WireNormalizer::WireNormalizer(utl::Logger* logger) : logger_(logger)
{
  shape_search_ = std::make_unique<ShapeSearch>();
  connection_graph_ = std::make_unique<ConnectionGraph>();

  wire_sections_.reserve(1024);
  terminals_.reserve(1024);
  restart_terminals_.reserve(1024);
  candidate_sections_.reserve(1024);
  candidate_section_count_.reserve(1024);
  shorts_.reserve(1024);
}

WireNormalizer::~WireNormalizer() = default;

void WireNormalizer::normalizeWireConnectivity()
{
  dbNet* net = net_;
  EncodedWireResult result;
  prepareWireConnectivity(result);
  commitWireConnectivity(net, result);
}

void WireNormalizer::prepareWireConnectivity(EncodedWireResult& out)
{
  struct ClearGuard
  {
    WireNormalizer* self;
    ~ClearGuard() { self->clear(); }
  } guard{this};

  loadWire();

  out.has_wire_points = !wire_points_.empty();
  out.has_special_wires = false;
  out.has_terminals = false;

  if (!wire_points_.empty()) {
    setManufacturingGrid();
    loadTerminals();
    sliceBPinsOverlappingITerms();

    populateShapeSearch();
    mergeCollinearSectionsInsidePins();
    splitSectionsForTerminalConnection();

    // Apparent performance trick from the original implementation.
    if (wire_sections_.size() < kMaxNumOfWireSections) {
      splitTtop();
    }

    identifyShorts();
    removeWireLoops();
    identifyTerminalWirePoints();

    out.has_special_wires = has_special_wires_;
    out.has_terminals = !terminals_.empty();

    connection_graph_->relocateShorts(this);
    writeNewEncoding(false, /*defer_commit=*/true);
    if (!terminals_.empty()) {
      encoder_.extractEncoded(out.data, out.opcodes);
    }
  }
}

void WireNormalizer::commitWireConnectivity(dbNet* net,
                                            const EncodedWireResult& in)
{
  if (!in.has_wire_points) {
    return;
  }
  if (in.has_special_wires) {
    net->destroySWires();
  }
  dbWire* wire = net->getWire();
  if (!wire) {
    wire = dbWire::create(net);
  }
  if (in.has_terminals) {
    dbWireEncoder::commitEncoded(wire, in.data, in.opcodes);
  }
  wire->setNormalizedConnectivity(true);
}

void WireNormalizer::setNet(dbNet* net)
{
  net_ = net;
}

const WirePoint& WireNormalizer::wirePoint(const int point_index) const
{
  return wire_points_[point_index];
}

int WireNormalizer::distance(const int fr, const int to) const
{
  return abs(wire_points_[fr].x - wire_points_[to].x)
         + abs(wire_points_[fr].y - wire_points_[to].y);
}

WirePoint& WireNormalizer::wirePoint(const int point_index)
{
  return wire_points_[point_index];
}

WirePoint* WireNormalizer::addWirePoint(int x, int y, dbTechLayer* layer)
{
  return &wire_points_.emplace_back(x, y, layer);
}

void WireNormalizer::addWireSection(const dbShape& s,
                                    const int from_idx,
                                    const int to_idx,
                                    dbTechNonDefaultRule* rule)
{
  bool is_vertical;
  int width;
  if (s.getTechVia() || s.getVia()) {
    is_vertical = false;
    width = 0;
  } else if (wire_points_[from_idx].x != wire_points_[to_idx].x) {
    is_vertical = false;
    width = s.yMax() - s.yMin();
  } else if (wire_points_[from_idx].y != wire_points_[to_idx].y) {
    is_vertical = true;
    width = s.xMax() - s.xMin();
  } else if (s.xMax() - s.xMin() == s.yMax() - s.yMin()) {
    is_vertical = false;
    width = s.xMax() - s.xMin();
  } else {
    is_vertical = false;
    width = 0;
  }
  WireSection x(from_idx,
                to_idx,
                {{s.xMin(), s.yMin(), s.xMax(), s.yMax()},
                 s.getTechLayer(),
                 s.getTechVia(),
                 s.getVia(),
                 rule},
                is_vertical,
                width,
                width / 2);
  wire_sections_.push_back(x);
}

void WireNormalizer::addWireSection(const int k,
                                    const WireSection::Shape& s,
                                    const int from_idx,
                                    const int to_idx,
                                    const int xmin,
                                    const int ymin,
                                    const int xmax,
                                    const int ymax)
{
  const int width = wire_sections_[k].width;
  WireSection x(from_idx,
                to_idx,
                {{xmin, ymin, xmax, ymax},
                 s.getTechLayer(),
                 s.getTechVia(),
                 s.getVia(),
                 s.getRule()},
                wire_sections_[k].is_vertical,
                width,
                width / 2);
  wire_sections_.push_back(x);
}

void WireNormalizer::addITerm(dbITerm* iterm)
{
  candidate_sections_.emplace_back();
  candidate_section_count_.emplace_back();

  Terminal& x = terminals_.emplace_back(iterm);
  x.pt = nullptr;
  x.first_pt = nullptr;
}

void WireNormalizer::addBTerm(dbBTerm* bterm)
{
  candidate_sections_.emplace_back();
  candidate_section_count_.emplace_back();

  Terminal& x = terminals_.emplace_back(bterm);
  x.pt = nullptr;
  x.first_pt = nullptr;
}

void WireNormalizer::addShort(const int i0, const int i1)
{
  shorts_.emplace_back(i0, i1);
}

void WireNormalizer::clear()
{
  shape_search_->clear();

  net_ = nullptr;
  has_special_wires_ = false;
  manufacturing_grid_ = 0;

  wire_sections_.clear();
  wire_points_.clear();
  terminals_.clear();
  shorts_.clear();
  patches_.clear();

  candidate_sections_.clear();
  candidate_section_count_.clear();
  first_for_clear_ = nullptr;

  restart_terminals_.clear();
  last_id_ = -1;
  net_rule_ = nullptr;
  path_rule_ = nullptr;
  need_short_wire_id_ = false;
  path_ext_.reset();
  encoder_.clear();
  new_wire_ = nullptr;
}

void WireNormalizer::setManufacturingGrid()
{
  dbTech* tech = net_->getBlock()->getTech();
  manufacturing_grid_
      = tech->hasManufacturingGrid() ? tech->getManufacturingGrid() : 0;
}

void WireNormalizer::loadTerminals()
{
  for (dbITerm* iterm : net_->getITerms()) {
    addITerm(iterm);
  }

  for (dbBTerm* bterm : net_->getBTerms()) {
    addBTerm(bterm);
  }
}

void WireNormalizer::loadSWire(dbNet* net)
{
  dbSet<dbSWire> swires = net->getSWires();
  if (swires.empty()) {
    return;
  }

  has_special_wires_ = true;
  for (dbSWire* sw : swires) {
    for (dbSBox* sbox : sw->getWires()) {
      const Rect rect = sbox->getBox();
      dbTechLayer* layer1 = nullptr;
      dbTechLayer* layer2 = nullptr;
      int x1, y1, x2, y2;
      dbShape shape;
      if (sbox->isVia()) {
        x1 = rect.xCenter();
        x2 = x1;
        y1 = rect.yCenter();
        y2 = y1;
        if (dbTechVia* tech_via = sbox->getTechVia()) {
          layer1 = tech_via->getTopLayer();
          layer2 = tech_via->getBottomLayer();
          shape.setVia(tech_via, rect);
        } else {
          dbVia* via = sbox->getBlockVia();
          layer1 = via->getTopLayer();
          layer2 = via->getBottomLayer();
          shape.setVia(via, rect);
        }
      } else {
        if (rect.getDir() == horizontal) {
          y1 = rect.yCenter();
          y2 = y1;
          x1 = rect.xMin() + (rect.yMax() - y1);
          x2 = rect.xMax() - (rect.yMax() - y1);
        } else {
          x1 = rect.xCenter();
          x2 = x1;
          y1 = rect.yMin() + (rect.xMax() - x1);
          y2 = rect.yMax() - (rect.xMax() - x1);
        }
        layer1 = sbox->getTechLayer();
        layer2 = layer1;
        shape.setSegment(layer1, rect);
      }

      if (wire_points_.empty() || layer1 != wire_points_.back().layer
          || x1 != wire_points_.back().x || y1 != wire_points_.back().y) {
        addWirePoint(x1, y1, layer1);
      }

      addWirePoint(x2, y2, layer2);
      addWireSection(shape, wire_points_.size() - 2, wire_points_.size() - 1);
    }
  }
}

void WireNormalizer::loadWire()
{
  odb::dbWire* wire = net_->getWire();

  if (!wire) {
    return;
  }

  dbWirePathItr pitr;
  dbWirePath path;
  pitr.begin(wire);
  while (pitr.getNextPath(path)) {
    if (wire_points_.empty() || path.layer != wire_points_.back().layer
        || path.point.getX() != wire_points_.back().x
        || path.point.getY() != wire_points_.back().y) {
      addWirePoint(path.point.getX(), path.point.getY(), path.layer);
    }
    dbWirePathShape pathShape;
    while (pitr.getNextShape(pathShape)) {
      addWirePoint(
          pathShape.point.getX(), pathShape.point.getY(), pathShape.layer);
      addWireSection(pathShape.shape,
                     wire_points_.size() - 2,
                     wire_points_.size() - 1,
                     path.rule);
    }
  }

  loadPatches(wire);
  loadSWire(wire->getNet());
}

void WireNormalizer::loadPatches(dbWire* wire)
{
  dbWireDecoder decoder;
  decoder.begin(wire);
  Point origin;
  while (true) {
    const dbWireDecoder::OpCode opcode = decoder.next();
    if (opcode == dbWireDecoder::END_DECODE) {
      break;
    }
    if (opcode == dbWireDecoder::POINT) {
      int x;
      int y;
      decoder.getPoint(x, y);
      origin = {x, y};
    } else if (opcode == dbWireDecoder::POINT_EXT) {
      int x;
      int y;
      int ext;
      decoder.getPoint(x, y, ext);
      origin = {x, y};
    } else if (opcode == dbWireDecoder::RECT) {
      int xlo;
      int ylo;
      int xhi;
      int yhi;
      decoder.getRect(xlo, ylo, xhi, yhi);
      patches_.push_back({
          .origin = origin,
          .layer = decoder.getLayer(),
          .offsets = Rect(xlo, ylo, xhi, yhi),
      });
    }
  }
  std::ranges::stable_sort(patches_, {}, &WirePatch::origin);
}

void WireNormalizer::splitBySj(const int j,
                               const int rt,
                               const int sjxMin,
                               const int sjyMin,
                               const int sjxMax,
                               const int sjyMax)
{
  WireSection::Shape* sj = &(wire_sections_[j].shape);
  const ShapeSearch::Type type
      = sj->isVia() ? ShapeSearch::Type::kVia : ShapeSearch::Type::kWire;
  shape_search_->searchStart(rt, {sjxMin, sjyMin, sjxMax, sjyMax}, type);
  int klast = -1;
  int k;
  while (shape_search_->searchNext(&k)) {
    if (k == klast || k == j) {
      continue;
    }
    if (wire_sections_[j].to_idx == wire_sections_[k].from_idx
        || wire_sections_[j].from_idx == wire_sections_[k].to_idx) {
      continue;
    }
    sj = &(wire_sections_[j].shape);
    if (!sj->isVia()
        && wire_sections_[j].is_vertical == wire_sections_[k].is_vertical) {
      continue;
    }
    const WireSection::Shape* sk = &(wire_sections_[k].shape);
    if (sk->isVia()) {
      continue;
    }
    int x;
    int y;
    if (wire_sections_[k].is_vertical) {
      if (sjyMin - sk->yMin() < wire_sections_[k].width) {
        continue;
      }
      if (sk->yMax() - sjyMax < wire_sections_[k].width) {
        continue;
      }
      x = wire_points_[wire_sections_[k].from_idx].x;
      y = wire_points_[wire_sections_[j].from_idx].y;
    } else {
      if (sjxMin - sk->xMin() < wire_sections_[k].width) {
        continue;
      }
      if (sk->xMax() - sjxMax < wire_sections_[k].width) {
        continue;
      }
      x = wire_points_[wire_sections_[j].from_idx].x;
      y = wire_points_[wire_sections_[k].from_idx].y;
    }
    klast = k;

    splitWireSection(k, Point(x, y));
  }
}

// A router can leave vertices on a straight run of wire inside a pin. They
// add no geometry, but each of them binds the terminal, and the extractor
// then sees the pin at several points of one run. Merge the sections of such
// a run into one; the split pass then gives the pin its single point, at the
// middle of the contact.
void WireNormalizer::mergeCollinearSectionsInsidePins()
{
  MergeState state;
  state.point_sections.resize(wire_points_.size());
  for (int k = 0; k < wire_sections_.size(); k++) {
    state.point_sections[wire_sections_[k].from_idx].push_back(k);
    state.point_sections[wire_sections_[k].to_idx].push_back(k);
  }
  state.removed_points.assign(wire_points_.size(), false);
  state.removed_sections.assign(wire_sections_.size(), false);

  for (int i = 0; i < terminals_.size(); i++) {
    identifyCandidateSections(i);

    const std::span<const CandidateSection> candidates(
        candidate_sections_[i].data(), candidate_section_count_[i]);

    for (const CandidateSection& candidate : candidates) {
      if (state.removed_sections[candidate.index]) {
        continue;
      }

      const int from_idx = wire_sections_[candidate.index].from_idx;
      const int to_idx = wire_sections_[candidate.index].to_idx;

      for (const int point_index : {from_idx, to_idx}) {
        const WirePoint& point = wire_points_[point_index];

        if (candidate.routing_level == point.layer->getRoutingLevel()
            && candidate.terminal_box.intersects(Point(point.x, point.y))) {
          mergeSectionsAt(point_index, state);
        }
      }
    }
  }

  if (state.merged) {
    removeMergedSectionsAndPoints(state);
  }
}

// Merges the two sections meeting at the point when they run straight
// through it with the same width and rule, and drops the point.
void WireNormalizer::mergeSectionsAt(const int point_index, MergeState& state)
{
  if (state.removed_points[point_index]) {
    return;
  }

  std::vector<int> live_sections;
  for (const int k : state.point_sections[point_index]) {
    if (!state.removed_sections[k]) {
      live_sections.push_back(k);
    }
  }
  if (live_sections.size() != 2) {
    return;
  }

  const int a_index = live_sections[0];
  const int b_index = live_sections[1];
  const WireSection& a = wire_sections_[a_index];
  const WireSection& b = wire_sections_[b_index];

  if (a.shape.isVia() || b.shape.isVia() || a.is_vertical != b.is_vertical
      || a.width != b.width || a.shape.getRule() != b.shape.getRule()) {
    return;
  }

  const int a_other = (a.from_idx == point_index) ? a.to_idx : a.from_idx;
  const int b_other = (b.from_idx == point_index) ? b.to_idx : b.from_idx;
  const WirePoint& point = wire_points_[point_index];
  const WirePoint& a_end = wire_points_[a_other];
  const WirePoint& b_end = wire_points_[b_other];

  // Straight through: along the run, the point lies between the other ends.
  const int a_coord = a.is_vertical ? a_end.y : a_end.x;
  const int b_coord = a.is_vertical ? b_end.y : b_end.x;
  const int coord = a.is_vertical ? point.y : point.x;
  const bool straight = (a_coord < coord && coord < b_coord)
                        || (b_coord < coord && coord < a_coord);
  if (!straight) {
    return;
  }

  const Rect merged_rect(std::min(a.shape.xMin(), b.shape.xMin()),
                         std::min(a.shape.yMin(), b.shape.yMin()),
                         std::max(a.shape.xMax(), b.shape.xMax()),
                         std::max(a.shape.yMax(), b.shape.yMax()));
  const WireSection::Shape merged_shape(
      merged_rect, a.shape.getTechLayer(), nullptr, nullptr, a.shape.getRule());
  const bool is_vertical = a.is_vertical;
  const int width = a.width;
  const int default_ext = a.default_ext;

  // The references above die here: the vector may grow.
  wire_sections_.emplace_back(
      a_other, b_other, merged_shape, is_vertical, width, default_ext);
  const int merged_index = wire_sections_.size() - 1;

  state.removed_sections[a_index] = true;
  state.removed_sections[b_index] = true;
  state.removed_sections.push_back(false);
  state.removed_points[point_index] = true;
  state.point_sections[a_other].push_back(merged_index);
  state.point_sections[b_other].push_back(merged_index);
  state.merged = true;
}

// Rebuilds the points and sections without the dropped ones, and the shape
// search with them.
void WireNormalizer::removeMergedSectionsAndPoints(const MergeState& state)
{
  std::vector<int> new_point_index(wire_points_.size(), -1);
  std::vector<WirePoint> points;
  points.reserve(wire_points_.capacity());
  for (int i = 0; i < wire_points_.size(); i++) {
    if (state.removed_points[i]) {
      continue;
    }
    const WirePoint& point = wire_points_[i];
    new_point_index[i] = points.size();
    points.emplace_back(point.x, point.y, point.layer);
  }

  std::vector<WireSection> sections;
  sections.reserve(wire_sections_.capacity());
  for (int k = 0; k < wire_sections_.size(); k++) {
    if (state.removed_sections[k]) {
      continue;
    }
    const WireSection& section = wire_sections_[k];
    sections.emplace_back(new_point_index[section.from_idx],
                          new_point_index[section.to_idx],
                          section.shape,
                          section.is_vertical,
                          section.width,
                          section.default_ext);
  }

  wire_points_.swap(points);
  wire_sections_.swap(sections);

  shape_search_->clear();
  populateShapeSearch();
}

// A terminal binds only to wire points, but a route can run along or across
// a pin without having one there. Give such a terminal a point on a section
// that touches the pin.
void WireNormalizer::splitSectionsForTerminalConnection()
{
  for (int i = 0; i < terminals_.size(); i++) {
    // Identify candidates as we go so that we capture a previous split.
    identifyCandidateSections(i);

    if (terminalContainsWirePoint(i)) {
      continue;
    }

    const std::span<const CandidateSection> candidates(
        candidate_sections_[i].data(), candidate_section_count_[i]);

    for (const CandidateSection& candidate : candidates) {
      const std::optional<Point> split_point = findSplitPoint(candidate);

      if (split_point) {
        splitWireSection(candidate.index, *split_point);
        break;
      }
    }
  }
}

std::optional<Point> WireNormalizer::findSplitPoint(
    const CandidateSection& candidate) const
{
  const WireSection& wire_section = wire_sections_[candidate.index];

  if (wire_section.shape.isVia()) {
    return std::nullopt;
  }

  const Rect& pin = candidate.terminal_box;
  const Rect& section_shape = wire_section.shape.rect();

  // The shape search still holds a section's original extent
  // after a split for an earlier terminal was made, so a
  // candidate may no longer touch the pin.
  if (!pin.intersects(section_shape)) {
    return std::nullopt;
  }

  const Rect contact = pin.intersect(section_shape);

  const WirePoint& from = wire_points_[wire_section.from_idx];
  const WirePoint& to = wire_points_[wire_section.to_idx];
  const Point from_point(from.x, from.y);
  const Point to_point(to.x, to.y);

  // This automatically sets the axis correctly, so we only
  // need to adjust one of the coordinates.
  Point split_point = from_point;
  if (wire_section.is_vertical) {
    split_point.setY(computeSnappedCenter(contact.yMin(), contact.yMax()));
  } else {
    split_point.setX(computeSnappedCenter(contact.xMin(), contact.xMax()));
  }

  const Rect center_line(from_point, to_point);

  // Odd, but can happen: the pin touches only the extension of the route, or
  // the contact is centered on an end point. The end point serves either way,
  // so no splitting is required.
  if (!center_line.intersects(split_point)
      || (split_point == from_point || split_point == to_point)) {
    return std::nullopt;
  }

  return split_point;
}

int WireNormalizer::computeSnappedCenter(const int min, const int max) const
{
  const int center = (min + max) / 2;

  if (manufacturing_grid_ <= 0) {
    return center;
  }

  const int grid_steps = static_cast<int>(
      std::lround(static_cast<double>(center) / manufacturing_grid_));

  return grid_steps * manufacturing_grid_;
}

// The target section keeps the part up to the new point and
// a new section takes the rest.
void WireNormalizer::splitWireSection(const int section_index, const Point& at)
{
  WireSection& wire_section = wire_sections_[section_index];
  const WirePoint& from = wire_points_[wire_section.from_idx];
  const WirePoint& to = wire_points_[wire_section.to_idx];
  dbTechLayer* layer = from.layer;
  const int end_to = wire_section.to_idx;
  const int half_width = wire_section.width / 2;

  int x_min = wire_section.shape.xMin();
  int y_min = wire_section.shape.yMin();
  int x_max = wire_section.shape.xMax();
  int y_max = wire_section.shape.yMax();

  if (wire_section.is_vertical) {
    if (from.y < to.y) {
      wire_section.shape.setYmax(at.y() + half_width);
      y_min = at.y() - half_width;
    } else {
      wire_section.shape.setYmin(at.y() - half_width);
      y_max = at.y() + half_width;
    }
  } else {
    if (from.x < to.x) {
      wire_section.shape.setXmax(at.x() + half_width);
      x_min = at.x() - half_width;
    } else {
      wire_section.shape.setXmin(at.x() - half_width);
      x_max = at.x() + half_width;
    }
  }

  addWirePoint(at.x(), at.y(), layer);
  wire_section.to_idx = wire_points_.size() - 1;
  addWireSection(section_index,
                 wire_section.shape,
                 wire_section.to_idx,
                 end_to,
                 x_min,
                 y_min,
                 x_max,
                 y_max);

  shape_search_->addShape(layer->getRoutingLevel(),
                          {x_min, y_min, x_max, y_max},
                          ShapeSearch::Type::kWire,
                          wire_sections_.size() - 1);
}

// Split the top of every T so that the junction becomes a wire point.
// Without the split, the junction stays a short.
void WireNormalizer::splitTtop()
{
  for (size_t j = 0; j < wire_sections_.size(); j++) {
    WireSection::Shape* sj = &(wire_sections_[j].shape);
    if (sj->isVia()) {
      dbTechLayer* layb = nullptr;
      dbTechLayer* layt = nullptr;
      dbSet<dbBox> boxes;
      if (dbTechVia* tv = sj->getTechVia()) {
        layb = tv->getBottomLayer();
        layt = tv->getTopLayer();
        boxes = tv->getBoxes();
      } else {
        dbVia* vv = sj->getVia();
        layb = vv->getBottomLayer();
        layt = vv->getTopLayer();
        boxes = vv->getBoxes();
      }
      const int via_x = wire_points_[wire_sections_[j].from_idx].x;
      const int via_y = wire_points_[wire_sections_[j].from_idx].y;
      for (dbBox* b : boxes) {
        if (b->getTechLayer() == layb) {
          splitBySj(j,
                    layb->getRoutingLevel(),
                    via_x + b->xMin(),
                    via_y + b->yMin(),
                    via_x + b->xMax(),
                    via_y + b->yMax());
        } else if (b->getTechLayer() == layt) {
          splitBySj(j,
                    layt->getRoutingLevel(),
                    via_x + b->xMin(),
                    via_y + b->yMin(),
                    via_x + b->xMax(),
                    via_y + b->yMax());
        }
      }
    } else {
      const int rt = sj->getTechLayer()->getRoutingLevel();
      splitBySj(j, rt, sj->xMin(), sj->yMin(), sj->xMax(), sj->yMax());
    }
  }
}

void WireNormalizer::setSring()
{
  for (const Short& rcshort : shorts_) {
    if (rcshort.skip) {
      continue;
    }
    WirePoint* pfr = &wire_points_[rcshort.i0];
    WirePoint* pto = &wire_points_[rcshort.i1];
    if (pfr == pto) {
      continue;
    }
    if (pfr->next_in_short_ring && !pto->next_in_short_ring) {
      pto->next_in_short_ring = pfr->next_in_short_ring;
      pfr->next_in_short_ring = pto;
    } else if (pto->next_in_short_ring && !pfr->next_in_short_ring) {
      pfr->next_in_short_ring = pto->next_in_short_ring;
      pto->next_in_short_ring = pfr;
    } else if (!pfr->next_in_short_ring && !pto->next_in_short_ring) {
      pfr->next_in_short_ring = pto;
      pto->next_in_short_ring = pfr;
    } else {
      WirePoint* x = pfr->next_in_short_ring;
      while (x->next_in_short_ring != pfr && x != pto) {
        x = x->next_in_short_ring;
      }
      if (x == pto) {
        continue;
      }
      x->next_in_short_ring = pto;
      x = pto;
      while (x->next_in_short_ring != pto) {
        x = x->next_in_short_ring;
      }
      x->next_in_short_ring = pfr;
    }
  }
}

// A bterm shape may overlap with an iterm shape. In such cases we
// resolve that overlap by slicing the bterm shape into a smaller
// rect. The true result of that slice may be a polygon, however,
// we ignore one portion of the resulting slice for simplicity:
//
// Overlap:                  True slice:            What we keep:
// iterm
// +-----------+
// |           |
// |     +-----+-----+             +-----+                +-----+
// |     |     |     |             |     |                |     |
// |     |     |     |             |     |                |     |
// +-----+-----+     |       +-----+     |                |     |
//       |           |       |           |                |     |
//       +-----------+       +-----------+                +-----+
//       bterm
//
// The final trimmed shape depends only on the order of the four branches:
// right, left, up, down. The first one that matches wins. Nothing looks at
// where the wire enters the bterm, so, if it enters through the dropped part
// of the shape, the candidate search for this bterm looks in the wrong place.
void WireNormalizer::sliceBPinsOverlappingITerms()
{
  for (Terminal& term : terminals_) {
    if (term.iterm) {
      continue;
    }
    dbBTerm* bterm = term.bterm;
    dbShape pin;
    if (!bterm->getFirstPin(pin) || pin.isVia()) {
      continue;
    }
    const Rect rectb = pin.getBox();
    const int rtlb = pin.getTechLayer()->getRoutingLevel();
    bool sliceDone = false;
    for (int k = 0; !sliceDone && k < terminals_.size(); k++) {
      Terminal* tx = &terminals_[k];
      if (tx->bterm) {
        continue;
      }
      dbMTerm* mterm = tx->iterm->getMTerm();
      const dbTransform transform = tx->iterm->getInst()->getTransform();
      for (dbMPin* mpin : mterm->getMPins()) {
        for (dbBox* box : mpin->getGeometry()) {
          Rect recti = box->getBox();
          transform.apply(recti);
          if (box->isVia()) {
            dbTechVia* tv = box->getTechVia();
            int rtli = tv->getTopLayer()->getRoutingLevel();
            if (rtli <= 1) {
              continue;
            }
            if (rtli != rtlb) {
              rtli = tv->getBottomLayer()->getRoutingLevel();
              if (rtli == 0 || rtli != rtlb) {
                continue;
              }
            }
          } else {
            const int rtli = box->getTechLayer()->getRoutingLevel();
            if (rtli != rtlb) {
              continue;
            }
          }
          if (recti.contains(rectb)) {
            logger_->error(ODB,
                           420,
                           "Cannot resolve full overlap between instance "
                           "terminal and block terminal.");
          }

          if (!recti.overlaps(rectb)) {
            continue;
          }
          int x1 = rectb.xMin();
          int y1 = rectb.yMin();
          int x2 = rectb.xMax();
          int y2 = rectb.yMax();
          if (x2 > recti.xMax() && x1 > recti.xMin()) {
            x1 = recti.xMax();
          } else if (x1 < recti.xMin() && x2 < recti.xMax()) {
            x2 = recti.xMin();
          } else if (y2 > recti.yMax() && y1 > recti.yMin()) {
            y1 = recti.yMax();
          } else if (y1 < recti.yMin() && y2 < recti.yMax()) {
            y2 = recti.yMin();
          }

          // We shrink by one unit so that the slice never touches the iterm.
          // Trick from the original implementation: we use Rect::reset instead
          // of the Rect ctor, because the latter sorts the corners and for a
          // slice only one unit wide, it would cause the slice to touch the
          // iterm again.
          Rect sliced_bpin_box;
          sliced_bpin_box.reset(x1 + 1, y1 + 1, x2 - 1, y2 - 1);

          term.sliced_bpin_box = sliced_bpin_box;
          sliceDone = true;
        }
      }
    }
  }
}

void WireNormalizer::populateShapeSearch()
{
  for (size_t j = 0; j < wire_sections_.size(); j++) {
    WireSection::Shape* s = &(wire_sections_[j].shape);
    if (s->isVia()) {
      const int via_x = wire_points_[wire_sections_[j].from_idx].x;
      const int via_y = wire_points_[wire_sections_[j].from_idx].y;

      dbTechLayer* layb = nullptr;
      dbTechLayer* layt = nullptr;
      dbSet<dbBox> boxes;
      if (dbTechVia* tv = s->getTechVia()) {
        layb = tv->getBottomLayer();
        layt = tv->getTopLayer();
        boxes = tv->getBoxes();
      } else {
        dbVia* vv = s->getVia();
        layb = vv->getBottomLayer();
        layt = vv->getTopLayer();
        boxes = vv->getBoxes();
      }
      const int rt_b = layb->getRoutingLevel();
      const int rt_t = layt->getRoutingLevel();
      for (dbBox* b : boxes) {
        if (b->getTechLayer() == layb) {
          shape_search_->addShape(rt_b,
                                  {via_x + b->xMin(),
                                   via_y + b->yMin(),
                                   via_x + b->xMax(),
                                   via_y + b->yMax()},
                                  ShapeSearch::Type::kVia,
                                  j);
        } else if (b->getTechLayer() == layt) {
          shape_search_->addShape(rt_t,
                                  {via_x + b->xMin(),
                                   via_y + b->yMin(),
                                   via_x + b->xMax(),
                                   via_y + b->yMax()},
                                  ShapeSearch::Type::kVia,
                                  j);
        }
      }

    } else {
      const int rt = s->getTechLayer()->getRoutingLevel();
      shape_search_->addShape(rt, s->rect(), ShapeSearch::Type::kWire, j);
    }
  }
}

void WireNormalizer::identifyShorts()
{
  for (int j = 0; j < (int) wire_sections_.size() - 1; j++) {
    const WireSection::Shape* s = &(wire_sections_[j].shape);
    const int conn_next
        = (wire_sections_[j].to_idx == wire_sections_[j + 1].from_idx);
    if (s->isVia()) {
      const int via_x = wire_points_[wire_sections_[j].from_idx].x;
      const int via_y = wire_points_[wire_sections_[j].from_idx].y;

      dbTechLayer* layb = nullptr;
      dbTechLayer* layt = nullptr;
      dbSet<dbBox> boxes;
      if (dbTechVia* tv = s->getTechVia()) {
        layb = tv->getBottomLayer();
        layt = tv->getTopLayer();
        boxes = tv->getBoxes();
      } else {
        dbVia* vv = s->getVia();
        layb = vv->getBottomLayer();
        layt = vv->getTopLayer();
        boxes = vv->getBoxes();
      }

      const int rt_b = layb->getRoutingLevel();
      const int rt_t = layt->getRoutingLevel();
      for (dbBox* b : boxes) {
        if (b->getTechLayer() == layb) {
          shape_search_->searchStart(rt_b,
                                     {via_x + b->xMin(),
                                      via_y + b->yMin(),
                                      via_x + b->xMax(),
                                      via_y + b->yMax()},
                                     ShapeSearch::Type::kVia);
        } else if (b->getTechLayer() == layt) {
          shape_search_->searchStart(rt_t,
                                     {via_x + b->xMin(),
                                      via_y + b->yMin(),
                                      via_x + b->xMax(),
                                      via_y + b->yMax()},
                                     ShapeSearch::Type::kVia);
        } else {
          continue;  // cut layer
        }
        int klast = -1;
        int k;
        while (shape_search_->searchNext(&k)) {
          if (k != klast && k > j) {
            if (k == j + 1 && conn_next) {
              continue;
            }
            klast = k;
            connectShapes(j, k);
          }
        }
      }
    } else {
      const int rt = s->getTechLayer()->getRoutingLevel();
      shape_search_->searchStart(rt, s->rect(), ShapeSearch::Type::kWire);
      int klast = -1;
      int k;
      while (shape_search_->searchNext(&k)) {
        if (k != klast && k > j) {
          if (k == j + 1 && conn_next) {
            continue;
          }
          klast = k;
          connectShapes(j, k);
        }
      }
    }
  }
}

void WireNormalizer::removeShortLoops()
{
  connection_graph_->init(wire_points_.size(), shorts_.size());

  // setup paths
  int npath = -1;
  for (size_t j = 0; j < wire_sections_.size(); j++) {
    if (j == 0 || wire_sections_[j].from_idx != wire_sections_[j - 1].to_idx) {
      ++npath;
    }
    connection_graph_->pt(wire_sections_[j].from_idx).path_index = npath;
    connection_graph_->pt(wire_sections_[j].to_idx).path_index = npath;
  }
  npath++;

  // remove shorts to same path
  for (Short& s : shorts_) {
    if (s.skip) {
      continue;
    }
    if (connection_graph_->pt(s.i0).path_index
        == connection_graph_->pt(s.i1).path_index) {
      s.skip = true;
    }
  }

  for (Short& s : shorts_) {
    if (s.skip) {
      continue;
    }
    ConnectionGraph::Edge* e;
    for (e = connection_graph_->pt(s.i0).first_edge; e; e = e->next) {
      if (e->to == s.i1) {
        break;
      }
    }
    if (e) {
      s.skip = true;
      continue;
    }
    e = connection_graph_->newShortEdge(this, s.i0, s.i1);
    ConnectionGraph::Edge* e2
        = connection_graph_->newShortEdge(this, s.i1, s.i0);
    e->wire_short = &s;
    e2->wire_short = &s;
    e->reverse = e2;
    e2->reverse = e;
    e->from = s.i0;
    e->to = s.i1;
    e2->from = s.i1;
    e2->to = s.i0;
    e->visited = false;
    e2->visited = false;
  }

  // remove all short loops
  connection_graph_->clearVisited();

  for (int jstart = 0; jstart < wire_points_.size(); jstart++) {
    ConnectionGraph::Edge* e = connection_graph_->getFirstEdge(jstart);
    if (!e) {
      continue;
    }
    connection_graph_->pt(jstart).visited = true;
    connection_graph_->pt(jstart).descent_edge_index = 0;
    while (e) {
      e->visited = true;
      e->reverse->visited = true;
      ConnectionGraph::Point* pg = &connection_graph_->pt(e->to);
      if (pg->visited) {
        e->skip = true;
        e->reverse->skip = true;
        e->wire_short->skip = true;
        e = connection_graph_->getNextEdge(false);
      } else {
        pg->visited = true;
        pg->descent_edge_index = connection_graph_->descentDepth();
        e = connection_graph_->getNextEdge(true);
      }
    }
  }

  // count components, and remaining loops
  connection_graph_->clearVisited();
  for (int jstart = 0; jstart < wire_points_.size(); jstart++) {
    ConnectionGraph::Edge* e = connection_graph_->getFirstEdge(jstart);
    if (!e) {
      continue;
    }
    connection_graph_->pt(jstart).visited = true;
    connection_graph_->pt(jstart).descent_edge_index = 0;
    while (e) {
      e->visited = true;
      e->reverse->visited = true;
      ConnectionGraph::Point* pg = &connection_graph_->pt(e->to);
      if (pg->visited) {
        e = connection_graph_->getNextEdge(false);
      } else {
        pg->visited = true;
        pg->descent_edge_index = connection_graph_->descentDepth();
        e = connection_graph_->getNextEdge(true);
      }
    }
  }
}

// Here we also build the connection graph.
void WireNormalizer::removeWireLoops()
{
  removeShortLoops();

  // add all path edges
  for (size_t j = 0; j < wire_sections_.size(); j++) {
    connection_graph_->addEdges(
        this, wire_sections_[j].from_idx, wire_sections_[j].to_idx, j);
  }

  // remove loops that have shorts by removing
  // the short with max distance
  // if no shorts, allow the loop to stay;
  // we do not expect any router to have a pure path loop

  bool done = false;
  while (!done) {
    int loop_removed = 0;
    done = true;
    connection_graph_->clearVisited();
    for (int jstart = 0; jstart < wire_points_.size(); jstart++) {
      ConnectionGraph::Edge* e = connection_graph_->getFirstEdge(jstart);
      if (!e) {
        continue;
      }
      connection_graph_->pt(jstart).visited = true;
      connection_graph_->pt(jstart).descent_edge_index = 0;
      while (e) {
        e->visited = true;
        e->reverse->visited = true;
        ConnectionGraph::Point* pg = &connection_graph_->pt(e->to);
        if (pg->visited && pg->descent_edge_index < 0) {
          done = false;
        } else if (pg->visited) {
          int k = pg->descent_edge_index;
          int max_dist = 0;
          int max_k = 0;
          ConnectionGraph::Edge* emax = nullptr;
          for (; k < connection_graph_->descentDepth(); k++) {
            ConnectionGraph::Edge* eloop = connection_graph_->descentEdge(k);
            if (!eloop->wire_short) {
              continue;
            }
            const int dist
                = abs(wirePoint(eloop->from).x - wirePoint(eloop->to).x)
                  + abs(wirePoint(eloop->from).y - wirePoint(eloop->to).y);
            if (dist >= max_dist) {
              max_dist = dist;
              max_k = k;
              emax = eloop;
            }
          }
          if (!emax) {
            done = false;
          } else {
            emax->skip = true;
            emax->reverse->skip = true;
            emax->wire_short->skip = true;
            loop_removed++;
            done = false;
            if (max_k + 1 < connection_graph_->descentDepth()) {
              int k2;
              for (k2 = max_k + 1; k2 < connection_graph_->descentDepth() - 1;
                   k2++) {
                connection_graph_->pt(connection_graph_->descentEdge(k2)->to)
                    .descent_edge_index = -1;
              }
              connection_graph_->setDescentDepth(max_k + 1);
            }
          }
        }
        if (pg->visited) {
          e = connection_graph_->getNextEdge(false);
        } else {
          pg->visited = true;
          pg->descent_edge_index = connection_graph_->descentDepth();
          e = connection_graph_->getNextEdge(true);
        }
      }
    }
    if (!loop_removed) {
      break;
    }
  }

  // report all remaining loops, and count components
  connection_graph_->clearVisited();
  for (int jstart = 0; jstart < wire_points_.size(); jstart++) {
    ConnectionGraph::Edge* e = connection_graph_->getFirstEdge(jstart);
    if (!e) {
      continue;
    }
    connection_graph_->pt(jstart).visited = true;
    connection_graph_->pt(jstart).descent_edge_index = 0;
    while (e) {
      e->visited = true;
      e->reverse->visited = true;
      ConnectionGraph::Point* pg = &connection_graph_->pt(e->to);
      if (pg->visited) {
        e = connection_graph_->getNextEdge(false);
      } else {
        pg->visited = true;
        pg->descent_edge_index = connection_graph_->descentDepth();
        e = connection_graph_->getNextEdge(true);
      }
    }
  }
}

void WireNormalizer::identifyCandidateSections()
{
  for (int i = 0; i < terminals_.size(); i++) {
    identifyCandidateSections(i);
  }
}

void WireNormalizer::identifyCandidateSections(const int terminal_index)
{
  CandidateSections& candidate_sections = candidate_sections_[terminal_index];
  int candidate_section_count = 0;
  Terminal* x = &terminals_[terminal_index];
  if (x->iterm) {
    dbMTerm* mterm = x->iterm->getMTerm();
    const dbTransform transform = x->iterm->getInst()->getTransform();
    for (dbMPin* mpin : mterm->getMPins()) {
      dbSet<dbBox> boxes = mpin->getGeometry();
      for (int ipass = 0; ipass < 2; ipass++) {
        for (dbBox* box : boxes) {
          if (ipass == 1 && box->isVia()) {
            dbTechVia* tv = box->getTechVia();
            const int rt_t = tv->getTopLayer()->getRoutingLevel();
            if (rt_t <= 1) {
              continue;
            }
            Rect rect = box->getBox();
            transform.apply(rect);
            shape_search_->searchStart(rt_t, rect, ShapeSearch::Type::kPin);
            int klast = -1;
            int k;
            while (shape_search_->searchNext(&k)) {
              if (k != klast) {
                klast = k;
                int ii;
                for (ii = 0; ii < candidate_section_count; ii++) {
                  const CandidateSection& candidate_section
                      = candidate_sections[ii];
                  if (k == candidate_section.index) {
                    break;
                  }
                }
                if (ii < candidate_section_count) {
                  continue;
                }
                if (candidate_section_count == kMaxCandidateSections) {
                  break;
                }
                CandidateSection& candidate_section
                    = candidate_sections[candidate_section_count];
                candidate_section.index = k;
                candidate_section.terminal_box = rect;
                candidate_section.routing_level = rt_t;
                candidate_section_count++;
              }
            }
            const int rt_b = tv->getBottomLayer()->getRoutingLevel();
            if (rt_b == 0) {
              continue;
            }
            shape_search_->searchStart(rt_b, rect, ShapeSearch::Type::kPin);
            klast = -1;
            while (shape_search_->searchNext(&k)) {
              if (k != klast) {
                klast = k;
                int ii;
                for (ii = 0; ii < candidate_section_count; ii++) {
                  const CandidateSection& candidate_section
                      = candidate_sections[ii];
                  if (k == candidate_section.index) {
                    break;
                  }
                }
                if (ii < candidate_section_count) {
                  continue;
                }
                if (candidate_section_count == kMaxCandidateSections) {
                  break;
                }
                CandidateSection& candidate_section
                    = candidate_sections[candidate_section_count];
                candidate_section.index = k;
                candidate_section.terminal_box = rect;
                candidate_section.routing_level = rt_b;
                candidate_section_count++;
              }
            }
          } else if (ipass == 0 && !box->isVia()) {
            const int rt = box->getTechLayer()->getRoutingLevel();
            Rect rect = box->getBox();
            transform.apply(rect);
            shape_search_->searchStart(rt, rect, ShapeSearch::Type::kPin);
            int klast = -1;
            int k;
            while (shape_search_->searchNext(&k)) {
              if (k != klast) {
                klast = k;
                int ii;
                for (ii = 0; ii < candidate_section_count; ii++) {
                  const CandidateSection& candidate_section
                      = candidate_sections[ii];
                  if (k == candidate_section.index) {
                    break;
                  }
                }
                if (ii < candidate_section_count
                    && candidate_section_count >= 8) {
                  continue;
                }
                if (candidate_section_count == kMaxCandidateSections) {
                  break;
                }
                CandidateSection& candidate_section
                    = candidate_sections[candidate_section_count];
                candidate_section.index = k;
                candidate_section.terminal_box = rect;
                candidate_section.routing_level = rt;
                candidate_section_count++;
              }
            }
          }
        }
      }
    }  // mpins
  } else {
    // bterm
    dbShape pin;
    if (x->bterm->getFirstPin(pin)) {
      if (pin.isVia()) {
        // TODO
      } else {
        const int rt = pin.getTechLayer()->getRoutingLevel();
        const Rect rect = x->sliced_bpin_box.value_or(pin.getBox());
        shape_search_->searchStart(rt, rect, ShapeSearch::Type::kPin);
        int klast = -1;
        int k;
        while (shape_search_->searchNext(&k)) {
          if (k != klast) {
            klast = k;
            int ii;
            for (ii = 0; ii < candidate_section_count; ii++) {
              const CandidateSection& candidate_section
                  = candidate_sections[ii];
              if (k == candidate_section.index) {
                break;
              }
            }
            if (ii < candidate_section_count) {
              continue;
            }
            if (candidate_section_count == kMaxCandidateSections) {
              break;
            }
            CandidateSection& candidate_section
                = candidate_sections[candidate_section_count];
            candidate_section.index = k;
            candidate_section.terminal_box = rect;
            candidate_section.routing_level = rt;
            candidate_section_count++;
          }
        }
      }
    }
  }
  candidate_section_count_[terminal_index] = candidate_section_count;
}

void WireNormalizer::identifyTerminalWirePoints()
{
  identifyCandidateSections();

  // Build circular linked lists for shorts.
  setSring();

  for (int terminal_index = 0; terminal_index < terminals_.size();
       terminal_index++) {
    connectTerm(terminal_index, false);
  }

  // This is not just a check: as the walk goes, it marks the first point it
  // reaches on each terminal as first_pt and clears them again at the end,
  // restarts from terminals that own several points, and drops extra
  // connections of the driver.
  const bool terminals_connected = checkConnected();

  if (!terminals_connected) {
    for (int terminal_index = 0; terminal_index < terminals_.size();
         terminal_index++) {
      connectTerm(terminal_index, true);
    }
  }

  // make terms of shorted points consistent
  for (int it = 0; it < 5; it++) {
    int cnt = 0;
    for (const Short& rcshort : shorts_) {
      if (rcshort.skip) {
        continue;
      }
      const int i0 = rcshort.i0;
      const int i1 = rcshort.i1;
      if (wire_points_[i0].terminal_index < 0
          && wire_points_[i1].terminal_index >= 0) {
        wire_points_[i0].terminal_index = wire_points_[i1].terminal_index;
        cnt++;
      }
      if (wire_points_[i1].terminal_index < 0
          && wire_points_[i0].terminal_index >= 0) {
        wire_points_[i1].terminal_index = wire_points_[i0].terminal_index;
        cnt++;
      }
    }
    if (!cnt) {
      break;
    }
  }
}

void WireNormalizer::connectShapes(const int j, const int k)
{
  const WireSection::Shape* sa = &(wire_sections_[j].shape);
  const WireSection::Shape* sb = &(wire_sections_[k].shape);
  const int afr = wire_sections_[j].from_idx;
  const int ato = wire_sections_[j].to_idx;
  const int bfr = wire_sections_[k].from_idx;
  const int bto = wire_sections_[k].to_idx;
  const int xlo = std::max(sa->xMin(), sb->xMin());
  const int ylo = std::max(sa->yMin(), sb->yMin());
  const int xhi = std::min(sa->xMax(), sb->xMax());
  const int yhi = std::min(sa->yMax(), sb->yMax());
  int xc = (xlo + xhi) / 2;
  int yc = (ylo + yhi) / 2;
  bool choose_afr = false;
  bool choose_bfr = false;
  if (sa->isVia() && sb->isVia()) {
    if (wire_points_[afr].layer == wire_points_[bfr].layer) {
      choose_afr = true;
      choose_bfr = true;
    } else if (wire_points_[afr].layer == wire_points_[bto].layer) {
      choose_afr = true;
      choose_bfr = false;
    } else if (wire_points_[ato].layer == wire_points_[bfr].layer) {
      choose_afr = false;
      choose_bfr = true;
    } else if (wire_points_[ato].layer == wire_points_[bto].layer) {
      choose_afr = false;
      choose_bfr = false;
    }
  } else if (sa->isVia()) {
    choose_afr = (wire_points_[afr].layer == wire_points_[bfr].layer);
    xc = wire_points_[afr].x;
    yc = wire_points_[afr].y;  // same for afr and ato
    const int dbfr
        = abs(wire_points_[bfr].x - xc) + abs(wire_points_[bfr].y - yc);
    const int dbto
        = abs(wire_points_[bto].x - xc) + abs(wire_points_[bto].y - yc);
    choose_bfr = (dbfr < dbto);
  } else if (sb->isVia()) {
    choose_bfr = (wire_points_[afr].layer == wire_points_[bfr].layer);
    xc = wire_points_[bfr].x;
    yc = wire_points_[bfr].y;
    const int dafr
        = abs(wire_points_[afr].x - xc) + abs(wire_points_[afr].y - yc);
    const int dato
        = abs(wire_points_[ato].x - xc) + abs(wire_points_[ato].y - yc);
    choose_afr = (dafr < dato);
  } else {
    // get distances to the center of intersection region, (xc,yc)
    const int dafr
        = abs(wire_points_[afr].x - xc) + abs(wire_points_[afr].y - yc);
    const int dato
        = abs(wire_points_[ato].x - xc) + abs(wire_points_[ato].y - yc);
    choose_afr = (dafr < dato);
    const int dbfr
        = abs(wire_points_[bfr].x - xc) + abs(wire_points_[bfr].y - yc);
    const int dbto
        = abs(wire_points_[bto].x - xc) + abs(wire_points_[bto].y - yc);
    choose_bfr = (dbfr < dbto);
  }
  int i0 = (choose_afr ? afr : ato);
  int i1 = (choose_bfr ? bfr : bto);
  if (i1 < i0) {
    std::swap(i0, i1);
  }
  addShort(i0, i1);
}

// Whether an end point of one of the terminal's candidate sections lies
// inside the pin box on the pin's routing level.
bool WireNormalizer::terminalContainsWirePoint(const int terminal_index) const
{
  const CandidateSections& candidate_sections
      = candidate_sections_[terminal_index];
  const int candidate_section_count = candidate_section_count_[terminal_index];

  for (int i = 0; i < candidate_section_count; i++) {
    const CandidateSection& candidate_section = candidate_sections[i];
    const WireSection& wire_section = wire_sections_[candidate_section.index];

    for (const int point_index : {wire_section.from_idx, wire_section.to_idx}) {
      const WirePoint& wire_point = wire_points_[point_index];
      const Point point(wire_point.x, wire_point.y);

      if (candidate_section.routing_level == wire_point.layer->getRoutingLevel()
          && candidate_section.terminal_box.intersects(point)) {
        return true;
      }
    }
  }

  return false;
}

void WireNormalizer::connectTerm(const int terminal_index, const bool soft)
{
  const CandidateSections& candidate_sections
      = candidate_sections_[terminal_index];
  const int candidate_section_count = candidate_section_count_[terminal_index];
  if (!candidate_section_count) {
    return;
  }
  for (WirePoint* pc = first_for_clear_; pc; pc = pc->next_for_clear) {
    pc->is_pin_point = false;
    pc->is_connected_to_a_pin_point = false;
  }
  first_for_clear_ = nullptr;

  const bool contains_wire_point = terminalContainsWirePoint(terminal_index);

  for (int ii = 0; ii < candidate_section_count; ii++) {
    const CandidateSection& candidate_section = candidate_sections[ii];
    const int k = candidate_section.index;
    WirePoint* pfr = &wire_points_[wire_sections_[k].from_idx];
    WirePoint* pto = &wire_points_[wire_sections_[k].to_idx];

    Rect pin_box = candidate_section.terminal_box;

    // When a perpendicular wire section touches the pin, we split it
    // to create a wire point where the terminal can bind to. For such
    // situations, we need to extend the geometry of the pin so that it
    // reaches the new wire point.
    if (!contains_wire_point) {
      pin_box = pin_box.bloat(wire_sections_[k].width / 2);
    }

    const Point afr(pfr->x, pfr->y);
    if (candidate_section.routing_level == pfr->layer->getRoutingLevel()
        && pin_box.intersects(afr)) {
      if (!(pfr->is_pin_point || pfr->is_connected_to_a_pin_point)) {
        pfr->next_for_clear = first_for_clear_;
        first_for_clear_ = pfr;
      }
      if (!(pto->is_pin_point || pto->is_connected_to_a_pin_point)) {
        pto->next_for_clear = first_for_clear_;
        first_for_clear_ = pto;
      }
      pfr->is_pin_point = true;
      pfr->is_connected_to_a_pin_point = true;
      pto->is_connected_to_a_pin_point = true;
    }
    const Point ato(pto->x, pto->y);
    if (candidate_section.routing_level == pto->layer->getRoutingLevel()
        && pin_box.intersects(ato)) {
      if (!(pfr->is_pin_point || pfr->is_connected_to_a_pin_point)) {
        pfr->next_for_clear = first_for_clear_;
        first_for_clear_ = pfr;
      }
      if (!(pto->is_pin_point || pto->is_connected_to_a_pin_point)) {
        pto->next_for_clear = first_for_clear_;
        first_for_clear_ = pto;
      }
      pto->is_pin_point = true;
      pto->is_connected_to_a_pin_point = true;
      pfr->is_connected_to_a_pin_point = true;
    }
  }

  for (WirePoint* pc = first_for_clear_; pc; pc = pc->next_for_clear) {
    if (pc->next_in_short_ring) {
      bool is_connected_to_a_pin_point = pc->is_connected_to_a_pin_point;
      for (WirePoint* x = pc->next_in_short_ring; x != pc;
           x = x->next_in_short_ring) {
        if (x->is_connected_to_a_pin_point) {
          is_connected_to_a_pin_point = true;
        }
      }
      if (is_connected_to_a_pin_point) {
        for (WirePoint* x = pc->next_in_short_ring; x != pc;
             x = x->next_in_short_ring) {
          if (!(x->is_pin_point || x->is_connected_to_a_pin_point)) {
            x->next_for_clear = first_for_clear_;
            first_for_clear_ = x;
          }
          x->is_connected_to_a_pin_point = true;
        }
      }
    }
  }

  for (int ii = 0; ii < candidate_section_count; ii++) {
    const CandidateSection& candidate_section = candidate_sections[ii];
    const int k = candidate_section.index;
    WirePoint* pfr = &wire_points_[wire_sections_[k].from_idx];
    WirePoint* pto = &wire_points_[wire_sections_[k].to_idx];
    if (pfr->is_connected_to_a_pin_point) {
      if (!(pto->is_pin_point || pto->is_connected_to_a_pin_point)) {
        pto->next_for_clear = first_for_clear_;
        first_for_clear_ = pto;
      }
      pto->is_connected_to_a_pin_point = true;
    }
    if (pto->is_connected_to_a_pin_point) {
      if (!(pfr->is_pin_point || pfr->is_connected_to_a_pin_point)) {
        pfr->next_for_clear = first_for_clear_;
        first_for_clear_ = pfr;
      }
      pfr->is_connected_to_a_pin_point = true;
    }
  }

  Terminal* x = &terminals_[terminal_index];
  for (int ii = 0; ii < candidate_section_count; ii++) {
    const CandidateSection& candidate_section = candidate_sections[ii];
    const int k = candidate_section.index;
    const int bfr = wire_sections_[k].from_idx;
    const int bto = wire_sections_[k].to_idx;
    const bool cfr = wire_points_[bfr].is_pin_point;
    const bool cto = wire_points_[bto].is_pin_point;
    if (soft && !cfr && !cto) {
      if (!(wire_points_[bfr].is_connected_to_a_pin_point
            || wire_points_[bto].is_connected_to_a_pin_point)) {
        connectTermSoft(terminal_index,
                        candidate_section.routing_level,
                        candidate_section.terminal_box,
                        candidate_section.index);
      }
      continue;
    }
    if (cfr && !cto) {
      WirePoint* pt = &wire_points_[bfr];
      const WirePoint* pother = &wire_points_[bto];
      if (pt->terminal_index == terminal_index) {
        continue;
      }
      if (pt->terminal_index >= 0 && pt->terminal_alternative_point
          && pt->terminal_alternative_point->terminal_index < 0) {
        const int oldt = pt->terminal_index;
        terminals_[oldt].removePoint(pt);
        pt->terminal_alternative_point->terminal_index = oldt;
        terminals_[oldt].addPoint(pt->terminal_alternative_point);
        pt->terminal_index = -1;
      }
      if (pt->terminal_index >= 0
          && pt->terminal_index == pother->terminal_index) {
        // override old connection if it is on the other
        terminals_[pt->terminal_index].removePoint(pt);
        pt->terminal_index = -1;
      }
      if (pt->terminal_index >= 0) {
        logger_->error(ODB,
                       390,
                       "Could not normalize the connectivity of net {}. It "
                       "shorts to another terminal at wire point ({} {}).",
                       net_->getName(),
                       pt->x,
                       pt->y);
      }
      pt->terminal_index = terminal_index;
      x->addPoint(pt);

    } else if (cto && !cfr) {
      WirePoint* pt = &wire_points_[bto];
      const WirePoint* pother = &wire_points_[bfr];
      if (pt->terminal_index == terminal_index) {
        continue;
      }
      if (pt->terminal_index >= 0 && pt->terminal_alternative_point
          && pt->terminal_alternative_point->terminal_index < 0) {
        const int oldt = pt->terminal_index;
        terminals_[oldt].removePoint(pt);
        pt->terminal_alternative_point->terminal_index = oldt;
        terminals_[oldt].addPoint(pt->terminal_alternative_point);
        pt->terminal_index = -1;
      }
      if (pt->terminal_index >= 0
          && pt->terminal_index == pother->terminal_index) {
        // override old connection if it is on the other
        terminals_[pt->terminal_index].removePoint(pt);
        pt->terminal_index = -1;
      }
      if (pt->terminal_index >= 0) {
        logger_->error(ODB,
                       391,
                       "Could not normalize the connectivity of net {}. It "
                       "shorts to another terminal at wire point ({} {}).",
                       net_->getName(),
                       pt->x,
                       pt->y);
      }
      pt->terminal_index = terminal_index;
      x->addPoint(pt);

    } else if (cfr && cto) {
      if (wire_points_[bfr].terminal_index == terminal_index
          || wire_points_[bto].terminal_index == terminal_index) {
        continue;
      }
      if (wire_points_[bfr].terminal_index >= 0
          && wire_points_[bto].terminal_index < 0) {
        WirePoint* pt = &wire_points_[bto];
        pt->terminal_index = terminal_index;
        x->addPoint(pt);
        continue;
      }
      WirePoint* pt = &wire_points_[bfr];
      WirePoint* pother = &wire_points_[bto];
      if (pt->terminal_index >= 0 && pt->terminal_alternative_point
          && pt->terminal_alternative_point->terminal_index < 0) {
        const int oldt = pt->terminal_index;
        terminals_[oldt].removePoint(pt);
        pt->terminal_alternative_point->terminal_index = oldt;
        terminals_[oldt].addPoint(pt->terminal_alternative_point);
        pt->terminal_index = -1;
      }
      if (pt->terminal_index >= 0
          && pt->terminal_index == pother->terminal_index) {
        // override old connection if it is on the other
        terminals_[pt->terminal_index].removePoint(pt);
        pt->terminal_index = -1;
      }
      if (pt->terminal_index >= 0) {
        logger_->error(ODB,
                       392,
                       "Could not normalize the connectivity of net {}. It "
                       "shorts to another terminal at wire point ({} {}).",
                       net_->getName(),
                       pt->x,
                       pt->y);
      }
      pt->terminal_index = terminal_index;
      x->addPoint(pt);
      pt->terminal_alternative_point = pother;
    }
  }
  for (WirePoint* pc = first_for_clear_; pc; pc = pc->next_for_clear) {
    pc->is_pin_point = false;
    pc->is_connected_to_a_pin_point = false;
  }
  first_for_clear_ = nullptr;
}

void WireNormalizer::connectTermSoft(const int terminal_index,
                                     const int rt,
                                     const Rect& rect,
                                     const int k)
{
  const WireSection::Shape* sb = &(wire_sections_[k].shape);
  const int bfr = wire_sections_[k].from_idx;
  const int bto = wire_sections_[k].to_idx;
  const int xlo = std::max(rect.xMin(), sb->xMin());
  const int ylo = std::max(rect.yMin(), sb->yMin());
  const int xhi = std::min(rect.xMax(), sb->xMax());
  const int yhi = std::min(rect.yMax(), sb->yMax());
  const int xc = (xlo + xhi) / 2;
  const int yc = (ylo + yhi) / 2;
  bool choose_bfr = false;
  bool has_alt = true;
  if (sb->isVia()) {
    choose_bfr = (rt == wire_points_[bfr].layer->getRoutingLevel());
    has_alt = false;
  } else {
    const int dbfr
        = abs(wire_points_[bfr].x - xc) + abs(wire_points_[bfr].y - yc);
    const int dbto
        = abs(wire_points_[bto].x - xc) + abs(wire_points_[bto].y - yc);
    choose_bfr = (dbfr < dbto);
    if (abs(dbfr - dbto) > 5000) {
      has_alt = false;
    }
  }
  WirePoint* pt = &wire_points_[choose_bfr ? bfr : bto];
  WirePoint* pother = &wire_points_[choose_bfr ? bto : bfr];
  if (pt->terminal_index == terminal_index) {
    return;
  }

  // This was needed in a case where a square patch
  // of M1 was used to connect pins A and B of an instance.
  // The original input def looked like:
  // NEW M1 ( 2090900 1406000 ) ( * 1406000 ) NEW M1 ...
  // In this case we get two wire_points_[] points, that have identical
  // x,y,layer, and we connect one iterm to each.
  if (pt->terminal_index >= 0 && wire_points_[bfr].x == wire_points_[bto].x
      && wire_points_[bfr].y == wire_points_[bto].y) {
    // if wire shape k is an isolated square,
    // then connect to other point if available
    if (pother->terminal_index == terminal_index) {
      return;  // already connected
    }
    if (pother->terminal_index < 0) {
      pt = pother;
      has_alt = false;
    }
  }

  // override old connection if it is on the other
  if (pt->terminal_index >= 0 && pother->terminal_index == pt->terminal_index) {
    terminals_[pt->terminal_index].removePoint(pt);
    pt->terminal_index = -1;
  }

  if (pt->terminal_index >= 0 && pother->terminal_index < 0
      && pt->layer == pother->layer) {
    const int dist = abs(pt->x - pother->x) + abs(pt->y - pother->y);
    if (dist < 5000) {
      pt = pother;
      has_alt = false;
    }
  }

  if (pt->terminal_index >= 0) {
    return;  // skip soft if conflicts with hard
  }
  pt->terminal_index = terminal_index;
  Terminal* x = &terminals_[terminal_index];
  x->addPoint(pt);
  if (has_alt) {
    pt->terminal_alternative_point = pother;
  }
}

// find a driver iterm, or any bterm, or any iterm, or default to the first
// point
int WireNormalizer::getStartNode()
{
  dbITerm* it_drv;
  dbBTerm* bt_drv;
  findDriver(&it_drv, &bt_drv);
  for (const Terminal& x : terminals_) {
    if (x.iterm == it_drv && x.bterm == bt_drv) {
      if (!x.pt) {
        break;
      }

      return (x.pt - wire_points_.data());
    }
  }

  // On a 3D-IC design, the starting point of an input bump net is the bump
  // iterm even though such a net does have a bterm. The bterm has no geometry
  // and only serves to represent the logical connectivity. The following code
  // will NOT work if a die with such a net is loaded independently as a 2D
  // design. This will need to be revisited.
  if (bt_drv && bt_drv->getBPins().empty()) {
    dbChipBump* chip_bump = bt_drv->getChipBump();

    if (chip_bump) {
      dbInst* bump = chip_bump->getInst();

      for (const Terminal& rc_term : terminals_) {
        dbITerm* iterm = rc_term.iterm;

        if (iterm && (iterm->getInst() == bump) && rc_term.pt) {
          return (rc_term.pt - wire_points_.data());
        }
      }
    }
  }

  return 0;
}

void WireNormalizer::findDriver(dbITerm** iterm, dbBTerm** bterm)
{
  *iterm = nullptr;
  *bterm = nullptr;
  dbSet<dbITerm> iterms = net_->getITerms();
  dbITerm* it_inout = nullptr;
  for (dbITerm* it : iterms) {
    if (it->getIoType() == dbIoType::OUTPUT) {
      *iterm = it;
      return;
    }
    if (it->getIoType() == dbIoType::INOUT && !it_inout) {
      it_inout = it;
    }
  }
  dbSet<dbBTerm> bterms = net_->getBTerms();
  dbBTerm* bt_inout = nullptr;
  for (dbBTerm* bt : bterms) {
    if (bt->getIoType() == dbIoType::INPUT) {
      *bterm = bt;
      return;
    }
    if (bt->getIoType() == dbIoType::INOUT && !bt_inout) {
      bt_inout = bt;
    }
  }
  if (bt_inout) {
    *bterm = bt_inout;
  } else if (it_inout) {
    *iterm = it_inout;
  } else if (!bterms.empty()) {
    *bterm = *bterms.begin();
  } else if (!iterms.empty()) {
    *iterm = *iterms.begin();
  }
}

bool WireNormalizer::checkConnected()
{
  for (const Terminal& x : terminals_) {
    if (x.pt == nullptr) {
      return false;
    }
  }
  if (terminals_.empty()) {
    return true;
  }
  int jstart = getStartNode();
  Terminal* xstart = nullptr;
  if (wire_points_[jstart].terminal_index >= 0) {
    Terminal* x = &terminals_[wire_points_[jstart].terminal_index];
    xstart = x;
    restart_terminals_.push_back(x);
  }
  connection_graph_->clearVisited();
  if (!connection_graph_->dfsStart(jstart)) {
    return false;
  }
  int tstack0 = 0;
  while (true) {
    // do a physically-connected subtree
    int jfr, jto, k;
    bool is_short, is_loop;
    while (connection_graph_->dfsNext(&jfr, &jto, &k, &is_short, &is_loop)) {
      if (wire_points_[jto].terminal_index >= 0) {
        Terminal* x = &terminals_[wire_points_[jto].terminal_index];
        if (x == xstart && !is_short) {
          // removing multi-connection at driver
          terminals_[wire_points_[jto].terminal_index].removePoint(
              &wire_points_[jto]);
          wire_points_[jto].terminal_index = -1;
          wire_points_[jto].terminal_alternative_point = nullptr;
        } else if (x->pt && x->pt->next_terminal_point) {
          // add potential short-from points to stack
          restart_terminals_.push_back(x);
        }
      }
      // the part of addToWire needed in no_convert case
      if (wire_points_[jfr].terminal_index >= 0) {
        Terminal* x = &terminals_[wire_points_[jfr].terminal_index];
        if (x->first_pt == nullptr) {
          x->first_pt = &wire_points_[jfr];
        }
      }
      if (wire_points_[jto].terminal_index >= 0) {
        Terminal* x = &terminals_[wire_points_[jto].terminal_index];
        if (x->first_pt == nullptr) {
          x->first_pt = &wire_points_[jto];
        }
      }
    }
    // finished physically-connected subtree,
    // find an unvisited short-from point
    WirePoint* pt = nullptr;
    while (tstack0 < restart_terminals_.size() && !pt) {
      Terminal* x = restart_terminals_[tstack0++];
      for (pt = x->pt; pt; pt = pt->next_terminal_point) {
        if (!connection_graph_->isVisited(pt - wire_points_.data())) {
          break;
        }
      }
    }
    if (pt) {
      tstack0--;
    }
    if (!pt) {
      break;
    }
    jstart = pt - wire_points_.data();
    if (!connection_graph_->dfsStart(jstart)) {
      return false;
    }
  }
  bool con = true;
  for (Terminal& x : terminals_) {
    if (!x.first_pt) {
      con = false;
    }
    x.first_pt = nullptr;  // cleanup
  }
  return con;  // all terms connected, may be floating pieces of wire
}

// Note that when the wire walk exhausts the piece of metal it is on, it
// may restart from a "restart terminal". These terminals may be:
// 1) The driver.
// 2) A terminal that owns more than one wire point
// 3) A terminal that the walk never reached, if the net is disconnected.
void WireNormalizer::writeNewEncoding(const bool no_convert,
                                      const bool defer_commit)
{
  if (wire_points_.empty()) {
    return;
  }
  if (!no_convert) {
    new_wire_ = net_->getWire();
    if (!new_wire_) {
      new_wire_ = dbWire::create(net_);
    }
    encoder_.begin(new_wire_);
    for (WirePoint& pt : wire_points_) {
      pt.id_on_new_encoding = -1;
    }
  }
  for (Terminal& x : terminals_) {
    x.first_pt = nullptr;
  }

  if (terminals_.empty()) {
    return;
  }
  if (!no_convert) {
    anchorPatches();
  }

  net_rule_ = net_->getNonDefaultRule();
  path_rule_ = net_rule_;

  int tstack0 = 0;
  restart_terminals_.clear();
  int jstart = getStartNode();
  Terminal* xstart = nullptr;
  if (wire_points_[jstart].terminal_index >= 0) {
    Terminal* x = &terminals_[wire_points_[jstart].terminal_index];
    xstart = x;
    restart_terminals_.push_back(x);
  }
  connection_graph_->clearVisited();
  if (!connection_graph_->dfsStart(jstart)) {
    logger_->error(ODB,
                   395,
                   "Could not normalize the connectivity of net {}. No wire "
                   "segment is reachable from the start point ({} {}).",
                   net_->getConstName(),
                   wire_points_[jstart].x,
                   wire_points_[jstart].y);
  }
  int last_term_index = 0;
  while (true) {
    // do a physically-connected subtree
    Terminal* x = nullptr;
    int jfr, jto, k;
    bool is_short, is_loop;
    while (connection_graph_->dfsNext(&jfr, &jto, &k, &is_short, &is_loop)) {
      x = nullptr;
      if (wire_points_[jto].terminal_index >= 0) {
        x = &terminals_[wire_points_[jto].terminal_index];
        if (x == xstart && !is_short) {
          // removing multi-connection at driver
          terminals_[wire_points_[jto].terminal_index].removePoint(
              &wire_points_[jto]);
          wire_points_[jto].terminal_index = -1;
          wire_points_[jto].terminal_alternative_point = nullptr;
        } else if (x->pt && x->pt->next_terminal_point) {
          // add potential short-from points to stack
          restart_terminals_.push_back(x);
        }
      }
      if (!no_convert) {
        addToWire(jfr, jto, k, is_short, is_loop);
      } else {
        // the part of addToWire needed in no_convert case
        if (wire_points_[jfr].terminal_index >= 0) {
          x = &terminals_[wire_points_[jfr].terminal_index];
          if (x->first_pt == nullptr) {
            x->first_pt = &wire_points_[jfr];
          }
        }
        if (wire_points_[jto].terminal_index >= 0) {
          x = &terminals_[wire_points_[jto].terminal_index];
          if (x->first_pt == nullptr) {
            x->first_pt = &wire_points_[jto];
          }
        }
      }
    }
    // finished physically-connected subtree,
    // find an unvisited short-from point
    WirePoint* pt = nullptr;
    while (tstack0 < restart_terminals_.size() && !pt) {
      x = restart_terminals_[tstack0++];
      for (pt = x->pt; pt; pt = pt->next_terminal_point) {
        if (!connection_graph_->isVisited(pt - wire_points_.data())) {
          break;
        }
      }
    }
    if (pt) {
      tstack0--;
      last_id_ = x->first_pt ? x->first_pt->id_on_new_encoding : -1;
    }
    if (!pt) {
      int j;
      for (j = last_term_index; j < terminals_.size(); j++) {
        x = &terminals_[j];
        if (x->pt
            && !connection_graph_->isVisited(x->pt - wire_points_.data())) {
          break;
        }
      }
      last_term_index = j;
      if (j < terminals_.size()) {
        // disconnected, start new path from another term
        last_id_ = -1;
        restart_terminals_.push_back(x);
        pt = x->pt;
      } else {
        jstart = getDisconnectedStart();
        if (jstart < 0) {
          break;  // normal exit, no more subtrees
        }
        pt = &wire_points_[jstart];
        last_id_ = -1;
      }
    }
    jstart = pt - wire_points_.data();
    if (!connection_graph_->dfsStart(jstart)) {
      logger_->error(
          ODB,
          396,
          "Could not normalize the connectivity of net {}. No wire "
          "segment is reachable from the branch start point ({} {}).",
          net_->getConstName(),
          wire_points_[jstart].x,
          wire_points_[jstart].y);
    }
  }

  if (!no_convert) {
    checkPatchesWritten();
    if (!defer_commit) {
      encoder_.end();
    }
  }
}

int WireNormalizer::getExtension(const int ipt, const WireSection* wire_section)
{
  const WirePoint* p = &wire_points_[ipt];
  WirePoint* pto;
  if (ipt == wire_section->from_idx) {
    pto = &wire_points_[wire_section->to_idx];
  } else if (ipt == wire_section->to_idx) {
    pto = &wire_points_[wire_section->from_idx];
  } else {
    logger_->error(ODB, 16, "problem in getExtension()");
  }
  int ext = wire_section->default_ext;
  if (p->x < pto->x) {
    ext = p->x - wire_section->shape.xMin();
  } else if (p->x > pto->x) {
    ext = wire_section->shape.xMax() - p->x;
  } else if (p->y < pto->y) {
    ext = p->y - wire_section->shape.yMin();
  } else if (p->y > pto->y) {
    ext = wire_section->shape.yMax() - p->y;
  }
  return ext;
}

int WireNormalizer::addPoint(const int ipt, const WireSection* wire_section)
{
  int wire_id;
  const WirePoint* p = &wire_points_[ipt];
  const int ext = getExtension(ipt, wire_section);
  if (ext == wire_section->default_ext) {
    wire_id = encoder_.addPoint(p->x, p->y);
  } else {
    wire_id = encoder_.addPoint(p->x, p->y, ext);
  }
  return wire_id;
}

int WireNormalizer::addPoint(const int from_idx,
                             const int ipt,
                             const WireSection* wire_section)
{
  int wire_id;
  const WirePoint* p = &wire_points_[ipt];
  const int ext = getExtension(ipt, wire_section);
  if (ext == wire_section->default_ext) {
    wire_id = encoder_.addPoint(p->x, p->y);
  } else {
    wire_id = encoder_.addPoint(p->x, p->y, ext);
  }
  return wire_id;
}

void WireNormalizer::addPointIfExtChanges(const int ipt,
                                          const WireSection* wire_section)
{
  const int ext = getExtension(ipt, wire_section);
  if (ext == path_ext_.value_or(wire_section->default_ext)) {
    return;
  }
  const WirePoint& point = wire_points_[ipt];
  if (encoder_.canAddExtendedColinearPoint()) {
    encoder_.addPoint(point.x, point.y, ext);
    return;
  }
  dbTechNonDefaultRule* rule = wire_section->shape.getRule();
  if (rule) {
    encoder_.newPathExt(
        point.id_on_new_encoding, ext, rule->getLayerRule(point.layer));
  } else {
    encoder_.newPathExt(point.id_on_new_encoding, ext);
  }
}

int WireNormalizer::getDisconnectedStart()
{
  for (int j = 0; j < wire_points_.size(); j++) {
    if (!connection_graph_->pt(j).visited) {
      if (connection_graph_->pt(j).first_edge
          && !connection_graph_->pt(j).first_edge->next) {
        return j;
      }
    }
  }
  for (int j = 0; j < wire_points_.size(); j++) {
    if (!connection_graph_->pt(j).visited) {
      if (connection_graph_->pt(j).first_edge) {
        return j;
      }
    }
  }
  return -1;
}

void WireNormalizer::copyWireIdToVisitedShorts(const int j)
{
  // copy wirePoint(j).id_on_new_encoding to visited points shorted to j
  const int wire_id = wirePoint(j).id_on_new_encoding;
  WirePoint* x0 = &wirePoint(j);
  for (WirePoint* x = x0->next_in_short_ring; x && x != x0;
       x = x->next_in_short_ring) {
    if (x->id_on_new_encoding < 0
        && connection_graph_->pt(x - wire_points_.data()).visited) {
      x->id_on_new_encoding = wire_id;
    }
  }
}

void WireNormalizer::writePatchesAt(const int ipt)
{
  const WirePoint& point = wire_points_[ipt];
  const auto at_point = std::ranges::equal_range(
      patches_, Point(point.x, point.y), {}, &WirePatch::origin);
  for (WirePatch& patch : at_point) {
    if (!patch.written && patch.layer == point.layer) {
      encoder_.addRect(patch.offsets.xMin(),
                       patch.offsets.yMin(),
                       patch.offsets.xMax(),
                       patch.offsets.yMax());
      patch.written = true;
    }
  }
}

void WireNormalizer::anchorPatches()
{
  if (patches_.empty()) {
    return;
  }
  using Place = std::tuple<int, int, int>;  // x, y, and layer number
  std::vector<Place> section_ends;
  section_ends.reserve(2 * wire_sections_.size());
  for (const WireSection& section : wire_sections_) {
    for (const int end : {section.from_idx, section.to_idx}) {
      const WirePoint& point = wire_points_[end];
      section_ends.emplace_back(point.x, point.y, point.layer->getNumber());
    }
  }
  std::ranges::sort(section_ends);

  for (WirePatch& patch : patches_) {
    const Place place(
        patch.origin.x(), patch.origin.y(), patch.layer->getNumber());
    if (std::ranges::binary_search(section_ends, place)) {
      continue;
    }
    Rect box = patch.offsets;
    box.moveDelta(patch.origin.x(), patch.origin.y());
    const int nearest = nearestSectionEnd(box, patch.layer);
    if (nearest < 0) {
      logger_->error(ODB,
                     1115,
                     "Net {} has a patch on layer {} from the point ({}, {}), "
                     "and its wire has no point on that layer.",
                     net_->getConstName(),
                     patch.layer->getName(),
                     patch.origin.x(),
                     patch.origin.y());
    }
    const WirePoint& point = wire_points_[nearest];
    patch.offsets = box;
    patch.offsets.moveDelta(-point.x, -point.y);
    patch.origin = {point.x, point.y};
  }
  std::ranges::stable_sort(patches_, {}, &WirePatch::origin);
}

int WireNormalizer::nearestSectionEnd(const Rect& box,
                                      const dbTechLayer* layer) const
{
  int nearest = -1;
  int64_t nearest_distance = 0;
  for (const WireSection& section : wire_sections_) {
    for (const int end : {section.from_idx, section.to_idx}) {
      const WirePoint& point = wire_points_[end];
      if (point.layer != layer) {
        continue;
      }
      const int64_t gap_x
          = std::max({box.xMin() - point.x, point.x - box.xMax(), 0});
      const int64_t gap_y
          = std::max({box.yMin() - point.y, point.y - box.yMax(), 0});
      const int64_t distance = gap_x + gap_y;
      if (nearest < 0 || distance < nearest_distance) {
        nearest = end;
        nearest_distance = distance;
      }
    }
  }
  return nearest;
}

void WireNormalizer::checkPatchesWritten() const
{
  for (const WirePatch& patch : patches_) {
    if (!patch.written) {
      logger_->error(ODB,
                     1119,
                     "Net {}: the patch on layer {} from the point ({}, {}) "
                     "has no place in the normalized wire.",
                     net_->getConstName(),
                     patch.layer->getName(),
                     patch.origin.x(),
                     patch.origin.y());
    }
  }
}

void WireNormalizer::addToWire(const int fr,
                               const int to,
                               const int k,
                               const bool is_short,
                               const bool is_loop)
{
  if (!new_wire_) {
    return;
  }

  const int xfr = wire_points_[fr].x;
  const int yfr = wire_points_[fr].y;
  const int xto = wire_points_[to].x;
  const int yto = wire_points_[to].y;

  if (is_short) {
    if (xfr != xto || yfr != yto) {
      wire_points_[to].id_on_new_encoding = -1;
      last_id_ = wire_points_[fr].id_on_new_encoding;
      return;
    }
    if (wire_points_[fr].id_on_new_encoding < 0) {
      need_short_wire_id_ = true;
      return;
    }
    wire_points_[to].id_on_new_encoding = wire_points_[fr].id_on_new_encoding;
    return;
  }
  if (k < 0) {
    logger_->error(
        ODB, 393, "WireNormalizer::addToWire: value of k is negative: {}", k);
  }

  WireSection* wire_section = (k >= 0) ? &wire_sections_[k] : nullptr;
  int fr_id = wire_points_[fr].id_on_new_encoding;
  dbTechLayerRule* lyr_rule = nullptr;
  if (wire_section->shape.getRule()) {
    lyr_rule
        = wire_section->shape.getRule()->getLayerRule(wire_points_[fr].layer);
  }
  const bool continues_path = fr_id >= 0 && fr_id == last_id_
                              && path_rule_ == wire_section->shape.getRule();
  if (fr_id < 0) {
    path_rule_ = wire_section->shape.getRule();
    if (last_id_ >= 0) {
      // term feedthru
      if (path_rule_) {
        encoder_.newPathShort(
            last_id_, wire_points_[fr].layer, dbWireType::ROUTED, lyr_rule);
      } else {
        encoder_.newPathShort(
            last_id_, wire_points_[fr].layer, dbWireType::ROUTED);
      }
    } else {
      if (path_rule_) {
        encoder_.newPath(wire_points_[fr].layer, dbWireType::ROUTED, lyr_rule);
      } else {
        encoder_.newPath(wire_points_[fr].layer, dbWireType::ROUTED);
      }
    }
    if (!wire_section->shape.isVia()) {
      fr_id = addPoint(fr, wire_section);
    } else {
      fr_id = encoder_.addPoint(xfr, yfr);
    }
    wire_points_[fr].id_on_new_encoding = fr_id;
    if (wire_points_[fr].terminal_index >= 0) {
      Terminal* x = &terminals_[wire_points_[fr].terminal_index];
      if (x->first_pt == nullptr) {
        x->first_pt = &wire_points_[fr];
      }
      if (x->iterm) {
        encoder_.addITerm(x->iterm);
      } else {
        encoder_.addBTerm(x->bterm);
      }
    }
    writePatchesAt(fr);
  } else if (fr_id != last_id_) {
    path_rule_ = wire_section->shape.getRule();
    if (wire_section->shape.isVia()) {
      if (path_rule_) {
        encoder_.newPath(fr_id, lyr_rule);
      } else {
        encoder_.newPath(fr_id);
      }
    } else {
      const int ext = getExtension(fr, wire_section);
      if (ext != wire_section->default_ext) {
        if (path_rule_) {
          encoder_.newPathExt(fr_id, ext, lyr_rule);
        } else {
          encoder_.newPathExt(fr_id, ext);
        }
      } else {
        if (path_rule_) {
          encoder_.newPath(fr_id, lyr_rule);
        } else {
          encoder_.newPath(fr_id);
        }
      }
    }
    if (wire_points_[fr].terminal_index >= 0) {
      Terminal* x = &terminals_[wire_points_[fr].terminal_index];
      if (x->first_pt == nullptr) {
        x->first_pt = &wire_points_[fr];
      }
      if (x->iterm) {
        encoder_.addITerm(x->iterm);
      } else {
        encoder_.addBTerm(x->bterm);
      }
    }
  } else if (path_rule_ != wire_section->shape.getRule()) {
    // make a branch, for taper

    path_rule_ = wire_section->shape.getRule();
    if (wire_section->shape.isVia()) {
      if (path_rule_) {
        encoder_.newPath(fr_id, lyr_rule);
      } else {
        encoder_.newPath(fr_id);
      }
    } else {
      const int ext = getExtension(fr, wire_section);
      if (ext != wire_section->default_ext) {
        if (path_rule_) {
          encoder_.newPathExt(fr_id, ext, lyr_rule);
        } else {
          encoder_.newPathExt(fr_id, ext);
        }
      } else {
        if (path_rule_) {
          encoder_.newPath(fr_id, lyr_rule);
        } else {
          encoder_.newPath(fr_id);
        }
      }
    }
    if (wire_points_[fr].terminal_index >= 0) {
      Terminal* x = &terminals_[wire_points_[fr].terminal_index];
      if (x->first_pt == nullptr) {
        x->first_pt = &wire_points_[fr];
      }
      if (x->iterm) {
        encoder_.addITerm(x->iterm);
      } else {
        encoder_.addBTerm(x->bterm);
      }
    }

    // end taper branch
  }

  if (need_short_wire_id_) {
    copyWireIdToVisitedShorts(fr);
    need_short_wire_id_ = false;
  }

  int to_id = -1;
  if (!wire_section->shape.isVia()) {
    if (continues_path) {
      addPointIfExtChanges(fr, wire_section);
    }
    to_id = addPoint(fr, to, wire_section);
    const int to_ext = getExtension(to, wire_section);
    if (to_ext != wire_section->default_ext) {
      path_ext_ = to_ext;
    } else {
      path_ext_.reset();
    }
  } else if (wire_section->shape.getTechVia()) {
    to_id = encoder_.addTechVia(wire_section->shape.getTechVia());
  } else if (wire_section->shape.getVia()) {
    to_id = encoder_.addVia(wire_section->shape.getVia());
  } else {
    logger_->error(ODB, 18, "error in addToWire");
  }

  if (wire_points_[to].terminal_index >= 0
      && wire_points_[to].terminal_index != wire_points_[fr].terminal_index
      && wire_points_[to].terminal_alternative_point
      && wire_points_[to].terminal_alternative_point->terminal_index < 0
      && !connection_graph_->isVisited(
          wire_points_[to].terminal_alternative_point - wire_points_.data())) {
    // move an ambiguous connection to the later point
    // this is for receiver; we should not get here for driver
    WirePoint* pother = wire_points_[to].terminal_alternative_point;
    pother->terminal_index = wire_points_[to].terminal_index;
    wire_points_[to].terminal_index = -1;
  }

  if (wire_points_[to].terminal_index >= 0) {
    Terminal* x = &terminals_[wire_points_[to].terminal_index];
    if (x->first_pt == nullptr) {
      x->first_pt = &wire_points_[to];
    }
    if (x->iterm) {
      encoder_.addITerm(x->iterm);
    } else {
      encoder_.addBTerm(x->bterm);
    }
  }
  writePatchesAt(to);

  wire_points_[to].id_on_new_encoding = to_id;
  last_id_ = to_id;

  if (wire_section->shape.isVia()) {
    path_ext_.reset();
  }
}

}  // namespace odb
