# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2025, Precision Innovations Inc.

load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

exports_files(
    glob(
        include = ["include/odb/*.h"],
    ) + [
        "include/odb/dbCompare.inc",
        "include/odb/dbMap.inc",
    ],
)

filegroup(
    name = "odb_public_headers",
    srcs = glob(["include/odb/*.h"]),
)

# Python targets stay in //openroad/odb so generated openroad.odb.odb_py imports stay stable;
# Tcl SWIG targets live in //openroad/odb/src/swig.
python_wrap_cc(
    name = "swig-py",
    srcs = glob([
        "include/odb/*.h",
    ]) + [
        "//:openroad/Design.i",
        "//:openroad/Exception.i",
        "//openroad/odb/src/swig:swig_imports_py",
    ],
    module = "odb_py",
    root_swig_src = "//openroad/odb/src/swig:common/odb.i",
    swig_includes = [
        "include",
        "src/swig/common",
        "src/swig/python",
    ],
    swig_options = [
        "-w509,503,501,472,467,402,401,317,325,378,383,389,365,362,314,258,240,203,201",
    ],
)

alias(
    name = "odb_py",
    actual = "//:openroad_py",
    visibility = ["//visibility:public"],
)

alias(
    name = "swig",
    actual = "//openroad/odb/src/swig",
)

alias(
    name = "ui",
    actual = "//openroad/odb/src/swig:ui",
)

alias(
    name = "tcl",
    actual = "//openroad/odb/src/swig:tcl",
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "//openroad/odb/src/swig:tcl/odb.tcl",
    ],
    visibility = ["//openroad/odb/test:__pkg__"],
)

messages_txt(
    extra_srcs = [
        "//openroad/odb/src/3dblox:message_srcs",
        "//openroad/odb/src/cdl:message_srcs",
        "//openroad/odb/src/db:message_srcs",
        "//openroad/odb/src/defin:message_srcs",
        "//openroad/odb/src/defout:message_srcs",
        "//openroad/odb/src/gdsin:message_srcs",
        "//openroad/odb/src/gdsout:message_srcs",
        "//openroad/odb/src/lefin:message_srcs",
        "//openroad/odb/src/lefout:message_srcs",
        "//openroad/odb/src/swig:message_srcs",
        "//openroad/odb/src/wireNormalizer:message_srcs",
    ],
    src_patterns = [
        "include/odb/*.h",
    ],
    visibility = [
        "//docs:__pkg__",
        "//openroad/odb/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src/swig/common"],
    local_defines = [],
    deps = ["//openroad/odb/src/swig:swig_common"],
)
