#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# Smoke test: extract the packaging tarball and verify the installed
# binary can start with cleared runfiles env vars.
set -euo pipefail

# Locate runfiles.bash directly from RUNFILES_DIR or the manifest rather than
# rlocation (bzlmod repo-mapping), so the install.sh test below can seed a fake
# runfiles tree.
RUNFILES_BASH_PATH=bazel_tools/tools/bash/runfiles/runfiles.bash
RUNFILES_BASH_SRC="${RUNFILES_DIR:-/dev/null}/$RUNFILES_BASH_PATH"
if [ ! -f "$RUNFILES_BASH_SRC" ]; then
    RUNFILES_BASH_SRC="$(grep -sm1 "^$RUNFILES_BASH_PATH " \
        "${RUNFILES_MANIFEST_FILE:-/dev/null}" | cut -f2- -d' ')"
fi
if [ ! -f "$RUNFILES_BASH_SRC" ]; then
    echo "FAIL: cannot locate runfiles.bash in test runfiles"
    exit 1
fi

# Resolve before cd'ing into a temp dir.
TARFILE="$(realpath "$1")"
INSTALL_SH="$(realpath "$2")"

DEST_DIR=$(mktemp -d)
WORK_DIR=$(mktemp -d)
trap 'rm -rf "$DEST_DIR" "$WORK_DIR"' EXIT

cp "$TARFILE" "$DEST_DIR"
cd "$DEST_DIR"
tar -xf openroad.tar
rm -f openroad.tar

if [ -e openroad.repo_mapping ]; then
    chmod u+w openroad.repo_mapping
    rm -rf openroad.repo_mapping
fi

echo 'puts "install_test_ok"' > test_script.tcl
if OUTPUT=$(./openroad -no_init -no_splash -exit test_script.tcl 2>&1) && echo "$OUTPUT" | grep -q "install_test_ok"; then
    echo "PASS: installed binary CLI startup works"
else
    echo "FAIL: installed binary CLI startup failed or produced unexpected output"
    echo "Output was: $OUTPUT"
    exit 1
fi

# Test bazel/install.sh artifact install, refresh, and non-GUI cleanup using a
# fake runfiles tree (artifacts under _main/ + _repo_mapping for "openroad").
RF=$(mktemp -d)
WS=$(mktemp -d)
PREFIX=$(mktemp -d)
FAKE_HOME=$(mktemp -d)
trap 'rm -rf "$DEST_DIR" "$WORK_DIR" "$RF" "$WS" "$PREFIX" "$FAKE_HOME"' EXIT

mkdir -p "$RF/bazel_tools/tools/bash/runfiles" \
         "$RF/_main/packaging" "$RF/_main/openroad/gui" \
         "$WS/openroad/gui/resources"
cp "$RUNFILES_BASH_SRC" "$RF/bazel_tools/tools/bash/runfiles/runfiles.bash"
printf ',openroad,_main\n' > "$RF/_repo_mapping"

TAR_SRC=$(mktemp -d)
echo "dummy" > "$TAR_SRC/openroad"
tar -cf "$RF/_main/packaging/openroad.tar" -C "$TAR_SRC" .
rm -rf "$TAR_SRC"

echo "icon-v1" > "$WS/openroad/gui/resources/icon.png"
cat > "$RF/_main/openroad/gui/openroad.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=OpenROAD
Exec=openroad -gui
Icon=@OPENROAD_PREFIX@/share/openroad/gui/icon.png
Categories=Development;Electronics
EOF

# Unset RUNFILES_MANIFEST_FILE so runfiles.bash resolves from RUNFILES_DIR.
run_install() {
    env -u RUNFILES_MANIFEST_FILE \
        HOME="$FAKE_HOME" \
        BUILD_WORKSPACE_DIRECTORY="$WS" \
        OPENROAD_INSTALL_GUI="$1" \
        RUNFILES_DIR="$RF" \
        bash "$INSTALL_SH" "$PREFIX" > /dev/null
}

APPS_DIR="$FAKE_HOME/.local/share/applications"
INSTALLED_DESKTOP="$APPS_DIR/openroad.desktop"
INSTALLED_ICON="$PREFIX/share/openroad/gui/icon.png"

run_install 1
if [ ! -f "$INSTALLED_DESKTOP" ] || [ ! -f "$INSTALLED_ICON" ]; then
    echo "FAIL: GUI install did not create desktop entry and/or icon"
    exit 1
fi
ABS_PREFIX="$(realpath "$PREFIX")"
if grep -q "@OPENROAD_PREFIX@" "$INSTALLED_DESKTOP"; then
    echo "FAIL: @OPENROAD_PREFIX@ placeholder not substituted in desktop entry"
    exit 1
fi
if ! grep -q "^Exec=$ABS_PREFIX/bin/openroad " "$INSTALLED_DESKTOP"; then
    echo "FAIL: Exec line not rewritten to absolute installed binary path"
    exit 1
fi
echo "PASS: GUI install created launcher + icon with substituted paths"

mkdir -p "$PREFIX/bin/openroad.runfiles/stale"
touch "$PREFIX/bin/openroad.runfiles/stale/old_file"
run_install 1
if [ -e "$PREFIX/bin/openroad.runfiles/stale/old_file" ]; then
    echo "FAIL: stale binary runfiles not removed on re-install"
    exit 1
fi
echo "PASS: re-install removes stale binary runfiles"

echo "icon-v2" > "$WS/openroad/gui/resources/icon.png"
run_install 1
if ! grep -q "icon-v2" "$INSTALLED_ICON"; then
    echo "FAIL: GUI re-install did not update the installed icon"
    exit 1
fi
echo "PASS: GUI re-install updates previously installed artifacts"

run_install 0
if [ -f "$INSTALLED_DESKTOP" ]; then
    echo "FAIL: stale desktop entry not removed on non-GUI re-install"
    exit 1
fi
if [ -f "$INSTALLED_ICON" ]; then
    echo "FAIL: stale icon not removed on non-GUI re-install"
    exit 1
fi
echo "PASS: non-GUI re-install removes stale GUI artifacts"
