// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbITerm.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "dbAccessPoint.h"
#include "dbBTerm.h"
#include "dbBlock.h"
#include "dbChip.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbHier.h"
#include "dbInst.h"
#include "dbInstHdr.h"
#include "dbJournal.h"
#include "dbLib.h"
#include "dbMPin.h"
#include "dbMTerm.h"
#include "dbMaster.h"
#include "dbModNet.h"
#include "dbModNetPinOrder.h"
#include "dbNet.h"
#include "dbTable.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbObject.h"
#include "odb/dbShape.h"
#include "odb/geom.h"
#include "utl/Logger.h"
namespace odb {

template class dbTable<_dbITerm>;

bool _dbITerm::operator==(const _dbITerm& rhs) const
{
  if (flags_.mterm_idx != rhs.flags_.mterm_idx) {
    return false;
  }

  if (flags_.spef != rhs.flags_.spef) {
    return false;
  }

  if (flags_.special != rhs.flags_.special) {
    return false;
  }

  if (flags_.connected != rhs.flags_.connected) {
    return false;
  }

  if (ext_id_ != rhs.ext_id_) {
    return false;
  }

  if (net_ != rhs.net_) {
    return false;
  }

  if (inst_ != rhs.inst_) {
    return false;
  }

  if (next_net_iterm_ != rhs.next_net_iterm_) {
    return false;
  }

  if (prev_net_iterm_ != rhs.prev_net_iterm_) {
    return false;
  }

  static const ApsMap kNoAps;
  const ApsMap& lhs_aps = aps() ? *aps() : kNoAps;
  const ApsMap& rhs_aps = rhs.aps() ? *rhs.aps() : kNoAps;
  return lhs_aps == rhs_aps;
}

bool _dbITerm::operator<(const _dbITerm& rhs) const
{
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

  _dbMTerm* lhs_mterm = getMTerm();
  _dbMTerm* rhs_mterm = rhs.getMTerm();
  return strcmp(lhs_mterm->name_, rhs_mterm->name_) < 0;
}

void _dbITerm::resolveMTerm()
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  _dbInst* inst = block->inst_tbl_->getPtr(inst_);
  _dbInstHdr* inst_hdr = block->inst_hdr_tbl_->getPtr(inst->inst_hdr_);
  _dbDatabase* db = getDatabase();
  _dbLib* lib = db->lib_tbl_->getPtr(inst_hdr->lib_);
  _dbMaster* master = lib->master_tbl_->getPtr(inst_hdr->master_);
  dbId<_dbMTerm> mterm = inst_hdr->mterms_[flags_.mterm_idx];
  mterm_ = master->mterm_tbl_->getPtr(mterm);
}

_dbMTerm* _dbITerm::getMTerm() const
{
  return mterm_;
}

const _dbITerm::ApsMap* _dbITerm::aps() const
{
  if (aps_idx_ == 0) {
    return nullptr;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  return &block->iterm_aps_[aps_idx_ - 1];
}

_dbITerm::ApsMap* _dbITerm::aps()
{
  if (aps_idx_ == 0) {
    return nullptr;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  return &block->iterm_aps_[aps_idx_ - 1];
}

_dbITerm::ApsMap& _dbITerm::makeAps()
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  if (aps_idx_ == 0) {
    if (block->iterm_aps_free_.empty()) {
      block->iterm_aps_.emplace_back();
      aps_idx_ = block->iterm_aps_.size();
    } else {
      aps_idx_ = block->iterm_aps_free_.back() + 1;
      block->iterm_aps_free_.pop_back();
    }
  }
  return block->iterm_aps_[aps_idx_ - 1];
}

void _dbITerm::clearAps()
{
  if (aps_idx_ == 0) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  block->iterm_aps_[aps_idx_ - 1] = ApsMap();
  block->iterm_aps_free_.push_back(aps_idx_ - 1);
  aps_idx_ = 0;
}

_dbInst* _dbITerm::getInst() const
{
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  _dbInst* inst = block->inst_tbl_->getPtr(inst_);
  return inst;
}

////////////////////////////////////////////////////////////////////
//
// dbITerm - Methods
//
////////////////////////////////////////////////////////////////////

dbInst* dbITerm::getInst() const
{
  const _dbITerm* iterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  _dbInst* inst = block->inst_tbl_->getPtr(iterm->inst_);
  if (inst == nullptr) {
    iterm->getLogger()->critical(
        utl::ODB, 446, "dbITerm does not have dbInst.");
  }
  return pub(inst);
}

dbNet* dbITerm::getNet() const
{
  const _dbITerm* iterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());

  if (iterm->net_ == 0) {
    return nullptr;
  }

  _dbNet* net = block->net_tbl_->getPtr(iterm->net_);
  return pub(net);
}

