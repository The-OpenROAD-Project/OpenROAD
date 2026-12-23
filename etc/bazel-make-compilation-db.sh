#!/usr/bin/env bash
# Environment variables
#   BAZEL      : the bazel binary to invoke (default: baselisk)
#   BAZEL_OPTS : the preferred bazel options used
set -eu
set -o pipefail

TMP_COMPILEFLAGS=compile_flags.txt.$$
trap "rm -f ${TMP_COMPILEFLAGS}" EXIT

# Which bazel and bant to use. If unset, defaults are used.
BAZEL=${BAZEL:-bazelisk}
if ! command -v "${BAZEL}">/dev/null ; then
  BAZEL=bazel
fi

BANT="$($(dirname "$0")/get-bant-path.sh)"

# Important to run with --remote_download_outputs=all to make sure generated
# files are actually visible locally in case a remote cache (that includes
# --disk_cache) is used ( https://github.com/hzeller/bazel-gen-file-issue )
BAZEL_REMOTE_MATERIALIZE=--remote_download_outputs=all

# Bazel options
BAZEL_OPTS="${BAZEL_OPTS:--c opt ${BAZEL_REMOTE_MATERIALIZE}}"

# Picking a simple target that does not really have any other dependencies just
# to trigger toolchain resolution
SIMPLE_CPP_TARGET=//bazel:embed

# Tickle some build targets to fetch all dependencies and generate files,
# so that they can be seen by the users of the compilation db.
# (Note, we need to limit targets to everything below //openroad, otherwise
# it requires docker)
"${BAZEL}" fetch "${BAZEL_REMOTE_MATERIALIZE}" //openroad/...

# Materialize hermetic LLVM C++ stdlib header directories (built via
# copy_to_directory) so standalone clang-tidy/clangd can read them.
TOOLCHAIN_TARGETS=(
  "${SIMPLE_CPP_TARGET}"
  @llvm//runtimes/cxxstdlib:public_headers_directory
  @llvm//runtimes/cxxstdlib:detail_headers_directory
)
if [ "$(uname -s)" = "Linux" ]; then
  TOOLCHAIN_TARGETS+=(
    @llvm//runtimes/cxxstdlib:abi_headers_include_search_directory
  )
fi

"${BAZEL}" build -k ${BAZEL_OPTS} \
  "${TOOLCHAIN_TARGETS[@]}" \
  @openmp//:omp_header \
  $("${BANT}" list-targets ... -g "genrule|tcl_encode|tcl_wrap_cc" -g "//openroad" -c3)

# Create compilation DB.
# Command 'compilation-db' would create a huge *.json file,
# but compile_flags.txt is perfectly sufficient and easier for tools to use as
# these tools will require much less memory.
# Drop external/git+ whose top-level `version` file shadows C++20's <version>.
"${BANT}" compile-flags | grep -Ev '^-I.*/external/git\+/?$' > "${TMP_COMPILEFLAGS}"

# Append the hermetic C++ toolchain's system include flags (--sysroot,
# -nostdlibinc, -isysroot, -isystem, -stdlib++-isystem, and -Xclang
# -internal-{externc-,}isystem) from aquery so standalone @llvm//tools:clang-tidy
# and clangd find libc++/glibc/SDK headers without relying on host /usr/include.
"${BAZEL}" aquery ${BAZEL_OPTS} --include_artifacts=false \
  "mnemonic(\"CppCompile\", "${SIMPLE_CPP_TARGET}")" | awk -v sq="'" '
