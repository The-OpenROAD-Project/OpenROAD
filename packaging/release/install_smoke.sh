#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# Test install.sh in a clean container of a supported system, as root:
#   docker run --rm -v "$PWD/dist:/dist:ro" -v "$PWD/packaging/release:/pkg:ro" \
#     ubuntu:24.04 bash /pkg/install_smoke.sh
#
# The tests run the commands of the install guide. A stub curl serves the
# script from /pkg and the packages from /dist, because they are not published yet.

set -euo pipefail

# shellcheck source=packaging/release/common.sh
. /pkg/common.sh

VERSION="$(read_dist_version /dist)"
INSTALL="curl -fsSL https://packages.openroad.tools/install.sh | bash"
OUT=/tmp/install-smoke.out
CURL_LOG=/tmp/curl.log

fail() {
  echo "FAIL: $*" >&2
  sed 's/^/  | /' "${OUT}" >&2
  exit 1
}

# Run a command as the test user without a terminal: "su -c" starts a new session.
no_terminal() { su tester -c "$1" </dev/null; }

# Run a command as the test user in a new pseudo terminal, and type $1 there.
terminal() {
  printf '%b' "$1" | script -qec "su tester --session-command '$2'" /dev/null
}

# expect STATUS NAME COMMAND...: run a command and check its exit status.
expect() {
  local want="$1" name="$2" rc=0
  shift 2
  : >"${CURL_LOG}"
  "$@" >"${OUT}" 2>&1 || rc=$?
  if [[ "${want}" == 0 && "${rc}" != 0 ]] || [[ "${want}" != 0 && "${rc}" == 0 ]]; then
    fail "${name}: exit status ${rc}"
  fi
  echo "PASS: ${name}"
}

says() { grep -qF -- "$1" "${OUT}" || fail "the output does not contain: $1"; }
no_download() { ! grep -q 'releases/download' "${CURL_LOG}" || fail "the script started a download"; }
not_installed() {
  [[ ! -e /usr/bin/openroad && ! -e ~tester/.local ]] || fail "the script installed files"
}
works() {
  local got
  got="$(su tester -c "$1 -version" | awk 'NR == 1 { print $1 }')"
  [[ "${got}" == "${VERSION}" ]] || fail "$1 -version printed '${got}', not '${VERSION}'"
}

# Print the libraries that the loader does not find now. A system can keep some
# of them after remove_package, because another package recommends them.
missing_libraries() { ldd /tmp/binary/usr/bin/openroad | awk '/not found/ { print $1 }' | sort; }
reports_missing_libraries() {
  [[ "$(sed -n 's/.*system libraries that are missing: //p' "${OUT}" | tr ' ' '\n' | sort)" == "$(missing_libraries)" ]] \
    || fail "the script and ldd do not agree about the missing libraries"
}

remove_package() {
  if command -v apt-get >/dev/null; then
    apt-get purge -y --auto-remove openroad
  else
    dnf -y remove openroad
  fi >/dev/null
}

# Install a small stand-in newer openroad package (99Q4) so the real /dist
# package exercises a downgrade path without needing a second real release.
install_newer_standin_package() {
  if command -v dpkg-deb >/dev/null; then
    mkdir -p /tmp/newer-deb/DEBIAN /tmp/newer-deb/usr/bin
    cat >/tmp/newer-deb/DEBIAN/control <<'CTRL'
Package: openroad
Version: 99Q4
Architecture: amd64
Maintainer: OpenROAD Test <test@openroad.invalid>
Description: Stand-in newer openroad package for downgrade smoke test
CTRL
    printf '#!/usr/bin/env bash\necho 99Q4\n' >/tmp/newer-deb/usr/bin/openroad
    chmod 755 /tmp/newer-deb/usr/bin/openroad
    dpkg-deb --build /tmp/newer-deb /tmp/openroad_99Q4_amd64.deb >/dev/null
    dpkg -i /tmp/openroad_99Q4_amd64.deb >/dev/null
    rm -rf /tmp/newer-deb /tmp/openroad_99Q4_amd64.deb
  else
    dnf -y -q --setopt=install_weak_deps=False install rpm-build >/dev/null
    mkdir -p /tmp/newer-rpm/SPECS
    cat >/tmp/newer-rpm/SPECS/openroad.spec <<'SPEC'
%global debug_package %{nil}
Name: openroad
Version: 99Q4
Release: 1
Summary: Stand-in newer openroad package for downgrade smoke test
License: BSD-3-Clause
%description
Stand-in newer openroad package for downgrade smoke test.
%install
mkdir -p %{buildroot}/usr/bin
printf '#!/usr/bin/env bash\necho 99Q4\n' > %{buildroot}/usr/bin/openroad
chmod 755 %{buildroot}/usr/bin/openroad
%files
/usr/bin/openroad
SPEC
    rpmbuild -bb --define "_topdir /tmp/newer-rpm" /tmp/newer-rpm/SPECS/openroad.spec >"${OUT}" 2>&1 \
      || fail "rpmbuild failed for stand-in newer package"
    rpm -i /tmp/newer-rpm/RPMS/x86_64/openroad-99Q4-1.x86_64.rpm
    rm -rf /tmp/newer-rpm
  fi
  [[ "$(/usr/bin/openroad -version | awk 'NR == 1 { print $1 }')" == "99Q4" ]] \
    || fail "stand-in newer package did not report 99Q4"
}

