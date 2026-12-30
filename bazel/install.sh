#!/usr/bin/env bash

set -eu

# --- begin runfiles.bash initialization v3 ---
set -uo pipefail
set +e
f=bazel_tools/tools/bash/runfiles/runfiles.bash
# shellcheck disable=SC1090
source "${RUNFILES_DIR:-/dev/null}/$f" 2>/dev/null || \
  source "$(grep -sm1 "^$f " "${RUNFILES_MANIFEST_FILE:-/dev/null}" | cut -f2- -d' ')" 2>/dev/null || \
  source "$0.runfiles/$f" 2>/dev/null || \
  source "$(grep -sm1 "^$f " "$0.runfiles_manifest" | cut -f2- -d' ')" 2>/dev/null || \
  source "$(grep -sm1 "^$f " "$0.exe.runfiles_manifest" | cut -f2- -d' ')" 2>/dev/null || \
  { echo>&2 "ERROR: cannot find $f"; exit 1; }; f=; set -e
# --- end runfiles.bash initialization v3 ---

# Resolve tarball from runfiles so it matches the build config (e.g., -c dbg).
TARFILE="$(rlocation openroad/packaging/openroad.tar)"

ICON_SRC="$BUILD_WORKSPACE_DIRECTORY/openroad/gui/resources/icon.png"

INSTALL_DESKTOP=0
if [ "${OPENROAD_INSTALL_GUI:-0}" = "1" ]; then
    INSTALL_DESKTOP=1
fi

DEST_DIR=${1:-${BUILD_WORKSPACE_DIRECTORY}/../install/OpenROAD}

mkdir -p "$DEST_DIR/bin"

rm -f "$DEST_DIR/bin/openroad"
rm -f "$DEST_DIR/bin/openroad.repo_mapping"
rm -f "$DEST_DIR/bin/openroad.runfiles_manifest"
rm -rf "$DEST_DIR/bin/openroad.runfiles"

tar -xf "$TARFILE" -C "$DEST_DIR/bin"

if [ -e "$DEST_DIR/bin/openroad.repo_mapping" ]; then
    chmod u+w "$DEST_DIR/bin/openroad.repo_mapping"
    rm -rf "$DEST_DIR/bin/openroad.repo_mapping"
    chmod u+w "$DEST_DIR/bin/openroad.runfiles"
    rm -rf "$DEST_DIR/bin/openroad.runfiles"
fi

ABS_DEST="$(realpath "$DEST_DIR")"
echo "OpenROAD binary installed to $ABS_DEST"

MAN_CAT_SRC="$(rlocation openroad/docs/cat 2>/dev/null || true)"
if [ -n "$MAN_CAT_SRC" ] && [ -d "$MAN_CAT_SRC" ]; then
    MAN_DIR="$ABS_DEST/share/openroad/man"
    mkdir -p "$MAN_DIR"
    # Bazel tree artifacts are read-only; make writable before rm and for future reinstalls.
    chmod -R u+w "$MAN_DIR"
    rm -rf "$MAN_DIR/cat"
    cp -rf "$MAN_CAT_SRC" "$MAN_DIR/"
    MAN_HTML_SRC="$(rlocation openroad/docs/html 2>/dev/null || true)"
    if [ -n "$MAN_HTML_SRC" ] && [ -d "$MAN_HTML_SRC" ]; then
        rm -rf "$MAN_DIR/html"
        cp -rf "$MAN_HTML_SRC" "$MAN_DIR/"
    fi
    chmod -R u+w "$MAN_DIR"
    echo "OpenROAD man pages installed to $MAN_DIR"
fi

# Always clean prior desktop files so non-GUI installs do not leave stale launchers.
APPS_DIR="${HOME}/.local/share/applications"
rm -f "$ABS_DEST/share/openroad/gui/icon.png"
rm -f "$APPS_DIR/openroad.desktop"

DESKTOP_SRC="$(rlocation openroad/openroad/gui/openroad.desktop 2>/dev/null || true)"
if [ "$INSTALL_DESKTOP" = "1" ] && [ -n "$DESKTOP_SRC" ] && [ -f "$DESKTOP_SRC" ]; then
    GUI_SHARE="$ABS_DEST/share/openroad/gui"
    mkdir -p "$GUI_SHARE"
    cp -f "$ICON_SRC" "$GUI_SHARE/icon.png"

    mkdir -p "$APPS_DIR"
    # Redirect instead of sed -i for BSD sed compatibility on macOS.
    sed -e "s|@OPENROAD_PREFIX@|$ABS_DEST|g" \
        -e "s|^Exec=openroad |Exec=$ABS_DEST/bin/openroad |" \
        "$DESKTOP_SRC" > "$APPS_DIR/openroad.desktop"
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database "$APPS_DIR" >/dev/null 2>&1 || true
    fi
    echo "OpenROAD desktop entry installed to $APPS_DIR/openroad.desktop"
fi
