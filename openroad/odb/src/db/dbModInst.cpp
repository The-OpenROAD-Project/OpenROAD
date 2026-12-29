// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

// Generator Code Begin Cpp
#include <fmt/base.h>
#include <fmt/format.h>

#include <cstdlib>

#include "dbBlock.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbHashTable.hpp"  // IWYU pragma: keep
#include "dbJournal.h"
#include "dbModITerm.h"
#include "dbModInst.h"
#include "dbModule.h"
#include "dbTable.h"
#include "odb/db.h"
// User Code Begin Includes
#include <cstddef>
#include <cstdint>

#include "dbCommon.h"
#include "dbGroup.h"
#include "dbModBTerm.h"
#include "dbModNet.h"
#include "dbModuleModInstItr.h"
#include "dbModuleModInstModITermItr.h"  // IWYU pragma: keep
#include "dbSwapMasterSanityChecker.h"
#include "odb/PtrSetMap.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "utl/Logger.h"
// User Code End Includes
namespace odb {
template class dbTable<_dbModInst>;

bool _dbModInst::operator==(const _dbModInst& rhs) const
{
  if (name_ != rhs.name_) {
    return false;
  }
  if (next_entry_ != rhs.next_entry_) {
    return false;
  }
  if (parent_ != rhs.parent_) {
    return false;
  }
  if (module_next_ != rhs.module_next_) {
    return false;
  }
  if (master_ != rhs.master_) {
    return false;
  }
  if (group_next_ != rhs.group_next_) {
    return false;
  }
  if (group_ != rhs.group_) {
    return false;
  }
  if (moditerms_ != rhs.moditerms_) {
    return false;
  }

  return true;
}

bool _dbModInst::operator<(const _dbModInst& rhs) const
{
  // User Code Begin <
  if (strcmp(name_, rhs.name_) >= 0) {
    return false;  // NOLINT(readability-simplify-boolean-expr)
  }
  // User Code End <
  return true;
}

_dbModInst::_dbModInst(_dbDatabase* db)
{
  // User Code Begin Constructor
  name_ = nullptr;
  parent_ = 0;
  module_next_ = 0;
  moditerms_ = 0;
  master_ = 0;
  group_ = 0;
  group_next_ = 0;
  // User Code End Constructor
}

dbIStream& operator>>(dbIStream& stream, _dbModInst& obj)
{
  stream >> obj.name_;
  stream >> obj.next_entry_;
  stream >> obj.parent_;
  stream >> obj.module_next_;
  stream >> obj.master_;
  stream >> obj.group_next_;
  stream >> obj.group_;
  // User Code Begin >>
  dbBlock* block = static_cast<dbBlock*>(obj.getOwner());
  _dbDatabase* db_ = impl(block->getDataBase());
  if (db_->isSchema(kSchemaUpdateHierarchy)) {
    stream >> obj.moditerms_;
  }
  // User Code End >>
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbModInst& obj)
{
  stream << obj.name_;
  stream << obj.next_entry_;
  stream << obj.parent_;
  stream << obj.module_next_;
  stream << obj.master_;
  stream << obj.group_next_;
  stream << obj.group_;
  // User Code Begin <<
  stream << obj.moditerms_;
  // User Code End <<
  return stream;
}

void _dbModInst::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  // User Code Begin collectMemInfo
  info.children["name"].add(name_);
  info.children["moditerm_hash"].add(moditerm_hash_);
  // User Code End collectMemInfo
}

_dbModInst::~_dbModInst()
{
  if (name_) {
    free(name_);
  }
}

////////////////////////////////////////////////////////////////////
//
// dbModInst - Methods
//
////////////////////////////////////////////////////////////////////

const char* dbModInst::getName() const
{
  const _dbModInst* obj = reinterpret_cast<const _dbModInst*>(this);
  return obj->name_;
}

dbModule* dbModInst::getParent() const
{
  const _dbModInst* obj = reinterpret_cast<const _dbModInst*>(this);
  if (obj->parent_ == 0) {
    return nullptr;
  }
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  return reinterpret_cast<dbModule*>(par->module_tbl_->getPtr(obj->parent_));
}

