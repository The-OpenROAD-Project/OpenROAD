// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbGDSBox.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "odb/db.h"
// User Code Begin Includes
#include "dbGDSStructure.h"
#include "odb/geom.h"
// User Code End Includes
namespace odb {
template class dbTable<_dbGDSBox>;

bool _dbGDSBox::operator==(const _dbGDSBox& rhs) const
{
  // NOLINTBEGIN(readability-simplify-boolean-expr)
  if (layer_ != rhs.layer_) {
    return false;
  }
  if (datatype_ != rhs.datatype_) {
    return false;
  }
  if (bounds_ != rhs.bounds_) {
    return false;
  }

  return true;
  // NOLINTEND(readability-simplify-boolean-expr)
}

bool _dbGDSBox::operator<(const _dbGDSBox& rhs) const
{
  return true;
}

_dbGDSBox::_dbGDSBox(_dbDatabase* db)
{
  layer_ = 0;
  datatype_ = 0;
}

dbIStream& operator>>(dbIStream& stream, _dbGDSBox& obj)
{
  stream >> obj.layer_;
  stream >> obj.datatype_;
  stream >> obj.bounds_;
  stream >> obj.propattr_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbGDSBox& obj)
{
  stream << obj.layer_;
  stream << obj.datatype_;
  stream << obj.bounds_;
  stream << obj.propattr_;
  return stream;
}

void _dbGDSBox::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  // User Code Begin collectMemInfo
  info.children["propattr"].add(propattr_);
  for (auto& [i, s] : propattr_) {
    info.children["propattr"].add(s);
  }
  // User Code End collectMemInfo
}

////////////////////////////////////////////////////////////////////
//
// dbGDSBox - Methods
//
////////////////////////////////////////////////////////////////////

void dbGDSBox::setLayer(int16_t layer)
{
  _dbGDSBox* obj = reinterpret_cast<_dbGDSBox*>(this);

  obj->layer_ = layer;
}

int16_t dbGDSBox::getLayer() const
{
  const _dbGDSBox* obj = reinterpret_cast<const _dbGDSBox*>(this);
  return obj->layer_;
}

void dbGDSBox::setDatatype(int16_t datatype)
{
  _dbGDSBox* obj = reinterpret_cast<_dbGDSBox*>(this);

  obj->datatype_ = datatype;
}

int16_t dbGDSBox::getDatatype() const
{
  const _dbGDSBox* obj = reinterpret_cast<const _dbGDSBox*>(this);
  return obj->datatype_;
}

void dbGDSBox::setBounds(const Rect& bounds)
{
  _dbGDSBox* obj = reinterpret_cast<_dbGDSBox*>(this);

  obj->bounds_ = bounds;
}

Rect dbGDSBox::getBounds() const
{
  const _dbGDSBox* obj = reinterpret_cast<const _dbGDSBox*>(this);
  return obj->bounds_;
}

// User Code Begin dbGDSBoxPublicMethods
const std::vector<std::pair<std::int16_t, std::string>>& dbGDSBox::getPropattr()
    const
{
  auto* obj = impl(this);
  return obj->propattr_;
}

void dbGDSBox::addPropattr(std::int16_t type, const std::string& value)
{
  auto* obj = impl(this);
  obj->propattr_.emplace_back(type, value);
}

dbGDSBox* dbGDSBox::create(dbGDSStructure* structure)
{
  auto* obj = impl(structure);
  return pub(obj->boxes_->create());
}

void dbGDSBox::destroy(dbGDSBox* box)
{
  auto* obj = impl(box);
  auto* structure = static_cast<_dbGDSStructure*>(obj->getOwner());
  structure->boxes_->destroy(obj);
}
// User Code End dbGDSBoxPublicMethods
}  // namespace odb
   // Generator Code End Cpp
