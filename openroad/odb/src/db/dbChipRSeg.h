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
class _dbChipNet;
class _dbChipCapNode;

class _dbChipRSeg : public _dbObject
{
 public:
  _dbChipRSeg(_dbDatabase*);

  bool operator==(const _dbChipRSeg& rhs) const;
  bool operator!=(const _dbChipRSeg& rhs) const { return !operator==(rhs); }
  bool operator<(const _dbChipRSeg& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  dbId<_dbChipNet> chip_net_;
  dbId<_dbChipRSeg> next_chip_net_r_seg_;
  dbId<_dbChipCapNode> source_cap_node_;
  dbId<_dbChipCapNode> target_cap_node_;
  float resistance_;
};
dbIStream& operator>>(dbIStream& stream, _dbChipRSeg& obj);
dbOStream& operator<<(dbOStream& stream, const _dbChipRSeg& obj);

class dbChipRSeg;

template <>
struct dbImplType<dbChipRSeg>
{
  using type = _dbChipRSeg;
};

template <>
struct dbPublicType<_dbChipRSeg>
{
  using type = dbChipRSeg;
};

}  // namespace odb
// Generator Code End Header