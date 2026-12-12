# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# Bazel-built Kokkos (unified host OpenMP/Serial + opt-in --config=gpu CUDA)
# and KokkosFFT (--config=gpu only). This package holds the BUILD overlays for
# the pinned source archives (BUILD.kokkos.bazel, BUILD.kokkos_fft.bazel,
# referenced from MODULE.bazel) and configure.bzl, which the overlays load to
# write the configuration headers their CMake builds would have generated.
# Default CPU builds resolve @kokkos to the host-only :kokkos_cpu target with
# zero CUDA/GPU dependencies.

exports_files(
    [
        "BUILD.kokkos.bazel",
        "BUILD.kokkos_fft.bazel",
    ],
    visibility = ["//visibility:public"],
)
