// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbTechTapDistance.h"

#include <string>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "dbTech.h"
#include "odb/db.h"
// User Code Begin Includes
#include <cstddef>
// User Code End Includes
namespace odb {
template class dbTable<_dbTechTapDistance>;

bool _dbTechTapDistance::operator==(const _dbTechTapDistance& rhs) const
{
  // User Code Begin ==
  if (half_rows_ != rhs.half_rows_) {
    return false;
  }
  if (sides_ != rhs.sides_) {
    return false;
  }
  if (distances_ != rhs.distances_) {
    return false;
  }
  if (rule_names_ != rhs.rule_names_) {
    return false;
  }
  // User Code End ==
  return tap_type_ == rhs.tap_type_;
}

bool _dbTechTapDistance::operator<(const _dbTechTapDistance& rhs) const
{
  return true;
}

_dbTechTapDistance::_dbTechTapDistance(_dbDatabase* db)
{
}

dbIStream& operator>>(dbIStream& stream, _dbTechTapDistance& obj)
{
  stream >> obj.tap_type_;
  stream >> obj.half_rows_;
  stream >> obj.sides_;
  stream >> obj.distances_;
  stream >> obj.rule_names_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbTechTapDistance& obj)
{
  stream << obj.tap_type_;
  stream << obj.half_rows_;
  stream << obj.sides_;
  stream << obj.distances_;
  stream << obj.rule_names_;
  return stream;
}

void _dbTechTapDistance::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["tap_type"].add(tap_type_);
  info.children["half_rows"].add(half_rows_);
  info.children["sides"].add(sides_);
  info.children["distances"].add(distances_);
  info.children["rule_names"].add(rule_names_);
}

////////////////////////////////////////////////////////////////////
//
// dbTechTapDistance - Methods
//
////////////////////////////////////////////////////////////////////

void dbTechTapDistance::setTapType(const std::string& tap_type)
{
  _dbTechTapDistance* obj = reinterpret_cast<_dbTechTapDistance*>(this);

  obj->tap_type_ = tap_type;
}

const std::string& dbTechTapDistance::getTapType() const
{
  const _dbTechTapDistance* obj
      = reinterpret_cast<const _dbTechTapDistance*>(this);
  return obj->tap_type_;
}

// User Code Begin dbTechTapDistancePublicMethods
void dbTechTapDistance::addEntry(int half_row,
                                 Side side,
                                 int distance,
                                 const std::string& rule_name)
{
  _dbTechTapDistance* obj = impl(this);
  obj->half_rows_.push_back(half_row);
  obj->sides_.push_back(static_cast<int>(side));
  obj->distances_.push_back(distance);
  obj->rule_names_.push_back(rule_name);
}

size_t dbTechTapDistance::getEntryCount() const
{
  const _dbTechTapDistance* obj = impl(this);
  return obj->half_rows_.size();
}

int dbTechTapDistance::getHalfRow(size_t idx) const
{
  const _dbTechTapDistance* obj = impl(this);
  return obj->half_rows_[idx];
}

dbTechTapDistance::Side dbTechTapDistance::getSide(size_t idx) const
{
  const _dbTechTapDistance* obj = impl(this);
  return static_cast<Side>(obj->sides_[idx]);
}

int dbTechTapDistance::getDistance(size_t idx) const
{
  const _dbTechTapDistance* obj = impl(this);
  return obj->distances_[idx];
}

const std::string& dbTechTapDistance::getRuleName(size_t idx) const
{
  const _dbTechTapDistance* obj = impl(this);
  return obj->rule_names_[idx];
}

bool dbTechTapDistance::isRule(size_t idx) const
{
  const _dbTechTapDistance* obj = impl(this);
  return !obj->rule_names_[idx].empty();
}

dbTechTapDistanceRule* dbTechTapDistance::getTapDistanceRule(size_t idx) const
{
  const _dbTechTapDistance* obj = impl(this);
  if (obj->rule_names_[idx].empty()) {
    return nullptr;
  }
  const _dbTech* tech = static_cast<const _dbTech*>(obj->getOwner());
  return pub(tech)->findTapDistanceRule(obj->rule_names_[idx]);
}

int dbTechTapDistance::findEntryIndex(int half_row, Side side) const
{
  const _dbTechTapDistance* obj = impl(this);
  const int side_val = static_cast<int>(side);
  for (size_t i = 0; i < obj->half_rows_.size(); ++i) {
    if (obj->half_rows_[i] == half_row && obj->sides_[i] == side_val) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

dbTechTapDistance* dbTechTapDistance::create(dbTech* tech)
{
  _dbTech* _tech = impl(tech);
  auto* td = _tech->tap_distance_tbl_->create();
  return pub(td);
}

void dbTechTapDistance::destroy(dbTechTapDistance* td)
{
  _dbTech* tech = static_cast<_dbTech*>(td->getImpl()->getOwner());
  dbProperty::destroyProperties(td);
  tech->tap_distance_tbl_->destroy(impl(td));
}
// User Code End dbTechTapDistancePublicMethods
}  // namespace odb
// Generator Code End Cpp