dbMTerm* dbITerm::getMTerm() const
{
  const _dbITerm* iterm = impl(this);
  return pub(iterm->mterm_);
}

dbBTerm* dbITerm::getBTerm() const
{
  const _dbITerm* iterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  _dbInst* inst = block->inst_tbl_->getPtr(iterm->inst_);

  if (inst->hierarchy_ == 0) {
    return nullptr;
  }

  _dbHier* hier = block->hier_tbl_->getPtr(inst->hierarchy_);

  _dbChip* chip = static_cast<_dbChip*>(block->getOwner());
  _dbBlock* child = chip->block_tbl_->getPtr(hier->child_block_);
  dbId<_dbBTerm> bterm = hier->child_bterms_[iterm->flags_.mterm_idx];
  return pub(child->bterm_tbl_->getPtr(bterm));
}

std::string dbITerm::getName(const char separator) const
{
  return getInst()->getName() + separator + getMTerm()->getName();
}

dbBlock* dbITerm::getBlock() const
{
  return static_cast<dbBlock*>(getImpl()->getOwner());
}

void dbITerm::setClocked(bool v)
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.clocked = v;
}

bool dbITerm::isClocked() const
{
  bool masterFlag = getMTerm()->getSigType() == dbSigType::CLOCK;
  const _dbITerm* iterm = impl(this);
  return iterm->flags_.clocked > 0 || masterFlag;
}

void dbITerm::setMark(uint32_t v)
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.mark = v;
}

bool dbITerm::isSetMark() const
{
  const _dbITerm* iterm = impl(this);
  return iterm->flags_.mark > 0;
}

bool dbITerm::isSpecial() const
{
  const _dbITerm* iterm = impl(this);
  return iterm->flags_.special == 1;
}

void dbITerm::setSpecial()
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.special = 1;
}

void dbITerm::clearSpecial()
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.special = 0;
}

void dbITerm::setSpef(uint32_t v)
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.spef = v;
}

bool dbITerm::isSpef() const
{
  const _dbITerm* iterm = impl(this);
  return iterm->flags_.spef > 0;
}

void dbITerm::setExtId(uint32_t v)
{
  _dbITerm* iterm = impl(this);
  iterm->ext_id_ = v;
}

uint32_t dbITerm::getExtId() const
{
  const _dbITerm* iterm = impl(this);
  return iterm->ext_id_;
}

bool dbITerm::isConnected() const
{
  const _dbITerm* iterm = impl(this);
  return iterm->flags_.connected == 1;
}

void dbITerm::setConnected()
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.connected = 1;
}

void dbITerm::clearConnected()
{
  _dbITerm* iterm = impl(this);
  iterm->flags_.connected = 0;
}

/*
Warning: this does not do a reassociate. Specifically it will
not make sure that every dbModNet has just one dbNet associated
with it. To assure that, use dbNetwork::connectPin
*/

void dbITerm::connect(dbNet* db_net, dbModNet* db_mod_net)
{
  if (db_mod_net == nullptr) {
    connect(db_net);
    return;
  }
  _dbITerm* iterm = impl(this);
  if (db_net != nullptr && iterm->net_ != db_net->getId()) {
    // A refused connect must leave the pin on its hierarchical net, so the
    // flat net is checked and left first.
    iterm->checkConnect(impl(db_net));
    disconnectDbNet();
  }
  iterm->connectModNetOnly(impl(db_mod_net));
  iterm->connectNetOnly(impl(db_net));
}

void dbITerm::connect(dbNet* net)
{
  _dbITerm* iterm = impl(this);
  if (net == nullptr || iterm->net_ == net->getId()) {
    iterm->connectNetOnly(impl(net));
    return;
  }
  // A refused connect must leave the pin on its hierarchical net, so the
  // flat net is checked and left first.
  iterm->checkConnect(impl(net));
  _dbModNet* mod_net
      = impl(net)->modNetForPin(iterm->getInst()->module_, iterm->mnet_);
  if (mod_net == nullptr) {
    disconnectDbNet();
    if (iterm->mnet_ != 0) {
      disconnectDbModNet();
    }
    iterm->connectNetOnly(impl(net));
  } else {
    connect(net, pub(mod_net));
  }
}

