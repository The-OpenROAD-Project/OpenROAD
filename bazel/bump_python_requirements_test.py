# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
"""Unit tests for bazel/bump_python_requirements.py."""

import datetime as dt
import os
from pathlib import Path
import tempfile
import unittest

import bump_python_requirements as bpr

CUTOFF = dt.datetime(2026, 12, 12, 12, 0, 0, tzinfo=dt.timezone.utc)


class LoosenAndRepinTest(unittest.TestCase):
    def test_loosens_caret_bounds_and_respects_all_hold_forms(self):
        text = (
            "# Header\n"
            "numpy==2.5.5\n"
            "tclint==0.9.0  # inline note\n"
            "# deps-bump: hold (keep aligned with MODULE.bazel pandoc)\n"
            "pypandoc-binary==1.17\n"
            "# deps-bump: hold until sphinx 8 lands\n"
            "sphinx==5.3.0\n"
            "roman==5.2  # deps-bump: hold: pinned\n"
            "# deps-bump: holder note (not a hold directive)\n"
            "myst-parser==4.0.1\n"
            "weird==1!2.0.post1\n"
        )
        loosened, pins, held, warnings = bpr.loosen_requirements_text(text)
        expected = (
            "# Header\n"
            "numpy>=2.5.5,<3\n"
            "tclint>=0.9.0,<0.10  # inline note\n"
            "# deps-bump: hold (keep aligned with MODULE.bazel pandoc)\n"
            "pypandoc-binary==1.17\n"
            "# deps-bump: hold until sphinx 8 lands\n"
            "sphinx==5.3.0\n"
            "roman==5.2  # deps-bump: hold: pinned\n"
            "# deps-bump: holder note (not a hold directive)\n"
            "myst-parser>=4.0.1,<5\n"
            "weird==1!2.0.post1\n"
        )
        self.assertEqual(loosened, expected)
        self.assertEqual(len(pins), 7)
        self.assertEqual(
            held,
            [
                ("pypandoc-binary", "1.17", "keep aligned with MODULE.bazel pandoc"),
                ("sphinx", "5.3.0", "until sphinx 8 lands"),
                ("roman", "5.2", "pinned"),
            ],
        )
        self.assertEqual(len(warnings), 1)
        self.assertIn("weird==1!2.0.post1", warnings[0])

    def test_allow_major_drops_upper_bound(self):
        loosened, _, _, _ = bpr.loosen_requirements_text(
            "sphinx==5.3.0\ntclint==0.9.0\n", allow_major=True
        )
        self.assertEqual(loosened, "sphinx>=5.3.0\ntclint>=0.9.0\n")

    def test_repin_normalizes_pep503_names_and_preserves_formatting(self):
        orig = (
            "# Comment\n"
            "my_pkg.name==1.0.0  # trailing\n"
            "# deps-bump: hold (fixed)\n"
            "held-pkg==2.0.0\n"
        )
        locked = bpr.parse_lockfile(
            "My-Pkg-Name==1.2.3 \\\n    --hash=sha256:aaa\n"
            "held-pkg==9.9.9 \\\n    --hash=sha256:bbb\n"
        )
        updated, bumped = bpr.repin_requirements_text(orig, locked)
        self.assertEqual(
            updated,
            (
                "# Comment\n"
                "my_pkg.name==1.2.3  # trailing\n"
                "# deps-bump: hold (fixed)\n"
                "held-pkg==2.0.0\n"
            ),
        )
        self.assertEqual(bumped, [("my_pkg.name", "1.0.0", "1.2.3")])


