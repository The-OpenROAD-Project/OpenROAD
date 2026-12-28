# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

import json
import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path


class BazelCacheCredHelperTest(unittest.TestCase):
    def setUp(self):
        self._helper = Path(__file__).with_name("bazel-cache-cred-helper")
        self._dockerfile = Path(__file__).resolve().parents[1] / "Dockerfile"

    def _run_helper(
        self,
        secret_path,
        *,
        args=("get",),
        stdin_text='{"uri":"grpcs://cache.example.test:443"}\n',
    ):
        env = dict(os.environ)
        env["BAZEL_CACHE_AUTH_FILE"] = str(secret_path)
        return subprocess.run(
            [str(self._helper), *args],
            input=stdin_text,
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_helper_is_executable(self):
        self.assertTrue(self._helper.is_file(), f"missing {self._helper}")
        self.assertTrue(self._helper.stat().st_mode & stat.S_IXUSR)

    def test_present_token_without_newline(self):
        with tempfile.TemporaryDirectory() as tmp:
            secret = Path(tmp) / "token"
            secret.write_bytes(b"eyJhbGciOiJFZERTQSJ9.payload.sig")
            res = self._run_helper(secret)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            self.assertEqual(
                json.loads(res.stdout),
                {
                    "headers": {
                        "Authorization": ["Bearer eyJhbGciOiJFZERTQSJ9.payload.sig"]
                    }
                },
            )

    def test_token_with_trailing_newlines(self):
        for raw in (
            b"secret-token-lf\n",
            b"secret-token-crlf\r\n",
            b"secret-token-multi\n\n",
        ):
            expected = raw.decode().rstrip("\r\n")
            with self.subTest(raw=raw), tempfile.TemporaryDirectory() as tmp:
                secret = Path(tmp) / "token"
                secret.write_bytes(raw)
                res = self._run_helper(secret)
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual(res.stderr, "")
                self.assertEqual(
                    json.loads(res.stdout),
                    {"headers": {"Authorization": [f"Bearer {expected}"]}},
                )

    def test_empty_and_whitespace_only_files_return_empty_json(self):
        for raw in (b"", b"\n", b"\r\n", b"   \n"):
            with self.subTest(raw=raw), tempfile.TemporaryDirectory() as tmp:
                secret = Path(tmp) / "token"
                secret.write_bytes(raw)
                res = self._run_helper(secret)
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual(res.stderr, "")
                self.assertEqual(json.loads(res.stdout), {})

    def test_missing_file_returns_empty_json(self):
        with tempfile.TemporaryDirectory() as tmp:
            res = self._run_helper(Path(tmp) / "does-not-exist")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, "")
            self.assertEqual(json.loads(res.stdout), {})

    def test_inherited_shell_options_do_not_show_the_token(self):
        with tempfile.TemporaryDirectory() as tmp:
            # A relative name that cat would read as an option.
            (Path(tmp) / "-n").write_text("traced-secret\n", encoding="utf-8")
            res = subprocess.run(
                ["bash", str(self._helper), "get"],
                input="{}\n",
                cwd=tmp,
                env=dict(os.environ, SHELLOPTS="xtrace", BAZEL_CACHE_AUTH_FILE="-n"),
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn("traced-secret", res.stderr)
        self.assertEqual(
            json.loads(res.stdout),
            {"headers": {"Authorization": ["Bearer traced-secret"]}},
        )

    def test_special_json_characters_are_escaped(self):
        token = 'tok&with"quote\\slash'
        with tempfile.TemporaryDirectory() as tmp:
            secret = Path(tmp) / "token"
            secret.write_text(token + "\n", encoding="utf-8")
            res = self._run_helper(secret)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(
                json.loads(res.stdout),
                {"headers": {"Authorization": [f"Bearer {token}"]}},
            )

    def test_invalid_tokens_fail_without_leaking_secret(self):
        cases = (
            ("embedded_newline", b"first-secret-part\nsecond-secret-part\n"),
            ("nul_bytes", b"first-secret\x00second-secret\x00"),
            ("leading_space", b" leading-secret\n"),
            ("embedded_space", b"Bearer embedded-secret\n"),
        )
        for label, raw in cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory() as tmp:
                secret = Path(tmp) / "token"
                secret.write_bytes(raw)
                res = self._run_helper(secret)
                self.assertEqual(res.returncode, 1, res.stderr)
                self.assertEqual(res.stdout, "")
                self.assertIn("invalid token", res.stderr)
                self.assertNotIn("secret", res.stderr.replace("secret file", ""))

    def test_drains_large_stdin_and_accepts_no_args(self):
        with tempfile.TemporaryDirectory() as tmp:
            secret = Path(tmp) / "token"
            secret.write_text("drain-token\n", encoding="utf-8")
            stdin_file = Path(tmp) / "stdin.json"
            payload = json.dumps(
                {"uri": "grpcs://cache.example.test/" + "a" * 262144}
            ).encode("utf-8")
            stdin_file.write_bytes(payload)
            env = dict(os.environ, BAZEL_CACHE_AUTH_FILE=str(secret))
            with stdin_file.open("rb") as fh:
                res = subprocess.run(
                    [str(self._helper)],
                    stdin=fh,
                    env=env,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                consumed = fh.tell()
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(consumed, len(payload))
            self.assertEqual(
                json.loads(res.stdout),
                {"headers": {"Authorization": ["Bearer drain-token"]}},
            )

    def test_rejects_unknown_subcommand_and_non_regular_paths(self):
        with tempfile.TemporaryDirectory() as tmp:
            secret = Path(tmp) / "token"
            secret.write_text("ok-token", encoding="utf-8")
            bad_cmd = self._run_helper(secret, args=("put",))
            self.assertNotEqual(bad_cmd.returncode, 0)
            self.assertEqual(bad_cmd.stdout, "")

            dir_res = self._run_helper(Path(tmp))
            self.assertNotEqual(dir_res.returncode, 0)
            self.assertEqual(dir_res.stdout, "")

            dangling = Path(tmp) / "dangling"
            dangling.symlink_to(Path(tmp) / "missing-target")
            link_res = self._run_helper(dangling)
            self.assertNotEqual(link_res.returncode, 0)
            self.assertEqual(link_res.stdout, "")

            if os.geteuid() != 0:
                unreadable = Path(tmp) / "unreadable"
                unreadable.write_text("hidden-token", encoding="utf-8")
                unreadable.chmod(0o000)
                try:
                    perm_res = self._run_helper(unreadable)
                finally:
                    unreadable.chmod(0o600)
                self.assertNotEqual(perm_res.returncode, 0)
                self.assertEqual(perm_res.stdout, "")
                self.assertNotIn("hidden-token", perm_res.stderr)

    def test_dockerfile_builder_installs_helper_and_mounts_optional_secrets(self):
        text = self._dockerfile.read_text(encoding="utf-8")
        marker = "AS builder\n"
        start = text.index(marker) + len(marker)
        next_from = text.find("\nFROM ", start)
        builder_stage = text[start:] if next_from == -1 else text[start:next_from]

        self.assertIn(
            "COPY --chmod=0755 --chown=root:root etc/bazel-cache-cred-helper /usr/local/bin/bazel-cache-cred-helper",
            builder_stage,
        )
        run_idx = builder_stage.index("RUN --mount=type=cache,")
        eof_idx = builder_stage.index("\nEOF\n", run_idx)
        build_run = builder_stage[run_idx:eof_idx]
        for required in (
            "--mount=type=cache,target=/home/user/.cache/bazel-disk-cache,uid=9000,gid=9000",
            "--mount=type=cache,target=/home/user/.cache/bazel-repository-cache,uid=9000,gid=9000",
            "--mount=type=cache,target=/home/user/.cache/bazelisk,uid=9000,gid=9000",
            "--mount=type=secret,id=bazelrc,target=/OpenROAD/user.bazelrc,uid=9000,gid=9000,mode=0400,required=false",
            "--mount=type=secret,id=bazel-cache-auth,target=/run/secrets/bazel-cache-auth,uid=9000,gid=9000,mode=0400,required=false",
            "--mount=type=secret,id=bazel-cache-ca,target=/run/secrets/bazel-cache-ca,mode=0444,required=false",
            "./etc/Build.sh",
        ):
            self.assertIn(required, build_run)
        # All mounts must belong to the instruction that runs the build.
        self.assertRegex(
            build_run,
            r"\ARUN --mount=\S+ \\\n(?: +--mount=\S+ \\\n)+ +<<'EOF'\nset -e\n",
        )


if __name__ == "__main__":
    unittest.main()
