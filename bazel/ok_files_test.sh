#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# Check that no tracked .ok file contains "Differences found ".

set -euo pipefail

GIT="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
GIT_LS_FILES="$(realpath "bazel/git_ls_files.sh")"

[ -L MODULE.bazel ] || {
    echo "MODULE.bazel missing from runfiles" >&2
    exit 1
}
WORKSPACE="$(dirname "$(readlink MODULE.bazel)")"
cd "$WORKSPACE"

list="$(mktemp "${TEST_TMPDIR:-/tmp}/ok-files.XXXXXX")"
trap 'rm -f "$list"' EXIT

"${GIT_LS_FILES}" "${GIT}" -z -- '*.ok' > "$list"
if [ ! -s "$list" ]; then
    echo "No tracked .ok files found." >&2
    exit 1
fi

# Run grep in batches via xargs; invert exit 0/1 so matches fail and errors propagate.
if ! xargs -0 bash -c '
    rc=0
    grep -n -- "Differences found " "$@" || rc=$?
    if [ "$rc" -eq 0 ]; then
        exit 1
    fi
    if [ "$rc" -eq 1 ]; then
        exit 0
    fi
    exit "$rc"
' _ < "$list"; then
    echo "Found 'Differences found ' in one or more tracked .ok files." >&2
    exit 1
fi
