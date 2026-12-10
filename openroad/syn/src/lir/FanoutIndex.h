// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// A read-only fanout index of one Module: for each object, the objects that
// read it, in id order, once per reading fanin. For analyses that do not
// edit; passes that edit use Editor's fanout queries. The index is only
// valid for the module revision it was built from. Dead objects have no
// fanouts and read nothing.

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

  // The objects reading `id`, in id order.
  std::span<const ObjId> fanouts(ObjId id) const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  int64_t numFanouts(ObjId id) const { return std::ssize(fanouts(id)); }
  // Fanout entries in the index.
  int64_t numEntries() const { return std::ssize(objects_); }

  // False once the module has been edited.
  bool isCurrent() const { return module_.revision() == revision_; }

 private:
  const Module& module_;
  const int64_t revision_;
  std::vector<ObjIndex> begin_;  // by object, plus a sentinel
  std::vector<ObjId> objects_;
};

}  // namespace syn::lir
