#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
cd "${REPO_ROOT}"

# shellcheck source=packaging/release/common.sh
. "${SCRIPT_DIR}/common.sh"

if [[ -z "${RELEASE_VERSION:-}" ]]; then
  echo "ERROR: RELEASE_VERSION must be set." >&2
  exit 1
fi

VERSION="$(normalize_release_version "${RELEASE_VERSION}")"
if ! validate_release_version "${VERSION}"; then
  echo "ERROR: Invalid RELEASE_VERSION '${RELEASE_VERSION}' (normalized: '${VERSION}')." >&2
  exit 1
fi

BIN_PATH="${OPENROAD_BIN:-bazel-bin/openroad/openroad}"
DESKTOP_SRC="${DESKTOP_SRC:-bazel-bin/openroad/gui/openroad.desktop}"
ICON_SRC="${ICON_SRC:-openroad/gui/resources/icon.png}"
MAN_CAT_SRC="${MAN_CAT_SRC:-bazel-bin/docs/cat}"
MAN_HTML_SRC="${MAN_HTML_SRC:-bazel-bin/docs/html}"
WEB_LICENSES_SRC="${WEB_LICENSES_SRC:-bazel-bin/openroad/web/bundle/THIRD_PARTY_LICENSES.txt}"
GPL_LICENSE_SRC="${GPL_LICENSE_SRC:-openroad/sta/LICENSE}"
BSD_LICENSE_SRC="${BSD_LICENSE_SRC:-LICENSE}"
STAGE_ROOT="${STAGE_ROOT:-pkg}"
DIST_DIR="${DIST_DIR:-dist}"

if [[ ! -f "${BIN_PATH}" || ! -x "${BIN_PATH}" ]]; then
  echo "ERROR: Built binary not found or not executable at '${BIN_PATH}'." >&2
  exit 1
fi

