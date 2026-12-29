#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, Precision Innovations Inc.

"""Print the Bazel target patterns clang-tidy must lint to cover a diff.

Usage: clang_tidy_targets.py <base> <head>
       clang_tidy_targets.py --all

<base>...<head> is compared like a pull request diff. The output has one
target pattern per line, and is empty when the diff has no C++ to lint:

- Every lintable target that lists a changed C++ file.
- For a changed header that no source file of those targets includes, one
  more target whose source does include it. Headers are only linted through
  a source file.
- The full lint scope when the lint setup itself changes.

--all prints the full lint scope without looking at a diff.

A target downstream of a changed header is left out. CI reports findings on
the changed lines only, so linting it again reports nothing new.
"""

import collections
import json
import posixpath
import re
import shutil
import subprocess
import sys

FULL_SCOPE = ["//openroad/...", "//third-party/...", "-//openroad/sta/..."]
SCOPE_DIRS = ("openroad/", "third-party/")
STA_DIR = "openroad/sta/"

# A change to one of these can break the linter for any file.
SETUP_FILES = {
    ".bazelrc",
    ".bazelversion",
    ".clang-tidy",
    ".github/workflows/github-actions-clang-tidy.yml",
    "MODULE.bazel",
}
SETUP_DIR = "tools/lint/"

# The extensions that aspect_rules_lint passes to clang-tidy.
SOURCE_EXTS = {".c", ".cc", ".cpp", ".cxx"}
HEADER_EXTS = {".h", ".hh", ".hpp", ".inc", ".inl"}
LINT_KINDS = {"cc_binary", "cc_library", "cc_test"}

# The clang-tidy action of aspect_rules_lint, also the suffix of its report.
LINT_MNEMONIC = "AspectRulesLintClangTidy"

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)


def is_source(path):
    return posixpath.splitext(path)[1] in SOURCE_EXTS


def is_header(path):
    return posixpath.splitext(path)[1] in HEADER_EXTS


def in_scope(path):
    return path.startswith(SCOPE_DIRS) and not path.startswith(STA_DIR)


def is_setup(path):
    return path in SETUP_FILES or path.startswith(SETUP_DIR)


def label_to_path(label):
    """Return the workspace path of a source file label."""
    return label.removeprefix("//").replace(":", "/").lstrip("/")


def parse_lint_actions(aquery_output):
    """Read the clang-tidy actions from `bazel aquery` jsonproto output.

    Returns {target: the source files clang-tidy runs on}. Bazel has already
    resolved select() and aliases here, and left out incompatible targets.
    """
    graph = json.loads(aquery_output)
    labels = {t["id"]: t["label"] for t in graph.get("targets", [])}
    artifacts = {a["id"]: a["pathFragmentId"] for a in graph.get("artifacts", [])}
    fragments = {f["id"]: f for f in graph.get("pathFragments", [])}

    def path_of(artifact):
        parts = []
        fragment = artifacts[artifact]
        while fragment:
            parts.append(fragments[fragment]["label"])
            fragment = fragments[fragment].get("parentId")
        return "/".join(reversed(parts))

    linted = collections.defaultdict(set)
    for action in graph.get("actions", []):
        label = labels[action["targetId"]]
        # A report is at <package>/<name>_rules_lint/<source>.<mnemonic>.out.
        report_dir = f"/{label.split(':')[1]}_rules_lint/"
        report = path_of(action["primaryOutputId"]).partition(report_dir)[2]
        source = report.partition(f".{LINT_MNEMONIC}.")[0]
        if source:
            linted[label].add(source)
    return dict(linted)


def parse_targets(query_output, linted):
    """Read `bazel query` streamed_jsonproto output.

    linted is the result of parse_lint_actions. Returns ({linted target: its
    linted sources and its headers}, {include path: file}). The second covers
    headers that include_prefix gives a path unlike their real one.
    """
    rules = {}
    for line in query_output.splitlines():
        rule = json.loads(line)["rule"]
        attrs = {a["name"]: a for a in rule.get("attribute", [])}
        rules[rule["name"]] = (rule["ruleClass"], attrs)

    def values(attrs, name):
        attr = attrs.get(name, {})
        result = list(attr.get("stringListValue", []))
        # A select() has its values here, for every branch.
        for element in attr.get("selectorList", {}).get("elements", []):
            for entry in element.get("entries", []):
                result += entry.get("stringListValue", [])
        return result

    def expand(labels, seen):
        files = set()
        for label in labels:
            if label not in rules:
                files.add(label_to_path(label))
            elif rules[label][0] == "filegroup" and label not in seen:
                seen.add(label)
                files |= expand(values(rules[label][1], "srcs"), seen)
        return files

    targets = {}
    aliases = {}
    for name, (kind, attrs) in rules.items():
        if kind not in LINT_KINDS:
            continue
        if name in linted:
            labels = []
            for attr in ("srcs", "hdrs", "textual_hdrs"):
                labels += values(attrs, attr)
            headers = filter(is_header, expand(labels, set()))
            targets[name] = linted[name].union(headers)

        prefix = attrs.get("include_prefix", {}).get("stringValue")
        if prefix:
            strip = attrs.get("strip_include_prefix", {}).get("stringValue", "")
            package = name.removeprefix("//").split(":")[0]
            # A leading slash makes it relative to the workspace.
            root = strip if strip.startswith("/") else f"{package}/{strip}"
            root = root.strip("/") + "/"
            for path in expand(values(attrs, "hdrs"), set()):
                if path.startswith(root):
                    aliases[posixpath.join(prefix, path.removeprefix(root))] = path
    return targets, aliases


