// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbSBoxItr.h"

#include <cstdint>

#include "dbBlock.h"
#include "dbSBox.h"
#include "dbSWire.h"
#include "dbTable.h"
#include "odb/dbObject.h"

namespace odb {

bool dbSBoxItr::reversible() const
{
  return true;
}

bool dbSBoxItr::orderReversed() const
{
  return true;
}

void dbSBoxItr::reverse(dbObject* parent)
{
  if (parent->getImpl()->getType() == dbSWireObj) {
    _dbSWire* wire = static_cast<_dbSWire*>(parent);
    uint32_t id = wire->wires_;
    uint32_t list = 0;

    while (id != 0) {
      _dbSBox* b = box_tbl_->getPtr(id);
      uint32_t n = b->next_box_;
      b->next_box_ = list;
      list = id;
      id = n;
    }

    wire->wires_ = list;
  }
}

uint32_t dbSBoxItr::sequential() const
{
  return 0;
}

uint32_t dbSBoxItr::size(dbObject* parent) const
{
  uint32_t id;
  uint32_t cnt = 0;

  for (id = dbSBoxItr::begin(parent); id != dbSBoxItr::end(parent);
       id = dbSBoxItr::next(id, parent)) {
    ++cnt;
  }

  return cnt;
}

uint32_t dbSBoxItr::begin(dbObject* parent) const
{
  if (parent->getImpl()->getType() == dbSWireObj) {
    _dbSWire* wire = static_cast<_dbSWire*>(parent);
    return wire->wires_;
  }

  return 0;
}

uint32_t dbSBoxItr::end(dbObject* /* unused: parent */) const
{
  return 0;
}

uint32_t dbSBoxItr::next(uint32_t id, dbObject* /* parent */) const
{
  _dbSBox* box = box_tbl_->getPtr(id);
  return box->next_box_;
}

dbObject* dbSBoxItr::getObject(uint32_t id, dbObject* /* parent */)
{
  return box_tbl_->getPtr(id);
}

}  // namespace odb
