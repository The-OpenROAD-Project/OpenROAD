#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${REPO_ROOT}"

if [[ -z "${RELEASE_VERSION:-}" ]]; then
  echo "ERROR: RELEASE_VERSION must be set." >&2
  exit 1
fi

VERSION="${RELEASE_VERSION#v}"
if [[ ! "${VERSION}" =~ ^[0-9][A-Za-z0-9.+~-]*$ ]]; then
  echo "ERROR: Invalid RELEASE_VERSION '${RELEASE_VERSION}' (normalized: '${VERSION}')." >&2
  exit 1
fi

BIN_PATH="bazel-bin/openroad-qt"
DESKTOP_SRC="bazel-bin/openroad/gui/openroad.desktop"
ICON_SRC="openroad/gui/resources/icon.png"
MAN_CAT_SRC="bazel-bin/docs/cat"
MAN_HTML_SRC="bazel-bin/docs/html"
GPL_LICENSE_SRC="openroad/sta/LICENSE"
BSD_LICENSE_SRC="LICENSE"

if [[ ! -f "${BIN_PATH}" || ! -x "${BIN_PATH}" ]]; then
  echo "ERROR: Built binary not found or not executable at '${BIN_PATH}'." >&2
  exit 1
fi

ACTUAL_VERSION="$("./${BIN_PATH}" -version | awk 'NR == 1 { gsub(/[[:space:]]+/, ""); print }')"
if [[ "${ACTUAL_VERSION}" != "${VERSION}" ]]; then
  echo "ERROR: Binary version '${ACTUAL_VERSION}' does not match RELEASE_VERSION '${VERSION}'." >&2
  exit 1
fi

for required_file in \
  "${DESKTOP_SRC}" \
  "${ICON_SRC}" \
  "${GPL_LICENSE_SRC}" \
  "${BSD_LICENSE_SRC}" \
  "${SCRIPT_DIR}/copyright.template" \
  "${SCRIPT_DIR}/third-party-notices.template" \
  "${SCRIPT_DIR}/deb-control.template"; do
  if [[ ! -f "${required_file}" ]]; then
    echo "ERROR: Required file missing: '${required_file}'." >&2
    exit 1
  fi
done

for required_dir in "${MAN_CAT_SRC}" "${MAN_HTML_SRC}"; do
  if [[ ! -d "${required_dir}" ]]; then
    echo "ERROR: Required directory missing: '${required_dir}'." >&2
    exit 1
  fi
done

SOURCE_REF="${VERSION##*-g}"
SOURCE_URL="https://github.com/The-OpenROAD-Project/OpenROAD/tree/${SOURCE_REF}"

# Stage shared /usr payload tree so .deb, .rpm, and .tar.gz ship identical files.
if [[ -e pkg/payload ]]; then
  chmod -R u+w pkg/payload
  rm -rf pkg/payload
fi

PAYLOAD_USR="pkg/payload/usr"
install -d -m 0755 \
  "${PAYLOAD_USR}/bin" \
  "${PAYLOAD_USR}/share/openroad/gui" \
  "${PAYLOAD_USR}/share/applications" \
  "${PAYLOAD_USR}/share/openroad/man" \
  "${PAYLOAD_USR}/share/doc/openroad"

install -m 0755 "${BIN_PATH}" "${PAYLOAD_USR}/bin/openroad"
install -m 0644 "${ICON_SRC}" "${PAYLOAD_USR}/share/openroad/gui/icon.png"

sed "s|@OPENROAD_PREFIX@|/usr|g" "${DESKTOP_SRC}" > "${PAYLOAD_USR}/share/applications/openroad.desktop"
chmod 0644 "${PAYLOAD_USR}/share/applications/openroad.desktop"

command cp -rL "${MAN_CAT_SRC}" "${PAYLOAD_USR}/share/openroad/man/cat"
command cp -rL "${MAN_HTML_SRC}" "${PAYLOAD_USR}/share/openroad/man/html"
chmod -R u+w "${PAYLOAD_USR}/share/openroad/man"
find "${PAYLOAD_USR}/share/openroad/man" -type d -exec chmod 0755 {} +
find "${PAYLOAD_USR}/share/openroad/man" -type f -exec chmod 0644 {} +

sed \
  -e "s|@VERSION@|${VERSION}|g" \
  -e "s|@SOURCE_URL@|${SOURCE_URL}|g" \
  "${SCRIPT_DIR}/copyright.template" > "${PAYLOAD_USR}/share/doc/openroad/copyright"
chmod 0644 "${PAYLOAD_USR}/share/doc/openroad/copyright"

sed \
  -e "s|@VERSION@|${VERSION}|g" \
  -e "s|@SOURCE_URL@|${SOURCE_URL}|g" \
  "${SCRIPT_DIR}/third-party-notices.template" > "${PAYLOAD_USR}/share/doc/openroad/THIRD-PARTY-NOTICES"
chmod 0644 "${PAYLOAD_USR}/share/doc/openroad/THIRD-PARTY-NOTICES"

install -m 0644 "${GPL_LICENSE_SRC}" "${PAYLOAD_USR}/share/doc/openroad/LICENSE.GPL-3.0"
install -m 0644 "${BSD_LICENSE_SRC}" "${PAYLOAD_USR}/share/doc/openroad/LICENSE.BSD-3-Clause"

# Build Debian staging tree from the shared payload.
if [[ -e pkg/deb ]]; then
  chmod -R u+w pkg/deb
  rm -rf pkg/deb
fi

install -d -m 0755 pkg/deb pkg/deb/DEBIAN
command cp -a "${PAYLOAD_USR}" pkg/deb/usr

CHANGELOG_DATE="$(LC_ALL=C date -u '+%a, %d %b %Y %H:%M:%S +0000')"
cat <<EOF | gzip -9n > pkg/deb/usr/share/doc/openroad/changelog.Debian.gz
openroad (${VERSION}) unstable; urgency=medium

  * Release ${VERSION}.

 -- The OpenROAD Project <openroad@openroad.tools>  ${CHANGELOG_DATE}
EOF
chmod 0644 pkg/deb/usr/share/doc/openroad/changelog.Debian.gz

(
  cd pkg/deb
  find usr -type f -print0 | LC_ALL=C sort -z | xargs -0 md5sum
) > pkg/deb/DEBIAN/md5sums
chmod 0644 pkg/deb/DEBIAN/md5sums

INSTALLED_SIZE="$(du -sk pkg/deb/usr | awk '{print $1}')"
sed \
  -e "s|@VERSION@|${VERSION}|g" \
  -e "s|@INSTALLED_SIZE@|${INSTALLED_SIZE}|g" \
  "${SCRIPT_DIR}/deb-control.template" > pkg/deb/DEBIAN/control
chmod 0644 pkg/deb/DEBIAN/control

rm -rf dist
mkdir -p dist
DEB_OUT="dist/openroad_${VERSION}_amd64.deb"
dpkg-deb --build --root-owner-group -Zxz pkg/deb "${DEB_OUT}"

printf '%s\n' "${VERSION}" > dist/VERSION

dpkg-deb --info "${DEB_OUT}"
dpkg-deb --contents "${DEB_OUT}" | awk 'NR <= 20'