dbModule* dbModInst::getMaster() const
{
  const _dbModInst* obj = reinterpret_cast<const _dbModInst*>(this);
  if (obj->master_ == 0) {
    return nullptr;
  }
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  return reinterpret_cast<dbModule*>(par->module_tbl_->getPtr(obj->master_));
}

dbGroup* dbModInst::getGroup() const
{
  const _dbModInst* obj = reinterpret_cast<const _dbModInst*>(this);
  if (obj->group_ == 0) {
    return nullptr;
  }
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  return reinterpret_cast<dbGroup*>(par->group_tbl_->getPtr(obj->group_));
}

// User Code Begin dbModInstPublicMethods
dbModInst* dbModInst::create(dbModule* parentModule,
                             dbModule* masterModule,
                             const char* name)
{
  _dbModule* module = impl(parentModule);
  _dbBlock* block = static_cast<_dbBlock*>(module->getOwner());
  _dbModule* master = impl(masterModule);

  if (master->mod_inst_ != 0) {
    return nullptr;
  }

  dbModInst* ret = nullptr;
  ret = pub(module)->findModInst(name);
  if (ret) {
    return nullptr;
  }

  _dbModInst* modinst = block->modinst_tbl_->create();

  if (block->journal_) {
    block->journal_->record(dbJournal::kCreateObject,
                            dbModInstObj,
                            name,
                            modinst->getId(),
                            module->getId(),
                            master->getId());
  }

  modinst->name_ = safe_strdup(name);
  modinst->master_ = master->getOID();
  modinst->parent_ = module->getOID();
  // push to head of list in block
  modinst->module_next_ = module->modinsts_;
  module->modinsts_ = modinst->getOID();
  master->mod_inst_ = modinst->getOID();
  module->modinst_hash_[modinst->name_] = modinst->getOID();

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: create {}",
             modinst->getDebugName());

  for (dbBlockCallBackObj* cb : block->callbacks_) {
    cb->inDbModInstCreate(pub(modinst));
  }

  return pub(modinst);
}

void dbModInst::destroy(dbModInst* modinst)
{
  _dbModInst* _modinst = impl(modinst);
  _dbBlock* _block = static_cast<_dbBlock*>(_modinst->getOwner());
  _dbModule* _module = impl(modinst->getParent());

  _dbModule* _master = impl(modinst->getMaster());

  // Note that we only destroy the module instance, not the module
  // itself

  dbSet<dbModITerm> moditerms = modinst->getModITerms();
  dbSet<dbModITerm>::iterator moditerm_itr;
  for (moditerm_itr = moditerms.begin(); moditerm_itr != moditerms.end();) {
    dbModITerm* moditerm = *moditerm_itr;
    // pins disconnected before deletion, so we restore pin before
    // trying to connect on journalling restore of modInst.
    moditerm->disconnect();
    moditerm_itr = dbModITerm::destroy(moditerm_itr);
  }

  // Before the destroy callback, so no receiver hears of a group change for a
  // modinst it was told is gone.  The journal still records the group.
  const dbId<_dbGroup> group = _modinst->group_;
  if (group) {
    modinst->getGroup()->removeModInst(modinst);
  }

  for (auto cb : _block->callbacks_) {
    cb->inDbModInstDestroy(modinst);
  }

  // This must be called after callbacks because they need _mod_inst
  _master->mod_inst_.clear();

  // unlink from parent start
  uint32_t id = _modinst->getOID();
  _dbModInst* prev = nullptr;
  uint32_t cur = _module->modinsts_;
  while (cur) {
    _dbModInst* c = _block->modinst_tbl_->getPtr(cur);
    if (cur == id) {
      if (prev == nullptr) {
        _module->modinsts_ = _modinst->module_next_;
      } else {
        prev->module_next_ = _modinst->module_next_;
      }
      break;
    }
    prev = c;
    cur = c->module_next_;
  }

  dbProperty::destroyProperties(_modinst);

  debugPrint(_block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             1,
             "EDIT: delete {}",
             modinst->getDebugName());

  // Assure that dbModInst obj is restored first by being journalled last.
  if (_block->journal_) {
    _block->journal_->record(dbJournal::kDeleteObject,
                             dbModInstObj,
                             modinst->getName(),
                             modinst->getId(),
                             _module->getId(),
                             _master->getId(),
                             group);
  }

  // unlink from parent end
  _dbModule* _parent = impl(modinst->getParent());
  _parent->modinst_hash_.erase(modinst->getName());
  _block->modinst_tbl_->destroy(_modinst);
}

