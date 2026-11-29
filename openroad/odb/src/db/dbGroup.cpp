// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbGroup.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "dbBlock.h"
#include "dbBox.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbGroupInstItr.h"     // IWYU pragma: keep
#include "dbGroupItr.h"         // IWYU pragma: keep
#include "dbGroupModInstItr.h"  // IWYU pragma: keep
#include "dbHashTable.hpp"      // IWYU pragma: keep
#include "dbInst.h"
#include "dbModInst.h"
#include "dbNet.h"
#include "dbTable.h"
#include "odb/db.h"
// User Code Begin Includes
#include <algorithm>

#include "dbCommon.h"
#include "dbGroupGroundNetItr.h"
#include "dbGroupPowerNetItr.h"
#include "dbRegion.h"
#include "dbVector.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
// User Code End Includes
namespace odb {
template class dbTable<_dbGroup>;

bool _dbGroup::operator==(const _dbGroup& rhs) const
{
  // NOLINTBEGIN(readability-simplify-boolean-expr)
  if (flags_.type != rhs.flags_.type) {
    return false;
  }
  if (name_ != rhs.name_) {
    return false;
  }
  if (next_entry_ != rhs.next_entry_) {
    return false;
  }
  if (group_next_ != rhs.group_next_) {
    return false;
  }
  if (parent_group_ != rhs.parent_group_) {
    return false;
  }
  if (insts_ != rhs.insts_) {
    return false;
  }
  if (modinsts_ != rhs.modinsts_) {
    return false;
  }
  if (groups_ != rhs.groups_) {
    return false;
  }
  if (region_next_ != rhs.region_next_) {
    return false;
  }
  if (region_prev_ != rhs.region_prev_) {
    return false;
  }
  if (region_ != rhs.region_) {
    return false;
  }

  // User Code Begin ==
  if (power_nets_ != rhs.power_nets_) {
    return false;
  }

  if (ground_nets_ != rhs.ground_nets_) {
    return false;
  }
  // User Code End ==
  return true;
  // NOLINTEND(readability-simplify-boolean-expr)
}

bool _dbGroup::operator<(const _dbGroup& rhs) const
{
  // User Code Begin <
  if (strcmp(name_, rhs.name_) >= 0) {
    return false;
  }
  if (flags_.type >= rhs.flags_.type) {
    return false;
  }
  // User Code End <
  return true;
}

_dbGroup::_dbGroup(_dbDatabase* db)
{
  flags_ = {};
  name_ = nullptr;
}

dbIStream& operator>>(dbIStream& stream, _dbGroup& obj)
{
  uint32_t flags_bit_field;
  stream >> flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&obj.flags_, &flags_bit_field, sizeof(flags_bit_field));
  stream >> obj.name_;
  stream >> obj.next_entry_;
  stream >> obj.group_next_;
  stream >> obj.parent_group_;
  stream >> obj.insts_;
  stream >> obj.modinsts_;
  stream >> obj.groups_;
  stream >> obj.power_nets_;
  stream >> obj.ground_nets_;
  stream >> obj.region_next_;
  stream >> obj.region_prev_;
  stream >> obj.region_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbGroup& obj)
{
  uint32_t flags_bit_field;
  static_assert(sizeof(obj.flags_) == sizeof(flags_bit_field));
  std::memcpy(&flags_bit_field, &obj.flags_, sizeof(obj.flags_));
  stream << flags_bit_field;
  stream << obj.name_;
  stream << obj.next_entry_;
  stream << obj.group_next_;
  stream << obj.parent_group_;
  stream << obj.insts_;
  stream << obj.modinsts_;
  stream << obj.groups_;
  stream << obj.power_nets_;
  stream << obj.ground_nets_;
  stream << obj.region_next_;
  stream << obj.region_prev_;
  stream << obj.region_;
  return stream;
}

void _dbGroup::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["power_nets"].add(power_nets_);
  info.children["ground_nets"].add(ground_nets_);

  // User Code Begin collectMemInfo
  info.children["name"].add(name_);
  // User Code End collectMemInfo
}

_dbGroup::~_dbGroup()
{
  if (name_) {
    free(name_);
  }
}

