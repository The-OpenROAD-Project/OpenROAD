// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <tuple>

namespace fsv {

// Tables of type T built from `args`, shared process-wide while any user
// holds them and built on first use. The cache is a function-scope static,
// so OpenROAD instances in one process share it: that is safe because the
// tables are immutable and fully determined by their key, and the cache is
// locked.
template <typename T, typename... Args>
std::shared_ptr<const T> sharedTables(const Args... args)
{
  static std::mutex mutex;
  static std::map<std::tuple<Args...>, std::weak_ptr<const T>> cache;
  const std::lock_guard lock(mutex);
  std::weak_ptr<const T>& slot = cache[{args...}];
  std::shared_ptr<const T> tables = slot.lock();
  if (!tables) {
    tables = std::make_shared<const T>(args...);
    slot = tables;
  }
  return tables;
}

}  // namespace fsv