class LockDiffAndUpdateAllTest(unittest.TestCase):
    def _make_repo(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        (root / "bazel").mkdir()
        (root / "bazel" / "requirements.in").write_text(
            "roman==5.2\n"
            "# deps-bump: hold (keep aligned with MODULE.bazel pandoc)\n"
            "pypandoc-binary==1.17\n",
            encoding="utf-8",
        )
        (root / "bazel" / "requirements_lock_3_13.txt").write_text(
            "roman==5.2 \\\n    --hash=sha256:old\n"
            "pypandoc-binary==1.17 \\\n    --hash=sha256:p\n",
            encoding="utf-8",
        )
        (root / "bazel" / "requirements_black.in").write_text(
            "black==26.12.0\n", encoding="utf-8"
        )
        (root / "bazel" / "requirements_black_lock_3_13.txt").write_text(
            "black==26.12.0 \\\n    --hash=sha256:b1\n", encoding="utf-8"
        )
        (root / "MODULE.bazel.lock").write_text('{"lock": 1}\n', encoding="utf-8")
        return root

    def test_update_all_runs_two_pass_compile_and_mod_deps(self):
        root = self._make_repo()
        calls = []

        def fake_runner(cmd, cwd):
            self.assertEqual(cwd, root)
            calls.append(cmd)
            if "//bazel:requirements.update" in cmd and "--upgrade" in cmd:
                self.assertIn(
                    "roman>=5.2,<6", (root / "bazel/requirements.in").read_text()
                )
                (root / "bazel/requirements_lock_3_13.txt").write_text(
                    "roman==5.3 \\\n    --hash=sha256:partial\n"
                    "pypandoc-binary==1.17 \\\n    --hash=sha256:p\n",
                    encoding="utf-8",
                )
            elif "//bazel:requirements.update" in cmd:
                self.assertIn(
                    "roman==5.3", (root / "bazel/requirements.in").read_text()
                )
                (root / "bazel/requirements_lock_3_13.txt").write_text(
                    "roman==5.3 \\\n    --hash=sha256:full1 \\\n    --hash=sha256:full2\n"
                    "pypandoc-binary==1.17 \\\n    --hash=sha256:p\n",
                    encoding="utf-8",
                )
            elif cmd[:3] == ["bazel", "mod", "deps"]:
                (root / "MODULE.bazel.lock").write_text(
                    '{"lock": 2}\n', encoding="utf-8"
                )
            return bpr.CommandResult(0)

        body = bpr.update_all(root, cutoff=CUTOFF, bazel="bazel", runner=fake_runner)
        self.assertEqual(len(calls), 5)
        self.assertIn("--pip-args=--uploaded-prior-to=2026-12-12T12:00:00Z", calls[0])
        self.assertEqual(
            calls[1],
            ["bazel", "run", "//bazel:requirements.update", "--", "--no-reuse-hashes"],
        )
        self.assertEqual(
            calls[3],
            [
                "bazel",
                "run",
                "//bazel:requirements_black.update",
                "--",
                "--no-reuse-hashes",
            ],
        )
        self.assertEqual(calls[4], ["bazel", "mod", "deps", "--lockfile_mode=update"])
        self.assertIn("roman==5.3", (root / "bazel/requirements.in").read_text())
        self.assertIn(
            "sha256:full2", (root / "bazel/requirements_lock_3_13.txt").read_text()
        )
        self.assertIn("| `bazel/requirements.in` | `roman` | `5.2` | `5.3` |", body)
        self.assertIn("pypandoc-binary", body)

    def test_skips_file_only_when_probe_confirms_cutoff_miss(self):
        root = self._make_repo()
        probe_calls = []

        def fake_runner(cmd, cwd):
            if (
                "//bazel:requirements_black.update" in cmd
                and "--upgrade" in cmd
                and "--dry-run" not in cmd
            ):
                return bpr.CommandResult(
                    2,
                    "ERROR: No matching distribution found for black<27,>=26.12.0",
                )
            if "--dry-run" in cmd:
                probe_calls.append(cmd)
                self.assertEqual(
                    (root / "bazel/requirements_black.in").read_text(),
                    "black==26.12.0\n",
                )
                return bpr.CommandResult(0)
            return bpr.CommandResult(0)

        body = bpr.update_all(root, cutoff=CUTOFF, bazel="bazel", runner=fake_runner)
        self.assertEqual(
            probe_calls,
            [
                [
                    "bazel",
                    "run",
                    "//bazel:requirements_black.update",
                    "--",
                    "--upgrade",
                    "--dry-run",
                ]
            ],
        )
        self.assertEqual(
            (root / "bazel/requirements_black.in").read_text(), "black==26.12.0\n"
        )
        self.assertIn("Skipped requirement files", body)
        self.assertIn("bazel/requirements_black.in", body)
        self.assertTrue(
            bpr.is_cutoff_miss_for_existing_pin(
                "ERROR: No matching distribution found for pypandoc-binary==1.17",
                [bpr.Pin(0, "pypandoc_binary", "1.17", held=True)],
            )
        )
        self.assertFalse(
            bpr.is_cutoff_miss_for_existing_pin(
                "ERROR: No matching distribution found for blacksmith==26.12.0",
                [bpr.Pin(0, "black", "26.12.0")],
            )
        )
        self.assertFalse(
            bpr.is_cutoff_miss_for_existing_pin(
                "ERROR: No matching distribution found for black<27,>=26.12.0.1",
                [bpr.Pin(0, "black", "26.12.0")],
            )
        )

    def test_outage_with_no_matching_distribution_raises(self):
        root = self._make_repo()

        def fake_runner(cmd, cwd):
            if "//bazel:requirements_black.update" in cmd:
                return bpr.CommandResult(
                    2,
                    "WARNING: Retrying (Retry(total=0)) after connection broken\n"
                    "ERROR: No matching distribution found for black<27,>=26.12.0",
                )
            return bpr.CommandResult(0)

        with self.assertRaisesRegex(RuntimeError, "cooldown compile failed"):
            bpr.update_all(root, cutoff=CUTOFF, bazel="bazel", runner=fake_runner)

        def fake_probe_fail(cmd, cwd):
            if "//bazel:requirements_black.update" in cmd and "--dry-run" in cmd:
                return bpr.CommandResult(2, "Index unavailable")
            if "//bazel:requirements_black.update" in cmd and "--upgrade" in cmd:
                return bpr.CommandResult(
                    2,
                    "ERROR: No matching distribution found for black<27,>=26.12.0",
                )
            return bpr.CommandResult(0)

        with self.assertRaisesRegex(RuntimeError, "cooldown compile failed"):
            bpr.update_all(root, cutoff=CUTOFF, bazel="bazel", runner=fake_probe_fail)

    def test_restores_all_managed_files_on_mod_deps_failure_and_interrupt(self):
        root = self._make_repo()
        orig_req = (root / "bazel/requirements.in").read_text()
        orig_lock = (root / "bazel/requirements_lock_3_13.txt").read_text()
        orig_mod = (root / "MODULE.bazel.lock").read_text()

        def fake_mod_fail(cmd, cwd):
            if "//bazel:requirements.update" in cmd and "--upgrade" in cmd:
                (root / "bazel/requirements_lock_3_13.txt").write_text(
                    "roman==5.3 \\\n    --hash=sha256:new\n"
                    "pypandoc-binary==1.17 \\\n    --hash=sha256:p\n",
                    encoding="utf-8",
                )
            elif cmd[:3] == ["bazel", "mod", "deps"]:
                (root / "MODULE.bazel.lock").write_text(
                    '{"lock": "corrupt"}\n', encoding="utf-8"
                )
                return bpr.CommandResult(36, "Transient Bazel infra failure")
            return bpr.CommandResult(0)

        with self.assertRaisesRegex(RuntimeError, "exit 36"):
            bpr.update_all(root, cutoff=CUTOFF, bazel="bazel", runner=fake_mod_fail)

        self.assertEqual((root / "bazel/requirements.in").read_text(), orig_req)
        self.assertEqual(
            (root / "bazel/requirements_lock_3_13.txt").read_text(), orig_lock
        )
        self.assertEqual((root / "MODULE.bazel.lock").read_text(), orig_mod)

        def fake_interrupt(cmd, cwd):
            raise KeyboardInterrupt()

        with self.assertRaises(KeyboardInterrupt):
            bpr.update_all(root, cutoff=CUTOFF, bazel="bazel", runner=fake_interrupt)

        self.assertEqual((root / "bazel/requirements.in").read_text(), orig_req)

    def test_main_uses_build_workspace_directory_on_dry_run(self):
        root = self._make_repo()
        body_out = root / "out" / "body.md"
        old_ws = os.environ.get("BUILD_WORKSPACE_DIRECTORY")
        os.environ["BUILD_WORKSPACE_DIRECTORY"] = str(root)
        try:
            rc = bpr.main(["--dry-run", "--body-out", str(body_out)])
        finally:
            if old_ws is None:
                os.environ.pop("BUILD_WORKSPACE_DIRECTORY", None)
            else:
                os.environ["BUILD_WORKSPACE_DIRECTORY"] = old_ws
        self.assertEqual(rc, 0)
        self.assertIn("pypandoc-binary", body_out.read_text())


if __name__ == "__main__":
    unittest.main()