////////////////////////////////////////////////////////////////////
//
// dbGroup - Methods
//
////////////////////////////////////////////////////////////////////

const char* dbGroup::getName() const
{
  const _dbGroup* obj = reinterpret_cast<const _dbGroup*>(this);
  return obj->name_;
}

dbGroup* dbGroup::getParentGroup() const
{
  const _dbGroup* obj = reinterpret_cast<const _dbGroup*>(this);
  if (obj->parent_group_ == 0) {
    return nullptr;
  }
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  return reinterpret_cast<dbGroup*>(
      par->group_tbl_->getPtr(obj->parent_group_));
}

dbRegion* dbGroup::getRegion() const
{
  const _dbGroup* obj = reinterpret_cast<const _dbGroup*>(this);
  if (obj->region_ == 0) {
    return nullptr;
  }
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  return reinterpret_cast<dbRegion*>(par->region_tbl_->getPtr(obj->region_));
}

// User Code Begin dbGroupPublicMethods
namespace {
// The block a group hangs off, for the callback loops below.
_dbBlock* groupBlock(dbGroup* group)
{
  return static_cast<_dbBlock*>(reinterpret_cast<_dbGroup*>(group)->getOwner());
}
}  // namespace

void dbGroup::setType(dbGroupType type)
{
  _dbGroup* obj = impl(this);

  obj->flags_.type = static_cast<uint32_t>(type);
}

dbGroupType dbGroup::getType() const
{
  const _dbGroup* obj = impl(this);

  return static_cast<dbGroupType::Value>(obj->flags_.type);
}

void dbGroup::addModInst(dbModInst* modinst)
{
  _dbGroup* _group = impl(this);
  _dbModInst* _modinst = impl(modinst);
  if (_modinst->group_ != 0) {
    modinst->getGroup()->removeModInst(modinst);
  }
  _modinst->group_ = _group->getOID();
  _modinst->group_next_ = _group->modinsts_;
  _group->modinsts_ = _modinst->getOID();
  for (auto callback : groupBlock(this)->callbacks_) {
    callback->inDbGroupAddModInst(this, modinst);
  }
}

void dbGroup::removeModInst(dbModInst* modinst)
{
  _dbGroup* _group = impl(this);
  _dbModInst* _modinst = impl(modinst);
  if (_modinst->group_ != _group->getOID()) {
    return;
  }
  _dbBlock* _block = static_cast<_dbBlock*>(_group->getOwner());
  uint32_t id = _modinst->getOID();
  _dbModInst* prev = nullptr;
  uint32_t cur = _group->modinsts_;
  while (cur) {
    _dbModInst* c = _block->modinst_tbl_->getPtr(cur);
    if (cur == id) {
      if (prev == nullptr) {
        _group->modinsts_ = _modinst->group_next_;
      } else {
        prev->group_next_ = _modinst->group_next_;
      }
      break;
    }
    prev = c;
    cur = c->group_next_;
  }
  _modinst->group_ = 0;
  _modinst->group_next_ = 0;
  for (auto callback : groupBlock(this)->callbacks_) {
    callback->inDbGroupRemoveModInst(this, modinst);
  }
}

dbSet<dbModInst> dbGroup::getModInsts() const
{
  const _dbGroup* _group = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(_group->getOwner());
  return dbSet<dbModInst>(_group, block->group_modinst_itr_);
}

void dbGroup::addInst(dbInst* inst)
{
  _dbGroup* _group = impl(this);
  _dbInst* _inst = impl(inst);
  if (_inst->group_ != 0) {
    inst->getGroup()->removeInst(inst);
  }
  _inst->group_ = _group->getOID();
  _inst->group_next_ = _group->insts_;
  _group->insts_ = _inst->getOID();
  for (auto callback : groupBlock(this)->callbacks_) {
    callback->inDbGroupAddInst(this, inst);
  }
}

