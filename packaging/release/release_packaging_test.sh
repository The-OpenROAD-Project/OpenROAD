#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

RUNFILES_ROOT="${PWD}"
WORKDIR="$(mktemp -d "${TEST_TMPDIR:-/tmp}/release-pkg-test.XXXXXX")"
trap 'chmod -R u+w "${WORKDIR}" 2>/dev/null || true; rm -rf "${WORKDIR}"' EXIT

# shellcheck source=packaging/release/common.sh
. "${RUNFILES_ROOT}/packaging/release/common.sh"

# Create a self-contained mini repo layout so stage-payload.sh and the package
# scripts run hermetically without touching the source workspace.
REPO="${WORKDIR}/repo"
mkdir -p \
  "${REPO}/packaging/release" \
  "${REPO}/openroad/gui/resources/google_icons" \
  "${REPO}/openroad/odb/src/def" \
  "${REPO}/openroad/ppl/src/munkres" \
  "${REPO}/openroad/sta" \
  "${REPO}/openroad/web/fonts" \
  "${REPO}/third-party/gif-h" \
  "${REPO}/third-party/linenoise" \
  "${REPO}/stub/man/cat/cat1" \
  "${REPO}/stub/man/html"

for f in \
  LICENSE.ABC \
  LICENSE.Apache-2.0 \
  LICENSE.CUDD \
  LICENSE.HarfBuzz \
  LICENSE.MIT \
  LICENSE.MPL-2.0 \
  LICENSE.PCRE2 \
  LICENSE.Tcl \
  LICENSE.Unicode-3.0 \
  LICENSE.bzip2 \
  LICENSE.png \
  LICENSE.webp \
  LICENSE.yosys-slang \
  common.sh \
  copyright.template \
  deb-control.template \
  install.sh \
  package-deb.sh \
  package-rpm.sh \
  package-tarball.sh \
  rpm-spec.template \
  smoke.sh \
  stage-payload.sh \
  third-party-notices.template; do
  command cp "${RUNFILES_ROOT}/packaging/release/${f}" "${REPO}/packaging/release/${f}"
done
chmod +x \
  "${REPO}/packaging/release/package-deb.sh" \
  "${REPO}/packaging/release/package-rpm.sh" \
  "${REPO}/packaging/release/package-tarball.sh" \
  "${REPO}/packaging/release/stage-payload.sh"

command cp "${RUNFILES_ROOT}/LICENSE" "${REPO}/LICENSE"
printf 'GNU GENERAL PUBLIC LICENSE Version 3\n' > "${REPO}/openroad/sta/LICENSE"
printf 'PNG-STUB\n' > "${REPO}/openroad/gui/resources/icon.png"
printf 'Bitstream Vera Fonts License\n' > "${REPO}/openroad/web/fonts/LICENSE"
printf 'Copyright Cadence Design Systems\n' > "${REPO}/openroad/odb/src/def/LICENSE.TXT"
printf 'Copyright Markus Buehren\n' > "${REPO}/openroad/ppl/src/munkres/LICENSE"
printf 'The Unlicense\n' > "${REPO}/third-party/gif-h/LICENSE"
printf 'Copyright Salvatore Sanfilippo\n' > "${REPO}/third-party/linenoise/LICENSE"
printf 'Copyright Google Inc.\n' > "${REPO}/openroad/gui/resources/google_icons/LICENSE"

cat > "${REPO}/stub/openroad" <<'EOF'
#!/usr/bin/env bash
if [[ "${1:-}" == "-version" ]]; then
  printf '26Q4-42-gabcdef0 \n'
  exit 0
fi
exit 1
EOF
chmod +x "${REPO}/stub/openroad"

cat > "${REPO}/stub/openroad.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=OpenROAD
Exec=openroad -gui
Icon=@OPENROAD_PREFIX@/share/openroad/gui/icon.png
Categories=Development;Electronics
EOF

printf 'openroad manual page\n' > "${REPO}/stub/man/cat/cat1/openroad.1"
printf '<html>openroad</html>\n' > "${REPO}/stub/man/html/openroad.html"
printf 'Web third-party licenses\n' > "${REPO}/stub/THIRD_PARTY_LICENSES.txt"

