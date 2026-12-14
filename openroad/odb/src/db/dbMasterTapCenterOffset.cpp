// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbMasterTapCenterOffset.h"

#include <cstdint>
#include <cstring>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbMaster.h"
#include "dbTable.h"
#include "odb/db.h"
namespace odb {
template class dbTable<_dbMasterTapCenterOffset>;
// User Code Begin Static
template class dbTable<_dbMasterTapCenterOffset, 8>;
// User Code End Static

bool _dbMasterTapCenterOffset::operator==(
    const _dbMasterTapCenterOffset& rhs) const
{
  if (flags_.left_valid != rhs.flags_.left_valid) {
    return false;
  }
  if (flags_.right_valid != rhs.flags_.right_valid) {
    return false;
  }
  if (half_row_ != rhs.half_row_) {
    return false;
  }
  if (left_offset_ != rhs.left_offset_) {
    return false;
  }
  if (right_offset_ != rhs.right_offset_) {
    return false;
  }

  return true;
}

bool _dbMasterTapCenterOffset::operator<(
    const _dbMasterTapCenterOffset& rhs) const
{
  return true;
}

_dbMasterTapCenterOffset::_dbMasterTapCenterOffset(_dbDatabase* db)
{
  flags_ = {};
  half_row_ = 0;
  left_offset_ = 0;
  right_offset_ = 0;
}

dbIStream& operator>>(dbIStream& stream, _dbMasterTapCenterOffset& obj)
{
  uint32_t flags_bit_field;
  stream >> flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&obj.flags_, &flags_bit_field, sizeof(flags_bit_field));
  stream >> obj.half_row_;
  stream >> obj.left_offset_;
  stream >> obj.right_offset_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbMasterTapCenterOffset& obj)
{
  uint32_t flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&flags_bit_field, &obj.flags_, sizeof(obj.flags_));
  stream << flags_bit_field;
  stream << obj.half_row_;
  stream << obj.left_offset_;
  stream << obj.right_offset_;
  return stream;
}

void _dbMasterTapCenterOffset::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

////////////////////////////////////////////////////////////////////
//
// dbMasterTapCenterOffset - Methods
//
////////////////////////////////////////////////////////////////////

void dbMasterTapCenterOffset::setHalfRow(int half_row)
{
  _dbMasterTapCenterOffset* obj
      = reinterpret_cast<_dbMasterTapCenterOffset*>(this);

  obj->half_row_ = half_row;
}

int dbMasterTapCenterOffset::getHalfRow() const
{
  const _dbMasterTapCenterOffset* obj
      = reinterpret_cast<const _dbMasterTapCenterOffset*>(this);
  return obj->half_row_;
}

void dbMasterTapCenterOffset::setLeftOffset(int left_offset)
{
  _dbMasterTapCenterOffset* obj
      = reinterpret_cast<_dbMasterTapCenterOffset*>(this);

  obj->left_offset_ = left_offset;
}

int dbMasterTapCenterOffset::getLeftOffset() const
{
  const _dbMasterTapCenterOffset* obj
      = reinterpret_cast<const _dbMasterTapCenterOffset*>(this);
  return obj->left_offset_;
}

void dbMasterTapCenterOffset::setRightOffset(int right_offset)
{
  _dbMasterTapCenterOffset* obj
      = reinterpret_cast<_dbMasterTapCenterOffset*>(this);

  obj->right_offset_ = right_offset;
}

int dbMasterTapCenterOffset::getRightOffset() const
{
  const _dbMasterTapCenterOffset* obj
      = reinterpret_cast<const _dbMasterTapCenterOffset*>(this);
  return obj->right_offset_;
}

void dbMasterTapCenterOffset::setLeftValid(bool left_valid)
{
  _dbMasterTapCenterOffset* obj
      = reinterpret_cast<_dbMasterTapCenterOffset*>(this);

  obj->flags_.left_valid = left_valid;
}

bool dbMasterTapCenterOffset::isLeftValid() const
{
  const _dbMasterTapCenterOffset* obj
      = reinterpret_cast<const _dbMasterTapCenterOffset*>(this);

  return obj->flags_.left_valid;
}

void dbMasterTapCenterOffset::setRightValid(bool right_valid)
{
  _dbMasterTapCenterOffset* obj
      = reinterpret_cast<_dbMasterTapCenterOffset*>(this);

  obj->flags_.right_valid = right_valid;
}

bool dbMasterTapCenterOffset::isRightValid() const
{
  const _dbMasterTapCenterOffset* obj
      = reinterpret_cast<const _dbMasterTapCenterOffset*>(this);

  return obj->flags_.right_valid;
}

// User Code Begin dbMasterTapCenterOffsetPublicMethods
dbMasterTapCenterOffset* dbMasterTapCenterOffset::create(dbMaster* master)
{
  _dbMaster* _master = impl(master);
  auto offset = _master->tap_center_offsets_tbl_->create();
  return pub(offset);
}

void dbMasterTapCenterOffset::destroy(dbMasterTapCenterOffset* offset)
{
  _dbMaster* master = static_cast<_dbMaster*>(offset->getImpl()->getOwner());
  dbProperty::destroyProperties(offset);
  master->tap_center_offsets_tbl_->destroy(impl(offset));
}
// User Code End dbMasterTapCenterOffsetPublicMethods
}  // namespace odb
// Generator Code End Cpp