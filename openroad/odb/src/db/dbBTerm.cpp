// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbBTerm.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

#include "dbBPinItr.h"  // IWYU pragma: keep
#include "dbBlock.h"
#include "dbBox.h"
#include "dbBoxItr.h"  // IWYU pragma: keep
#include "dbChip.h"
#include "dbChipBump.h"
#include "dbChipRegion.h"
#include "dbCommon.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbHier.h"
#include "dbITerm.h"
#include "dbInst.h"
#include "dbInstHdr.h"
#include "dbJournal.h"
#include "dbMTerm.h"
#include "dbMaster.h"
#include "dbModNet.h"
#include "dbModNetPinOrder.h"
#include "dbNet.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "odb/dbTransform.h"
#include "odb/isotropy.h"
#include "utl/Logger.h"

namespace odb {

template class dbTable<_dbBTerm>;

_dbBTerm::_dbBTerm(_dbDatabase*)
{
  flags_.io_type = dbIoType::INPUT;
  flags_.sig_type = dbSigType::SIGNAL;
  flags_.orient = 0;
  flags_.status = 0;
  flags_.spef = 0;
  flags_.special = 0;
  flags_.mark = 0;
  flags_.spare_bits = 0;
  ext_id_ = 0;
  name_ = nullptr;
  sta_vertex_id_ = 0;
  constraint_region_.mergeInit();
}

_dbBTerm::_dbBTerm(_dbDatabase*, const _dbBTerm& b)
    : flags_(b.flags_),
      ext_id_(b.ext_id_),
      name_(nullptr),
      next_entry_(b.next_entry_),
      net_(b.net_),
      next_bterm_(b.next_bterm_),
      prev_bterm_(b.prev_bterm_),
      parent_block_(b.parent_block_),
      parent_iterm_(b.parent_iterm_),
      bpins_(b.bpins_),
      ground_pin_(b.ground_pin_),
      supply_pin_(b.supply_pin_),
      sta_vertex_id_(0),
      constraint_region_(b.constraint_region_),
      chip_region_(b.chip_region_),
      chip_bump_(b.chip_bump_)
{
  if (b.name_) {
    name_ = safe_strdup(b.name_);
  }
}

_dbBTerm::~_dbBTerm()
{
  if (name_) {
    free(name_);
  }
}

bool _dbBTerm::operator<(const _dbBTerm& rhs) const
{
  return strcmp(name_, rhs.name_) < 0;
}

bool _dbBTerm::operator==(const _dbBTerm& rhs) const
{
  if (flags_.io_type != rhs.flags_.io_type) {
    return false;
  }

  if (flags_.sig_type != rhs.flags_.sig_type) {
    return false;
  }

  if (flags_.spef != rhs.flags_.spef) {
    return false;
  }

  if (flags_.special != rhs.flags_.special) {
    return false;
  }

  if (ext_id_ != rhs.ext_id_) {
    return false;
  }

  if (name_ && rhs.name_) {
    if (strcmp(name_, rhs.name_) != 0) {
      return false;
    }
  } else if (name_ || rhs.name_) {
    return false;
  }

  if (next_entry_ != rhs.next_entry_) {
    return false;
  }

  if (net_ != rhs.net_) {
    return false;
  }

  if (next_bterm_ != rhs.next_bterm_) {
    return false;
  }

  if (prev_bterm_ != rhs.prev_bterm_) {
    return false;
  }

  if (parent_block_ != rhs.parent_block_) {
    return false;
  }

  if (parent_iterm_ != rhs.parent_iterm_) {
    return false;
  }

  if (bpins_ != rhs.bpins_) {
    return false;
  }

  if (ground_pin_ != rhs.ground_pin_) {
    return false;
  }

  if (supply_pin_ != rhs.supply_pin_) {
    return false;
  }

  if (chip_region_ != rhs.chip_region_) {
    return false;
  }

  if (chip_bump_ != rhs.chip_bump_) {
    return false;
  }

  return true;
}

dbOStream& operator<<(dbOStream& stream, const _dbBTerm& bterm)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&bterm.flags_);
  stream << *bit_field;
  stream << bterm.ext_id_;
  stream << bterm.name_;
  stream << bterm.next_entry_;
  stream << bterm.net_;
  stream << bterm.next_bterm_;
  stream << bterm.prev_bterm_;
  stream << bterm.mnet_;
  stream << bterm.next_modnet_bterm_;
  stream << bterm.prev_modnet_bterm_;
  stream << bterm.parent_block_;
  stream << bterm.parent_iterm_;
  stream << bterm.bpins_;
  stream << bterm.ground_pin_;
  stream << bterm.supply_pin_;
  stream << bterm.constraint_region_;
  stream << bterm.mirrored_bterm_;
  stream << bterm.is_mirrored_;
  stream << bterm.chip_region_;
  stream << bterm.chip_bump_;

  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbBTerm& bterm)
{
  dbBlock* block = static_cast<dbBlock*>(bterm.getOwner());
  _dbDatabase* db = impl(block->getDataBase());
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&bterm.flags_);
  stream >> *bit_field;
  stream >> bterm.ext_id_;
  stream >> bterm.name_;
  stream >> bterm.next_entry_;
  stream >> bterm.net_;
  stream >> bterm.next_bterm_;
  stream >> bterm.prev_bterm_;
  if (db->isSchema(kSchemaUpdateHierarchy)) {
    stream >> bterm.mnet_;
    stream >> bterm.next_modnet_bterm_;
    stream >> bterm.prev_modnet_bterm_;
  }
  stream >> bterm.parent_block_;
  stream >> bterm.parent_iterm_;
  stream >> bterm.bpins_;
  stream >> bterm.ground_pin_;
  stream >> bterm.supply_pin_;
  if (bterm.getDatabase()->isSchema(kSchemaBtermConstraintRegion)) {
    stream >> bterm.constraint_region_;
  }
  if (bterm.getDatabase()->isSchema(kSchemaBtermMirroredPin)) {
    stream >> bterm.mirrored_bterm_;
  }
  if (bterm.getDatabase()->isSchema(kSchemaBtermIsMirrored)) {
    stream >> bterm.is_mirrored_;
  }
  if (bterm.getDatabase()->isSchema(kSchemaBtermChipBump)) {
    stream >> bterm.chip_region_;
    stream >> bterm.chip_bump_;
  }

  return stream;
}