# 1. Helper unit checks (version normalization/validation, quarterly tag, RPM split).
[[ "$(normalize_release_version "v26Q4-42-gabcdef0")" == "26Q4-42-gabcdef0" ]]
validate_release_version "26Q4"
validate_release_version "26Q4-42-gabcdef0"
if validate_release_version "not-a-version" || validate_release_version ""; then
  echo "FAIL: validate_release_version accepted invalid input" >&2
  exit 1
fi

for good_q in 26Q1 26Q2 26Q3 26Q4; do
  validate_quarterly_tag "${good_q}"
done
for bad_q in "" 26Q0 26Q5 v26Q4 26Q4-1-gabcdef 2026Q4; do
  if validate_quarterly_tag "${bad_q}"; then
    echo "FAIL: validate_quarterly_tag accepted invalid tag '${bad_q}'" >&2
    exit 1
  fi
done

for tc in "26Q4:26Q4:1" "26Q4-1234-gabcdef0:26Q4:1234.gabcdef0"; do
  IFS=':' read -r full want_v want_r <<< "${tc}"
  read -r got_v got_r < <(split_rpm_version "${full}")
  if [[ "${got_v}" != "${want_v}" || "${got_r}" != "${want_r}" ]]; then
    echo "FAIL: split_rpm_version '${full}' -> '${got_v}' '${got_r}', expected '${want_v}' '${want_r}'" >&2
    exit 1
  fi
done

# 2. Invalid version and binary version mismatch must fail stage-payload.sh.
if RELEASE_VERSION="not-a-version" \
  OPENROAD_BIN="${REPO}/stub/openroad" \
  DESKTOP_SRC="${REPO}/stub/openroad.desktop" \
  MAN_CAT_SRC="${REPO}/stub/man/cat" \
  MAN_HTML_SRC="${REPO}/stub/man/html" \
  WEB_LICENSES_SRC="${REPO}/stub/THIRD_PARTY_LICENSES.txt" \
  bash "${REPO}/packaging/release/stage-payload.sh" 2>/dev/null; then
  echo "FAIL: expected invalid RELEASE_VERSION to fail" >&2
  exit 1
fi

if RELEASE_VERSION="26Q4-99-g1234567" \
  OPENROAD_BIN="${REPO}/stub/openroad" \
  DESKTOP_SRC="${REPO}/stub/openroad.desktop" \
  MAN_CAT_SRC="${REPO}/stub/man/cat" \
  MAN_HTML_SRC="${REPO}/stub/man/html" \
  WEB_LICENSES_SRC="${REPO}/stub/THIRD_PARTY_LICENSES.txt" \
  bash "${REPO}/packaging/release/stage-payload.sh" 2>/dev/null; then
  echo "FAIL: expected binary version mismatch to fail" >&2
  exit 1
fi

# 3. Valid version with leading 'v' must stage shared payload and render templates.
RELEASE_VERSION="v26Q4-42-gabcdef0" \
  OPENROAD_BIN="${REPO}/stub/openroad" \
  DESKTOP_SRC="${REPO}/stub/openroad.desktop" \
  MAN_CAT_SRC="${REPO}/stub/man/cat" \
  MAN_HTML_SRC="${REPO}/stub/man/html" \
  WEB_LICENSES_SRC="${REPO}/stub/THIRD_PARTY_LICENSES.txt" \
  bash "${REPO}/packaging/release/stage-payload.sh"

[[ "$(read_dist_version "${REPO}/dist")" == "26Q4-42-gabcdef0" ]]
grep -q '^Icon=/usr/share/openroad/gui/icon.png$' "${REPO}/pkg/payload/usr/share/applications/openroad.desktop"

