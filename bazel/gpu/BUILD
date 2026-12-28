# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# Everything the opt-in GPU build adds: CUDA repository wiring and shared
# compile inputs here, the source-built Kokkos and KokkosFFT under kokkos/.

load(":system_gpu_test.bzl", "system_gpu_test_suite")

# Force included into every CUDA translation unit; see copts.bzl.
exports_files(["cuda_placement_new.h"])

system_gpu_test_suite(name = "system_gpu_test")
