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
    name = "ant",
    srcs = [
        "src/AntennaChecker.cc",
        "src/AntennaCheckerImpl.hh",
        "src/AntennaReport.cc",
        "src/AntennaReport.hh",
        "src/AntennaRules.cc",
        "src/AntennaRules.hh",
        "src/PinType.hh",
        "src/Polygon.cc",
        "src/Polygon.hh",
        "src/WireBuilder.cc",
        "src/WireBuilder.hh",
    ],
    hdrs = [
        "include/ant/AntennaChecker.hh",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.container_hash",
        "@boost.graph",
        "@boost.polygon",
        "@openmp",
    ],
)

# The private rule and report helpers, for the unit tests in test/cpp.
cc_library(
    name = "ant_internal",
    testonly = True,
    hdrs = [
        "src/AntennaCheckerImpl.hh",
        "src/AntennaReport.hh",
        "src/AntennaRules.hh",
        "src/PinType.hh",
        "src/Polygon.hh",
    ],
    strip_include_prefix = "src",
    visibility = ["//openroad/ant/test:__pkg__"],
    deps = [
        ":ant",
        "//openroad/odb/src/db",
        "@boost.container_hash",
        "@boost.polygon",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeAntennaChecker.cc",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/ant/MakeAntennaChecker.hh",
    ],
    includes = ["include"],
    deps = [
        ":ant",
        "//:ord",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/AntennaChecker.tcl",
    ],
    char_array_name = "ant_tcl_inits",
    namespace = "ant",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/AntennaChecker.i",
        "//:error_swig",
    ],
    module = "ant",
    namespace_prefix = "ant",
    root_swig_src = "src/AntennaChecker.i",
    swig_includes = [
        "src",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/ant/AntennaChecker.hh",
        "src/AntennaChecker.i",
        "//:error_swig-py",
    ],
    module = "ant_py",
    root_swig_src = "src/AntennaChecker-py.i",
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
        "src/AntennaChecker.tcl",
    ],
    visibility = ["//openroad/ant/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/ant/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    deps = [":ant"],
)
