load("@bazel_skylib//rules:build_test.bzl", "build_test")
load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_pkg//pkg:mappings.bzl", "pkg_files", "strip_prefix")
load("@rules_pkg//pkg:zip.bzl", "pkg_zip")
load("@rules_python//python:defs.bzl", "py_binary", "py_test")
load("@rules_python//python:pip.bzl", "compile_pip_requirements")
load("@rules_python//python/entry_points:py_console_script_binary.bzl", "py_console_script_binary")

package(features = ["layering_check"])

config_setting(
    name = "stamp",
    values = {"stamp": "1"},
    visibility = ["//visibility:public"],
)

cc_library(
    name = "openroad_version",
    srcs = ["version/version.cc"],
    hdrs = ["version/ord/Version.hh"],
    includes = ["version"],
    visibility = ["//:__pkg__"],
)

py_binary(
    name = "stamp_version",
    srcs = ["stamp_version.py"],
    visibility = ["//visibility:public"],
)

py_test(
    name = "stamp_version_test",
    size = "small",
    srcs = [
        "stamp_version.py",
        "stamp_version_test.py",
    ],
    imports = ["."],
)

# Verifies VersionSlot layout in version.cc matches stamp_version.py.
py_test(
    name = "stamp_version_binary_test",
    size = "small",
    srcs = ["stamp_version_binary_test.py"],
    args = [
        "$(rootpath :stamp_version)",
        "$(rootpath //:openroad_unstamped)",
    ] + select({
        "@platforms//os:macos": ["--codesign"],
        "//conditions:default": [],
    }),
    data = [
        ":stamp_version",
        "//:openroad_unstamped",
    ],
)

config_setting(
    name = "_macos_aarch64",
    constraint_values = [
        "@platforms//os:macos",
        "@platforms//cpu:aarch64",
    ],
)

# Execution-platform pandoc (macOS arm64 wheel ships x86_64; see MODULE.bazel).
filegroup(
    name = "pandoc",
    srcs = select({
        ":_macos_aarch64": ["@pandoc_macos_arm64//:pandoc"],
        "//conditions:default": ["@openroad-pip//pypandoc_binary:extracted_whl_files"],
    }),
    visibility = ["//visibility:public"],
)

py_binary(
    name = "manpages_impl",
    srcs = ["manpages_impl.py"],
    visibility = ["//visibility:public"],
)

exports_files(
    [
        "bzl_fmt_test.sh",
        "bzl_lint_test.sh",
        "bzl_tidy.sh",
        "cc_fmt_test.sh",
        "cc_ls_files.sh",
        "cc_tidy.sh",
        "fix_lint.sh",
        "git_ls_files.sh",
        "install.sh",
        "ok_files_test.sh",
        "py_fmt_test.sh",
        "python_extension.lds",
        "py_tidy.sh",
        "tcl_fmt_test.sh",
        "tcl_lint_test.sh",
        "tcl_tidy.sh",
        "yaml_fmt_test.sh",
        "yaml_tidy.sh",
    ],
    visibility = ["//visibility:public"],
)

py_console_script_binary(
    name = "tclint",
    pkg = "@openroad-pip//tclint",
    visibility = ["//visibility:public"],
)

py_console_script_binary(
    name = "clang-format",
    pkg = "@openroad-pip//clang_format",
    script = "clang-format",
    visibility = ["//visibility:public"],
)

py_console_script_binary(
    name = "tclfmt",
    pkg = "@openroad-pip//tclint",
    visibility = ["//visibility:public"],
)

py_console_script_binary(
    name = "yamlfix",
    pkg = "@openroad-pip//yamlfix",
    visibility = ["//visibility:public"],
)

py_console_script_binary(
    name = "black",
    pkg = "@openroad-black-pip//black",
    visibility = ["//visibility:public"],
)

compile_pip_requirements(
    name = "requirements",
    src = "requirements.in",
    python_version = "3.13",
    requirements_txt = "requirements_lock_3_13.txt",
)

compile_pip_requirements(
    name = "requirements_black",
    src = "requirements_black.in",
    python_version = "3.13",
    requirements_txt = "requirements_black_lock_3_13.txt",
)

py_binary(
    name = "bump_python_requirements",
    srcs = ["bump_python_requirements.py"],
)

py_test(
    name = "bump_python_requirements_test",
    size = "small",
    srcs = [
        "bump_python_requirements.py",
        "bump_python_requirements_test.py",
    ],
    imports = ["."],
)

pkg_files(
    name = "tcl_core_files",
    srcs = ["@tcl_lang//:tcl_core"],
    strip_prefix = strip_prefix.from_root(),
)

# Embedded in Tcl 9 via //zipfs:/.
pkg_zip(
    name = "tcl_resources_zip",
    srcs = [
        ":tcl_core_files",
    ],
)

genrule(
    name = "tcl_resources_zip_data_h",
    srcs = [":tcl_resources_zip"],
    outs = ["tcl_resources_zip_data.h"],
    cmd = "$(location :embed) kTclResourceZip $< $@",
    tools = [":embed"],
)

cc_binary(
    name = "embed",
    srcs = ["embed.cc"],
)

cc_library(
    name = "tcl_library_init",
    srcs = [
        "tcl_library_init.cc",
        "tcl_resources_zip_data.h",
    ],
    hdrs = ["tcl_library_init.h"],
    visibility = ["//visibility:public"],
    deps = ["@tcl_lang//:tcl"],
)

build_test(
    name = "sta_tcl_encode_test",
    targets = ["//openroad/sta:StaTclInitVar"],
)
