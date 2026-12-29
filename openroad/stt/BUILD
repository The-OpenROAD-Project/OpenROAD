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

genrule(
    name = "post9",
    srcs = [
        "src/flt/etc/POST9.dat",
    ],
    outs = ["src/flt/etc/POST9.cpp"],
    cmd = "$(PYTHON3) $(execpath //etc:file_to_string.py) --inputs $(location src/flt/etc/POST9.dat) --output \"$@\" --varname post9 --namespace stt::flt",
    toolchains = ["@rules_python//python:current_py_toolchain"],
    tools = ["//etc:file_to_string.py"],
)

genrule(
    name = "powv9",
    srcs = [
        "src/flt/etc/POWV9.dat",
    ],
    outs = ["src/flt/etc/POWV9.cpp"],
    cmd = "$(PYTHON3) $(execpath //etc:file_to_string.py) --inputs $(location src/flt/etc/POWV9.dat) --output \"$@\" --varname powv9 --namespace stt::flt",
    toolchains = ["@rules_python//python:current_py_toolchain"],
    tools = ["//etc:file_to_string.py"],
)

cc_library(
    name = "stt",
    srcs = [
        "src/SteinerTreeBuilder.cpp",
        "src/flt/etc/POST9.cpp",
        "src/flt/etc/POWV9.cpp",
        "src/flt/flute.cpp",
        "src/pdr/src/pd.cpp",
    ],
    hdrs = [
        "include/stt/SteinerTreeBuilder.h",
        "include/stt/flute.h",
        "include/stt/pd.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":pdr_neighbors",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.container",
        "@boost.multi_array",
    ],
)

cc_library(
    name = "pdr_neighbors",
    srcs = ["src/pdr/src/neighbors.cpp"],
    hdrs = ["src/pdr/src/neighbors.h"],
    includes = ["src/pdr/src"],
    deps = [
        "//openroad/odb/src/db",
        "@boost.container",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/LinesRenderer.cpp",
        "src/LinesRenderer.h",
        "src/MakeSteinerTreeBuilder.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/stt/MakeSteinerTreeBuilder.h",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":stt",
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
        "src/SteinerTreeBuilder.tcl",
    ],
    char_array_name = "stt_tcl_inits",
    namespace = "stt",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/SteinerTreeBuilder.i",
        "//:error_swig",
    ],
    module = "stt",
    namespace_prefix = "stt",
    root_swig_src = "src/SteinerTreeBuilder.i",
    swig_includes = [
        "src",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/stt/SteinerTreeBuilder.h",
        "include/stt/flute.h",
        "include/stt/pd.h",
        "src/SteinerTreeBuilder-py.i",
        "//:error_swig-py",
    ],
    module = "stt_py",
    root_swig_src = "src/SteinerTreeBuilder-py.i",
    swig_includes = [
        "include",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/SteinerTreeBuilder.tcl",
    ],
    visibility = ["//openroad/stt/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/stt/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [
        ":stt",
        "//openroad/web:core",
    ],
)