dbSet<dbModInst>::iterator dbModInst::destroy(dbSet<dbModInst>::iterator& itr)
{
  dbModInst* modinst = *itr;
  dbSet<dbModInst>::iterator next = ++itr;
  destroy(modinst);
  return next;
}

dbSet<dbModITerm> dbModInst::getModITerms() const
{
  const _dbModInst* _mod_inst = impl(this);
  _dbBlock* _block = static_cast<_dbBlock*>(_mod_inst->getOwner());
  return dbSet<dbModITerm>(_mod_inst, _block->module_modinstmoditerm_itr_);
}

dbModInst* dbModInst::getModInst(dbBlock* block_, uint32_t dbid_)
{
  _dbBlock* block = impl(block_);
  return pub(block->modinst_tbl_->getPtr(dbid_));
}

std::string dbModInst::getHierarchicalName() const
{
  const _dbModInst* _obj = impl(this);
  dbBlock* block = static_cast<dbBlock*>(_obj->getOwner());
  const char* inst_name = getName();
  dbModule* parent = getParent();
  if (parent == block->getTopModule()) {
    return inst_name;
  }
  return fmt::format("{}{}{}",
                     parent->getModInst()->getHierarchicalName(),
                     block->getHierarchyDelimiter(),
                     inst_name);
}

dbModITerm* dbModInst::findModITerm(const char* name) const
{
  const _dbModInst* obj = impl(this);
  _dbBlock* par = static_cast<_dbBlock*>(obj->getOwner());
  auto it = obj->moditerm_hash_.find(name);
  if (it != obj->moditerm_hash_.end()) {
    auto db_id = (*it).second;
    return pub(par->moditerm_tbl_->getPtr(db_id));
  }
  return nullptr;
}

dbModNet* dbModInst::findHierNet(const char* base_name) const
{
  dbModule* master = getMaster();
  return master->getModNet(base_name);
}

dbNet* dbModInst::findFlatNet(const char* base_name) const
{
  dbModule* parent = getParent();
  if (parent) {
    dbBlock* block = parent->getOwner();
    fmt::memory_buffer full_name_buf;
    fmt::format_to(std::back_inserter(full_name_buf),
                   "{}{}{}",
                   getHierarchicalName(),
                   block->getHierarchyDelimiter(),
                   base_name);
    return block->findNet(full_name_buf.data());
  }
  return nullptr;
}

bool dbModInst::findNet(const char* base_name,
                        dbNet*& flat_net,
                        dbModNet*& hier_net) const
{
  flat_net = findFlatNet(base_name);
  hier_net = findHierNet(base_name);
  return (flat_net || hier_net);
}

