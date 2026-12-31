// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include "infrastructure/Objects.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "dpl/Opendp.h"
#include "infrastructure/architecture.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace dpl {

namespace {

// Moves an edge direction the way the orientation moves the edge, by
// transforming its outward normal.
odb::dbMasterEdgeType::EdgeDir transformEdgeDir(
    const odb::dbMasterEdgeType::EdgeDir dir,
    const odb::dbOrientType orient)
{
  odb::Point normal;
  switch (dir) {
    case odb::dbMasterEdgeType::TOP:
      normal = {0, 1};
      break;
    case odb::dbMasterEdgeType::RIGHT:
      normal = {1, 0};
      break;
    case odb::dbMasterEdgeType::LEFT:
      normal = {-1, 0};
      break;
    case odb::dbMasterEdgeType::BOTTOM:
      normal = {0, -1};
      break;
  }
  odb::dbTransform(orient).apply(normal);
  if (normal.x() > 0) {
    return odb::dbMasterEdgeType::RIGHT;
  }
  if (normal.x() < 0) {
    return odb::dbMasterEdgeType::LEFT;
  }
  return normal.y() > 0 ? odb::dbMasterEdgeType::TOP
                        : odb::dbMasterEdgeType::BOTTOM;
}

}  // namespace

////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////
MasterEdge::MasterEdge(unsigned int type,
                       const odb::Rect& box,
                       odb::dbMasterEdgeType::EdgeDir dir)
    : edge_type_idx_(type), bbox_(box), dir_(dir)
{
}

