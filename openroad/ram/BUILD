# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "ram",
    srcs = [
        "src/layout.cpp",
        "src/ram.cpp",
    ],
    hdrs = [
        "include/ram/layout.h",
        "include/ram/ram.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/drt",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/pdn",
        "//openroad/ppl",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@fmt",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeRam.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/ram/MakeRam.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":ram",
        "//:ord",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/ram.tcl",
    ],
    char_array_name = "ram_tcl_inits",
    namespace = "ram",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/ram.i",
        "//:error_swig",
    ],
    module = "ram",
    namespace_prefix = "ram",
    root_swig_src = "src/ram.i",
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
        "include/ram/ram.h",
        "src/ram-py.i",
        "//:error_swig-py",
    ],
    module = "ram_py",
    root_swig_src = "src/ram-py.i",
    swig_includes = [
        "include",
    ],
    deps = [
        "//openroad/odb:swig-py",
    ],
)

exports_files(["README.md"])

messages_txt(
    visibility = ["//docs:__pkg__"],
)
