// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/ModuleEditObserver.h"

#include "syn/lir/Ids.h"

namespace syn::lir {

void ModuleEditObserver::onRename(ObjId obj,
                                  NameKind kind,
                                  NameId old_name,
                                  NameId new_name)
{
  (void) obj;
  (void) kind;
  (void) old_name;
  (void) new_name;
}

void ModuleEditObserver::onAliasDropped(ObjId survivor,
                                        NameId dropped_name,
                                        NameId kept_name)
{
  (void) survivor;
  (void) dropped_name;
  (void) kept_name;
}

void ModuleEditObserver::onReplace(ObjId from, ObjId to)
{
  (void) from;
  (void) to;
}

void ModuleEditObserver::onRemove(ObjId obj)
{
  (void) obj;
}

void ModuleEditObserver::onUngroup(ObjId inst, NameId inst_name)
{
  (void) inst;
  (void) inst_name;
}

void ModuleEditObserver::onRemap(const IdRemap& remap)
{
  (void) remap;
}

}  // namespace syn::lir