void dbGroup::removeInst(dbInst* inst)
{
  _dbGroup* _group = impl(this);
  _dbInst* _inst = impl(inst);
  if (_inst->group_ != _group->getOID()) {
    return;
  }
  _dbBlock* _block = static_cast<_dbBlock*>(_group->getOwner());
  uint32_t id = _inst->getOID();
  _dbInst* prev = nullptr;
  uint32_t cur = _group->insts_;
  while (cur) {
    _dbInst* c = _block->inst_tbl_->getPtr(cur);
    if (cur == id) {
      if (prev == nullptr) {
        _group->insts_ = _inst->group_next_;
      } else {
        prev->group_next_ = _inst->group_next_;
      }
      break;
    }
    prev = c;
    cur = c->group_next_;
  }
  _inst->group_ = 0;
  _inst->group_next_ = 0;
  for (auto callback : groupBlock(this)->callbacks_) {
    callback->inDbGroupRemoveInst(this, inst);
  }
}

dbSet<dbInst> dbGroup::getInsts() const
{
  const _dbGroup* _group = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(_group->getOwner());
  return dbSet<dbInst>(_group, block->group_inst_itr_);
}

void dbGroup::addGroup(dbGroup* group)
{
  _dbGroup* _group = impl(this);
  _dbGroup* _child = impl(group);
  if (_child->parent_group_ != 0) {
    group->getParentGroup()->removeGroup(group);
  }
  _child->parent_group_ = _group->getOID();
  _child->group_next_ = _group->groups_;
  _group->groups_ = _child->getOID();
  for (auto callback : groupBlock(this)->callbacks_) {
    callback->inDbGroupAddGroup(this, group);
  }
}

void dbGroup::removeGroup(dbGroup* group)
{
  _dbGroup* _group = impl(this);
  _dbGroup* _child = impl(group);
  if (_child->parent_group_ != _group->getOID()) {
    return;
  }
  _dbBlock* _block = static_cast<_dbBlock*>(_group->getOwner());
  uint32_t id = _child->getOID();
  _dbGroup* prev = nullptr;
  uint32_t cur = _group->groups_;
  while (cur) {
    _dbGroup* c = _block->group_tbl_->getPtr(cur);
    if (cur == id) {
      if (prev == nullptr) {
        _group->groups_ = _child->group_next_;
      } else {
        prev->group_next_ = _child->group_next_;
      }
      break;
    }
    prev = c;
    cur = c->group_next_;
  }
  _child->parent_group_ = 0;
  _child->group_next_ = 0;
  for (auto callback : groupBlock(this)->callbacks_) {
    callback->inDbGroupRemoveGroup(this, group);
  }
}

dbSet<dbGroup> dbGroup::getGroups() const
{
  const _dbGroup* _group = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(_group->getOwner());
  return dbSet<dbGroup>(_group, block->group_itr_);
}

void dbGroup::addPowerNet(dbNet* net)
{
  _dbGroup* _group = impl(this);
  _dbNet* _net = impl(net);
  const dbId<_dbNet> net_oid(_net->getOID());
  for (const dbId<_dbNet>& _child : _group->power_nets_) {
    if (_child == net_oid) {
      return;
    }
  }
  bool found = false;
  if (auto it = std::ranges::find(_group->ground_nets_, net_oid);
      it != _group->ground_nets_.end()) {
    _group->ground_nets_.erase(it);
    found = true;
  }
  _group->power_nets_.push_back(net_oid);
  if (!found) {
    _net->groups_.push_back(_group->getOID());
  }
}

void dbGroup::addGroundNet(dbNet* net)
{
  _dbGroup* _group = impl(this);
  _dbNet* _net = impl(net);
  const dbId<_dbNet> net_oid(_net->getOID());
  for (const dbId<_dbNet>& _child : _group->ground_nets_) {
    if (_child == net_oid) {
      return;
    }
  }
  bool found = false;
  if (auto it = std::ranges::find(_group->power_nets_, net_oid);
      it != _group->power_nets_.end()) {
    _group->power_nets_.erase(it);
    found = true;
  }
  _group->ground_nets_.push_back(net_oid);
  if (!found) {
    _net->groups_.push_back(_group->getOID());
  }
}

void dbGroup::removeNet(dbNet* net)
{
  _dbGroup* _group = impl(this);
  _dbNet* _net = impl(net);
  const dbId<_dbNet> net_oid(_net->getOID());
  bool found = false;
  if (auto it = std::ranges::find(_group->power_nets_, net_oid);
      it != _group->power_nets_.end()) {
    _group->power_nets_.erase(it);
    found = true;
  } else if (auto it = std::ranges::find(_group->ground_nets_, net_oid);
             it != _group->ground_nets_.end()) {
    _group->ground_nets_.erase(it);
    found = true;
  }
  if (found) {
    if (auto it
        = std::ranges::find(_net->groups_, dbId<_dbGroup>(_group->getOID()));
        it != _net->groups_.end()) {
      _net->groups_.erase(it);
    }
  }
}

