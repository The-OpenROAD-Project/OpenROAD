# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, Precision Innovations Inc.

"""Tests for clang_tidy_targets."""

import json
import unittest
from unittest import mock

import clang_tidy_targets as ctt


def rule(name, kind="cc_library", **attrs):
    keys = {str: "stringValue", list: "stringListValue", dict: "selectorList"}
    attributes = [{"name": k, keys[type(v)]: v} for k, v in attrs.items()]
    return json.dumps(
        {"rule": {"name": name, "ruleClass": kind, "attribute": attributes}}
    )


class ParseLintActionsTest(unittest.TestCase):
    def test_reads_sources_from_report_paths(self):
        directories = ["bazel-out", "m", "a_rules_lint", "m", "src"]
        fragments = [{"id": 1, "label": directories[0]}]
        for i, label in enumerate(directories[1:], 2):
            fragments.append({"id": i, "label": label, "parentId": i - 1})
        artifacts = []
        for i, name in enumerate(("x.cc", "y.cc"), 6):
            label = f"{name}.AspectRulesLintClangTidy.out"
            fragments.append({"id": i, "label": label, "parentId": 5})
            artifacts.append({"id": i, "pathFragmentId": i})
        graph = {
            "targets": [{"id": 1, "label": "//m:a"}],
            "artifacts": artifacts,
            "pathFragments": fragments,
            "actions": [
                {"targetId": 1, "primaryOutputId": 6},
                {"targetId": 1, "primaryOutputId": 7},
            ],
        }
        self.assertEqual(
            ctt.parse_lint_actions(json.dumps(graph)),
            {"//m:a": {"m/src/x.cc", "m/src/y.cc"}},
        )

    def test_no_actions(self):
        self.assertEqual(ctt.parse_lint_actions("{}"), {})


class ParseTargetsTest(unittest.TestCase):
    LINTED = {"//m:a": {"m/src/a.cc"}}

    def parse(self, *rules):
        return ctt.parse_targets("\n".join(rules), self.LINTED)[0]

    def test_collects_sources_and_headers(self):
        targets = self.parse(
            rule("//m:a", srcs=["//m:src/a.cc", "//m:p.hh"], hdrs=["//m:a.hh"])
        )
        self.assertEqual(targets, {"//m:a": {"m/src/a.cc", "m/p.hh", "m/a.hh"}})

    def test_expands_nested_filegroups(self):
        targets = self.parse(
            rule("//m:a", srcs=["//m:outer"]),
            rule("//m:outer", "filegroup", srcs=["//m:inner"]),
            rule("//m:inner", "filegroup", srcs=["//m:a.hh"]),
        )
        self.assertEqual(targets, {"//m:a": {"m/src/a.cc", "m/a.hh"}})

    def test_reads_headers_in_select(self):
        srcs = {
            "elements": [
                {"entries": [{"stringListValue": ["//m:a.hh"]}]},
                {
                    "entries": [
                        {"stringListValue": ["//m:gpu.hh", "//m:gpu.cc"]},
                        {"stringListValue": ["//m:cpu.hh"]},
                    ]
                },
            ]
        }
        self.assertEqual(
            self.parse(rule("//m:a", srcs=srcs)),
            {"//m:a": {"m/src/a.cc", "m/a.hh", "m/gpu.hh", "m/cpu.hh"}},
        )

    def test_skips_targets_without_lint_actions(self):
        targets = self.parse(rule("//m:gpu", srcs=["//m:gpu.cc"], hdrs=["//m:a.hh"]))
        self.assertEqual(targets, {})

    def test_include_prefix(self):
        for strip in ("//m/src/ir", "src/ir"):
            _, aliases = ctt.parse_targets(
                rule(
                    "//m:ir",
                    hdrs=["//m:src/ir/net.hh"],
                    include_prefix="syn/ir",
                    strip_include_prefix=strip,
                ),
                {},
            )
            self.assertEqual(aliases, {"syn/ir/net.hh": "m/src/ir/net.hh"})

    def test_root_package_label(self):
        self.assertEqual(ctt.label_to_path("//:a.cc"), "a.cc")


