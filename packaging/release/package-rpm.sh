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

if [[ "${VERSION}" == *-* ]]; then
  RPM_VERSION="${VERSION%%-*}"
  RPM_RELEASE="${VERSION#*-}"
  RPM_RELEASE="${RPM_RELEASE//-/.}"
else
  RPM_VERSION="${VERSION}"
  RPM_RELEASE="1"
fi

if ! command -v rpmbuild >/dev/null 2>&1; then
  dnf -y --setopt=install_weak_deps=False install rpm-build
fi

TOPDIR="${REPO_ROOT}/pkg/rpmbuild"
rm -rf "${TOPDIR}"
mkdir -p "${TOPDIR}/BUILD" "${TOPDIR}/BUILDROOT" "${TOPDIR}/RPMS" \
  "${TOPDIR}/SOURCES" "${TOPDIR}/SPECS" "${TOPDIR}/SRPMS"

CHANGELOG_DATE="$(LC_ALL=C date -u '+%a %b %d %Y')"
SPEC="${TOPDIR}/SPECS/openroad.spec"

sed \
  -e "s|@VERSION@|${RPM_VERSION}|g" \
  -e "s|@RELEASE@|${RPM_RELEASE}|g" \
  -e "s|@FULL_VERSION@|${VERSION}|g" \
  -e "s|@PAYLOAD_DIR@|${REPO_ROOT}/pkg/payload|g" \
  -e "s|@CHANGELOG_DATE@|${CHANGELOG_DATE}|g" \
  "${SCRIPT_DIR}/rpm-spec.template" > "${SPEC}"

rpmbuild --define "_topdir ${TOPDIR}" -bb "${SPEC}"

shopt -s nullglob
rpms=("${TOPDIR}/RPMS/x86_64"/openroad-*.rpm)
if [[ ${#rpms[@]} -eq 0 ]]; then
  echo "ERROR: No RPM produced under ${TOPDIR}/RPMS/x86_64." >&2
  exit 1
fi

mkdir -p dist
command cp -f "${rpms[@]}" dist/
chmod -R a+rwX dist "${TOPDIR}"

for rpm_file in dist/openroad-*.rpm; do
  rpm -qip "${rpm_file}"
  rpm -qlp "${rpm_file}" | awk 'NR <= 20'
done
