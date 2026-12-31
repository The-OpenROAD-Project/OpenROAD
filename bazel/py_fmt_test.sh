#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

TOOL="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
GIT="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
GIT_LS_FILES="$(realpath "bazel/git_ls_files.sh")"

# Needed so py_binary invoked via realpath finds runfiles after cd.
export RUNFILES_DIR="${RUNFILES_DIR:-${PWD%/*}}"

# MODULE.bazel in data deps resolves the workspace root (no -f for macOS).
[ -L MODULE.bazel ] || { echo "MODULE.bazel missing from runfiles" >&2; exit 1; }
WORKSPACE="$(dirname "$(readlink MODULE.bazel)")"
cd "$WORKSPACE"

# Exclusions (third-party) come from [tool.black] in pyproject.toml.
"${GIT_LS_FILES}" "${GIT}" '*.py' -z | xargs -0 "${TOOL}" --check
