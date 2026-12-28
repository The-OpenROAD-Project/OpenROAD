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

struct dbMasterTapCenterOffsetFlags
{
  bool left_valid : 1;
  bool right_valid : 1;
  uint32_t spare_bits : 30;
};

class _dbMasterTapCenterOffset : public _dbObject
{
 public:
  _dbMasterTapCenterOffset(_dbDatabase*);

  bool operator==(const _dbMasterTapCenterOffset& rhs) const;
  bool operator!=(const _dbMasterTapCenterOffset& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbMasterTapCenterOffset& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbMasterTapCenterOffsetFlags flags_;
  int half_row_;
  int left_offset_;
  int right_offset_;
};
dbIStream& operator>>(dbIStream& stream, _dbMasterTapCenterOffset& obj);
dbOStream& operator<<(dbOStream& stream, const _dbMasterTapCenterOffset& obj);

class dbMasterTapCenterOffset;

template <>
struct dbImplType<dbMasterTapCenterOffset>
{
  using type = _dbMasterTapCenterOffset;
};

template <>
struct dbPublicType<_dbMasterTapCenterOffset>
{
  using type = dbMasterTapCenterOffset;
};

}  // namespace odb
// Generator Code End Header