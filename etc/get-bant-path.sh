#!/usr/bin/env bash

set -eu

# Print path to bant (from $BANT or built via Bazel).
BANT=${BANT:-needs-to-be-compiled-locally}

if [ "${BANT}" = "needs-to-be-compiled-locally" ]; then
  BAZEL=${BAZEL:-bazelisk}
  if ! command -v "${BAZEL}">/dev/null ; then
    BAZEL=bazel
  fi
  # --run_under=echo prints the built binary path without executing it.
  BANT="$("${BAZEL}" run -c opt --run_under='echo' @bant//bant:bant 2>/dev/null)"
fi

echo "$BANT"
