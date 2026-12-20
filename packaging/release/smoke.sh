#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
  echo "Usage: $0 <deb|rpm> [cli|gui]" >&2
  exit 2
fi

PKG_TYPE="$1"
MODE="${2:-cli}"

case "${PKG_TYPE}" in
  deb|rpm) ;;
  *)
    echo "ERROR: Unsupported package type '${PKG_TYPE}' (expected 'deb' or 'rpm')." >&2
    exit 2
    ;;
esac

case "${MODE}" in
  cli|gui) ;;
  *)
    echo "ERROR: Unsupported mode '${MODE}' (expected 'cli' or 'gui')." >&2
    exit 2
    ;;
esac

if [ ! -f /dist/VERSION ]; then
  echo "ERROR: /dist/VERSION not found." >&2
  exit 1
fi

EXPECTED_VERSION="$(tr -d '[:space:]' < /dist/VERSION)"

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
  if [ "${MODE}" = "gui" ]; then
    apt-get install -y -qq "${DEB_FILE}" xvfb xauth
  else
    apt-get install -y -qq "${DEB_FILE}"
  fi
else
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

  if [ "${MODE}" = "gui" ]; then
    dnf -y install "${RPM_FILE}" xorg-x11-server-Xvfb xorg-x11-xauth
  else
    dnf -y install "${RPM_FILE}"
  fi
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
  /usr/share/doc/openroad/copyright \
  /usr/share/doc/openroad/LICENSE.GPL-3.0 \
  /usr/share/doc/openroad/LICENSE.BSD-3-Clause \
  /usr/share/doc/openroad/THIRD-PARTY-NOTICES; do
  if [ ! -f "${expected_file}" ]; then
    echo "ERROR: Expected file missing after install: ${expected_file}" >&2
    exit 1
  fi
done

if [ ! -d /usr/share/openroad/man/cat ]; then
  echo "ERROR: Expected directory missing after install: /usr/share/openroad/man/cat" >&2
  exit 1
fi

if [ "${MODE}" = "gui" ]; then
  rm -f /tmp/openroad-gui-smoke.marker
  timeout 120 xvfb-run -a openroad -gui -no_init -no_settings -exit /pkg/gui-smoke.tcl
  if [ ! -f /tmp/openroad-gui-smoke.marker ]; then
    echo "ERROR: GUI smoke marker /tmp/openroad-gui-smoke.marker was not created." >&2
    exit 1
  fi
  echo "Verified headless GUI smoke test."
fi
