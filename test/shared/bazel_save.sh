#!/usr/bin/env bash

## SPDX-License-Identifier: BSD-3-Clause
## Copyright (c) 2024-2026, The OpenROAD Authors

# Helper used by save_ok / save_defok / save_guideok.
# Each test's artifact lives under bazel-testlogs/<package>/<name>-<lang>_test/
# either as test.outputs/results/<name>-<lang>.<ext> (unzipped, current
# bazel default) or test.outputs/outputs.zip (zipped, older bazel).
#
# Must be run from the test source directory; the enclosing bazel package is
# derived from $PWD.
#
# Usage: bazel_save.sh [--no-run] <dest_ext> <src_ext> <test_name>...
#        bazel_save.sh [--no-run] <dest_ext>:<src_ext>... <test_name>...
# When saving both ok:log and defok:def after a DEF change, run twice so the
# re-run .ok log records a clean compare against the updated .defok.

set -e

run_tests=1
if [ "${1:-}" = "--no-run" ]; then
    run_tests=0
    shift
fi

usage() {
    echo "usage: $0 [--no-run] <dest_ext> <src_ext> <test_name>..." >&2
    echo "       $0 [--no-run] <dest_ext>:<src_ext>... <test_name>..." >&2
    exit 2
}

# Accept leading dest:src pairs or the two-positional dest src form.
pairs=()
case "${1:-}" in
    *:*)
        while [ $# -gt 0 ]; do
            case "$1" in
                *:*) pairs+=("$1"); shift ;;
                *) break ;;
            esac
        done
        ;;
    *)
        [ $# -ge 3 ] || usage
        pairs=("$1:$2")
        shift 2
        ;;
esac

[ ${#pairs[@]} -gt 0 ] && [ $# -ge 1 ] || usage

if ! command -v bazel >/dev/null 2>&1; then
    echo "bazel not on PATH; cannot extract goldens from bazel-testlogs" >&2
    exit 1
fi

testlogs=$(bazel info bazel-testlogs 2>/dev/null || true)
if [ -z "$testlogs" ]; then
    echo "not inside a bazel workspace" >&2
    exit 1
fi

pkg=$(bazel query --output=package ':all' 2>/dev/null | head -1)
if [ -z "$pkg" ]; then
    echo "no bazel package found at $PWD" >&2
    exit 1
fi

# Query once so all targets run in one parallel `bazel test` call.
# --no-run keeps both tcl and py variants because either may hold outputs.
existing=$(bazel query "kind('.*_test', //${pkg}:all)" 2>/dev/null || true)

missing=0
targets=()
for test_name in "$@"; do
    found=0
    for lang_ext in tcl py; do
        target="//${pkg}:${test_name}-${lang_ext}_test"
        if printf '%s\n' "$existing" | grep -qxF "$target"; then
            targets+=("$target")
            found=1
            [ "$run_tests" -eq 0 ] || break
        fi
    done
    if [ "$found" -eq 0 ]; then
        echo "\"${test_name}\" has no -tcl_test or -py_test target in //${pkg}" >&2
        missing=1
    fi
done

if [ ${#targets[@]} -eq 0 ]; then
    echo "no matching test targets in //${pkg}" >&2
    exit 1
fi

if [ "$run_tests" -eq 1 ]; then
    # Exit 3 (build ok, test failed) is expected for stale goldens;
    # cache_test_results=yes avoids re-running already-failed targets.
    rc=0
    bazel test "${targets[@]}" \
        --cache_test_results=yes \
        --test_summary=terse >/dev/null || rc=$?
    if [ "$rc" -ne 0 ] && [ "$rc" -ne 3 ]; then
        echo "bazel test failed (exit ${rc}); no goldens saved" >&2
        exit "$rc"
    fi
fi

for test_name in "$@"; do
    for pair in "${pairs[@]}"; do
        dest_ext=${pair%%:*}
        src_ext=${pair##*:}
        dst="${test_name}.${dest_ext}"

        # Write through symlinked goldens (`cat >`, not `cp`) and save as 644
        # instead of bazel-testlogs's read-only executable mode.

        saved=0
        for lang_ext in tcl py; do
            target="//${pkg}:${test_name}-${lang_ext}_test"
            printf '%s\n' "${targets[@]}" | grep -qxF "$target" || continue
            out_dir="${testlogs}/${pkg}/${test_name}-${lang_ext}_test/test.outputs"
            artifact="results/${test_name}-${lang_ext}.${src_ext}"

            if [ -f "${out_dir}/${artifact}" ]; then
                [ -L "$dst" ] || rm -f "$dst"
                cat "${out_dir}/${artifact}" > "$dst"
                chmod 644 "$dst"
                saved=1
                break
            fi

            zip="${out_dir}/outputs.zip"
            if [ -f "$zip" ]; then
                tmp="${dst}.tmp"
                if unzip -p "$zip" "$artifact" > "$tmp" 2>/dev/null \
                        && [ -s "$tmp" ]; then
                    [ -L "$dst" ] || rm -f "$dst"
                    cat "$tmp" > "$dst"
                    rm -f "$tmp"
                    chmod 644 "$dst"
                    saved=1
                    break
                fi
                rm -f "$tmp"
            fi
        done

        if [ "$saved" -eq 1 ]; then
            echo "$dst"
        else
            echo "\"${test_name}\" ${src_ext} file not found in bazel-testlogs" >&2
            missing=1
        fi
    done
done

exit "$missing"
