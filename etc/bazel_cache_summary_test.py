# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class CacheSummaryTest(unittest.TestCase):
    def run_summary(self, entries):
        script = Path(__file__).with_name("bazel-cache-summary.py")
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "execution.json"
            log.write_text("\n".join(json.dumps(entry) for entry in entries))
            result = subprocess.run(
                [sys.executable, str(script), "--log", str(log), "--top", "0"],
                cwd=directory,
                capture_output=True,
                text=True,
                check=True,
            )
            return result.stdout

    def test_zero_lists_all_executed_actions(self):
        output = self.run_summary(
            [{"targetLabel": target} for target in ("//a", "//b")]
        )
        self.assertIn("//a", output)
        self.assertIn("//b", output)

    def test_cache_hit_flag_splits_actions_from_the_same_runner(self):
        output = self.run_summary(
            [
                {"runner": "remote", "cacheHit": True, "targetLabel": "//cached"},
                {"runner": "remote", "cacheHit": False, "targetLabel": "//built"},
                {"runner": "disk cache hit", "targetLabel": "//legacy"},
            ]
        )
        self.assertIn("served from cache: 2 spawns", output)
        self.assertIn("ran for real: 1 spawns", output)
        self.assertIn("//built", output)
        self.assertNotIn("//cached", output)
        self.assertNotIn("//legacy", output)


if __name__ == "__main__":
    unittest.main()
