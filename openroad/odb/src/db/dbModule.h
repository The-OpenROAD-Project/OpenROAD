// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>

#include "dbCore.h"
#include "dbVector.h"
#include "odb/dbId.h"
#include "odb/dbSet.h"
// User Code Begin Includes
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "dbHashTable.h"
#include "odb/PtrSetMap.h"
// User Code End Includes

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbInst;
class _dbModInst;
class _dbModNet;
class _dbModBTerm;
// User Code Begin Classes
class dbITerm;
class dbInst;
class dbModBTerm;
class dbModInst;
class dbModITerm;
class dbModNet;
class dbModule;
// User Code End Classes

class _dbModule : public _dbObject
{
 public:
  _dbModule(_dbDatabase*);

  ~_dbModule();

  bool operator==(const _dbModule& rhs) const;
  bool operator!=(const _dbModule& rhs) const { return !operator==(rhs); }
  bool operator<(const _dbModule& rhs) const;
  void collectMemInfo(MemInfo& info) const;
  // User Code Begin Methods

  void removeInst(dbInst* inst, bool notify = true);

  // Copy and uniquify a given module based on current instance
  using modBTMap = odb::PtrMap<dbModBTerm, dbModBTerm*>;
  using ITMap = odb::PtrMap<dbITerm, dbITerm*>;
  using MITMap = odb::PtrMap<dbModITerm, dbModITerm*>;
  // (old module, new module) pairs of a copied hierarchy, root first.
  using ModuleMap = std::vector<std::pair<dbModule*, dbModule*>>;

  static void copy(dbModule* old_module,
                   dbModule* new_module,
                   dbModInst* new_mod_inst,
                   modBTMap& mod_bt_map);

  static void copyModulePorts(dbModule* old_module,
                              dbModule* new_module,
                              modBTMap& mod_bt_map);
  static void copyModuleChildren(dbModule* old_module,
                                 dbModule* new_module,
                                 modBTMap& mod_bt_map,
                                 MITMap& mit_map,
                                 ModuleMap& module_map);
  static void copyModuleInsts(const ModuleMap& module_map,
                              dbModInst* new_mod_inst,
                              ITMap& it_map);
  static void copyModuleModNets(dbModule* old_module,
                                dbModule* new_module,
                                modBTMap& mod_bt_map,
                                ITMap& it_map,
                                MITMap& mit_map);
  static void copyModuleBoundaryIO(dbModule* old_module,
                                   dbModule* new_module,
                                   dbModInst* new_mod_inst);

  // The mod nets connected to mod_net through mod iterms and mod bterms,
  // mod_net first, inside root: mod_net's module or one above it.  Both
  // down into child module instances and back up out of them, e.g.,
  // through a feedthrough, but not up out of root.
  static std::vector<dbModNet*> connectedModNets(dbModNet* mod_net,
                                                 dbModule* root);

  // Copy module to child block for future use
  static bool copyToChildBlock(dbModule* module);
  static dbModule* copyToNewChildBlock(dbModule* module,
                                       const std::string& block_name);
  // User Code End Methods

  char* name_;
  dbId<_dbModule> next_entry_;
  dbId<_dbInst> insts_;
  dbId<_dbModInst> mod_inst_;
  dbId<_dbModInst> modinsts_;
  dbId<_dbModNet> modnets_;
  dbId<_dbModBTerm> modbterms_;

  // User Code Begin Fields
  // custom iterator for traversing ports
  // fast access
  std::unordered_map<std::string, dbId<_dbModInst>> modinst_hash_;
  std::unordered_map<std::string, dbId<_dbModBTerm>> modbterm_hash_;
  std::unordered_map<std::string, dbId<_dbModNet>> modnet_hash_;
  // User Code End Fields
};
dbIStream& operator>>(dbIStream& stream, _dbModule& obj);
dbOStream& operator<<(dbOStream& stream, const _dbModule& obj);

class dbModule;

template <>
struct dbImplType<dbModule>
{
  using type = _dbModule;
};

template <>
struct dbPublicType<_dbModule>
{
  using type = dbModule;
};

}  // namespace odb
   // Generator Code End Header
