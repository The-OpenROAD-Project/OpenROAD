#!/usr/bin/env bash
# Run cached clang-tidy; extra flags forward to clang-tidy (supports --filter=REGEX and --list-files).

set -eu

BAZEL="${BAZEL:-bazelisk}"
if ! command -v "${BAZEL}">/dev/null ; then
  BAZEL=bazel
fi

# Ignore convenience symlinks so querying this unconfigured InputFile target
# does not drop the bazel-bin symlink required by compile_flags.txt.
export CLANG_TIDY="${CLANG_TIDY:-$("${BAZEL}" run --experimental_convenience_symlinks=ignore -c opt --run_under='echo' @llvm//tools:clang-tidy 2>/dev/null)}"

if [ MODULE.bazel -nt compile_flags.txt -o BUILD.bazel -nt compile_flags.txt ] ; then
   "$(dirname "$0")/bazel-make-compilation-db.sh"
fi

# Prefer compile_flags.txt over any leftover compile_commands.json unless overridden.
export COMPILE_JSON="${COMPILE_JSON:-compile_flags.txt}"

"$(dirname "$0")/run-clang-tidy-cached.cc" "$@"
