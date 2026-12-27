// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbTechLayerBoundaryBlockageRule.h"

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbProperty.h"
#include "dbTable.h"
#include "dbTechLayer.h"
#include "odb/db.h"
namespace odb {
template class dbTable<_dbTechLayerBoundaryBlockageRule>;

bool _dbTechLayerBoundaryBlockageRule::operator==(
    const _dbTechLayerBoundaryBlockageRule& rhs) const
{
  return size_ == rhs.size_;
}

bool _dbTechLayerBoundaryBlockageRule::operator<(
    const _dbTechLayerBoundaryBlockageRule& rhs) const
{
  return true;
}

_dbTechLayerBoundaryBlockageRule::_dbTechLayerBoundaryBlockageRule(
    _dbDatabase* db)
{
  size_ = 0;
}

dbIStream& operator>>(dbIStream& stream, _dbTechLayerBoundaryBlockageRule& obj)
{
  stream >> obj.size_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream,
                      const _dbTechLayerBoundaryBlockageRule& obj)
{
  stream << obj.size_;
  return stream;
}

void _dbTechLayerBoundaryBlockageRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

////////////////////////////////////////////////////////////////////
//
// dbTechLayerBoundaryBlockageRule - Methods
//
////////////////////////////////////////////////////////////////////

void dbTechLayerBoundaryBlockageRule::setSize(int size)
{
  _dbTechLayerBoundaryBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryBlockageRule*>(this);

  obj->size_ = size;
}

int dbTechLayerBoundaryBlockageRule::getSize() const
{
  const _dbTechLayerBoundaryBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryBlockageRule*>(this);
  return obj->size_;
}

dbTechLayerBoundaryBlockageRule* dbTechLayerBoundaryBlockageRule::create(
    dbTechLayer* parent)
{
  _dbTechLayer* _parent = reinterpret_cast<_dbTechLayer*>(parent);
  return reinterpret_cast<dbTechLayerBoundaryBlockageRule*>(
      _parent->boundary_blockage_rules_tbl_->create());
}
void dbTechLayerBoundaryBlockageRule::destroy(
    dbTechLayerBoundaryBlockageRule* obj)
{
  _dbTechLayer* _parent
      = static_cast<_dbTechLayer*>(obj->getImpl()->getOwner());
  dbProperty::destroyProperties(obj);
  _parent->boundary_blockage_rules_tbl_->destroy(
      reinterpret_cast<_dbTechLayerBoundaryBlockageRule*>(obj));
}
}  // namespace odb
// Generator Code End Cpp
