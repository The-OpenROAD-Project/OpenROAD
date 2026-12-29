#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

GIT_LS_FILES="$1"
GIT="$2"

"${GIT_LS_FILES}" "${GIT}" -z \
    '*.h' '*.hh' '*.hpp' '*.hxx' '*.c' '*.cc' '*.cpp' '*.cxx' \
    ':^openroad/odb/src/codeGenerator/' \
    ':^third-party/'
