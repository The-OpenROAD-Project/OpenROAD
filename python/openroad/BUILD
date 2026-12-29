load("@rules_python//python:defs.bzl", "py_library", "py_test")

# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2025, The OpenROAD Authors
load("@rules_python//python:packaging.bzl", "py_package", "py_wheel")
load("//test:regression.bzl", "regression_test")

package(features = ["layering_check"])

# Included by //:openroad_py, so cannot depend on it.
py_library(
    name = "package",
    srcs = [
        "__init__.py",
        "odb.py",
        "utl.py",
    ],
    imports = [".."],
    visibility = ["//:__pkg__"],
    deps = ["//python/modules"],
)

alias(
    name = "openroadpy",
    actual = "//:openroad_py",
    visibility = ["//visibility:public"],
)

regression_test(
    name = "tech_lifecycle",
    check_log = False,
)

py_package(
    name = "openroad_pkg",
    deps = [
        ":openroadpy",
    ],
)

py_wheel(
    name = "openroad_wheel",
    abi = "abi3",
    distribution = "openroad",
    homepage = "https://github.com/The-OpenROAD-Project/OpenROAD",
    platform = "linux_x86_64",
    python_requires = ">=3.10",
    python_tag = "cp310",
    # Place openroad/ and per-tool shims at wheel root; keep extension openroad/<tool> paths.
    strip_path_prefixes = [
        "python/modules/",
        "python/",
    ],
    version = "0.0.1",
    deps = [
        ":openroad_pkg",
    ],
)

py_test(
    name = "openroad_test",
    size = "small",
    srcs = ["openroad_test.py"],
    deps = [":openroadpy"],
)

py_test(
    name = "wheel_test",
    size = "small",
    srcs = ["wheel_test.py"],
    data = [":openroad_wheel"],
)

py_test(
    name = "modules_test",
    size = "small",
    srcs = ["modules_test.py"],
    data = [
        "//openroad/ant/test:ant_check.def",
        "//openroad/ant/test:ant_check.lef",
    ],
    deps = [":openroadpy"],
)