# --- Setup --------------------------------------------------------------------

cat >/usr/local/bin/curl <<'STUB'
#!/usr/bin/env bash
# Serve the URLs that install.sh reads. /tmp/stable has the tag of the latest full release.
set -euo pipefail
version="$(cat /dist/VERSION)" out=/dev/stdout format=""
while (($#)); do
  case "$1" in
    -o) out="$2"; shift ;;
    -w) format="$2"; shift ;;
    --proto | --proto-redir | --retry) shift ;;
    https://*) url="$1" ;;
  esac
  shift
done
echo "${url}" >>/tmp/curl.log
name="${url##*/}"
stable="$(cat /tmp/stable)"
case "${url}" in
  https://packages.openroad.tools/install.sh) cat /pkg/install.sh >"${out}" ;;
  */releases/latest)
    # GitHub goes to the release list when there is no full release.
    [[ "${format}" == '%{url_effective}' ]]
    echo "https://github.com/The-OpenROAD-Project/OpenROAD/releases${stable:+/tag/${stable}}"
    ;;
  */releases\?per_page=100)
    quarterly=""
    if [[ -e /tmp/synth-stable ]]; then quarterly='{"tag_name": "98Q4"}, {"tag_name": "99Q1"}, '; fi
    printf '[{"tag_name": "26Q3-9-g0000000"}, %s{"tag_name": "%s"}, {"tag_name": "v0.9.0-beta"}]\n' \
      "${quarterly}" "${version}" >"${out}"
    ;;
  */releases/download/"${version}"/SHA256SUMS) cat /dist/SHA256SUMS >"${out}" ;;
  */releases/download/"${version}"/*)
    cat "/dist/${name}" >"${out}"
    if [[ -e /tmp/corrupt ]]; then echo x >>"${out}"; fi
    ;;
  */releases/download/99Q1/*) cat "/tmp/synth-stable/${name}" >"${out}" ;;
  */releases/download/99Q1-1-g0000001/*) cat "/tmp/synth-space/${name}" >"${out}" ;;
  */releases/download/99Q1-2-g0000002/*) cat "/tmp/synth-badver/${name}" >"${out}" ;;
  *) exit 22 ;;
esac
STUB
chmod +x /usr/local/bin/curl
: >/tmp/stable
: >"${CURL_LOG}"
chmod 666 "${CURL_LOG}"
useradd -m tester

# A nightly version selects the nightly release. A quarterly version is the stable release.
NIGHTLY=(--nightly)
if validate_quarterly_tag "${VERSION}"; then
  NIGHTLY=(--stable)
  echo "${VERSION}" >/tmp/stable
fi

# --- Errors, on a system without the libraries and without sudo -----------------

# The tests in this section do not use the package lists of root, so get them now.
if command -v apt-get >/dev/null; then apt-get update -qq; else dnf -q makecache; fi >/tmp/lists.log 2>&1 &
LISTS_PID=$!

mkdir /tmp/binary
tar -xzf /dist/openroad-*-linux-x86_64.tar.gz -C /tmp/binary usr/bin/openroad
missing_libraries >/tmp/needed

expect 1 "for one user, libraries are missing" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
says "OpenROAD cannot start without the missing system libraries"
no_download
not_installed
reports_missing_libraries
LIBRARY_COMMAND="$(sed -n 's/^  \(sudo .*\)/\1/p' "${OUT}")"
[[ -n "${LIBRARY_COMMAND}" ]] || fail "the script did not show how to install the libraries"

# Library detection must still block the download if ldconfig -p fails.
printf '#!/usr/bin/env bash\nexit 1\n' >/usr/local/bin/ldconfig
chmod +x /usr/local/bin/ldconfig
expect 1 "for one user, libraries are missing without ldconfig" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
says "OpenROAD cannot start without the missing system libraries"
no_download
not_installed
rm /usr/local/bin/ldconfig

# A file that only has the name of a library does not count, also with a part of the header.
mkdir /tmp/fake-libs
while read -r soname; do printf '\177ELF\2\1>\0' >"/tmp/fake-libs/${soname}"; done </tmp/needed
expect 1 "for one user, LD_LIBRARY_PATH has files that are not libraries" \
  no_terminal "export LD_LIBRARY_PATH=/tmp/fake-libs; ${INSTALL} -s user ${NIGHTLY[*]}"
reports_missing_libraries
no_download
rm -r /tmp/fake-libs

expect 1 "sudo is missing" no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
says "sudo is not installed"
says "${INSTALL} -s user"
no_download
not_installed

expect 1 "no terminal for the menu" no_terminal "${INSTALL}"
says "there is no terminal"
says "${INSTALL} -s -- --yes"
says "${INSTALL} -s user"
no_download

command cp /etc/os-release /tmp/os-release
command cp --remove-destination /tmp/os-release /etc/os-release
sed -i -e 's/^ID=.*/ID=other/' -e 's/^VERSION_ID=.*/VERSION_ID=1/' /etc/os-release
expect 1 "unsupported system" no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
says "other 1"
says "${INSTALL} -s user"
no_download
if command -v rpm >/dev/null; then
  command cp /tmp/os-release /etc/os-release
  sed -i -e 's/^ID=.*/ID=rhel/' -e 's/^VERSION_ID=.*/VERSION_ID=8.10/' /etc/os-release
  if grep -qE '^VERSION_ID="?8' /tmp/os-release; then
    expect 1 "RHEL 8 one-user library hint omits epel-release" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
    says "OpenROAD cannot start without the missing system libraries"
    says "Enable EPEL 8"
    says "sudo dnf install -y libX11"
    ! grep -qF -- "dnf install -y epel-release" "${OUT}" || fail "RHEL 8 hint suggested dnf install epel-release"
    no_download
  else
    # EL9/EL10 repos already provide xcb-util-cursor without epel-release, simulating a mirrored EPEL repo on RHEL 8.
    expect 1 "RHEL 8 with repo providing xcb-util-cursor omits EPEL hint" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
    says "OpenROAD cannot start without the missing system libraries"
    says "An administrator can install them with:"
    says "sudo dnf install -y libX11"
    ! grep -qF -- "Enable EPEL 8" "${OUT}" || fail "RHEL 8 hint asked for EPEL when xcb-util-cursor was available"
    ! grep -qF -- "epel-release" "${OUT}" || fail "RHEL 8 hint mentioned epel-release when xcb-util-cursor was available"
    no_download
  fi
