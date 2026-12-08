# SPDX-License-Identifier: BSD-3-Clause
"""Rule-based rules_cc toolchains for Mull (zero redirect scripts/symlinks)."""

load("@rules_cc//cc/toolchains:args.bzl", "cc_args")
load("@rules_cc//cc/toolchains:feature.bzl", "cc_feature")
load("@rules_cc//cc/toolchains:tool.bzl", "cc_tool")
load("@rules_cc//cc/toolchains:tool_map.bzl", "cc_tool_map")
load("@rules_cc//cc/toolchains:toolchain.bzl", "cc_toolchain")

def _disable_mull_transition_impl(_settings, _attr):
    return {"//bazel/mull:enable": False}

_disable_mull_transition = transition(
    implementation = _disable_mull_transition_impl,
    inputs = [],
    outputs = ["//bazel/mull:enable"],
)

def _mull_exec_plugin_impl(ctx):
    return [DefaultInfo(files = depset([ctx.file.plugin]))]

_mull_exec_plugin = rule(
    implementation = _mull_exec_plugin_impl,
    attrs = {
        "plugin": attr.label(
            allow_single_file = True,
            cfg = _disable_mull_transition,
            mandatory = True,
        ),
    },
)

def mull_cc_toolchains(name, plugin, config, enable_setting):
    """Declares target (Mull-instrumented) and exec (non-Mull) LLVM 23 toolchains.

    Uses rules_cc cc_tool / cc_tool_map so @llvm//tools:* and
    @mull_llvm//:bin/clang* are referenced directly by label
    with zero redirect scripts or symlinks.

    Args:
      name: Base name for the generated toolchain targets (`<name>` and
        `<name>_exec`).
      plugin: Label of the Mull Clang pass plugin shared library
        (`mull_ir_frontend.so`).
      config: Label of the Mull YAML configuration file (`mull.yml`).
      enable_setting: Label of the `config_setting` that activates the
        Mull-instrumented target toolchain.
    """
    _mull_exec_plugin(
        name = name + "_plugin",
        plugin = plugin,
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_clang",
        src = "@mull_llvm//:bin/clang",
        data = ["@mull_llvm//:include"],
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_clangxx",
        src = "@mull_llvm//:bin/clang++",
        data = ["@mull_llvm//:include"],
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_clangxx_mull",
        src = ":cc_wrapper.sh",
        data = [
            ":" + name + "_plugin",
            config,
            "@mull_llvm//:bin/clang++",
            "@mull_llvm//:include",
        ],
        env = {
            "MULL_CLANG": "{clang}",
            "MULL_PLUGIN": "{plugin}",
        },
        format = {
            "clang": "@mull_llvm//:bin/clang++",
            "plugin": ":" + name + "_plugin",
        },
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_lld_driver",
        src = "@mull_llvm//:bin/clang++",
        data = [
            "@llvm//tools:ld.lld",
            "@mull_llvm//:lib",
            "@mull_llvm//:resource_dir",
        ],
        tags = ["manual"],
    )

    cc_tool(name = name + "_ar", src = "@llvm//tools:llvm-ar", tags = ["manual"])
    cc_tool(name = name + "_dwp", src = "@llvm//tools:llvm-dwp", tags = ["manual"])
    cc_tool(name = name + "_objcopy", src = "@llvm//tools:llvm-objcopy", tags = ["manual"])
    cc_tool(name = name + "_strip", src = "@llvm//tools:llvm-strip", tags = ["manual"])
    cc_tool(name = name + "_cov", src = "@llvm//tools:llvm-cov", tags = ["manual"])
    cc_tool(name = name + "_profdata", src = "@llvm//tools:llvm-profdata", tags = ["manual"])

    cc_args(
        name = name + "_compile_args",
        actions = [
            "@rules_cc//cc/toolchains/actions:assembly_actions",
            "@rules_cc//cc/toolchains/actions:c_compile",
            "@rules_cc//cc/toolchains/actions:cpp_compile_actions",
        ],
        allowlist_absolute_include_directories = [
            "/usr/include",
            "/usr/local/include",
        ],
        allowlist_include_directories = [
            "@mull_llvm//:resource_dir",
            "@mull_llvm//:resource_include_dir",
        ],
        args = [
            "--target=x86_64-unknown-linux-gnu",
            "-resource-dir={res}/lib/clang/23",
            "-fPIC",
            "-no-canonical-prefixes",
            "-Wno-builtin-macro-redefined",
            "-D__DATE__=\"redacted\"",
            "-D__TIMESTAMP__=\"redacted\"",
            "-D__TIME__=\"redacted\"",
        ],
        data = ["@mull_llvm//:resource_dir"],
        format = {"res": "@mull_llvm//:resource_dir"},
        tags = ["manual"],
    )

    native.filegroup(
        name = name + "_lld_file",
        srcs = ["@llvm//tools:ld.lld"],
        tags = ["manual"],
    )

    cc_args(
        name = name + "_link_args",
        actions = ["@rules_cc//cc/toolchains/actions:link_actions"],
        args = [
            "--target=x86_64-unknown-linux-gnu",
            "-resource-dir={res}/lib/clang/23",
            "--ld-path={lld}",
            "-lstdc++",
            "-lm",
            "-lpthread",
        ],
        data = [
            ":" + name + "_lld_file",
            "@mull_llvm//:resource_dir",
        ],
        format = {
            "lld": ":" + name + "_lld_file",
            "res": "@mull_llvm//:resource_dir",
        },
        tags = ["manual"],
    )

    cc_args(
        name = name + "_coverage_link_args",
        actions = ["@rules_cc//cc/toolchains/actions:link_actions"],
        args = ["-fprofile-instr-generate"],
        tags = ["manual"],
    )

    common_tools = {
        "@rules_cc//cc/toolchains/actions:ar_actions": ":" + name + "_ar",
        "@rules_cc//cc/toolchains/actions:assembly_actions": ":" + name + "_clang",
        "@rules_cc//cc/toolchains/actions:c_compile": ":" + name + "_clang",
        "@rules_cc//cc/toolchains/actions:dwp": ":" + name + "_dwp",
        "@rules_cc//cc/toolchains/actions:link_actions": ":" + name + "_lld_driver",
        "@rules_cc//cc/toolchains/actions:llvm_cov": ":" + name + "_cov",
        "@rules_cc//cc/toolchains/actions:llvm_profdata": ":" + name + "_profdata",
        "@rules_cc//cc/toolchains/actions:objcopy_embed_data": ":" + name + "_objcopy",
        "@rules_cc//cc/toolchains/actions:strip": ":" + name + "_strip",
    }

    cc_feature(
        name = name + "_external_include_paths",
        args = ["@rules_cc//cc/toolchains/args/external_include_paths"],
        feature_name = "external_include_paths",
        tags = ["manual"],
    )

    for suffix, cxx_tool, extra_args, target_settings in [
        ("", ":" + name + "_clangxx_mull", [":" + name + "_coverage_link_args"], [enable_setting]),
        ("_exec", ":" + name + "_clangxx", [], []),
    ]:
        cc_tool_map(
            name = name + suffix + "_tool_map",
            tags = ["manual"],
            tools = common_tools | {
                "@rules_cc//cc/toolchains/actions:cpp_compile_actions": cxx_tool,
            },
        )
        cc_toolchain(
            name = name + suffix + "_cc",
            args = [
                ":" + name + "_compile_args",
                ":" + name + "_link_args",
            ] + extra_args,
            compiler = "clang",
            enabled_features = [
                "@rules_cc//cc/toolchains/args:experimental_replace_legacy_action_config_features",
                "@rules_cc//cc/toolchains/features/legacy:pic",
            ],
            known_features = [
                ":" + name + "_external_include_paths",
            ],
            supports_header_parsing = False,
            supports_param_files = True,
            tags = ["manual"],
            target_libc = "glibc",
            target_system_name = "x86_64-unknown-linux-gnu",
            tool_map = ":" + name + suffix + "_tool_map",
        )
        native.toolchain(
            name = name + suffix,
            exec_compatible_with = [
                "@platforms//cpu:x86_64",
                "@platforms//os:linux",
            ],
            tags = ["manual"],
            target_compatible_with = [
                "@platforms//cpu:x86_64",
                "@platforms//os:linux",
            ],
            target_settings = target_settings,
            toolchain = ":" + name + suffix + "_cc",
            toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",
        )
