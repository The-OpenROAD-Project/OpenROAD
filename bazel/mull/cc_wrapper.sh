#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
#
# Thin wrapper around clang++ that injects Mull's -fpass-plugin (passed via
# MULL_PLUGIN) using MULL_CLANG only for OpenROAD production sources, and
# delegates all other compiles to DEFAULT_CLANG (hermetic-llvm).
set -euo pipefail

SHOULD_MUTATE=0
for arg in "$@"; do
  case "$arg" in
    openroad/*_test.cc|openroad/*_test.cpp|openroad/*/test/*|openroad/sta/*|openroad/tst/*)
      ;;
    openroad/*.cc|openroad/*.cpp|openroad/*.cxx|bazel/mull/smoke_math.cc)
      SHOULD_MUTATE=1
      ;;
  esac
done

if [[ "${SHOULD_MUTATE}" -eq 1 && -n "${MULL_PLUGIN:-}" ]]; then
  exec "${MULL_CLANG}" "$@" \
    "-fpass-plugin=${MULL_PLUGIN}" \
    -fprofile-instr-generate -fcoverage-mapping \
    -g -grecord-command-line -O0 -U_FORTIFY_SOURCE
fi

exec "${DEFAULT_CLANG:-${MULL_CLANG}}" "$@"
