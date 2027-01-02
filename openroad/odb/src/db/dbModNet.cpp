// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbModNet.h"

#include <fmt/format.h>

#include <cstdlib>

#include "dbBlock.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbHashTable.hpp"  // IWYU pragma: keep
#include "dbITerm.h"
#include "dbJournal.h"
#include "dbModBTerm.h"
#include "dbModITerm.h"
#include "dbModInst.h"
#include "dbModule.h"
#include "dbTable.h"
#include "odb/db.h"
// User Code Begin Includes
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "boost/container/small_vector.hpp"
#include "dbBTerm.h"
#include "dbCommon.h"
#include "dbModuleModNetBTermItr.h"     // IWYU pragma: keep
#include "dbModuleModNetITermItr.h"     // IWYU pragma: keep
#include "dbModuleModNetModBTermItr.h"  // IWYU pragma: keep
#include "dbModuleModNetModITermItr.h"  // IWYU pragma: keep
#include "dbNet.h"
#include "odb/PtrSetMap.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/dbUtil.h"
#include "utl/Logger.h"
// User Code End Includes
namespace odb {
template class dbTable<_dbModNet>;

bool _dbModNet::operator==(const _dbModNet& rhs) const
{
  if (name_ != rhs.name_) {
    return false;
  }
  if (parent_ != rhs.parent_) {
    return false;
  }
  if (next_entry_ != rhs.next_entry_) {
    return false;
  }
  if (prev_entry_ != rhs.prev_entry_) {
    return false;
  }
  if (moditerms_ != rhs.moditerms_) {
    return false;
  }
  if (modbterms_ != rhs.modbterms_) {
    return false;
  }
  if (iterms_ != rhs.iterms_) {
    return false;
  }
  if (bterms_ != rhs.bterms_) {
    return false;
  }
  if (net_ != rhs.net_) {
    return false;
  }
  if (next_net_modnet_ != rhs.next_net_modnet_) {
    return false;
  }
  if (prev_net_modnet_ != rhs.prev_net_modnet_) {
    return false;
  }

  return true;
}

bool _dbModNet::operator<(const _dbModNet& rhs) const
{
  return true;
}

_dbModNet::_dbModNet(_dbDatabase* db)
{
  name_ = nullptr;
}

dbIStream& operator>>(dbIStream& stream, _dbModNet& obj)
{
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.name_;
  }
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.parent_;
  }
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.next_entry_;
  }
  if (obj.getDatabase()->isSchema(kSchemaHierPortRemoval)) {
    stream >> obj.prev_entry_;
  }
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.moditerms_;
  }
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.modbterms_;
  }
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.iterms_;
  }
  if (obj.getDatabase()->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.bterms_;
  }
  if (obj.getDatabase()->isSchema(kSchemaModNetFlatNet)) {
    stream >> obj.net_;
  }
  if (obj.getDatabase()->isSchema(kSchemaModNetFlatNet)) {
    stream >> obj.next_net_modnet_;
  }
  if (obj.getDatabase()->isSchema(kSchemaModNetFlatNet)) {
    stream >> obj.prev_net_modnet_;
  }
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbModNet& obj)
{
  stream << obj.name_;
  stream << obj.parent_;
  stream << obj.next_entry_;
  stream << obj.prev_entry_;
  stream << obj.moditerms_;
  stream << obj.modbterms_;
  stream << obj.iterms_;
  stream << obj.bterms_;
  stream << obj.net_;
  stream << obj.next_net_modnet_;
  stream << obj.prev_net_modnet_;
  return stream;
}

void _dbModNet::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  // User Code Begin collectMemInfo
  info.children["name"].add(name_);
  // User Code End collectMemInfo
}

_dbModNet::~_dbModNet()
{
  if (name_) {
    free(name_);
  }
}

////////////////////////////////////////////////////////////////////
//
// dbModNet - Methods
//
////////////////////////////////////////////////////////////////////

