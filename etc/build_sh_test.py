#!/usr/bin/env python3

import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path


class BuildShTest(unittest.TestCase):
    def test_default_uses_release_and_gui(self):
        result, commands = self._run([])

        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(
            commands,
            [
                "bazelisk [build] [--jobs=4] [--config=release] [--//:platform=gui] [//:openroad]",
                "bazelisk [run] [--jobs=4] [--config=release] [--//:platform=gui] [//:install]",
            ],
        )

    def test_no_lto_uses_stamp_without_release_or_opt(self):
        result, commands = self._run(["-no-lto"])

        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(
            commands,
            [
                "bazelisk [build] [--jobs=4] [--stamp] [--//:platform=gui] [//:openroad]",
                "bazelisk [run] [--jobs=4] [--stamp] [--//:platform=gui] [//:install]",
            ],
        )

    def test_no_lto_with_no_gui_and_prefix_with_spaces(self):
        result, commands = self._run(["-no-lto", "-no-gui", "-prefix=/tmp/or inst"])

        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(
            commands,
            [
                "bazelisk [build] [--jobs=4] [--stamp] [--//:platform=cli] [//:openroad]",
                "bazelisk [run] [--jobs=4] [--stamp] [--//:platform=cli] [//:install] [--] [/tmp/or inst]",
            ],
        )

    def test_no_lto_with_gpu(self):
        result, commands = self._run(["-no-lto", "-gpu"])

        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(
            commands,
            [
                "bazelisk [build] [--jobs=4] [--stamp] [--config=gpu] [--//:platform=gui] [//:openroad]",
                "bazelisk [run] [--jobs=4] [--stamp] [--config=gpu] [--//:platform=gui] [//:install]",
            ],
        )

    def test_later_prefix_overrides_earlier_local_flag(self):
        result, commands = self._run(["-no-lto", "-local", "-prefix=/OpenROAD/install"])

        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(
            commands,
            [
                "bazelisk [build] [--jobs=4] [--stamp] [--//:platform=gui] [//:openroad]",
                "bazelisk [run] [--jobs=4] [--stamp] [--//:platform=gui] [//:install] [--] [/OpenROAD/install]",
            ],
        )

    def _run(self, extra_args):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            etc = repo / "etc"
            fake_bin = root / "bin"
            etc.mkdir(parents=True)
            fake_bin.mkdir()

            script = etc / "Build.sh"
            script.write_text(Path(__file__).with_name("Build.sh").read_text())
            script.chmod(script.stat().st_mode | stat.S_IXUSR)

            command_log = root / "commands.log"
            stub = fake_bin / "bazelisk"
            stub.write_text(
                "#!/bin/sh\n"
                'printf "bazelisk" >> "$COMMAND_LOG"\n'
                'for arg in "$@"; do printf " [%s]" "$arg" >> "$COMMAND_LOG"; done\n'
                'printf "\\n" >> "$COMMAND_LOG"\n'
            )
            stub.chmod(stub.stat().st_mode | stat.S_IXUSR)

            env = os.environ.copy()
            env["COMMAND_LOG"] = str(command_log)
            env["PATH"] = f"{fake_bin}:{env['PATH']}:/usr/sbin"

            result = subprocess.run(
                [str(script), "-threads=4", *extra_args],
                cwd=repo,
                env=env,
                capture_output=True,
                text=True,
            )
            commands = (
                command_log.read_text().splitlines() if command_log.exists() else []
            )
            return result, commands


if __name__ == "__main__":
    unittest.main()
