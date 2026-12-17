# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Lists the Tcl regressions of the pinned OpenSTA for //test/opensta.

A BUILD file cannot glob another repository, so this repository rule
reads @opensta's tree and writes the list to @opensta_tests//:tests.bzl.
It runs again when @opensta changes.
"""

def _names(directory, suffix):
    """Returns the sorted names, without suffix, of directory's files ending in suffix."""
    if not directory.exists:
        return []
    return sorted([
        entry.basename.removesuffix(suffix)
        for entry in directory.readdir()
        if entry.basename.endswith(suffix)
    ])

def _opensta_tests_impl(rctx):
    root = rctx.path(Label("@opensta//:MODULE.bazel")).dirname
    rctx.watch_tree(root)
    tests = []

    # test/ registers each .ok that has a matching .tcl; it passes by exit
    # code, except liberty_binary*, which also diffs its .ok.
    test_tcls = _names(root.get_child("test"), ".tcl")
    for name in _names(root.get_child("test"), ".ok"):
        if name in test_tcls:
            tests.append(("test/" + name, name.startswith("liberty_binary")))

    # <module>/test diffs each test's log against its .ok.
    for module in sorted([entry.basename for entry in root.readdir()]):
        if module != "test":
            for name in _names(root.get_child(module).get_child("test"), ".ok"):
                tests.append((module + "/test/" + name, True))

    # examples/ pass by exit code.
    for name in _names(root.get_child("examples"), ".tcl"):
        tests.append(("examples/" + name, False))

    rctx.file("BUILD.bazel", "")
    rctx.file(
        "tests.bzl",
        "\"\"\"OpenSTA's Tcl regressions: (path without .tcl, diff the log against .ok).\"\"\"\n\n" +
        "OPENSTA_TESTS = [\n" +
        "".join(["    ({}, {}),\n".format(repr(path), check_log) for path, check_log in tests]) +
        "]\n",
    )

opensta_tests = repository_rule(
    implementation = _opensta_tests_impl,
    doc = "Lists the Tcl regressions of @opensta in tests.bzl.",
)
