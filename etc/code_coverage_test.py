#!/usr/bin/env python3

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

import coverity_bazel_rules as rules
from coverity_bazel_rules_test import write_fixture_install

# The upload parses the Coverity reply with jq. The Bazel CI image does not
# install jq, so tests that reach that parse run only where jq exists.
requires_jq = unittest.skipUnless(shutil.which("jq"), "jq is not installed")


class CodeCoverageTest(unittest.TestCase):
    def test_static_captures_the_cli_binary_with_the_coverity_rules(self):
        for mode in ("static", "static-bazel"):
            with self.subTest(mode=mode):
                result, archive_exists, version, commands = self._run(mode)

                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(archive_exists)
                self.assertEqual(version, "0123456789abcdef\n")
                self.assertIn(
                    f"cov-build --dir cov-int --replay-processes={os.cpu_count()}"
                    " --bazel bazelisk build",
                    commands,
                )
                self.assertIn("--inject_repository=rules_coverity=", commands)
                self.assertIn(
                    f"--extra_toolchains=@rules_coverity//coverity:{rules.toolchain()}",
                    commands,
                )
                self.assertIn(
                    "--repo_env=BAZEL_DO_NOT_DETECT_CPP_TOOLCHAIN=0", commands
                )
                self.assertIn("--repo_env=CC=/usr/lib/llvm-18/bin/clang ", commands)
                self.assertIn("--repo_env=CXX=/usr/lib/llvm-18/bin/clang++ ", commands)
                self.assertIn("local_config_cc_toolchains//:all", commands)
                self.assertIn("--features=-parse_headers", commands)
                self.assertIn("--features=-layering_check", commands)
                self.assertIn("--config=no-werror", commands)
                self.assertIn("--//:platform=cli -- //:openroad_unstamped", commands)

    def test_static_records_the_selected_host_compiler(self):
        result, _, _, commands = self._run(
            "static", extra_env={"COVERITY_CC": "/opt/llvm/bin/clang"}
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("--repo_env=CC=/opt/llvm/bin/clang ", commands)
        self.assertIn("--repo_env=CXX=/opt/llvm/bin/clang++ ", commands)

    def test_static_limits_the_replay_processes(self):
        result, _, _, commands = self._run("static", extra_env={"COVERITY_JOBS": "24"})

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("cov-build --dir cov-int --replay-processes=24 --bazel", commands)

    def test_no_argument_shows_usage(self):
        result, archive_exists, _, commands = self._run(None)

        self.assertEqual(result.returncode, 1)
        self.assertIn("usage:", result.stdout)
        self.assertFalse(archive_exists)
        self.assertEqual(commands, "")

    def test_static_fails_when_capture_percentage_is_missing(self):
        result, archive_exists, version, _ = self._run(
            "static", build_log="no summary\n"
        )

        self.assertEqual(result.returncode, 1)
        self.assertFalse(archive_exists)
        self.assertIsNone(version)
        self.assertIn("Only got 0%", result.stdout)

    def test_static_fails_when_coverity_bazel_rules_are_missing(self):
        result, archive_exists, _, commands = self._run("static", cov_rules=False)

        self.assertEqual(result.returncode, 1)
        self.assertFalse(archive_exists)
        self.assertIn("rules_coverity.tar.gz does not exist", result.stderr)
        self.assertNotIn("cov-build", commands)

    def test_static_fails_when_capture_percentage_is_low(self):
        result, archive_exists, version, _ = self._run(
            "static", build_log="Emitted 84 compilation units (84%)\n"
        )

        self.assertEqual(result.returncode, 1)
        self.assertFalse(archive_exists)
        self.assertIsNone(version)
        self.assertIn("Only got 84%", result.stdout)

    @requires_jq
    def test_upload_reuses_the_archive_without_running_a_capture(self):
        result, archive_exists, version, commands = self._run(
            "upload",
            artifact=True,
            version_file="fedcba9876543210\n",
            skip_upload=False,
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(archive_exists)
        self.assertEqual(version, "fedcba9876543210\n")
        self.assertNotIn("cov-build", commands)
        self.assertIn("version=fedcba9876543210", commands)
        self.assertIn("--upload-file openroad.tgz", commands)
        self.assertIn("builds/825340/enqueue", commands)
        # curl 7.68 (Ubuntu 20.04) does not support --fail-with-body.
        self.assertNotIn("--fail-with-body", commands)

    @requires_jq
    def test_upload_accepts_a_version_for_a_legacy_archive(self):
        result, _, version, commands = self._run(
            "upload",
            artifact=True,
            version_arg="a432b134015160dd",
            skip_upload=False,
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNone(version)
        self.assertIn("version=a432b134015160dd", commands)

    def test_upload_requires_an_archive(self):
        result, _, _, commands = self._run(
            "upload", version_file="fedcba9876543210\n", skip_upload=False
        )

        self.assertEqual(result.returncode, 1)
        self.assertIn("openroad.tgz does not exist", result.stderr)
        self.assertNotIn("curl", commands)

    def test_upload_requires_jq(self):
        result, _, _, commands = self._run(
            "upload",
            artifact=True,
            version_file="fedcba9876543210\n",
            skip_upload=False,
            hide_jq=True,
        )

        self.assertEqual(result.returncode, 1)
        self.assertIn("jq is required", result.stderr)
        self.assertNotIn("curl", commands)

    @requires_jq
    def test_plain_text_initialization_error_is_reported(self):
        message = (
            "Your build is already in the queue for analysis. "
            "Please wait before uploading another build.\n"
        )
        result, archive_exists, version, commands = self._run(
            "static",
            skip_upload=False,
            init_response=message,
        )

        self.assertEqual(result.returncode, 1)
        self.assertTrue(archive_exists)
        self.assertEqual(version, "0123456789abcdef\n")
        self.assertIn(
            f"Coverity build initialization failed: {message.strip()}", result.stderr
        )
        self.assertNotIn("parse error", result.stderr)
        self.assertNotIn("--upload-file", commands)

    def _run(
        self,
        mode,
        build_log="Emitted 100 compilation units (100%)\n",
        *,
        artifact=False,
        version_file=None,
        version_arg=None,
        skip_upload=True,
        hide_jq=False,
        cov_rules=True,
        init_response='{"url":"https://upload.example/build","build_id":825340}\n',
        extra_env=None,
    ):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            etc = root / "repo" / "etc"
            fake_bin = root / "bin"
            etc.mkdir(parents=True)
            fake_bin.mkdir()

            script = etc / "CodeCoverage.sh"
            for name in ("CodeCoverage.sh", "coverity_bazel_rules.py"):
                shutil.copy2(Path(__file__).with_name(name), etc / name)
            # The script finds the rules tarball relative to cov-build.
            if cov_rules:
                write_fixture_install(fake_bin.parent)

            command_log = root / "commands.log"
            self._write_executable(
                fake_bin / "bazelisk",
                '#!/bin/sh\nprintf "bazelisk %s\\n" "$*" >> "$COMMAND_LOG"\n',
            )
            self._write_executable(
                fake_bin / "cov-build",
                """#!/bin/sh
printf 'cov-build %s\n' "$*" >> "$COMMAND_LOG"
mkdir -p cov-int
cat "$BUILD_LOG_SOURCE" > cov-int/build-log.txt
""",
            )
            build_log_source = root / "build-log.txt"
            build_log_source.write_text(build_log)
            self._write_executable(
                fake_bin / "git",
                '#!/bin/sh\nprintf "0123456789abcdef\\n"\n',
            )
            self._write_executable(
                fake_bin / "curl",
                """#!/bin/sh
printf 'curl %s\n' "$*" >> "$COMMAND_LOG"
case "$*" in
    *builds/init*) printf '%s' "$COVERITY_INIT_RESPONSE" ;;
esac
""",
            )
            repo = root / "repo"
            if artifact:
                (repo / "openroad.tgz").write_bytes(b"coverity archive")
            if version_file is not None:
                (repo / "openroad.version").write_text(version_file)

            env = os.environ.copy()
            env["COMMAND_LOG"] = str(command_log)
            env["BUILD_LOG_SOURCE"] = str(build_log_source)
            env["COVERITY_INIT_RESPONSE"] = init_response
            env.pop("COVERITY_CC", None)
            env.update(extra_env or {})
            if hide_jq:
                # Expose only the tools that the upload path runs before
                # it needs jq.
                tools = root / "tools"
                tools.mkdir()
                for name in ("bash", "env", "dirname", "readlink"):
                    (tools / name).symlink_to(shutil.which(name))
                env["PATH"] = f"{fake_bin}:{tools}"
            else:
                env["PATH"] = f"{fake_bin}:{env['PATH']}"
            if skip_upload:
                env["SKIP_COVERITY_UPLOAD"] = "1"
            else:
                env.pop("SKIP_COVERITY_UPLOAD", None)

            args = [script] if mode is None else [script, mode, "unused-test-token"]
            if version_arg is not None:
                args.append(version_arg)

            result = subprocess.run(
                args,
                cwd=repo,
                env=env,
                capture_output=True,
                text=True,
            )

            commands = command_log.read_text() if command_log.exists() else ""
            archive = repo / "openroad.tgz"
            version_path = repo / "openroad.version"
            version = version_path.read_text() if version_path.exists() else None
            return result, archive.is_file(), version, commands

    @staticmethod
    def _write_executable(path, content):
        path.write_text(content)
        path.chmod(path.stat().st_mode | stat.S_IXUSR)


class DynamicCoverageTest(unittest.TestCase):
    """Runs `CodeCoverage.sh dynamic` with fake Bazel and lcov tools."""

    COVERAGE = "bazelisk [coverage] [--config=coverage] [--test_output=errors]"
    SKIP_OPENSTA = "[-//openroad/sta/...]"
    FULL_TREE = f"{COVERAGE} [//openroad/...] [--] {SKIP_OPENSTA}"

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.repo = root / "repo"
        self.report = self.repo / "coverage-output"
        self.command_log = root / "commands.log"
        self.bin = root / "bin"
        self.bin.mkdir()
        (self.repo / "etc").mkdir(parents=True)
        self.script = self.repo / "etc" / "CodeCoverage.sh"
        shutil.copy2(Path(__file__).with_name("CodeCoverage.sh"), self.script)

        # An earlier run left this data. Bazel outputs are read-only.
        combined = root / "bazel-out" / "_coverage" / "_coverage_report.dat"
        combined.parent.mkdir(parents=True)
        combined.write_text("SF:old.cpp\n")
        combined.chmod(0o444)

        # PATH holds only these tools, so an installed lcov cannot hide a
        # missing one.
        for name in (
            "bash",
            "cat",
            "chmod",
            "cp",
            "dirname",
            "env",
            "mkdir",
            "mktemp",
            "readlink",
            "rm",
        ):
            (self.bin / name).symlink_to(shutil.which(name))
        log = """#!/usr/bin/env bash
{ printf '%s' "${0##*/}"; printf ' [%s]' "$@"; echo; } >> "$COMMAND_LOG"
"""
        self._write_tool(
            "bazelisk",
            log + """case "$1" in
    coverage)
        if [[ "$*" != *--combined_report=none* ]]; then
            echo "SF:openroad/utl/src/Logger.cpp" \
                > "$BAZEL_OUTPUT_PATH/_coverage/_coverage_report.dat"
        fi
        exit "$BAZEL_EXIT"
        ;;
    info) echo "$BAZEL_OUTPUT_PATH" ;;
esac
""",
        )
        self._write_tool("lcov", log + 'echo "filtered" >> "$2"\n')
        self._write_tool(
            "genhtml",
            log + """if [[ "$1" == */empty.info ]]; then
    echo "genhtml: ERROR: (corrupt) unable to read trace file" >&2
    exit 1
fi
cat "$1" > coverage-output/index.html
""",
        )
        self.env = {
            "PATH": str(self.bin),
            "COMMAND_LOG": str(self.command_log),
            "BAZEL_OUTPUT_PATH": str(root / "bazel-out"),
        }

    def _write_tool(self, name, content):
        path = self.bin / name
        path.write_text(content)
        path.chmod(0o755)

    def _run(self, *args, bazel_exit=0):
        return subprocess.run(
            [self.script, "dynamic", *args],
            cwd=self.repo,
            env={**self.env, "BAZEL_EXIT": str(bazel_exit)},
            capture_output=True,
            text=True,
        )

    def _commands(self):
        if not self.command_log.exists():
            return []
        return self.command_log.read_text().splitlines()

    def _write_old_report(self):
        self.report.mkdir()
        (self.report / "index.html").write_text("old")
        (self.report / "old.html").write_text("old")

    def test_renders_the_filtered_report(self):
        result = self._run("//openroad/utl/...")

        self.assertEqual(result.returncode, 0, result.stderr)
        expected = "SF:openroad/utl/src/Logger.cpp\nfiltered\n"
        self.assertEqual((self.report / "main_coverage.info").read_text(), expected)
        self.assertEqual((self.report / "index.html").read_text(), expected)

    def test_passes_the_required_flags_to_lcov_and_genhtml(self):
        result = self._run()

        self.assertEqual(result.returncode, 0, result.stderr)
        info = "coverage-output/main_coverage.info"
        self.assertEqual(
            self._commands()[1:],
            [
                "bazelisk [info] [output_path]",
                self.FULL_TREE,
                f"lcov [--remove] [{info}] [external/*] [*/external/*]"
                f" [--output-file] [{info}]"
                " [--rc] [derive_function_end_line=0] [--ignore-errors] [unused]",
                f"genhtml [{info}] [--output-directory] [coverage-output]"
                " [--rc] [derive_function_end_line=0] [--ignore-errors] [source,category]",
            ],
        )

    def test_forwards_the_arguments_unchanged_and_in_order(self):
        args = ["--config=ci", "--test_env=A=b c", "--", "//a/...", "-//a:b"]
        result = self._run(*args)

        self.assertEqual(result.returncode, 0, result.stderr)
        forwarded = " ".join(f"[{arg}]" for arg in args)
        self.assertIn(
            f"{self.COVERAGE} {forwarded} {self.SKIP_OPENSTA}", self._commands()
        )

    def test_adds_a_separator_before_the_opensta_exclusion(self):
        # An argument that only contains " -- " is not a separator.
        args = ["--test_arg=a -- b", "//a/..."]
        result = self._run(*args)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            f"{self.COVERAGE} [--test_arg=a -- b] [//a/...] [--] {self.SKIP_OPENSTA}",
            self._commands(),
        )

    def test_defaults_to_the_full_tree(self):
        result = self._run()

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(self.FULL_TREE, self._commands())

    def test_does_not_print_the_arguments(self):
        for bazel_exit in (0, 1, 3):
            with self.subTest(bazel_exit=bazel_exit):
                result = self._run(
                    "--remote_header=token=secret", bazel_exit=bazel_exit
                )

                self.assertNotIn("secret", result.stdout + result.stderr)

    def test_failed_tests_keep_the_report_and_the_bazel_exit_code(self):
        result = self._run(bazel_exit=3)

        self.assertEqual(result.returncode, 3)
        self.assertTrue((self.report / "index.html").is_file())

    def test_other_bazel_errors_leave_no_report(self):
        self._write_old_report()
        result = self._run(bazel_exit=1)

        self.assertEqual(result.returncode, 1)
        self.assertFalse(self.report.exists())
        self.assertEqual(self._commands()[-1], self.FULL_TREE)

    def test_does_not_render_the_data_of_an_earlier_run(self):
        for bazel_exit, expected in ((0, 1), (3, 3)):
            with self.subTest(bazel_exit=bazel_exit):
                result = self._run("--combined_report=none", bazel_exit=bazel_exit)

                self.assertEqual(result.returncode, expected)
                self.assertIn("no combined coverage data", result.stderr)
                self.assertFalse(self.report.exists())

    def test_removes_files_of_an_earlier_report(self):
        self._write_old_report()
        result = self._run()

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.report / "old.html").exists())

    def test_render_failure_fails_the_run(self):
        for tool in ("genhtml", "lcov"):
            self._write_tool(tool, "#!/usr/bin/env bash\nexit 2\n")
            for bazel_exit, expected in ((0, 2), (3, 3)):
                with self.subTest(tool=tool, bazel_exit=bazel_exit):
                    result = self._run(bazel_exit=bazel_exit)

                    self.assertEqual(result.returncode, expected)
                    self.assertIn("coverage report failed", result.stderr)

    def test_old_genhtml_stops_before_the_tests_run(self):
        self._write_old_report()
        self._write_tool(
            "genhtml",
            "#!/usr/bin/env bash\n"
            "echo 'ERROR: unknown argument for --ignore-errors: category' >&2\n"
            "exit 2\n",
        )
        result = self._run()

        self.assertEqual(result.returncode, 1)
        self.assertIn("Install lcov 2.0 or later", result.stderr)
        self.assertEqual(self._commands(), [])
        self.assertTrue((self.report / "index.html").is_file())

    def test_missing_lcov_stops_before_the_tests_run(self):
        self._write_old_report()
        for tool in ("genhtml", "lcov"):
            with self.subTest(tool=tool):
                (self.bin / tool).unlink()
                result = self._run()

                self.assertEqual(result.returncode, 1)
                self.assertIn(f"{tool} is not on PATH", result.stderr)
                self.assertEqual(self._commands(), [])
                self.assertTrue((self.report / "index.html").is_file())


if __name__ == "__main__":
    unittest.main()
