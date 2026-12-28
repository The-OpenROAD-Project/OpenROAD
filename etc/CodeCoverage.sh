#!/usr/bin/env bash

set -euo pipefail

cd "$(dirname $(readlink -f $0))/../"

_help() {
    cat <<EOF
usage: $0 dynamic [BAZEL_ARGS...]
       $0 static <TOKEN>
       $0 upload <TOKEN> [VERSION]
       $0 test

  dynamic [BAZEL_ARGS...]   Run the tests with line coverage and write an HTML
                            report to coverage-output/index.html. BAZEL_ARGS
                            are flags and targets for bazelisk coverage
                            (default: //openroad/...). The script skips the
                            OpenSTA tests with a target pattern, so Bazel
                            rejects --target_pattern_file. When tests fail, the
                            report leaves out their data and the script exits
                            with the exit code of Bazel. Needs lcov 2.0
                            or later.
  static <TOKEN>            Capture a Coverity build of //:openroad with
                            Bazel and upload it. static-bazel is an alias.
                            COVERITY_CC selects the host clang that records
                            the commands (default /usr/lib/llvm-18/bin/clang).
                            COVERITY_JOBS limits the replay processes
                            (default: the CPU count).
  upload <TOKEN> [VERSION]  Upload an existing openroad.tgz capture.
  test                      Run the tests for this script.

EOF
    exit "${1:-1}"
}

# Probe the feature, because some lcov packages print a wrong version. genhtml
# also fails on an empty trace, so look for the error text.
_genhtml_knows_category() {
    local dir output
    dir=$(mktemp -d)
    echo "TN:" >"${dir}/empty.info"
    output=$(genhtml "${dir}/empty.info" --output-directory "${dir}" \
        --ignore-errors category 2>&1) || true
    rm -rf "${dir}"
    [[ "${output}" != *"unknown argument"* ]]
}

_render_line_coverage() {
    local combined=$1
    local info=coverage-output/main_coverage.info
    if [[ ! -f "${combined}" ]]; then
        echo "Bazel wrote no combined coverage data." >&2
        return 1
    fi
    # Chain the steps, because the caller checks the exit code and that turns
    # off errexit in this function.
    mkdir -p coverage-output &&
        cp "${combined}" "${info}" &&
        # Bazel outputs are read-only, and lcov rewrites the copy in place.
        chmod u+w "${info}" &&
        # The sources of external dependencies are not in the workspace. The
        # LLVM coverage data has no function end lines, and lcov 2 can stop
        # with an "inconsistent" error when it derives them.
        lcov --remove "${info}" 'external/*' '*/external/*' \
            --output-file "${info}" \
            --rc derive_function_end_line=0 --ignore-errors unused &&
        # The Q_OBJECT macro of Qt adds a tr() function whose start line can have
        # no line record. genhtml 2.4 stops with a "category" error on such a
        # line.
        genhtml "${info}" \
            --output-directory coverage-output \
            --rc derive_function_end_line=0 --ignore-errors source,category
}

# Do not print the arguments: a caller can pass a credential in a Bazel flag.
_line_coverage() {
    local tool
    for tool in lcov genhtml; do
        if ! command -v "${tool}" >/dev/null 2>&1; then
            echo "${tool} is not on PATH. Install the lcov package." >&2
            return 1
        fi
    done
    if ! _genhtml_knows_category; then
        echo "genhtml is too old. Install lcov 2.0 or later." >&2
        return 1
    fi
    if [[ $# -eq 0 ]]; then
        set -- //openroad/...
    fi

    # .bazelrc filters OpenSTA out of the coverage data. Collection can fail for
    # a test without coverage data, so skip the OpenSTA tests too. Bazel reads
    # an argument that starts with "-" as a target only after "--".
    local arg has_separator=false
    for arg in "$@"; do
        if [[ "${arg}" == "--" ]]; then
            has_separator=true
        fi
    done
    if [[ "${has_separator}" == false ]]; then
        set -- "$@" --
    fi
    set -- "$@" -//openroad/sta/...

    # Remove the previous report and the data of Bazel first, so that a run
    # that makes no new data cannot leave or render an old report.
    rm -rf coverage-output
    local output_path
    output_path=$(bazelisk info output_path) || return
    local combined="${output_path}/_coverage/_coverage_report.dat"
    rm -f "${combined}"

    local bazel_status=0
    bazelisk coverage --config=coverage --test_output=errors "$@" || bazel_status=$?
    # Bazel exits with 3 when the build passes and tests fail.
    if [[ ${bazel_status} -ne 0 && ${bazel_status} -ne 3 ]]; then
        return "${bazel_status}"
    fi

    local render_status=0
    _render_line_coverage "${combined}" || render_status=$?
    if [[ ${render_status} -ne 0 ]]; then
        echo "The coverage report failed." >&2
    else
        echo "Coverage report: coverage-output/index.html"
    fi
    if [[ ${bazel_status} -ne 0 ]]; then
        return "${bazel_status}"
    fi
    return "${render_status}"
}

_coverity_bazel() {
    # cov-build --bazel loads @rules_coverity from the Coverity install. The
    # helper extracts it, fixes it for Bazel 9, and prints the flags that make
    # it visible. A failed helper stops the script through the assignment.
    local cov_build cov_root rules_dir rules_flags flag
    cov_build=$(command -v cov-build) || {
        echo "cov-build is not on PATH." >&2
        exit 1
    }
    cov_root=$(dirname "$(dirname "$(readlink -f "${cov_build}")")")
    rules_dir=$(mktemp -d)
    rules_flags=$(python3 etc/coverity_bazel_rules.py "${cov_root}" "${rules_dir}")
    local -a rules_args=()
    while IFS= read -r flag; do
        rules_args+=("${flag}")
    done <<< "${rules_flags}"

    # The aspect records every compile command, and cov-build replays them
    # with cov-emit after Bazel finishes. Nothing compiles natively, so the
    # build keeps its normal caches. The aspect only follows deps, so the
    # target is the cc_binary, not the stamped wrapper.
    #
    # cov-emit cannot parse the headers of the hermetic clang and libc++, so
    # the capture records the commands of a host compiler that Coverity
    # supports. Header parsing and the layering check add commands and
    # module errors that cov-emit cannot handle, so the capture turns them
    # off. The host compiler warns on flags that the hermetic one accepts.
    local cc="${COVERITY_CC:-/usr/lib/llvm-18/bin/clang}"
    # cov-build replays with one process per host CPU, which ignores a
    # container CPU limit, and 48 replay processes need more than 64 GiB.
    local jobs="${COVERITY_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
    cov-build --dir cov-int "--replay-processes=${jobs}" --bazel bazelisk build \
        "${rules_args[@]}" \
        --repo_env=BAZEL_DO_NOT_DETECT_CPP_TOOLCHAIN=0 \
        "--repo_env=CC=${cc}" \
        "--repo_env=CXX=${cc}++" \
        --extra_toolchains=@@rules_cc++cc_configure_extension+local_config_cc_toolchains//:all \
        --features=-parse_headers \
        --features=-layering_check \
        --config=no-werror \
        --//:platform=cli \
        -- //:openroad_unstamped
}

_coverity_capture() {
    "$1"
    log_file=cov-int/build-log.txt
    # get compilation coverage percentage
    percent=$(sed -nE \
        's/.*Emitted.*compilation units.*\(([0-9]+)%\).*/\1/p' \
        "${log_file}" | tail -n 1)
    # An empty match means the capture summary is missing; treat it as 0%.
    percent="${percent:-0}"
    if [[ ${percent} -lt 85 ]]; then
        echo "Coverity requires more than 85% of compilation coverage. Only got ${percent}%."
        exit 1
    fi

    tar czvf openroad.tgz cov-int
    git rev-parse HEAD > openroad.version
}

_coverity_init_error() {
    local response
    response=$(tr '\n' ' ' < "$1")
    response="${response% }"
    if [[ -z ${response} ]]; then
        response="empty response"
    fi
    echo "Coverity build initialization failed: ${response}" >&2
}

_coverity_upload() {
    local version="${1:-}"
    if [[ ! -f openroad.tgz ]]; then
        echo "Coverity upload failed: openroad.tgz does not exist." >&2
        return 1
    fi
    if [[ -z ${version} && -f openroad.version ]]; then
        version=$(< openroad.version)
    fi
    if [[ -z ${version} ]]; then
        echo "Coverity upload failed: no source version is available. Pass VERSION for a legacy archive." >&2
        return 1
    fi

    if [ -n "${SKIP_COVERITY_UPLOAD+x}" ]; then
        echo "SKIP_COVERITY_UPLOAD is set. Skipping Coverity upload."
        return 0
    fi
    # Check after the skip so a scan-only run does not need jq.
    if ! command -v jq >/dev/null 2>&1; then
        echo "Coverity upload failed: jq is required." >&2
        return 1
    fi

    # Step 1: Initialize a build. Fetch a cloud upload url.
    # Omit --fail so an HTTP error body reaches the jq check in Step 2 and is
    # reported. --fail-with-body needs curl 7.76, which Ubuntu 20.04 lacks.
    local response_file
    response_file=$(mktemp)
    if ! curl --silent --show-error -X POST \
        -d "version=${version}" \
        -d "description=build=${version}" \
        -d email=openroad@ucsd.edu \
        -d "token=${token}" \
        -d file_name=openroad.tgz \
        https://scan.coverity.com/projects/21946/builds/init \
        > "${response_file}"; then
        _coverity_init_error "${response_file}"
        rm -f "${response_file}"
        return 1
    fi

    # Step 2: Store response data to use in later stages.
    local response_fields
    if ! response_fields=$(jq -er '
        select(
            (.url | type) == "string"
            and (.url | length) > 0
            and ((.build_id | type) == "string" or (.build_id | type) == "number")
        )
        | [.url, (.build_id | tostring)]
        | @tsv
    ' "${response_file}" 2>/dev/null); then
        _coverity_init_error "${response_file}"
        rm -f "${response_file}"
        return 1
    fi
    local upload_url
    local build_id
    IFS=$'\t' read -r upload_url build_id <<< "${response_fields}"
    rm -f "${response_file}"

    # Step 3: Upload the tarball to the Cloud.
    if ! curl --fail --silent --show-error -X PUT \
        --header 'Content-Type: application/json' \
        --upload-file openroad.tgz \
        "${upload_url}"; then
        echo "Coverity archive upload failed." >&2
        return 1
    fi

    # Step 4: Trigger the build on Scan.
    if ! curl --fail --silent --show-error -X PUT \
        -d "token=${token}" \
        "https://scan.coverity.com/projects/21946/builds/${build_id}/enqueue"; then
        echo "Coverity enqueue failed." >&2
        return 1
    fi

}

token=""

if [[ $# -lt 1 ]]; then
    _help
fi

target="${1}"
case "${target}" in
    -h | -help | --help )
        _help 0
        ;;
    test )
        bazelisk test //etc:code_coverage_test //etc:coverity_bazel_rules_test
        ;;
    dynamic )
        shift
        _line_coverage "$@"
        ;;
    static | static-bazel )
        if [[ $# -ne 2 ]]; then
            if [[ $# -lt 2 ]]; then
                echo -n "Too few arguments. "
            fi
            if [[ $# -gt 2 ]]; then
                echo -n "Too many arguments. "
            fi
            echo "'${0} ${1}' requires a token as the second argument."
            _help
        fi
        token="${2}"
        _coverity_capture _coverity_bazel
        _coverity_upload
        ;;
    upload )
        if [[ $# -lt 2 || $# -gt 3 ]]; then
            echo "'${0} upload' requires a token and accepts one optional version." >&2
            _help
        fi
        token="${2}"
        _coverity_upload "${3:-}"
        ;;
    *)
        echo "invalid argument: ${1}" >&2
        _help
        ;;
esac
