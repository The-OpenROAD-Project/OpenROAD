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

PAYLOAD_USR="${STAGE_ROOT}/payload/usr"
if [[ ! -d "${PAYLOAD_USR}" ]]; then
  echo "ERROR: Staged payload tree ${PAYLOAD_USR} not found. Run packaging/release/stage-payload.sh first." >&2
  exit 1
fi

if [[ ! -f "${SCRIPT_DIR}/deb-control.template" ]]; then
  echo "ERROR: Required template missing: '${SCRIPT_DIR}/deb-control.template'." >&2
  exit 1
fi

DEB_STAGE="${STAGE_ROOT}/deb"
if [[ -e "${DEB_STAGE}" ]]; then
  chmod -R u+w "${DEB_STAGE}"
  rm -rf "${DEB_STAGE}"
fi

install -d -m 0755 "${DEB_STAGE}" "${DEB_STAGE}/DEBIAN"
command cp -a "${PAYLOAD_USR}" "${DEB_STAGE}/usr"

CHANGELOG_DATE="$(LC_ALL=C date -u '+%a, %d %b %Y %H:%M:%S +0000')"
cat <<EOF | gzip -9n > "${DEB_STAGE}/usr/share/doc/openroad/changelog.Debian.gz"
openroad (${VERSION}) unstable; urgency=medium

  * Release ${VERSION}.

 -- The OpenROAD Project <openroad@openroad.tools>  ${CHANGELOG_DATE}
EOF
chmod 0644 "${DEB_STAGE}/usr/share/doc/openroad/changelog.Debian.gz"

(
  cd "${DEB_STAGE}"
  find usr -type f -print0 | LC_ALL=C sort -z | xargs -0 md5sum
) > "${DEB_STAGE}/DEBIAN/md5sums"
chmod 0644 "${DEB_STAGE}/DEBIAN/md5sums"

INSTALLED_SIZE="$(du -sk "${DEB_STAGE}/usr" | awk '{print $1}')"
sed \
  -e "s|@VERSION@|${VERSION}|g" \
  -e "s|@INSTALLED_SIZE@|${INSTALLED_SIZE}|g" \
  "${SCRIPT_DIR}/deb-control.template" > "${DEB_STAGE}/DEBIAN/control"
chmod 0644 "${DEB_STAGE}/DEBIAN/control"

mkdir -p "${DIST_DIR}"
rm -f "${DIST_DIR}"/openroad_*_amd64.deb
DEB_OUT="${DIST_DIR}/openroad_${VERSION}_amd64.deb"
dpkg-deb --build --root-owner-group -Zxz "${DEB_STAGE}" "${DEB_OUT}"

dpkg-deb --info "${DEB_OUT}"
dpkg-deb --contents "${DEB_OUT}" | awk 'NR <= 20'