void _dbITerm::checkConnect(const _dbNet* net) const
{
  const _dbInst* inst = getInst();
  if (inst->flags_.dont_touch) {
    inst->getLogger()->error(
        utl::ODB,
        369,
        "Attempt to connect iterm of dont_touch instance {}",
        inst->name_);
  }

  if (net->flags_.dont_touch) {
    inst->getLogger()->error(utl::ODB,
                             373,
                             "Attempt to connect iterm to dont_touch net {}",
                             net->name_);
  }

  if (net->getOwner() != getOwner()) {
    inst->getLogger()->error(utl::ODB,
                             433,
                             "Connecting instances on different dies into "
                             "one net is currently not supported");
  }
}

void _dbITerm::connectNetOnly(_dbNet* net_impl)
{
  _dbITerm* iterm = this;
  dbNet* net = pub(net_impl);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  _dbInst* inst = iterm->getInst();

  if (!net) {
    inst->getLogger()->error(utl::ODB,
                             440,
                             "Attempt to connect iterm {} to a null net",
                             pub(this)->getName());
  }

  // Do Nothing if already connected
  if (iterm->net_ == net_impl->getOID()) {
    return;
  }

  checkConnect(net_impl);

  //
  // Note we only disconnect the dbnet part.
  // so we use disconnectDbNet (to blow away
  // both the hierarchical net and the flat net
  // use disconnect() ).
  //
  if (iterm->net_ != 0) {
    pub(this)->disconnectDbNet();
  }

  for (auto callback : block->callbacks_) {
    callback->inDbITermPreConnect(pub(this), net);
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: connect {} to {}",
             iterm->getDebugName(),
             net_impl->getDebugName());

  if (block->journal_) {
    block->journal_->record(dbJournal::kConnectObject,
                            dbITermObj,
                            getOID(),
                            net->getId(),
                            // put in a fake modnet here
                            0U);
  }

  iterm->net_ = net_impl->getOID();

  if (net_impl->iterms_ != 0) {
    _dbITerm* tail = block->iterm_tbl_->getPtr(net_impl->iterms_);
    iterm->next_net_iterm_ = net_impl->iterms_;
    iterm->prev_net_iterm_ = 0;
    tail->prev_net_iterm_ = iterm->getOID();
  } else {
    iterm->next_net_iterm_ = 0;
    iterm->prev_net_iterm_ = 0;
  }

  net_impl->iterms_ = iterm->getOID();

  // The pin is now first in the flat list, so it is first in the list of its
  // hierarchical net too.
  if (iterm->mnet_ != 0) {
    _dbModNet* mod_net = block->modnet_tbl_->getPtr(iterm->mnet_);
    moveToModNetHead<ITermPinLinks>(*iterm, *mod_net, *block);
    mod_net->adoptNet(net_impl);
  }

  for (auto callback : block->callbacks_) {
    callback->inDbITermPostConnect(pub(this));
  }
}

dbModNet* dbITerm::getModNet() const
{
  const _dbITerm* iterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  if (iterm->mnet_ == 0) {
    return nullptr;
  }
  _dbModNet* net = block->modnet_tbl_->getPtr(iterm->mnet_);
  return pub(net);
}

void dbITerm::connect(dbModNet* net)
{
  if (net == nullptr) {
    return;
  }

  // A hierarchical net that no pin has given a flat net yet has none, and
  // the pin keeps its own.
  if (dbNet* flat_net = net->findRelatedNet()) {
    // The two-net form connects the hierarchical net first, so a callback on
    // the flat connect sees the two nets that belong together.
    connect(flat_net, net);
  } else {
    impl(this)->connectModNetOnly(impl(net));
  }
}