////////////////////////////////////////////////////////////////////
//
// dbBTerm - Methods
//
////////////////////////////////////////////////////////////////////

std::string dbBTerm::getName() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->name_;
}

const char* dbBTerm::getConstName() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->name_;
}

bool dbBTerm::rename(const char* name)
{
  _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());

  if (block->bterm_hash_.hasMember(name)) {
    return false;
  }

  block->bterm_hash_.remove(bterm);
  free(bterm->name_);
  bterm->name_ = safe_strdup(name);
  block->bterm_hash_.insert(bterm);

  return true;
}

void dbBTerm::setSigType(dbSigType type)
{
  _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());
  uint32_t prev_flags = flagsToUInt(bterm);

  bterm->flags_.sig_type = type.getValue();

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: {} setSigType {}",
             bterm->getDebugName(),
             type.getValue());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbBTerm::kFlags, prev_flags, flagsToUInt(bterm));
  }

  for (auto callback : block->callbacks_) {
    callback->inDbBTermSetSigType(this, type);
  }
}

dbSigType dbBTerm::getSigType() const
{
  const _dbBTerm* bterm = impl(this);
  return dbSigType(bterm->flags_.sig_type);
}

void dbBTerm::setIoType(dbIoType type)
{
  _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());
  uint32_t prev_flags = flagsToUInt(bterm);

  bterm->flags_.io_type = type.getValue();

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: {} setIoType {}",
             bterm->getDebugName(),
             type.getValue());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbBTerm::kFlags, prev_flags, flagsToUInt(bterm));
  }

  for (auto callback : block->callbacks_) {
    callback->inDbBTermSetIoType(this, type);
  }
}

dbIoType dbBTerm::getIoType() const
{
  const _dbBTerm* bterm = impl(this);
  return dbIoType(bterm->flags_.io_type);
}

