// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbBlockage.h"

#include <cstdint>
#include <cstring>

#include "dbBlock.h"
#include "dbBox.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbInst.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "utl/Logger.h"

namespace odb {

template class dbTable<_dbBlockage>;

_dbBox* _dbBlockage::getBBox() const
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  return block->box_tbl_->getPtr(bbox_);
}

_dbInst* _dbBlockage::getInst() const
{
  if (inst_ == 0) {
    return nullptr;
  }

  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  return block->inst_tbl_->getPtr(inst_);
}

bool _dbBlockage::operator==(const _dbBlockage& rhs) const
{
  if (flags_.pushed_down != rhs.flags_.pushed_down) {
    return false;
  }

  if (flags_.soft != rhs.flags_.soft) {
    return false;
  }

  if (inst_ != rhs.inst_) {
    return false;
  }

  if (bbox_ != rhs.bbox_) {
    return false;
  }

  if (max_density_ != rhs.max_density_) {
    return false;
  }

  return true;
}

bool _dbBlockage::operator<(const _dbBlockage& rhs) const
{
  _dbBox* b0 = getBBox();
  _dbBox* b1 = rhs.getBBox();

  if (*b0 < *b1) {
    return true;
  }

  if (b0->equal(*b1)) {
    if (inst_ && rhs.inst_) {
      _dbBlock* lhs_blk = static_cast<_dbBlock*>(getOwner());
      _dbBlock* rhs_blk = static_cast<_dbBlock*>(rhs.getOwner());
      _dbInst* lhs_inst = lhs_blk->inst_tbl_->getPtr(inst_);
      _dbInst* rhs_inst = rhs_blk->inst_tbl_->getPtr(rhs.inst_);
      int r = strcmp(lhs_inst->name_, rhs_inst->name_);

      if (r < 0) {
        return true;
      }

      if (r > 0) {
        return false;
      }
    } else if (inst_) {
      return false;
    } else if (rhs.inst_) {
      return true;
    }

    if (flags_.pushed_down < rhs.flags_.pushed_down) {
      return true;
    }

    if (flags_.pushed_down > rhs.flags_.pushed_down) {
      return false;
    }

    if (flags_.soft < rhs.flags_.soft) {
      return true;
    }

    if (flags_.soft > rhs.flags_.soft) {
      return false;
    }

    if (max_density_ < rhs.max_density_) {
      return true;
    }

    if (max_density_ > rhs.max_density_) {
      return false;
    }
  }

  return false;
}

////////////////////////////////////////////////////////////////////
//
// dbBlockage - Methods
//
////////////////////////////////////////////////////////////////////

dbBox* dbBlockage::getBBox() const
{
  const _dbBlockage* bkg = impl(this);
  return pub(bkg->getBBox());
}

dbInst* dbBlockage::getInstance() const
{
  const _dbBlockage* bkg = impl(this);
  return pub(bkg->getInst());
}

void dbBlockage::setPushedDown()
{
  _dbBlockage* bkg = impl(this);
  bkg->flags_.pushed_down = 1;
}

bool dbBlockage::isPushedDown() const
{
  const _dbBlockage* bkg = impl(this);
  return bkg->flags_.pushed_down == 1;
}

void dbBlockage::setSoft()
{
  _dbBlockage* bkg = impl(this);
  bkg->flags_.soft = 1;
}

bool dbBlockage::isSoft() const
{
  const _dbBlockage* bkg = impl(this);
  return bkg->flags_.soft == 1;
}

void dbBlockage::setMaxDensity(float max_density)
{
  _dbBlockage* bkg = impl(this);
  bkg->max_density_ = max_density;
}

float dbBlockage::getMaxDensity() const
{
  const _dbBlockage* bkg = impl(this);
  return bkg->max_density_;
}

dbBlock* dbBlockage::getBlock() const
{
  return static_cast<dbBlock*>(getImpl()->getOwner());
}

bool dbBlockage::isSystemReserved() const
{
  const _dbBlockage* bkg = impl(this);
  return bkg->flags_.is_system_reserved;
}

void dbBlockage::setIsSystemReserved(bool is_system_reserved)
{
  _dbBlockage* bkg = impl(this);
  bkg->flags_.is_system_reserved = is_system_reserved;
}

dbBlockage* dbBlockage::create(dbBlock* block,
                               int x1,
                               int y1,
                               int x2,
                               int y2,
                               dbInst* inst)
{
  _dbBlock* block_impl = impl(block);
  _dbInst* inst_impl = impl(inst);

  _dbBlockage* bkg = block_impl->blockage_tbl_->create();

  if (inst_impl) {
    bkg->inst_ = inst_impl->getOID();
  }

  _dbBox* box = block_impl->box_tbl_->create();
  box->shape_.rect.init(x1, y1, x2, y2);
  box->flags_.owner_type = dbBoxOwner::BLOCKAGE;
  box->owner_ = bkg->getOID();
  bkg->bbox_ = box->getOID();

  // Update bounding box of block
  _dbBox* bbox = block_impl->box_tbl_->getPtr(block_impl->bbox_);
  bbox->shape_.rect.merge(box->shape_.rect);
  for (auto callback : block_impl->callbacks_) {
    callback->inDbBlockageCreate(pub(bkg));
  }
  return pub(bkg);
}

dbBlockage* dbBlockage::create(dbBlock* block, const Rect& rect, dbInst* inst)
{
  return create(
      block, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax(), inst);
}

void dbBlockage::destroy(dbBlockage* blockage)
{
  _dbBlockage* bkg = impl(blockage);
  _dbBlock* block = impl(blockage->getBlock());

  if (blockage->isSystemReserved()) {
    utl::Logger* logger = block->getLogger();
    logger->error(
        utl::ODB,
        1112,
        "You cannot delete a system created blockage (isSystemReserved).");
  }

  for (auto callback : block->callbacks_) {
    callback->inDbBlockageDestroy(blockage);
  }

  _dbBox* box = block->box_tbl_->getPtr(bkg->bbox_);
  dbProperty::destroyProperties(box);
  block->box_tbl_->destroy(box);

  dbProperty::destroyProperties(bkg);
  block->blockage_tbl_->destroy(bkg);
}

dbBlockage* dbBlockage::getBlockage(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->blockage_tbl_->getPtr(oid));
}

void _dbBlockage::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

dbSet<dbBlockage>::iterator dbBlockage::destroy(
    dbSet<dbBlockage>::iterator& itr)
{
  dbBlockage* bt = *itr;
  dbSet<dbBlockage>::iterator next = ++itr;
  destroy(bt);
  return next;
}

}  // namespace odb
