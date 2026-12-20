#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${REPO_ROOT}"

STAGE_ROOT="${STAGE_ROOT:-${REPO_ROOT}/pkg}"
DIST_DIR="${DIST_DIR:-${REPO_ROOT}/dist}"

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

TMPDIR_RPM="$(mktemp -d)"
trap 'rm -rf "${TMPDIR_RPM}"' EXIT

TOPDIR="${TMPDIR_RPM}/rpmbuild"
mkdir -p "${TOPDIR}/BUILD" "${TOPDIR}/BUILDROOT" "${TOPDIR}/RPMS" \
  "${TOPDIR}/SOURCES" "${TOPDIR}/SPECS" "${TOPDIR}/SRPMS"

CHANGELOG_DATE="$(LC_ALL=C date -u '+%a %b %d %Y')"
SPEC="${TOPDIR}/SPECS/openroad.spec"

sed \
  -e "s|@VERSION@|${RPM_VERSION}|g" \
  -e "s|@RELEASE@|${RPM_RELEASE}|g" \
  -e "s|@FULL_VERSION@|${VERSION}|g" \
  -e "s|@PAYLOAD_DIR@|${PAYLOAD_DIR}|g" \
  -e "s|@CHANGELOG_DATE@|${CHANGELOG_DATE}|g" \
  "${SCRIPT_DIR}/rpm-spec.template" > "${SPEC}"

rpmbuild --define "_topdir ${TOPDIR}" -bb "${SPEC}"

shopt -s nullglob
rpms=("${TOPDIR}/RPMS/x86_64"/openroad-*.rpm)
if [[ ${#rpms[@]} -eq 0 ]]; then
  echo "ERROR: No RPM produced under ${TOPDIR}/RPMS/x86_64." >&2
  exit 1
fi

mkdir -p "${DIST_DIR}"
rm -f "${DIST_DIR}"/openroad-*.x86_64.rpm
for rpm_src in "${rpms[@]}"; do
  rpm_base="$(basename "${rpm_src}")"
  rpm_dest="${DIST_DIR}/${rpm_base}"
  command cp -f "${rpm_src}" "${rpm_dest}"
  chown --reference="${DIST_DIR}" "${rpm_dest}"
  chmod 0644 "${rpm_dest}"
  rpm -qip "${rpm_dest}"
  rpm -qlp "${rpm_dest}" | awk 'NR <= 20'
done