void dbBTerm::setSpefMark(uint32_t v)
{
  _dbBTerm* bterm = impl(this);
  bterm->flags_.spef = v;
}
bool dbBTerm::isSetSpefMark() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->flags_.spef > 0;
}
bool dbBTerm::isSpecial() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->flags_.special > 0;
}
void dbBTerm::setSpecial()
{
  _dbBTerm* bterm = impl(this);
  bterm->flags_.special = 1;
}
void dbBTerm::setMark(uint32_t v)
{
  _dbBTerm* bterm = impl(this);
  bterm->flags_.mark = v;
}
bool dbBTerm::isSetMark() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->flags_.mark > 0;
}
void dbBTerm::setExtId(uint32_t v)
{
  _dbBTerm* bterm = impl(this);
  bterm->ext_id_ = v;
}
uint32_t dbBTerm::getExtId() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->ext_id_;
}

dbNet* dbBTerm::getNet() const
{
  const _dbBTerm* bterm = impl(this);
  if (bterm->net_) {
    _dbBlock* block = impl(getBlock());
    _dbNet* net = block->net_tbl_->getPtr(bterm->net_);
    return pub(net);
  }
  return nullptr;
}

dbModNet* dbBTerm::getModNet() const
{
  const _dbBTerm* bterm = impl(this);
  if (bterm->mnet_) {
    _dbBlock* block = impl(getBlock());
    _dbModNet* net = block->modnet_tbl_->getPtr(bterm->mnet_);
    return pub(net);
  }
  return nullptr;
}

void dbBTerm::connect(dbNet* db_net, dbModNet* modnet)
{
  if (modnet == nullptr) {
    connect(db_net);
    return;
  }
  _dbBTerm* bterm = impl(this);
  if (db_net != nullptr && bterm->net_ != db_net->getId()) {
    // A refused connect must leave the port on its hierarchical net, so the
    // flat net is checked and left first.
    bterm->checkConnect(impl(db_net));
    disconnectDbNet();
  }
  bterm->connectModNetOnly(impl(modnet));
  if (db_net != nullptr) {
    bterm->connectNetOnly(impl(db_net));
  }
}

void dbBTerm::connect(dbModNet* mod_net)
{
  if (mod_net == nullptr) {
    return;
  }

  // A hierarchical net that no pin has given a flat net yet has none, and
  // the port keeps its own.
  if (dbNet* flat_net = mod_net->findRelatedNet()) {
    // The two-net form connects the hierarchical net first, so a callback on
    // the flat connect sees the two nets that belong together.
    connect(flat_net, mod_net);
  } else {
    impl(this)->connectModNetOnly(impl(mod_net));
  }
}

void _dbBTerm::connectModNetOnly(_dbModNet* mod_net)
{
  if (mnet_ == mod_net->getId()) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  if (mnet_ != 0) {
    disconnectModNet(this, block);
  }
  connectModNet(mod_net, block);
}

void dbBTerm::connect(dbNet* net)
{
  if (net == nullptr) {
    return;
  }

  _dbBTerm* bterm = impl(this);
  // Same net. Nothing to connect.
  if (bterm->net_ == net->getId()) {
    return;
  }

  // A refused connect must leave the port on its hierarchical net, so the
  // flat net is checked and left first.
  bterm->checkConnect(impl(net));
  const _dbBlock* block = static_cast<_dbBlock*>(bterm->getOwner());
  _dbModNet* mod_net
      = impl(net)->modNetForPin(block->top_module_, bterm->mnet_);
  if (mod_net == nullptr) {
    disconnectDbNet();
    if (bterm->mnet_ != 0) {
      disconnectDbModNet();
    }
    bterm->connectNetOnly(impl(net));
  } else {
    connect(net, pub(mod_net));
  }
}

void _dbBTerm::checkConnect(const _dbNet* net) const
{
  if (net->flags_.dont_touch) {
    net->getLogger()->error(utl::ODB,
                            377,
                            "Attempt to connect bterm to dont_touch net {}",
                            net->name_);
  }

  if (net->getOwner() != getOwner()) {
    net->getLogger()->error(utl::ODB,
                            580,
                            "Attempt to connect bterm {} to net {} of another "
                            "block",
                            name_,
                            net->name_);
  }
}