if [[ "${BIN_PATH}" == /* ]]; then
  BIN_EXEC="${BIN_PATH}"
else
  BIN_EXEC="./${BIN_PATH}"
fi

ACTUAL_VERSION="$("${BIN_EXEC}" -version | awk 'NR == 1 { gsub(/[[:space:]]+/, ""); print }')"
if [[ "${ACTUAL_VERSION}" != "${VERSION}" ]]; then
  echo "ERROR: Binary version '${ACTUAL_VERSION}' does not match RELEASE_VERSION '${VERSION}'." >&2
  exit 1
fi

DEJAVU_LICENSE_SRC="openroad/web/fonts/LICENSE"
LINENOISE_LICENSE_SRC="third-party/linenoise/LICENSE"
MUNKRES_LICENSE_SRC="openroad/ppl/src/munkres/LICENSE"
GIFH_LICENSE_SRC="third-party/gif-h/LICENSE"
GOOGLE_ICONS_LICENSE_SRC="openroad/gui/resources/google_icons/LICENSE"
DEF_LEF_LICENSE_SRC="openroad/odb/src/def/LICENSE.TXT"

for required_file in \
  "${DESKTOP_SRC}" \
  "${ICON_SRC}" \
  "${WEB_LICENSES_SRC}" \
  "${GPL_LICENSE_SRC}" \
  "${BSD_LICENSE_SRC}" \
  "${DEJAVU_LICENSE_SRC}" \
  "${LINENOISE_LICENSE_SRC}" \
  "${MUNKRES_LICENSE_SRC}" \
  "${GIFH_LICENSE_SRC}" \
  "${GOOGLE_ICONS_LICENSE_SRC}" \
  "${DEF_LEF_LICENSE_SRC}" \
  "${SCRIPT_DIR}/LICENSE.Apache-2.0" \
  "${SCRIPT_DIR}/LICENSE.MIT" \
  "${SCRIPT_DIR}/LICENSE.MPL-2.0" \
  "${SCRIPT_DIR}/LICENSE.Unicode-3.0" \
  "${SCRIPT_DIR}/LICENSE.Tcl" \
  "${SCRIPT_DIR}/LICENSE.ABC" \
  "${SCRIPT_DIR}/LICENSE.HarfBuzz" \
  "${SCRIPT_DIR}/LICENSE.webp" \
  "${SCRIPT_DIR}/LICENSE.CUDD" \
  "${SCRIPT_DIR}/LICENSE.yosys-slang" \
  "${SCRIPT_DIR}/LICENSE.png" \
  "${SCRIPT_DIR}/LICENSE.bzip2" \
  "${SCRIPT_DIR}/LICENSE.PCRE2" \
  "${SCRIPT_DIR}/copyright.template" \
  "${SCRIPT_DIR}/third-party-notices.template"; do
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
PAYLOAD_DIR="${STAGE_ROOT}/payload"
if [[ -e "${PAYLOAD_DIR}" ]]; then
  chmod -R u+w "${PAYLOAD_DIR}"
  rm -rf "${PAYLOAD_DIR}"
fi

PAYLOAD_USR="${PAYLOAD_DIR}/usr"
LICENSE_DIR="${PAYLOAD_USR}/share/licenses/openroad"
DOC_DIR="${PAYLOAD_USR}/share/doc/openroad"

install -d -m 0755 \
  "${PAYLOAD_USR}/bin" \
  "${PAYLOAD_USR}/share/openroad/gui" \
  "${PAYLOAD_USR}/share/applications" \
  "${PAYLOAD_USR}/share/openroad/man" \
  "${LICENSE_DIR}" \
  "${DOC_DIR}"

install -m 0755 "${BIN_PATH}" "${PAYLOAD_USR}/bin/openroad"
install -m 0644 "${ICON_SRC}" "${PAYLOAD_USR}/share/openroad/gui/icon.png"

sed "s|@OPENROAD_PREFIX@|/usr|g" "${DESKTOP_SRC}" > "${PAYLOAD_USR}/share/applications/openroad.desktop"
chmod 0644 "${PAYLOAD_USR}/share/applications/openroad.desktop"

command cp -rL "${MAN_CAT_SRC}" "${PAYLOAD_USR}/share/openroad/man/cat"
command cp -rL "${MAN_HTML_SRC}" "${PAYLOAD_USR}/share/openroad/man/html"
chmod -R u+w "${PAYLOAD_USR}/share/openroad/man"
find "${PAYLOAD_USR}/share/openroad/man" -type d -exec chmod 0755 {} +
find "${PAYLOAD_USR}/share/openroad/man" -type f -exec chmod 0644 {} +

# Place all license texts and third-party notices under /usr/share/licenses/openroad/
# so they survive both Ubuntu dpkg.cfg.d/excludes and Rocky tsflags=nodocs.
sed \
  -e "s|@VERSION@|${VERSION}|g" \
  -e "s|@SOURCE_URL@|${SOURCE_URL}|g" \
  "${SCRIPT_DIR}/copyright.template" > "${LICENSE_DIR}/copyright"
chmod 0644 "${LICENSE_DIR}/copyright"
install -m 0644 "${LICENSE_DIR}/copyright" "${DOC_DIR}/copyright"

sed \
  -e "s|@VERSION@|${VERSION}|g" \
  -e "s|@SOURCE_URL@|${SOURCE_URL}|g" \
  "${SCRIPT_DIR}/third-party-notices.template" > "${LICENSE_DIR}/THIRD-PARTY-NOTICES"
chmod 0644 "${LICENSE_DIR}/THIRD-PARTY-NOTICES"

install -m 0644 "${GPL_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.GPL-3.0"
install -m 0644 "${BSD_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.BSD-3-Clause"
install -m 0644 "${SCRIPT_DIR}/LICENSE.Apache-2.0" "${LICENSE_DIR}/LICENSE.Apache-2.0"
install -m 0644 "${SCRIPT_DIR}/LICENSE.MIT" "${LICENSE_DIR}/LICENSE.MIT"
install -m 0644 "${SCRIPT_DIR}/LICENSE.MPL-2.0" "${LICENSE_DIR}/LICENSE.MPL-2.0"
install -m 0644 "${SCRIPT_DIR}/LICENSE.Unicode-3.0" "${LICENSE_DIR}/LICENSE.Unicode-3.0"
install -m 0644 "${SCRIPT_DIR}/LICENSE.Tcl" "${LICENSE_DIR}/LICENSE.Tcl"
install -m 0644 "${SCRIPT_DIR}/LICENSE.ABC" "${LICENSE_DIR}/LICENSE.ABC"
install -m 0644 "${SCRIPT_DIR}/LICENSE.HarfBuzz" "${LICENSE_DIR}/LICENSE.HarfBuzz"
install -m 0644 "${SCRIPT_DIR}/LICENSE.webp" "${LICENSE_DIR}/LICENSE.webp"
install -m 0644 "${SCRIPT_DIR}/LICENSE.CUDD" "${LICENSE_DIR}/LICENSE.CUDD"
install -m 0644 "${SCRIPT_DIR}/LICENSE.yosys-slang" "${LICENSE_DIR}/LICENSE.yosys-slang"
install -m 0644 "${SCRIPT_DIR}/LICENSE.png" "${LICENSE_DIR}/LICENSE.png"
install -m 0644 "${SCRIPT_DIR}/LICENSE.bzip2" "${LICENSE_DIR}/LICENSE.bzip2"
install -m 0644 "${SCRIPT_DIR}/LICENSE.PCRE2" "${LICENSE_DIR}/LICENSE.PCRE2"
install -m 0644 "${DEJAVU_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.DejaVu-Bitstream-Vera"
install -m 0644 "${LINENOISE_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.linenoise"
install -m 0644 "${MUNKRES_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.munkres"
install -m 0644 "${GIFH_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.gif-h"
install -m 0644 "${GOOGLE_ICONS_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.google-icons"
install -m 0644 "${DEF_LEF_LICENSE_SRC}" "${LICENSE_DIR}/LICENSE.def-lef"
install -m 0644 "${WEB_LICENSES_SRC}" "${LICENSE_DIR}/THIRD-PARTY-LICENSES-WEB.txt"

mkdir -p "${DIST_DIR}"
printf '%s\n' "${VERSION}" > "${DIST_DIR}/VERSION"
echo "Staged OpenROAD ${VERSION} payload in ${PAYLOAD_USR}"
