// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#include "dbFill.h"

#include <cstdint>

#include "dbBlock.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/geom.h"

namespace odb {

template class dbTable<_dbFill>;

bool _dbFill::operator==(const _dbFill& rhs) const
{
  if (flags_.opc != rhs.flags_.opc) {
    return false;
  }

  if (flags_.mask_id != rhs.flags_.mask_id) {
    return false;
  }

  if (flags_.layer_id != rhs.flags_.layer_id) {
    return false;
  }

  if (rect_ != rhs.rect_) {
    return false;
  }

  return true;
}

bool _dbFill::operator<(const _dbFill& rhs) const
{
  if (rect_ < rhs.rect_) {
    return true;
  }

  if (rect_ > rhs.rect_) {
    return false;
  }

  if (flags_.opc < rhs.flags_.opc) {
    return true;
  }

  if (flags_.opc > rhs.flags_.opc) {
    return false;
  }

  if (flags_.mask_id < rhs.flags_.mask_id) {
    return true;
  }

  if (flags_.mask_id > rhs.flags_.mask_id) {
    return false;
  }

  if (flags_.layer_id < rhs.flags_.layer_id) {
    return true;
  }

  if (flags_.layer_id > rhs.flags_.layer_id) {
    return false;
  }

  return false;
}

_dbTechLayer* _dbFill::getTechLayer() const
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  _dbTech* tech = block->getTech();
  return tech->layer_tbl_->getPtr(flags_.layer_id);
}

////////////////////////////////////////////////////////////////////
//
// dbFill - Methods
//
////////////////////////////////////////////////////////////////////

void dbFill::getRect(Rect& rect) const
{
  const _dbFill* fill = impl(this);
  rect = fill->rect_;
}

bool dbFill::needsOPC() const
{
  const _dbFill* fill = impl(this);
  return fill->flags_.opc;
}

uint32_t dbFill::maskNumber() const
{
  const _dbFill* fill = impl(this);
  return fill->flags_.mask_id;
}

dbTechLayer* dbFill::getTechLayer() const
{
  const _dbFill* fill = impl(this);
  return pub(fill->getTechLayer());
}

dbFill* dbFill::create(dbBlock* block,
                       bool needs_opc,
                       uint32_t mask_number,
                       dbTechLayer* layer,
                       int x1,
                       int y1,
                       int x2,
                       int y2)
{
  _dbBlock* block_internal = impl(block);
  _dbFill* fill = block_internal->fill_tbl_->create();
  fill->flags_.opc = needs_opc;
  fill->flags_.mask_id = mask_number;
  fill->flags_.layer_id = layer->getImpl()->getOID();
  fill->rect_.init(x1, y1, x2, y2);

  for (auto cb : block_internal->callbacks_) {
    cb->inDbFillCreate(pub(fill));
  }

  return pub(fill);
}

dbFill* dbFill::create(dbBlock* block,
                       const bool needs_opc,
                       const uint32_t mask_number,
                       dbTechLayer* layer,
                       const Rect& rect)
{
  return create(block,
                needs_opc,
                mask_number,
                layer,
                rect.xMin(),
                rect.yMin(),
                rect.xMax(),
                rect.yMax());
}

void dbFill::destroy(dbFill* fill)
{
  _dbFill* fill_impl = impl(fill);
  _dbBlock* block = static_cast<_dbBlock*>(fill_impl->getOwner());
  dbProperty::destroyProperties(fill_impl);
  block->fill_tbl_->destroy(fill_impl);
}

dbSet<dbFill>::iterator dbFill::destroy(dbSet<dbFill>::iterator& itr)
{
  dbFill* r = *itr;
  dbSet<dbFill>::iterator next = ++itr;
  destroy(r);
  return next;
}

dbFill* dbFill::getFill(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->fill_tbl_->getPtr(oid));
}

void _dbFill::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

}  // namespace odb