void _dbITerm::connectModNetOnly(_dbModNet* mod_net)
{
  if (mnet_ == mod_net->getId()) {
    return;
  }

  dbITerm* iterm = pub(this);
  dbModNet* net = pub(mod_net);
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  _dbInst* inst = getInst();

  if (inst->flags_.dont_touch) {
    inst->getLogger()->error(
        utl::ODB,
        397,
        "Attempt to connect iterm of dont_touch instance {}",
        inst->name_);
  }

  // If already connected, disconnect just the modnet (so we don't
  // accidentally blow away prior flat net connections)

  if (mnet_ != 0) {
    iterm->disconnectDbModNet();
  }

  for (auto callback : block->callbacks_) {
    callback->inDbITermPreConnectModNet(iterm, net);
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: connect {} to {}",
             getDebugName(),
             net->getDebugName());

  if (block->journal_) {
    block->journal_->record(dbJournal::kConnectObject,
                            dbITermObj,
                            getId(),
                            0U,  // empty slot for dbNet, just dbModNet
                            mod_net->getId());
  }

  mnet_ = mod_net->getId();

  linkToModNetInFlatOrder<ITermPinLinks>(*this, *mod_net, *block);
  if (net_ != 0) {
    mod_net->adoptNet(block->net_tbl_->getPtr(net_));
  }

  for (auto callback : block->callbacks_) {
    callback->inDbITermPostConnectModNet(iterm);
  }
}

// disconnect both modnet and flat net from an iterm
void dbITerm::disconnect()
{
  _dbITerm* iterm = impl(this);

  if (iterm->net_ == 0 && iterm->mnet_ == 0) {
    return;
  }

  _dbInst* inst = iterm->getInst();
  if (inst->flags_.dont_touch) {
    inst->getLogger()->error(
        utl::ODB,
        370,
        "Attempt to disconnect term {} of dont_touch instance {}",
        getMTerm()->getName(),
        inst->name_);
  }

  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  _dbNet* net
      = iterm->net_ == 0 ? nullptr : block->net_tbl_->getPtr(iterm->net_);
  _dbModNet* mod_net_impl
      = iterm->mnet_ == 0 ? nullptr : block->modnet_tbl_->getPtr(iterm->mnet_);
  dbModNet* mod_net = pub(mod_net_impl);

  if (net && net->flags_.dont_touch) {
    inst->getLogger()->error(
        utl::ODB,
        372,
        "Attempt to disconnect iterm {} of dont_touch net {}",
        getName(),
        net->name_);
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: disconnect {} from {} and {}",
             iterm->getDebugName(),
             (net) ? net->getDebugName() : "dbNet(NULL)",
             (mod_net) ? mod_net->getDebugName() : "dbModNet(NULL)");

  if (block->journal_) {
    block->journal_->record(dbJournal::kDisconnectObject,
                            dbITermObj,
                            getId(),
                            net ? net->getOID() : 0U,
                            mod_net_impl ? mod_net_impl->getOID() : 0U);
  }

  if (net) {
    for (auto callback : block->callbacks_) {
      callback->inDbITermPreDisconnect(this);
    }
  }
  if (mod_net_impl) {
    for (auto callback : block->callbacks_) {
      callback->inDbITermPreDisconnectModNet(this);
    }
  }

  uint32_t id = iterm->getOID();

  if (net) {
    if (net->iterms_ == id) {
      net->iterms_ = iterm->next_net_iterm_;
      if (net->iterms_ != 0) {
        _dbITerm* t = block->iterm_tbl_->getPtr(net->iterms_);
        t->prev_net_iterm_ = 0;
      }
    } else {
      if (iterm->next_net_iterm_ != 0) {
        _dbITerm* next = block->iterm_tbl_->getPtr(iterm->next_net_iterm_);
        next->prev_net_iterm_ = iterm->prev_net_iterm_;
      }
      if (iterm->prev_net_iterm_ != 0) {
        _dbITerm* prev = block->iterm_tbl_->getPtr(iterm->prev_net_iterm_);
        prev->next_net_iterm_ = iterm->next_net_iterm_;
      }
    }
    iterm->net_ = 0;
    for (auto callback : block->callbacks_) {
      callback->inDbITermPostDisconnect(this, pub(net));
    }
  }

  if (mod_net_impl) {
    if (mod_net_impl->iterms_ == id) {
      mod_net_impl->iterms_ = iterm->next_modnet_iterm_;
      if (mod_net_impl->iterms_ != 0) {
        _dbITerm* t = block->iterm_tbl_->getPtr(mod_net_impl->iterms_);
        t->prev_modnet_iterm_ = 0;
      }
    } else {
      if (iterm->next_modnet_iterm_ != 0) {
        _dbITerm* next = block->iterm_tbl_->getPtr(iterm->next_modnet_iterm_);
        next->prev_modnet_iterm_ = iterm->prev_modnet_iterm_;
      }
      if (iterm->prev_modnet_iterm_ != 0) {
        _dbITerm* prev = block->iterm_tbl_->getPtr(iterm->prev_modnet_iterm_);
        prev->next_modnet_iterm_ = iterm->next_modnet_iterm_;
      }
    }
    iterm->next_modnet_iterm_ = 0;
    iterm->prev_modnet_iterm_ = 0;
    iterm->mnet_ = 0;
    mod_net_impl->leafPinLeft();
    for (auto callback : block->callbacks_) {
      callback->inDbITermPostDisconnectModNet(this, mod_net);
    }
  }
}

