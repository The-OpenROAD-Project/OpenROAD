// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "dbCore.h"
#include "dbInst.h"
#include "dbScanPin.h"
#include "dbVector.h"
#include "odb/db.h"
#include "odb/dbId.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbScanPin;
class _dbInst;

class _dbScanInst : public _dbObject
{
 public:
  _dbScanInst(_dbDatabase*);

  bool operator==(const _dbScanInst& rhs) const;
  bool operator!=(const _dbScanInst& rhs) const { return !operator==(rhs); }
  bool operator<(const _dbScanInst& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  uint32_t bits_;
  std::pair<dbId<_dbScanPin>, dbId<_dbScanPin>> access_pins_;
  dbId<_dbScanPin> scan_enable_;
  dbId<_dbInst> inst_;
  std::string scan_clock_;
  uint32_t clock_edge_;
  dbId<_dbScanInst> next_list_scan_inst_;
  dbId<_dbScanInst> prev_list_scan_inst_;
};
dbIStream& operator>>(dbIStream& stream, _dbScanInst& obj);
dbOStream& operator<<(dbOStream& stream, const _dbScanInst& obj);

class dbScanInst;

template <>
struct dbImplType<dbScanInst>
{
  using type = _dbScanInst;
};

template <>
struct dbPublicType<_dbScanInst>
{
  using type = dbScanInst;
};

}  // namespace odb
   // Generator Code End Header
