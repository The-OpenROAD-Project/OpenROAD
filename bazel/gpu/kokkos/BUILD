# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@cuda_local//:defs.bzl", "CUDA_PATH")
load("@kokkos//:cuda_toolkit.bzl", "kokkos_cuda_toolkit")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load(":configure.bzl", "kokkos_fft_config")

# @fftw omits FFTW threads; host FFT plans must use Kokkos::Serial
# (see openroad/gpl/src/gpu/dct.cpp).
kokkos_fft_config(name = "kokkos_fft_config_hdr")

cc_library(
    name = "kokkos_fft_config",
    visibility = ["//visibility:public"],
    deps = [
        ":kokkos_fft_config_hdr",
        "@cuda_local//:cufft",
    ],
)

alias(
    name = "kokkos_fft",
    actual = "@kokkos_fft//:kokkos_fft",
    visibility = ["//visibility:public"],
)

kokkos_cuda_toolkit(
    name = "kokkos_cuda_toolkit",
    compiler_inputs = ["@cuda_local//:compiler_inputs"],
    copts = [
        "--cuda-path=" + CUDA_PATH,
        # CUDA 13 moved libcu++ headers (cuda/std/*) to include/cccl/; harmless on 12.x.
        "-isystem",
        CUDA_PATH + "/include/cccl",
        "-Wno-unknown-cuda-version",
        # Required by CUDA host headers with hermetic libc++ on x86_64.
        "-D_ALLOW_UNSUPPORTED_LIBCPP",
    ],
    runtime = "@cuda_local//:cudart",
    visibility = ["//visibility:public"],
)
