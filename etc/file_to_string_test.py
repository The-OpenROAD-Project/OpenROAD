# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class FileToStringTest(unittest.TestCase):
    def run_encoder(self, output, *inputs):
        return subprocess.run(
            [
                sys.executable,
                str(Path(__file__).with_name("file_to_string.py")),
                "--inputs",
                *map(str, inputs),
                "--output",
                str(output),
                "--namespace",
                "test",
                "--varname",
                "data",
            ],
            capture_output=True,
            text=True,
        )

    def test_encodes_inputs_in_order(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            first = root / "first"
            second = root / "second"
            first.write_bytes(b"\x00")
            second.write_bytes(b"\xff")
            output = root / "output.cc"

            self.run_encoder(output, first, second).check_returncode()

            self.assertIn('"AP8=",', output.read_text())

    def test_missing_input_preserves_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "input"
            source.write_bytes(b"valid input")
            output = root / "output.cc"
            output.write_text("previous output")
            result = self.run_encoder(output, source, root / "missing")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("missing", result.stderr)
            self.assertEqual(output.read_text(), "previous output")


if __name__ == "__main__":
    unittest.main()
