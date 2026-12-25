#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# Install OpenROAD on Linux x86_64 from GitHub Releases.
#
# Ask in the terminal where to install:
#   curl -fsSL https://packages.openroad.tools/install.sh | bash
# Install only for the current user, without sudo:
#   curl -fsSL https://packages.openroad.tools/install.sh | bash -s user
#
# The braces make Bash read the whole script first, so a partial download runs nothing.
{
set -euo pipefail

readonly INSTALL_COMMAND="curl -fsSL https://packages.openroad.tools/install.sh | bash"
readonly RELEASES_URL="https://github.com/The-OpenROAD-Project/OpenROAD/releases"
readonly RELEASES_API="https://api.github.com/repos/The-OpenROAD-Project/OpenROAD/releases"
readonly STABLE_TAG='[0-9]{2}Q[1-4]'
readonly NIGHTLY_TAG='[0-9]{2}Q[1-4]-[0-9]+-g[0-9a-f]+'

# Runtime packages. release_packaging_test.sh compares them with the
# dependencies in deb-control.template and rpm-spec.template.
readonly DEB_LIBS="libx11-6 libx11-xcb1 libsm6 libice6 libxcb1 libxcb-cursor0
  libxcb-icccm4 libxcb-image0 libxcb-keysyms1 libxcb-randr0 libxcb-render0
  libxcb-render-util0 libxcb-shape0 libxcb-shm0 libxcb-sync1 libxcb-util1
  libxcb-xfixes0 libxcb-xkb1 libdbus-1-3 libfontconfig1 libxkbcommon0
  libxkbcommon-x11-0"
readonly RPM_LIBS="libX11 libX11-xcb libSM libICE libxcb xcb-util-cursor
  xcb-util-wm xcb-util-image xcb-util-keysyms xcb-util-renderutil xcb-util
  dbus-libs fontconfig libxkbcommon libxkbcommon-x11"
# Shared libraries that openroad loads from these packages. install_smoke.sh
# compares them with the libraries that the released binary needs.
readonly SONAMES="libX11.so.6 libX11-xcb.so.1 libSM.so.6 libICE.so.6 libxcb.so.1
  libxcb-cursor.so.0 libxcb-icccm.so.4 libxcb-image.so.0 libxcb-keysyms.so.1
  libxcb-randr.so.0 libxcb-render.so.0 libxcb-render-util.so.0
  libxcb-shape.so.0 libxcb-shm.so.0 libxcb-sync.so.1 libxcb-util.so.1
  libxcb-xfixes.so.0 libxcb-xkb.so.1 libdbus-1.so.3 libfontconfig.so.1
  libxkbcommon.so.0 libxkbcommon-x11.so.0"

SCOPE=""          # all or user. Empty means that the menu asks.
CHANNEL=stable    # stable or nightly
CHANNEL_ARGS=()   # the options that select this release again
VERSION=""
ASSUME_YES=0
DRY_RUN=0
OS_ID=unknown
OS_VERSION=""
OS_FAMILY=none    # deb, rpm, or none
MISSING_LIBS=()
EPEL_NEEDED=""
SUDO=()
TMP=""

usage() {
  cat <<USAGE
Install OpenROAD on Linux x86_64 from GitHub Releases.

Usage:
  $INSTALL_COMMAND
  $INSTALL_COMMAND -s user
  bash install.sh [user] [OPTIONS]

Without an argument, a menu asks where to install.

  user, --user    install only for the current user, in ~/.local, without sudo
  --yes           ask nothing, and install for all users, in /usr, unless
                  "user" is set (for CI)
  --stable        install the newest quarterly release (default)
  --nightly       install the newest daily pre-release
  --version TAG   install one release, for example 27Q1
  --dry-run       print the commands and install nothing
  --help          show this help

To give options to the piped command, add them after "bash -s user" or "bash -s --":
  $INSTALL_COMMAND -s -- --nightly
USAGE
}

log() { echo "install.sh: $*" >&2; }
die() {
  log "error: $*"
  exit 1
}

fetch() { curl --proto '=https' --proto-redir '=https' --tlsv1.2 -fsSL --retry 3 "$@"; }

run() {
  if ((DRY_RUN)); then
    echo "+ $*"
  else
    "$@"
  fi
}

as_root() { run "${SUDO[@]}" "$@"; }

# Print the command that runs this script again for the same release.
# $1 is "user" or an option.
rerun_command() {
  local args=("$@" "${CHANNEL_ARGS[@]}")
  if [[ ${#args[@]} -gt 0 && "${args[0]}" == -* ]]; then args=(-- "${args[@]}"); fi
  echo "  $INSTALL_COMMAND${args[*]:+ -s ${args[*]}}"
}

parse_args() {
  while (($#)); do
    case "$1" in
      user | --user) SCOPE=user ;;
      --yes) ASSUME_YES=1 ;;
      --stable) CHANNEL=stable ;;
      --nightly) CHANNEL=nightly ;;
      --version)
        (($# >= 2)) || die "--version needs a value"
        [[ "$2" =~ ^($STABLE_TAG|$NIGHTLY_TAG)$ ]] \
          || die "invalid version: $2 (examples: 27Q1, 26Q4-4713-gc17e13f496)"
        VERSION="$2"
        shift
        ;;
      --dry-run) DRY_RUN=1 ;;
      --help | -h)
        usage
        exit 0
        ;;
      *) die "unknown argument: $1 (see --help)" ;;
    esac
    shift
  done
  if [[ -z "$SCOPE" ]] && ((ASSUME_YES)); then SCOPE=all; fi
  if [[ -n "$VERSION" ]]; then
    CHANNEL_ARGS=(--version "$VERSION")
  elif [[ "$CHANNEL" == nightly ]]; then
    CHANNEL_ARGS=(--nightly)
  fi
}

