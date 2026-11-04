#!/usr/bin/env python3

import io
import tarfile
import tempfile
import unittest
from pathlib import Path

import coverity_bazel_rules as rules


def write_fixture_install(install_dir, package_files=None):
    """Create a fake Coverity install with a rules tarball.

    The package files hold every patch anchor once, so the real helper runs
    against them. Callers override files to simulate another release.
    """
    files = {"MODULE.bazel": 'module(name="rules_coverity", version="2024.12.1")\n'}
    for name, old, _ in rules.PATCHES:
        files.setdefault(name, "")
        if old not in files[name]:
            files[name] += old
    files.update(package_files or {})

    tarball = Path(install_dir) / rules.RULES_TARBALL
    tarball.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tarball, "w:gz") as archive:
        for name, text in files.items():
            data = text.encode()
            info = tarfile.TarInfo(f"{rules.PACKAGE}/{name}")
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
    return tarball


class CoverityBazelRulesTest(unittest.TestCase):
    def test_prepare_patches_the_rules_and_returns_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            install = Path(tmp) / "cov"
            output = Path(tmp) / "rules"
            write_fixture_install(install)

            flags = rules.prepare(install, output)

            self.assertEqual(
                flags,
                [
                    f"--inject_repository=rules_coverity={output}",
                    f"--extra_toolchains=@rules_coverity//coverity:{rules.toolchain()}",
                ],
            )
            self.assertTrue((output / "MODULE.bazel").is_file())
            package = output / "coverity"
            self.assertIn(
                'load("@rules_cc//cc:defs.bzl", "CcToolchainConfigInfo")',
                (package / "toolchains.bzl").read_text(),
            )
            self.assertIn(
                'load("@rules_cc//cc:defs.bzl", "cc_toolchain")',
                (package / "BUILD").read_text(),
            )
            aspect = (package / "generate_build_json.bzl").read_text()
            self.assertIn('load("@rules_cc//cc/common:cc_common.bzl"', aspect)
            self.assertIn('fragments=["cpp"]', aspect)
            self.assertNotIn("xcode", aspect)
            self.assertNotIn("apple", aspect)
            self.assertIn("def cov_argv(argv):", aspect)
            self.assertIn('"\\n".join(cov_argv(action.argv) + [""])', aspect)
            self.assertIn("def header_inputs(tgt, ctx):", aspect)
            self.assertIn("transitive=header_inputs(tgt, ctx)", aspect)
            self.assertIn("+ [action.inputs for action in relevant_actions]", aspect)

    def test_prepare_replaces_a_previous_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            install = Path(tmp) / "cov"
            output = Path(tmp) / "rules"
            write_fixture_install(install)
            stale = output / "coverity" / "stale.bzl"
            stale.parent.mkdir(parents=True)
            stale.write_text("old\n")

            rules.prepare(install, output)

            self.assertFalse(stale.exists())

    def test_prepare_rejects_a_missing_tarball(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(rules.RulesError) as raised:
                rules.prepare(Path(tmp) / "cov", Path(tmp) / "rules")

            self.assertIn("rules_coverity.tar.gz does not exist", str(raised.exception))

    def test_prepare_rejects_an_unknown_release(self):
        with tempfile.TemporaryDirectory() as tmp:
            install = Path(tmp) / "cov"
            write_fixture_install(
                install, {"generate_build_json.bzl": "# a newer release\n"}
            )

            with self.assertRaises(rules.RulesError) as raised:
                rules.prepare(install, Path(tmp) / "rules")

            self.assertIn(
                "unexpected coverity/generate_build_json.bzl", str(raised.exception)
            )

    def test_toolchain_follows_the_host(self):
        self.assertEqual(rules.toolchain("Linux", "x86_64"), "coverity_linux_toolchain")
        self.assertEqual(
            rules.toolchain("Darwin", "arm64"), "coverity_macos_arm_toolchain"
        )
        with self.assertRaises(rules.RulesError):
            rules.toolchain("Windows", "AMD64")

    def test_main_prints_flags_and_reports_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            install = Path(tmp) / "cov"
            write_fixture_install(install)

            self.assertEqual(rules.main([str(install), str(Path(tmp) / "rules")]), 0)
            self.assertEqual(rules.main([str(Path(tmp) / "none"), tmp]), 1)


if __name__ == "__main__":
    unittest.main()
