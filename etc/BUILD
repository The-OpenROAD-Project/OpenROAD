load("@rules_python//python:defs.bzl", "py_library", "py_test")

package(features = ["layering_check"])

exports_files(
    [
        "whittle.py",
        "whittle_cleanup.tcl",
        "whittle_cut.tcl",
        "file_to_string.py",
    ],
    visibility = ["//visibility:public"],
)

exports_files(
    [
        "find_dup_ids.sh",
        "find_messages.py",
    ],
    visibility = ["//visibility:public"],
)

test_suite(
    name = "all_tests",
    tests = [
        ":bazel_cache_cred_helper_test",
        ":bazel_cache_summary_test",
        ":code_coverage_test",
        ":coverity_bazel_rules_test",
        ":file_to_string_test",
        ":find_messages_test",
        ":test_whittle",
        ":workflow_permissions_test",
    ],
)

py_test(
    name = "bazel_cache_cred_helper_test",
    size = "small",
    srcs = ["bazel_cache_cred_helper_test.py"],
    data = [
        "bazel-cache-cred-helper",
        "//:Dockerfile",
    ],
)

py_test(
    name = "bazel_cache_summary_test",
    size = "small",
    srcs = ["bazel_cache_summary_test.py"],
    data = ["bazel-cache-summary.py"],
)

py_test(
    name = "code_coverage_test",
    size = "small",
    srcs = [
        "code_coverage_test.py",
        "coverity_bazel_rules_test.py",
    ],
    data = [
        "CodeCoverage.sh",
        "coverity_bazel_rules.py",
    ],
    deps = [":coverity_bazel_rules"],
)

py_test(
    name = "coverity_bazel_rules_test",
    size = "small",
    srcs = ["coverity_bazel_rules_test.py"],
    deps = [":coverity_bazel_rules"],
)

py_library(
    name = "coverity_bazel_rules",
    srcs = ["coverity_bazel_rules.py"],
    imports = ["."],
)

py_test(
    name = "file_to_string_test",
    size = "small",
    srcs = ["file_to_string_test.py"],
    data = ["file_to_string.py"],
)

py_test(
    name = "find_messages_test",
    size = "small",
    srcs = ["find_messages_test.py"],
    data = ["find_messages.py"],
)

py_test(
    name = "workflow_permissions_test",
    size = "small",
    srcs = ["workflow_permissions_test.py"],
    data = ["//:github_workflows"],
    deps = ["@openroad-pip//pyyaml"],
)

py_test(
    name = "test_whittle",
    srcs = ["test_whittle.py"],
    deps = [":whittle_lib"],
)

py_library(
    name = "whittle_lib",
    srcs = ["whittle.py"],
    imports = ["."],
)