class SelectTargetsTest(unittest.TestCase):
    TARGETS = {
        "//m:lib": {"m/lib.cc", "m/lib.hh", "m/private.hh"},
        "//m:user": {"m/user.cc"},
        "//n:far": {"n/far.cc"},
    }
    CONTENTS = {
        "m/lib.cc": '#include "m/lib.hh"\n#include "private.hh"\n',
        "m/lib.hh": "",
        "m/private.hh": "",
        "m/only.hh": "",
        "m/user.cc": '#include "wrap.hh"\n#include "lib.hh"\n',
        "m/wrap.hh": '#include "only.hh"\n',
        "n/far.cc": '#include "m/lib.hh"\n#include <m/only.hh>\n',
        "m/orphan.hh": "",
    }

    def select(self, *changed):
        return ctt.select_targets(changed, self.TARGETS, {}, self.CONTENTS)

    def test_source_selects_its_owner(self):
        self.assertEqual(self.select("m/lib.cc"), (["//m:lib"], []))

    def test_header_leaves_out_downstream_targets(self):
        self.assertEqual(self.select("m/lib.hh"), (["//m:lib"], []))
        self.assertEqual(self.select("m/private.hh"), (["//m:lib"], []))

    def test_header_only_target_adds_nearest_includer(self):
        self.assertEqual(self.select("m/only.hh"), (["//m:user"], []))

    def test_header_covered_by_another_changed_file(self):
        self.assertEqual(self.select("m/only.hh", "n/far.cc"), (["//n:far"], []))

    def test_reports_files_without_a_target(self):
        self.assertEqual(
            self.select("m/orphan.hh", "m/new.cc"),
            ([], ["m/new.cc", "m/orphan.hh"]),
        )

    def test_include_prefix_alias(self):
        includers = ctt.build_includers(
            {"m/a.cc": '#include "syn/net.hh"', "m/src/net.hh": ""},
            {"syn/net.hh": "m/src/net.hh"},
        )
        self.assertEqual(ctt.reaching_sources("m/src/net.hh", includers), {"m/a.cc"})

    def test_include_cycle_ends(self):
        contents = {"m/a.hh": '#include "b.hh"', "m/b.hh": '#include "a.hh"'}
        self.assertEqual(
            ctt.reaching_sources("m/a.hh", ctt.build_includers(contents, {})), set()
        )


class MainTest(unittest.TestCase):
    def test_fails_without_lint_targets(self):
        def run(*cmd):
            return {"git": "openroad/odb/a.cc\0"}.get(cmd[0], "{}" * ("aquery" in cmd))

        argv = ["clang_tidy_targets.py", "base", "head"]
        with mock.patch.object(ctt, "run", run), mock.patch("sys.argv", argv):
            with self.assertRaisesRegex(SystemExit, "No lint targets"):
                ctt.main()


class PathTest(unittest.TestCase):
    def test_scope(self):
        self.assertTrue(ctt.in_scope("openroad/odb/a.cc"))
        self.assertFalse(ctt.in_scope("openroad/sta/a.cc"))
        self.assertFalse(ctt.in_scope("test/a.cc"))

    def test_header_extensions(self):
        self.assertTrue(ctt.is_header("openroad/odb/src/db/dbTable.inc"))
        self.assertFalse(ctt.is_header("openroad/odb/src/db/dbTable.cpp"))

    def test_setup(self):
        self.assertTrue(ctt.is_setup(".clang-tidy"))
        self.assertTrue(ctt.is_setup("tools/lint/linters.bzl"))
        self.assertFalse(ctt.is_setup("openroad/odb/BUILD"))


if __name__ == "__main__":
    unittest.main()
