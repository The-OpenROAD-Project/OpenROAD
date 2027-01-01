#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

import os
import subprocess
import sys
import tempfile
import unittest

FIND_MESSAGES = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "find_messages.py"
)


def logger_call(msg_id):
    return 'logger->error(utl::ODB, {}, "message {}");\n'.format(msg_id, msg_id)


class FindMessagesTest(unittest.TestCase):
    def _run(self, inc_id, use_dir):
        with tempfile.TemporaryDirectory() as tmp:
            files = []
            for name, msg_id in (("dbFoo.cpp", 1), ("dbTable.inc", inc_id)):
                files.append(os.path.join(tmp, name))
                with open(files[-1], "w", encoding="utf-8") as f:
                    f.write(logger_call(msg_id))
            args = ["-d", tmp] if use_dir else files
            return subprocess.run(
                [sys.executable, FIND_MESSAGES] + args,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                universal_newlines=True,
            )

    def test_duplicate_in_inc_file_is_reported(self):
        for use_dir in (False, True):
            with self.subTest(use_dir=use_dir):
                result = self._run(inc_id=1, use_dir=use_dir)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("Error: ODB 0001 used 2 times", result.stderr)
                self.assertIn("dbTable.inc", result.stderr)

    def test_adjacent_cpp_string_literals(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "message.cpp")
            with open(path, "w", encoding="utf-8") as f:
                f.write(
                    'logger->error(DRT, 614, "cannot rerun "\n'
                    '    "before " "{}", "detailed_route");\n'
                )
                f.write('logger->info(RSZ, 211, "");\n')
                f.write('logger->info(RSZ, 213, "" "");\n')
                f.write(r'logger->warn(RSZ, 214, "" "cell \"foo" "\" missing");' + "\n")
            result = subprocess.run(
                [sys.executable, FIND_MESSAGES, path],
                stdout=subprocess.PIPE,
                universal_newlines=True,
                check=True,
            )
            self.assertRegex(
                result.stdout, r"DRT 0614 .*cannot rerun before \{\} ERROR"
            )
            self.assertNotIn("RSZ 0211", result.stdout)
            self.assertNotIn("RSZ 0213", result.stdout)
            self.assertIn(r"cell \"foo\" missing WARN", result.stdout)

    def test_tcl_message_with_escaped_quotes(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "message.tcl")
            message = r"missing \"cell\" in netlist"
            with open(path, "w", encoding="utf-8") as f:
                f.write('utl::warn ODB 42 "{}"\n'.format(message))
                f.write('utl::warn ODB 43 "first \\\n  second"\n')
            result = subprocess.run(
                [sys.executable, FIND_MESSAGES, path],
                stdout=subprocess.PIPE,
                universal_newlines=True,
                check=True,
            )
            self.assertIn(message, result.stdout)
            self.assertRegex(result.stdout, r"ODB 0043 .*second WARN")

    def test_inc_file_messages_are_listed(self):
        for use_dir in (False, True):
            with self.subTest(use_dir=use_dir):
                result = self._run(inc_id=2, use_dir=use_dir)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("ODB 0002 dbTable.inc:1", result.stdout)


if __name__ == "__main__":
    unittest.main()
