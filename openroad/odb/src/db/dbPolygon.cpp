// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbPolygon.h"

#include <cstdint>
#include <cstring>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "odb/db.h"
// User Code Begin Includes
#include <algorithm>
#include <cstddef>
#include <vector>

#include "dbBoxItr.h"
#include "dbLib.h"
#include "dbMPin.h"
#include "dbMaster.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/poly_decomp.h"
// User Code End Includes
namespace odb {
template class dbTable<_dbPolygon>;

bool _dbPolygon::operator==(const _dbPolygon& rhs) const
{
  if (flags_.owner_type != rhs.flags_.owner_type) {
    return false;
  }
  if (flags_.layer_id != rhs.flags_.layer_id) {
    return false;
  }
  if (polygon_ != rhs.polygon_) {
    return false;
  }
  if (design_rule_width_ != rhs.design_rule_width_) {
    return false;
  }
  if (min_spacing_ != rhs.min_spacing_) {
    return false;
  }
  if (owner_ != rhs.owner_) {
    return false;
  }
  if (next_pbox_ != rhs.next_pbox_) {
    return false;
  }
  if (boxes_ != rhs.boxes_) {
    return false;
  }

  return true;
}

bool _dbPolygon::operator<(const _dbPolygon& rhs) const
{
  return true;
}

_dbPolygon::_dbPolygon(_dbDatabase* db)
{
  flags_ = {};
  polygon_ = {};
  design_rule_width_ = 0;
  min_spacing_ = -1;
  owner_ = 0;
  next_pbox_ = 0;
  boxes_ = 0;
}

dbIStream& operator>>(dbIStream& stream, _dbPolygon& obj)
{
  uint32_t flags_bit_field;
  stream >> flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&obj.flags_, &flags_bit_field, sizeof(flags_bit_field));
  stream >> obj.polygon_;
  stream >> obj.design_rule_width_;
  if (obj.getDatabase()->isSchema(kSchemaPolygonMinSpacing)) {
    stream >> obj.min_spacing_;
  }
  stream >> obj.owner_;
  stream >> obj.next_pbox_;
  stream >> obj.boxes_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbPolygon& obj)
{
  uint32_t flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&flags_bit_field, &obj.flags_, sizeof(obj.flags_));
  stream << flags_bit_field;
  stream << obj.polygon_;
  stream << obj.design_rule_width_;
  stream << obj.min_spacing_;
  stream << obj.owner_;
  stream << obj.next_pbox_;
  stream << obj.boxes_;
  return stream;
}

void _dbPolygon::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  // User Code Begin collectMemInfo
  info.children["polygon"].add(polygon_.getPoints());
  // User Code End collectMemInfo
}

////////////////////////////////////////////////////////////////////
//
// dbPolygon - Methods
//
////////////////////////////////////////////////////////////////////

const Polygon& dbPolygon::getPolygon() const
{
  const _dbPolygon* obj = reinterpret_cast<const _dbPolygon*>(this);
  return obj->polygon_;
}

int dbPolygon::getDesignRuleWidth() const
{
  const _dbPolygon* obj = reinterpret_cast<const _dbPolygon*>(this);
  return obj->design_rule_width_;
}

int dbPolygon::getMinSpacing() const
{
  const _dbPolygon* obj = reinterpret_cast<const _dbPolygon*>(this);
  return obj->min_spacing_;
}

// User Code Begin dbPolygonPublicMethods
dbTechLayer* dbPolygon::getTechLayer() const
{
  const _dbPolygon* box = impl(this);
  _dbMaster* master = static_cast<_dbMaster*>(getImpl()->getOwner());
  _dbLib* lib = static_cast<_dbLib*>(master->getOwner());
  _dbTech* tech = lib->getTech();
  return pub(tech->layer_tbl_->getPtr(box->flags_.layer_id));
}

