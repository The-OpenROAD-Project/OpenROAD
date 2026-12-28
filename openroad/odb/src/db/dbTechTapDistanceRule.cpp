// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbTechTapDistanceRule.h"

#include <cstdint>
#include <cstring>
#include <string>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "odb/db.h"
// User Code Begin Includes
#include <cstddef>
#include <utility>
#include <vector>
// User Code End Includes
namespace odb {
template class dbTable<_dbTechTapDistanceRule>;

bool _dbTechTapDistanceRule::operator==(const _dbTechTapDistanceRule& rhs) const
{
  if (flags_.default_distance_valid != rhs.flags_.default_distance_valid) {
    return false;
  }
  if (rule_name_ != rhs.rule_name_) {
    return false;
  }
  if (default_distance_ != rhs.default_distance_) {
    return false;
  }

  // User Code Begin ==
  if (layers_ != rhs.layers_) {
    return false;
  }
  if (layer_distances_ != rhs.layer_distances_) {
    return false;
  }
  // User Code End ==
  return true;
}

bool _dbTechTapDistanceRule::operator<(const _dbTechTapDistanceRule& rhs) const
{
  return true;
}

_dbTechTapDistanceRule::_dbTechTapDistanceRule(_dbDatabase* db)
{
  flags_ = {};
  default_distance_ = 0;
}

dbIStream& operator>>(dbIStream& stream, _dbTechTapDistanceRule& obj)
{
  uint32_t flags_bit_field;
  stream >> flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&obj.flags_, &flags_bit_field, sizeof(flags_bit_field));
  stream >> obj.rule_name_;
  stream >> obj.default_distance_;
  stream >> obj.layers_;
  stream >> obj.layer_distances_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbTechTapDistanceRule& obj)
{
  uint32_t flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&flags_bit_field, &obj.flags_, sizeof(obj.flags_));
  stream << flags_bit_field;
  stream << obj.rule_name_;
  stream << obj.default_distance_;
  stream << obj.layers_;
  stream << obj.layer_distances_;
  return stream;
}

void _dbTechTapDistanceRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["rule_name"].add(rule_name_);
  info.children["layers"].add(layers_);
  info.children["layer_distances"].add(layer_distances_);
}

////////////////////////////////////////////////////////////////////
//
// dbTechTapDistanceRule - Methods
//
////////////////////////////////////////////////////////////////////

void dbTechTapDistanceRule::setRuleName(const std::string& rule_name)
{
  _dbTechTapDistanceRule* obj = reinterpret_cast<_dbTechTapDistanceRule*>(this);

  obj->rule_name_ = rule_name;
}

const std::string& dbTechTapDistanceRule::getRuleName() const
{
  const _dbTechTapDistanceRule* obj
      = reinterpret_cast<const _dbTechTapDistanceRule*>(this);
  return obj->rule_name_;
}

void dbTechTapDistanceRule::setDefaultDistance(int default_distance)
{
  _dbTechTapDistanceRule* obj = reinterpret_cast<_dbTechTapDistanceRule*>(this);

  obj->default_distance_ = default_distance;
}

int dbTechTapDistanceRule::getDefaultDistance() const
{
  const _dbTechTapDistanceRule* obj
      = reinterpret_cast<const _dbTechTapDistanceRule*>(this);
  return obj->default_distance_;
}

void dbTechTapDistanceRule::setDefaultDistanceValid(bool default_distance_valid)
{
  _dbTechTapDistanceRule* obj = reinterpret_cast<_dbTechTapDistanceRule*>(this);

  obj->flags_.default_distance_valid = default_distance_valid;
}

bool dbTechTapDistanceRule::isDefaultDistanceValid() const
{
  const _dbTechTapDistanceRule* obj
      = reinterpret_cast<const _dbTechTapDistanceRule*>(this);

  return obj->flags_.default_distance_valid;
}

// User Code Begin dbTechTapDistanceRulePublicMethods
void dbTechTapDistanceRule::addLayerDistance(dbTechLayer* layer, int distance)
{
  _dbTechTapDistanceRule* obj = impl(this);
  obj->layers_.push_back(layer->getImpl()->getOID());
  obj->layer_distances_.push_back(distance);
}

std::vector<std::pair<dbTechLayer*, int>>
dbTechTapDistanceRule::getLayerDistances() const
{
  const _dbTechTapDistanceRule* obj = impl(this);
  const _dbTech* tech = static_cast<const _dbTech*>(obj->getOwner());
  std::vector<std::pair<dbTechLayer*, int>> result;
  result.reserve(obj->layers_.size());
  for (size_t i = 0; i < obj->layers_.size(); ++i) {
    dbTechLayer* layer = pub(tech->layer_tbl_->getPtr(obj->layers_[i]));
    result.emplace_back(layer, obj->layer_distances_[i]);
  }
  return result;
}

bool dbTechTapDistanceRule::findLayerDistance(const dbTechLayer* layer,
                                              int& distance) const
{
  const _dbTechTapDistanceRule* obj = impl(this);
  const dbId<_dbTechLayer> lid = layer->getImpl()->getOID();
  for (size_t i = 0; i < obj->layers_.size(); ++i) {
    if (obj->layers_[i] == lid) {
      distance = obj->layer_distances_[i];
      return true;
    }
  }
  if (obj->flags_.default_distance_valid) {
    distance = obj->default_distance_;
    return true;
  }
  return false;
}

dbTechTapDistanceRule* dbTechTapDistanceRule::create(dbTech* tech)
{
  _dbTech* _tech = impl(tech);
  auto* rule = _tech->tap_distance_rule_tbl_->create();
  return pub(rule);
}

void dbTechTapDistanceRule::destroy(dbTechTapDistanceRule* rule)
{
  _dbTech* tech = static_cast<_dbTech*>(rule->getImpl()->getOwner());
  dbProperty::destroyProperties(rule);
  tech->tap_distance_rule_tbl_->destroy(impl(rule));
}
// User Code End dbTechTapDistanceRulePublicMethods
}  // namespace odb
// Generator Code End Cpp