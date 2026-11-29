// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbRegion.h"

#include <string.h>  // NOLINT(modernize-deprecated-headers): for strdup()

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dbBlock.h"
#include "dbBox.h"
#include "dbBoxItr.h"  // IWYU pragma: keep
#include "dbCommon.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbGroup.h"
#include "dbInst.h"
#include "dbRegionGroupItr.h"
#include "dbRegionInstItr.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace odb {

template class dbTable<_dbRegion>;

_dbRegion::_dbRegion(_dbDatabase*)
{
  flags_.type = dbRegionType::INCLUSIVE;
  flags_.invalid = false;
  flags_.spare_bits = false;
  name_ = nullptr;
}

_dbRegion::_dbRegion(_dbDatabase*, const _dbRegion& region)
    : flags_(region.flags_),
      name_(nullptr),
      insts_(region.insts_),
      boxes_(region.boxes_),
      groups_(region.groups_)
{
  if (region.name_) {
    name_ = strdup(region.name_);
  }
}

_dbRegion::~_dbRegion()
{
  if (name_) {
    free(reinterpret_cast<void*>(name_));
  }
}

bool _dbRegion::operator==(const _dbRegion& rhs) const
{
  if (flags_.type != rhs.flags_.type) {
    return false;
  }

  if (flags_.invalid != rhs.flags_.invalid) {
    return false;
  }

  if (name_ && rhs.name_) {
    if (strcmp(name_, rhs.name_) != 0) {
      return false;
    }
  } else if (name_ || rhs.name_) {
    return false;
  }

  if (insts_ != rhs.insts_) {
    return false;
  }

  if (groups_ != rhs.groups_) {
    return false;
  }

  return true;
}

bool _dbRegion::operator<(const _dbRegion& rhs) const
{
  if (flags_.type < rhs.flags_.type) {
    return false;
  }

  if (flags_.type > rhs.flags_.type) {
    return true;
  }

  if (flags_.invalid < rhs.flags_.invalid) {
    return false;
  }

  if (flags_.invalid > rhs.flags_.invalid) {
    return true;
  }

  if (insts_ < rhs.insts_) {
    return true;
  }

  if (groups_ < rhs.groups_) {
    return true;
  }
  return boxes_ < rhs.boxes_;
}

dbOStream& operator<<(dbOStream& stream, const _dbRegion& r)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&r.flags_);
  stream << *bit_field;
  stream << r.name_;
  stream << r.insts_;
  stream << r.boxes_;
  stream << r.groups_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbRegion& r)
{
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&r.flags_);
  stream >> *bit_field;
  stream >> r.name_;
  stream >> r.insts_;
  stream >> r.boxes_;
  stream >> r.groups_;

  return stream;
}

std::string dbRegion::getName() const
{
  const _dbRegion* region = impl(this);
  return region->name_;
}

dbRegionType dbRegion::getRegionType() const
{
  const _dbRegion* region = impl(this);
  dbRegionType t(region->flags_.type);
  return t;
}

void dbRegion::setInvalid(bool v)
{
  _dbRegion* region = impl(this);
  region->flags_.invalid = v;
}

bool dbRegion::isInvalid() const
{
  const _dbRegion* region = impl(this);
  return region->flags_.invalid == 1;
}

void dbRegion::setRegionType(dbRegionType type)
{
  _dbRegion* region = impl(this);
  region->flags_.type = type;
}

dbSet<dbInst> dbRegion::getRegionInsts() const
{
  const _dbRegion* region = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(region->getOwner());
  return dbSet<dbInst>(region, block->region_inst_itr_);
}

dbSet<dbBox> dbRegion::getBoundaries() const
{
  const _dbRegion* region = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(region->getOwner());
  return dbSet<dbBox>(region, block->box_itr_);
}

int64_t dbRegion::getOverlapArea(const Rect& r) const
{
  auto boundaries = getBoundaries();
  std::vector<Rect> intersections;
  int64_t area = 0;
  if (!boundaries.empty()) {
    for (auto bound : boundaries) {
      Rect intersection;
      bound->getBox().intersection(r, intersection);
      intersections.push_back(intersection);
      area += intersection.area();
    }
  }
  // Remove overlapping area between boundaries
  for (auto i = 0; i < intersections.size(); i++) {
    for (auto j = i + 1; j < intersections.size(); j++) {
      Rect intersection;
      intersections[i].intersection(r, intersections[j]);
      area -= intersection.area();
    }
  }
  return area;
}

void dbRegion::addInst(dbInst* inst)
{
  _dbRegion* region = impl(this);
  _dbInst* inst_impl = impl(inst);
  _dbBlock* block = static_cast<_dbBlock*>(region->getOwner());

  if (inst_impl->region_ != 0) {
    dbRegion* r = dbRegion::getRegion(pub(block), inst_impl->region_);
    r->removeInst(inst);
  }

  inst_impl->region_ = region->getOID();

  if (region->insts_ != 0) {
    _dbInst* tail = block->inst_tbl_->getPtr(region->insts_);
    inst_impl->region_next_ = region->insts_;
    inst_impl->region_prev_ = 0;
    tail->region_prev_ = inst_impl->getOID();
  } else {
    inst_impl->region_next_ = 0;
    inst_impl->region_prev_ = 0;
  }

  region->insts_ = inst_impl->getOID();
}