dbPolygon* dbPolygon::create(dbMaster* master,
                             dbTechLayer* layer,
                             const std::vector<Point>& polygon)
{
  const Polygon poly = _dbPolygon::checkPolygon(polygon);
  if (poly.getPoints().empty()) {
    return nullptr;
  }

  _dbMaster* master_impl = impl(master);
  _dbPolygon* box = master_impl->poly_box_tbl_->create();

  box->flags_.owner_type = dbBoxOwner::MASTER;
  box->owner_ = master_impl->getOID();

  box->flags_.layer_id = layer->getImpl()->getOID();
  box->polygon_ = poly;

  // link box to master
  box->next_pbox_ = master_impl->poly_obstructions_;
  master_impl->poly_obstructions_ = box->getOID();

  // decompose polygon
  box->decompose();

  return pub(box);
}

dbPolygon* dbPolygon::create(dbMPin* pin,
                             dbTechLayer* layer,
                             const std::vector<Point>& polygon)
{
  const Polygon poly = _dbPolygon::checkPolygon(polygon);
  if (poly.getPoints().empty()) {
    return nullptr;
  }

  _dbMPin* pin_impl = impl(pin);
  _dbMaster* master = static_cast<_dbMaster*>(pin_impl->getOwner());
  _dbPolygon* box = master->poly_box_tbl_->create();

  box->flags_.owner_type = dbBoxOwner::MPIN;
  box->owner_ = pin_impl->getOID();

  box->flags_.layer_id = layer->getImpl()->getOID();
  box->polygon_ = poly;

  // link box to box
  box->next_pbox_ = pin_impl->poly_geoms_;
  pin_impl->poly_geoms_ = box->getOID();

  // decompose polygon
  box->decompose();

  return pub(box);
}

Polygon _dbPolygon::checkPolygon(const std::vector<Point>& polygon)
{
  if (polygon.size() < 3) {
    return {};
  }

  const Polygon poly(polygon);
  const std::vector<Point> pts = poly.getPoints();
  if (pts.size() < 4) {
    return {};
  }

  int64_t double_area = 0;
  for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
    double_area += static_cast<int64_t>(pts[i].x()) * pts[i + 1].y()
                   - static_cast<int64_t>(pts[i + 1].x()) * pts[i].y();
  }
  if (double_area == 0) {
    return {};
  }

  return poly;
}

void _dbPolygon::decompose()
{
  dbPolygon* polygon = pub(this);
  const PolyDecompMode mode = flags_.owner_type == dbBoxOwner::MPIN
                                  ? PolyDecompMode::kInner
                                  : PolyDecompMode::kOuter;
  int max_step = 0;
  if (const dbTechLayer* layer = polygon->getTechLayer()) {
    const uint32_t width = layer->getWidth();
    if (width > 0) {
      max_step = std::max(1, static_cast<int>(width / 2));
    } else {
      const int pitch = layer->getPitch();
      if (pitch > 0) {
        max_step = std::max(1, pitch / 4);
      }
    }
  }

  std::vector<Rect> rects;
  decompose_polygon(polygon_.getPoints(), rects, mode, max_step);

  for (Rect& r : rects) {
    dbBox::create(polygon, r);
  }

  dbSet<dbBox> geoms = polygon->getGeometry();

  // Reverse the stored order to match the created order.
  if (geoms.reversible() && geoms.orderReversed()) {
    geoms.reverse();
  }
}

dbSet<dbBox> dbPolygon::getGeometry() const
{
  const _dbPolygon* pbox = impl(this);
  _dbMaster* master = static_cast<_dbMaster*>(pbox->getOwner());
  return dbSet<dbBox>(pbox, master->pbox_box_itr_);
}

void dbPolygon::setDesignRuleWidth(int design_rule_width)
{
  _dbPolygon* obj = impl(this);

  obj->design_rule_width_ = design_rule_width;

  for (dbBox* box : getGeometry()) {
    box->setDesignRuleWidth(design_rule_width);
  }
}

void dbPolygon::setMinSpacing(int min_spacing)
{
  _dbPolygon* obj = impl(this);

  obj->min_spacing_ = min_spacing;

  for (dbBox* box : getGeometry()) {
    box->setMinSpacing(min_spacing);
  }
}

// User Code End dbPolygonPublicMethods
}  // namespace odb
   // Generator Code End Cpp
