# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class FileToStringTest(unittest.TestCase):
    def test_missing_input_preserves_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "input"
            source.write_bytes(b"valid input")
            output = root / "output.cc"
            output.write_text("previous output")
            result = subprocess.run(
                [
                    sys.executable,
                    str(Path(__file__).with_name("file_to_string.py")),
                    "--inputs",
                    str(source),
                    str(root / "missing"),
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
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("missing", result.stderr)
            self.assertEqual(output.read_text(), "previous output")


if __name__ == "__main__":
    unittest.main()
