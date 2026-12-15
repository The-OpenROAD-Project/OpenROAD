#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
#
# Bazel --run_under wrapper for mull-runner.
# Optional test env vars (pass via --test_env=...):
#   MULL_INCLUDE_PATH   Comma-separated path regexes to restrict mutants to
#                       (e.g. --test_env=MULL_INCLUDE_PATH=openroad/syn/src/lir).
#                       Unset: defaults to the test's module, openroad/<module>/,
#                       for tests under //openroad/<module>/. Set but empty
#                       (--test_env=MULL_INCLUDE_PATH=): mutate everything.
#   MULL_GIT_DIFF_REF   Git ref to restrict mutants to changed lines
#                       (e.g. --test_env=MULL_GIT_DIFF_REF=origin/master)
#   MULL_ALLOW_SURVIVING=1  Report surviving mutants without failing the test
#   MULL_MIN_SCORE=N    Fail only if mutation score is below N (0-100)
#   MULL_TIMEOUT=MS     Per-run timeout in milliseconds (default: 30000)
#   MULL_WORKERS=N      Mutants run in parallel (default: 4). Total load is N
#                       times the number of test targets Bazel runs at once.
set -euo pipefail

# --- begin runfiles.bash initialization v3 ---
set -uo pipefail; set +e; f=bazel_tools/tools/bash/runfiles/runfiles.bash
source "${RUNFILES_DIR:-/dev/null}/$f" 2>/dev/null || \
  source "$(grep -sm1 "^$f " "${RUNFILES_MANIFEST_FILE:-/dev/null}" | cut -f2- -d' ')" 2>/dev/null || \
  source "$0.runfiles/$f" 2>/dev/null || \
  source "$(grep -sm1 "^$f " "$0.runfiles_manifest" | cut -f2- -d' ')" 2>/dev/null || \
  source "$(grep -sm1 "^$f " "$0.exe.runfiles_manifest" | cut -f2- -d' ')" 2>/dev/null || \
  { echo>&2 "ERROR: cannot find $f"; exit 1; }; f=; set -e
# --- end runfiles.bash initialization v3 ---

MULL_RUNNER="$(rlocation mull/rust/mull-tools/mull-runner || rlocation _main/bazel/mull/mull_runner || true)"
if [[ -z "${MULL_RUNNER}" || ! -x "${MULL_RUNNER}" ]]; then
  MULL_RUNNER="$(find -L "${RUNFILES_DIR:-$0.runfiles}" -name mull-runner -type f -executable 2>/dev/null | head -n 1 || true)"
fi

if [[ -z "${MULL_RUNNER}" || ! -x "${MULL_RUNNER}" ]]; then
  echo "ERROR: could not locate mull-runner binary in runfiles" >&2
  exit 1
fi

BASE_CONFIG="$(rlocation _main/bazel/mull/mull.yml || true)"
TEST_BIN="$1"
shift

# Score a test only on its own module's code, not on shared code (utl, odb,
# ...) that it happens to execute.
if [[ -z "${MULL_INCLUDE_PATH+x}" \
  && "${TEST_TARGET:-}" =~ ^@{0,2}//openroad/([^/:]+)[/:] ]]; then
  MULL_INCLUDE_PATH="openroad/${BASH_REMATCH[1]}/"
fi

if [[ -n "${MULL_INCLUDE_PATH:-}" || -n "${MULL_GIT_DIFF_REF:-}" ]]; then
  TMP_CONFIG="${TEST_TMPDIR:-/tmp}/mull_effective.yml"
  if [[ -n "${BASE_CONFIG}" && -f "${BASE_CONFIG}" ]]; then
    cp "${BASE_CONFIG}" "${TMP_CONFIG}"
  else
    : > "${TMP_CONFIG}"
  fi
  if [[ -n "${MULL_INCLUDE_PATH:-}" ]]; then
    printf '\nincludePaths:\n' >> "${TMP_CONFIG}"
    IFS=',' read -ra PATHS <<< "${MULL_INCLUDE_PATH}"
    for p in "${PATHS[@]}"; do
      printf "  - '%s'\n" "${p//\'/\'\'}" >> "${TMP_CONFIG}"
    done
  fi
  if [[ -n "${MULL_GIT_DIFF_REF:-}" ]]; then
    printf '\ngitDiffRef: "%s"\n' "${MULL_GIT_DIFF_REF}" >> "${TMP_CONFIG}"
    GIT_ROOT="${MULL_GIT_PROJECT_ROOT:-}"
    if [[ -z "${GIT_ROOT}" && -n "${BASE_CONFIG}" && -f "${BASE_CONFIG}" ]]; then
      REAL_CFG="$(realpath "${BASE_CONFIG}" 2>/dev/null || true)"
      if [[ "${REAL_CFG}" == */bazel/mull/mull.yml ]]; then
        GIT_ROOT="${REAL_CFG%/bazel/mull/mull.yml}"
      fi
    fi
    if [[ -n "${GIT_ROOT}" ]]; then
      printf 'gitProjectRoot: "%s"\n' "${GIT_ROOT}" >> "${TMP_CONFIG}"
    fi
  fi
  export MULL_CONFIG="${TMP_CONFIG}"
elif [[ -n "${BASE_CONFIG}" && -f "${BASE_CONFIG}" ]]; then
  export MULL_CONFIG="${BASE_CONFIG}"
fi

MULL_WORKERS="${MULL_WORKERS:-4}"
if [[ ! "${MULL_WORKERS}" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: MULL_WORKERS must be a positive integer, got '${MULL_WORKERS}'" >&2
  exit 1
fi

ARGS=(
  --no-cache
  "--timeout=${MULL_TIMEOUT:-30000}"
  "--workers=${MULL_WORKERS}"
  --reporters=IDE
  --ide-reporter-show-killed
)
if [[ "${MULL_ALLOW_SURVIVING:-0}" == "1" ]]; then
  ARGS+=(--allow-surviving)
fi
if [[ -n "${MULL_MIN_SCORE:-}" ]]; then
  ARGS+=(--mutation-score-threshold="${MULL_MIN_SCORE}")
fi
if [[ -n "${TEST_UNDECLARED_OUTPUTS_DIR:-}" ]]; then
  ARGS+=(--reporters=Elements "--report-dir=${TEST_UNDECLARED_OUTPUTS_DIR}")
fi

# Crashed mutant subprocesses (e.g. out-of-bounds segfaults that properly kill
# a mutant) leave GoogleTest's TEST_PREMATURE_EXIT_FILE behind, and parallel
# mutant workers race on Bazel's XML_OUTPUT_FILE (recording killed mutants as
# XML failures). Unset both so Bazel reports mull-runner's own exit status.
unset TEST_PREMATURE_EXIT_FILE XML_OUTPUT_FILE

exec "${MULL_RUNNER}" "${ARGS[@]}" "${TEST_BIN}" -- --gtest_fail_fast "$@"
