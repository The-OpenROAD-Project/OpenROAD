# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""cc_test that always builds itself and its deps under --config=tsan."""

load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("@with_cfg.bzl", "with_cfg")

# Mirrors the build:tsan settings in .bazelrc; keep the two in sync.
_builder = with_cfg(cc_test)
_builder.set(Label("@llvm//config:tsan"), True)
_builder.set("strip", "never")
_builder.extend("copt", ["-DTHREAD_SANITIZER", "-O1", "-g", "-gz=zlib"])
_builder.extend("linkopt", ["-gz=zlib"])
_builder.set("custom_malloc", Label("@bazel_tools//tools/cpp:malloc"))
_builder.extend(
    "per_file_copt",
    [".*external/openmp[+]/.*@-fno-sanitize=thread"],
)

# The internal rule must stay a global so Bazel exports it.
# buildifier: disable=unused-variable
_tsan_cc_test, _tsan_cc_test_internal = _builder.build()

def tsan_cc_test(name, env = {}, **kwargs):
    _tsan_cc_test(
        name = name,
        env = {"TSAN_OPTIONS": "ignore_noninstrumented_modules=1"} | env,
        **kwargs
    )
