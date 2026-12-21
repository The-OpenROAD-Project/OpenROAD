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

# Patterns built from a process stack by layer name.
cc_library(
    name = "patterns",
    srcs = ["src/Patterns.cpp"],
    hdrs = ["src/Patterns.h"],
    includes = ["src"],
    deps = [
        "//openroad/fsv:geometry",
        "//openroad/fsv:stack",
    ],
)

# The capacitance tables and their lookup.
cc_library(
    name = "model",
    srcs = ["src/Model.cpp"],
    hdrs = ["src/Model.h"],
    includes = ["src"],
)

# How a piece's covers map onto the model's contexts.
cc_library(
    name = "cover_map",
    srcs = ["src/CoverMap.cpp"],
    hdrs = ["src/CoverMap.h"],
    includes = ["src"],
    deps = [
        ":model",
        ":patterns",
        "//openroad/fsv:stack",
    ],
)

# Builds the tables by solving patterns with fsv.
cc_library(
    name = "model_builder",
    srcs = ["src/ModelBuilder.cpp"],
    hdrs = ["src/ModelBuilder.h"],
    includes = ["src"],
    deps = [
        ":model",
        ":patterns",
        "//openroad/fsv",
        "//openroad/fsv:geometry",
        "//openroad/fsv:stack",
        "//openroad/utl",
    ],
)

# The settings of an extraction, public for the commands.
cc_library(
    name = "options",
    hdrs = ["include/pex/ExtractOptions.h"],
    includes = ["include"],
    visibility = ["//:__subpackages__"],
)

# The model applied to conductor boxes.
cc_library(
    name = "evaluator",
    srcs = ["src/Evaluator.cpp"],
    hdrs = ["src/Evaluator.h"],
    includes = ["src"],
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

# The questions extraction asks about the boxes around one.
cc_library(
    name = "surroundings",
    hdrs = ["src/Surroundings.h"],
    includes = ["src"],
    deps = [
        "//openroad/odb/src/db",
    ],
)

# The block's boxes by track or in an rtree, per layer.
cc_library(
    name = "index",
    srcs = [
        "src/Index.cpp",
        "src/Tracks.cpp",
    ],
    hdrs = [
        "src/Index.h",
        "src/Tracks.h",
    ],
    includes = ["src"],
    deps = [
        ":surroundings",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.iterator",
    ],
)

# Resistance of wires and vias from the stack.
cc_library(
    name = "resistance",
    srcs = ["src/Resistance.cpp"],
    hdrs = ["src/Resistance.h"],
    includes = ["src"],
    deps = [
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
    ],
)

# A net's resistor network.
cc_library(
    name = "network",
    srcs = ["src/Network.cpp"],
    hdrs = ["src/Network.h"],
    includes = ["src"],
    deps = [
        ":resistance",
        "//openroad/odb/src/db",
    ],
)

# Extraction of a block into ODB parasitics.
cc_library(
    name = "extractor",
    srcs = ["src/Extractor.cpp"],
    hdrs = ["src/Extractor.h"],
    includes = ["src"],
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

# SPEF from ODB parasitics.
cc_library(
    name = "spef_writer",
    srcs = ["src/SpefWriter.cpp"],
    hdrs = ["src/SpefWriter.h"],
    includes = ["src"],
    deps = ["//openroad/odb/src/db"],
)

# The model file.
cc_library(
    name = "model_json",
    srcs = ["src/ModelJson.cpp"],
    hdrs = ["src/ModelJson.h"],
    copts = ["-DBOOST_JSON_HEADER_ONLY"],
    includes = ["src"],
    deps = [
        ":model",
        "@boost.json",
    ],
)

# Extraction checked against the field solver.
cc_library(
    name = "compare",
    srcs = ["src/Compare.cpp"],
    hdrs = ["src/Compare.h"],
    includes = ["src"],
    deps = [
        "//openroad/fsv",
        "//openroad/fsv:net_window",
        "//openroad/fsv:stack",
        "//openroad/odb/src/db",
    ],
)

# The state behind the commands, the library the rest of OpenROAD uses.
cc_library(
    name = "pex",
    srcs = ["src/Pex.cpp"],
    hdrs = ["include/pex/Pex.h"],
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
    includes = ["include"],
    visibility = ["//:__subpackages__"],
    deps = [":options"],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakePex.cpp",
        ":swig",
        ":tcl",
    ],
    hdrs = ["include/pex/MakePex.h"],
    includes = ["include"],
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
    srcs = ["src/Pex.tcl"],
    char_array_name = "pex_tcl_inits",
    namespace = "pex",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/Pex.i",
        "//:error_swig",
    ],
    module = "pex",
    namespace_prefix = "pex",
    root_swig_src = "src/Pex.i",
    swig_includes = ["src"],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "src/Pex-py.i",
        "//:error_swig-py",
    ],
    module = "pex_py",
    root_swig_src = "src/Pex-py.i",
    swig_includes = ["src"],
    visibility = ["//:__subpackages__"],
)

# Compiled into //:_openroad.so with the other Python modules, so that it
# shares the session the Tcl commands use.
python_wrap_library(
    name = "py_wrap",
    deps = [":pex"],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/Pex.tcl",
    ],
    visibility = ["//openroad/pex/test:__pkg__"],
)

exports_files(
    ["README.md"],
    visibility = ["//docs:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/pex/test:__pkg__",
    ],
)