for expected in \
  usr/bin/openroad \
  usr/share/openroad/gui/icon.png \
  usr/share/applications/openroad.desktop \
  usr/share/openroad/man/cat/cat1/openroad.1 \
  usr/share/openroad/man/html/openroad.html \
  usr/share/doc/openroad/copyright \
  usr/share/licenses/openroad/copyright \
  usr/share/licenses/openroad/LICENSE.GPL-3.0 \
  usr/share/licenses/openroad/LICENSE.BSD-3-Clause \
  usr/share/licenses/openroad/LICENSE.Apache-2.0 \
  usr/share/licenses/openroad/LICENSE.MIT \
  usr/share/licenses/openroad/LICENSE.MPL-2.0 \
  usr/share/licenses/openroad/LICENSE.Unicode-3.0 \
  usr/share/licenses/openroad/LICENSE.Tcl \
  usr/share/licenses/openroad/LICENSE.ABC \
  usr/share/licenses/openroad/LICENSE.HarfBuzz \
  usr/share/licenses/openroad/LICENSE.webp \
  usr/share/licenses/openroad/LICENSE.CUDD \
  usr/share/licenses/openroad/LICENSE.yosys-slang \
  usr/share/licenses/openroad/LICENSE.png \
  usr/share/licenses/openroad/LICENSE.bzip2 \
  usr/share/licenses/openroad/LICENSE.PCRE2 \
  usr/share/licenses/openroad/LICENSE.DejaVu-Bitstream-Vera \
  usr/share/licenses/openroad/LICENSE.linenoise \
  usr/share/licenses/openroad/LICENSE.munkres \
  usr/share/licenses/openroad/LICENSE.gif-h \
  usr/share/licenses/openroad/LICENSE.google-icons \
  usr/share/licenses/openroad/LICENSE.def-lef \
  usr/share/licenses/openroad/THIRD-PARTY-NOTICES \
  usr/share/licenses/openroad/THIRD-PARTY-LICENSES-WEB.txt; do
  if [[ ! -f "${REPO}/pkg/payload/${expected}" ]]; then
    echo "FAIL: missing staged file ${expected}" >&2
    exit 1
  fi
done

for rendered in \
  "${REPO}/pkg/payload/usr/share/licenses/openroad/copyright" \
  "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"; do
  if grep -qE '@(VERSION|SOURCE_URL)@' "${rendered}"; then
    echo "FAIL: unexpanded placeholder in ${rendered}" >&2
    exit 1
  fi
  grep -q 'https://github.com/The-OpenROAD-Project/OpenROAD/tree/abcdef0' "${rendered}"
done
grep -q 'Alexei Sibidanov' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'Google LLC' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'Users are entirely responsible, to the exclusion of the author' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'GLPK' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'HiGHS' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'Julian R Seward' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'Michael Popoloski' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'Philip Hazel' "${REPO}/pkg/payload/usr/share/licenses/openroad/THIRD-PARTY-NOTICES"
grep -q 'GLPK' "${REPO}/pkg/payload/usr/share/licenses/openroad/copyright"

# 4. Tarball packaging produces expected archive containing shared payload.
bash "${REPO}/packaging/release/package-tarball.sh"
TAR_FILE="${REPO}/dist/openroad-26Q4-42-gabcdef0-linux-x86_64.tar.gz"
[[ -f "${TAR_FILE}" ]]
TAR_LISTING="$(tar -tzf "${TAR_FILE}")"
grep -q 'usr/bin/openroad' <<< "${TAR_LISTING}"
grep -q 'usr/share/licenses/openroad/LICENSE.GPL-3.0' <<< "${TAR_LISTING}"
grep -q 'usr/share/licenses/openroad/LICENSE.Unicode-3.0' <<< "${TAR_LISTING}"
grep -q 'usr/share/licenses/openroad/LICENSE.HarfBuzz' <<< "${TAR_LISTING}"

# 5. Direct parse_xcb_runtime_deps check against deb-control.template.
grep -q 'libc6 (>= 2.28)' "${REPO}/packaging/release/deb-control.template"
XCB_PKGS="$(parse_xcb_runtime_deps "${REPO}/packaging/release/deb-control.template")"
grep -qx 'libxcb-cursor0' <<< "${XCB_PKGS}"
if grep -qx 'libc6' <<< "${XCB_PKGS}"; then
  echo "FAIL: libc6 should be filtered out of XCB runtime package list" >&2
  exit 1
fi

