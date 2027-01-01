# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//bazel/gpu:copts.bzl", "CUDA_COPTS")
load("//bazel/gpu:defs.bzl", "GPU_ONLY")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "gpl_private_hdrs",
    hdrs = [
        "src/fft.h",
        "src/fftBackend.h",
        "src/nesterovBase.h",
        "src/nesterovPlace.h",
        "src/placerBase.h",
        "src/point.h",
        "src/routeBase.h",
    ],
    includes = ["src"],
    visibility = [
        "//openroad/gpl/test:__pkg__",
        "//visibility:private",
    ],
    deps = [
        "//bazel/kokkos",
        # TODO: Uses headers provided by :gpl, but depending on it is cyclic.
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.random",
        "@boost.unordered",
    ],
)

# Kokkos/CUDA device TUs (plus fft.cpp and kokkosRuntime.cpp compiled as CUDA).
cc_library(
    name = "gpl_kokkos",
    srcs = [
        "include/gpl/Replace.h",
        "src/backendContext.h",
        "src/densityGradientBackend.h",
        "src/fft.cpp",
        "src/fft.h",
        "src/fftBackend.h",
        "src/gpu/cellHandleHelpers.h",
        "src/gpu/dct.cpp",
        "src/gpu/dct.h",
        "src/gpu/densityOp.cpp",
        "src/gpu/densityOp.h",
        "src/gpu/deviceState.cpp",
        "src/gpu/deviceState.h",
        "src/gpu/deviceState_kokkos.h",
        "src/gpu/gpuDensityGradientBackend.cpp",
        "src/gpu/gpuDensityGradientBackend.h",
        "src/gpu/gpuFftBackend.cpp",
        "src/gpu/gpuFftBackend.h",
        "src/gpu/gpuHpwlBackend.cpp",
        "src/gpu/gpuHpwlBackend.h",
        "src/gpu/gpuRuntime.cpp",
        "src/gpu/gpuRuntime.h",
        "src/gpu/gpuWirelengthGradientBackend.cpp",
        "src/gpu/gpuWirelengthGradientBackend.h",
        "src/gpu/kokkosUtil.h",
        "src/gpu/nesterovDeviceContext.cpp",
        "src/gpu/nesterovDeviceContext.h",
        "src/gpu/nesterovDeviceState.h",
        "src/gpu/nesterovOp.cpp",
        "src/gpu/nesterovOp.h",
        "src/gpu/poissonSolver.cpp",
        "src/gpu/poissonSolver.h",
        "src/gpu/regionDensityField.cpp",
        "src/gpu/regionDensityField.h",
        "src/gpu/regionDensityField_kokkos.h",
        "src/gpu/wirelengthOp.cpp",
        "src/gpu/wirelengthOp.h",
        "src/hpwlBackend.h",
        "src/kokkosRuntime.cpp",
        "src/kokkosRuntime.h",
        "src/placerBase.h",
        "src/point.h",
        "src/routeBase.h",
        "src/wirelengthGradientBackend.h",
    ],
    additional_compiler_inputs = [
        "//bazel/gpu:cuda_placement_new.h",
        "@cuda_local//:compiler_inputs",
    ],
    copts = CUDA_COPTS,
    # Kokkos/CUDA headers have no module maps, and clang's CUDA mode does
    # not support header parsing/modules.
    features = [
        "-layering_check",
        "-parse_headers",
    ],
    # Needed for bare src/ includes; :gpl_impl cannot be a dep (cycle).
    includes = [
        "include",
        "src",
    ],
    local_defines = ["ENABLE_GPU"],
    # Keeps `bazel build //...` CPU-clean; reachable only through :gpl under --//:gpu=cuda.
    tags = ["manual"],
    target_compatible_with = GPU_ONLY,
    visibility = ["//openroad/gpl/test:__pkg__"],
    deps = [
        ":gpl_private_hdrs",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.random",
        "@boost.unordered",
        "@kokkos",
        "@kokkos_fft",
    ] + select({
        "@kokkos//:openmp": ["@openmp"],
        "//conditions:default": [],
    }),
)

# Host-only Kokkos TUs compiled with --cuda-host-only on GPU builds to skip
# the device pass over heavy deps and unsupported Boost.Math long-double ops.
cc_library(
    name = "gpl_kokkos_host",
    srcs = [
        "include/gpl/Replace.h",
        "src/AbstractGraphics.h",
        "src/backendContext.h",
        "src/densityGradient.cpp",
        "src/densityGradientBackend.h",
        "src/gpu/deviceState.h",
        "src/gpu/gpuDensityGradientBackend.h",
        "src/gpu/gpuHpwlBackend.h",
        "src/gpu/gpuRuntime.h",
        "src/gpu/gpuWirelengthGradientBackend.h",
        "src/gpu/nesterovDeviceContext.h",
        "src/gpu/regionDensityField.h",
        "src/hpwl.cpp",
        "src/hpwlBackend.h",
        "src/initialPlace.cpp",
        "src/initialPlace.h",
        "src/ioPinBase.cpp",
        "src/ioPinBase.h",
        "src/kokkosRuntime.h",
        "src/mbff.cpp",
        "src/mbff.h",
        "src/nesterovBase.cpp",
        "src/solver.h",
        "src/wirelengthGradient.cpp",
        "src/wirelengthGradientBackend.h",
    ],
    additional_compiler_inputs = [
        "//bazel/gpu:cuda_placement_new.h",
        "@cuda_local//:compiler_inputs",
    ],
    copts = CUDA_COPTS + ["--cuda-host-only"],
    features = [
        "-layering_check",
        "-parse_headers",
    ],
    includes = [
        "include",
        "src",
    ],
    local_defines = ["ENABLE_GPU"],
    tags = ["manual"],
    target_compatible_with = GPU_ONLY,
    deps = [
        ":gpl_kokkos",
        ":gpl_private_hdrs",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/ppl",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "//third-party/core-math",
        "@abseil-cpp//absl/container:inlined_vector",
        "@boost.polygon",
        "@boost.random",
        "@boost.scope_exit",
        "@boost.unordered",
        "@coin-or-lemon//:lemon",
        "@eigen",
        "@fmt",
        "@kokkos",
        "@or-tools//ortools/linear_solver",
        "@or-tools//ortools/linear_solver:linear_solver_base",
        "@or-tools//ortools/sat:cp_model",
        "@or-tools//ortools/util:sorted_interval_list",
    ] + select({
        "@kokkos//:openmp": ["@openmp"],
        "//conditions:default": [],
    }),
)