// disconnect the dbNetonly and allow journalling

void dbITerm::disconnectDbNet()
{
  _dbITerm* iterm = impl(this);

  if (iterm->net_ == 0) {
    return;
  }

  _dbInst* inst = iterm->getInst();
  if (inst->flags_.dont_touch) {
    inst->getLogger()->error(
        utl::ODB,
        1104,
        "Attempt to disconnect term {} of dont_touch instance {}",
        getMTerm()->getName(),
        inst->name_);
  }
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  _dbNet* net = block->net_tbl_->getPtr(iterm->net_);

  if (net->flags_.dont_touch) {
    inst->getLogger()->error(
        utl::ODB,
        1105,
        "Attempt to disconnect iterm {} of dont_touch net {}",
        getName(),
        net->name_);
  }

  for (auto callback : block->callbacks_) {
    callback->inDbITermPreDisconnect(this);
  }

  debugPrint(iterm->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: disconnect {} from {}",
             iterm->getDebugName(),
             net->getDebugName());

  if (block->journal_) {
    block->journal_->record(dbJournal::kDisconnectObject,
                            dbITermObj,
                            getId(),
                            net->getOID(),
                            // Note we don't remove the mod net part here, just
                            // stub out the modnet id.
                            0U);
  }

  uint32_t id = iterm->getOID();

  if (net->iterms_ == id) {
    net->iterms_ = iterm->next_net_iterm_;
    if (net->iterms_ != 0) {
      _dbITerm* t = block->iterm_tbl_->getPtr(net->iterms_);
      t->prev_net_iterm_ = 0;
    }
  } else {
    if (iterm->next_net_iterm_ != 0) {
      _dbITerm* next = block->iterm_tbl_->getPtr(iterm->next_net_iterm_);
      next->prev_net_iterm_ = iterm->prev_net_iterm_;
    }
    if (iterm->prev_net_iterm_ != 0) {
      _dbITerm* prev = block->iterm_tbl_->getPtr(iterm->prev_net_iterm_);
      prev->next_net_iterm_ = iterm->next_net_iterm_;
    }
  }
  iterm->net_ = 0;
  for (auto callback : block->callbacks_) {
    callback->inDbITermPostDisconnect(this, pub(net));
  }
}

//
// Disconnect the mod net and allow journaling
//
void dbITerm::disconnectDbModNet()
{
  _dbITerm* iterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());

  if (iterm->mnet_ != 0) {
    _dbModNet* mod_net = block->modnet_tbl_->getPtr(iterm->mnet_);

    for (auto callback : block->callbacks_) {
      callback->inDbITermPreDisconnectModNet(this);
    }

    debugPrint(iterm->getImpl()->getLogger(),
               utl::ODB,
               "DB_EDIT",
               1,
               "EDIT: disconnect {} from {}",
               iterm->getDebugName(),
               mod_net->getDebugName());

    if (block->journal_) {
      block->journal_->record(dbJournal::kDisconnectObject,
                              dbITermObj,
                              getId(),
                              // empty dbNet part, just the mod net being undone
                              0U,                  // no dbNet id
                              mod_net->getOID());  // the modnet
    }

    if (mod_net->iterms_ == getId()) {
      mod_net->iterms_ = iterm->next_modnet_iterm_;
      if (mod_net->iterms_ != 0) {
        _dbITerm* t = block->iterm_tbl_->getPtr(mod_net->iterms_);
        t->prev_modnet_iterm_ = 0;
      }
    } else {
      if (iterm->next_modnet_iterm_ != 0) {
        _dbITerm* next = block->iterm_tbl_->getPtr(iterm->next_modnet_iterm_);
        next->prev_modnet_iterm_ = iterm->prev_modnet_iterm_;
      }
      if (iterm->prev_modnet_iterm_ != 0) {
        _dbITerm* prev = block->iterm_tbl_->getPtr(iterm->prev_modnet_iterm_);
        prev->next_modnet_iterm_ = iterm->next_modnet_iterm_;
      }
    }

    iterm->next_modnet_iterm_ = 0;
    iterm->prev_modnet_iterm_ = 0;
    iterm->mnet_ = 0;
    mod_net->leafPinLeft();

    for (auto callback : block->callbacks_) {
      callback->inDbITermPostDisconnectModNet(
          this, reinterpret_cast<dbModNet*>(mod_net));
    }
  }
}