void dbModInst::removeUnusedPortsAndPins()
{
  _dbModInst* obj = impl(this);
  utl::Logger* logger = obj->getLogger();
  debugPrint(logger,
             utl::ODB,
             "remove_unused_ports",
             1,
             "begin RemoveUnusedPortsAndPins for dbModInst '{}'",
             getName());

  dbModule* module = this->getMaster();

  // 1. Find ports without internal connections. This runs after every
  // hierarchical connection and nearly every port has an internal
  // connection, so the walk over all ports below runs only when there is
  // a candidate.
  std::vector<std::pair<dbModITerm*, dbModBTerm*>> candidates;
  for (dbModITerm* mod_iterm : getModITerms()) {
    dbModBTerm* mod_bterm = mod_iterm->getChildModBTerm();
    if (mod_bterm == nullptr) {
      mod_bterm = module->findModBTerm(mod_iterm->getName());
    }
    assert(mod_bterm != nullptr);

    // Check internal connectivity (inside the dbModule master).
    bool unused_in_module = true;
    if (dbModNet* int_net = mod_bterm->getModNet()) {
      bool has_int_mod_inst_connection = !int_net->getModITerms().empty();
      bool has_top_port_connection = !int_net->getBTerms().empty();
      bool has_int_inst_connection = !int_net->getITerms().empty();
      bool has_feedthrough_connection = int_net->getModBTerms().size() > 1;
      if (has_int_mod_inst_connection || has_top_port_connection
          || has_int_inst_connection || has_feedthrough_connection) {
        unused_in_module = false;
      }
    }

    if (unused_in_module) {
      candidates.emplace_back(mod_iterm, mod_bterm);
    }
  }

  // 2. Do not remove unused ports from a bus. dbSet<dbModBTerm> preserves
  // the insertion order, and a bus is laid out as
  //   mod_bterm (head element describing the size)
  //   mod_bterm[size-1], ..., mod_bterm[0] -- the bus elements
  // so a bus element is known only by its position after the head.
  odb::PtrSet<dbModITerm> kill_set;
  if (!candidates.empty()) {
    std::unordered_set<dbModBTerm*> candidate_bterms;
    for (const auto& [mod_iterm, mod_bterm] : candidates) {
      candidate_bterms.insert(mod_bterm);
    }
    std::unordered_set<dbModBTerm*> bus_candidates;
    int bus_ix = 0;
    for (dbModBTerm* mod_bterm : module->getModBTerms()) {
      bool in_bus = false;
      if (mod_bterm->isBusPort()) {
        bus_ix = mod_bterm->getBusPort()->getSize();
        in_bus = true;
      } else if (bus_ix != 0) {
        bus_ix--;
        in_bus = true;
      }
      if (in_bus && candidate_bterms.contains(mod_bterm)) {
        bus_candidates.insert(mod_bterm);
      }
    }
    for (const auto& [mod_iterm, mod_bterm] : candidates) {
      if (!bus_candidates.contains(mod_bterm)) {
        kill_set.insert(mod_iterm);
      }
    }
  }
  // 3. Remove unused ports in kill_set
  for (auto mod_iterm : kill_set) {
    dbModNet* moditerm_m_net = mod_iterm->getModNet();
    dbModBTerm* mod_bterm = module->findModBTerm(mod_iterm->getName());
    assert(mod_bterm != nullptr);

    dbModNet* modbterm_m_net = mod_bterm->getModNet();

    // Do the destruction in order for benefit of journaller
    // so we always have a dbModBTerm..
    // first destroy net, then dbModIterm, then dbModbterm.
    mod_iterm->disconnect();
    mod_bterm->disconnect();

    // First destroy the net
    if (moditerm_m_net && moditerm_m_net->getModITerms().empty()
        && moditerm_m_net->getModBTerms().empty()) {
      dbModNet::destroy(moditerm_m_net);
    }

    // Now destroy the iterm
    dbModITerm::destroy(mod_iterm);

    if (modbterm_m_net && modbterm_m_net->getModITerms().empty()
        && modbterm_m_net->getModBTerms().empty()) {
      dbModNet::destroy(modbterm_m_net);
    }

    // Finally the bterm
    dbModBTerm::destroy(mod_bterm);
  }

  debugPrint(
      logger,
      utl::ODB,
      "remove_unused_ports",
      1,
      "end RemoveUnusedPortsAndPins for dbModInst '{}', removed {} iterms",
      getName(),
      kill_set.size());
}

