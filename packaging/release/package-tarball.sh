#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${REPO_ROOT}"

if [[ ! -f dist/VERSION ]]; then
  echo "ERROR: dist/VERSION not found. Run packaging/release/package-deb.sh first." >&2
  exit 1
fi

VERSION="$(tr -d '[:space:]' < dist/VERSION)"
if [[ ! "${VERSION}" =~ ^[0-9][A-Za-z0-9.+~-]*$ ]]; then
  echo "ERROR: Invalid version '${VERSION}' in dist/VERSION." >&2
  exit 1
fi

if [[ ! -d pkg/payload/usr ]]; then
  echo "ERROR: Staged payload tree pkg/payload/usr not found." >&2
  exit 1
fi

mkdir -p dist
TAR_OUT="dist/openroad-${VERSION}-linux-x86_64.tar.gz"
tar --owner=0 --group=0 --numeric-owner -C pkg/payload -czf "${TAR_OUT}" usr

ls -lh "${TAR_OUT}"
tar -tzf "${TAR_OUT}" | awk 'NR <= 20'
