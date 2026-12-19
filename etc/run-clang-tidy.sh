#!/usr/bin/env bash

# Invocation without parameters simply uses the .clang-tidy config to run on
# all *.{cc,h} files. Additional parameters passed to this script are passed
# to clang-tidy as-is, e.g. if you only want to run a particular check and
# the auto-fix
#   run-clang-tidy.sh --checks="-*,modernize-loop-convert" --fix
#
# To restrict processing to a subset of paths, pass one or more --filter=REGEX
# args (matched with regex_search against each candidate path), e.g.
#   run-clang-tidy.sh --filter='openroad/odb/'
#   run-clang-tidy.sh --filter='openroad/odb/' --filter='openroad/cts/'
#
# To list the files that would be checked (one per line on stdout) and exit
# without running clang-tidy, pass --list-files, e.g.
#   run-clang-tidy.sh --filter='openroad/odb/' --list-files

set -eu

BAZEL="${BAZEL:-bazelisk}"
if ! command -v "${BAZEL}">/dev/null ; then
  BAZEL=bazel
fi

# Use either CLANG_TIDY provided by the user as environment variable or use
# our own from the toolchain we configured in the MODULE.bazel.
# Ignore convenience symlinks so querying this prebuilt InputFile target
# (which has no target configuration) does not remove the bazel-bin symlink
# needed by compile_flags.txt.
export CLANG_TIDY="${CLANG_TIDY:-$("${BAZEL}" run --experimental_convenience_symlinks=ignore -c opt --run_under='echo' @llvm//tools:clang-tidy 2>/dev/null)}"

# The user should keep the compilation DB fresh, but refresh here
# if substantial things changed or it is not there in the first place.
if [ MODULE.bazel -nt compile_flags.txt -o BUILD.bazel -nt compile_flags.txt ] ; then
   "$(dirname "$0")/bazel-make-compilation-db.sh"
fi

# We don't want to accidentally load a compile_commands.json which
# is slow and might come from the other build system.
# Still allow user to override
export COMPILE_JSON="${COMPILE_JSON:-compile_flags.txt}"

"$(dirname "$0")/run-clang-tidy-cached.cc" "$@"
