#!/usr/bin/env python3
"""Prepare the Coverity Bazel rules for a Bazel 9 capture.

`cov-build --bazel` adds an aspect and build settings from `@rules_coverity`
to the Bazel command. That repository ships inside the Coverity install as
`bazel/rules_coverity.tar.gz` and is not published to a registry. The
2024.12 rules also use C++ symbols that Bazel 9 no longer provides natively,
and an Xcode lookup that Bazel 9 removed. cov-build also replays a C file
that clang compiles with `-x c++` as C, which loses every such unit.

This script extracts the rules, applies the fixes, and prints the
Bazel flags that make the repository visible to the build. Each fix matches
an exact text anchor, so a different Coverity release fails here with a
clear message instead of failing inside Bazel.
"""

import argparse
import platform
import shutil
import sys
import tarfile
from pathlib import Path

RULES_TARBALL = Path("bazel") / "rules_coverity.tar.gz"
PACKAGE = "coverity"

# (file inside the package, text to find exactly once, replacement)
PATCHES = [
    (
        "toolchains.bzl",
        "# Copyright 2024 Black Duck Software, Inc. All rights reserved.\n",
        "# Copyright 2024 Black Duck Software, Inc. All rights reserved.\n"
        'load("@rules_cc//cc/common:cc_common.bzl", "cc_common")\n'
        'load("@rules_cc//cc:defs.bzl", "CcToolchainConfigInfo")\n',
    ),
    (
        "BUILD",
        "# Copyright 2024 Black Duck Software, Inc. All rights reserved.\n",
        "# Copyright 2024 Black Duck Software, Inc. All rights reserved.\n"
        'load("@rules_cc//cc:defs.bzl", "cc_toolchain")\n',
    ),
    (
        "generate_build_json.bzl",
        "# Copyright 2024 Black Duck Software, Inc. All rights reserved.\n",
        "# Copyright 2024 Black Duck Software, Inc. All rights reserved.\n"
        'load("@rules_cc//cc/common:cc_common.bzl", "cc_common")\n'
        'load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")\n',
    ),
    (
        "generate_build_json.bzl",
        "    # Collect the arg and env files into a depset\n"
        "    required_files = depset(direct=arg_files + env_files)\n",
        "    # Collect the arg and env files into a depset. The replay reads every\n"
        "    # source and header from disk, but a cached helper action leaves its\n"
        "    # inputs unmaterialized, and a compile action lists generated headers\n"
        "    # and virtual includes as scheduling dependencies that action.inputs\n"
        "    # omits. This action always runs locally, so it depends on both.\n"
        "    required_files = depset(\n"
        "        direct=arg_files + env_files,\n"
        "        transitive=header_inputs(tgt, ctx)\n"
        "        + [action.inputs for action in relevant_actions],\n"
        "    )\n",
    ),
    (
        "generate_build_json.bzl",
        "\ndef extract_args_and_env(ctx, action, idx):\n",
        "\n"
        "def header_inputs(tgt, ctx):\n"
        '    """Return the header depsets that the replay of this target reads."""\n'
        "    if CcInfo in tgt:\n"
        "        return [tgt[CcInfo].compilation_context.headers]\n"
        '    deps = getattr(ctx.rule.attr, "deps", [])\n'
        "    return [d[CcInfo].compilation_context.headers for d in deps if CcInfo in d]\n"
        "\n\n"
        "def extract_args_and_env(ctx, action, idx):\n",
    ),
    (
        "generate_build_json.bzl",
        '        "_xcode_config": attr.label(\n'
        '            default=Label("@bazel_tools//tools/osx:current_xcode_config")\n'
        "        ),\n",
        "",
    ),
    (
        "generate_build_json.bzl",
        '    fragments=["apple", "cpp"],\n',
        '    fragments=["cpp"],\n',
    ),
    (
        "generate_build_json.bzl",
        "    xcode_config = ctx.attr._xcode_config[apple_common.XcodeVersionConfig]\n"
        "    if xcode_config.xcode_version() != None:\n"
        "        sdk_platform = ctx.fragments.apple.single_arch_platform\n"
        "        sdk_version = xcode_config.sdk_version_for_platform(sdk_platform)\n"
        "\n"
        '        update_env["APPLE_SDK_PLATFORM"] = sdk_platform.name_in_plist\n'
        '        update_env["XCODE_VERSION_OVERRIDE"] = str(xcode_config.xcode_version())\n'
        '        update_env["APPLE_SDK_VERSION_OVERRIDE"] = str(sdk_version)\n'
        "\n",
        "",
    ),
    (
        "generate_build_json.bzl",
        "\ndef extract_args_and_env(ctx, action, idx):\n",
        "\n"
        "# Compilers that cov-build pairs with a C++ driver of the same family.\n"
        'CXX_DRIVERS = {"clang": "clang++", "gcc": "g++"}\n'
        "\n"
        "\n"
        "def cov_argv(argv):\n"
        '    """Record a C file that a C driver compiles as C++ under the C++ driver.\n'
        "\n"
        "    cov-build replays `clang -x c++ foo.c` as C and rejects the C++ flags,\n"
        "    while it emits the same command under clang++ as C++.\n"
        '    """\n'
        '    index = argv.index("-x") if "-x" in argv else -1\n'
        '    if index < 0 or index + 1 >= len(argv) or argv[index + 1] != "c++":\n'
        "        return argv\n"
        '    driver, _, name = argv[0].rpartition("/")\n'
        "    if name not in CXX_DRIVERS:\n"
        "        return argv\n"
        "    return [driver + _ + CXX_DRIVERS[name]] + argv[1:]\n"
        "\n"
        "\n"
        "def extract_args_and_env(ctx, action, idx):\n",
    ),
    (
        "generate_build_json.bzl",
        '        ctx.actions.write(args_orig, "\\n".join(action.argv + [""]))\n',
        '        ctx.actions.write(args_orig, "\\n".join(cov_argv(action.argv) + [""]))\n',
    ),
]

