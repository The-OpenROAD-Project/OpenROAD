// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstdint>

#include "dbCore.h"
#include "odb/dbId.h"
#include "odb/dbIterator.h"

namespace odb {

class _dbBox;
class _dbPolygon;

template <uint32_t page_size>
class dbBoxItr : public dbIterator
{
 public:
  dbBoxItr(dbTable<_dbBox, page_size>* box_tbl,
           dbTable<_dbPolygon, page_size>* pbox_tbl,
           bool include_polygons,
           bool include_sub_vias = false)
  {
    box_tbl_ = box_tbl;
    pbox_tbl_ = pbox_tbl;
    include_polygons_ = include_polygons;
    include_sub_vias_ = include_sub_vias;
  }

  bool reversible() const override;
  bool orderReversed() const override;
  void reverse(dbObject* parent) override;
  uint32_t sequential() const override;
  uint32_t size(dbObject* parent) const override;
  uint32_t begin(dbObject* parent) const override;
  uint32_t end(dbObject* parent) const override;
  uint32_t next(uint32_t id, dbObject* parent) const override;
  dbObject* getObject(uint32_t id, dbObject* parent) override;

 private:
  dbTable<_dbBox, page_size>* box_tbl_;
  dbTable<_dbPolygon, page_size>* pbox_tbl_;
  bool include_polygons_;
  bool include_sub_vias_;
};

}  // namespace odb
