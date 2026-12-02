// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>

#include "dbCore.h"
#include "dbVector.h"
// User Code Begin Includes
#include <utility>
// User Code End Includes

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;

struct dbTechLayerEolExtensionRuleFlags
{
  bool parallel_only : 1;
  uint32_t spare_bits : 31;
};

class _dbTechLayerEolExtensionRule : public _dbObject
{
 public:
  _dbTechLayerEolExtensionRule(_dbDatabase*);

  bool operator==(const _dbTechLayerEolExtensionRule& rhs) const;
  bool operator!=(const _dbTechLayerEolExtensionRule& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechLayerEolExtensionRule& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbTechLayerEolExtensionRuleFlags flags_;
  int spacing_;
  dbVector<std::pair<int, int>> extension_tbl_;
};
dbIStream& operator>>(dbIStream& stream, _dbTechLayerEolExtensionRule& obj);
dbOStream& operator<<(dbOStream& stream,
                      const _dbTechLayerEolExtensionRule& obj);

class dbTechLayerEolExtensionRule;

template <>
struct dbImplType<dbTechLayerEolExtensionRule>
{
  using type = _dbTechLayerEolExtensionRule;
};

template <>
struct dbPublicType<_dbTechLayerEolExtensionRule>
{
  using type = dbTechLayerEolExtensionRule;
};

}  // namespace odb
   // Generator Code End Header
