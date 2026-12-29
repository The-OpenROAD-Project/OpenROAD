# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_python//python:defs.bzl", "py_binary", "py_test")

_GEN_SRCS = [
    "field_types.py",
    "gen.py",
    "helper.py",
    "parser.py",
    "schema_models.py",
]

py_binary(
    name = "gen",
    srcs = _GEN_SRCS,
    args = ["--clang-format=$(rootpath //bazel:clang-format)"],
    data = ["//bazel:clang-format"],
    imports = ["."],
    deps = ["@openroad-pip//jinja2"],
)

py_test(
    name = "odb_generated_test",
    size = "small",
    srcs = _GEN_SRCS + ["odb_generated_test.py"],
    args = ["--clang-format=$(rootpath //bazel:clang-format)"],
    data = [
        "schema.json",
        "//:.clang-format",
        "//bazel:clang-format",
        "//openroad/odb:include/odb/dbCompare.inc",
        "//openroad/odb:odb_public_headers",
        "//openroad/odb/src/db:db_srcs",
    ] + glob([
        "schema/**/*.json",
        "templates/**",
    ]),
    imports = ["."],
    deps = ["@openroad-pip//jinja2"],
)