TOOLCHAINS = {
    ("Linux", "x86_64"): "coverity_linux_toolchain",
    ("Linux", "aarch64"): "coverity_linux_arm64_toolchain",
    ("Darwin", "x86_64"): "coverity_osx_toolchain",
    ("Darwin", "arm64"): "coverity_macos_arm_toolchain",
}


class RulesError(Exception):
    pass


def prepare(install_dir, output_dir):
    """Extract and patch the rules; return the Bazel flags to add."""
    tarball = Path(install_dir) / RULES_TARBALL
    if not tarball.is_file():
        raise RulesError(f"{tarball} does not exist.")
    output_dir = Path(output_dir)
    package_dir = output_dir / PACKAGE
    if package_dir.exists():
        shutil.rmtree(package_dir)
    with tarfile.open(tarball) as archive:
        try:
            archive.extractall(output_dir, filter="data")
        except TypeError:
            # Python before 3.12 has no extraction filter.
            archive.extractall(output_dir)
    if not package_dir.is_dir():
        raise RulesError(f"{tarball} does not contain the {PACKAGE}/ package.")

    for name, old, new in PATCHES:
        path = package_dir / name
        text = path.read_text()
        if text.count(old) != 1:
            raise RulesError(
                f"{tarball} has an unexpected {PACKAGE}/{name}. "
                "Update etc/coverity_bazel_rules.py for this Coverity release."
            )
        path.write_text(text.replace(old, new))

    # --inject_repository needs a repository boundary file at the root.
    shutil.copyfile(package_dir / "MODULE.bazel", output_dir / "MODULE.bazel")

    return [
        f"--inject_repository=rules_coverity={output_dir}",
        f"--extra_toolchains=@rules_coverity//{PACKAGE}:{toolchain()}",
    ]


def toolchain(system=None, machine=None):
    """Return the rules_coverity toolchain for this host."""
    key = (system or platform.system(), machine or platform.machine())
    try:
        return TOOLCHAINS[key]
    except KeyError:
        raise RulesError(f"rules_coverity has no toolchain for {key[0]} {key[1]}.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("install_dir", help="Coverity install, the parent of bin/")
    parser.add_argument("output_dir", help="where to extract the patched rules")
    args = parser.parse_args(argv)
    try:
        flags = prepare(args.install_dir, args.output_dir)
    except RulesError as error:
        print(f"Coverity Bazel rules: {error}", file=sys.stderr)
        return 1
    print("\n".join(flags))
    return 0


if __name__ == "__main__":
    sys.exit(main())
