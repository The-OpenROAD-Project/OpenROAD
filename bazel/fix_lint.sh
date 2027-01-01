#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2026, The OpenROAD Authors

set -euo pipefail

TCL_TIDY_SH="$1"
TCLFMT="$2"
TCL_LINT_SH="$3"
TCLINT="$4"
BZL_TIDY_SH="$5"
BZL_FMT_BUILDIFIER="$6"
BZL_LINT_SH="$7"
BZL_LINT_BUILDIFIER="$8"
GIT="$9"
YAML_TIDY_SH="${10:-}"
YAMLFIX="${11:-}"
PY_TIDY_SH="${12:-}"
BLACK="${13:-}"
CC_TIDY_SH="${14:-}"
CLANG_FORMAT="${15:-}"

export BUILD_WORKSPACE_DIRECTORY="${BUILD_WORKSPACE_DIRECTORY:-$PWD}"
"${TCL_TIDY_SH}" "${TCLFMT}" "${GIT}"
"${TCL_LINT_SH}" "${TCLINT}" "${GIT}" || rc=$?

"${BZL_TIDY_SH}" "${BZL_FMT_BUILDIFIER}" "${GIT}"
"${BZL_LINT_SH}" "${BZL_LINT_BUILDIFIER}" "${GIT}" || rc=$?

if [ -n "${YAML_TIDY_SH}" ] && [ -n "${YAMLFIX}" ]; then
    "${YAML_TIDY_SH}" "${YAMLFIX}" "${GIT}" || rc=$?
fi

if [ -n "${PY_TIDY_SH}" ] && [ -n "${BLACK}" ]; then
    "${PY_TIDY_SH}" "${BLACK}" "${GIT}" || rc=$?
fi

if [ -n "${CC_TIDY_SH}" ] && [ -n "${CLANG_FORMAT}" ]; then
    "${CC_TIDY_SH}" "${CLANG_FORMAT}" "${GIT}" || rc=$?
fi

"${GIT}" -C "$BUILD_WORKSPACE_DIRECTORY" status

if [ "${rc:-0}" -ne 0 ]; then
    echo "Error: lint violations remain that require manual fixes." >&2
fi
exit "${rc:-0}"
