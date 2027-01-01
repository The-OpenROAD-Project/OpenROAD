// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbMPin.h"

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dbAccessPoint.h"
#include "dbBlock.h"
#include "dbBoxItr.h"  // IWYU pragma: keep
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbMPinItr.h"
#include "dbMTerm.h"
#include "dbMaster.h"
#include "dbPolygonItr.h"  // IWYU pragma: keep
#include "dbTable.h"
#include "dbVector.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/geom.h"

namespace odb {

template class dbTable<_dbMTerm>;

_dbMPin::_dbMPin(_dbDatabase* db)
{
}

_dbMPin::_dbMPin(_dbDatabase* db, const _dbMPin& p)
    : mterm_(p.mterm_), geoms_(p.geoms_), next_mpin_(p.next_mpin_)
{
}

dbOStream& operator<<(dbOStream& stream, const _dbMPin& mpin)
{
  stream << mpin.mterm_;
  stream << mpin.geoms_;
  stream << mpin.poly_geoms_;
  stream << mpin.next_mpin_;
  stream << mpin.aps_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbMPin& mpin)
{
  stream >> mpin.mterm_;
  stream >> mpin.geoms_;
  _dbDatabase* db = mpin.getImpl()->getDatabase();
  if (db->isSchema(kSchemaPolygon)) {
    stream >> mpin.poly_geoms_;
  }
  stream >> mpin.next_mpin_;
  stream >> mpin.aps_;
  return stream;
}

bool _dbMPin::operator==(const _dbMPin& rhs) const
{
  if (mterm_ != rhs.mterm_) {
    return false;
  }

  if (geoms_ != rhs.geoms_) {
    return false;
  }

  if (next_mpin_ != rhs.next_mpin_) {
    return false;
  }

  if (aps_ != rhs.aps_) {
    return false;
  }

  return true;
}

void _dbMPin::addAccessPoint(uint32_t idx, _dbAccessPoint* ap)
{
  if (aps_.size() <= idx) {
    aps_.resize(idx + 1);
  }
  aps_[idx].push_back(ap->getOID());
}

////////////////////////////////////////////////////////////////////
//
// dbMPin - Methods
//
////////////////////////////////////////////////////////////////////

dbMTerm* dbMPin::getMTerm() const
{
  const _dbMPin* pin = impl(this);
  _dbMaster* master = static_cast<_dbMaster*>(pin->getOwner());
  return pub(master->mterm_tbl_->getPtr(pin->mterm_));
}

dbMaster* dbMPin::getMaster() const
{
  return static_cast<dbMaster*>(getImpl()->getOwner());
}

dbSet<dbBox> dbMPin::getGeometry(bool include_decomposed_polygons,
                                 bool substitute_via_boxes) const
{
  const _dbMPin* pin = impl(this);
  _dbMaster* master = static_cast<_dbMaster*>(pin->getOwner());
  dbSet<dbBox> box_set;
  if (include_decomposed_polygons) {
    if (substitute_via_boxes) {
      box_set = dbSet<dbBox>(pin, master->box_sub_via_itr_);
    } else {
      box_set = dbSet<dbBox>(pin, master->box_itr_);
    }
  } else {
    box_set = dbSet<dbBox>(pin, master->pbox_box_itr_);
  }
  return box_set;
}

dbSet<dbPolygon> dbMPin::getPolygonGeometry() const
{
  const _dbMPin* pin = impl(this);
  _dbMaster* master = static_cast<_dbMaster*>(pin->getOwner());
  return dbSet<dbPolygon>(pin, master->pbox_itr_);
}

Rect dbMPin::getBBox() const
{
  Rect bbox;
  bbox.mergeInit();
  for (dbBox* box : getGeometry(false)) {
    const Rect rect = box->getBox();
    bbox.merge(rect);
  }
  for (dbPolygon* poly : getPolygonGeometry()) {
    bbox.merge(poly->getPolygon().getEnclosingRect());
  }
  return bbox;
}

std::vector<std::vector<odb::dbAccessPoint*>> dbMPin::getPinAccess() const
{
  const _dbMPin* pin = impl(this);
  // TODO: fix for multi chip block heirarchy
  _dbBlock* block = impl(getDb()->getChip()->getBlock());
  std::vector<std::vector<odb::dbAccessPoint*>> result;
  for (const auto& pa : pin->aps_) {
    result.emplace_back();
    for (const auto& ap : pa) {
      result.back().push_back(pub(block->ap_tbl_->getPtr(ap)));
    }
  }
  return result;
}

void dbMPin::clearPinAccess(const int pin_access_idx)
{
  _dbMPin* pin = impl(this);
  _dbBlock* block = impl(getDb()->getChip()->getBlock());
  if (pin_access_idx < 0
      || pin->aps_.size() <= static_cast<std::size_t>(pin_access_idx)) {
    return;
  }
  dbVector<dbId<_dbAccessPoint>> aps;
  aps.swap(pin->aps_[pin_access_idx]);
  for (const dbId<_dbAccessPoint>& ap : aps) {
    odb::dbAccessPoint::destroy(pub(block->ap_tbl_->getPtr(ap)));
  }
}

dbMPin* dbMPin::create(dbMTerm* mterm)
{
  _dbMTerm* mterm_impl = impl(mterm);
  _dbMaster* master = static_cast<_dbMaster*>(mterm_impl->getOwner());
  _dbMPin* mpin = master->mpin_tbl_->create();
  mpin->mterm_ = mterm_impl->getOID();
  mpin->next_mpin_ = mterm_impl->pins_;
  mterm_impl->pins_ = mpin->getOID();
  return pub(mpin);
}

dbMPin* dbMPin::getMPin(dbMaster* master, uint32_t oid)
{
  _dbMaster* master_impl = impl(master);
  return pub(master_impl->mpin_tbl_->getPtr(oid));
}

void _dbMPin::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  MemInfo& ap_info = info.children["aps"];
  for (const auto& v : aps_) {
    ap_info.add(v);
  }
}
}  // namespace odb
