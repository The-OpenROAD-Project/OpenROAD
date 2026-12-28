import argparse
import glob
import os
import re
import sys
import unittest

from extract_utils import extract_help, extract_proc, extract_tcl_code


class TestManTclCheck(unittest.TestCase):
    """Test that command counts match across help, proc, and readme."""

    module: str

    def test_command_counts_match(self):
        module = self.module
        script_dir = os.path.dirname(os.path.abspath(__file__))
        or_home = os.path.dirname(os.path.dirname(os.path.dirname(script_dir)))
        os.chdir(or_home)

        self.assertTrue(
            os.path.isfile(f"./openroad/{module}/README.md"),
            f"No README found for module {module}",
        )

        help_dict, proc_dict, readme_dict = {}, {}, {}

        exclude = ["sta"]
        include = [
            p
            for p in (
                "./openroad/odb/swig/tcl/odb.tcl",
                # TODO: remove after all modules drop the src/ subdirectory.
                "./openroad/odb/src/swig/tcl/odb.tcl",
            )
            if os.path.exists(p)
        ]

        tcl_paths = sorted(
            glob.glob("./openroad/*/*tcl")
            # TODO: remove after all modules drop the src/ subdirectory.
            + glob.glob("./openroad/*/src/*tcl")
        )
        for path in tcl_paths + include:
            if not os.path.isfile(path):
                continue
            if module not in path:
                continue
            tool_dir = os.path.dirname(path)
            # TODO: remove after all modules drop the src/ subdirectory.
            if os.path.basename(tool_dir) == "src":
                tool_dir = os.path.dirname(tool_dir)
            if module not in tool_dir:
                continue
            if "odb" in tool_dir:
                tool_dir = "./openroad/odb"
            if not os.path.exists(f"{tool_dir}/README.md"):
                continue
            if re.search(f".*{'|'.join(e for e in exclude)}.*", path):
                continue
            # special handling for pad, since it has 3 Tcls.
            if "ICeWall" in path or "PdnGen" in path:
                continue

            with open(path, encoding="utf-8") as f:
                content = f.read()
                help_dict[tool_dir] = help_dict.get(tool_dir, 0) + len(
                    extract_help(content)
                )
                proc_dict[tool_dir] = proc_dict.get(tool_dir, 0) + len(
                    extract_proc(content)
                )

        for path in glob.glob("./openroad/*/README.md"):
            if module not in path:
                continue
            if re.search(f".*{'|'.join(e for e in exclude)}.*", path):
                continue
            tool_dir = os.path.dirname(path)
            with open(path, encoding="utf-8") as f:
                results = [
                    x
                    for x in extract_tcl_code(f.read())
                    if "gui::" not in x and "utl::" not in x
                ]
            readme_dict[tool_dir] = len(results)

        self.assertTrue(help_dict, f"No Tcl sources found for module {module}")
        for tool_dir in help_dict:
            h = help_dict[tool_dir]
            p = proc_dict[tool_dir]
            r = readme_dict[tool_dir]
            self.assertEqual(
                h,
                p,
                f"{tool_dir}: help count ({h}) != proc count ({p})",
            )
            self.assertEqual(
                h,
                r,
                f"{tool_dir}: help count ({h}) != readme count ({r})",
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Check a module's Tcl command counts.")
    parser.add_argument(
        "--module", required=True, help="OpenROAD module directory name"
    )
    args, unittest_args = parser.parse_known_args()
    TestManTclCheck.module = args.module
    unittest.main(argv=[sys.argv[0]] + unittest_args)