void _dbBTerm::connectNetOnly(_dbNet* net_impl)
{
  _dbBTerm* bterm = this;
  _dbBlock* block = static_cast<_dbBlock*>(net_impl->getOwner());

  // Same net. Nothing to connect.
  if (bterm->net_ == net_impl->getOID()) {
    return;
  }

  checkConnect(net_impl);

  if (bterm->net_) {
    pub(this)->disconnectDbNet();
  }
  bterm->connectNet(net_impl, block);
}

void dbBTerm::disconnect()
{
  _dbBTerm* bterm = impl(this);
  if (bterm->net_ == 0 && bterm->mnet_ == 0) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(bterm->getOwner());
  if (bterm->net_) {
    _dbNet* net = block->net_tbl_->getPtr(bterm->net_);
    if (net->flags_.dont_touch) {
      net->getLogger()->error(
          utl::ODB,
          375,
          "Attempt to disconnect bterm of dont_touch net {}",
          net->name_);
    }
    bterm->disconnectNet(bterm, block);
  }
  if (bterm->mnet_) {
    bterm->disconnectModNet(bterm, block);
  }
}

void dbBTerm::disconnectDbModNet()
{
  _dbBTerm* bterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(bterm->getOwner());
  bterm->disconnectModNet(bterm, block);
}

void dbBTerm::disconnectDbNet()
{
  _dbBTerm* bterm = impl(this);
  if (bterm->net_) {
    _dbBlock* block = static_cast<_dbBlock*>(bterm->getOwner());

    _dbNet* net = block->net_tbl_->getPtr(bterm->net_);
    if (net->flags_.dont_touch) {
      net->getLogger()->error(
          utl::ODB,
          1106,
          "Attempt to disconnect bterm of dont_touch net {}",
          net->name_);
    }
    bterm->disconnectNet(bterm, block);
  }
}

dbSet<dbBPin> dbBTerm::getBPins() const
{
  _dbBlock* block = impl(getBlock());
  return dbSet<dbBPin>(const_cast<dbBTerm*>(this), block->bpin_itr_);
}

dbITerm* dbBTerm::getITerm() const
{
  const _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());

  if (bterm->parent_block_ == 0) {
    return nullptr;
  }

  _dbChip* chip = static_cast<_dbChip*>(block->getOwner());
  _dbBlock* parent = chip->block_tbl_->getPtr(bterm->parent_block_);
  return pub(parent->iterm_tbl_->getPtr(bterm->parent_iterm_));
}

dbBlock* dbBTerm::getBlock() const
{
  return static_cast<dbBlock*>(getImpl()->getOwner());
}

dbChipBump* dbBTerm::getChipBump() const
{
  const _dbBTerm* obj = impl(this);
  if (obj->chip_bump_ == 0) {
    return nullptr;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  _dbChip* chip = static_cast<_dbChip*>(block->getOwner());
  _dbChipRegion* region = chip->chip_region_tbl_->getPtr(obj->chip_region_);
  return pub(region->chip_bump_tbl_->getPtr(obj->chip_bump_));
}

Rect dbBTerm::getBBox() const
{
  Rect bbox;
  bbox.mergeInit();
  for (dbBPin* pin : getBPins()) {
    bbox.merge(pin->getBBox());
  }
  return bbox;
}

bool dbBTerm::getFirstPin(dbShape& shape) const
{
  for (dbBPin* bpin : getBPins()) {
    for (dbBox* box : bpin->getBoxes()) {
      if (bpin->getPlacementStatus() == dbPlacementStatus::UNPLACED
          || bpin->getPlacementStatus() == dbPlacementStatus::NONE
          || box == nullptr) {
        continue;
      }

      if (box->isVia()) {  // This is not possible...
        continue;
      }

      Rect r = box->getBox();
      shape.setSegment(box->getTechLayer(), r);
      return true;
    }
  }

  return false;
}

dbPlacementStatus dbBTerm::getFirstPinPlacementStatus() const
{
  dbSet<dbBPin> bpins = getBPins();
  if (bpins.empty()) {
    return dbPlacementStatus::NONE;
  }
  return bpins.begin()->getPlacementStatus();
}

bool dbBTerm::getFirstPinLocation(int& x, int& y) const
{
  for (dbBPin* bpin : getBPins()) {
    for (dbBox* box : bpin->getBoxes()) {
      if (bpin->getPlacementStatus() == dbPlacementStatus::UNPLACED
          || bpin->getPlacementStatus() == dbPlacementStatus::NONE
          || box == nullptr) {
        continue;
      }

      if (box->isVia()) {  // This is not possible...
        continue;
      }

      Rect r = box->getBox();
      x = r.xMin() + (r.dx() / 2);
      y = r.yMin() + (r.dy() / 2);
      return true;
    }
  }

  x = 0;
  y = 0;
  return false;
}

dbBTerm* dbBTerm::getGroundPin() const
{
  const _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());

  if (bterm->ground_pin_ == 0) {
    return nullptr;
  }

  _dbBTerm* ground = block->bterm_tbl_->getPtr(bterm->ground_pin_);
  return pub(ground);
}