dbModule* dbModNet::getParent() const
{
  const _dbModNet* obj = reinterpret_cast<const _dbModNet*>(this);
  if (obj->parent_ == 0) {
    return nullptr;
  }
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  return reinterpret_cast<dbModule*>(par->module_tbl_->getPtr(obj->parent_));
}

// User Code Begin dbModNetPublicMethods

std::string dbModNet::getName() const
{
  const _dbModNet* obj = impl(this);
  return obj->name_;
}

const char* dbModNet::getConstName() const
{
  const _dbModNet* obj = impl(this);
  return obj->name_;
}

std::string dbModNet::getHierarchicalName() const
{
  dbModule* parent = getParent();
  if (parent == nullptr) {
    return getName();
  }

  dbBlock* block = parent->getOwner();
  if (parent == block->getTopModule()) {
    return getName();
  }

  return fmt::format("{}{}{}",
                     parent->getModInst()->getHierarchicalName(),
                     block->getHierarchyDelimiter(),
                     getName());
}

//
// Support for renaming hierarchical nets
//
void dbModNet::rename(const char* new_name)
{
  _dbModNet* obj = impl(this);
  if (strcmp(obj->name_, new_name) == 0) {
    return;
  }

  _dbBlock* block = static_cast<_dbBlock*>(obj->getOwner());

  if (getParent()->getModNet(new_name) != nullptr) {
    block->getLogger()->error(
        utl::ODB,
        495,
        "dbModNet::rename(): Found a duplicate dbModNet name '{}' in the "
        "module '{}'. Review the name creation logic.",
        new_name,
        getParent()->getName());
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: {}, rename to '{}'",
             obj->getDebugName(),
             new_name);

  if (block->journal_) {
    block->journal_->updateField(this, _dbModNet::kName, obj->name_, new_name);
  }

  _dbModule* parent = block->module_tbl_->getPtr(obj->parent_);
  parent->modnet_hash_.erase(obj->name_);
  free(obj->name_);
  obj->name_ = safe_strdup(new_name);
  parent->modnet_hash_[new_name] = obj->getOID();
}

void dbModNet::disconnectAllTerms()
{
  // Disconnect all terminals.
  // - The loops are structured this way to handle the modification of the dbSet
  // during iteration.
  while (!getITerms().empty()) {
    getITerms().begin()->disconnectDbModNet();
  }

  while (!getBTerms().empty()) {
    getBTerms().begin()->disconnectDbModNet();
  }

  while (!getModITerms().empty()) {
    getModITerms().begin()->disconnect();
  }

  while (!getModBTerms().empty()) {
    getModBTerms().begin()->disconnect();
  }
}

void dbModNet::dump() const
{
  utl::Logger* logger = getImpl()->getLogger();
  logger->report("--------------------------------------------------");
  logger->report("dbModNet: {} (id={})", getHierarchicalName(), getId());
  logger->report("  Parent Module: {} (id={})",
                 getParent()->getName(),
                 getParent()->getId());

  dbNet* related_net = findRelatedNet();
  if (related_net != nullptr) {
    logger->report("  Related dbNet: {} (id={})",
                   related_net->getName(),
                   related_net->getId());
  } else {
    logger->report("  Related dbNet: <null>");
  }

  logger->report("  ModITerms ({}):", getModITerms().size());
  for (dbModITerm* moditerm : getModITerms()) {
    // For dbModITerm, get types from child dbModBTerm
    dbModBTerm* child_modbterm = moditerm->getChildModBTerm();
    if (child_modbterm) {
      logger->report("    - {} ({}, {}, id={})",
                     child_modbterm->getHierarchicalName(),
                     child_modbterm->getSigType().getString(),
                     child_modbterm->getIoType().getString(),
                     moditerm->getId());
    } else {
      logger->report("    - {} (no child bterm, id={})",
                     moditerm->getName(),
                     moditerm->getId());
    }
  }

  logger->report("  ModBTerms ({}):", getModBTerms().size());
  for (dbModBTerm* term : getModBTerms()) {
    logger->report("    - {} ({}, {}, id={})",
                   term->getHierarchicalName(),
                   term->getSigType().getString(),
                   term->getIoType().getString(),
                   term->getId());
  }

  logger->report("  ITerms ({}):", getITerms().size());
  for (dbITerm* term : getITerms()) {
    logger->report("    - {} ({}, {}, id={})",
                   term->getName(),
                   term->getSigType().getString(),
                   term->getIoType().getString(),
                   term->getId());
  }

  logger->report("  BTerms ({}):", getBTerms().size());
  for (dbBTerm* term : getBTerms()) {
    logger->report("    - {} ({}, {}, id={})",
                   term->getName(),
                   term->getSigType().getString(),
                   term->getIoType().getString(),
                   term->getId());
  }
  logger->report("--------------------------------------------------");
}