dbSigType dbITerm::getSigType() const
{
  _dbMTerm* mterm = impl(getMTerm());
  return dbSigType(mterm->flags_.sig_type);
}
dbIoType dbITerm::getIoType() const
{
  _dbMTerm* mterm = impl(getMTerm());
  return dbIoType(mterm->flags_.io_type);
}
bool dbITerm::isOutputSignal(bool io) const
{
  _dbMTerm* mterm = impl(getMTerm());
  dbSigType sType = dbSigType(mterm->flags_.sig_type);
  dbIoType ioType = dbIoType(mterm->flags_.io_type);

  if ((sType == dbSigType::GROUND) || (sType == dbSigType::POWER)) {
    return false;
  }

  if (ioType == dbIoType::OUTPUT) {
    return true;
  }

  if (io && (ioType == dbIoType::INOUT)) {
    return true;
  }

  return false;
}
bool dbITerm::isInputSignal(bool io) const
{
  _dbMTerm* mterm = impl(getMTerm());
  dbSigType sType = dbSigType(mterm->flags_.sig_type);
  dbIoType ioType = dbIoType(mterm->flags_.io_type);

  if ((sType == dbSigType::GROUND) || (sType == dbSigType::POWER)) {
    return false;
  }

  if (ioType == dbIoType::INPUT) {
    return true;
  }

  if (io && (ioType == dbIoType::INOUT)) {
    return true;
  }

  return false;
}

dbITerm* dbITerm::getITerm(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->iterm_tbl_->getPtr(oid));
}

Rect dbITerm::getBBox() const
{
  dbMTerm* term = getMTerm();
  Rect bbox = term->getBBox();
  if (bbox.isInverted()) {
    return bbox;
  }
  const odb::dbTransform inst_xfm = getInst()->getTransform();
  inst_xfm.apply(bbox);
  return bbox;
}

bool dbITerm::getAvgXY(int* x, int* y) const
{
  dbMTerm* mterm = getMTerm();
  int nn = 0;
  double xx = 0.0;
  double yy = 0.0;
  dbInst* inst = getInst();
  const dbTransform transform = inst->getTransform();

  for (dbMPin* mpin : mterm->getMPins()) {
    for (dbBox* box : mpin->getGeometry()) {
      Rect rect = box->getBox();
      transform.apply(rect);
      xx += rect.xMin() + rect.xMax();
      yy += rect.yMin() + rect.yMax();
      nn += 2;
    }
    for (dbPolygon* poly : mpin->getPolygonGeometry()) {
      if (!poly->getGeometry().empty()) {
        continue;
      }
      Rect rect = poly->getPolygon().getEnclosingRect();
      transform.apply(rect);
      xx += rect.xMin() + rect.xMax();
      yy += rect.yMin() + rect.yMax();
      nn += 2;
    }
  }
  if (!nn) {
    getImpl()->getLogger()->warn(
        utl::ODB,
        34,
        "Can not find physical location of iterm {}/{}",
        getInst()->getConstName(),
        getMTerm()->getConstName());
    return false;
  }
  xx /= nn;
  yy /= nn;
  *x = static_cast<int>(xx);
  *y = static_cast<int>(yy);
  return true;
}

uint32_t dbITerm::staVertexId() const
{
  const _dbITerm* iterm = impl(this);
  return iterm->sta_vertex_id_;
}

void dbITerm::staSetVertexId(uint32_t id)
{
  _dbITerm* iterm = impl(this);
  iterm->sta_vertex_id_ = id;
}