void dbBTerm::setGroundPin(dbBTerm* pin)
{
  _dbBTerm* bterm = impl(this);
  bterm->ground_pin_ = pin->getImpl()->getOID();
}

dbBTerm* dbBTerm::getSupplyPin() const
{
  const _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());

  if (bterm->supply_pin_ == 0) {
    return nullptr;
  }

  _dbBTerm* supply = block->bterm_tbl_->getPtr(bterm->supply_pin_);
  return pub(supply);
}

void dbBTerm::setSupplyPin(dbBTerm* pin)
{
  _dbBTerm* bterm = impl(this);
  bterm->supply_pin_ = pin->getImpl()->getOID();
}

dbBTerm* dbBTerm::create(dbNet* net, const char* name)
{
  _dbNet* net_impl = impl(net);
  _dbBlock* block = static_cast<_dbBlock*>(net_impl->getOwner());

  if (block->bterm_hash_.hasMember(name)) {
    return nullptr;
  }

  if (net_impl->flags_.dont_touch) {
    net_impl->getLogger()->error(utl::ODB,
                                 376,
                                 "Attempt to create bterm on dont_touch net {}",
                                 net_impl->name_);
  }

  if (block->journal_) {
    block->journal_->record(
        dbJournal::kCreateObject, dbBTermObj, net_impl->getId(), name);
  }

  _dbBTerm* bterm = block->bterm_tbl_->create();
  bterm->name_ = safe_strdup(name);
  block->bterm_hash_.insert(bterm);

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: create {} on {}",
             bterm->getDebugName(),
             net_impl->getDebugName());

  // If there is a parentInst then we need to update the dbMaster's
  // mterms, the parent dbInst's iterms, and the dbHier to match
  dbBlock* block_public = pub(block);
  if (dbInst* inst = block_public->getParentInst()) {
    _dbBlock* parent_block = impl(inst->getBlock());
    dbMaster* master = inst->getMaster();
    _dbMaster* master_impl = impl(master);
    _dbInstHdr* inst_hdr = parent_block->inst_hdr_hash_.find(master_impl->id_);
    assert(inst_hdr->inst_cnt_ == 1);

    master_impl->flags_.frozen = 0;  // allow the mterm creation
    auto mterm = impl(dbMTerm::create(master, name, dbIoType::INOUT));
    master_impl->flags_.frozen = 1;
    mterm->order_id_ = inst_hdr->mterms_.size();
    inst_hdr->mterms_.push_back(mterm->getOID());

    _dbInst* inst_impl = impl(inst);
    _dbHier* hier = parent_block->hier_tbl_->getPtr(inst_impl->hierarchy_);
    hier->child_bterms_.push_back(bterm->getOID());

    _dbITerm* iterm = parent_block->iterm_tbl_->create();
    inst_impl->iterms_.push_back(iterm->getOID());
    iterm->flags_.mterm_idx = mterm->order_id_;
    iterm->inst_ = inst_impl->getOID();
    iterm->mterm_ = mterm;

    bterm->parent_block_ = parent_block->getOID();
    bterm->parent_iterm_ = inst_impl->iterms_[mterm->order_id_];
  }

  for (auto callback : block->callbacks_) {
    callback->inDbBTermCreate(pub(bterm));
  }

  // The hierarchical net is connected first, so a callback on the flat
  // connect sees the port on both nets.
  if (_dbModNet* mod_net = net_impl->modNetForPin(block->top_module_, 0)) {
    bterm->connectModNet(mod_net, block);
  }
  bterm->connectNet(net_impl, block);

  return pub(bterm);
}