dbModNet* dbModNet::getModNet(dbBlock* block, uint32_t id)
{
  _dbBlock* block_ = impl(block);
  _dbModNet* ret = block_->modnet_tbl_->getPtr(id);
  return pub(ret);
}

dbModNet* dbModNet::create(dbModule* parent_module, const char* base_name)
{
  _dbModule* parent = impl(parent_module);
  _dbBlock* block = static_cast<_dbBlock*>(parent->getOwner());

  if (parent_module->getModNet(base_name) != nullptr) {
    block->getLogger()->error(
        utl::ODB,
        492,
        "dbModNet::create(): Found a duplicate dbModNet name '{}' in the "
        "module '{}'. Review the name creation logic.",
        base_name,
        parent_module->getHierarchicalName());
  }

  // give illusion of scoping.
  _dbModNet* modnet = block->modnet_tbl_->create();
  // defaults
  modnet->name_ = safe_strdup(base_name);
  modnet->parent_ = parent->getOID();  // dbmodule
  modnet->next_entry_ = parent->modnets_;
  modnet->prev_entry_ = 0;
  if (parent->modnets_ != 0) {
    _dbModNet* new_next = block->modnet_tbl_->getPtr(parent->modnets_);
    new_next->prev_entry_ = modnet->getOID();
  }
  parent->modnets_ = modnet->getOID();
  parent->modnet_hash_[base_name] = modnet->getOID();

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: create {}",
             modnet->getDebugName());

  if (block->journal_) {
    block->journal_->record(dbJournal::kCreateObject,
                            dbModNetObj,
                            base_name,
                            modnet->getId(),
                            parent->getId());
  }

  for (auto cb : block->callbacks_) {
    cb->inDbModNetCreate(pub(modnet));
  }

  return pub(modnet);
}

dbModNet* dbModNet::create(dbModule* parent_module,
                           const char* base_name,
                           const dbNameUniquifyType& uniquify,
                           dbNet* corresponding_flat_net)
{
  dbBlock* block = parent_module->getOwner();
  std::string net_name = block->makeNewNetName(
      parent_module, base_name, uniquify, corresponding_flat_net);
  return create(parent_module, block->getBaseName(net_name.c_str()));
}

dbModNet* dbModNet::create(dbModule* parent_module, dbNet* flat_net)
{
  dbBlock* block = parent_module->getOwner();
  if (!flat_net->getITerms().empty() || !flat_net->getBTerms().empty()) {
    block->getImpl()->getLogger()->error(
        utl::ODB,
        581,
        "dbModNet::create(): flat net {} already has pins.",
        flat_net->getName());
  }
  if (impl(flat_net)->modnets_ != 0) {
    block->getImpl()->getLogger()->error(
        utl::ODB,
        582,
        "dbModNet::create(): flat net {} already has a hierarchical net.",
        flat_net->getName());
  }
  dbModNet* mod_net
      = create(parent_module, block->getBaseName(flat_net->getConstName()));
  impl(mod_net)->setNet(impl(flat_net));
  return mod_net;
}

