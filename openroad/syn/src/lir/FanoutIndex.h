// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Read-only fanout snapshot for a single Module.
//
// Maps each object to the live objects that read it as a fanin, in ascending
// ObjId order. If an object reads `id` in multiple fanin slots, it appears
// once per reading slot. Dead objects are skipped as readers (and in a
// well-formed module have no fanouts), and state pair links (kRegIn -> kRegOut,
// kLoopIn -> kLoopOut) are not fanins and are not indexed.
//
// Intended for non-mutating analyses; passes that edit the module should use
// Editor's incrementally maintained fanout queries instead. The index holds a
// reference to the module (which must outlive it) and becomes stale as soon as
// the module is edited (see isCurrent()).

#pragma once

#include <cstdint>
#include <iterator>
#include <span>
#include <vector>

#include "absl/base/attributes.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"

namespace syn::lir {

class FanoutIndex
{
 public:
  explicit FanoutIndex(const Module& module);
  FanoutIndex(FanoutIndex&&) noexcept = default;
  FanoutIndex(const FanoutIndex&) = delete;
  FanoutIndex& operator=(const FanoutIndex&) = delete;

  // Live objects reading `id`, in ascending ObjId order (one entry per reading
  // fanin slot). Asserts that isCurrent() holds and `id` is valid.
  std::span<const ObjId> fanouts(ObjId id) const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  int64_t numFanouts(ObjId id) const { return std::ssize(fanouts(id)); }
  // Total number of fanout entries across the module.
  int64_t numEntries() const { return std::ssize(objects_); }

  // True while the module's revision matches the revision this index was built
  // from; becomes false after any edit.
  bool isCurrent() const { return module_.revision() == revision_; }

 private:
  const Module& module_;
  const int64_t revision_;
  std::vector<ObjIndex> begin_;  // by object, plus a sentinel
  std::vector<ObjId> objects_;
};

}  // namespace syn::lir
