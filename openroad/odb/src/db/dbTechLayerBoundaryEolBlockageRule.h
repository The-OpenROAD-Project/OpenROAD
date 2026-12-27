// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>

#include "dbCore.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;

struct dbTechLayerBoundaryEolBlockageRuleFlags
{
  bool parallel_valid : 1;
  uint32_t spare_bits : 31;
};

class _dbTechLayerBoundaryEolBlockageRule : public _dbObject
{
 public:
  _dbTechLayerBoundaryEolBlockageRule(_dbDatabase*);

  bool operator==(const _dbTechLayerBoundaryEolBlockageRule& rhs) const;
  bool operator!=(const _dbTechLayerBoundaryEolBlockageRule& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechLayerBoundaryEolBlockageRule& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbTechLayerBoundaryEolBlockageRuleFlags flags_;
  int size_;
  int offset_;
  int par_length_;
  int par_within_;
  int spacing_;
};
dbIStream& operator>>(dbIStream& stream,
                      _dbTechLayerBoundaryEolBlockageRule& obj);
dbOStream& operator<<(dbOStream& stream,
                      const _dbTechLayerBoundaryEolBlockageRule& obj);

class dbTechLayerBoundaryEolBlockageRule;

template <>
struct dbImplType<dbTechLayerBoundaryEolBlockageRule>
{
  using type = _dbTechLayerBoundaryEolBlockageRule;
};

template <>
struct dbPublicType<_dbTechLayerBoundaryEolBlockageRule>
{
  using type = dbTechLayerBoundaryEolBlockageRule;
};

}  // namespace odb
// Generator Code End Header
