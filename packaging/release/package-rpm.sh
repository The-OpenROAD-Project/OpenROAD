#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${REPO_ROOT}"

# shellcheck source=packaging/release/common.sh
. "${SCRIPT_DIR}/common.sh"

STAGE_ROOT="${STAGE_ROOT:-${REPO_ROOT}/pkg}"
DIST_DIR="${DIST_DIR:-${REPO_ROOT}/dist}"

VERSION="$(read_dist_version "${DIST_DIR}")"
PAYLOAD_DIR="$(resolve_rpm_payload_dir "${STAGE_ROOT}")"
read -r RPM_VERSION RPM_RELEASE < <(split_rpm_version "${VERSION}")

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

render_rpm_spec \
  "${SCRIPT_DIR}/rpm-spec.template" \
  "${SPEC}" \
  "${RPM_VERSION}" \
  "${RPM_RELEASE}" \
  "${VERSION}" \
  "${PAYLOAD_DIR}" \
  "${CHANGELOG_DATE}"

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
