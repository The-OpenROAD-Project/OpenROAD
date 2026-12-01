// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "dbCore.h"
#include "dbGDSStructure.h"
// User Code Begin Includes
#include "odb/geom.h"
// User Code End Includes

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;

class _dbGDSBox : public _dbObject
{
 public:
  _dbGDSBox(_dbDatabase*);

  bool operator==(const _dbGDSBox& rhs) const;
  bool operator!=(const _dbGDSBox& rhs) const { return !operator==(rhs); }
  bool operator<(const _dbGDSBox& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  int16_t layer_;
  int16_t datatype_;
  Rect bounds_;
  std::vector<std::pair<std::int16_t, std::string>> propattr_;
};
dbIStream& operator>>(dbIStream& stream, _dbGDSBox& obj);
dbOStream& operator<<(dbOStream& stream, const _dbGDSBox& obj);

class dbGDSBox;

template <>
struct dbImplType<dbGDSBox>
{
  using type = _dbGDSBox;
};

template <>
struct dbPublicType<_dbGDSBox>
{
  using type = dbGDSBox;
};

}  // namespace odb
   // Generator Code End Header