void dbRegion::removeInst(dbInst* inst)
{
  _dbRegion* region = impl(this);
  _dbInst* inst_impl = impl(inst);
  _dbBlock* block = static_cast<_dbBlock*>(region->getOwner());

  uint32_t id = inst_impl->getOID();

  if (region->insts_ == id) {
    region->insts_ = inst_impl->region_next_;

    if (region->insts_ != 0) {
      _dbInst* t = block->inst_tbl_->getPtr(region->insts_);
      t->region_prev_ = 0;
    }
  } else {
    if (inst_impl->region_next_ != 0) {
      _dbInst* next = block->inst_tbl_->getPtr(inst_impl->region_next_);
      next->region_prev_ = inst_impl->region_prev_;
    }

    if (inst_impl->region_prev_ != 0) {
      _dbInst* prev = block->inst_tbl_->getPtr(inst_impl->region_prev_);
      prev->region_next_ = inst_impl->region_next_;
    }
  }

  inst_impl->region_ = 0;
}

void dbRegion::removeGroup(dbGroup* group)
{
  _dbRegion* region = impl(this);
  _dbGroup* _group = impl(group);
  if (_group->region_ != region->getOID()) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(region->getOwner());

  uint32_t id = _group->getOID();

  if (region->groups_ == id) {
    region->groups_ = _group->region_next_;

    if (region->groups_ != 0) {
      _dbGroup* t = block->group_tbl_->getPtr(region->groups_);
      t->region_prev_ = 0;
    }
  } else {
    if (_group->region_next_ != 0) {
      _dbGroup* next = block->group_tbl_->getPtr(_group->region_next_);
      next->region_prev_ = _group->region_prev_;
    }

    if (_group->region_prev_ != 0) {
      _dbGroup* prev = block->group_tbl_->getPtr(_group->region_prev_);
      prev->region_next_ = _group->region_next_;
    }
  }

  _group->region_ = 0;
}

dbBlock* dbRegion::getBlock() const
{
  return static_cast<dbBlock*>(getImpl()->getOwner());
}

void dbRegion::addGroup(dbGroup* group)
{
  _dbRegion* _region = impl(this);
  _dbGroup* _group = impl(group);
  if (_group->region_) {
    return;
  }
  if (_region->groups_.isValid()) {
    _dbGroup* prev_group = impl(dbGroup::getGroup(
        static_cast<dbBlock*>(_region->getOwner()), _region->groups_));
    prev_group->region_prev_ = _group->getOID();
  }
  _group->region_ = _region->getOID();
  _group->region_next_ = _region->groups_;
  _region->groups_ = _group->getOID();
}

dbSet<dbGroup> dbRegion::getGroups() const
{
  const _dbRegion* _region = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_region->getOwner());

  dbSet<dbGroup> groups(_region, _block->region_group_itr_);
  return groups;
}

dbRegion* dbRegion::create(dbBlock* block, const char* name)
{
  _dbBlock* block_impl = impl(block);

  if (block->findRegion(name)) {
    return nullptr;
  }

  _dbRegion* region = block_impl->region_tbl_->create();
  region->name_ = safe_strdup(name);
  for (auto callback : block_impl->callbacks_) {
    callback->inDbRegionCreate(pub(region));
  }
  return pub(region);
}

void dbRegion::destroy(dbRegion* region)
{
  _dbRegion* region_impl = impl(region);
  _dbBlock* block = static_cast<_dbBlock*>(region_impl->getOwner());

  for (auto callback : block->callbacks_) {
    callback->inDbRegionDestroy(pub(region_impl));
  }

  dbSet<dbInst> insts = region->getRegionInsts();
  dbSet<dbInst>::iterator iitr;

  for (iitr = insts.begin(); iitr != insts.end(); iitr = insts.begin()) {
    dbInst* inst = *iitr;
    region->removeInst(inst);
  }

  dbSet<dbBox> boxes = region->getBoundaries();
  dbSet<dbBox>::iterator bitr;

  for (bitr = boxes.begin(); bitr != boxes.end();) {
    dbBox* box = *bitr;
    dbSet<dbBox>::iterator next = ++bitr;
    dbProperty::destroyProperties(box);
    block->box_tbl_->destroy(impl(box));
    bitr = next;
  }

  dbSet<dbGroup> groups = region->getGroups();
  dbSet<dbGroup>::iterator gitr;

  for (gitr = groups.begin(); gitr != groups.end(); gitr = groups.begin()) {
    dbGroup* group = *gitr;
    region->removeGroup(group);
  }

  dbProperty::destroyProperties(region_impl);
  block->region_tbl_->destroy(region_impl);
}

dbSet<dbRegion>::iterator dbRegion::destroy(dbSet<dbRegion>::iterator& itr)
{
  dbRegion* r = *itr;
  dbSet<dbRegion>::iterator next = ++itr;
  destroy(r);
  return next;
}

dbRegion* dbRegion::getRegion(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->region_tbl_->getPtr(oid));
}

void _dbRegion::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["name"].add(name_);
}

}  // namespace odb
