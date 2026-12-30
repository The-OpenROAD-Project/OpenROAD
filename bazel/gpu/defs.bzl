# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Shared select() helpers for targets that participate in the opt-in
GPU build (--config=gpu). See bazel/gpu/system_gpu.bzl for the system CUDA
toolkit wrapper and bazel/gpu/copts.bzl for the CUDA compile flags.
"""

# For target_compatible_with: skip GPU-only targets on CPU builds.
GPU_ONLY = select({
    "//:gpu_cuda": [],
    "//conditions:default": ["@platforms//:incompatible"],
})

# Pin ENABLE_GPU=0 for tests comparing against CPU golden logs (GPU FFT is not bit-identical).
GPU_ENV_OFF = select({
    "//:gpu_cuda": {"ENABLE_GPU": "0"},
    "//conditions:default": {},
})
