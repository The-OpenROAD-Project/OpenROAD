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
    name = "fin",
    srcs = [
        "src/DensityFill.cpp",
        "src/DensityFill.h",
        "src/Finale.cpp",
        "src/graphics.cpp",
        "src/graphics.h",
        "src/polygon.h",
    ],
    hdrs = [
        "include/fin/Finale.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@boost.lexical_cast",
        "@boost.polygon",
        "@boost.property_tree",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeFinale.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/fin/MakeFinale.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":fin",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/finale.tcl",
    ],
    char_array_name = "fin_tcl_inits",
    namespace = "fin",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/finale.i",
        "//:error_swig",
    ],
    module = "fin",
    namespace_prefix = "fin",
    root_swig_src = "src/finale.i",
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
        "include/fin/Finale.h",
        "src/finale-py.i",
        "//:error_swig-py",
    ],
    module = "fin_py",
    root_swig_src = "src/finale-py.i",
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
        "src/finale.tcl",
    ],
    visibility = ["//openroad/fin/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/fin/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":fin"],
)
