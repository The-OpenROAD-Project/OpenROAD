// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbSWire.h"

#include <cassert>
#include <cstdint>
#include <cstring>

#include "dbBlock.h"
#include "dbCore.h"
#include "dbNet.h"
#include "dbSBox.h"
#include "dbSBoxItr.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"

namespace odb {

template class dbTable<_dbSWire>;

bool _dbSWire::operator==(const _dbSWire& rhs) const
{
  if (flags_.wire_type != rhs.flags_.wire_type) {
    return false;
  }

  if (net_ != rhs.net_) {
    return false;
  }

  if (shield_ != rhs.shield_) {
    return false;
  }

  if (wires_ != rhs.wires_) {
    return false;
  }

  if (next_swire_ != rhs.next_swire_) {
    return false;
  }

  return true;
}

bool _dbSWire::operator<(const _dbSWire& rhs) const
{
  if (flags_.wire_type < rhs.flags_.wire_type) {
    return true;
  }

  if (flags_.wire_type > rhs.flags_.wire_type) {
    return false;
  }

  if ((shield_ != 0) && (rhs.shield_ != 0)) {
    _dbBlock* lhs_blk = static_cast<_dbBlock*>(getOwner());
    _dbBlock* rhs_blk = static_cast<_dbBlock*>(rhs.getOwner());
    _dbNet* lhs_net = lhs_blk->net_tbl_->getPtr(net_);
    _dbNet* rhs_net = rhs_blk->net_tbl_->getPtr(rhs.net_);
    int r = strcmp(lhs_net->name_, rhs_net->name_);

    if (r < 0) {
      return true;
    }

    if (r > 0) {
      return false;
    }
  } else if (shield_ != 0) {
    return false;
  } else if (rhs.shield_ != 0) {
    return true;
  }

  return false;
}

void _dbSWire::addSBox(_dbSBox* box)
{
  box->owner_ = getOID();
  box->next_box_ = static_cast<uint32_t>(wires_);
  wires_ = box->getOID();
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  for (auto callback : block->callbacks_) {
    callback->inDbSWireAddSBox(pub(box));
  }
}

void _dbSWire::removeSBox(_dbSBox* box)
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  uint32_t boxid = box->getOID();
  if (boxid == wires_) {
    // at head of list, need to move head
    wires_ = static_cast<uint32_t>(box->next_box_);
  } else {
    // in the middle of the list, need to iterate and relink
    dbId<_dbSBox> id = wires_;
    if (id == 0) {
      return;
    }
    while (id != 0) {
      _dbSBox* nbox = block->sbox_tbl_->getPtr(id);
      uint32_t nid = nbox->next_box_;

      if (nid == boxid) {
        nbox->next_box_ = box->next_box_;
        break;
      }

      id = nid;
    }
  }

  for (auto callback : block->callbacks_) {
    callback->inDbSWireRemoveSBox(pub(box));
  }
}

dbBlock* dbSWire::getBlock() const
{
  return static_cast<dbBlock*>(getImpl()->getOwner());
}

dbNet* dbSWire::getNet() const
{
  const _dbSWire* wire = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(wire->getOwner());
  return pub(block->net_tbl_->getPtr(wire->net_));
}

void dbSWire::setWireType(dbWireType type)
{
  _dbSWire* wire = impl(this);
  wire->flags_.wire_type = type.getValue();
}

dbWireType dbSWire::getWireType() const
{
  const _dbSWire* wire = impl(this);
  return wire->flags_.wire_type;
}

dbNet* dbSWire::getShield() const
{
  const _dbSWire* wire = impl(this);

  if (wire->shield_ == 0) {
    return nullptr;
  }

  _dbBlock* block = static_cast<_dbBlock*>(wire->getOwner());
  return pub(block->net_tbl_->getPtr(wire->shield_));
}

dbSet<dbSBox> dbSWire::getWires() const
{
  const _dbSWire* wire = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(wire->getOwner());
  return dbSet<dbSBox>(wire, block->sbox_itr_);
}

dbSWire* dbSWire::create(dbNet* net, dbWireType type, dbNet* shield)
{
  _dbNet* net_impl = impl(net);
  _dbNet* shield_impl = impl(shield);
  _dbBlock* block = static_cast<_dbBlock*>(net_impl->getOwner());

  _dbSWire* wire = block->swire_tbl_->create();
  wire->flags_.wire_type = type.getValue();
  wire->net_ = net_impl->getOID();
  wire->next_swire_ = net_impl->swires_;
  net_impl->swires_ = wire->getOID();

  if (shield_impl) {
    wire->shield_ = shield_impl->getOID();
  }
  for (auto callback : block->callbacks_) {
    callback->inDbSWireCreate(pub(wire));
  }
  return pub(wire);
}

static void destroySBoxes(_dbSWire* wire)
{
  _dbBlock* block = static_cast<_dbBlock*>(wire->getOwner());
  dbId<_dbSBox> id = wire->wires_;
  if (id == 0) {
    return;
  }
  for (auto callback : block->callbacks_) {
    callback->inDbSWirePreDestroySBoxes(pub(wire));
  }
  while (id != 0) {
    _dbSBox* box = block->sbox_tbl_->getPtr(id);
    uint32_t nid = box->next_box_;
    dbProperty::destroyProperties(box);
    block->sbox_tbl_->destroy(box);
    id = nid;
  }
  block->invalidate_bbox();
  for (auto callback : block->callbacks_) {
    callback->inDbSWirePostDestroySBoxes(pub(wire));
  }
}

void dbSWire::destroy(dbSWire* swire)
{
  _dbSWire* wire = impl(swire);
  _dbBlock* block = static_cast<_dbBlock*>(wire->getOwner());
  _dbNet* net = block->net_tbl_->getPtr(wire->net_);
  _dbSWire* prev = nullptr;
  dbId<_dbSWire> id;
  // destroy the sboxes
  destroySBoxes(wire);
  for (auto callback : block->callbacks_) {
    callback->inDbSWireDestroy(swire);
  }
  // unlink the swire
  for (id = net->swires_; id != 0; id = prev->next_swire_) {
    _dbSWire* w = block->swire_tbl_->getPtr(id);
    if (w == wire) {
      if (prev == nullptr) {
        net->swires_ = w->next_swire_;
      } else {
        prev->next_swire_ = w->next_swire_;
      }
      break;
    }
    prev = w;
  }
  assert(id != 0);
  // destroy the wire
  dbProperty::destroyProperties(wire);
  block->swire_tbl_->destroy(wire);
}

dbSet<dbSWire>::iterator dbSWire::destroy(dbSet<dbSWire>::iterator& itr)
{
  dbSWire* w = *itr;
  dbSet<dbSWire>::iterator next = ++itr;
  destroy(w);
  return next;
}

dbSWire* dbSWire::getSWire(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->swire_tbl_->getPtr(oid));
}

void _dbSWire::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

}  // namespace odb
