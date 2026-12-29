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

# TODO: the prometheus target should be broken out, and possibly logger.
# However, there are cyclic dependencies currently between all these, which
# need to be taken care of first
cc_library(
    name = "utl",
    srcs = [
        "src/CFileUtils.cpp",
        "src/CommandLineProgress.cpp",
        "src/CommandLineProgress.h",
        "src/CsvParser.cpp",
        "src/GpuRuntime.cpp",
        "src/Logger.cpp",
        "src/Metrics.cpp",
        "src/Progress.cpp",
        "src/ScopedTemporaryFile.cpp",
        "src/ServiceRegistry.cpp",
        "src/StackTrace.cpp",
        "src/SuppressStdout.cpp",
        "src/ThreadPool.cpp",
        "src/cpu_topology.cpp",
        "src/decode.cpp",
        "src/histogram.cpp",
        "src/mem_stats.cpp",
        "src/prometheus/metrics_server.cpp",
        "src/random_bytes.cpp",
        "src/timer.cpp",
        "src/unionFind.cpp",
    ],
    hdrs = [
        "include/utl/CFileUtils.h",
        "include/utl/CsvParser.h",
        "include/utl/ExceptionMaskGuard.h",
        "include/utl/GpuRuntime.h",
        "include/utl/Logger.h",
        "include/utl/Metrics.h",
        "include/utl/Progress.h",
        "include/utl/ScopedTemporaryFile.h",
        "include/utl/ServiceRegistry.h",
        "include/utl/StackTrace.h",
        "include/utl/SuppressStdout.h",
        "include/utl/ThreadPool.h",
        "include/utl/algorithms.h",
        "include/utl/cpu_topology.h",
        "include/utl/decode.h",
        "include/utl/deleter.h",
        "include/utl/env.h",
        "include/utl/exception.h",
        "include/utl/histogram.h",
        "include/utl/mem_stats.h",
        "include/utl/options.h",
        "include/utl/prometheus/atomic_floating.h",
        "include/utl/prometheus/benchmark.h",
        "include/utl/prometheus/builder.h",
        "include/utl/prometheus/ckms_quantiles.h",
        "include/utl/prometheus/client_metric.h",
        "include/utl/prometheus/collectable.h",
        "include/utl/prometheus/counter.h",
        "include/utl/prometheus/family.h",
        "include/utl/prometheus/gauge.h",
        "include/utl/prometheus/hash.h",
        "include/utl/prometheus/histogram.h",
        "include/utl/prometheus/metric_family.h",
        "include/utl/prometheus/metrics_server.h",
        "include/utl/prometheus/prometheus_metric.h",
        "include/utl/prometheus/registry.h",
        "include/utl/prometheus/save_to_file.h",
        "include/utl/prometheus/summary.h",
        "include/utl/prometheus/text_serializer.h",
        "include/utl/prometheus/time_window_quantiles.h",
        "include/utl/random_bytes.h",
        "include/utl/scope.h",
        "include/utl/spatialIndex.h",
        "include/utl/timer.h",
        "include/utl/unionFind.h",
        "include/utl/unique_name.h",
        "include/utl/validation.h",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        "@abseil-cpp//absl/debugging:stacktrace",
        "@abseil-cpp//absl/debugging:symbolize",
        "@abseil-cpp//absl/synchronization",
        "@boost.algorithm",
        "@boost.asio",
        "@boost.beast",
        "@boost.geometry",
        "@boost.iostreams",
        "@boost.iterator",
        "@boost.random",
        "@boost.tokenizer",
        "@fmt",
        "@spdlog",
        "@tcl_lang//:tcl",
    ],
)

cc_library(
    name = "kokkos_runtime_cpu",
    srcs = [
        "src/KokkosRuntime.cpp",
    ],
    hdrs = [
        "include/utl/KokkosRuntime.h",
    ],
    copts = select({
        "@kokkos//:openmp": ["-fopenmp"],
        "//conditions:default": [],
    }),
    # Kokkos headers have no Bazel module maps.
    features = [
        "-layering_check",
        "-parse_headers",
    ],
    includes = [
        "include",
    ],
    target_compatible_with = select({
        "//:gpu_cuda": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }),
    visibility = ["//visibility:private"],
    deps = [
        ":utl",
        "@kokkos",
    ] + select({
        "@kokkos//:openmp": ["@openmp"],
        "//conditions:default": [],
    }),
)

cc_library(
    name = "kokkos_runtime_gpu",
    srcs = [
        "src/KokkosRuntime.cpp",
    ],
    hdrs = [
        "include/utl/KokkosRuntime.h",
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
    includes = [
        "include",
    ],
    local_defines = ["ENABLE_GPU"],
    tags = ["manual"],
    target_compatible_with = GPU_ONLY,
    visibility = ["//visibility:private"],
    deps = [
        ":utl",
        "@kokkos",
    ] + select({
        "@kokkos//:openmp": ["@openmp"],
        "//conditions:default": [],
    }),
)

alias(
    name = "kokkos_runtime",
    actual = select({
        "//:gpu_cuda": ":kokkos_runtime_gpu",
        "//conditions:default": ":kokkos_runtime_cpu",
    }),
)

# The utl module is part of //:openroad_py.
alias(
    name = "utl_py",
    actual = "//:openroad_py",
    visibility = ["//visibility:public"],
)

cc_library(
    name = "ui",
    srcs = [
        "src/LoggerCommon.cpp",
        "src/LoggerCommon.h",
        "src/MakeLogger.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/utl/MakeLogger.h",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":utl",
        "//:ord",
        "@rules_python//python/cc:current_py_cc_headers",
        "@tcl_lang//:tcl",
    ],
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/Logger.i",
        "src/LoggerCommon.h",
        "//:error_swig",
    ],
    module = "utl",
    namespace_prefix = "utl",
    root_swig_src = "src/Logger.i",
    swig_includes = [
        "src",
    ],
    visibility = ["//visibility:public"],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/Utl.tcl",
    ],
    char_array_name = "utl_tcl_inits",
    namespace = "utl",
    visibility = ["//visibility:public"],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/utl/Logger.h",
        "src/Logger-py.i",
        "src/LoggerCommon.h",
        "//:error_swig-py",
    ],
    module = "utl_py",
    root_swig_src = "src/Logger-py.i",
    swig_includes = [
        "include",
        "src",
    ],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/Utl.tcl",
    ],
    visibility = ["//openroad/utl/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/utl/test:__pkg__",
    ],
)

# LoggerCommon.cpp comes with the Tcl bindings that ord links.
python_wrap_library(
    name = "py_wrap",
    srcs = ["src/LoggerCommon.h"],
    includes = ["src"],
    deps = [":utl"],
)
