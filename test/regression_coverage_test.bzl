# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Analysis test for the coverage tools of regression_rule_test.

A regression without these tools passes under `bazel coverage` and writes an
empty report, so no other check fails when they go missing.
"""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load(":regression.bzl", "regression_rule_test")

def _coverage_tools_test_impl(ctx):
    env = analysistest.begin(ctx)
    runners = [
        action
        for action in analysistest.target_actions(env)
        if action.mnemonic == "TestRunner"
    ]
    asserts.equals(env, 1, len(runners))
    inputs = [f.path for f in runners[0].inputs.to_list()] if runners else []

    # The LCOV merger is a Java binary in Bazel's remote_coverage_tools repo.
    for tool in ["/collect_cc_coverage.sh", "remote_coverage_tools/"]:
        asserts.true(
            env,
            any([tool in path for path in inputs]),
            "the test action has no input that matches %s under coverage" % tool,
        )
    return analysistest.end(env)

_coverage_tools_test = analysistest.make(
    _coverage_tools_test_impl,
    config_settings = {"//command_line_option:collect_code_coverage": "1"},
)

def regression_coverage_test(name):
    """Checks that a regression can report coverage. Runs no regression.

    Args:
        name: Name of the generated test target.
    """
    regression_rule_test(
        name = name + "_subject",
        bazel_test_sh = "//test:bazel_test.sh",
        # The subject is only analyzed, so any small executable will do.
        openroad = "//bazel:stamp_version",
        regression_test = "//test:regression_test.sh",
        tags = ["manual"],
        test_file = "//test:regression_test.sh",
        test_name = name,
    )
    _coverage_tools_test(
        name = name,
        target_under_test = ":" + name + "_subject",
    )
