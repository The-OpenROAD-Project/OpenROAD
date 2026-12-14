// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>
#include <string>

#include "dbCore.h"
#include "dbVector.h"
#include "odb/dbId.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbTechLayer;

struct dbTechTapDistanceRuleFlags
{
  bool default_distance_valid : 1;
  uint32_t spare_bits : 31;
};

class _dbTechTapDistanceRule : public _dbObject
{
 public:
  _dbTechTapDistanceRule(_dbDatabase*);

  bool operator==(const _dbTechTapDistanceRule& rhs) const;
  bool operator!=(const _dbTechTapDistanceRule& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechTapDistanceRule& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbTechTapDistanceRuleFlags flags_;
  std::string rule_name_;
  int default_distance_;
  dbVector<dbId<_dbTechLayer>> layers_;
  dbVector<int> layer_distances_;
};
dbIStream& operator>>(dbIStream& stream, _dbTechTapDistanceRule& obj);
dbOStream& operator<<(dbOStream& stream, const _dbTechTapDistanceRule& obj);

class dbTechTapDistanceRule;

template <>
struct dbImplType<dbTechTapDistanceRule>
{
  using type = _dbTechTapDistanceRule;
};

template <>
struct dbPublicType<_dbTechTapDistanceRule>
{
  using type = dbTechTapDistanceRule;
};

}  // namespace odb
// Generator Code End Header