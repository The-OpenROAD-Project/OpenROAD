# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    # ABC headers have duplicate declarations which cause warnings/compile errors.
    # This was solved by including more specific individual headers, but those are private, so the layering check is disabled.
    # features = ["layering_check"],
)

cc_library(
    name = "cgt",
    srcs = [
        "src/ClockGating.cpp",
        "src/ClockGatingImpl.h",
        "src/NetworkBuilder.cpp",
        "src/NetworkBuilder.h",
        "src/RandomBits.h",
    ],
    hdrs = [
        "include/cgt/ClockGating.h",
    ],
    defines = [
        "ABC_NAMESPACE=abc",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/cut",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@abc",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeClockGating.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/cgt/MakeClockGating.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":cgt",
        "//:ord",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/cgt.tcl",
    ],
    char_array_name = "cgt_tcl_inits",
    namespace = "cgt",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/cgt.i",
        "//:error_swig",
        "//openroad/sta:sta_swig_files",
    ],
    module = "cgt",
    namespace_prefix = "cgt",
    root_swig_src = "src/cgt.i",
    swig_includes = [
        "../sta",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/cgt/ClockGating.h",
        "src/cgt-py.i",
        "//:error_swig-py",
    ],
    module = "cgt_py",
    root_swig_src = "src/cgt-py.i",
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

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":cgt"],
)
