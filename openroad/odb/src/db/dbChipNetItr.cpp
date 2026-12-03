// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbChipNetItr.h"

#include <cstdint>

#include "dbChip.h"
#include "dbChipNet.h"
#include "dbTable.h"
#include "odb/dbObject.h"

namespace odb {

////////////////////////////////////////////////////////////////////
//
// dbChipNetItr - Methods
//
////////////////////////////////////////////////////////////////////

bool dbChipNetItr::reversible() const
{
  return true;
}

bool dbChipNetItr::orderReversed() const
{
  return true;
}

void dbChipNetItr::reverse(dbObject* parent)
{
  // User Code Begin reverse
  _dbChip* chip = static_cast<_dbChip*>(parent);
  uint32_t id = chip->nets_;
  uint32_t list = 0;

  while (id != 0) {
    _dbChipNet* chipnet = chip_net_tbl_->getPtr(id);
    uint32_t n = chipnet->chip_net_next_;
    chipnet->chip_net_next_ = list;
    list = id;
    id = n;
  }
  chip->nets_ = list;
  // User Code End reverse
}

uint32_t dbChipNetItr::sequential() const
{
  return 0;
}

uint32_t dbChipNetItr::size(dbObject* parent) const
{
  uint32_t id;
  uint32_t cnt = 0;

  for (id = dbChipNetItr::begin(parent); id != dbChipNetItr::end(parent);
       id = dbChipNetItr::next(id, parent)) {
    ++cnt;
  }

  return cnt;
}

uint32_t dbChipNetItr::begin(dbObject* parent) const
{
  // User Code Begin begin
  _dbChip* chip = static_cast<_dbChip*>(parent);
  return chip->nets_;
  // User Code End begin
}

uint32_t dbChipNetItr::end(dbObject* /* unused: parent */) const
{
  return 0;
}

uint32_t dbChipNetItr::next(uint32_t id, dbObject* /* parent */) const
{
  // User Code Begin next
  _dbChipNet* chipnet = chip_net_tbl_->getPtr(id);
  return chipnet->chip_net_next_;
  // User Code End next
}

dbObject* dbChipNetItr::getObject(uint32_t id, dbObject* /* parent */)
{
  return chip_net_tbl_->getPtr(id);
}
}  // namespace odb
// Generator Code End Cpp
