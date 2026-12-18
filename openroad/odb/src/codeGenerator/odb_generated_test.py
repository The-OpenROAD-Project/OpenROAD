# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Verify committed ODB sources match //openroad/odb/src/codeGenerator:gen."""

from __future__ import annotations

import contextlib
import difflib
import io
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

from gen import ODBGenerator, make_environment

CODEGEN_DIR = Path(__file__).resolve().parent
ODB_DIR = CODEGEN_DIR.parent.parent
REPO_ROOT = ODB_DIR.parent.parent


def _resolve_clang_format(arg: str) -> str:
    path = Path(arg)
    if path.is_absolute():
        return str(path)
    return str(path.resolve())


class OdbGeneratedTest(unittest.TestCase):
    clang_format: str = "clang-format"

    def test_generated_files_up_to_date(self) -> None:
        orig_include = ODB_DIR / "include" / "odb"
        orig_src = ODB_DIR / "src" / "db"
        clang_format_cfg = REPO_ROOT / ".clang-format"

        self.assertTrue(orig_include.is_dir(), f"Missing {orig_include}")
        self.assertTrue(orig_src.is_dir(), f"Missing {orig_src}")
        self.assertTrue(clang_format_cfg.is_file(), f"Missing {clang_format_cfg}")

        with tempfile.TemporaryDirectory(
            prefix="odb-gen-test-",
            dir=os.environ.get("TEST_TMPDIR"),
        ) as tmp:
            tmp_root = Path(tmp)
            shutil.copy2(clang_format_cfg, tmp_root / ".clang-format")

            tmp_odb = tmp_root / "openroad" / "odb"
            tmp_include = tmp_odb / "include" / "odb"
            tmp_src = tmp_odb / "src" / "db"
            tmp_codegen = tmp_odb / "src" / "codeGenerator"

            shutil.copytree(orig_include, tmp_include)
            shutil.copytree(orig_src, tmp_src)
            (tmp_codegen / "generated").mkdir(parents=True)

            # Match gen.py: load_schema resolves classes_dir relative to
            # CODEGEN_DIR, while generate writes into tmp_codegen and runs
            # clang-format against the copied root .clang-format.
            old_cwd = Path.cwd()
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    env = make_environment(CODEGEN_DIR / "templates")
                    generator = ODBGenerator(
                        env,
                        tmp_include,
                        tmp_src,
                        keep_empty=False,
                        clang_format=self.clang_format,
                    )
                    os.chdir(CODEGEN_DIR)
                    schema = generator.load_schema(CODEGEN_DIR / "schema.json")
                    os.chdir(tmp_codegen)
                    generator.generate(schema)
            finally:
                os.chdir(old_cwd)

            diffs: list[str] = []
            for rel_dir, orig_dir, gen_dir in [
                ("openroad/odb/include/odb", orig_include, tmp_include),
                ("openroad/odb/src/db", orig_src, tmp_src),
            ]:
                orig_names = {p.name for p in orig_dir.iterdir() if p.is_file()}
                gen_names = {p.name for p in gen_dir.iterdir() if p.is_file()}

                for name in sorted(gen_names - orig_names):
                    diffs.append(f"Missing committed generated file: {rel_dir}/{name}")

                for name in sorted(orig_names & gen_names):
                    orig_text = (orig_dir / name).read_text(encoding="utf-8")
                    gen_text = (gen_dir / name).read_text(encoding="utf-8")
                    if orig_text != gen_text:
                        diff_lines = list(
                            difflib.unified_diff(
                                orig_text.splitlines(keepends=True),
                                gen_text.splitlines(keepends=True),
                                fromfile=f"a/{rel_dir}/{name}",
                                tofile=f"b/{rel_dir}/{name}",
                            )
                        )
                        diffs.append("".join(diff_lines))

            if diffs:
                self.fail(
                    "Your ODB generated files are out of date.\n"
                    "Run 'bazelisk run //openroad/odb/src/codeGenerator:gen' "
                    "and commit the result.\n\n" + "\n".join(diffs)
                )


if __name__ == "__main__":
    remaining = [sys.argv[0]]
    for arg in sys.argv[1:]:
        if arg.startswith("--clang-format="):
            OdbGeneratedTest.clang_format = _resolve_clang_format(arg.split("=", 1)[1])
        else:
            remaining.append(arg)
    unittest.main(argv=remaining)
