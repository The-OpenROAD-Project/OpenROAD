// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>

#include "dbCore.h"
#include "odb/dbId.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbChipBumpInst;
class _dbUnfoldedChipRegionInst;

class _dbUnfoldedChipBumpInst : public _dbObject
{
 public:
  _dbUnfoldedChipBumpInst(_dbDatabase*);

  bool operator==(const _dbUnfoldedChipBumpInst& rhs) const;
  bool operator!=(const _dbUnfoldedChipBumpInst& rhs) const
  {
    return !operator==(rhs);
  }
  bool operator<(const _dbUnfoldedChipBumpInst& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbId<_dbChipBumpInst> chip_bump_inst_;
  dbId<_dbUnfoldedChipRegionInst> parent_region_;
  dbId<_dbUnfoldedChipBumpInst> region_next_;
  uint32_t pad_for_pointer_tag_alignment_;
};
dbIStream& operator>>(dbIStream& stream, _dbUnfoldedChipBumpInst& obj);
dbOStream& operator<<(dbOStream& stream, const _dbUnfoldedChipBumpInst& obj);

class dbUnfoldedChipBumpInst;

template <>
struct dbImplType<dbUnfoldedChipBumpInst>
{
  using type = _dbUnfoldedChipBumpInst;
};

template <>
struct dbPublicType<_dbUnfoldedChipBumpInst>
{
  using type = dbUnfoldedChipBumpInst;
};

}  // namespace odb
// Generator Code End Header