void _dbBTerm::connectModNet(_dbModNet* mod_net, _dbBlock* block)
{
  _dbBTerm* bterm = this;

  for (auto callback : block->callbacks_) {
    callback->inDbBTermPreConnectModNet(reinterpret_cast<dbBTerm*>(this),
                                        reinterpret_cast<dbModNet*>(mod_net));
  }

  mnet_ = mod_net->getOID();

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: connect {} to {}",
             bterm->getDebugName(),
             mod_net->getDebugName());

  if (block->journal_) {
    block->journal_->record(dbJournal::kConnectObject,
                            dbBTermObj,
                            bterm->getId(),
                            // the flat net is left out
                            0U,
                            // modnet
                            mod_net->getId());
  }

  linkToModNetInFlatOrder<BTermPinLinks>(*this, *mod_net, *block);
  if (net_ != 0) {
    mod_net->adoptNet(block->net_tbl_->getPtr(net_));
  }

  for (auto callback : block->callbacks_) {
    callback->inDbBTermPostConnectModNet(reinterpret_cast<dbBTerm*>(this));
  }
}

void _dbBTerm::connectNet(_dbNet* net, _dbBlock* block)
{
  _dbBTerm* bterm = this;

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: connect {} to {}",
             bterm->getDebugName(),
             net->getDebugName());

  if (block->journal_) {
    block->journal_->record(dbJournal::kConnectObject,
                            dbBTermObj,
                            bterm->getId(),
                            net->getId(),
                            // modnet is left out, only flat net.
                            0U);
  }

  for (auto callback : block->callbacks_) {
    callback->inDbBTermPreConnect(pub(this), pub(net));
  }
  net_ = net->getOID();
  if (net->bterms_ != 0) {
    _dbBTerm* tail = block->bterm_tbl_->getPtr(net->bterms_);
    next_bterm_ = net->bterms_;
    tail->prev_bterm_ = getOID();
  } else {
    next_bterm_ = 0;
  }
  prev_bterm_ = 0;
  net->bterms_ = getOID();
  // The port is now first in the flat list, so it is first in the list of its
  // hierarchical net too.
  if (mnet_ != 0) {
    _dbModNet* mod_net = block->modnet_tbl_->getPtr(mnet_);
    moveToModNetHead<BTermPinLinks>(*this, *mod_net, *block);
    mod_net->adoptNet(net);
  }
  for (auto callback : block->callbacks_) {
    callback->inDbBTermPostConnect(pub(this));
  }
}

void dbBTerm::destroy(dbBTerm* bterm)
{
  _dbBTerm* bterm_impl = impl(bterm);
  _dbBlock* block = static_cast<_dbBlock*>(bterm_impl->getOwner());

  if (bterm_impl->net_) {
    _dbNet* net = block->net_tbl_->getPtr(bterm_impl->net_);
    if (net->flags_.dont_touch) {
      net->getLogger()->error(utl::ODB,
                              374,
                              "Attempt to destroy bterm on dont_touch net {}",
                              net->name_);
    }
  }

  // delete bpins
  dbSet<dbBPin> bpins = bterm->getBPins();
  dbSet<dbBPin>::iterator itr;

  for (itr = bpins.begin(); itr != bpins.end();) {
    itr = dbBPin::destroy(itr);
  }
  if (bterm_impl->net_) {
    bterm_impl->disconnectNet(bterm_impl, block);
  }
  if (bterm_impl->mnet_) {
    bterm_impl->disconnectModNet(bterm_impl, block);
  }
  if (auto bump = impl(bterm->getChipBump())) {
    bump->bterm_ = 0;
  }
  for (auto callback : block->callbacks_) {
    callback->inDbBTermDestroy(bterm);
  }

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: delete {}",
             bterm_impl->getDebugName());

  if (block->journal_) {
    block->journal_->record(
        dbJournal::kDeleteObject, dbBTermObj, bterm->getId());
  }

  block->bterm_hash_.remove(bterm_impl);
  dbProperty::destroyProperties(bterm_impl);
  block->bterm_tbl_->destroy(bterm_impl);
}

