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
    name = "upf",
    srcs = [
        "upf.cpp",
        "writer.cpp",
        "writer.h",
    ],
    hdrs = [
        "upf.h",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "MakeUpf.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "MakeUpf.h",
    ],
    deps = [
        ":upf",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "upf.tcl",
    ],
    char_array_name = "upf_tcl_inits",
    namespace = "upf",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "upf.i",
        "//:error_swig",
    ],
    module = "upf",
    namespace_prefix = "upf",
    root_swig_src = "upf.i",
    deps = [
        "//openroad/odb:swig",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "upf.tcl",
    ],
    visibility = ["//openroad/upf/test:__pkg__"],
)

messages_txt(
    src_dir = ".",
    visibility = [
        "//docs:__pkg__",
        "//openroad/upf/test:__pkg__",
    ],
)
