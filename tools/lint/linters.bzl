# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, Precision Innovations Inc.

"""Lint aspect declarations for OpenROAD."""

load("@aspect_rules_lint//lint:clang_tidy.bzl", "lint_clang_tidy_aspect")
load("@aspect_rules_lint//lint:eslint.bzl", "lint_eslint_aspect")
load("@aspect_rules_lint//lint:lint_test.bzl", "lint_test")

clang_tidy = lint_clang_tidy_aspect(
    binary = Label("//tools/lint:clang_tidy"),
    global_config = [Label("//:.clang-tidy")],
    # Defer header filtering to ExcludeHeaderFilterRegex in //:.clang-tidy.
    lint_target_headers = False,
    angle_includes_are_system = False,
    # The default kinds leave out tests.
    rule_kinds = ["cc_binary", "cc_library", "cc_test"],
)

eslint = lint_eslint_aspect(
    binary = Label("//openroad/web/test:eslint"),
    configs = [Label("//openroad/web:eslint_config")],
)

eslint_test = lint_test(aspect = eslint)
