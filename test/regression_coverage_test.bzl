# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Analysis test for the coverage tools of regression_rule_test.

A regression without these tools passes under `bazel coverage` and writes an
empty report, so no other check fails when they go missing.
"""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load(":regression.bzl", "regression_rule_test")

# Stands in for Bazel's LCOV merger, a Java binary. With the real one, every
# `bazel test //...` would download a JDK to analyze this test.
_MERGER = Label("//bazel:stamp_version")

def _coverage_tools_test_impl(ctx):
    env = analysistest.begin(ctx)
    runners = [
        action
        for action in analysistest.target_actions(env)
        if action.mnemonic == "TestRunner"
    ]
    asserts.true(env, len(runners) > 0, "the subject has no test action")
    inputs = [f.path for f in runners[0].inputs.to_list()] if runners else []

    for tool in ["/collect_cc_coverage.sh", "/" + _MERGER.name]:
        asserts.true(
            env,
            any([path.endswith(tool) for path in inputs]),
            "the test action does not get %s under coverage" % tool,
        )
    return analysistest.end(env)

_coverage_tools_test = analysistest.make(
    _coverage_tools_test_impl,
    config_settings = {
        "//command_line_option:collect_code_coverage": "1",
        "//command_line_option:coverage_output_generator": str(_MERGER),
        "//command_line_option:coverage_report_generator": str(_MERGER),
    },
)

def regression_coverage_test(name):
    """Checks that a regression can report coverage. Runs no regression.

    Args:
        name: Name of the generated test target.
    """
    regression_rule_test(
        name = name + "_subject",
        bazel_test_sh = "//test:bazel_test.sh",
        # The subject is only analyzed, so any executable but _MERGER will do.
        openroad = "//bazel:manpages_impl",
        regression_test = "//test:regression_test.sh",
        tags = ["manual"],
        test_file = "//test:regression_test.sh",
        test_name = name,
    )
    _coverage_tools_test(
        name = name,
        target_under_test = ":" + name + "_subject",
    )
