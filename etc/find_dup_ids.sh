#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# Check for duplicate logger message IDs across all source files.
set -e

if [[ -z "${RUNFILES_DIR:-}" ]]; then
    if [[ -d "$0.runfiles" ]]; then
        RUNFILES_DIR="$0.runfiles"
    else
        RUNFILES_DIR="$(cd "$(dirname "$0")" && pwd)"
    fi
fi

FIND_MESSAGES="${RUNFILES_DIR}/_main/etc/find_messages.py"
if [ ! -f "${FIND_MESSAGES}" ]; then
    echo "ERROR: Cannot find find_messages.py at ${FIND_MESSAGES}" >&2
    exit 1
fi
# Absolute: the scan below runs from a different directory.
FIND_MESSAGES="$(realpath "${FIND_MESSAGES}")"

# Resolve PYTHON3_ROOTPATH before cd below leaves the runfiles root.
if [[ -n "${PYTHON3_ROOTPATH:-}" ]]; then
    PYTHON3="$(realpath "${PYTHON3_ROOTPATH}")"
else
    PYTHON3=python3
fi

# Run from the source tree. A test runs in its runfiles directory, which holds
# nothing but its own declared data, so scanning "openroad" from there would walk a
# path that does not exist -- find_messages.py would report zero messages and
# the check would pass unconditionally. MODULE.bazel is declared as data purely
# so its runfiles entry is a symlink pointing back at the real workspace, the
# same handle the lint tests use.
[ -L MODULE.bazel ] || { echo "MODULE.bazel missing from runfiles" >&2; exit 1; }
cd "$(dirname "$(readlink MODULE.bazel)")"

# Scan all of openroad/ to catch duplicate IDs across modules (not just within one).
"${PYTHON3}" "${FIND_MESSAGES}" -d openroad > /dev/null
