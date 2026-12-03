// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>
#include <string>

#include "dbCore.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;

class _dbTechLayerMaxSpacingRule : public _dbObject
{
 public:
  _dbTechLayerMaxSpacingRule(_dbDatabase*);

  bool operator==(const _dbTechLayerMaxSpacingRule& rhs) const;
  bool operator!=(const _dbTechLayerMaxSpacingRule& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechLayerMaxSpacingRule& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  std::string cut_class_;
  int max_spacing_;
  int width_;
  int length_;
};
dbIStream& operator>>(dbIStream& stream, _dbTechLayerMaxSpacingRule& obj);
dbOStream& operator<<(dbOStream& stream, const _dbTechLayerMaxSpacingRule& obj);

class dbTechLayerMaxSpacingRule;

template <>
struct dbImplType<dbTechLayerMaxSpacingRule>
{
  using type = _dbTechLayerMaxSpacingRule;
};

template <>
struct dbPublicType<_dbTechLayerMaxSpacingRule>
{
  using type = dbTechLayerMaxSpacingRule;
};

}  // namespace odb
   // Generator Code End Header
