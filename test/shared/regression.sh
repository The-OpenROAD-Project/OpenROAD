#!/usr/bin/env bash

## SPDX-License-Identifier: BSD-3-Clause
## Copyright (c) 2024-2026, The OpenROAD Authors

set -e

# The module entry point is a symlink under openroad/<module>/test.
_get_tool_name()
{
    local script_dir
    script_dir=$(cd -- "$(dirname "$0")" && pwd -P)
    local module_path=${script_dir##*/openroad/}
    if [[ $module_path == "$script_dir" || $module_path != */test ]]; then
        echo 'regression: use a regression link under openroad/<module>/test' >&2
        exit 2
    fi
    tool=${module_path%%/*}
}

# Usage: ./regression [-R <regex>] [bazel test args...]
_bazel_regression()
{
    local regex="."
    if [[ ${1:-} == -R ]]; then
        if [ $# -lt 2 ]; then
            echo "regression: -R needs a regex" >&2
            exit 2
        fi
        regex=$2
        shift 2
    fi

    local bazel=bazelisk
    if ! command -v "$bazel" >/dev/null 2>&1; then
        bazel=bazel
    fi
    if ! command -v "$bazel" >/dev/null 2>&1; then
        echo "regression: neither bazelisk nor bazel is on PATH" >&2
        exit 1
    fi

    # The bazel query lexer has no escapes, so pick a quote that the regex
    # does not contain.
    local q
    if [[ "$regex" != *'"'* ]]; then
        q='"'
    elif [[ "$regex" != *"'"* ]]; then
        q="'"
    else
        echo "regression: the -R regex cannot contain both \" and '" >&2
        exit 2
    fi

    # Exclude "manual" targets; Bazel formats list attrs as "[a, b]".
    local pkg="//openroad/${tool}/..."
    local query="filter(${q}${regex}${q}, kind(\".*_test rule\", ${pkg}))"
    query+=' except attr("tags", "[\[ ]manual[,\]]", '"${pkg})"
    local targets
    targets=$("$bazel" query --output=label "$query")
    if [ -z "$targets" ]; then
        echo "regression: no test in //openroad/${tool}/... matches '${regex}'" >&2
        exit 1
    fi

    local target_list=()
    while IFS= read -r target; do
        target_list+=("$target")
    done <<< "$targets"
    echo "regression: running ${#target_list[@]} test(s) that match '${regex}'"
    # Skip platform-incompatible explicit targets (such as GPU-only tests).
    "$bazel" test --skip_incompatible_explicit_targets "$@" "${target_list[@]}"
}

_get_tool_name

_bazel_regression "$@"
