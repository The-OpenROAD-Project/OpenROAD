# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Compile flags for CUDA translation units in the opt-in GPU build.

The hermetic clang compiles these TUs in its native CUDA mode against the
system toolkit wrapped by @cuda_local; no separate device compiler or
ruleset is involved. See bazel/gpu/system_gpu.bzl.

FMT_USE_NONTYPE_TEMPLATE_ARGS=0 and BOOST_UNORDERED_DISABLE_NEON (aarch64) are
deliberately not defined: they work around nvcc front-end limitations (fmt's
consteval format strings, gcc's arm_neon.h) that clang's CUDA mode does not
have.
"""

load("@cuda_local//:defs.bzl", "CUDA_PATH")
load("@kokkos//:cuda_toolkit.bzl", "CUDA_ARCH_DEFINES")

CUDA_TOOLKIT_COPTS = [
    # Overrides .bazelrc "-xc++"; rule copts come after --cxxopt.
    "-xcuda",
    # Execroot-relative path so toolkit headers are declared inputs.
    "--cuda-path=" + CUDA_PATH,
    # CUDA 13 moved libcu++ headers (cuda/std/*) to include/cccl/; harmless on 12.x.
    "-isystem",
    CUDA_PATH + "/include/cccl",
    "-Wno-unknown-cuda-version",
    # Required by CUDA host headers with hermetic libc++ on x86_64.
    "-D_ALLOW_UNSUPPORTED_LIBCPP",
    # Restore empty-base optimization disabled by Boost.Core under Clang CUDA, so
    # embedded Boost containers have the same layout as in C++ TUs.
    "-DBOOST_DETAIL_EMPTY_VALUE_BASE",
]

_CUDA_ARCH_FLAG_ERROR = (
    "--config=gpu requires an explicit CUDA architecture: pass " +
    "--@kokkos//:cuda_arch=sm_<compute capability>. See " +
    "docs/user/Bazel.md, section \"GPU build\"."
)

CUDA_ARCH_COPTS = select(
    {
        Label("@kokkos//:cuda_" + arch): ["--cuda-gpu-arch=" + arch]
        for arch in CUDA_ARCH_DEFINES
    },
    no_match_error = _CUDA_ARCH_FLAG_ERROR,
)

CUDA_COPTS = CUDA_TOOLKIT_COPTS + CUDA_ARCH_COPTS + [
    # Disable device FMA for bit-stability (Clang CUDA defaults to fp-contract=fast).
    "-ffp-contract=off",
    # Provide __host__ __device__ placement new/delete for libc++ (requires additional_compiler_inputs).
    "-include",
    "$(location //bazel/gpu:cuda_placement_new.h)",
] + select({
    # Required by Kokkos OpenMP host headers, matching //openroad/gpl:gpl_impl.
    "@kokkos//:openmp": ["-fopenmp"],
    "//conditions:default": [],
})