cc_library(
    name = "gpl_impl",
    srcs = [
        "src/AbstractGraphics.cpp",
        "src/backendContext.h",
        "src/clockBase.cpp",
        "src/densityGradientBackend.h",
        "src/fftsg.cpp",
        "src/fftsg2d.cpp",
        "src/gpu/deviceState.h",
        "src/gpu/nesterovDeviceContext.h",
        "src/gpu/regionDensityField.h",
        "src/graphicsNone.cpp",
        "src/hpwlBackend.h",
        "src/initialPlace.h",
        "src/nesterovPlace.cpp",
        "src/placerBase.cpp",
        "src/powerBase.cpp",
        "src/replace.cpp",
        "src/routeBase.cpp",
        "src/solver.cpp",
        "src/solver.h",
        "src/timingBase.cpp",
        "src/timingBase.h",
        "src/wirelengthGradientBackend.h",
    ] + select({
        "//:gpu_cuda": [
            "src/gpu/gpuDensityGradientBackend.h",
            "src/gpu/gpuHpwlBackend.h",
            "src/gpu/gpuRuntime.h",
            "src/gpu/gpuWirelengthGradientBackend.h",
        ],
        "//conditions:default": [
            # Moved to :gpl_kokkos and :gpl_kokkos_host on GPU builds.
            "src/fft.cpp",
            "src/kokkosRuntime.cpp",
            "src/kokkosRuntime.h",
            "src/densityGradient.cpp",
            "src/hpwl.cpp",
            "src/initialPlace.cpp",
            "src/ioPinBase.cpp",
            "src/mbff.cpp",
            "src/nesterovBase.cpp",
            "src/wirelengthGradient.cpp",
        ],
    }),
    hdrs = [
        "include/gpl/Replace.h",
        "src/AbstractGraphics.h",
        "src/clockBase.h",
        "src/fft.h",
        "src/fftBackend.h",
        "src/graphicsNone.h",
        "src/ioPinBase.h",
        "src/mbff.h",
        "src/nesterovBase.h",
        "src/nesterovPlace.h",
        "src/placerBase.h",
        "src/point.h",
        "src/powerBase.h",
        "src/routeBase.h",
        "src/timingBase.h",
    ],
    copts = select({
        "@kokkos//:openmp": ["-fopenmp"],
        "//conditions:default": [],
    }),
    includes = [
        "include",
        "src",
    ],
    local_defines = select({
        "//:gpu_cuda": ["ENABLE_GPU"],
        "//conditions:default": [],
    }),
    visibility = [
        "//openroad/gpl:__subpackages__",
    ],
    deps = [
        ":gpl_private_hdrs",
        "//bazel/kokkos",
        "//openroad/cts",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/ppl",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "//third-party/core-math",
        "@abseil-cpp//absl/container:inlined_vector",
        "@boost.polygon",
        "@boost.random",
        "@boost.scope_exit",
        "@boost.unordered",
        "@coin-or-lemon//:lemon",
        "@eigen",
        "@fmt",
        "@or-tools//ortools/linear_solver",
        "@or-tools//ortools/linear_solver:linear_solver_base",
        "@or-tools//ortools/sat:cp_model",
        "@or-tools//ortools/util:sorted_interval_list",
    ] + select({
        "//:gpu_cuda": [
            ":gpl_kokkos",
            ":gpl_kokkos_host",
        ],
        "//conditions:default": [],
    }) + select({
        "@kokkos//:openmp": ["@openmp"],
        "//conditions:default": [],
    }),
)

cc_library(
    name = "gpl",
    hdrs = [
        "include/gpl/Replace.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":gpl_impl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeReplace.cpp",
        "src/graphicsImpl.cpp",
        "src/graphicsImpl.h",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/gpl/MakeReplace.h",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":gpl_impl",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "//openroad/web:core",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/replace.tcl",
    ],
    char_array_name = "gpl_tcl_inits",
    namespace = "gpl",
    visibility = ["//visibility:public"],
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/replace.i",
        "//:error_swig",
        "//:options_swig",
    ],
    module = "gpl",
    namespace_prefix = "gpl",
    root_swig_src = "src/replace.i",
    swig_includes = [
        "src",
    ],
    visibility = ["//visibility:public"],
    deps = [
        "//openroad/odb:swig",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/gpl/Replace.h",
        "src/replace-py.i",
        "//:error_swig-py",
    ],
    module = "gpl_py",
    root_swig_src = "src/replace-py.i",
    swig_includes = [
        "include",
        "src",
    ],
    visibility = ["//:__subpackages__"],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/replace.tcl",
    ],
    visibility = ["//openroad/gpl/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/gpl/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":gpl"],
)
