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
    name = "ppl_impl",
    srcs = [
        "src/Core.cpp",
        "src/Core.h",
        "src/HungarianMatching.cpp",
        "src/HungarianMatching.h",
        "src/IOPlacer.cpp",
        "src/Netlist.cpp",
        "src/SimulatedAnnealing.cpp",
        "src/SimulatedAnnealing.h",
        "src/Slots.cpp",
        "src/Slots.h",
    ],
    hdrs = [
        "include/ppl/IOPlacer.h",
        "include/ppl/Parameters.h",
        "src/AbstractIOPlacerRenderer.h",
        "src/Netlist.h",
    ],
    includes = [
        "include",
        "src",
    ],
    visibility = ["//openroad/ppl:__subpackages__"],
    deps = [
        ":munkres",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.container_hash",
        "@boost.random",
        "@boost.scope_exit",
    ],
)

cc_library(
    name = "ppl",
    hdrs = [
        "include/ppl/IOPlacer.h",
        "include/ppl/Parameters.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":ppl_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/IOPlacerRenderer.cpp",
        "src/IOPlacerRenderer.h",
        "src/MakeIoplacer.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/ppl/MakeIoplacer.h",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":ppl_impl",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@tcl_lang//:tcl",
    ],
)

cc_library(
    name = "munkres",
    srcs = glob([
        "src/munkres/src/*.cpp",
    ]),
    hdrs = glob([
        "src/munkres/src/*.h",
    ]),
    includes = [
        "src/munkres/src",
    ],
    visibility = ["//:__subpackages__"],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/IOPlacer.tcl",
    ],
    char_array_name = "ppl_tcl_inits",
    namespace = "ppl",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/IOPlacer.i",
        "//:error_swig",
    ],
    module = "ppl",
    namespace_prefix = "ppl",
    root_swig_src = "src/IOPlacer.i",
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
        "include/ppl/IOPlacer.h",
        "include/ppl/Parameters.h",
        "src/IOPlacer-py.i",
        "//:error_swig-py",
    ],
    module = "ppl_py",
    root_swig_src = "src/IOPlacer-py.i",
    swig_includes = [
        "include",
        "src",
    ],
    deps = [
        "//openroad/odb:swig-py",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/IOPlacer.tcl",
    ],
    visibility = ["//openroad/ppl/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/ppl/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":ppl"],
)
