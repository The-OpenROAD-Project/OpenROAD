// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "dbCore.h"
#include "odb/dbId.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbChip;
class _dbChipInst;
class _dbChipBumpInst;
class _dbChipCapNode;
class _dbChipRSeg;

class _dbChipNet : public _dbObject
{
 public:
  _dbChipNet(_dbDatabase*);

  bool operator==(const _dbChipNet& rhs) const;
  bool operator!=(const _dbChipNet& rhs) const { return !operator==(rhs); }
  bool operator<(const _dbChipNet& rhs) const;
  void collectMemInfo(MemInfo& info) const;

  std::string name_;
  dbId<_dbChip> chip_;
  dbId<_dbChipNet> chip_net_next_;
  std::vector<std::pair<std::vector<dbId<_dbChipInst>>, dbId<_dbChipBumpInst>>>
      bump_insts_paths_;
  dbId<_dbChipCapNode> first_cap_node_;
  dbId<_dbChipRSeg> first_r_seg_;
};
dbIStream& operator>>(dbIStream& stream, _dbChipNet& obj);
dbOStream& operator<<(dbOStream& stream, const _dbChipNet& obj);

class dbChipNet;

template <>
struct dbImplType<dbChipNet>
{
  using type = _dbChipNet;
};

template <>
struct dbPublicType<_dbChipNet>
{
  using type = dbChipNet;
};

}  // namespace odb
// Generator Code End Header