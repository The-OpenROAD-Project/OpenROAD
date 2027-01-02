# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//openroad/pex:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "patterns",
    srcs = ["Patterns.cpp"],
    hdrs = ["Patterns.h"],
    deps = [
        "//openroad/fsv:geometry",
        "//openroad/fsv:stack",
    ],
)

cc_library(
    name = "model",
    srcs = ["Model.cpp"],
    hdrs = ["Model.h"],
)

cc_library(
    name = "cover_map",
    srcs = ["CoverMap.cpp"],
    hdrs = ["CoverMap.h"],
    deps = [
        ":model",
        ":patterns",
        "//openroad/fsv:stack",
    ],
)

cc_library(
    name = "model_builder",
    srcs = ["ModelBuilder.cpp"],
    hdrs = ["ModelBuilder.h"],
    deps = [
        ":model",
        ":patterns",
        "//openroad/fsv",
        "//openroad/fsv:geometry",
        "//openroad/fsv:stack",
        "//openroad/utl",
    ],
)

cc_library(
    name = "options",
    hdrs = ["ExtractOptions.h"],
    visibility = ["//:__subpackages__"],
)

cc_library(
    name = "evaluator",
    srcs = ["Evaluator.cpp"],
    hdrs = ["Evaluator.h"],
    deps = [
        ":cover_map",
        ":model",
        ":options",
        ":patterns",
        ":surroundings",
        "//openroad/fsv:geometry",
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
    ],
)

cc_library(
    name = "surroundings",
    hdrs = ["Surroundings.h"],
    deps = [
        "//openroad/odb/src/db",
    ],
)

cc_library(
    name = "index",
    srcs = [
        "Index.cpp",
        "Tracks.cpp",
    ],
    hdrs = [
        "Index.h",
        "Tracks.h",
    ],
    deps = [
        ":surroundings",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.iterator",
    ],
)

cc_library(
    name = "resistance",
    srcs = ["Resistance.cpp"],
    hdrs = ["Resistance.h"],
    deps = [
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
    ],
)

cc_library(
    name = "network",
    srcs = ["Network.cpp"],
    hdrs = ["Network.h"],
    deps = [
        ":resistance",
        "//openroad/odb/src/db",
    ],
)

cc_library(
    name = "extractor",
    srcs = ["Extractor.cpp"],
    hdrs = ["Extractor.h"],
    deps = [
        ":evaluator",
        ":index",
        ":model",
        ":network",
        ":options",
        ":patterns",
        ":resistance",
        ":surroundings",
        "//openroad/fsv:geometry",
        "//openroad/fsv:net_window",
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
        "//openroad/odb/src/wireNormalizer",
        "//openroad/utl",
    ],
)

cc_library(
    name = "spef_writer",
    srcs = ["SpefWriter.cpp"],
    hdrs = ["SpefWriter.h"],
    deps = ["//openroad/odb/src/db"],
)

cc_library(
    name = "model_json",
    srcs = ["ModelJson.cpp"],
    hdrs = ["ModelJson.h"],
    copts = ["-DBOOST_JSON_HEADER_ONLY"],
    deps = [
        ":model",
        "@boost.json",
    ],
)

cc_library(
    name = "compare",
    srcs = ["Compare.cpp"],
    hdrs = ["Compare.h"],
    deps = [
        "//openroad/fsv",
        "//openroad/fsv:net_window",
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
    ],
)

cc_library(
    name = "pex",
    srcs = ["Pex.cpp"],
    hdrs = ["Pex.h"],
    implementation_deps = [
        ":compare",
        ":extractor",
        ":model",
        ":model_builder",
        ":model_json",
        ":spef_writer",
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
        "//openroad/utl",
    ],
    visibility = ["//:__subpackages__"],
    deps = [":options"],
)

cc_library(
    name = "ui",
    srcs = [
        "MakePex.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = ["MakePex.h"],
    visibility = ["//:__subpackages__"],
    deps = [
        ":pex",
        "//:ord",
        "//openroad/utl",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = ["Pex.tcl"],
    char_array_name = "pex_tcl_inits",
    namespace = "pex",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "Pex.i",
        "//:error_swig",
    ],
    module = "pex",
    namespace_prefix = "pex",
    root_swig_src = "Pex.i",
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "Pex-py.i",
        "//:error_swig-py",
    ],
    module = "pex_py",
    root_swig_src = "Pex-py.i",
    visibility = ["//:__subpackages__"],
)

python_wrap_library(
    name = "py_wrap",
    deps = [":pex"],
)

filegroup(
    name = "doc_files",
    srcs = [
        "Pex.tcl",
        "README.md",
    ],
    visibility = ["//openroad/pex/test:__pkg__"],
)

exports_files(
    ["README.md"],
    visibility = ["//docs:__pkg__"],
)

messages_txt(
    src_dir = ".",
    visibility = [
        "//docs:__pkg__",
        "//openroad/pex/test:__pkg__",
    ],
)