function unquote(s) {
  sub(/^[[:space:]]+/, "", s)
  sub(/[[:space:]]*\\$/, "", s)
  sub(/\)$/, "", s)
  if (length(s) >= 2 && substr(s, 1, 1) == sq && substr(s, length(s), 1) == sq) {
    s = substr(s, 2, length(s) - 2)
  }
  return s
}
function realpath_of(p,    cmd, res) {
  cmd = "realpath " sq p sq " 2>/dev/null"
  if ((cmd | getline res) <= 0) {
    res = ""
  }
  close(cmd)
  return res
}
function emit_path(prefix, p,    rel, rp) {
  if (p ~ /^external\//) {
    rel = "bazel-out/../../../" p
    print prefix
    print rel
    # Also emit realpath: clangd has trouble with ../ paths across symlinks.
    rp = realpath_of(rel)
    if (rp != "" && rp != rel) {
      print prefix
      print rp
    }
  } else {
    # Use the configuration-independent bazel-bin/ symlink rather than a
    # config-specific bazel-out/<cfg>/bin/ path.
    sub(/^bazel-out\/[^\/]+\/bin\//, "bazel-bin/", p)
    print prefix
    print p
  }
}
/^[[:space:]]*Command Line:/ { in_cmd = 1; next; }
in_cmd {
  cmd_ended = ($0 ~ /\)$/)  # end of command with closing parenthesis
  tok = unquote($0)
  if (state == "isystem") {
    # Skip implicit cc_binary/runtime deps (rules_cc, bazel_tools, llvm); bant already emits them.
    if (tok !~ /(^|\/)external\/(rules_cc\+|bazel_tools|llvm\+)(\/|$)/) {
      emit_path("-isystem", tok)
    }
    state = ""
  } else if (state == "stdlibxx_isystem") {
    emit_path("-stdlib++-isystem", tok)
    state = ""
  } else if (state == "isysroot") {
    emit_path("-isysroot", tok)
    state = ""
  } else if (state == "xclang1") {
    if (tok == "-internal-isystem" || tok == "-internal-externc-isystem") {
      xclang_flag = tok
      state = "xclang2"
    } else {
      state = ""
    }
  } else if (state == "xclang2") {
    state = (tok == "-Xclang") ? "xclang3" : ""
  } else if (state == "xclang3") {
    emit_path("-Xclang\n" xclang_flag "\n-Xclang", tok)
    state = ""
  } else if (tok ~ /^--sysroot=/ || tok == "-nostdlibinc") {
    print tok
  } else if (tok ~ /^-stdlib\+\+-isystem.+/) {
    emit_path("-stdlib++-isystem", substr(tok, length("-stdlib++-isystem") + 1))
  } else if (tok == "-stdlib++-isystem") {
    state = "stdlibxx_isystem"
  } else if (tok == "-isystem") {
    state = "isystem"
  } else if (tok == "-isysroot") {
    state = "isysroot"
  } else if (tok == "-Xclang") {
    state = "xclang1"
  }
  if (cmd_ended) { in_cmd = 0; }
}
' >> "${TMP_COMPILEFLAGS}"

# Qt include files check for this
echo '-fPIC' >> "${TMP_COMPILEFLAGS}"

# Python include bindings.
for f in bazel-out/../../../external/*/include/python3.*/Python.h; do
  if [ -f "${f}" ]; then
    PY_INC="$(dirname "${f}")"
    echo "-I${PY_INC}"
    echo "-I$(realpath "${PY_INC}")"  # work around clangd bug
    break
  fi
done >> "${TMP_COMPILEFLAGS}"

# Since we don't do per-file define extraction in compile_flag.txt,
# to avoid polluting the global namespace, selectively add necessary ones here.
cat >> "${TMP_COMPILEFLAGS}" <<EOF
-DABC_USE_STDINT_H=1
-DABC_NAMESPACE=abc
-DGPU=false
-DBUILD_TYPE="opt"
-DBUILD_GUI=true
-DSLANG_NO_YOSYS
-DSLANG_MUX_LOWERING
EOF

# Looks like everything worked perfectly: rename.
mv "${TMP_COMPILEFLAGS}" compile_flags.txt

# If there are two styles of comp-dbs, tools might choose wrong one. Warn user.
for f in compile_commands.json build/compile_commands.json ; do
  if [ -r "$f" ]; then
    printf "\n\033[1;31mSuggest to remove old %s to not interfere with compile_flags.txt\033[0m\n\n" "$f"
  fi
done
