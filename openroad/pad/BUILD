# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "pad",
    srcs = [
        "src/ICeWall.cpp",
        "src/PadPlacer.cpp",
        "src/PadPlacer.h",
        "src/RDLGui.cpp",
        "src/RDLGui.h",
        "src/RDLNet.cpp",
        "src/RDLNet.h",
        "src/RDLRouter.cpp",
        "src/RDLRouter.h",
        "src/RDLSegment.cpp",
        "src/RDLSegment.h",
        "src/Utilities.cpp",
        "src/Utilities.h",
    ],
    hdrs = [
        "include/pad/ICeWall.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@boost.geometry",
        "@boost.graph",
        "@boost.icl",
        "@boost.polygon",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeICeWall.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/pad/MakeICeWall.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":pad",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/pad.tcl",
    ],
    char_array_name = "pad_tcl_inits",
    namespace = "pad",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/pad.i",
        "//:error_swig",
    ],
    module = "pad",
    namespace_prefix = "pad",
    root_swig_src = "src/pad.i",
    swig_includes = [
        "src",
    ],
    deps = [
        "//openroad/odb:swig",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/pad.tcl",
    ],
    visibility = ["//openroad/pad/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/pad/test:__pkg__",
    ],
)
