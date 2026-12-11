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
    name = "par",
    srcs = [
        "src/ArtNetSpec.cpp",
        "src/ArtNetSpec.h",
        "src/Coarsener.cpp",
        "src/Coarsener.h",
        "src/Evaluator.cpp",
        "src/Evaluator.h",
        "src/GreedyRefine.cpp",
        "src/GreedyRefine.h",
        "src/Hypergraph.cpp",
        "src/Hypergraph.h",
        "src/ILPRefine.cpp",
        "src/ILPRefine.h",
        "src/KWayFMRefine.cpp",
        "src/KWayFMRefine.h",
        "src/KWayPMRefine.cpp",
        "src/KWayPMRefine.h",
        "src/Multilevel.cpp",
        "src/Multilevel.h",
        "src/PartitionMgr.cpp",
        "src/Partitioner.cpp",
        "src/Partitioner.h",
        "src/PriorityQueue.cpp",
        "src/PriorityQueue.h",
        "src/Refiner.cpp",
        "src/Refiner.h",
        "src/TritonPart.cpp",
        "src/TritonPart.h",
        "src/Utilities.cpp",
        "src/Utilities.h",
    ],
    hdrs = [
        "include/par/PartitionMgr.h",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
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
        ":par",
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