unsigned int MasterEdge::getEdgeType() const
{
  return edge_type_idx_;
}
const odb::Rect& MasterEdge::getBBox() const
{
  return bbox_;
}
odb::dbMasterEdgeType::EdgeDir MasterEdge::getEdgeDir() const
{
  return dir_;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////

bool Master::isMultiRow() const
{
  return is_multi_row_;
}
const std::vector<MasterEdge>& Master::getEdges(
    const odb::dbOrientType orient) const
{
  return oriented_edges_[orient.getValue()];
}
odb::Rect Master::getBBox() const
{
  return boundary_box_;
}
int Master::getBottomPowerType() const
{
  return bottom_pwr_;
}
int Master::getTopPowerType() const
{
  return top_pwr_;
}
void Master::setMultiRow(const bool in)
{
  is_multi_row_ = in;
}
void Master::addEdge(const MasterEdge& edge)
{
  for (size_t i = 0; i < oriented_edges_.size(); ++i) {
    const odb::dbOrientType orient(static_cast<odb::dbOrientType::Value>(i));
    odb::Rect bbox = boundary_box_;
    odb::dbTransform transform(orient);
    transform.apply(bbox);
    transform.setOffset({-bbox.xMin(), -bbox.yMin()});
    odb::Rect rect = edge.getBBox();
    transform.apply(rect);
    oriented_edges_[i].emplace_back(
        edge.getEdgeType(), rect, transformEdgeDir(edge.getEdgeDir(), orient));
  }
}
void Master::clearEdges()
{
  for (std::vector<MasterEdge>& edges : oriented_edges_) {
    edges.clear();
  }
}
void Master::setBBox(const odb::Rect box)
{
  boundary_box_ = box;
}
void Master::setBottomPowerType(const int bottom_pwr)
{
  bottom_pwr_ = bottom_pwr;
}
void Master::setTopPowerType(const int top_pwr)
{
  top_pwr_ = top_pwr;
}
void Master::setDbMaster(odb::dbMaster* db_master)
{
  db_master_ = db_master;
}
odb::dbMaster* Master::getDbMaster() const
{
  return db_master_;
}
void Master::addPinShape(const int level,
                         const odb::Rect& rect,
                         odb::dbMTerm* mterm)
{
  pin_shapes_[level].push_back({.rect = rect, .mterm = mterm});
}
const std::vector<Master::PinShape>& Master::getPinShapes(const int level) const
{
  return pin_shapes_[level];
}

////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////

Node Node::makeCell(odb::dbInst* inst, const odb::Rect& bbox)
{
  Node node;
  node.setType(CELL);
  node.setDbInst(inst);
  node.setWidth(DbuX{bbox.dx()});
  node.setHeight(DbuY{bbox.dy()});
  node.setLeft(DbuX{bbox.xMin()});
  node.setBottom(DbuY{bbox.yMin()});
  node.setOrient(inst->getOrient());
  return node;
}

Node Node::makeTerminal(const int id,
                        odb::dbBTerm* bterm,
                        const odb::Rect& core)
{
  const odb::Rect bbox = bterm->getBBox();
  Node node;
  node.setId(id);
  node.setBTerm(bterm);
  node.setType(TERMINAL);
  node.setFixed(true);
  node.setOrient(odb::dbOrientType::R0);
  node.setWidth(DbuX{bbox.dx()});
  // Height is zero, so the terminal's pin (zero offset, at the node center)
  // sits on the shape's bottom edge.
  node.setHeight(DbuY{0});
  node.setOrigLeft(DbuX{bbox.xMin() - core.xMin()});
  node.setOrigBottom(DbuY{bbox.yMin() - core.yMin()});
  node.setLeft(node.getOrigLeft());
  node.setBottom(node.getOrigBottom());
  // Not relevant for terminal.
  node.setBottomPower(Architecture::Row::Power_UNK);
  node.setTopPower(Architecture::Row::Power_UNK);
  return node;
}

Node Node::makeFiller(const int id,
                      const DbuX left,
                      const DbuY bottom,
                      const DbuX width,
                      const DbuY height)
{
  Node node;
  node.setFixed(true);
  node.setType(FILLER);
  node.setId(id);
  node.setHeight(height);
  node.setWidth(width);
  node.setBottom(bottom);
  node.setLeft(left);
  return node;
}

Node::~Node() = default;
int Node::getId() const
{
  return id_;
}
DbuY Node::getOrigBottom() const
{
  return orig_bottom_;
}
DbuX Node::getOrigLeft() const
{
  return orig_left_;
}
DbuX Node::getLeft() const
{
  return left_;
}
DbuY Node::getBottom() const
{
  return bottom_;
}
DbuX Node::getRight() const
{
  return left_ + width_;
}
DbuY Node::getTop() const
{
  return bottom_ + height_;
}
DbuX Node::getWidth() const
{
  return width_;
}
DbuY Node::getHeight() const
{
  return height_;
}
DbuX Node::getCenterX() const
{
  return left_ + width_ / DbuX{2};
}
DbuY Node::getCenterY() const
{
  return bottom_ + height_ / DbuY{2};
}
odb::dbInst* Node::getDbInst() const
{
  if (type_ != CELL) {
    return nullptr;
  }
  return static_cast<odb::dbInst*>(db_owner_);
}
odb::dbMaster* Node::getDbMaster() const
{
  const odb::dbInst* inst = getDbInst();
  return inst ? inst->getMaster() : nullptr;
}
odb::dbBTerm* Node::getBTerm() const
{
  if (type_ != TERMINAL) {
    return nullptr;
  }
  return static_cast<odb::dbBTerm*>(db_owner_);
}
odb::dbOrientType Node::getOrient() const
{
  return orient_;
}
bool Node::isFixed() const
{
  return fixed_;
};
bool Node::isPlaced() const
{
  return placed_;
}
bool Node::isHold() const
{
  return hold_;
}
odb::dbSite* Node::getSite() const
{
  odb::dbMaster* const master = getDbMaster();
  return master ? master->getSite() : nullptr;
}
DbuX Node::siteWidth() const
{
  odb::dbSite* const site = getSite();
  return site ? DbuX{site->getWidth()} : DbuX{0};
}
bool Node::isHybrid() const
{
  odb::dbSite* site = getSite();
  return site ? site->isHybrid() : false;
}
bool Node::isHybridParent() const
{
  odb::dbSite* site = getSite();
  return site ? site->hasRowPattern() : false;
}
int64_t Node::area() const
{
  const odb::dbMaster* const master = getDbMaster();
  assert(master != nullptr);  // Only CELL nodes have a master.
  return int64_t(master->getWidth()) * master->getHeight();
}
std::string Node::name() const
{
  if (type_ == CELL) {
    return getDbInst()->getName();
  }
  if (type_ == TERMINAL) {
    return getBTerm()->getName();
  }
  if (type_ == FILLER) {
    return fmt::format("FILLER_{}", id_);
  }
  return "";
}
int Node::getBottomPower() const
{
  return powerBot_;
}
int Node::getTopPower() const
{
  return powerTop_;
}
Node::Type Node::getType() const
{
  return type_;
}
bool Node::isTerminal() const
{
  return (type_ == TERMINAL);
}
bool Node::isFiller() const
{
  return (type_ == FILLER);
}
bool Node::isStdCell() const
{
  if (getDbInst() == nullptr) {
    return false;
  }
  return getDbInst()->isCore() || getDbInst()->isEndCap();
}
bool Node::isBlock() const
{
  const odb::dbMaster* master = getDbMaster();
  return master && master->getType() == odb::dbMasterType::BLOCK;
}
Group* Node::getGroup() const
{
  return group_;
}
const odb::Rect* Node::getRegion() const
{
  return region_;
}
Master* Node::getMaster() const
{
  return master_;
}
bool Node::inGroup() const
{
  return group_ != nullptr;
}
int Node::getNumPins() const
{
  return (int) pins_.size();
}
const std::vector<Pin*>& Node::getPins() const
{
  return pins_;
}
int Node::getGroupId() const
{
  return group_id_;
}
odb::Rect Node::getBBox() const
{
  return odb::Rect(
      left_.v, bottom_.v, left_.v + width_.v, bottom_.v + height_.v);
}
uint8_t Node::getUsedLayers() const
{
  return used_layers_;
}
uint8_t Node::getPinLayers() const
{
  return pin_layers_;
}
void Node::setId(int id)
{
  id_ = id;
}
void Node::setFixed(bool in)
{
  fixed_ = in;
}
void Node::setDbInst(odb::dbInst* inst)
{
  db_owner_ = inst;
}
void Node::setBTerm(odb::dbBTerm* term)
{
  db_owner_ = term;
}
void Node::setLeft(DbuX x)
{
  left_ = x;
}
void Node::setBottom(DbuY y)
{
  bottom_ = y;
}
void Node::setOrient(const odb::dbOrientType& in)
{
  orient_ = in;
}
void Node::setWidth(DbuX width)
{
  width_ = width;
}
void Node::setHeight(DbuY height)
{
  height_ = height;
}
void Node::setPlaced(bool in)
{
  placed_ = in;
}
void Node::setHold(bool in)
{
  hold_ = in;
}
void Node::setBottomPower(int bot)
{
  powerBot_ = bot;
}
void Node::setTopPower(int top)
{
  powerTop_ = top;
}
void Node::setOrigBottom(DbuY bottom)
{
  orig_bottom_ = bottom;
}
void Node::setOrigLeft(DbuX left)
{
  orig_left_ = left;
}
void Node::setType(Type type)
{
  type_ = type;
}
void Node::setGroup(Group* in)
{
  group_ = in;
}
void Node::setRegion(const odb::Rect* in)
{
  region_ = in;
}
void Node::setMaster(Master* in)
{
  master_ = in;
}
void Node::addPin(Pin* pin)
{
  pins_.emplace_back(pin);
}
void Node::setGroupId(int id)
{
  group_id_ = id;
}
void Node::addUsedLayer(int layer)
{
  used_layers_ |= 1 << layer;
}
void Node::addPinLayer(int layer)
{
  pin_layers_ |= 1 << layer;
}
bool Node::adjustCurrOrient(const odb::dbOrientType& newOri)
{
  using odb::dbOrientType;

  // Change the orientation of the cell, but leave the lower-left corner
  // alone.  This means changing the locations of pins and possibly
  // changing the edge types as well as the height and width.
  auto curOri = orient_;
  if (newOri == curOri) {
    return true;
  }

  if (curOri == dbOrientType::R90 || curOri == dbOrientType::MXR90
      || curOri == dbOrientType::R270 || curOri == dbOrientType::MYR90) {
    if (newOri == dbOrientType::R0 || newOri == dbOrientType::MY
        || newOri == dbOrientType::MX || newOri == dbOrientType::R180) {
      // Rotate the cell counter-clockwise by 90 degrees.
      for (Pin* pin : pins_) {
        const auto dx = pin->getOffsetX().v;
        const auto dy = pin->getOffsetY().v;
        pin->setOffsetX(DbuX{-dy});
        pin->setOffsetY(DbuY{dx});
      }
      {
        int tmp = width_.v;
        width_ = DbuX{height_.v};
        height_ = DbuY{tmp};
      }
      if (curOri == dbOrientType::R90) {
        curOri = dbOrientType::R0;
      } else if (curOri == dbOrientType::MXR90) {
        curOri = dbOrientType::MX;
      } else if (curOri == dbOrientType::MYR90) {
        curOri = dbOrientType::MY;
      } else {
        curOri = dbOrientType::R180;
      }
    }
  } else {
    if (newOri == dbOrientType::R90 || newOri == dbOrientType::MXR90
        || newOri == dbOrientType::MYR90 || newOri == dbOrientType::R270) {
      // Rotate the cell clockwise by 90 degrees.
      for (Pin* pin : pins_) {
        const auto dx = pin->getOffsetX().v;
        const auto dy = pin->getOffsetY().v;
        pin->setOffsetX(DbuX{dy});
        pin->setOffsetY(DbuY{-dx});
      }
      {
        int tmp = width_.v;
        width_ = DbuX{height_.v};
        height_ = DbuY{tmp};
      }
      if (curOri == dbOrientType::R0) {
        curOri = dbOrientType::R90;
      } else if (curOri == dbOrientType::MX) {
        curOri = dbOrientType::MXR90;
      } else if (curOri == dbOrientType::MY) {
        curOri = dbOrientType::MYR90;
      } else {
        curOri = dbOrientType::R270;
      }
    }
  }
  // Both the current and new orientations should be {N, FN, FS, S} or {E, FE,
  // FW, W}.
  int mX = 1;
  int mY = 1;
  if (curOri == dbOrientType::R90 || curOri == dbOrientType::MXR90
      || curOri == dbOrientType::MYR90 || curOri == dbOrientType::R270) {
    const bool test1
        = (curOri == dbOrientType::R90 || curOri == dbOrientType::MYR90);
    const bool test2
        = (newOri == dbOrientType::R90 || newOri == dbOrientType::MYR90);
    if (test1 != test2) {
      mX = -1;
    }
    const bool test3
        = (curOri == dbOrientType::R90 || curOri == dbOrientType::MXR90);
    const bool test4
        = (newOri == dbOrientType::R90 || newOri == dbOrientType::MXR90);
    if (test3 != test4) {
      mY = -1;
    }
  } else {
    const bool test1
        = (curOri == dbOrientType::R0 || curOri == dbOrientType::MX);
    const bool test2
        = (newOri == dbOrientType::R0 || newOri == dbOrientType::MX);
    if (test1 != test2) {
      mX = -1;
    }
    const bool test3
        = (curOri == dbOrientType::R0 || curOri == dbOrientType::MY);
    const bool test4
        = (newOri == dbOrientType::R0 || newOri == dbOrientType::MY);
    if (test3 != test4) {
      mY = -1;
    }
  }

  for (Pin* pin : pins_) {
    pin->setOffsetX(pin->getOffsetX() * DbuX{mX});
    pin->setOffsetY(pin->getOffsetY() * DbuY{mY});
  }
  orient_ = newOri;
  return true;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////

std::string Group::getName() const
{
  return name_;
}
const std::vector<odb::Rect>& Group::getRects() const
{
  return region_boundaries_;
}
std::vector<Node*> Group::getCells() const
{
  return cells_;
}
const odb::Rect& Group::getBBox() const
{
  return boundary_;
}
double Group::getUtil() const
{
  return util_;
}
int Group::getId() const
{
  return id_;
}
void Group::setId(int id)
{
  id_ = id;
}
void Group::setName(const std::string& in)
{
  name_ = in;
}
void Group::addRect(const odb::Rect& in)
{
  region_boundaries_.emplace_back(in);
}
void Group::addCell(Node* cell)
{
  cells_.emplace_back(cell);
}
void Group::setBoundary(const odb::Rect& in)
{
  boundary_ = in;
}
void Group::setUtil(const double in)
{
  util_ = in;
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////

int Edge::getId() const
{
  return id_;
}
void Edge::setId(int id)
{
  id_ = id;
}
int Edge::getNumPins() const
{
  return (int) pins_.size();
}
const std::vector<Pin*>& Edge::getPins() const
{
  return pins_;
}
void Edge::addPin(Pin* pin)
{
  pins_.emplace_back(pin);
}
void Edge::removePin(Pin* pin)
{
  std::erase(pins_, pin);
}
uint64_t Edge::hpwl() const
{
  odb::Rect rect;
  rect.mergeInit();
  for (const Pin* pinj : getPins()) {
    const Node* ndj = pinj->getNode();

    const DbuX x = ndj->getCenterX() + pinj->getOffsetX();
    const DbuY y = ndj->getCenterY() + pinj->getOffsetY();

    rect.merge(odb::Point(x.v, y.v));
  }

  return rect.dx() + rect.dy();
}
////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////

Pin::Pin() = default;
void Pin::setDirection(int dir)
{
  dir_ = dir;
}
int Pin::getDirection() const
{
  return dir_;
}
void Pin::setNode(Node* node)
{
  node_ = node;
}
void Pin::setEdge(Edge* ed)
{
  edge_ = ed;
}
Node* Pin::getNode() const
{
  return node_;
}
Edge* Pin::getEdge() const
{
  return edge_;
}
void Pin::setOffsetX(DbuX offsetX)
{
  offsetX_ = offsetX;
}
DbuX Pin::getOffsetX() const
{
  return offsetX_;
}
void Pin::setOffsetY(DbuY offsetY)
{
  offsetY_ = offsetY;
}
DbuY Pin::getOffsetY() const
{
  return offsetY_;
}
void Pin::setPinLayer(int layer)
{
  pinLayer_ = layer;
}
int Pin::getPinLayer() const
{
  return pinLayer_;
}
void Pin::setPinWidth(DbuX width)
{
  pinWidth_ = width;
}
DbuX Pin::getPinWidth() const
{
  return pinWidth_;
}
void Pin::setPinHeight(DbuY height)
{
  pinHeight_ = height;
}
DbuY Pin::getPinHeight() const
{
  return pinHeight_;
}

}  // namespace dpl
