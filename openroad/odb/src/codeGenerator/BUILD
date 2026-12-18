# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_python//python:defs.bzl", "py_binary", "py_test")

# Regenerate the ODB sources in the source tree:
#   bazelisk run //openroad/odb/src/codeGenerator:gen
# It reads the schema and templates from the source tree, and formats the
# output with the clang-format that //:fmt_cc_test uses.
py_binary(
    name = "gen",
    srcs = [
        "field_types.py",
        "gen.py",
        "helper.py",
        "parser.py",
        "schema_models.py",
    ],
    args = ["--clang-format=$(rootpath //bazel:clang-format)"],
    data = ["//bazel:clang-format"],
    imports = ["."],
    deps = ["@openroad-pip//jinja2"],
)

py_test(
    name = "odb_generated_test",
    srcs = [
        "field_types.py",
        "gen.py",
        "helper.py",
        "odb_generated_test.py",
        "parser.py",
        "schema_models.py",
    ],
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
