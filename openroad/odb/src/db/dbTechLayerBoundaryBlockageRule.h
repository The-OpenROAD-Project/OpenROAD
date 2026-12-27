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

class _dbTechLayerBoundaryBlockageRule : public _dbObject
{
 public:
  _dbTechLayerBoundaryBlockageRule(_dbDatabase*);

  bool operator==(const _dbTechLayerBoundaryBlockageRule& rhs) const;
  bool operator!=(const _dbTechLayerBoundaryBlockageRule& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechLayerBoundaryBlockageRule& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  int size_;
};
dbIStream& operator>>(dbIStream& stream, _dbTechLayerBoundaryBlockageRule& obj);
dbOStream& operator<<(dbOStream& stream,
                      const _dbTechLayerBoundaryBlockageRule& obj);

class dbTechLayerBoundaryBlockageRule;

template <>
struct dbImplType<dbTechLayerBoundaryBlockageRule>
{
  using type = _dbTechLayerBoundaryBlockageRule;
};

template <>
struct dbPublicType<_dbTechLayerBoundaryBlockageRule>
{
  using type = dbTechLayerBoundaryBlockageRule;
};

}  // namespace odb
// Generator Code End Header
