// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbTechLayerBoundaryEolBlockageRule.h"

#include <cstdint>
#include <cstring>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbProperty.h"
#include "dbTable.h"
#include "dbTechLayer.h"
#include "odb/db.h"
namespace odb {
template class dbTable<_dbTechLayerBoundaryEolBlockageRule>;

bool _dbTechLayerBoundaryEolBlockageRule::operator==(
    const _dbTechLayerBoundaryEolBlockageRule& rhs) const
{
  if (flags_.parallel_valid != rhs.flags_.parallel_valid) {
    return false;
  }
  if (size_ != rhs.size_) {
    return false;
  }
  if (offset_ != rhs.offset_) {
    return false;
  }
  if (par_length_ != rhs.par_length_) {
    return false;
  }
  if (par_within_ != rhs.par_within_) {
    return false;
  }
  if (spacing_ != rhs.spacing_) {
    return false;
  }

  return true;
}

bool _dbTechLayerBoundaryEolBlockageRule::operator<(
    const _dbTechLayerBoundaryEolBlockageRule& rhs) const
{
  return true;
}

_dbTechLayerBoundaryEolBlockageRule::_dbTechLayerBoundaryEolBlockageRule(
    _dbDatabase* db)
{
  flags_ = {};
  size_ = 0;
  offset_ = 0;
  par_length_ = 0;
  par_within_ = 0;
  spacing_ = 0;
}

dbIStream& operator>>(dbIStream& stream,
                      _dbTechLayerBoundaryEolBlockageRule& obj)
{
  uint32_t flags_bit_field;
  stream >> flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&obj.flags_, &flags_bit_field, sizeof(flags_bit_field));
  stream >> obj.size_;
  stream >> obj.offset_;
  stream >> obj.par_length_;
  stream >> obj.par_within_;
  stream >> obj.spacing_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream,
                      const _dbTechLayerBoundaryEolBlockageRule& obj)
{
  uint32_t flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&flags_bit_field, &obj.flags_, sizeof(obj.flags_));
  stream << flags_bit_field;
  stream << obj.size_;
  stream << obj.offset_;
  stream << obj.par_length_;
  stream << obj.par_within_;
  stream << obj.spacing_;
  return stream;
}

void _dbTechLayerBoundaryEolBlockageRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

////////////////////////////////////////////////////////////////////
//
// dbTechLayerBoundaryEolBlockageRule - Methods
//
////////////////////////////////////////////////////////////////////

void dbTechLayerBoundaryEolBlockageRule::setSize(int size)
{
  _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(this);

  obj->size_ = size;
}

int dbTechLayerBoundaryEolBlockageRule::getSize() const
{
  const _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryEolBlockageRule*>(this);
  return obj->size_;
}

void dbTechLayerBoundaryEolBlockageRule::setOffset(int offset)
{
  _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(this);

  obj->offset_ = offset;
}

int dbTechLayerBoundaryEolBlockageRule::getOffset() const
{
  const _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryEolBlockageRule*>(this);
  return obj->offset_;
}

void dbTechLayerBoundaryEolBlockageRule::setParLength(int par_length)
{
  _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(this);

  obj->par_length_ = par_length;
}

int dbTechLayerBoundaryEolBlockageRule::getParLength() const
{
  const _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryEolBlockageRule*>(this);
  return obj->par_length_;
}

void dbTechLayerBoundaryEolBlockageRule::setParWithin(int par_within)
{
  _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(this);

  obj->par_within_ = par_within;
}

int dbTechLayerBoundaryEolBlockageRule::getParWithin() const
{
  const _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryEolBlockageRule*>(this);
  return obj->par_within_;
}

void dbTechLayerBoundaryEolBlockageRule::setSpacing(int spacing)
{
  _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(this);

  obj->spacing_ = spacing;
}

int dbTechLayerBoundaryEolBlockageRule::getSpacing() const
{
  const _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryEolBlockageRule*>(this);
  return obj->spacing_;
}

void dbTechLayerBoundaryEolBlockageRule::setParallelValid(bool parallel_valid)
{
  _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(this);

  obj->flags_.parallel_valid = parallel_valid;
}

bool dbTechLayerBoundaryEolBlockageRule::isParallelValid() const
{
  const _dbTechLayerBoundaryEolBlockageRule* obj
      = reinterpret_cast<const _dbTechLayerBoundaryEolBlockageRule*>(this);

  return obj->flags_.parallel_valid;
}

dbTechLayerBoundaryEolBlockageRule* dbTechLayerBoundaryEolBlockageRule::create(
    dbTechLayer* parent)
{
  _dbTechLayer* _parent = reinterpret_cast<_dbTechLayer*>(parent);
  return reinterpret_cast<dbTechLayerBoundaryEolBlockageRule*>(
      _parent->boundary_eol_blockage_rules_tbl_->create());
}
void dbTechLayerBoundaryEolBlockageRule::destroy(
    dbTechLayerBoundaryEolBlockageRule* obj)
{
  _dbTechLayer* _parent
      = static_cast<_dbTechLayer*>(obj->getImpl()->getOwner());
  dbProperty::destroyProperties(obj);
  _parent->boundary_eol_blockage_rules_tbl_->destroy(
      reinterpret_cast<_dbTechLayerBoundaryEolBlockageRule*>(obj));
}
}  // namespace odb
// Generator Code End Cpp
