#!/usr/bin/env python3

## SPDX-License-Identifier: BSD-3-Clause
## Copyright (c) 2021-2026, The OpenROAD Authors

# Usage:
# cd openroad/<tool>
# ../../etc/FindMessages.py > messages.txt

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


# The three capture groups are tool, id, and message.
warn_regexp_c = re.compile(
    r"""
      (?:->|\.)                                        # deref
      (?P<type>info|warn|fileWarn|error|fileError|critical)  # type
      \s*\(\s*                                         # (
      (?:utl::)?(?P<tool>[A-Z]{3})                     # tool
      \s*,\s*                                          # ,
      (?P<id>\d+)                                      # id
      \s*,\s*                                          # ,
      (?P<message>("((?:[^"\\]|\\.)+?\s*)+" ))          # message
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
      (?P<message>"(?:[^"]|\\.)+?")  # message
    """,
    re.VERBOSE | re.MULTILINE,
)


# Options schemas (utl/Validate.h) carry message ids too.  The tool comes
# from the Schema constructor; each field with constraints and each
# invariant has its own id, reported as an ERROR when the value is rejected.
schema_regexp = re.compile(
    r"""
      Schema<[^>]+>\s*\(\s*
      (?:utl::)?(?P<tool>[A-Z]{3})                     # tool
      \s*,\s*
      (?P<id>\d+)                                      # generic id
      \s*\)
    """,
    re.VERBOSE | re.MULTILINE,
)

schema_field_regexp = re.compile(
    r"""
      \.(?P<type>field|invariant)\s*\(\s*
      (?:"[^"]*"\s*,\s*&[\w:]+\s*,\s*)?               # field: "name", &S::member,
      (?P<id>\d+)                                      # id
      \s*,\s*
      (?P<message>("((?:[^"\\]|\\.)+?\s*)+" ))          # help or message
    """,
    re.VERBOSE | re.MULTILINE,
)


def add_message(
    msgs, path, file_name, lines, start, tool, msg_id, message, message_type
):
    key = "{} {:04d}".format(tool, msg_id)

    # remove quotes and join strings
    message = message.replace("\n", "")
    message = message.rstrip()[1:-1]
    message = re.sub(r'"\s*"', "", message)

    # Count the newlines before the match starts
    line_num = lines[0:start].count("\n") + 1
    position = "{}:{}".format(file_name, line_num)
    file_link = os.path.join(path, file_name).strip("../").replace("\\", "/")
    file_link = (
        "https://github.com/The-OpenROAD-Project/OpenROAD/tree/master/{}#L{}".format(
            file_link, line_num
        )
    )
    value = "{:25} {} {} {}".format(position, message, message_type, file_link)

    msgs[key].add(value)


def scan_schemas(path, file_name, lines, msgs):
    schemas = list(re.finditer(schema_regexp, lines))
    if not schemas:
        return
    for schema in schemas:
        add_message(
            msgs,
            path,
            file_name,
            lines,
            schema.start(),
            schema.group("tool"),
            int(schema.group("id")),
            '"<option is unknown or has a value of the wrong type>"',
            "ERROR",
        )
    for match in re.finditer(schema_field_regexp, lines):
        # The tool of the nearest Schema constructor above the field.
        tool = None
        for schema in schemas:
            if schema.start() < match.start():
                tool = schema.group("tool")
        if tool is None:
            continue
        add_message(
            msgs,
            path,
            file_name,
            lines,
            match.start(),
            tool,
            int(match.group("id")),
            match.group("message"),
            "ERROR",
        )


def scan_file(path, file_name, msgs):
    # Grab the file contents as a single string
    with open(os.path.join(path, file_name), encoding="utf-8") as file_handle:
        lines = file_handle.read()

    warn_regexp = warn_regexp_tcl if file_name.endswith("tcl") else warn_regexp_c

    for match in re.finditer(warn_regexp, lines):
        add_message(
            msgs,
            path,
            file_name,
            lines,
            match.start(),
            match.group("tool").strip('"'),
            int(match.group("id")),
            match.group("message"),
            match.group("type").upper(),
        )

    if not file_name.endswith("tcl"):
        scan_schemas(path, file_name, lines, msgs)


def scan_dir(path, files, msgs):
    for file_name in files:
        if re.search(r"\.(c|cc|cpp|cxx|h|hh|yy|ll|i|tcl)$", file_name):
            scan_file(path, file_name, msgs)


# Messages are read as UTF-8, so write them back out as UTF-8 rather than in
# whatever encoding the ambient locale selects. TextIOWrapper.reconfigure()
# needs Python 3.7 and Rocky 8 ships 3.6, so rewrap the underlying binary
# buffer there instead. sys.__stdout__ keeps the replaced wrapper alive, so it
# is not collected out from under the buffer the two share. A stream with
# neither -- an io.StringIO a caller substituted, say -- encodes nothing and so
# needs nothing done to it.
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

    # "tool id" -> "file:line message"
    msgs = defaultdict(set)

    if args.files:
        # Scan explicitly listed files (used by Bazel where sandbox
        # visibility is determined by the declared srcs).
        for f in args.files:
            path = os.path.dirname(f) or "."
            name = os.path.basename(f)
            if re.search(r"\.(c|cc|cpp|cxx|h|hh|yy|ll|i|tcl)$", name):
                scan_file(path, name, msgs)
    elif args.local:  # no recursion
        files = [
            os.path.basename(file) for file in glob.glob(os.path.join(args.dir, "*"))
        ]
        scan_dir(args.dir, files, msgs)
    else:
        for path, _, files in os.walk(args.dir):
            scan_dir(path, files, msgs)

    # Group numbers by set name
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