fi
command cp /tmp/os-release /etc/os-release

command mv /tmp/stable /tmp/stable.saved
: >/tmp/stable
if ! validate_quarterly_tag "${VERSION}"; then
  expect 1 "no stable release" no_terminal "${INSTALL} -s user"
  says "27Q1"
  says "${INSTALL} -s user --nightly"
  ! grep -q 'api.github.com' "${CURL_LOG}" || fail "no-stable check called the GitHub API"
  echo v0.9.0-beta >/tmp/stable
  expect 1 "no stable release, and the latest release is not quarterly" no_terminal "${INSTALL} -s user"
  says "there is no stable release yet"
  no_download
fi
command mv /tmp/stable.saved /tmp/stable

# --- For all users --------------------------------------------------------------

wait "${LISTS_PID}" || { cat /tmp/lists.log >&2; exit 1; }
if command -v apt-get >/dev/null; then
  DEBIAN_FRONTEND=noninteractive apt-get install -y -qq sudo >/dev/null
else
  dnf -y -q install sudo >/dev/null
fi

expect 1 "sudo needs a password" no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
says "sudo did not give root access"
says "${INSTALL} -s user"
no_download
echo 'tester ALL=(ALL) NOPASSWD: ALL' >/etc/sudoers.d/tester

expect 1 "end of input in the menu" terminal '' "${INSTALL} -s -- ${NIGHTLY[*]}"
says "nothing was selected"
no_download

