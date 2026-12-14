// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>
#include <string>

#include "dbCore.h"
#include "dbVector.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;

class _dbTechTapDistance : public _dbObject
{
 public:
  _dbTechTapDistance(_dbDatabase*);

  bool operator==(const _dbTechTapDistance& rhs) const;
  bool operator!=(const _dbTechTapDistance& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbTechTapDistance& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  std::string tap_type_;
  dbVector<int> half_rows_;
  dbVector<int> sides_;
  dbVector<int> distances_;
  dbVector<std::string> rule_names_;
};
dbIStream& operator>>(dbIStream& stream, _dbTechTapDistance& obj);
dbOStream& operator<<(dbOStream& stream, const _dbTechTapDistance& obj);

class dbTechTapDistance;

template <>
struct dbImplType<dbTechTapDistance>
{
  using type = _dbTechTapDistance;
};

template <>
struct dbPublicType<_dbTechTapDistance>
{
  using type = dbTechTapDistance;
};

}  // namespace odb
// Generator Code End Header