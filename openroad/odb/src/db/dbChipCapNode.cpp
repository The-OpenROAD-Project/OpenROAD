// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbChipCapNode.h"

#include "dbChip.h"
#include "dbChipBumpInst.h"
#include "dbChipNet.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "odb/db.h"
namespace odb {
template class dbTable<_dbChipCapNode>;

bool _dbChipCapNode::operator==(const _dbChipCapNode& rhs) const
{
  // NOLINTBEGIN(readability-simplify-boolean-expr)
  if (chip_net_ != rhs.chip_net_) {
    return false;
  }
  if (next_chip_net_cap_node_ != rhs.next_chip_net_cap_node_) {
    return false;
  }
  if (chip_bump_inst_ != rhs.chip_bump_inst_) {
    return false;
  }
  if (capacitance_ != rhs.capacitance_) {
    return false;
  }

  return true;
  // NOLINTEND(readability-simplify-boolean-expr)
}

bool _dbChipCapNode::operator<(const _dbChipCapNode& rhs) const
{
  return true;
}

_dbChipCapNode::_dbChipCapNode(_dbDatabase* db)
{
  capacitance_ = 0.0;
}

dbIStream& operator>>(dbIStream& stream, _dbChipCapNode& obj)
{
  stream >> obj.chip_net_;
  stream >> obj.next_chip_net_cap_node_;
  stream >> obj.chip_bump_inst_;
  stream >> obj.capacitance_;
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbChipCapNode& obj)
{
  stream << obj.chip_net_;
  stream << obj.next_chip_net_cap_node_;
  stream << obj.chip_bump_inst_;
  stream << obj.capacitance_;
  return stream;
}

void _dbChipCapNode::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

////////////////////////////////////////////////////////////////////
//
// dbChipCapNode - Methods
//
////////////////////////////////////////////////////////////////////

void dbChipCapNode::setCapacitance(float capacitance)
{
  _dbChipCapNode* obj = reinterpret_cast<_dbChipCapNode*>(this);

  obj->capacitance_ = capacitance;
}

float dbChipCapNode::getCapacitance() const
{
  const _dbChipCapNode* obj = reinterpret_cast<const _dbChipCapNode*>(this);
  return obj->capacitance_;
}

// User Code Begin dbChipCapNodePublicMethods
dbChipCapNode* dbChipCapNode::create(dbChipNet* chip_net)
{
  if (!chip_net) {
    return nullptr;
  }

  _dbChipNet* chip_net_impl = impl(chip_net);
  _dbChip* chip = impl(chip_net->getChip());

  _dbChipCapNode* cap_node = chip->chip_cap_node_tbl_->create();
  cap_node->chip_net_ = chip_net_impl->getOID();

  // Add to the chip net's cap node list
  cap_node->next_chip_net_cap_node_ = chip_net_impl->first_cap_node_;
  chip_net_impl->first_cap_node_ = cap_node->getOID();

  return pub(cap_node);
}

void dbChipCapNode::destroy(dbChipCapNode* chip_cap_node)
{
  _dbChipCapNode* chip_cap_node_impl = impl(chip_cap_node);
  _dbChip* chip = static_cast<_dbChip*>(chip_cap_node_impl->getOwner());
  _dbDatabase* db = chip->getDatabase();
  _dbChipNet* chip_net
      = db->chip_net_tbl_->getPtr(chip_cap_node_impl->chip_net_);

  // Remove the deleted cap node from the chip net's cap node list
  if (chip_net->first_cap_node_ == chip_cap_node_impl->getOID()) {
    chip_net->first_cap_node_ = chip_cap_node_impl->next_chip_net_cap_node_;
  } else {
    _dbChipCapNode* previous_cap_node = nullptr;
    _dbChipCapNode* current_cap_node
        = chip->chip_cap_node_tbl_->getPtr(chip_net->first_cap_node_);
    while (current_cap_node && current_cap_node != chip_cap_node_impl) {
      previous_cap_node = current_cap_node;
      current_cap_node = chip->chip_cap_node_tbl_->getPtr(
          current_cap_node->next_chip_net_cap_node_);
    }
    if (current_cap_node && previous_cap_node) {
      previous_cap_node->next_chip_net_cap_node_
          = current_cap_node->next_chip_net_cap_node_;
    }
  }

  chip->chip_cap_node_tbl_->destroy(chip_cap_node_impl);
}

dbChipNet* dbChipCapNode::getChipNet() const
{
  const _dbChipCapNode* chip_cap_node = impl(this);
  _dbChip* chip = static_cast<_dbChip*>(chip_cap_node->getOwner());
  _dbDatabase* db = chip->getDatabase();
  _dbChipNet* chip_net = db->chip_net_tbl_->getPtr(chip_cap_node->chip_net_);
  return pub(chip_net);
}

dbChipBumpInst* dbChipCapNode::getChipBumpInst() const
{
  const _dbChipCapNode* chip_cap_node = impl(this);

  if (chip_cap_node->chip_bump_inst_ == 0) {
    return nullptr;
  }

  _dbChip* chip = static_cast<_dbChip*>(chip_cap_node->getOwner());
  _dbDatabase* db = chip->getDatabase();

  return pub(db->chip_bump_inst_tbl_->getPtr(chip_cap_node->chip_bump_inst_));
}

void dbChipCapNode::setChipBumpInst(dbChipBumpInst* chip_bump_inst)
{
  _dbChipCapNode* chip_cap_node = impl(this);
  chip_cap_node->chip_bump_inst_ = chip_bump_inst->getId();
}

dbBTerm* dbChipCapNode::getBTerm() const
{
  dbChipBumpInst* chip_bump_inst = getChipBumpInst();
  if (!chip_bump_inst) {
    return nullptr;
  }

  dbChipBump* chip_bump = chip_bump_inst->getChipBump();
  if (!chip_bump) {
    return nullptr;
  }

  return chip_bump->getBTerm();
}

// User Code End dbChipCapNodePublicMethods
}  // namespace odb
// Generator Code End Cpp