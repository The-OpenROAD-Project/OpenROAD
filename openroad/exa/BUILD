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
    name = "exa_impl",
    srcs = [
        "example.cpp",
    ],
    hdrs = [
        "example.h",
        "observer.h",
    ],
    visibility = [
        "//openroad/exa:__subpackages__",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
    ],
)

cc_library(
    name = "exa",
    hdrs = [
        "example.h",
    ],
    deps = [
        ":exa_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "MakeExample.cpp",
        "graphics.cpp",
        "graphics.h",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "MakeExample.h",
    ],
    deps = [
        ":exa_impl",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "example.tcl",
    ],
    char_array_name = "exa_tcl_inits",
    namespace = "exa",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "example.i",
        "//:error_swig",
    ],
    module = "exa",
    namespace_prefix = "exa",
    root_swig_src = "example.i",
    deps = [
        "//openroad/odb:swig",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "example.h",
        "example-py.i",
        "//:error_swig-py",
    ],
    module = "exa_py",
    root_swig_src = "example-py.i",
)

exports_files(["README.md"])

messages_txt(
    src_dir = ".",
    visibility = ["//docs:__pkg__"],
)

python_wrap_library(
    name = "py_wrap",
    deps = [":exa"],
)
