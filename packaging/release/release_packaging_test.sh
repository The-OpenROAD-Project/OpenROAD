#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

set -euo pipefail

RUNFILES_ROOT="${PWD}"
WORKDIR="$(mktemp -d "${TEST_TMPDIR:-/tmp}/release-pkg-test.XXXXXX")"
trap 'chmod -R u+w "${WORKDIR}" 2>/dev/null || true; rm -rf "${WORKDIR}"' EXIT

# Create a self-contained mini repo layout so stage-payload.sh and
# package-tarball.sh run hermetically without touching the source workspace.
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
  LICENSE.Apache-2.0 \
  LICENSE.MIT \
  copyright.template \
  deb-control.template \
  package-tarball.sh \
  rpm-spec.template \
  stage-payload.sh \
  third-party-notices.template; do
  command cp "${RUNFILES_ROOT}/packaging/release/${f}" "${REPO}/packaging/release/${f}"
done
chmod +x "${REPO}/packaging/release/stage-payload.sh" "${REPO}/packaging/release/package-tarball.sh"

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

# 1. Invalid version must fail.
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

# 2. Version mismatch against binary must fail.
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

# 3. Valid version with leading 'v' must strip 'v', stage payload, and render templates.
RELEASE_VERSION="v26Q4-42-gabcdef0" \
  OPENROAD_BIN="${REPO}/stub/openroad" \
  DESKTOP_SRC="${REPO}/stub/openroad.desktop" \
  MAN_CAT_SRC="${REPO}/stub/man/cat" \
  MAN_HTML_SRC="${REPO}/stub/man/html" \
  WEB_LICENSES_SRC="${REPO}/stub/THIRD_PARTY_LICENSES.txt" \
  bash "${REPO}/packaging/release/stage-payload.sh"

[[ "$(cat "${REPO}/dist/VERSION")" == "26Q4-42-gabcdef0" ]]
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

# 4. Tarball packaging produces expected archive containing shared payload.
bash "${REPO}/packaging/release/package-tarball.sh"
TAR_FILE="${REPO}/dist/openroad-26Q4-42-gabcdef0-linux-x86_64.tar.gz"
[[ -f "${TAR_FILE}" ]]
TAR_LISTING="$(tar -tzf "${TAR_FILE}")"
grep -q 'usr/bin/openroad' <<< "${TAR_LISTING}"
grep -q 'usr/share/licenses/openroad/LICENSE.GPL-3.0' <<< "${TAR_LISTING}"

# 5. deb-control.template includes libc6 (>= 2.28) and parses cleanly for XCB deps.
grep -q 'libc6 (>= 2.28)' "${REPO}/packaging/release/deb-control.template"
XCB_PKGS="$(awk -F': ' '/^Depends:/ {
  n = split($2, pkgs, /,[[:space:]]*/)
  for (i = 1; i <= n; i++) {
    gsub(/[[:space:]]*\([^)]*\)/, "", pkgs[i])
    gsub(/^[[:space:]]+|[[:space:]]+$/, "", pkgs[i])
    if (pkgs[i] != "" && pkgs[i] != "libc6") print pkgs[i]
  }
}' "${REPO}/packaging/release/deb-control.template")"
grep -qx 'libxcb-cursor0' <<< "${XCB_PKGS}"
if grep -qx 'libc6' <<< "${XCB_PKGS}"; then
  echo "FAIL: libc6 should be filtered out of XCB runtime package list" >&2
  exit 1
fi

# 6. RPM version/release split and spec template rendering.
for tc in "26Q4:26Q4:1" "26Q4-1234-gabcdef0:26Q4:1234.gabcdef0"; do
  IFS=':' read -r full want_v want_r <<< "${tc}"
  if [[ "${full}" == *-* ]]; then
    got_v="${full%%-*}"
    got_r="${full#*-}"
    got_r="${got_r//-/.}"
  else
    got_v="${full}"
    got_r="1"
  fi
  [[ "${got_v}" == "${want_v}" && "${got_r}" == "${want_r}" ]]
done

SPEC_OUT="${WORKDIR}/openroad.spec"
sed \
  -e "s|@VERSION@|26Q4|g" \
  -e "s|@RELEASE@|42.gabcdef0|g" \
  -e "s|@FULL_VERSION@|26Q4-42-gabcdef0|g" \
  -e "s|@PAYLOAD_DIR@|${REPO}/pkg/payload|g" \
  -e "s|@CHANGELOG_DATE@|Sun Dec 20 2026|g" \
  "${REPO}/packaging/release/rpm-spec.template" > "${SPEC_OUT}"
if grep -qE '@(VERSION|RELEASE|FULL_VERSION|PAYLOAD_DIR|CHANGELOG_DATE)@' "${SPEC_OUT}"; then
  echo "FAIL: unexpanded placeholder in rendered RPM spec" >&2
  exit 1
fi
grep -q '^%license /usr/share/licenses/openroad/\*$' "${SPEC_OUT}"

echo "PASS: release_packaging_test"
