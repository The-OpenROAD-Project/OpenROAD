#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# Shared POSIX sh helpers for OpenROAD release packaging and smoke tests.

normalize_release_version() {
  printf '%s\n' "${1#v}"
}

validate_release_version() {
  case "${1:-}" in
    ''|*[!A-Za-z0-9.+~-]*)
      return 1
      ;;
    [0-9]*)
      return 0
      ;;
    *)
      return 1
      ;;
  esac
}

validate_quarterly_tag() {
  case "${1:-}" in
    [0-9][0-9]Q[1-4])
      return 0
      ;;
    *)
      return 1
      ;;
  esac
}

read_dist_version() {
  _dist_dir="$1"
  if [ ! -f "${_dist_dir}/VERSION" ]; then
    echo "ERROR: ${_dist_dir}/VERSION not found. Run packaging/release/stage-payload.sh first." >&2
    return 1
  fi
  _ver="$(tr -d '[:space:]' < "${_dist_dir}/VERSION")"
  if ! validate_release_version "${_ver}"; then
    echo "ERROR: Invalid version '${_ver}' in ${_dist_dir}/VERSION." >&2
    return 1
  fi
  printf '%s\n' "${_ver}"
}

split_rpm_version() {
  _ver="$1"
  case "${_ver}" in
    *-*)
      printf '%s %s\n' "${_ver%%-*}" "$(printf '%s' "${_ver#*-}" | tr '-' '.')"
      ;;
    *)
      printf '%s 1\n' "${_ver}"
      ;;
  esac
}

resolve_rpm_payload_dir() {
  _stage_root="$1"
  if [ ! -d "${_stage_root}/payload/usr" ]; then
    echo "ERROR: Staged payload tree ${_stage_root}/payload/usr not found. Run packaging/release/stage-payload.sh first." >&2
    return 1
  fi
  (cd "${_stage_root}/payload" && pwd)
}

escape_sed_replacement() {
  printf '%s' "$1" | sed -e 's/[\&|]/\\&/g'
}

render_rpm_spec() {
  _template="$1"
  _out_spec="$2"
  _rpm_version="$(escape_sed_replacement "$3")"
  _rpm_release="$(escape_sed_replacement "$4")"
  _full_version="$(escape_sed_replacement "$5")"
  _payload_dir="$(escape_sed_replacement "$6")"
  _changelog_date="$(escape_sed_replacement "$7")"

  sed \
    -e "s|@VERSION@|${_rpm_version}|g" \
    -e "s|@RELEASE@|${_rpm_release}|g" \
    -e "s|@FULL_VERSION@|${_full_version}|g" \
    -e "s|@PAYLOAD_DIR@|${_payload_dir}|g" \
    -e "s|@CHANGELOG_DATE@|${_changelog_date}|g" \
    "${_template}" > "${_out_spec}"
}

parse_xcb_runtime_deps() {
  awk -F': ' '/^Depends:/ {
    n = split($2, pkgs, /,[[:space:]]*/)
    for (i = 1; i <= n; i++) {
      gsub(/[[:space:]]*\([^)]*\)/, "", pkgs[i])
      gsub(/^[[:space:]]+|[[:space:]]+$/, "", pkgs[i])
      if (pkgs[i] != "" && pkgs[i] != "libc6") print pkgs[i]
    }
  }' "$1"
}
