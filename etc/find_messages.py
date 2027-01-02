#!/usr/bin/env python3

## SPDX-License-Identifier: BSD-3-Clause
## Copyright (c) 2021-2026, The OpenROAD Authors

import argparse
import glob
import io
import os
import re
import sys
from collections import defaultdict


def parse_args():
    parser = argparse.ArgumentParser(
        description="""
          Find logger calls and report sorted message IDs.
          Also checks for duplicate message IDs.
        """,
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "-d",
        "--dir",
        default=os.getcwd(),
        help="Directory to start the search for messages from",
    )
    parser.add_argument(
        "-l",
        "--local",
        action="store_true",
        help="Look only at the local files and don't recurse",
    )
    parser.add_argument(
        "files",
        nargs="*",
        help="Explicit file paths to scan (alternative to -d directory walking)",
    )
    args = parser.parse_args()

    return args


cpp_string = r'"(?:[^"\\]|\\.)*"'
warn_regexp_c = re.compile(
    rf"""
      (?:->|\.)                                        # deref
      (?P<type>info|warn|fileWarn|error|fileError|critical)  # type
      \s*\(\s*                                         # (
      (?:utl::)?(?P<tool>[A-Z]{{3}})                   # tool
      \s*,\s*                                          # ,
      (?P<id>\d+)                                      # id
      \s*,\s*                                          # ,
      (?P<message>{cpp_string}(?:\s*{cpp_string})*)    # adjacent literals
    """,
    re.VERBOSE | re.MULTILINE,
)


warn_regexp_tcl = re.compile(
    r"""
      (?P<type>info|warn|error|critical)     # type
      \s+                              # white-space
      (?P<tool>[A-Z]{3}|"[A-Z]{3}")    # tool
      \s+                              # white-space
      (?P<id>\d+)                      # id
      \s+                              # white-space
      (?P<message>"(?:[^"\\]|\\[\s\S])+")  # message
    """,
    re.VERBOSE | re.MULTILINE,
)


# Keep in sync with _MESSAGE_SRC_EXTENSIONS in test/regression.bzl (.inc files are textually included).
source_file_extensions = (
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".h",
    ".hh",
    ".i",
    ".inc",
    ".ll",
    ".tcl",
    ".yy",
)


def scan_file(path, file_name, msgs):
    with open(os.path.join(path, file_name), encoding="utf-8") as file_handle:
        lines = file_handle.read()

    warn_regexp = warn_regexp_tcl if file_name.endswith("tcl") else warn_regexp_c

    for match in re.finditer(warn_regexp, lines):
        tool = match.group("tool").strip('"')
        msg_id = int(match.group("id"))
        key = "{} {:04d}".format(tool, msg_id)

        message = match.group("message")
        if warn_regexp is warn_regexp_c:
            message = "".join(part[1:-1] for part in re.findall(cpp_string, message))
            if not message:
                continue
        else:
            message = message[1:-1]
        message = message.replace("\n", "")
        message_type = match.group("type").upper()

        line_num = lines[0 : match.start()].count("\n") + 1
        position = "{}:{}".format(file_name, line_num)
        file_link = os.path.join(path, file_name).strip("../").replace("\\", "/")
        file_link = "https://github.com/The-OpenROAD-Project/OpenROAD/tree/master/{}#L{}".format(
            file_link, line_num
        )
        value = "{:25} {} {} {}".format(position, message, message_type, file_link)

        msgs[key].add(value)


def scan_dir(path, files, msgs):
    for file_name in files:
        if file_name.endswith(source_file_extensions):
            scan_file(path, file_name, msgs)


# Force UTF-8 output regardless of ambient locale; fall back to rewrapping
# stream.buffer on Python < 3.7 (Rocky 8 ships 3.6) which lacks reconfigure().
def write_output_as_utf8():
    for name in ("stdout", "stderr"):
        stream = getattr(sys, name)
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            reconfigure(encoding="utf-8")
        elif hasattr(stream, "buffer"):
            wrapper = io.TextIOWrapper(
                stream.buffer,
                encoding="utf-8",
                line_buffering=stream.line_buffering,
            )
            setattr(sys, name, wrapper)


def main():
    write_output_as_utf8()

    args = parse_args()

    msgs = defaultdict(set)

    if args.files:
        for f in args.files:
            path = os.path.dirname(f) or "."
            name = os.path.basename(f)
            if name.endswith(source_file_extensions):
                scan_file(path, name, msgs)
    elif args.local:
        files = [
            os.path.basename(file) for file in glob.glob(os.path.join(args.dir, "*"))
        ]
        scan_dir(args.dir, files, msgs)
    else:
        for path, _, files in os.walk(args.dir):
            scan_dir(path, files, msgs)

    set_numbers = defaultdict(set)
    for key in msgs:
        set_name, number = key.split()
        set_numbers[set_name].add(int(number))

    has_error = False
    for key in sorted(msgs):
        count = len(msgs[key])
        if count > 1:
            set_name, number = key.split()
            next_free_integer = int(number) + 1
            while next_free_integer in set_numbers[set_name]:
                next_free_integer += 1
            print(
                "Error: {} used {} times, next free message id is {}".format(
                    key, count, next_free_integer
                ),
                file=sys.stderr,
            )
            for idloc in sorted(msgs[key]):
                fileloc, *_ = idloc.split()
                file, line = fileloc.split(":")
                print(
                    "  Appears in {} on line {} ".format(file, line),
                    file=sys.stderr,
                )
            has_error = True

    for key in sorted(msgs):
        for msg in sorted(msgs[key]):
            print(key, msg)

    if has_error:
        sys.exit(1)


if __name__ == "__main__":
    main()
