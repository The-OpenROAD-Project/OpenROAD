// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#pragma once

#include <cstdlib>
#include <cstring>
#include <new>

namespace odb {

template <typename T>
inline unsigned int flagsToUInt(T* obj)
{
  // Safe type punning
  static_assert(sizeof(obj->flags_) == 4, "flags size != 4");
  unsigned int i;
  std::memcpy(&i, &obj->flags_, sizeof(obj->flags_));
  return i;
}

inline void* safe_malloc(const size_t size)
{
  void* p = std::malloc(size);
  if (p == nullptr) {
    throw std::bad_alloc();
  }
  return p;
}

// Like strdup(), but throws std::bad_alloc on failure.  Free with free().
inline char* safe_strdup(const char* s)
{
  const size_t size = std::strlen(s) + 1;
  char* p = static_cast<char*>(safe_malloc(size));
  std::memcpy(p, s, size);
  return p;
}

}  // namespace odb