touch /tmp/corrupt
expect 1 "wrong checksum" no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
says "SHA-256"
not_installed
rm /tmp/corrupt

expect 0 "dry run" no_terminal "${INSTALL} -s -- --yes --dry-run ${NIGHTLY[*]}"
no_download
not_installed

expect 0 "menu: Enter selects all users" terminal '\n' "${INSTALL} -s -- ${NIGHTLY[*]}"
says "2) only for you, in ~/.local"
works /usr/bin/openroad
[[ ! -e ~tester/.local ]] || fail "the script wrote to ~/.local"
remove_package

# With umask 002, a download is writable for the group. Nobody else may be able to
# replace the package after the checksum check, so look at it when apt-get reads it.
if command -v apt-get >/dev/null; then
  cat >/usr/local/bin/apt-get <<'STUB'
#!/usr/bin/env bash
for arg in "$@"; do
  if [[ "${arg}" == *.deb ]]; then find "$(dirname "${arg}")" -perm /022 >/tmp/writable; fi
done
exec /usr/bin/apt-get "$@"
STUB
  chmod +x /usr/local/bin/apt-get
fi
expect 0 "all users without the menu, with umask 002" no_terminal "umask 002; ${INSTALL} -s -- --yes ${NIGHTLY[*]}"
works /usr/bin/openroad
! grep -q 'libraries that are missing' "${OUT}" || fail "the script reported libraries that the package installs"
if command -v apt-get >/dev/null; then
  rm /usr/local/bin/apt-get
  [[ -e /tmp/writable ]] || fail "the test did not see the package"
  [[ ! -s /tmp/writable ]] || fail "another user can change the package: $(cat /tmp/writable)"
fi
remove_package

# In a container or a CI job, the script runs as root, often without sudo.
printf '#!/usr/bin/env bash\nexit 1\n' >/usr/local/bin/sudo
chmod +x /usr/local/bin/sudo
expect 0 "all users as root, without sudo" \
  bash -c "curl -fsSL https://packages.openroad.tools/install.sh -o /tmp/ci.sh && bash /tmp/ci.sh ${NIGHTLY[*]} --yes"
works /usr/bin/openroad
rm /usr/local/bin/sudo /tmp/ci.sh
remove_package

if command -v rpm >/dev/null && grep -qE '^VERSION_ID="?8' /tmp/os-release; then
  # Simulate RHEL 8 with a mirrored EPEL .repo file and no epel-release RPM installed.
  cp /etc/pki/rpm-gpg/RPM-GPG-KEY-EPEL-8 /etc/pki/rpm-gpg/RPM-GPG-KEY-MIRROR-EPEL-8
  sed 's|RPM-GPG-KEY-EPEL-8|RPM-GPG-KEY-MIRROR-EPEL-8|g' /etc/yum.repos.d/epel.repo >/etc/yum.repos.d/mirror-epel.repo
  rpm -e epel-release
  dnf -y -q remove xcb-util-cursor >/dev/null 2>&1 || true
  ! rpm -q xcb-util-cursor >/dev/null 2>&1 || fail "xcb-util-cursor is still installed before mirrored EPEL check"
  command cp /tmp/os-release /etc/os-release
  sed -i -e 's/^ID=.*/ID=rhel/' -e 's/^VERSION_ID=.*/VERSION_ID=8.10/' /etc/os-release
  expect 1 "RHEL 8 with mirrored EPEL omits EPEL hint for one user" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
  says "OpenROAD cannot start without the missing system libraries"
  says "An administrator can install them with:"
  says "sudo dnf install -y libX11"
  ! grep -qF -- "Enable EPEL 8" "${OUT}" || fail "RHEL 8 mirrored EPEL printed EPEL enablement hint"
  ! grep -qF -- "epel-release" "${OUT}" || fail "RHEL 8 mirrored EPEL mentioned epel-release"
  no_download
  expect 0 "RHEL 8 with mirrored EPEL installs for all users without epel-release" \
    no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
  works /usr/bin/openroad
  ! rpm -q epel-release >/dev/null 2>&1 || fail "installer installed epel-release when mirrored EPEL already provided xcb-util-cursor"
  remove_package
  rm -f /etc/yum.repos.d/mirror-epel.repo /etc/pki/rpm-gpg/RPM-GPG-KEY-MIRROR-EPEL-8
  expect 1 "RHEL 8 without EPEL fails before download for all users" no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
  says "Enable EPEL 8"
  no_download
  not_installed
  command cp /tmp/os-release /etc/os-release
