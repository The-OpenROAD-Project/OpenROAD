// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/FanoutIndex.h"

#include <cassert>
#include <cstddef>
#include <span>
#include <vector>

#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"

namespace syn::lir {

namespace {

// The fanins of `id`, or none if `id` is dead.
std::span<const ObjId> readFanins(const Module& m, ObjId id)
{
  return m.isDead(id) ? std::span<const ObjId>() : m.fanins(id);
}

}  // namespace

FanoutIndex::FanoutIndex(const Module& module)
    : module_(module), revision_(module.revision())
{
  const size_t n = module.size();
  begin_.assign(n + 1, 0);
  for (const ObjId id : module.objects()) {
    for (const ObjId fanin : readFanins(module, id)) {
      if (module.isValid(fanin)) {
        ++begin_[fanin.value() + 1];
      }
    }
  }
  for (size_t i = 1; i <= n; ++i) {
    begin_[i] += begin_[i - 1];
  }
  objects_.resize(begin_[n]);
  // Scatter readers using begin_ in place as the write cursor: each begin_[v]
  // advances to the original begin_[v + 1], then shifting right restores it.
  for (const ObjId id : module.objects()) {
    for (const ObjId fanin : readFanins(module, id)) {
      if (module.isValid(fanin)) {
        objects_[begin_[fanin.value()]++] = id;
      }
    }
  }
  for (size_t i = n; i > 0; --i) {
    begin_[i] = begin_[i - 1];
  }
  begin_[0] = 0;
}

std::span<const ObjId> FanoutIndex::fanouts(ObjId id) const
{
  assert(isCurrent() && "FanoutIndex used after the module was edited");
  assert(module_.isValid(id));
  return std::span<const ObjId>(objects_.data() + begin_[id.value()],
                                begin_[id.value() + 1] - begin_[id.value()]);
}

}  // namespace syn::lir