void _dbBTerm::disconnectNet(_dbBTerm* bterm, _dbBlock* block)
{
  if (bterm->net_) {
    _dbNet* net = block->net_tbl_->getPtr(bterm->net_);

    debugPrint(block->getImpl()->getLogger(),
               utl::ODB,
               "DB_EDIT",
               1,
               "EDIT: disconnect {} from {}",
               bterm->getDebugName(),
               net->getDebugName());

    // Journal
    if (block->journal_) {
      block->journal_->record(dbJournal::kDisconnectObject,
                              dbBTermObj,
                              bterm->getId(),
                              net->getId(),
                              0U);  // no modnet
    }

    // unlink bterm from the net
    for (auto callback : block->callbacks_) {
      callback->inDbBTermPreDisconnect(pub(this));
    }

    uint32_t id = bterm->getOID();

    if (net->bterms_ == id) {
      net->bterms_ = bterm->next_bterm_;

      if (net->bterms_ != 0) {
        _dbBTerm* t = block->bterm_tbl_->getPtr(net->bterms_);
        t->prev_bterm_ = 0;
      }
    } else {
      if (bterm->next_bterm_ != 0) {
        _dbBTerm* next = block->bterm_tbl_->getPtr(bterm->next_bterm_);
        next->prev_bterm_ = bterm->prev_bterm_;
      }

      if (bterm->prev_bterm_ != 0) {
        _dbBTerm* prev = block->bterm_tbl_->getPtr(bterm->prev_bterm_);
        prev->next_bterm_ = bterm->next_bterm_;
      }
    }
    net_ = 0;
    for (auto callback : block->callbacks_) {
      callback->inDbBTermPostDisConnect(pub(this), pub(net));
    }
  }
}

void _dbBTerm::disconnectModNet(_dbBTerm* bterm, _dbBlock* block)
{
  if (bterm->mnet_) {
    _dbModNet* mod_net = block->modnet_tbl_->getPtr(bterm->mnet_);

    for (auto callback : block->callbacks_) {
      callback->inDbBTermPreDisconnectModNet(reinterpret_cast<dbBTerm*>(this));
    }

    debugPrint(block->getImpl()->getLogger(),
               utl::ODB,
               "DB_EDIT",
               1,
               "EDIT: disconnect {} from {}",
               bterm->getDebugName(),
               mod_net->getDebugName());

    if (block->journal_) {
      block->journal_->record(dbJournal::kDisconnectObject,
                              dbBTermObj,
                              bterm->getId(),
                              // we are not considering the dbNet
                              0U,
                              mod_net->getId());
    }

    uint32_t id = bterm->getOID();
    if (mod_net->bterms_ == id) {
      mod_net->bterms_ = bterm->next_modnet_bterm_;
      if (mod_net->bterms_ != 0) {
        _dbBTerm* t = block->bterm_tbl_->getPtr(mod_net->bterms_);
        t->prev_modnet_bterm_ = 0;
      }
    } else {
      if (bterm->next_modnet_bterm_ != 0) {
        _dbBTerm* next = block->bterm_tbl_->getPtr(bterm->next_modnet_bterm_);
        next->prev_modnet_bterm_ = bterm->prev_modnet_bterm_;
      }
      if (bterm->prev_modnet_bterm_ != 0) {
        _dbBTerm* prev = block->bterm_tbl_->getPtr(bterm->prev_modnet_bterm_);
        prev->next_modnet_bterm_ = bterm->next_modnet_bterm_;
      }
    }

    next_modnet_bterm_ = 0;
    prev_modnet_bterm_ = 0;
    mnet_ = 0;
    mod_net->leafPinLeft();

    for (auto callback : block->callbacks_) {
      callback->inDbBTermPostDisconnectModNet(
          reinterpret_cast<dbBTerm*>(this),
          reinterpret_cast<dbModNet*>(mod_net));
    }
  }
}