void dbModNet::destroy(dbModNet* mod_net)
{
  _dbModNet* _modnet = impl(mod_net);
  _dbBlock* block = static_cast<_dbBlock*>(_modnet->getOwner());
  _dbModule* module = block->module_tbl_->getPtr(_modnet->parent_);

  mod_net->disconnectAllTerms();
  _modnet->setNet(nullptr);

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: delete {}",
             mod_net->getDebugName());

  // journalling
  if (block->journal_) {
    block->journal_->record(dbJournal::kDeleteObject,
                            dbModNetObj,
                            mod_net->getName(),
                            mod_net->getId(),
                            module->getId());
  }

  for (auto cb : block->callbacks_) {
    cb->inDbModNetDestroy(mod_net);
  }

  uint32_t prev = _modnet->prev_entry_;
  uint32_t next = _modnet->next_entry_;
  if (prev == 0) {
    module->modnets_ = next;
  } else {
    _dbModNet* prev_modnet = block->modnet_tbl_->getPtr(prev);
    prev_modnet->next_entry_ = next;
  }
  if (next != 0) {
    _dbModNet* next_modnet = block->modnet_tbl_->getPtr(next);
    next_modnet->prev_entry_ = prev;
  }
  _modnet->prev_entry_ = 0;
  _modnet->next_entry_ = 0;
  module->modnet_hash_.erase(mod_net->getName());
  block->modnet_tbl_->destroy(_modnet);
}

dbSet<dbModNet>::iterator dbModNet::destroy(dbSet<dbModNet>::iterator& itr)
{
  dbModNet* modnet = *itr;
  dbSet<dbModNet>::iterator next = ++itr;
  destroy(modnet);
  return next;
}

dbSet<dbModITerm> dbModNet::getModITerms() const
{
  const _dbModNet* _mod_net = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_mod_net->getOwner());
  return dbSet<dbModITerm>(_mod_net, _block->module_modnet_moditerm_itr_);
}

dbSet<dbModBTerm> dbModNet::getModBTerms() const
{
  const _dbModNet* _mod_net = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_mod_net->getOwner());
  return dbSet<dbModBTerm>(_mod_net, _block->module_modnet_modbterm_itr_);
}

dbSet<dbBTerm> dbModNet::getBTerms() const
{
  const _dbModNet* _mod_net = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_mod_net->getOwner());
  return dbSet<dbBTerm>(_mod_net, _block->module_modnet_bterm_itr_);
}

dbSet<dbITerm> dbModNet::getITerms() const
{
  const _dbModNet* _mod_net = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_mod_net->getOwner());
  return dbSet<dbITerm>(_mod_net, _block->module_modnet_iterm_itr_);
}

bool dbModNet::isConnectedToInputPort() const
{
  for (dbBTerm* bterm : getBTerms()) {
    if (bterm->getIoType() != dbIoType::OUTPUT) {
      return true;
    }
  }

  for (dbModBTerm* mod_bterm : getModBTerms()) {
    if (mod_bterm->getIoType() != dbIoType::OUTPUT) {
      return true;
    }
  }

  return false;
}

bool dbModNet::isConnectedToOutputPort() const
{
  for (dbBTerm* bterm : getBTerms()) {
    if (bterm->getIoType() != dbIoType::INPUT) {
      return true;
    }
  }

  for (dbModBTerm* mod_bterm : getModBTerms()) {
    if (mod_bterm->getIoType() != dbIoType::INPUT) {
      return true;
    }
  }

  return false;
}

unsigned dbModNet::connectionCount() const
{
  return (getITerms().size() + getBTerms().size() + getModITerms().size()
          + getModBTerms().size());
}

