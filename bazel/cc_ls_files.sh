#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# List the C/C++ files for the Bazel clang-format targets, NUL-separated.
# git_ls_files.sh excludes submodules such as openroad/sta.
# This script also excludes generator templates and vendored third-party code.

set -euo pipefail

GIT_LS_FILES="$1"
GIT="$2"

"${GIT_LS_FILES}" "${GIT}" -z \
    '*.h' '*.hh' '*.hpp' '*.hxx' '*.c' '*.cc' '*.cpp' '*.cxx' \
    ':^openroad/odb/src/codeGenerator/' \
    ':^third-party/'