void _dbBTerm::setMirroredConstraintRegion(const Rect& region, _dbBlock* block)
{
  _dbBTerm* bterm = this;
  const Rect& die_bounds = pub(block)->getDieArea();
  int begin = region.dx() == 0 ? region.yMin() : region.xMin();
  int end = region.dx() == 0 ? region.yMax() : region.xMax();
  Direction2D edge;
  if (region.dx() == 0) {
    edge = region.xMin() == die_bounds.xMin() ? west : east;
  } else {
    edge = region.yMin() == die_bounds.yMin() ? south : north;
  }
  const Rect mirrored_region
      = pub(block)->findConstraintRegion(edge, begin, end);
  bterm->constraint_region_ = mirrored_region;
}

void _dbBTerm::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["name"].add(name_);
}

dbSet<dbBTerm>::iterator dbBTerm::destroy(dbSet<dbBTerm>::iterator& itr)
{
  dbBTerm* bt = *itr;
  dbSet<dbBTerm>::iterator next = ++itr;
  destroy(bt);
  return next;
}

dbBTerm* dbBTerm::getBTerm(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->bterm_tbl_->getPtr(oid));
}

uint32_t dbBTerm::staVertexId() const
{
  const _dbBTerm* iterm = impl(this);
  return iterm->sta_vertex_id_;
}

void dbBTerm::staSetVertexId(uint32_t id)
{
  _dbBTerm* iterm = impl(this);
  iterm->sta_vertex_id_ = id;
}

void dbBTerm::setConstraintRegion(const Rect& constraint_region)
{
  _dbBTerm* bterm = impl(this);
  bterm->constraint_region_ = constraint_region;

  dbBTerm* mirrored_bterm = getMirroredBTerm();
  if (mirrored_bterm != nullptr && !bterm->constraint_region_.isInverted()
      && mirrored_bterm->getConstraintRegion() == std::nullopt) {
    _dbBlock* block = impl(getBlock());
    _dbBTerm* mirrored = impl(mirrored_bterm);
    mirrored->setMirroredConstraintRegion(bterm->constraint_region_, block);
  }
}

std::optional<Rect> dbBTerm::getConstraintRegion() const
{
  const _dbBTerm* bterm = impl(this);
  const auto& constraint_region = bterm->constraint_region_;
  if (constraint_region.isInverted()) {
    return std::nullopt;
  }

  return bterm->constraint_region_;
}

void dbBTerm::resetConstraintRegion()
{
  _dbBTerm* bterm = impl(this);
  bterm->constraint_region_.mergeInit();
}

void dbBTerm::setMirroredBTerm(dbBTerm* mirrored_bterm)
{
  _dbBTerm* bterm = impl(this);

  bterm->mirrored_bterm_ = mirrored_bterm->getImpl()->getOID();
  _dbBTerm* mirrored = impl(mirrored_bterm);
  mirrored->is_mirrored_ = true;
  mirrored->mirrored_bterm_ = bterm->getImpl()->getOID();

  if (!bterm->constraint_region_.isInverted()
      && mirrored_bterm->getConstraintRegion() == std::nullopt) {
    _dbBlock* block = impl(getBlock());
    mirrored->setMirroredConstraintRegion(bterm->constraint_region_, block);
  } else if (mirrored_bterm->getConstraintRegion() != std::nullopt) {
    getImpl()->getLogger()->warn(utl::ODB,
                                 26,
                                 "Pin {} is mirrored with another pin. The "
                                 "constraint for this pin will be dropped.",
                                 mirrored_bterm->getName());
  }
}

dbBTerm* dbBTerm::getMirroredBTerm() const
{
  const _dbBTerm* bterm = impl(this);
  _dbBlock* block = impl(getBlock());

  if (bterm->mirrored_bterm_ == 0) {
    return nullptr;
  }

  _dbBTerm* mirrored_bterm = block->bterm_tbl_->getPtr(bterm->mirrored_bterm_);
  return pub(mirrored_bterm);
}

bool dbBTerm::hasMirroredBTerm() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->mirrored_bterm_ != 0 && !bterm->is_mirrored_;
}

bool dbBTerm::isMirrored() const
{
  const _dbBTerm* bterm = impl(this);
  return bterm->is_mirrored_;
}

}  // namespace odb