// debugPrint for replace_design level 1
#define debugRDPrint1(format_str, ...) \
  debugPrint(logger, utl::ODB, "replace_design", 1, format_str, ##__VA_ARGS__)
// debugPrint for replace_design level 2
#define debugRDPrint2(format_str, ...) \
  debugPrint(logger, utl::ODB, "replace_design", 2, format_str, ##__VA_ARGS__)

// Returns true if module is ancestor or is instantiated, directly or not,
// inside it.
static bool isWithin(const dbModule* module, const dbModule* ancestor)
{
  for (const dbModule* scope = module; scope != nullptr;
       scope = scope->getParentModule()) {
    if (scope == ancestor) {
      return true;
    }
  }
  return false;
}

// The first port of module in port_nets that reaches each mod net, through
// the mod nets of its children too: ports wired to each other inside module
// share it.  Each group of connected mod nets is walked once.
static odb::PtrMap<dbModNet, dbModBTerm*> portGroups(
    dbModule* module,
    const std::map<std::string, dbNet*>& port_nets)
{
  odb::PtrMap<dbModNet, dbModBTerm*> group_ports;
  for (dbModBTerm* port : module->getModBTerms()) {
    dbModNet* mod_net = port->getModNet();
    if (!port_nets.contains(port->getName()) || mod_net == nullptr
        || group_ports.contains(mod_net)) {
      continue;
    }
    for (dbModNet* connected : mod_net->getConnectedModNets(module)) {
      group_ports[connected] = port;
    }
  }
  return group_ports;
}

// The first port of port's group in group_ports, or null.
static dbModBTerm* groupPort(const odb::PtrMap<dbModNet, dbModBTerm*>& groups,
                             dbModBTerm* port)
{
  const auto group = groups.find(port->getModNet());
  return group == groups.end() ? nullptr : group->second;
}

// Errors if module wires the ports of inst differently than old_module does,
// as far as their nets outside (port_nets) show.  new_module_copy, not used
// yet, is destroyed first, so the design is unchanged.
static void checkPortWiring(dbModInst* inst,
                            dbModule* old_module,
                            dbModule* module,
                            const std::map<std::string, dbNet*>& port_nets,
                            dbModule* new_module_copy,
                            utl::Logger* logger)
{
  // Known limitation: ports that module connects to each other, e.g.,
  // through a feedthrough, must be on one net outside; their nets are not
  // merged.
  // TODO: merge the nets, as buffer removal does.
  const odb::PtrMap<dbModNet, dbModBTerm*> groups
      = portGroups(module, port_nets);
  for (dbModBTerm* port : module->getModBTerms()) {
    const auto port_net = port_nets.find(port->getName());
    dbModBTerm* first = groupPort(groups, port);
    if (port_net == port_nets.end() || first == nullptr || first == port) {
      continue;
    }
    dbNet* first_net = port_nets.at(first->getName());
    if (first_net != port_net->second) {
      dbModule::destroy(new_module_copy);
      logger->error(utl::ODB,
                    580,
                    "Instance {} cannot be replaced with module {} because "
                    "that module connects its ports {} and {}, which are on "
                    "different nets {} and {}.",
                    inst->getHierarchicalName(),
                    module->getName(),
                    first->getName(),
                    port->getName(),
                    first_net->getName(),
                    port_net->second->getName());
    }
  }

  // Known limitation: ports that old_module connects to each other are on
  // one net outside.  Unless they are all inputs, module must connect them
  // too, or that net would be driven from more than one of them.  Each port
  // is compared with the first port of its group in old_module.
  // TODO: split the net instead.
  const odb::PtrMap<dbModNet, dbModBTerm*> old_groups
      = portGroups(old_module, port_nets);
  for (dbModBTerm* old_port : old_module->getModBTerms()) {
    dbModBTerm* old_first = groupPort(old_groups, old_port);
    if (!port_nets.contains(old_port->getName()) || old_first == nullptr
        || old_first == old_port) {
      continue;
    }
    dbModBTerm* first = module->findModBTerm(old_first->getName());
    dbModBTerm* port = module->findModBTerm(old_port->getName());
    const bool joined = groupPort(groups, first) != nullptr
                        && groupPort(groups, first) == groupPort(groups, port);
    const bool inputs = first->getIoType() == dbIoType::INPUT
                        && port->getIoType() == dbIoType::INPUT;
    if (!joined && !inputs) {
      dbModule::destroy(new_module_copy);
      logger->error(utl::ODB,
                    581,
                    "Instance {} cannot be replaced with module {} because "
                    "its module {} connects ports {} and {}, which that "
                    "module keeps apart.",
                    inst->getHierarchicalName(),
                    module->getName(),
                    old_module->getName(),
                    first->getName(),
                    port->getName());
    }
  }
}

// Swap one hierarchical module with another one.
// Either module may have child module instances; they are copied along.
// Newly instantiated modules are uniquified.
dbModInst* dbModInst::swapMaster(dbModule* module)
{
  dbModule* old_module = getMaster();
  utl::Logger* logger = getImpl()->getLogger();

  // Helper to remove dangling nets from a block
  auto removeDanglingNets = [](dbBlock* block, utl::Logger* logger) {
    std::vector<dbNet*> nets_to_delete;
    for (dbNet* net : block->getNets()) {
      if (net->getITerms().empty() && net->getBTerms().empty()
          && !net->isSpecial()) {
        nets_to_delete.emplace_back(net);
      } else {
        debugRDPrint2("  retained net {} with {} iterms and {} bterms",
                      net->getName(),
                      net->getITerms().size(),
                      net->getBTerms().size());
      }
    }
    for (dbNet* net : nets_to_delete) {
      debugRDPrint2("  deleted dangling net {}", net->getName());
      dbNet::destroy(net);
    }
  };

  // 1. Check if swap is allowed
  if (!old_module->canSwapWith(module)) {
    return nullptr;
  }
  // The new module would have to contain a copy of itself.
  if (isWithin(getParent(), module)) {
    logger->error(utl::ODB,
                  571,
                  "Instance {} cannot be replaced with module {} because the "
                  "instance is inside that module.",
                  getHierarchicalName(),
                  module->getName());
  }
  // Swapping in a backup that lacks its children would drop them.
  if (dbBoolProperty::find(module, _dbModule::kChildrenDroppedProperty)) {
    logger->error(utl::ODB,
                  579,
                  "Instance {} cannot be replaced with module {} because that "
                  "module is a backup without its child module instances.",
                  getHierarchicalName(),
                  module->getName());
  }
  // The new module is destroyed with the old one before it is copied.
  if (isWithin(module, old_module)) {
    logger->error(utl::ODB,
                  572,
                  "Instance {} cannot be replaced with module {} because that "
                  "module is inside the instance.",
                  getHierarchicalName(),
                  module->getName());
  }

  // Write out the design before replacement for debugging
  if (logger->debugCheck(utl::ODB, "replace_design", 1)) {
    std::ofstream outfile("before_replace_top.txt");
    getMaster()->getOwner()->debugPrintContent(outfile);
    for (dbBlock* child_block : getMaster()->getOwner()->getChildren()) {
      std::string filename
          = "before_replace_" + child_block->getName() + ".txt";
      std::ofstream outfile(filename);
      child_block->debugPrintContent(outfile);
    }
  }

  // 2. Create a uniquified copy of module and its ports
  _dbModule::modBTMap mod_bt_map;
  dbModule* new_module_copy = dbModule::makeUniqueDbModule(
      module->getName(), this->getName(), getMaster()->getOwner());
  if (new_module_copy) {
    // Copy module ports from module to new_module_copy.
    // - This allows dbModITerms to be connected to dbModBTerms when they are
    //   created later.
    _dbModule::copyModulePorts(module, new_module_copy, mod_bt_map);
    debugRDPrint1("Created uniquified module {} in block {}",
                  new_module_copy->getName(),
                  new_module_copy->getOwner()->getName());
  } else {
    logger->error(
        utl::ODB, 455, "Unique module {} cannot be created", module->getName());
    return nullptr;
  }

  // 3. Save mod nets and mod iterms
  // - Because creating a new mod inst doesn't create them automatically.
  std::string new_name = this->getName();
  dbModule* parent = this->getParent();
  std::map<std::string, dbModNet*> name_mod_net_map;
  for (dbModITerm* old_mod_iterm : this->getModITerms()) {
    dbModNet* old_mod_net = old_mod_iterm->getModNet();
    name_mod_net_map[old_mod_iterm->getName()] = old_mod_net;
  }

  // 4. Build a map (key: modBTerm_name, value: dbNet)
  // - To store modBTerm-dbNet connectivity before old module is deleted.
  debugRDPrint1("Build a map(modBTerm_name:dbNet) with old module '{}'",
                old_module->getName());
  std::map<std::string, dbNet*> modbterm_name_flat_net_map;
  for (dbModBTerm* old_modbterm : old_module->getModBTerms()) {
    dbModITerm* old_mod_iterm = old_modbterm->getParentModITerm();
    if (old_mod_iterm == nullptr) {
      debugRDPrint2("  modBTerm '{}' does not have a corresponding modITerm.",
                    old_modbterm->getName());
      continue;
    }

    // Get the external mod net connected to the mod iterm
    dbModNet* ext_mod_net = old_mod_iterm->getModNet();
    if (ext_mod_net == nullptr) {
      continue;
    }

    debugRDPrint1("  modBTerm '{}' connects to mod net '{}'",
                  old_modbterm->getName(),
                  ext_mod_net->getName());

    // Find the flat net connected to old_mod_net
    dbNet* flat_net = ext_mod_net->findRelatedNet();
    if (flat_net == nullptr) {
      debugRDPrint2(
          "  ERROR: modBTerm '{}' connects to mod net '{}' that does not "
          "have a flat net.",
          old_modbterm->getName(),
          ext_mod_net->getName());
      continue;
    }

    // If the flat net has external connection (external instance or BTerm),
    // it should be inserted into modbterm_name_flat_net_map.
    bool has_external_connection = (!flat_net->getBTerms().empty());
    if (!has_external_connection) {
      for (dbITerm* iterm : flat_net->getITerms()) {
        if (!old_module->containsDbInst(iterm->getInst())) {
          has_external_connection = true;
          break;
        }
      }
    }

    // Store the mapping if there is external connection
    if (has_external_connection) {
      modbterm_name_flat_net_map[old_modbterm->getName()] = flat_net;
      debugRDPrint2("  insert on map[modBTerm '{}'] = flat net '{}'",
                    old_modbterm->getName(),
                    flat_net->getName());
      if (logger->debugCheck(utl::ODB, "replace_design", 3)) {
        flat_net->dump();
      }
    }
  }

  checkPortWiring(this,
                  old_module,
                  module,
                  modbterm_name_flat_net_map,
                  new_module_copy,
                  logger);

  // 5. Delete current mod inst
  dbModInst::destroy(this);

  // 6. Create a new mod inst of new_module_copy
  dbModInst* new_mod_inst
      = dbModInst::create(parent, new_module_copy, new_name.c_str());
  if (!new_mod_inst) {
    logger->error(utl::ODB, 471, "Mod instance {} cannot be created", new_name);
    return nullptr;
  }

  // 7. Create mod iterms and connect to old mod nets
  for (const auto& [name, old_mod_net] : name_mod_net_map) {
    // Find the corresponding ModBTerm in the new master module
    dbModBTerm* new_mod_bterm = new_module_copy->findModBTerm(name.c_str());
    assert(new_mod_bterm != nullptr);
    dbModITerm* new_mod_iterm
        = dbModITerm::create(new_mod_inst, name.c_str(), new_mod_bterm);
    if (new_mod_iterm && old_mod_net) {
      new_mod_iterm->connect(old_mod_net);
    }
  }
  debugRDPrint1("New mod inst has {} mod iterms",
                new_mod_inst->getModITerms().size());

  // 8. Backup old dbModule to child block
  _dbModule::copyToChildBlock(old_module);
  debugRDPrint1("Copied old module {} to a child block", old_module->getName());

  // 9. Delete the old dbModule and the modules below it, parents first
  // - Deleting a module deletes its child mod insts, which a child module
  //   must have lost before it can be deleted.
  // - A module has at most one mod inst, so no module is collected twice.
  std::vector<dbModule*> old_child_modules;
  for (dbModInst* child : old_module->getModInsts()) {
    old_child_modules.push_back(child->getMaster());
  }
  for (size_t i = 0; i < old_child_modules.size(); ++i) {
    for (dbModInst* child : old_child_modules[i]->getModInsts()) {
      old_child_modules.push_back(child->getMaster());
    }
  }
  dbModule::destroy(old_module);
  for (dbModule* child : old_child_modules) {
    dbModule::destroy(child);
  }

  // 10. Remove dangling internal nets of the old module
  // - Note that internal nets of old module belongs to parent block.
  //   So they should be removed from parent block explicitly.
  removeDanglingNets(parent->getOwner(), logger);

  // 11. Deep copy contents of new_module to new_module_copy
  // - This will create internal nets and instances under new_module_copy
  // - But nets crossing the module boundary are not connected yet.
  _dbModule::copy(module, new_module_copy, new_mod_inst, mod_bt_map);
  if (logger->debugCheck(utl::ODB, "replace_design", 2)) {
    for (dbInst* inst : new_module_copy->getInsts()) {
      logger->report("new_module_copy {} instance {} has the following iterms:",
                     new_module_copy->getName(),
                     inst->getName());
      for (dbITerm* iterm : inst->getITerms()) {
        logger->report("  iterm {}", iterm->getName());
      }
    }
  }

  // 12. Connect nets crossing the hierarchical boundary
  // - Through the mod nets of child modules, to every iterm a port reaches,
  //   also back up out of a child, e.g., through a feedthrough.
  debugRDPrint1("Connecting nets that span module boundary");
  for (const auto& [bterm_name, flat_net] : modbterm_name_flat_net_map) {
    debugRDPrint1("  map_entry[modBTermName '{}'] = flat net '{}'",
                  bterm_name,
                  flat_net->getName());

    dbModBTerm* new_modbterm
        = new_module_copy->findModBTerm(bterm_name.c_str());
    if (new_modbterm == nullptr) {
      logger->error(utl::ODB,
                    466,
                    "modBTerm '{}' is not found in copied module '{}'",
                    bterm_name,
                    new_module_copy->getName());
      return nullptr;
    }
    dbModNet* new_mod_net = new_modbterm->getModNet();
    debugRDPrint1("  patching flat net '{}' to new mod net '{}'",
                  flat_net->getName(),
                  new_mod_net ? new_mod_net->getName() : "<none>");
    if (new_mod_net == nullptr) {
      continue;
    }

    // Connect flat net to the iterms of new mod net and of the mod nets of
    // child modules it reaches, each with the mod net it connects through.
    // Copied to a vector because disconnect/connect can change the dbSet
    // while iterating.
    std::vector<std::pair<dbITerm*, dbModNet*>> new_iterms;
    for (dbModNet* mod_net :
         new_mod_net->getConnectedModNets(new_module_copy)) {
      for (dbITerm* iterm : mod_net->getITerms()) {
        new_iterms.emplace_back(iterm, mod_net);
      }
    }
    if (new_iterms.empty()) {
      debugRDPrint1("    new modnet '{}' has no iterms",
                    new_mod_net->getName());
      continue;
    }

    // All are disconnected before any is connected: an iterm still on a mod
    // net is reached through the hierarchy when another iterm connects, and
    // timing would get a second wire edge to it when it is connected itself.
    for (const auto& [new_iterm, mod_net] : new_iterms) {
      // e.g., the new_iterm on the new module might be connected to a new
      // modnet that is created when the new module is cloned.
      new_iterm->disconnect();  // Disconnect both flat/hier nets on new_iterm
      debugRDPrint1("    disconnected all conns from iterm {}",
                    new_iterm->getName());
    }
    for (const auto& [new_iterm, mod_net] : new_iterms) {
      new_iterm->connect(flat_net, mod_net);
      debugRDPrint1(
          "    connected iterm '{}' to flat net '{}' and hier net '{}'",
          new_iterm->getName(),
          flat_net->getName(),
          mod_net->getName());
    }
  }

  // 13. Final clean up
  removeDanglingNets(parent->getOwner(), logger);

  // Write out the design after replacement for debugging
  if (logger->debugCheck(utl::ODB, "replace_design", 1)) {
    std::ofstream outfile("after_replace_top.txt");
    new_mod_inst->getMaster()->getOwner()->debugPrintContent(outfile);
    for (dbBlock* child_block : parent->getOwner()->getChildren()) {
      std::string filename = "after_replace_" + child_block->getName() + ".txt";
      std::ofstream outfile(filename);
      child_block->debugPrintContent(outfile);
    }
  }

  if (logger->debugCheck(utl::ODB, "replace_design_check_sanity", 1)) {
    dbSwapMasterSanityChecker checker(new_mod_inst, module, logger);
    checker.run();
  }

  return new_mod_inst;
}

bool dbModInst::containsDbInst(dbInst* inst) const
{
  dbModule* master = getMaster();
  if (master == nullptr) {
    return false;
  }

  // Check direct child dbInsts
  for (dbInst* child_inst : master->getInsts()) {
    if (child_inst == inst) {
      return true;
    }
  }

  // Recursively check child dbModInsts
  for (dbModInst* child_mod_inst : master->getModInsts()) {
    if (child_mod_inst->containsDbInst(inst)) {
      return true;
    }
  }

  return false;
}

bool dbModInst::containsDbModInst(dbModInst* mod_inst) const
{
  dbModule* master = getMaster();
  if (master == nullptr) {
    return false;
  }

  // Recursively check child dbModInsts
  for (dbModInst* child_mod_inst : master->getModInsts()) {
    if (child_mod_inst == mod_inst
        || child_mod_inst->containsDbModInst(mod_inst)) {
      return true;
    }
  }

  return false;
}

// User Code End dbModInstPublicMethods
}  // namespace odb
// Generator Code End Cpp