fi

install_newer_standin_package
expect 0 "all users downgrades from a newer stand-in package" no_terminal "${INSTALL} -s -- --yes ${NIGHTLY[*]}"
works /usr/bin/openroad
remove_package

# --- For one user -----------------------------------------------------------------

# On Rocky Linux 9, ldconfig -p still lists libraries that dnf removed.
expect 1 "for one user, the libraries are missing again" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
reports_missing_libraries
no_download
expect 0 "install the libraries with the command that the script shows" \
  no_terminal "export DEBIAN_FRONTEND=noninteractive; ${LIBRARY_COMMAND/apt-get install/-E apt-get install}"
rm /etc/sudoers.d/tester
not_installed

# The two other ways to find the libraries: the standard directories when ldconfig
# fails, and LD_LIBRARY_PATH when ldconfig does not list them.
LIB_DIR=/usr/lib64
if command -v apt-get >/dev/null; then LIB_DIR=/usr/lib/x86_64-linux-gnu; fi
printf '#!/usr/bin/env bash\nexit 1\n' >/usr/local/bin/ldconfig
chmod +x /usr/local/bin/ldconfig
expect 0 "for one user, libraries are found without ldconfig" no_terminal "${INSTALL} -s user --dry-run ${NIGHTLY[*]}"
printf '#!/usr/bin/env bash\necho "0 libs found in cache"\n' >/usr/local/bin/ldconfig
expect 1 "for one user, ldconfig lists no library" no_terminal "${INSTALL} -s user --dry-run ${NIGHTLY[*]}"
expect 0 "for one user, libraries are found with LD_LIBRARY_PATH" \
  no_terminal "export LD_LIBRARY_PATH=${LIB_DIR}; ${INSTALL} -s user --dry-run ${NIGHTLY[*]}"
cat >/usr/local/bin/ldconfig <<'STUB'
#!/usr/bin/env bash
printf '\tlibX11.so.6 (libc6,x86-64) => /removed/libX11.so.6\n'
PATH=/usr/sbin:/sbin exec ldconfig "$@"
STUB
expect 0 "for one user, ldconfig lists a removed library before the installed one" \
  no_terminal "${INSTALL} -s user --dry-run ${NIGHTLY[*]}"
rm /usr/local/bin/ldconfig
not_installed

expect 0 "menu: 2 selects one user" terminal 'x\n2\n' "${INSTALL} -s -- ${NIGHTLY[*]}"
works /home/tester/.local/bin/openroad
[[ ! -e /usr/bin/openroad ]] || fail "the script wrote to /usr"
says "export PATH=\"/home/tester/.local/bin:\$PATH\""
grep -qx 'Exec="/home/tester/.local/bin/openroad" -gui' ~tester/.local/share/applications/openroad.desktop \
  || fail "the desktop entry has a wrong Exec path"
grep -qx 'Icon=/home/tester/.local/share/openroad/gui/icon.png' ~tester/.local/share/applications/openroad.desktop \
  || fail "the desktop entry has a wrong icon path"

# A second install must keep a symbolic link to a directory.
su tester -c 'mv ~/.local/bin ~/programs && ln -s ~/programs ~/.local/bin'
expect 0 "one user without the menu, over an older install" no_terminal "${INSTALL} -s user ${NIGHTLY[*]}"
works /home/tester/.local/bin/openroad
[[ -L ~tester/.local/bin ]] || fail "the script replaced a symbolic link"

mkdir -p /tmp/shadow
printf '#!/usr/bin/env bash\nexit 0\n' >/tmp/shadow/openroad
chmod +x /tmp/shadow/openroad
expect 0 "a downloaded script with --user, with another openroad on PATH" \
  no_terminal "PATH=/tmp/shadow:\$PATH curl -fsSL https://packages.openroad.tools/install.sh -o /tmp/i.sh && PATH=/tmp/shadow:\$PATH bash /tmp/i.sh --user ${NIGHTLY[*]}"
says "note: 'openroad' in PATH resolves to /tmp/shadow/openroad instead of /home/tester/.local/bin/openroad"
! grep -qF -- "export PATH=" "${OUT}" || fail "the script suggested changing PATH when another openroad shadowed it"
rm -rf /tmp/shadow