dbSet<dbNet> dbGroup::getPowerNets() const
{
  const _dbGroup* _group = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_group->getOwner());
  return dbSet<dbNet>(_group, _block->group_power_net_itr_);
}

dbSet<dbNet> dbGroup::getGroundNets() const
{
  const _dbGroup* _group = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_group->getOwner());
  return dbSet<dbNet>(_group, _block->group_ground_net_itr_);
}

dbGroup* dbGroup::create(dbBlock* block, const char* name)
{
  _dbBlock* _block = impl(block);
  if (_block->group_hash_.hasMember(name)) {
    return nullptr;
  }
  _dbGroup* _group = _block->group_tbl_->create();
  _group->name_ = safe_strdup(name);
  _group->flags_.type = dbGroupType::PHYSICAL_CLUSTER;
  _block->group_hash_.insert(_group);
  for (auto callback : _block->callbacks_) {
    callback->inDbGroupCreate(reinterpret_cast<dbGroup*>(_group));
  }
  return pub(_group);
}

dbGroup* dbGroup::create(dbGroup* parent, const char* name)
{
  _dbGroup* _parent = impl(parent);
  _dbBlock* _block = static_cast<_dbBlock*>(_parent->getOwner());
  if (_block->group_hash_.hasMember(name)) {
    return nullptr;
  }
  _dbGroup* _group = _block->group_tbl_->create();
  _group->name_ = safe_strdup(name);
  _group->flags_.type = dbGroupType::PHYSICAL_CLUSTER;
  _block->group_hash_.insert(_group);
  for (auto callback : _block->callbacks_) {
    callback->inDbGroupCreate(reinterpret_cast<dbGroup*>(_group));
  }
  parent->addGroup(pub(_group));
  return pub(_group);
}

dbGroup* dbGroup::create(dbRegion* parent, const char* name)
{
  _dbRegion* _region = impl(parent);
  _dbBlock* _block = static_cast<_dbBlock*>(_region->getOwner());
  if (_block->group_hash_.hasMember(name)) {
    return nullptr;
  }
  _dbGroup* _group = _block->group_tbl_->create();
  _group->name_ = safe_strdup(name);
  _group->flags_.type = dbGroupType::PHYSICAL_CLUSTER;
  _block->group_hash_.insert(_group);
  for (auto callback : _block->callbacks_) {
    callback->inDbGroupCreate(reinterpret_cast<dbGroup*>(_group));
  }
  parent->addGroup(pub(_group));
  return pub(_group);
}

void dbGroup::destroy(dbGroup* group)
{
  _dbGroup* _group = impl(group);
  _dbBlock* block = static_cast<_dbBlock*>(_group->getOwner());
  while (!group->getInsts().empty()) {
    group->removeInst(*group->getInsts().begin());
  }
  if (_group->region_.isValid()) {
    group->getRegion()->removeGroup(group);
  }
  while (!group->getModInsts().empty()) {
    group->removeModInst(*group->getModInsts().begin());
  }
  while (!group->getGroups().empty()) {
    group->removeGroup(*group->getGroups().begin());
  }
  if (_group->parent_group_.isValid()) {
    group->getParentGroup()->removeGroup(group);
  }
  // After the members leave, so no receiver hears of a group it was told is
  // gone; the group is still readable here.
  for (auto callback : block->callbacks_) {
    callback->inDbGroupDestroy(group);
  }
  dbProperty::destroyProperties(_group);
  block->group_hash_.remove(_group);
  block->group_tbl_->destroy(_group);
}

dbGroup* dbGroup::getGroup(dbBlock* block_, uint32_t dbid_)
{
  _dbBlock* block = impl(block_);
  return pub(block->group_tbl_->getPtr(dbid_));
}

// User Code End dbGroupPublicMethods
}  // namespace odb
// Generator Code End Cpp
