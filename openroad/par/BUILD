# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "par_impl",
    srcs = [
        "src/ArtNetSpec.cpp",
        "src/Coarsener.cpp",
        "src/Evaluator.cpp",
        "src/GreedyRefine.cpp",
        "src/Hypergraph.cpp",
        "src/ILPRefine.cpp",
        "src/KWayFMRefine.cpp",
        "src/KWayPMRefine.cpp",
        "src/Multilevel.cpp",
        "src/PartitionMgr.cpp",
        "src/Partitioner.cpp",
        "src/PriorityQueue.cpp",
        "src/Refiner.cpp",
        "src/TritonPart.cpp",
        "src/Utilities.cpp",
    ],
    hdrs = [
        "include/par/PartitionMgr.h",
        "src/ArtNetSpec.h",
        "src/Coarsener.h",
        "src/Evaluator.h",
        "src/GreedyRefine.h",
        "src/Hypergraph.h",
        "src/ILPRefine.h",
        "src/KWayFMRefine.h",
        "src/KWayPMRefine.h",
        "src/Multilevel.h",
        "src/Partitioner.h",
        "src/PriorityQueue.h",
        "src/Refiner.h",
        "src/TritonPart.h",
        "src/Utilities.h",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
    ],
    visibility = [
        "//openroad/par:__subpackages__",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dbSta:dbReadVerilog",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@boost.range",
        "@openmp",  # buildcleaner: keep as we use pragma omp and -fopenmp
        "@or-tools//ortools/linear_solver",
        "@or-tools//ortools/linear_solver:linear_solver_base",
    ],
)

cc_library(
    name = "par",
    hdrs = [
        "include/par/PartitionMgr.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":par_impl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakePartitionMgr.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/par/MakePartitionMgr.h",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
    ],
    includes = [
        "include",
    ],
    deps = [
        ":par_impl",
        "//:ord",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/partitionmgr.tcl",
    ],
    char_array_name = "par_tcl_inits",
    namespace = "par",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/partitionmgr.i",
        "//:error_swig",
    ],
    module = "par",
    namespace_prefix = "par",
    root_swig_src = "src/partitionmgr.i",
    swig_includes = [
        "src",
    ],
    deps = [
        "//openroad/odb:swig",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/par/PartitionMgr.h",
        "src/partitionmgr-py.i",
        "//:error_swig-py",
    ],
    module = "par_py",
    root_swig_src = "src/partitionmgr-py.i",
    swig_includes = [
        "include",
    ],
    deps = [
        "//openroad/odb:swig-py",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/partitionmgr.tcl",
    ],
    visibility = ["//openroad/par/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/par/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":par"],
)
