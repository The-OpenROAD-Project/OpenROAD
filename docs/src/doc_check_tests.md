# Documentation Check Tests

## Overview

OpenROAD has lightweight documentation tests that validate consistency
between source code, README files, and man pages. These tests are pure
Python and run in seconds without building the OpenROAD binary.

## Running the tests

```shell
# All documentation checks (seconds)
bazelisk test --test_tag_filters=doc_check //openroad/...

# Duplicate message ID check
bazelisk test //:dup_id_test
```

## What gets tested

### Per-module tests

Each module has two documentation tests:

- **`{module}_readme_msgs_check`** — Validates that README.md parses
  correctly into man2 format and messages.txt parses into man3 format.

- **`{module}_man_tcl_check`** — Validates that command counts match
  across help strings, proc definitions, and README documentation.

### Repository-wide tests

- **`dup_id_test`** — Checks for duplicate logger message IDs across
  all source files using `etc/find_messages.py`.

## How it works

The README/messages tests use `readme_msgs_check_test` from
`bazel/readme_msgs_checker.bzl`. It supplies the shared checker and helpers
through Bazel runfiles, so modules do not need their own copies of the
checker. The existing regression harness still compares each check's log
against `{module}_readme_msgs_check.ok`. Neither test type depends on
`//:openroad`, so no C++ compilation is triggered. Both are tagged with
`doc_check`, which allows tag-based discovery via
`--test_tag_filters=doc_check`.

The command-count tests use `man_tcl_check_test` from
`bazel/man_tcl_checker.bzl`. It runs the shared
`docs/src/scripts/man_tcl_check.py` module with an explicit module name,
using the module's `doc_files` filegroup. No per-module Python script or
symbolic link is needed.

Each module's `messages.txt` is generated on-demand by the
`messages_txt` macro (also in `test/regression.bzl`) that runs
`etc/find_messages.py` over the module's source files using the Bazel
Python toolchain.

## Relationship to Jenkins

Jenkins runs "Documentation Checks" and "Find Duplicated Message IDs"
as stages in the PR pipeline. These Bazel tests cover the same checks.
Once this is validated in CI, the corresponding Jenkins stages can be
removed:

- Jenkins "Documentation Checks" stage → `bazelisk test --test_tag_filters=doc_check //openroad/...`
- Jenkins "Find Duplicated Message IDs" stage → `bazelisk test //:dup_id_test`

## Adding a new module

When adding documentation tests for a new module:

1. Add `filegroup(name = "doc_files")` and `messages_txt()` macro call
   to `openroad/{module}/BUILD` (load `messages_txt` from
   `//test:regression.bzl`)
2. Add a `readme_msgs_check_test` for the README/messages check and a
   `man_tcl_check_test` for the command-count check to
   `openroad/{module}/test/BUILD`. Pass the module's `doc_files` and
   `messages_txt` targets as the README/messages check's `data`, and add
   the expected `{module}_readme_msgs_check.ok` log. For example:

   ```starlark
   load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")
   load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")

   man_tcl_check_test(
       name = "cts_man_tcl_check",
       module = "cts",
   )

   readme_msgs_check_test(
       name = "cts_readme_msgs_check",
       data = [
           "//openroad/cts:doc_files",
           "//openroad/cts:messages_txt",
       ],
   )
   ```

The `doc_check` tag is automatically added by both macros, so
`--test_tag_filters=doc_check` picks up new tests without any changes
to the root `BUILD.bazel`.