check_platform() {
  local glibc tool
  [[ "$(uname -s)" == Linux ]] || die "only Linux is supported"
  [[ "$(uname -m)" == x86_64 ]] || die "only x86_64 is supported, and this machine is $(uname -m)"
  glibc="$(getconf GNU_LIBC_VERSION 2>/dev/null)" || glibc="glibc 0"
  [[ "$(printf '%s\n' 2.28 "${glibc#glibc }" | sort -V | sed -n 1p)" == 2.28 ]] \
    || die "OpenROAD needs glibc 2.28 or later"
  for tool in curl sha256sum awk sed grep sort tar gzip mktemp; do
    command -v "$tool" >/dev/null || die "$tool is missing. Install it and try again."
  done
  if [[ -r /etc/os-release ]]; then
    # shellcheck source=/dev/null
    OS_ID="$(. /etc/os-release && echo "${ID:-unknown}")"
    # shellcheck source=/dev/null
    OS_VERSION="$(. /etc/os-release && echo "${VERSION_ID:-}")"
  fi
  case "$OS_ID:$OS_VERSION" in
    ubuntu:22.04 | ubuntu:24.04 | ubuntu:26.04 | debian:12 | debian:13) OS_FAMILY=deb ;;
    rocky:8* | rocky:9* | rocky:10* | rhel:8* | rhel:9* | rhel:10*) OS_FAMILY=rpm ;;
  esac
  [[ "$SCOPE" == user || "$OS_FAMILY" != none ]] \
    || die "OpenROAD has no tested package for this system ($OS_ID $OS_VERSION).
To install OpenROAD only for you, run:
$(rerun_command user)"
}

# In "curl | bash", standard input is this script, so the menu uses the terminal.
check_terminal() {
  { : </dev/tty; } 2>/dev/null || die "there is no terminal for the menu.
To install for all users, run:
$(rerun_command --yes)
To install only for you, run:
$(rerun_command user)"
}

# Print the newest release tag that matches the regular expression $1.
newest_tag() {
  fetch "$RELEASES_API?per_page=100" -o "$TMP/releases.json" \
    || die "cannot read the release list from GitHub. Try again later, or select a release from $RELEASES_URL with --version."
  { grep -oE "\"tag_name\": *\"$1\"" "$TMP/releases.json" || true; } | cut -d'"' -f4 | sort -rV | sed -n 1p
}

resolve_version() {
  local url
  [[ -z "$VERSION" ]] || return 0
  if [[ "$CHANNEL" == nightly ]]; then
    VERSION="$(newest_tag "$NIGHTLY_TAG")"
    [[ -n "$VERSION" ]] || die "no nightly release was found at $RELEASES_URL"
    return 0
  fi
  # This redirect has no API rate limit. It can name a release that is not quarterly.
  url="$(fetch -o /dev/null -w '%{url_effective}' "$RELEASES_URL/latest")" \
    || die "cannot read the latest release from GitHub"
  if [[ "$url" != "$RELEASES_URL" ]]; then
    VERSION="${url##*/}"
    [[ "$VERSION" =~ ^$STABLE_TAG$ ]] || VERSION="$(newest_tag "$STABLE_TAG")"
  fi
  if [[ -z "$VERSION" ]]; then
    CHANNEL_ARGS=(--nightly)
    die "there is no stable release yet. The first stable release will be 27Q1.
To install the newest nightly release now, run:
$(rerun_command ${SCOPE:+"${SCOPE/all/--yes}"})"
  fi
}

# A file with the right name can be for another architecture. Bytes 0 to 4 of an
# ELF file are the magic number and the class (2 is 64-bit), and bytes 18 and 19
# are the machine (0x3e is x86-64).
is_x86_64_library() {
  local header
  [[ -f "$1" ]] || return 1
  header="$(od -An -v -tx1 -N20 "$1" 2>/dev/null | tr -d ' \n')"
  [[ "${header:0:10}" == 7f454c4602 && "${header:36}" == 3e00 ]]
}

find_missing_libraries() {
  local cache="" soname path dir dirs
  # ldconfig is not on the PATH of a normal Debian user. When ldconfig -p is
  # unavailable, fall back to standard x86_64 library directories.
  if ! cache="$(PATH="$PATH:/usr/sbin:/sbin" ldconfig -p 2>/dev/null)"; then
    cache=""
  fi
  IFS=: read -ra dirs <<<"${LD_LIBRARY_PATH:-}"
  if [[ -z "$cache" ]]; then
    dirs+=(/lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu /lib64 /usr/lib64)
  fi
  for soname in $SONAMES; do
    # The cache can have several entries, also for a library that was removed.
    path="$cache"
    while [[ "$path" == *$'\t'"$soname (libc6,x86-64"* ]]; do
      path="${path#*$'\t'"$soname (libc6,x86-64"}"
      path="${path#* => }"
      if [[ -e "${path%%$'\n'*}" ]]; then continue 2; fi
    done
    for dir in "${dirs[@]}"; do
      if [[ -n "$dir" ]] && is_x86_64_library "$dir/$soname"; then continue 2; fi
    done
    MISSING_LIBS+=("$soname")
  done
}

ask_scope() {
  local answer with_sudo=", with sudo" libs_first=""
  ((EUID != 0)) || with_sudo=""
  ((${#MISSING_LIBS[@]} == 0)) || libs_first=" (install the missing libraries first)"
  cat >/dev/tty <<MENU

Install OpenROAD $VERSION:
  1) for all users, in /usr$with_sudo (default)
  2) only for you, in ~/.local, without sudo$libs_first
MENU
  while [[ -z "$SCOPE" ]]; do
    printf 'Enter 1 or 2 [1]: ' >/dev/tty
    read -r answer </dev/tty || die "nothing was selected"
    case "$answer" in
      "" | 1) SCOPE=all ;;
      2) SCOPE=user ;;
    esac
  done
}

# Download one file of the release to $TMP and check its SHA-256.
download() {
  local url="$RELEASES_URL/download/$VERSION" expected actual
  if ((DRY_RUN)); then
    echo "+ download $url/$1 and check its SHA-256"
    return 0
  fi
  log "download $url/$1"
  if ! fetch "$url/SHA256SUMS" -o "$TMP/SHA256SUMS" || ! fetch "$url/$1" -o "$TMP/$1"; then
    die "the download failed. Check that $RELEASES_URL has the release $VERSION."
  fi
  expected="$(awk -v f="$1" '$2 == f || $2 == "*" f { print $1 }' "$TMP/SHA256SUMS")"
  actual="$(sha256sum "$TMP/$1" | cut -d' ' -f1)"
  [[ -n "$expected" && "$actual" == "$expected" ]] \
    || die "the SHA-256 of $1 is not correct. Nothing was installed. Try again."
}

get_root() {
  ((EUID != 0)) || return 0
  command -v sudo >/dev/null || die "sudo is not installed, so OpenROAD cannot be installed for all users.
To install OpenROAD only for you, run:
$(rerun_command user)"
  SUDO=(sudo)
  ((!DRY_RUN)) || return 0
  if ((ASSUME_YES)); then SUDO+=(-n); fi
  # Get the password before the download. "sudo -v" can ask for a password that
  # the install does not need, so run a command.
  "${SUDO[@]}" true || die "sudo did not give root access.
To install OpenROAD only for you, run:
$(rerun_command user)"
}

# RHEL 8 and its rebuilds take xcb-util-cursor from EPEL.
needs_epel() {
  local dnf_cmd=(dnf)
  [[ "$OS_FAMILY" == rpm && "$OS_VERSION" == 8* ]] || return 1
  if [[ -z "$EPEL_NEEDED" ]]; then
    if ((!DRY_RUN && ${#SUDO[@]})); then dnf_cmd=("${SUDO[@]}" dnf); fi
    if rpm -q xcb-util-cursor.x86_64 >/dev/null 2>&1 \
      || rpm -q epel-release >/dev/null 2>&1 \
      || { command -v dnf >/dev/null && "${dnf_cmd[@]}" -q list --available xcb-util-cursor.x86_64 </dev/null >/dev/null 2>&1; }; then
      EPEL_NEEDED=0
    else
      EPEL_NEEDED=1
    fi
  fi
  [[ "$EPEL_NEEDED" == 1 ]]
}

install_for_all_users() {
  local file
  get_root
  if [[ "$OS_FAMILY" == deb ]]; then
    file="openroad_${VERSION}_amd64.deb"
    download "$file"
    # apt reads the file as the user _apt, so the directory cannot stay private.
    # First remove the write access that a umask such as 002 gives to the group,
    # or another user could replace the checked package.
    chmod -R go-w "$TMP"
    chmod -R a+rX "$TMP"
    as_root apt-get update || log "warning: apt-get update failed for at least one package source"
    as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y --allow-downgrades "$TMP/$file"
  else
    if needs_epel && [[ "$OS_ID" == rhel ]]; then
      die "dnf cannot find xcb-util-cursor in the enabled repositories. Enable EPEL 8 (or check repository access) and try again."
    fi
    # The package version cannot contain a hyphen: 26Q4-4713-gc17e13f496 is 26Q4-4713.gc17e13f496.
    if [[ "$VERSION" == *-* ]]; then
      file="${VERSION#*-}"
      file="openroad-${VERSION%%-*}-${file/-/.}.x86_64.rpm"
    else
      file="openroad-$VERSION-1.x86_64.rpm"
    fi
    download "$file"
    if needs_epel; then as_root dnf -y install epel-release; fi
    as_root dnf -y install "$TMP/$file"
  fi
  finish /usr/bin
}

# Stop when a library is missing, and show how to install it.
require_libraries() {
  local libs how="Install them with the package manager of your system, and try again."
  ((${#MISSING_LIBS[@]})) || return 0
  log "OpenROAD needs ${#MISSING_LIBS[@]} system libraries that are missing: ${MISSING_LIBS[*]}"
  case "$OS_FAMILY" in
    deb)
      libs="$(awk '{ $1 = $1; printf "%s%s", (NR > 1 ? " " : ""), $0 }' <<<"$DEB_LIBS")"
      how="$(printf '%s\n' "An administrator can install them with:" \
        "  sudo apt-get update && sudo apt-get install -y --no-install-recommends $libs" "Then try again.")"
      ;;
    rpm)
      libs="$(awk '{ $1 = $1; printf "%s%s", (NR > 1 ? " " : ""), $0 }' <<<"$RPM_LIBS")"
      if needs_epel && [[ "$OS_ID" == rhel ]]; then
        how="$(printf '%s\n' "dnf cannot find xcb-util-cursor in the enabled repositories. Enable EPEL 8 (or check repository access), then an administrator can install them with:" \
          "  sudo dnf install -y $libs" "Then try again.")"
      elif needs_epel; then
        how="$(printf '%s\n' "An administrator can install them with:" \
          "  sudo dnf install -y epel-release && sudo dnf install -y $libs" "Then try again.")"
      else
        how="$(printf '%s\n' "An administrator can install them with:" \
          "  sudo dnf install -y $libs" "Then try again.")"
      fi
      ;;
  esac
  die "OpenROAD cannot start without the missing system libraries. Nothing was installed.
$how"
}

install_for_user() {
  local dir target files desktop prefix="${HOME:?HOME is not set}/.local" file="openroad-$VERSION-linux-x86_64.tar.gz"
  require_libraries
  download "$file"
  if ((DRY_RUN)); then
    echo "+ extract $file to $prefix"
    return 0
  fi
  tar --no-same-owner -xzf "$TMP/$file" -C "$TMP"
  # The archive has the paths of an install in /usr.
  desktop="$TMP/usr/share/applications/openroad.desktop"
  case "$prefix" in
    *[=%\\\"\`\$\&\|[:cntrl:]]*)
      # The desktop entry format cannot hold "=" in Exec, and the others need an escape.
      log "warning: no desktop entry is installed, because of a special character in $prefix"
      rm "$desktop"
      ;;
    *) sed -i -e "s|=/usr/|=$prefix/|" -e "s|^Exec=openroad |Exec=\"$prefix/bin/openroad\" |" "$desktop" ;;
  esac
  # Do not extract to ~/.local: it can have symbolic links to directories, and
  # tar replaces them or fails, depending on its version.
  shopt -s globstar nullglob
  for dir in "$TMP"/usr/**/; do
    target="$prefix/${dir#"$TMP"/usr/}"
    mkdir -p "$target"
    files=()
    for file in "$dir"*; do
      if [[ -f "$file" ]]; then files+=("$file"); fi
    done
    if ((${#files[@]})); then cp --remove-destination -t "$target" "${files[@]}"; fi
  done
  finish "$prefix/bin"
}

# Check that the openroad binary in $1 starts, and that the shell finds it.
finish() {
  local got found
  ((!DRY_RUN)) || return 0
  got="$("$1/openroad" -version | awk 'NR == 1 { print $1 }')" \
    || die "OpenROAD is in $1, but it does not start. See the message above."
  [[ "$got" == "$VERSION" ]] \
    || die "OpenROAD in $1 reports version ${got:-unknown}, expected $VERSION."
  log "OpenROAD $VERSION is installed: $1/openroad"
  found="$(command -v openroad 2>/dev/null || true)"
  if [[ -z "$found" ]]; then
    log "to use the openroad command, add this line to ~/.bashrc and open a new terminal:"
    echo "  export PATH=\"$1:\$PATH\"" >&2
  elif [[ ! "$found" -ef "$1/openroad" ]]; then
    log "note: 'openroad' in PATH resolves to $found instead of $1/openroad"
  fi
}

main() {
  parse_args "$@"
  check_platform
  if [[ -z "$SCOPE" ]]; then check_terminal; fi
  TMP="$(mktemp -d)"
  trap 'rm -rf "$TMP"' EXIT
  resolve_version
  find_missing_libraries
  if [[ -z "$SCOPE" ]]; then ask_scope; fi
  if [[ "$SCOPE" == user ]]; then
    install_for_user
  else
    install_for_all_users
  fi
}

main "$@"
exit
}
