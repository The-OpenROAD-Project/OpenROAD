# SPDX-License-Identifier: BSD-3-Clause
"""Rule-based rules_cc toolchains for Mull on top of hermetic-llvm."""

load("@llvm//toolchain:merged_resource_directory.bzl", "merged_resource_directory")
load("@llvm//toolchain:selects.bzl", "platform_module_map", "platform_resource_dir")
load("@rules_cc//cc/toolchains:args.bzl", "cc_args")
load("@rules_cc//cc/toolchains:feature.bzl", "cc_feature")
load("@rules_cc//cc/toolchains:tool.bzl", "cc_tool")
load("@rules_cc//cc/toolchains:tool_map.bzl", "cc_tool_map")
load("@rules_cc//cc/toolchains:toolchain.bzl", "cc_toolchain")

def _disable_mull_transition_impl(_settings, _attr):
    return {
        "//bazel/mull:enable": False,
        "//bazel/mull:plugin_build": True,
        "//command_line_option:fdo_instrument": None,
    }

_disable_mull_transition = transition(
    implementation = _disable_mull_transition_impl,
    inputs = [],
    outputs = [
        "//bazel/mull:enable",
        "//bazel/mull:plugin_build",
        "//command_line_option:fdo_instrument",
    ],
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

def mull_cc_toolchains(name, plugin, config, enable_setting, plugin_build_setting):
    """Declares target (hermetic-llvm + Mull) and plugin-build toolchains.

    The target toolchain reuses @llvm (hermetic-llvm) libc++, glibc, and
    compiler-rt so OpenROAD targets compile identically across Linux distros,
    swapping only C++ compilation to cc_wrapper.sh (which invokes
    @mull_llvm//:bin/clang++ with -fpass-plugin for OpenROAD production
    sources). The plugin-build toolchain compiles mull_ir_frontend.so against
    libstdc++ to match @mull_llvm//:bin/clang++'s dynamic plugin ABI.

    Args:
      name: Base name for the generated toolchain targets (`<name>` and
        `<name>_exec`).
      plugin: Label of the Mull Clang pass plugin shared library
        (`mull_ir_frontend.so`).
      config: Label of the Mull YAML configuration file (`mull.yml`).
      enable_setting: Label of the `config_setting` that activates the
        Mull-instrumented target toolchain.
      plugin_build_setting: Label of the `config_setting` that activates the
        libstdc++ toolchain exclusively while building `mull_ir_frontend.so`.
    """
    _mull_exec_plugin(
        name = name + "_plugin",
        plugin = plugin,
        tags = ["manual"],
    )

    # --- Shared @llvm tools ---------------------------------------------------
    cc_tool(name = name + "_ar", src = "@llvm//tools:llvm-ar", tags = ["manual"])
    cc_tool(name = name + "_dwp", src = "@llvm//tools:llvm-dwp", tags = ["manual"])
    cc_tool(name = name + "_objcopy", src = "@llvm//tools:llvm-objcopy", tags = ["manual"])
    cc_tool(name = name + "_strip", src = "@llvm//tools:llvm-strip", tags = ["manual"])
    cc_tool(name = name + "_cov", src = "@llvm//tools:llvm-cov", tags = ["manual"])
    cc_tool(name = name + "_profdata", src = "@llvm//tools:llvm-profdata", tags = ["manual"])

    # --- Target toolchain: hermetic-llvm libc++/glibc + Mull cc_wrapper.sh ----
    builtin_res = platform_resource_dir("linux", "x86_64")

    merged_resource_directory(
        name = name + "_resource_directory",
        parent = builtin_res,
        srcs = ["@llvm//runtimes:resource_directory"],
        tags = ["manual"],
    )

    cc_args(
        name = name + "_res_compile_args",
        actions = ["@rules_cc//cc/toolchains/actions:source_compile_actions"],
        args = ["-resource-dir={directory}"],
        data = [builtin_res],
        format = {"directory": builtin_res},
        tags = ["manual"],
    )

    cc_args(
        name = name + "_res_link_args",
        actions = ["@rules_cc//cc/toolchains/actions:link_actions"],
        args = ["-resource-dir={directory}"],
        data = [":" + name + "_resource_directory"],
        format = {"directory": ":" + name + "_resource_directory"},
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_hermetic_clang",
        src = "@llvm//tools:clang",
        allowlist_include_directories = [builtin_res],
        capabilities = ["@rules_cc//cc/toolchains/capabilities:supports_pic"],
        data = [builtin_res],
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_clangxx_mull",
        src = ":cc_wrapper.sh",
        allowlist_include_directories = [builtin_res],
        capabilities = ["@rules_cc//cc/toolchains/capabilities:supports_pic"],
        data = [
            ":" + name + "_plugin",
            config,
            builtin_res,
            "@llvm//tools:clang++",
            "@mull_llvm//:bin/clang++",
        ],
        env = {
            "DEFAULT_CLANG": "{default_clang}",
            "MULL_CLANG": "{mull_clang}",
            "MULL_PLUGIN": "{plugin}",
        },
        format = {
            "default_clang": "@llvm//tools:clang++",
            "mull_clang": "@mull_llvm//:bin/clang++",
            "plugin": ":" + name + "_plugin",
        },
        tags = ["manual"],
    )

    cc_tool(
        name = name + "_hermetic_lld",
        src = "@llvm//tools:clang++",
        capabilities = ["@rules_cc//cc/toolchains/capabilities:supports_start_end_lib"],
        data = ["@llvm//tools:ld.lld"],
        tags = ["manual"],
    )

    cc_tool_map(
        name = name + "_tool_map",
        tags = ["manual"],
        tools = {
            "@rules_cc//cc/toolchains/actions:ar_actions": ":" + name + "_ar",
            "@rules_cc//cc/toolchains/actions:assembly_actions": ":" + name + "_hermetic_clang",
            "@rules_cc//cc/toolchains/actions:c_compile": ":" + name + "_hermetic_clang",
            "@rules_cc//cc/toolchains/actions:cpp_compile_actions": ":" + name + "_clangxx_mull",
            "@rules_cc//cc/toolchains/actions:dwp": ":" + name + "_dwp",
            "@rules_cc//cc/toolchains/actions:link_actions": ":" + name + "_hermetic_lld",
            "@rules_cc//cc/toolchains/actions:llvm_cov": ":" + name + "_cov",
            "@rules_cc//cc/toolchains/actions:llvm_profdata": ":" + name + "_profdata",
            "@rules_cc//cc/toolchains/actions:objc_compile": ":" + name + "_hermetic_clang",
            "@rules_cc//cc/toolchains/actions:objcopy_embed_data": ":" + name + "_objcopy",
            "@rules_cc//cc/toolchains/actions:strip": ":" + name + "_strip",
        },
    )

    cc_toolchain(
        name = name + "_cc",
        args = [
            "@llvm//toolchain:toolchain_args",
            ":" + name + "_res_compile_args",
            ":" + name + "_res_link_args",
        ],
        compiler = "clang",
        dynamic_runtime_lib = "@llvm//runtimes:dynamic_runtime_lib",
        enabled_features = [
            "@llvm//toolchain/features:static_link_cpp_runtimes",
            "@llvm//toolchain/features/runtime_library_search_directories:feature",
            "@llvm//toolchain/features:prefer_pic_for_opt_binaries",
            "@llvm//toolchain/features:sanitize_pwd",
            "@rules_cc//cc/toolchains/args/layering_check:module_maps",
            "@llvm//toolchain/features:module_map_home_cwd",
            "@llvm//toolchain/features:generate_submodules",
            "@llvm//toolchain/features:module_map_without_extern_module",
            "@llvm//toolchain/features:opt",
            "@llvm//toolchain/features:dbg",
            "@llvm//toolchain/features:archive_param_file",
            "@llvm//toolchain/features/legacy:all_legacy_builtin_features",
            "@llvm//toolchain/features/legacy:experimental_replace_legacy_action_config_features",
        ],
        known_features = [
            "@rules_cc//cc/toolchains/args/layering_check:layering_check",
            "@rules_cc//cc/toolchains/args/layering_check:use_module_maps",
            "@llvm//toolchain/features:static_link_cpp_runtimes",
            "@llvm//toolchain/features/runtime_library_search_directories:feature",
            "@llvm//toolchain/features:parse_headers",
            "@llvm//toolchain/features/header_modules:all_header_module_features",
            "@llvm//toolchain/features:external_include_paths",
            "@llvm//toolchain/features:generate_pdb_file",
            "@llvm//toolchain/features:fdo_optimize",
            "@rules_cc//cc/toolchains/args/thin_lto:feature",
            "@llvm//toolchain/features:thin_lto_linkstatic_tests_use_shared_nonlto_backends",
            "@llvm//toolchain/features:thin_lto_all_linkstatic_use_shared_nonlto_backends",
            "@llvm//toolchain/features:all_non_legacy_builtin_features",
            "@llvm//toolchain/features:compiler_policy_features",
            "@llvm//toolchain/features/legacy:all_legacy_builtin_features",
            "@llvm//toolchain/features/legacy:experimental_replace_legacy_action_config_features",
        ],
        module_map = platform_module_map("linux", "x86_64"),
        static_runtime_lib = "@llvm//runtimes:static_runtime_lib",
        supports_header_parsing = False,
        supports_param_files = True,
        tags = ["manual"],
        target_libc = "glibc",
        target_system_name = "x86_64-unknown-linux-gnu",
        tool_map = ":" + name + "_tool_map",
    )

    native.toolchain(
        name = name,
        exec_compatible_with = [
            "@platforms//cpu:x86_64",
            "@platforms//os:linux",
        ],
        tags = ["manual"],
        target_compatible_with = [
            "@platforms//cpu:x86_64",
            "@platforms//os:linux",
        ],
        target_settings = [
            enable_setting,
            "@llvm//toolchain:runtimes_all",
        ],
        toolchain = ":" + name + "_cc",
        toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",
    )

    # --- Plugin-build toolchain: libstdc++ ABI matching @mull_llvm clang++ ----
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
        name = name + "_lld_driver",
        src = "@mull_llvm//:bin/clang++",
        data = [
            "@llvm//tools:ld.lld",
            "@mull_llvm//:lib",
            "@mull_llvm//:resource_dir",
        ],
        tags = ["manual"],
    )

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

    cc_feature(
        name = name + "_external_include_paths",
        args = ["@rules_cc//cc/toolchains/args/external_include_paths"],
        feature_name = "external_include_paths",
        tags = ["manual"],
    )

    cc_tool_map(
        name = name + "_exec_tool_map",
        tags = ["manual"],
        tools = {
            "@rules_cc//cc/toolchains/actions:ar_actions": ":" + name + "_ar",
            "@rules_cc//cc/toolchains/actions:assembly_actions": ":" + name + "_clang",
            "@rules_cc//cc/toolchains/actions:c_compile": ":" + name + "_clang",
            "@rules_cc//cc/toolchains/actions:cpp_compile_actions": ":" + name + "_clangxx",
            "@rules_cc//cc/toolchains/actions:dwp": ":" + name + "_dwp",
            "@rules_cc//cc/toolchains/actions:link_actions": ":" + name + "_lld_driver",
            "@rules_cc//cc/toolchains/actions:llvm_cov": ":" + name + "_cov",
            "@rules_cc//cc/toolchains/actions:llvm_profdata": ":" + name + "_profdata",
            "@rules_cc//cc/toolchains/actions:objcopy_embed_data": ":" + name + "_objcopy",
            "@rules_cc//cc/toolchains/actions:strip": ":" + name + "_strip",
        },
    )

    cc_toolchain(
        name = name + "_exec_cc",
        args = [
            ":" + name + "_compile_args",
            ":" + name + "_link_args",
        ],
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
        tool_map = ":" + name + "_exec_tool_map",
    )

    native.toolchain(
        name = name + "_exec",
        exec_compatible_with = [
            "@platforms//cpu:x86_64",
            "@platforms//os:linux",
        ],
        tags = ["manual"],
        target_compatible_with = [
            "@platforms//cpu:x86_64",
            "@platforms//os:linux",
        ],
        target_settings = [plugin_build_setting],
        toolchain = ":" + name + "_exec_cc",
        toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",
    )