def build_includers(contents, aliases):
    """Map each file to the files that include it, from {path: text}."""
    by_name = collections.defaultdict(list)
    for path in contents:
        by_name[posixpath.basename(path)].append(path)

    includers = collections.defaultdict(set)
    for path, text in contents.items():
        for include in INCLUDE_RE.findall(text):
            sibling = posixpath.normpath(
                posixpath.join(posixpath.dirname(path), include)
            )
            if sibling in contents:
                includers[sibling].add(path)
                continue
            if include in aliases:
                includers[aliases[include]].add(path)
                continue
            # The include directories aren't known here, so match by suffix.
            suffix = "/" + posixpath.normpath(include)
            for candidate in by_name[posixpath.basename(include)]:
                if f"/{candidate}".endswith(suffix):
                    includers[candidate].add(path)
    return includers


def reaching_sources(header, includers):
    """Return the source files that include header, directly or not."""
    seen = {header}
    todo = [header]
    while todo:
        for path in includers.get(todo.pop(), ()):
            if path not in seen:
                seen.add(path)
                todo.append(path)
    return {path for path in seen if is_source(path)}


def select_targets(changed, targets, aliases, contents):
    """Return (targets to lint, changed files that no target can lint)."""
    owners = collections.defaultdict(set)
    for name, files in targets.items():
        for path in files:
            owners[path].add(name)

    selected = set()
    for path in changed:
        selected |= owners.get(path, set())

    unlinted = [p for p in changed if is_source(p) and p not in owners]
    includers = build_includers(contents, aliases)
    for header in filter(is_header, changed):
        sources = {
            path for path in reaching_sources(header, includers) if path in owners
        }
        if not sources:
            unlinted.append(header)
        elif not any(owners[path] & selected for path in sources):
            # Prefer a source near the header; the path makes it repeatable.
            nearest = min(
                sources,
                key=lambda p: (-len(posixpath.commonpath([p, header])), p),
            )
            selected.add(min(owners[nearest]))
    return sorted(selected), sorted(unlinted)


def run(*cmd):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, text=True).stdout


def read_sources():
    contents = {}
    for path in run("git", "ls-files", "-z", *SCOPE_DIRS).split("\0"):
        if in_scope(path) and (is_source(path) or is_header(path)):
            with open(path, encoding="utf-8", errors="replace") as f:
                contents[path] = f.read()
    return contents


def main():
    if sys.argv[1:] == ["--all"]:
        print("\n".join(FULL_SCOPE))
        return
    if len(sys.argv) != 3:
        sys.exit(f"Usage: {sys.argv[0]} <base> <head> | --all")
    diff = f"{sys.argv[1]}...{sys.argv[2]}"

    # Include deleted files here: dropping a setup file is a setup change.
    touched = run("git", "diff", "--name-only", "--no-renames", "-z", diff)
    if any(is_setup(path) for path in touched.split("\0")):
        print("The lint setup changed; linting everything", file=sys.stderr)
        print("\n".join(FULL_SCOPE))
        return

    # A deleted file has no lines to report on.
    changed = run("git", "diff", "--name-only", "--diff-filter=d", "-z", diff)
    changed = [
        path
        for path in changed.split("\0")
        if in_scope(path) and (is_source(path) or is_header(path))
    ]
    if not changed:
        print("No C++ changes to lint", file=sys.stderr)
        return

    bazel = shutil.which("bazelisk") or "bazel"
    kinds = "|".join(sorted(LINT_KINDS | {"filegroup"}))
    scope = "//openroad/... + //third-party/... - //openroad/sta/..."
    aquery = run(
        bazel,
        "aquery",
        "--config=lint",
        "--output=jsonproto",
        "--noinclude_commandline",
        f'mnemonic("{LINT_MNEMONIC}", {scope})',
    )
    query = run(
        bazel,
        "query",
        "--output=streamed_jsonproto",
        f'kind("({kinds}) rule", {scope})',
    )
    targets, aliases = parse_targets(query, parse_lint_actions(aquery))
    if not targets:
        # Without this, CI would skip clang-tidy and pass.
        sys.exit("::error::No lint targets found in the Bazel output")
    selected, unlinted = select_targets(changed, targets, aliases, read_sources())
    for path in unlinted:
        print(f"::warning::No lint target covers {path}", file=sys.stderr)
    if selected:
        print("\n".join(selected))


if __name__ == "__main__":
    main()