void _dbModNet::setNet(_dbNet* net)
{
  const uint32_t net_id = net == nullptr ? 0 : net->getOID();
  if (net_ == net_id) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  if (block->journal_) {
    block->journal_->updateField(
        pub(this), kNet, static_cast<uint32_t>(net_), net_id);
  }

  if (net_ != 0) {
    if (prev_net_modnet_ == 0) {
      block->net_tbl_->getPtr(net_)->modnets_ = next_net_modnet_;
    } else {
      block->modnet_tbl_->getPtr(prev_net_modnet_)->next_net_modnet_
          = next_net_modnet_;
    }
    if (next_net_modnet_ != 0) {
      block->modnet_tbl_->getPtr(next_net_modnet_)->prev_net_modnet_
          = prev_net_modnet_;
    }
  }

  net_ = net_id;
  prev_net_modnet_ = 0;
  next_net_modnet_ = 0;
  if (net != nullptr) {
    next_net_modnet_ = net->modnets_;
    if (next_net_modnet_ != 0) {
      block->modnet_tbl_->getPtr(next_net_modnet_)->prev_net_modnet_ = getOID();
    }
    net->modnets_ = getOID();
  }
}

namespace {

// Calls visit with each hierarchical net that a module pin or port ties to
// modnet: the net outside the module of a port, then the net inside the
// module of a pin.  Stops when visit returns true.
template <typename Visit>
void forEachTiedModNet(const _dbModNet* modnet, const Visit& visit)
{
  for (dbModBTerm* mod_bterm : pub(modnet)->getModBTerms()) {
    if (const dbModITerm* parent_iterm = mod_bterm->getParentModITerm()) {
      if (dbModNet* tied = parent_iterm->getModNet()) {
        if (visit(impl(tied))) {
          return;
        }
      }
    }
  }
  for (dbModITerm* mod_iterm : pub(modnet)->getModITerms()) {
    if (const dbModBTerm* child_bterm = mod_iterm->getChildModBTerm()) {
      if (dbModNet* tied = child_bterm->getModNet()) {
        if (visit(impl(tied))) {
          return;
        }
      }
    }
  }
}

}  // namespace

void _dbModNet::adoptNet(_dbNet* net)
{
  const uint32_t old_net = net_;
  if (old_net == net->getOID()) {
    return;
  }
  setNet(net);

  // A tied net with no leaf pin may have had its flat net through this net
  // only.  It then has none, and takes the new one below.
  if (old_net != 0) {
    boost::container::small_vector<_dbModNet*, 16> left_behind;
    forEachTiedModNet(this, [&](_dbModNet* tied) {
      if (tied->net_ == old_net && !tied->hasLeafPin()) {
        left_behind.push_back(tied);
      }
      return false;
    });
    for (_dbModNet* tied : left_behind) {
      tied->dropNetIfDetached();
    }
  }

  boost::container::small_vector<_dbModNet*, 16> modnets_to_visit{this};
  while (!modnets_to_visit.empty()) {
    const _dbModNet* modnet = modnets_to_visit.back();
    modnets_to_visit.pop_back();
    forEachTiedModNet(modnet, [&](_dbModNet* tied) {
      if (tied->net_ == 0) {
        tied->setNet(net);
        modnets_to_visit.push_back(tied);
      }
      return false;
    });
  }
}

