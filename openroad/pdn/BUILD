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
    name = "pdn_impl",
    srcs = [
        "src/PdnGen.cc",
        "src/connect.cpp",
        "src/domain.cpp",
        "src/grid.cpp",
        "src/grid_component.cpp",
        "src/polygon.cpp",
        "src/power_cells.cpp",
        "src/renderer.cpp",
        "src/rings.cpp",
        "src/shape.cpp",
        "src/sroute.cpp",
        "src/straps.cpp",
        "src/techlayer.cpp",
        "src/via.cpp",
        "src/via_repair.cpp",
    ],
    hdrs = [
        "include/pdn/PdnGen.hh",
        "src/connect.h",
        "src/domain.h",
        "src/grid.h",
        "src/grid_component.h",
        "src/polygon.h",
        "src/power_cells.h",
        "src/renderer.h",
        "src/rings.h",
        "src/shape.h",
        "src/sroute.h",
        "src/straps.h",
        "src/techlayer.h",
        "src/via.h",
        "src/via_repair.h",
    ],
    includes = [
        "include",
        "src",
    ],
    visibility = [
        "//openroad/pdn:__subpackages__",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@boost.geometry",
        "@boost.polygon",
    ],
)

cc_library(
    name = "pdn",
    hdrs = [
        "include/pdn/PdnGen.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":pdn_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakePdnGen.cc",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/pdn/MakePdnGen.hh",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
    ],
    includes = [
        "include",
    ],
    deps = [
        ":pdn",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/pdn.tcl",
    ],
    char_array_name = "pdn_tcl_inits",
    namespace = "pdn",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/PdnGen.i",
        "//:error_swig",
    ],
    module = "pdn",
    namespace_prefix = "pdn",
    root_swig_src = "src/PdnGen.i",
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
        "include/pdn/PdnGen.hh",
        "src/PdnGen-py.i",
        "//:error_swig-py",
    ],
    module = "pdn_py",
    root_swig_src = "src/PdnGen-py.i",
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
        "src/pdn.tcl",
    ],
    visibility = ["//openroad/pdn/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/pdn/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":pdn"],
)
