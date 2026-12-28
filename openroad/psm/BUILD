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
    name = "psm",
    srcs = [
        "src/connection.cpp",
        "src/connection.h",
        "src/debug_gui.cpp",
        "src/debug_gui.h",
        "src/heatMap.cpp",
        "src/heatMap.h",
        "src/ir_network.cpp",
        "src/ir_network.h",
        "src/ir_short.cpp",
        "src/ir_short.h",
        "src/ir_solver.cpp",
        "src/ir_solver.h",
        "src/node.cpp",
        "src/node.h",
        "src/pdnsim.cpp",
        "src/shape.cpp",
        "src/shape.h",
    ],
    hdrs = [
        "include/psm/pdnsim.h",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/est",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "//openroad/web:core",
        "@boost.geometry",
        "@boost.polygon",
        "@eigen",
    ],
)

# The private network headers, for the unit tests in test/cpp.
cc_library(
    name = "psm_internal",
    testonly = True,
    hdrs = [
        "src/connection.h",
        "src/ir_network.h",
        "src/node.h",
    ],
    strip_include_prefix = "src",
    visibility = ["//openroad/psm/test:__pkg__"],
    deps = [
        ":psm",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakePDNSim.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/psm/MakePDNSim.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":psm",
        "//:ord",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/pdnsim.tcl",
    ],
    char_array_name = "psm_tcl_inits",
    namespace = "psm",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/pdnsim.i",
        "//:error_swig",
        "//openroad/sta:sta_swig_files",
    ],
    module = "psm",
    namespace_prefix = "psm",
    root_swig_src = "src/pdnsim.i",
    swig_includes = [
        "../sta",
        "src",
    ],
    deps = [
        "//openroad/odb:swig",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/psm/pdnsim.h",
        "src/pdnsim-py.i",
        "//:error_swig-py",
    ],
    module = "psm_py",
    root_swig_src = "src/pdnsim-py.i",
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
        "src/pdnsim.tcl",
    ],
    visibility = ["//openroad/psm/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/psm/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":psm"],
)
