# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class CacheSummaryTest(unittest.TestCase):
    def test_zero_lists_all_executed_actions(self):
        script = Path(__file__).with_name("bazel-cache-summary.py")
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "execution.json"
            log.write_text(
                "\n".join(
                    json.dumps({"targetLabel": target}) for target in ("//a", "//b")
                )
            )
            result = subprocess.run(
                [sys.executable, str(script), "--log", str(log), "--top", "0"],
                cwd=directory,
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("//a", result.stdout)
            self.assertIn("//b", result.stdout)


if __name__ == "__main__":
    unittest.main()
