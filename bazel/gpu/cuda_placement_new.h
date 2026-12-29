// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Force-included host+device placement new/delete shim for Clang CUDA + libc++.
// libc++'s granular headers include <__new/placement_new_delete.h> directly,
// bypassing Clang's cuda_wrappers/new and leaving placement new/delete
// __host__-only (breaking Kokkos __host__ __device__ code).
// Suppressing that header without defining the four operators breaks <string>.
// Guarded by _LIBCPP_VERSION; on LLVM bumps, re-verify the guard macro and the
// <__cstddef/size_t.h> include. Drop once libc++ fixes it.

#include <__config>

#if !defined(_LIBCPP_VERSION) || _LIBCPP_VERSION < 220000 \
    || _LIBCPP_VERSION >= 240000
#error \
    "bazel/gpu/cuda_placement_new.h was verified against libc++ 22 and 23 only. Re-check it against this libc++'s <__new/placement_new_delete.h> and widen the version range."
#endif

#ifndef _LIBCPP___NEW_PLACEMENT_NEW_DELETE_H
#define _LIBCPP___NEW_PLACEMENT_NEW_DELETE_H

#include <__cstddef/size_t.h>

// Spelled as attributes rather than the __host__/__device__ macros: this
// header is force included before CUDA's host_defines.h has run.
#define OPENROAD_CUDA_HD __attribute__((host)) __attribute__((device))

[[nodiscard]] inline OPENROAD_CUDA_HD void* operator new(std::size_t,
                                                         void* p) noexcept
{
  return p;
}

[[nodiscard]] inline OPENROAD_CUDA_HD void* operator new[](std::size_t,
                                                           void* p) noexcept
{
  return p;
}

inline OPENROAD_CUDA_HD void operator delete(void*, void*) noexcept
{
}

inline OPENROAD_CUDA_HD void operator delete[](void*, void*) noexcept
{
}

#undef OPENROAD_CUDA_HD

#endif  // _LIBCPP___NEW_PLACEMENT_NEW_DELETE_H
