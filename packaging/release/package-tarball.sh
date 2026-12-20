#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${REPO_ROOT}"

STAGE_ROOT="${STAGE_ROOT:-pkg}"
DIST_DIR="${DIST_DIR:-dist}"

if [[ ! -f "${DIST_DIR}/VERSION" ]]; then
  echo "ERROR: ${DIST_DIR}/VERSION not found. Run packaging/release/stage-payload.sh first." >&2
  exit 1
fi

VERSION="$(tr -d '[:space:]' < "${DIST_DIR}/VERSION")"
if [[ ! "${VERSION}" =~ ^[0-9][A-Za-z0-9.+~-]*$ ]]; then
  echo "ERROR: Invalid version '${VERSION}' in ${DIST_DIR}/VERSION." >&2
  exit 1
fi

PAYLOAD_DIR="${STAGE_ROOT}/payload"
if [[ ! -d "${PAYLOAD_DIR}/usr" ]]; then
  echo "ERROR: Staged payload tree ${PAYLOAD_DIR}/usr not found. Run packaging/release/stage-payload.sh first." >&2
  exit 1
fi

mkdir -p "${DIST_DIR}"
rm -f "${DIST_DIR}"/openroad-*-linux-x86_64.tar.gz
TAR_OUT="${DIST_DIR}/openroad-${VERSION}-linux-x86_64.tar.gz"

if tar --version 2>/dev/null | grep -qi 'gnu'; then
  tar --owner=0 --group=0 --numeric-owner -C "${PAYLOAD_DIR}" -czf "${TAR_OUT}" usr
else
  tar --uid 0 --gid 0 --numeric-owner -C "${PAYLOAD_DIR}" -czf "${TAR_OUT}" usr
fi

ls -lh "${TAR_OUT}"
tar -tzf "${TAR_OUT}" | awk 'NR <= 20'
