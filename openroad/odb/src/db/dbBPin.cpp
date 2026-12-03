// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbBPin.h"

#include <cstdint>
#include <vector>

#include "dbAccessPoint.h"
#include "dbBTerm.h"
#include "dbBlock.h"
#include "dbBox.h"
#include "dbBoxItr.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/geom.h"

namespace odb {

template class dbTable<_dbBPin>;

_dbBPin::_dbBPin(_dbDatabase*)
{
  flags_.status = dbPlacementStatus::NONE;
  flags_.has_min_spacing = 0;
  flags_.has_effective_width = 0;
  flags_.spare_bits = 0;
  min_spacing_ = 0;
  effective_width_ = 0;
}

_dbBPin::_dbBPin(_dbDatabase*, const _dbBPin& p)
    : flags_(p.flags_),
      bterm_(p.bterm_),
      boxes_(p.boxes_),
      next_bpin_(p.next_bpin_),
      min_spacing_(p.min_spacing_),
      effective_width_(p.effective_width_),
      aps_(p.aps_)
{
}

bool _dbBPin::operator==(const _dbBPin& rhs) const
{
  if (flags_.status != rhs.flags_.status) {
    return false;
  }

  if (flags_.has_min_spacing != rhs.flags_.has_min_spacing) {
    return false;
  }

  if (flags_.has_effective_width != rhs.flags_.has_effective_width) {
    return false;
  }

  if (bterm_ != rhs.bterm_) {
    return false;
  }

  if (boxes_ != rhs.boxes_) {
    return false;
  }

  if (next_bpin_ != rhs.next_bpin_) {
    return false;
  }

  if (min_spacing_ != rhs.min_spacing_) {
    return false;
  }

  if (effective_width_ != rhs.effective_width_) {
    return false;
  }

  if (aps_ != rhs.aps_) {
    return false;
  }

  return true;
}

dbOStream& operator<<(dbOStream& stream, const _dbBPin& bpin)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&bpin.flags_);
  stream << *bit_field;
  stream << bpin.bterm_;
  stream << bpin.boxes_;
  stream << bpin.next_bpin_;
  stream << bpin.min_spacing_;
  stream << bpin.effective_width_;
  stream << bpin.aps_;

  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbBPin& bpin)
{
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&bpin.flags_);
  stream >> *bit_field;
  stream >> bpin.bterm_;
  stream >> bpin.boxes_;
  stream >> bpin.next_bpin_;
  stream >> bpin.min_spacing_;
  stream >> bpin.effective_width_;
  stream >> bpin.aps_;

  return stream;
}

////////////////////////////////////////////////////////////////////
//
// dbBPin - Methods
//
////////////////////////////////////////////////////////////////////

dbBTerm* dbBPin::getBTerm() const
{
  const _dbBPin* pin = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(pin->getOwner());
  return pub(block->bterm_tbl_->getPtr(pin->bterm_));
}

dbSet<dbBox> dbBPin::getBoxes() const
{
  const _dbBPin* pin = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(pin->getOwner());
  return dbSet<dbBox>(pin, block->box_itr_);
}

Rect dbBPin::getBBox() const
{
  Rect bbox;
  bbox.mergeInit();
  for (const dbBox* box : getBoxes()) {
    const Rect rect = box->getBox();
    bbox.merge(rect);
  }
  return bbox;
}

dbPlacementStatus dbBPin::getPlacementStatus() const
{
  const _dbBPin* bpin = impl(this);
  return dbPlacementStatus(bpin->flags_.status);
}

void dbBPin::setPlacementStatus(dbPlacementStatus status)
{
  _dbBPin* bpin = impl(this);

  if (bpin->flags_.status == status) {
    return;
  }

  _dbBlock* block = static_cast<_dbBlock*>(bpin->getOwner());

  for (auto callback : block->callbacks_) {
    callback->inDbBPinPlacementStatusBefore(this, status);
  }

  bpin->flags_.status = status.getValue();
  block->invalidate_bbox();
}

bool dbBPin::hasEffectiveWidth() const
{
  const _dbBPin* bpin = impl(this);
  return bpin->flags_.has_effective_width == 1U;
}

void dbBPin::setEffectiveWidth(int w)
{
  _dbBPin* bpin = impl(this);
  bpin->flags_.has_effective_width = 1U;
  bpin->effective_width_ = w;
}

