# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Runs each module's README/messages check with shared Python scripts."""

load("//test:regression.bzl", "doc_check_rule_test")

def readme_msgs_check_test(name, data = [], tags = [], **kwargs):
    """Checks README/man-page generation and compares its log with `<name>.ok`.

    Args:
        name: The base test name, e.g. "ant_readme_msgs_check".
        data: The module's doc_files and generated messages_txt targets.
        tags: Additional test tags.
        **kwargs: Common test attributes, such as visibility.
    """
    doc_check_rule_test(
        name = name + "-py_test",
        test_name = name,
        shared_test_file = "//docs/src/scripts:readme_msgs_check.py",
        shared_scripts = [
            "//docs/src/scripts:extract_utils.py",
            "//docs/src/scripts:manpage.py",
            "//docs/src/scripts:md_roff_compat.py",
        ],
        data = [name + ".ok"] + data,
        bazel_test_sh = "//test:bazel_test.sh",
        regression_test = "//test:regression_test.sh",
        tags = tags + ["doc_check"],
        **kwargs
    )