void dbITerm::setAccessPoint(dbMPin* pin, dbAccessPoint* ap)
{
  _dbITerm* iterm = impl(this);
  if (ap != nullptr) {
    iterm->makeAps()[pin->getImpl()->getOID()] = ap->getImpl()->getOID();
    _dbAccessPoint* _ap = impl(ap);
    auto& iterms = _ap->iterms_;
    auto pos = std::ranges::lower_bound(
        iterms, iterm->getOID(), {}, &dbId<_dbITerm>::id);
    iterms.insert(pos, iterm->getOID());
  } else if (_dbITerm::ApsMap* iterm_aps = iterm->aps()) {
    // An iterm without a map has no access point for any pin already.
    // Drop the old access point's back-reference, as clearPrefAccessPoints()
    // does.
    auto it = iterm_aps->find(pin->getImpl()->getOID());
    if (it != iterm_aps->end()) {
      _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
      std::erase(block->ap_tbl_->getPtr(it->second)->iterms_, iterm->getOID());
      iterm_aps->erase(it);
    }
    if (iterm_aps->empty()) {
      iterm->clearAps();
    }
  }

  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  for (auto callback : block->callbacks_) {
    callback->inDbITermPostSetAccessPoints(this);
  }
}

odb::PtrMap<dbMPin, std::vector<dbAccessPoint*>> dbITerm::getAccessPoints()
    const
{
  _dbBlock* block = impl(getBlock());
  auto mterm = getMTerm();
  uint32_t pin_access_idx = getInst()->getPinAccessIdx();
  odb::PtrMap<dbMPin, std::vector<dbAccessPoint*>> aps;
  for (auto mpin : mterm->getMPins()) {
    _dbMPin* pin = impl(mpin);
    if (pin->aps_.size() > pin_access_idx) {
      for (const auto& id : pin->aps_[pin_access_idx]) {
        aps[mpin].push_back(pub(block->ap_tbl_->getPtr(id)));
      }
    }
  }
  return aps;
}

std::vector<dbAccessPoint*> dbITerm::getPrefAccessPoints() const
{
  _dbBlock* block = impl(getBlock());
  const _dbITerm* iterm = impl(this);
  std::vector<std::pair<dbId<_dbMPin>, dbId<_dbAccessPoint>>> sorted_aps;

  if (const _dbITerm::ApsMap* iterm_aps = iterm->aps()) {
    for (auto& [pin_id, ap_id] : *iterm_aps) {
      if (ap_id.isValid()) {
        sorted_aps.emplace_back(pin_id, ap_id);
      }
    }
  }
  // sort to maintain iterator stability, and backwards compatibility with
  // std::map which used to be used to store aps.
  std::ranges::sort(
      sorted_aps,
      [](const std::pair<dbId<_dbMPin>, dbId<_dbAccessPoint>>& a,
         const std::pair<dbId<_dbMPin>, dbId<_dbAccessPoint>>& b) {
        return a.first < b.first;
      });

  std::vector<dbAccessPoint*> aps;
  aps.reserve(sorted_aps.size());
  for (auto& [pin_id, ap_id] : sorted_aps) {
    aps.push_back(pub(block->ap_tbl_->getPtr(ap_id)));
  }

  return aps;
}

void dbITerm::clearPrefAccessPoints()
{
  _dbITerm* iterm = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(iterm->getOwner());
  // Remove this iterm from each AP's back-reference list before clearing.
  if (const _dbITerm::ApsMap* iterm_aps = iterm->aps()) {
    for (const auto& [pin_id, ap_id] : *iterm_aps) {
      if (ap_id.isValid()) {
        auto* ap = block->ap_tbl_->getPtr(ap_id);
        std::erase(ap->iterms_, iterm->getOID());
      }
    }
  }
  iterm->clearAps();
}

std::vector<std::pair<dbTechLayer*, Rect>> dbITerm::getGeometries() const
{
  const dbTransform transform = getInst()->getTransform();

  std::vector<std::pair<dbTechLayer*, Rect>> geometries;
  for (dbMPin* mpin : getMTerm()->getMPins()) {
    for (dbBox* box : mpin->getGeometry()) {
      if (box->isVia()) {
        std::vector<dbShape> via_shapes;
        box->getViaBoxes(via_shapes);
        for (const dbShape& shape : via_shapes) {
          Rect rect = shape.getBox();
          transform.apply(rect);
          geometries.emplace_back(shape.getTechLayer(), rect);
        }
        continue;
      }
      Rect rect = box->getBox();
      transform.apply(rect);
      geometries.emplace_back(box->getTechLayer(), rect);
    }
  }

  return geometries;
}

void _dbITerm::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  if (const ApsMap* iterm_aps = aps()) {
    info.children["aps"].add(*iterm_aps);
  }
}

}  // namespace odb
