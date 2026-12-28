// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Optional observer for naming and structural correspondence events in a
// Module across Editor mutations, ModuleBuilder finishes, and rebuild passes.

#pragma once

#include <cstdint>

#include "syn/lir/Ids.h"

namespace syn::lir {

class IdRemap;

enum class NameKind : uint8_t
{
  kNet,
  kInstance,
};

// Null-by-default observer for tracking module edit and correspondence events.
class ModuleEditObserver
{
 public:
  ModuleEditObserver() = default;
  ModuleEditObserver(const ModuleEditObserver&) = delete;
  ModuleEditObserver& operator=(const ModuleEditObserver&) = delete;
  virtual ~ModuleEditObserver() = default;

  // Called when an object's net or instance name changes.
  virtual void onRename(ObjId obj,
                        NameKind kind,
                        NameId old_name,
                        NameId new_name);
  // Called when a net or register had two names and one of them disappears.
  // Example: buffer `w` of net `q` is bypassed. Then `survivor` is the driver
  // of `q`, `dropped_name` is "w", and `kept_name` is "q". `kept_name` is
  // invalid if `survivor` has no name, or is a register that keeps an instance
  // name derived from its net name. Not called if both names are equal. Bit
  // ranges are not compared.
  virtual void onAliasDropped(ObjId survivor,
                              NameId dropped_name,
                              NameId kept_name);
  // Called when `from` is replaced by `to` (e.g. Editor::replace(),
  // Editor::dissolveLoopPair(), or a pass folding a driver); low-level
  // Editor::transferFanouts() does not emit it automatically.
  virtual void onReplace(ObjId from, ObjId to);
  // Called when `obj` is removed from the module.
  virtual void onRemove(ObjId obj);
  // Called when instance `inst` is ungrouped/inlined.
  virtual void onUngroup(ObjId inst, NameId inst_name);
  // Called after compaction or rebuild remaps object IDs.
  virtual void onRemap(const IdRemap& remap);
};

}  // namespace syn::lir