int dbBPin::getEffectiveWidth() const
{
  const _dbBPin* bpin = impl(this);
  return bpin->effective_width_;
}

bool dbBPin::hasMinSpacing() const
{
  const _dbBPin* bpin = impl(this);
  return bpin->flags_.has_min_spacing == 1U;
}

void dbBPin::setMinSpacing(int w)
{
  _dbBPin* bpin = impl(this);
  bpin->flags_.has_min_spacing = 1U;
  bpin->min_spacing_ = w;
}

int dbBPin::getMinSpacing() const
{
  const _dbBPin* bpin = impl(this);
  return bpin->min_spacing_;
}

std::vector<dbAccessPoint*> dbBPin::getAccessPoints() const
{
  const _dbBPin* bpin = impl(this);
  _dbBlock* block = impl(getBTerm()->getBlock());
  std::vector<dbAccessPoint*> aps;
  for (const auto& ap : bpin->aps_) {
    aps.push_back(pub(block->ap_tbl_->getPtr(ap)));
  }
  return aps;
}

dbBPin* dbBPin::create(dbBTerm* bterm)
{
  _dbBTerm* bterm_impl = impl(bterm);
  _dbBlock* block = static_cast<_dbBlock*>(bterm_impl->getOwner());
  _dbBPin* bpin = block->bpin_tbl_->create();
  bpin->bterm_ = bterm_impl->getOID();
  bpin->next_bpin_ = bterm_impl->bpins_;
  bterm_impl->bpins_ = bpin->getOID();
  for (auto callback : block->callbacks_) {
    callback->inDbBPinCreate(pub(bpin));
  }
  return pub(bpin);
}

void dbBPin::destroy(dbBPin* bpin)
{
  _dbBPin* bpin_impl = impl(bpin);
  _dbBlock* block = static_cast<_dbBlock*>(bpin_impl->getOwner());
  _dbBTerm* bterm = impl(bpin->getBTerm());
  for (auto callback : block->callbacks_) {
    callback->inDbBPinDestroy(bpin);
  }
  // unlink bpin from bterm
  uint32_t id = bpin_impl->getOID();
  _dbBPin* prev = nullptr;
  uint32_t cur = bterm->bpins_;
  while (cur) {
    _dbBPin* c = block->bpin_tbl_->getPtr(cur);
    if (cur == id) {
      if (prev == nullptr) {
        bterm->bpins_ = bpin_impl->next_bpin_;
      } else {
        prev->next_bpin_ = bpin_impl->next_bpin_;
      }
      break;
    }
    prev = c;
    cur = c->next_bpin_;
  }

  dbId<_dbBox> nextBox = bpin_impl->boxes_;
  while (nextBox) {
    _dbBox* b = block->box_tbl_->getPtr(nextBox);
    nextBox = b->next_box_;
    dbProperty::destroyProperties(b);
    block->remove_rect(b->shape_.rect);
    block->box_tbl_->destroy(b);
  }

  for (auto ap : bpin->getAccessPoints()) {
    odb::dbAccessPoint::destroy(ap);
  }

  dbProperty::destroyProperties(bpin_impl);
  block->bpin_tbl_->destroy(bpin_impl);
}

dbSet<dbBPin>::iterator dbBPin::destroy(dbSet<dbBPin>::iterator& itr)
{
  dbBPin* bt = *itr;
  dbSet<dbBPin>::iterator next = ++itr;
  destroy(bt);
  return next;
}

dbBPin* dbBPin::getBPin(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->bpin_tbl_->getPtr(oid));
}

void _dbBPin::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["ap"].add(aps_);
}

void _dbBPin::removeBox(_dbBox* box)
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());

  for (auto callback : block->callbacks_) {
    callback->inDbBPinRemoveBox(pub(box));
  }

  dbId<_dbBox> boxid = box->getOID();
  if (boxid == boxes_) {
    // at head of list, need to move head
    boxes_ = box->next_box_;
  } else {
    // in the middle of the list, need to iterate and relink
    dbId<_dbBox> id = boxes_;
    if (id == 0) {
      return;
    }
    while (id != 0) {
      _dbBox* nbox = block->box_tbl_->getPtr(id);
      dbId<_dbBox> nid = nbox->next_box_;

      if (nid == boxid) {
        nbox->next_box_ = box->next_box_;
        break;
      }

      id = nid;
    }
  }
}

}  // namespace odb
