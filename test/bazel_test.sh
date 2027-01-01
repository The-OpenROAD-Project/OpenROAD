#!/usr/bin/env bash
set -ex
# TEST_NAME arrives as a Bazel label, not a test name, so derive the test
# name from TEST_FILE.
export TEST_EXT=${TEST_FILE##*.}
export TEST_NAME=$(basename "$TEST_FILE" .$TEST_EXT)
[ -n "$OPENROAD_EXE" ] && export OPENROAD_EXE=$(realpath $OPENROAD_EXE)
export RESULTS_DIR="${TEST_UNDECLARED_OUTPUTS_DIR}/results"
export REGRESSION_TEST=$(realpath $REGRESSION_TEST)
if [ -n "${TEST_SRCDIR:-}" ]; then
	export BAZEL_TEST=1
	# Suppress .pyc writes in the source tree after cd, which trip Bazel's
	# --guard_against_concurrent_changes.
	export PYTHONDONTWRITEBYTECODE=1
	workspace_root="${TEST_SRCDIR}/${TEST_WORKSPACE:-_main}"
	# Expose per-tool Python modules (odb, ant, ...) as top-level imports.
	python_paths="${workspace_root}/python/modules:${workspace_root}"
	if [ -d "${workspace_root}/python" ]; then
		python_paths="${python_paths}:${workspace_root}/python"
	fi
	export PYTHONPATH="${python_paths}${PYTHONPATH:+:$PYTHONPATH}"
	if [ -n "${TEST_GOLDEN_FILE:-}" ]; then
		export TEST_GOLDEN_FILE="${workspace_root}/${TEST_GOLDEN_FILE}"
	fi
fi

cd $(dirname $TEST_FILE)
mkdir -p $RESULTS_DIR
$REGRESSION_TEST