void _dbModNet::leafPinLeft()
{
  if (!hasLeafPin()) {
    dropNetIfDetached();
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(getOwner());
  uint32_t first_pin_net = 0;
  if (iterms_ != 0) {
    first_pin_net = block->iterm_tbl_->getPtr(iterms_)->net_;
  }
  if (first_pin_net == 0 && bterms_ != 0) {
    first_pin_net = block->bterm_tbl_->getPtr(bterms_)->net_;
  }
  if (first_pin_net != 0 && first_pin_net != net_) {
    adoptNet(block->net_tbl_->getPtr(first_pin_net));
  }
}

void _dbModNet::dropNetIfDetached()
{
  if (net_ == 0 || hasLeafPin()) {
    return;
  }
  // The two nets are as dbModNet::create() makes them for a new flat net.
  if (moditerms_ == 0 && modbterms_ == 0) {
    const _dbBlock* block = static_cast<_dbBlock*>(getOwner());
    const _dbNet* net = block->net_tbl_->getPtr(net_);
    if (net->iterms_ == 0 && net->bterms_ == 0) {
      return;
    }
  }
  // This net and the nets with no leaf pin that it is tied to, straight or
  // through each other.  The search goes up the hierarchy first, where the
  // driver of a net with many module pins usually is.
  boost::container::small_vector<_dbModNet*, 16> group{this};
  std::unordered_set<const _dbModNet*> in_group{this};
  bool attached = false;
  for (size_t i = 0; i < group.size() && !attached; i++) {
    forEachTiedModNet(group[i], [&](_dbModNet* tied) {
      if (tied->net_ != net_) {
        return false;
      }
      if (tied->hasLeafPin()) {
        attached = true;
        return true;
      }
      if (in_group.insert(tied).second) {
        group.push_back(tied);
      }
      return false;
    });
  }
  if (!attached) {
    for (_dbModNet* modnet : group) {
      modnet->setNet(nullptr);
    }
  }
}

void _dbModNet::join(_dbModNet* modnet, _dbModNet* other)
{
  if (modnet->net_ == other->net_) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(modnet->getOwner());
  if (modnet->net_ == 0) {
    modnet->adoptNet(block->net_tbl_->getPtr(other->net_));
  } else if (other->net_ == 0) {
    other->adoptNet(block->net_tbl_->getPtr(modnet->net_));
  }
}

void _dbModNet::joinAcross(const _dbModITerm* mod_iterm,
                           const _dbModBTerm* mod_bterm)
{
  if (mod_iterm->mod_net_ == 0 || mod_bterm->modnet_ == 0) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(mod_iterm->getOwner());
  join(block->modnet_tbl_->getPtr(mod_iterm->mod_net_),
       block->modnet_tbl_->getPtr(mod_bterm->modnet_));
}

dbNet* dbModNet::findRelatedNet() const
{
  const _dbModNet* obj = impl(this);
  if (obj->net_ == 0) {
    return nullptr;
  }
  const _dbBlock* block = static_cast<const _dbBlock*>(obj->getOwner());
  return pub(block->net_tbl_->getPtr(obj->net_));
}

void dbModNet::checkSanityDrivers() const
{
  std::vector<std::string> drvr_info_list;
  dbUtil::findBTermDrivers(this, drvr_info_list);
  dbUtil::findITermDrivers(this, drvr_info_list);
  dbUtil::findModBTermDrivers(this, drvr_info_list);
  dbUtil::findModITermDrivers(this, drvr_info_list);

  dbUtil::checkNetSanity(this, drvr_info_list);
}

void dbModNet::checkSanity() const
{
  checkSanityDrivers();

  // Check name collision with flat nets
  checkSanityNameCollision();
}

dbNet* dbModNet::findNameCollision() const
{
  dbModule* module = getParent();
  dbBlock* block = module->getOwner();
  const char* name = getConstName();

  // Check if any flat net in this module scope has a base name
  // matching this ModNet's name without being associated.
  odb::PtrSet<dbNet> checked;
  for (dbInst* inst : module->getInsts()) {
    for (dbITerm* iterm : inst->getITerms()) {
      dbNet* net = iterm->getNet();
      if (net == nullptr || !checked.insert(net).second) {
        continue;
      }
      // Only check flat nets whose scope is this module
      if (net->findMainParentModule() != module) {
        continue;
      }
      const char* base_name = block->getBaseName(net->getConstName());
      if (std::string_view{base_name} != name) {
        continue;
      }
      // Check if this flat net is associated with this ModNet
      // by traversing the hierarchy.
      odb::PtrSet<dbModNet> related_modnets;
      net->findRelatedModNets(related_modnets);
      bool associated = false;
      for (dbModNet* mn : related_modnets) {
        if (mn == this) {
          associated = true;
          break;
        }
      }
      if (!associated) {
        // Suppress when this ModNet positively resolves to the same
        // flat net. When unresolvable (nullptr), suppress only if this
        // ModNet has connections -- likely a legitimate but unresolvable
        // hierarchical pairing. A disconnected orphan IS a collision.
        dbNet* my_related = findRelatedNet();
        if (my_related == net) {
          continue;
        }
        if (my_related == nullptr
            && (!getITerms().empty() || !getBTerms().empty()
                || !getModITerms().empty() || !getModBTerms().empty())) {
          continue;
        }
        return net;
      }
    }
  }
  return nullptr;
}

void dbModNet::checkSanityNameCollision() const
{
  dbNet* net = findNameCollision();
  if (net == nullptr) {
    return;
  }
  utl::Logger* logger = getImpl()->getLogger();
  logger->error(utl::ODB,
                494,
                "SanityCheck: ModNet '{}' in module '{}' has a name "
                "collision with flat net '{}'.",
                getHierarchicalName(),
                getParent()->getName(),
                net->getConstName());
}

void dbModNet::mergeModNet(dbModNet* in_modnet)
{
  _dbModNet* net = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(net->getOwner());

  for (auto callback : block->callbacks_) {
    callback->inDbModNetPreMerge(this, in_modnet);
  }

  // 1. Connect all terminals of in_modnet to this modnet.
  // - Create vectors for safe iteration, as connect() can invalidate iterators.
  auto iterms_set = in_modnet->getITerms();
  boost::container::small_vector<dbITerm*, 16> iterms(iterms_set.begin(),
                                                      iterms_set.end());
  for (dbITerm* iterm : iterms) {
    impl(iterm)->connectModNetOnly(impl(this));
  }

  auto bterms_set = in_modnet->getBTerms();
  boost::container::small_vector<dbBTerm*, 16> bterms(bterms_set.begin(),
                                                      bterms_set.end());
  for (dbBTerm* bterm : bterms) {
    impl(bterm)->connectModNetOnly(impl(this));
  }

  auto moditerms_set = in_modnet->getModITerms();
  boost::container::small_vector<dbModITerm*, 16> moditerms(
      moditerms_set.begin(), moditerms_set.end());
  for (dbModITerm* moditerm : moditerms) {
    moditerm->connect(this);
  }

  auto modbterms_set = in_modnet->getModBTerms();
  boost::container::small_vector<dbModBTerm*, 16> modbterms(
      modbterms_set.begin(), modbterms_set.end());
  for (dbModBTerm* modbterm : modbterms) {
    modbterm->connect(this);
  }

  // 2. Destroy in_modnet
  destroy(in_modnet);
}

void dbModNet::connectTermsOf(dbNet* in_net)
{
  _dbModNet* net = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(net->getOwner());

  for (auto callback : block->callbacks_) {
    callback->inDbModNetPreConnectTermsOf(this, in_net);
  }

  // Create vectors for safe iteration, as connect() can invalidate iterators.
  auto iterms_set = in_net->getITerms();
  boost::container::small_vector<dbITerm*, 16> iterms(iterms_set.begin(),
                                                      iterms_set.end());
  dbModule* modnet_parent = getParent();
  for (dbITerm* iterm : iterms) {
    // Only connect terminals that are in the same module as the modnet
    if (iterm->getInst()->getModule() == modnet_parent) {
      impl(iterm)->connectModNetOnly(impl(this));
    }
  }

  auto bterms_set = in_net->getBTerms();
  boost::container::small_vector<dbBTerm*, 16> bterms(bterms_set.begin(),
                                                      bterms_set.end());
  for (dbBTerm* bterm : bterms) {
    // Only connect terminals that are in the same module as the modnet
    // BTerms are considered to be in the top module of the block.
    if (bterm->getBlock()->getTopModule() == modnet_parent) {
      impl(bterm)->connectModNetOnly(impl(this));
    }
  }
}

bool dbModNet::isConnected(const dbNet* other) const
{
  dbNet* net = findRelatedNet();
  return (net == other);
}

bool dbModNet::isConnected(const dbModNet* other) const
{
  if (other == nullptr) {
    return false;
  }
  dbNet* net = findRelatedNet();
  dbNet* other_net = other->findRelatedNet();
  return (net == other_net);
}

std::vector<dbModNet*> dbModNet::getNextModNetsInFanin() const
{
  std::vector<dbModNet*> next_modnets;

  // 1. Upward: This module's input port -> parent's instance pin -> parent's
  // net
  for (dbModBTerm* modbterm : getModBTerms()) {
    if (modbterm->getIoType() != dbIoType::INPUT
        && modbterm->getIoType() != dbIoType::INOUT) {
      continue;
    }

    dbModITerm* parent_moditerm = modbterm->getParentModITerm();
    if (parent_moditerm == nullptr) {
      continue;
    }

    if (dbModNet* modnet = parent_moditerm->getModNet()) {
      next_modnets.push_back(modnet);
    }
  }

  // 2. Downward: Child's instance pin -> child's output port -> child's net
  for (dbModITerm* moditerm : getModITerms()) {
    dbModBTerm* child_modbterm = moditerm->getChildModBTerm();
    if (child_modbterm == nullptr) {
      continue;
    }

    if (child_modbterm->getIoType() != dbIoType::OUTPUT
        && child_modbterm->getIoType() != dbIoType::INOUT) {
      continue;
    }

    if (dbModNet* modnet = child_modbterm->getModNet()) {
      next_modnets.push_back(modnet);
    }
  }

  return next_modnets;
}

std::vector<dbModNet*> dbModNet::getNextModNetsInFanout() const
{
  std::vector<dbModNet*> next_modnets;

  // 1. Downward: This net -> child's instance pin -> child's input port ->
  // child's net
  for (dbModITerm* moditerm : getModITerms()) {
    dbModBTerm* child_modbterm = moditerm->getChildModBTerm();
    if (child_modbterm == nullptr) {
      continue;
    }

    // Child's INPUT bterm receives signal from this modnet (fanout)
    if (child_modbterm->getIoType() != dbIoType::INPUT
        && child_modbterm->getIoType() != dbIoType::INOUT) {
      continue;
    }

    if (dbModNet* modnet = child_modbterm->getModNet()) {
      next_modnets.push_back(modnet);
    }
  }

  // 2. Upward: This net -> current module's output port -> parent's instance
  // pin -> parent's net
  for (dbModBTerm* modbterm : getModBTerms()) {
    if (modbterm->getIoType() != dbIoType::OUTPUT
        && modbterm->getIoType() != dbIoType::INOUT) {
      continue;
    }

    dbModITerm* parent_moditerm = modbterm->getParentModITerm();
    if (parent_moditerm == nullptr) {
      continue;
    }

    if (dbModNet* modnet = parent_moditerm->getModNet()) {
      next_modnets.push_back(modnet);
    }
  }

  return next_modnets;
}

dbModNet* dbModNet::getFirstParentModNet() const
{
  for (dbModBTerm* mod_bterm : getModBTerms()) {
    if (dbModITerm* parent_iterm = mod_bterm->getParentModITerm()) {
      if (dbModNet* parent_net = parent_iterm->getModNet()) {
        return parent_net;
      }
    }
  }
  return nullptr;
}

dbModNet* dbModNet::findInHierarchy(
    const std::function<bool(dbModNet*)>& condition,
    dbHierSearchDir dir) const
{
  boost::container::small_vector<dbModNet*, 16> worklist;
  odb::PtrSet<dbModNet> visited;
  worklist.push_back(const_cast<dbModNet*>(this));
  visited.insert(const_cast<dbModNet*>(this));

  for (size_t i = 0; i < worklist.size(); ++i) {
    dbModNet* curr = worklist[i];

    // Return if the condition is met
    if (condition(curr)) {
      return curr;
    }

    std::vector<dbModNet*> next_nets = (dir == dbHierSearchDir::FANOUT)
                                           ? curr->getNextModNetsInFanout()
                                           : curr->getNextModNetsInFanin();
    for (dbModNet* next : next_nets) {
      if (visited.insert(next).second) {
        worklist.push_back(next);
      }
    }
  }

  return nullptr;
}

// User Code End dbModNetPublicMethods
}  // namespace odb
   // Generator Code End Cpp
