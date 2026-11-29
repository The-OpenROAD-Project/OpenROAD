// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>

#include "dbCore.h"
#include "dbVector.h"
#include "odb/db.h"
#include "odb/dbId.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbTechLayerCutClassRule;

class _dbTechLayerCutEnclosureTableDefRule : public _dbObject
{
 public:
  _dbTechLayerCutEnclosureTableDefRule(_dbDatabase*);

  bool operator==(const _dbTechLayerCutEnclosureTableDefRule& rhs) const;
  bool operator!=(const _dbTechLayerCutEnclosureTableDefRule& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechLayerCutEnclosureTableDefRule& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbId<_dbTechLayerCutClassRule> cut_class_;
  dbVector<dbTechLayerCutEnclosureTableDefRule::DefaultRow> default_rows_;
  dbVector<dbTechLayerCutEnclosureTableDefRule::WidthRow> width_rows_;
};
dbIStream& operator>>(dbIStream& stream,
                      _dbTechLayerCutEnclosureTableDefRule& obj);
dbOStream& operator<<(dbOStream& stream,
                      const _dbTechLayerCutEnclosureTableDefRule& obj);

class dbTechLayerCutEnclosureTableDefRule;

template <>
struct dbImplType<dbTechLayerCutEnclosureTableDefRule>
{
  using type = _dbTechLayerCutEnclosureTableDefRule;
};

template <>
struct dbPublicType<_dbTechLayerCutEnclosureTableDefRule>
{
  using type = dbTechLayerCutEnclosureTableDefRule;
};

}  // namespace odb
// Generator Code End Header
