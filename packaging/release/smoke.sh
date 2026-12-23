#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=packaging/release/common.sh
. "${SCRIPT_DIR}/common.sh"

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
  echo "Usage: $0 <deb|rpm|tar> [cli|gui|both]" >&2
  exit 2
fi

PKG_TYPE="$1"
MODE="${2:-cli}"

case "${PKG_TYPE}" in
  deb|rpm|tar) ;;
  *)
    echo "ERROR: Unsupported package type '${PKG_TYPE}' (expected 'deb', 'rpm', or 'tar')." >&2
    exit 2
    ;;
esac

case "${MODE}" in
  cli|gui|both) ;;
  *)
    echo "ERROR: Unsupported mode '${MODE}' (expected 'cli', 'gui', or 'both')." >&2
    exit 2
    ;;
esac

EXPECTED_VERSION="$(read_dist_version /dist)"

# Phase 1: install only the OpenROAD package (no xvfb/xauth) so CLI checks
# validate minimal runtime dependencies without GUI test helpers masking gaps.
if [ "${PKG_TYPE}" = "deb" ]; then
  export DEBIAN_FRONTEND=noninteractive
  DEB_FILE=""
  for f in /dist/openroad_*_amd64.deb; do
    if [ -f "$f" ]; then
      DEB_FILE="$f"
      break
    fi
  done
  if [ -z "${DEB_FILE}" ]; then
    echo "ERROR: No .deb package found in /dist." >&2
    exit 1
  fi

  apt-get update -qq
  apt-get install -y -qq "${DEB_FILE}"
elif [ "${PKG_TYPE}" = "rpm" ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
  case "${VERSION_ID:-}" in
    8*)
      dnf -y install epel-release
      ;;
  esac

  RPM_FILE=""
  for f in /dist/openroad-*.x86_64.rpm; do
    if [ -f "$f" ]; then
      RPM_FILE="$f"
      break
    fi
  done
  if [ -z "${RPM_FILE}" ]; then
    echo "ERROR: No .rpm package found in /dist." >&2
    exit 1
  fi

  dnf -y install "${RPM_FILE}"
else
  export DEBIAN_FRONTEND=noninteractive
  TAR_FILE=""
  for f in /dist/openroad-*-linux-x86_64.tar.gz; do
    if [ -f "$f" ]; then
      TAR_FILE="$f"
      break
    fi
  done
  if [ -z "${TAR_FILE}" ]; then
    echo "ERROR: No .tar.gz archive found in /dist." >&2
    exit 1
  fi

  XCB_PKGS="$(parse_xcb_runtime_deps "${SCRIPT_DIR}/deb-control.template")"

  apt-get update -qq
  # shellcheck disable=SC2086
  apt-get install -y -qq --no-install-recommends ${XCB_PKGS}

  tar --no-overwrite-dir -xzf "${TAR_FILE}" -C /
fi

ACTUAL_VERSION="$(openroad -version | awk 'NR == 1 { gsub(/[[:space:]]+/, ""); print }')"
if [ "${ACTUAL_VERSION}" != "${EXPECTED_VERSION}" ]; then
  echo "ERROR: openroad -version reported '${ACTUAL_VERSION}', expected '${EXPECTED_VERSION}'." >&2
  exit 1
fi
echo "Verified openroad -version: ${ACTUAL_VERSION}"

for expected_file in \
  /usr/share/applications/openroad.desktop \
  /usr/share/openroad/gui/icon.png \
  /usr/share/licenses/openroad/copyright \
  /usr/share/licenses/openroad/LICENSE.GPL-3.0 \
  /usr/share/licenses/openroad/LICENSE.BSD-3-Clause \
  /usr/share/licenses/openroad/LICENSE.Apache-2.0 \
  /usr/share/licenses/openroad/LICENSE.MIT \
  /usr/share/licenses/openroad/LICENSE.MPL-2.0 \
  /usr/share/licenses/openroad/LICENSE.Unicode-3.0 \
  /usr/share/licenses/openroad/LICENSE.Tcl \
  /usr/share/licenses/openroad/LICENSE.ABC \
  /usr/share/licenses/openroad/LICENSE.HarfBuzz \
  /usr/share/licenses/openroad/LICENSE.webp \
  /usr/share/licenses/openroad/LICENSE.CUDD \
  /usr/share/licenses/openroad/LICENSE.yosys-slang \
  /usr/share/licenses/openroad/LICENSE.png \
  /usr/share/licenses/openroad/LICENSE.bzip2 \
  /usr/share/licenses/openroad/LICENSE.PCRE2 \
  /usr/share/licenses/openroad/LICENSE.DejaVu-Bitstream-Vera \
  /usr/share/licenses/openroad/LICENSE.linenoise \
  /usr/share/licenses/openroad/LICENSE.munkres \
  /usr/share/licenses/openroad/LICENSE.gif-h \
  /usr/share/licenses/openroad/LICENSE.google-icons \
  /usr/share/licenses/openroad/LICENSE.def-lef \
  /usr/share/licenses/openroad/THIRD-PARTY-NOTICES \
  /usr/share/licenses/openroad/THIRD-PARTY-LICENSES-WEB.txt; do
  if [ ! -f "${expected_file}" ]; then
    echo "ERROR: Expected file missing after install: ${expected_file}" >&2
    exit 1
  fi
done

if [ "${PKG_TYPE}" = "deb" ] || [ "${PKG_TYPE}" = "tar" ]; then
  if [ ! -f /usr/share/doc/openroad/copyright ]; then
    echo "ERROR: Expected Debian copyright file missing: /usr/share/doc/openroad/copyright" >&2
    exit 1
  fi
fi

if [ ! -d /usr/share/openroad/man/cat ]; then
  echo "ERROR: Expected directory missing after install: /usr/share/openroad/man/cat" >&2
  exit 1
fi

if [ "${MODE}" = "cli" ] || [ "${MODE}" = "both" ]; then
  CLI_TCL="/tmp/openroad-cli-smoke.tcl"
  cat > "${CLI_TCL}" <<'EOF'
set ver [string trim [ord::openroad_version]]
if { $ver ne $::env(EXPECTED_VERSION) } {
  puts stderr "ERROR: ord::openroad_version returned '$ver', expected '$::env(EXPECTED_VERSION)'"
  exit 1
}
man -no_pager openroad
EOF
  EXPECTED_VERSION="${EXPECTED_VERSION}" openroad -no_init -no_splash -exit "${CLI_TCL}" >/dev/null
  rm -f "${CLI_TCL}"
  echo "Verified CLI Tcl version and man page lookup."
fi

# Phase 2: install only headless Xvfb packages and verify Qt GUI startup.
if [ "${MODE}" = "gui" ] || [ "${MODE}" = "both" ]; then
  if [ "${PKG_TYPE}" = "rpm" ]; then
    dnf -y install xorg-x11-server-Xvfb xorg-x11-xauth
  else
    apt-get install -y -qq xvfb xauth
  fi

  rm -f /tmp/openroad-gui-smoke.marker
  timeout 120 xvfb-run -a openroad -gui -no_init -no_settings -exit /pkg/gui-smoke.tcl
  if [ ! -f /tmp/openroad-gui-smoke.marker ]; then
    echo "ERROR: GUI smoke marker /tmp/openroad-gui-smoke.marker was not created." >&2
    exit 1
  fi
  echo "Verified headless GUI smoke test."
fi