# Make a small release $2 in $1. Its openroad reports the version $3.
make_synthetic_release() {
  local dir="$1" tag="$2" reported="$3"
  mkdir -p "${dir}/usr/bin" "${dir}/usr/share/applications"
  printf '#!/usr/bin/env bash\necho "%s"\n' "${reported}" >"${dir}/usr/bin/openroad"
  chmod +x "${dir}/usr/bin/openroad"
  printf '[Desktop Entry]\nType=Application\nName=OpenROAD\nExec=openroad -gui\nIcon=/usr/share/openroad/gui/icon.png\n' \
    >"${dir}/usr/share/applications/openroad.desktop"
  tar -czf "${dir}/openroad-${tag}-linux-x86_64.tar.gz" -C "${dir}" usr
  (cd "${dir}" && sha256sum "openroad-${tag}-linux-x86_64.tar.gz" >SHA256SUMS)
}

# The default channel. GitHub can name a latest release that is not quarterly.
command mv /tmp/stable /tmp/stable.saved
make_synthetic_release /tmp/synth-stable 99Q1 99Q1
mkdir /tmp/stable-home
chown tester /tmp/stable-home
echo 99Q1 >/tmp/stable
expect 0 "the default is the stable release" no_terminal "export HOME=/tmp/stable-home; ${INSTALL} -s user"
says "OpenROAD 99Q1 is installed: /tmp/stable-home/.local/bin/openroad"
! grep -q 'api.github.com' "${CURL_LOG}" || fail "the stable release needed the GitHub API"
rm -r /tmp/stable-home/.local
echo v0.9.0-beta >/tmp/stable
expect 0 "the latest release is not quarterly" no_terminal "export HOME=/tmp/stable-home; ${INSTALL} -s user --stable"
says "OpenROAD 99Q1 is installed: /tmp/stable-home/.local/bin/openroad"
grep -q 'api.github.com' "${CURL_LOG}" || fail "the script did not read the release list"
expect 0 "package name of a quarterly release" no_terminal "${INSTALL} -s -- --yes --dry-run"
if command -v apt-get >/dev/null; then
  says "/releases/download/99Q1/openroad_99Q1_amd64.deb"
else
  says "/releases/download/99Q1/openroad-99Q1-1.x86_64.rpm"
fi
rm -r /tmp/synth-stable /tmp/stable-home
command mv /tmp/stable.saved /tmp/stable

make_synthetic_release /tmp/synth-space 99Q1-1-g0000001 99Q1-1-g0000001
mkdir -p "/tmp/tester home" "/tmp/tester=home" "/tmp/tester&home"
chown tester "/tmp/tester home" "/tmp/tester=home" "/tmp/tester&home"
expect 0 "one user install quotes desktop Exec for a home path with spaces" \
  no_terminal "export HOME='/tmp/tester home'; ${INSTALL} -s user --version 99Q1-1-g0000001"
grep -qx 'Exec="/tmp/tester home/.local/bin/openroad" -gui' "/tmp/tester home/.local/share/applications/openroad.desktop" \
  || fail "the desktop entry did not quote an Exec path with spaces"
grep -qx 'Icon=/tmp/tester home/.local/share/openroad/gui/icon.png' "/tmp/tester home/.local/share/applications/openroad.desktop" \
  || fail "the desktop entry has a wrong icon path for a home path with spaces"
for home in "/tmp/tester=home" "/tmp/tester&home"; do
  expect 0 "one user install without a desktop entry in ${home}" \
    no_terminal "export HOME='${home}'; ${INSTALL} -s user --version 99Q1-1-g0000001"
  says "no desktop entry is installed"
  [[ ! -e "${home}/.local/share/applications/openroad.desktop" ]] || fail "the script installed a desktop entry"
  says "OpenROAD 99Q1-1-g0000001 is installed: ${home}/.local/bin/openroad"
done
rm -rf /tmp/synth-space "/tmp/tester home" "/tmp/tester=home" "/tmp/tester&home"

make_synthetic_release /tmp/synth-badver 99Q1-2-g0000002 99Q1-0-g0000000
mkdir -p /tmp/badver-home
chown tester /tmp/badver-home
expect 1 "finish rejects a version mismatch" \
  no_terminal "export HOME=/tmp/badver-home; ${INSTALL} -s user --version 99Q1-2-g0000002"
says "reports version 99Q1-0-g0000000, expected 99Q1-2-g0000002"
rm -rf /tmp/synth-badver /tmp/badver-home

echo "PASS: install_smoke (${VERSION})"