# 6. Relative STAGE_ROOT canonicalization and sed metacharacter escaping in render_rpm_spec.
REL_PAYLOAD="$(cd "${REPO}" && resolve_rpm_payload_dir "pkg")"
[[ "${REL_PAYLOAD}" == /* ]]
[[ "${REL_PAYLOAD}" == "${REPO}/pkg/payload" ]]

SPEC_OUT="${WORKDIR}/openroad.spec"
render_rpm_spec \
  "${REPO}/packaging/release/rpm-spec.template" \
  "${SPEC_OUT}" \
  "26Q4" \
  "42.gabcdef0" \
  "26Q4-42-gabcdef0" \
  "${REL_PAYLOAD}" \
  "Sun Dec 20 2026"
if grep -qE '@(VERSION|RELEASE|FULL_VERSION|PAYLOAD_DIR|CHANGELOG_DATE)@' "${SPEC_OUT}"; then
  echo "FAIL: unexpanded placeholder in rendered RPM spec" >&2
  exit 1
fi
grep -qF "cp -a \"${REL_PAYLOAD}\"/usr %{buildroot}/usr" "${SPEC_OUT}"
grep -q '^%license /usr/share/licenses/openroad/\*$' "${SPEC_OUT}"

SPEC_AMP="${WORKDIR}/openroad-amp.spec"
AMP_PAYLOAD="/tmp/a&b|c/payload"
render_rpm_spec \
  "${REPO}/packaging/release/rpm-spec.template" \
  "${SPEC_AMP}" \
  "26Q4" \
  "42.gabcdef0" \
  "26Q4-42-gabcdef0" \
  "${AMP_PAYLOAD}" \
  "Sun Dec 20 2026"
grep -qF "cp -a \"${AMP_PAYLOAD}\"/usr %{buildroot}/usr" "${SPEC_AMP}"

# 7. Exercise package-deb.sh with stub dpkg-deb (and portable md5sum fallback on macOS).
STUB_BIN="${WORKDIR}/stub-bin"
mkdir -p "${STUB_BIN}"
if ! command -v md5sum >/dev/null 2>&1; then
  cat > "${STUB_BIN}/md5sum" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
for f in "$@"; do
  printf '%s  %s\n' "$(md5 -q "$f")" "$f"
done
EOF
  chmod +x "${STUB_BIN}/md5sum"
fi

cat > "${STUB_BIN}/dpkg-deb" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
case "${1:-}" in
  --build)
    stage_dir="${4}"
    out_deb="${5}"
    grep -q '^Version: 26Q4-42-gabcdef0$' "${stage_dir}/DEBIAN/control"
    grep -q '^Installed-Size: [0-9]\+$' "${stage_dir}/DEBIAN/control"
    grep -q 'libc6 (>= 2.28)' "${stage_dir}/DEBIAN/control"
    if grep -qE '@(VERSION|INSTALLED_SIZE)@' "${stage_dir}/DEBIAN/control"; then
      echo "FAIL: unexpanded placeholder in DEBIAN/control" >&2
      exit 1
    fi
    grep -q '  usr/bin/openroad$' "${stage_dir}/DEBIAN/md5sums"
    grep -q '  usr/share/licenses/openroad/LICENSE.GPL-3.0$' "${stage_dir}/DEBIAN/md5sums"
    gzip -dc "${stage_dir}/usr/share/doc/openroad/changelog.Debian.gz" \
      | grep -q '^openroad (26Q4-42-gabcdef0) '
    printf 'stub-deb\n' > "${out_deb}"
    ;;
  --info|--contents)
    echo "openroad-deb-stub"
    ;;
  *)
    echo "Unexpected dpkg-deb invocation: $*" >&2
    exit 1
    ;;
esac
EOF
chmod +x "${STUB_BIN}/dpkg-deb"

(
  cd "${REPO}"
  PATH="${STUB_BIN}:${PATH}" STAGE_ROOT="pkg" DIST_DIR="dist" \
    bash "${REPO}/packaging/release/package-deb.sh"
)
[[ -f "${REPO}/dist/openroad_26Q4-42-gabcdef0_amd64.deb" ]]

# 8. Exercise package-rpm.sh with a relative STAGE_ROOT and stub rpmbuild/rpm/chown.
cat > "${STUB_BIN}/rpmbuild" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
topdir=""
spec=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --define)
      topdir="${2#_topdir }"
      shift 2
      ;;
    -bb)
      spec="$2"
      shift 2
      ;;
    *)
      shift
      ;;
  esac
done
grep -q '^cp -a "/.*/pkg/payload"/usr %{buildroot}/usr$' "${spec}"
mkdir -p "${topdir}/RPMS/x86_64"
printf 'stub-rpm\n' > "${topdir}/RPMS/x86_64/openroad-26Q4-42.gabcdef0.x86_64.rpm"
EOF
cat > "${STUB_BIN}/rpm" <<'EOF'
#!/usr/bin/env bash
echo "openroad-stub"
EOF
cat > "${STUB_BIN}/chown" <<'EOF'
#!/usr/bin/env bash
exit 0
EOF
chmod +x "${STUB_BIN}/rpmbuild" "${STUB_BIN}/rpm" "${STUB_BIN}/chown"

(
  cd "${REPO}"
  PATH="${STUB_BIN}:${PATH}" STAGE_ROOT="pkg" DIST_DIR="dist" \
    bash "${REPO}/packaging/release/package-rpm.sh"
)
[[ -f "${REPO}/dist/openroad-26Q4-42.gabcdef0.x86_64.rpm" ]]

# 9. Exercise smoke.sh argument and mode validation.
SMOKE_SH="${REPO}/packaging/release/smoke.sh"
check_smoke_exit() {
  local want="$1"
  shift
  local rc=0
  sh "${SMOKE_SH}" "$@" >/dev/null 2>&1 || rc=$?
  if [[ "${rc}" -ne "${want}" ]]; then
    echo "FAIL: smoke.sh '$*' exited ${rc}, expected ${want}" >&2
    exit 1
  fi
}

check_smoke_exit 2
check_smoke_exit 2 deb cli extra
check_smoke_exit 2 apk cli
check_smoke_exit 2 deb invalid

for mode in cli gui both; do
  # Valid package type and mode pass argument validation (exit 1 on missing /dist/VERSION,
  # never exit 2 for usage/mode error).
  rc=0
  sh "${SMOKE_SH}" deb "${mode}" >/dev/null 2>&1 || rc=$?
  if [[ "${rc}" -eq 2 ]]; then
    echo "FAIL: smoke.sh deb '${mode}' rejected valid mode with exit 2" >&2
    exit 1
  fi
done

# 10. install.sh lists the same runtime packages as the package templates.
# install_smoke.sh tests its behavior in a container of each supported system.
INSTALL_SH="${REPO}/packaging/release/install.sh"
sorted_words() { tr -s ' ' '\n' | sed '/^$/d' | LC_ALL=C sort; }
list_in_installer() {
  sed -n "/^readonly $1=\"/,/\"\$/p" "${INSTALL_SH}" | sed -e "s/^readonly $1=//" -e 's/"//g' | sorted_words
}
diff <(list_in_installer DEB_LIBS) <(sorted_words <<< "${XCB_PKGS}")
diff <(list_in_installer RPM_LIBS) \
  <(sed -n 's/^Requires: *//p' "${REPO}/packaging/release/rpm-spec.template" | sed '/^glibc /d' | sorted_words)

# 11. A partial download of install.sh runs nothing, and CLI flags match HEAD-default model.
HELP_OUT="$(bash "${INSTALL_SH}" --help)"
grep -q 'bash -s user' <<< "${HELP_OUT}"
grep -q 'check prerequisites, print the commands, and install nothing' <<< "${HELP_OUT}"
if grep -qE -- '--(stable|nightly|quarterly)' <<< "${HELP_OUT}"; then
  echo "FAIL: install.sh --help still lists removed channel flags" >&2
  exit 1
fi
for removed_flag in --stable --nightly; do
  if bash "${INSTALL_SH}" "${removed_flag}" >/dev/null 2>&1; then
    echo "FAIL: install.sh accepted removed flag ${removed_flag}" >&2
    exit 1
  fi
done
INSTALL_SIZE="$(wc -c < "${INSTALL_SH}")"
for cut in 2 8 100 5000; do
  if CUT_OUT="$(head -c "$((INSTALL_SIZE - cut))" "${INSTALL_SH}" | bash -s -- --help 2>/dev/null)" \
    || [[ -n "${CUT_OUT}" ]]; then
    echo "FAIL: install.sh without its last ${cut} bytes ran" >&2
    exit 1
  fi
done

echo "PASS: release_packaging_test"
