# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2022-2025, The OpenROAD Authors

load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("@rules_python//python:defs.bzl", "py_test")
load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")
load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")
load("//bazel/gpu:defs.bzl", "GPU_ENV_OFF", "GPU_ONLY")
load("//bazel/kokkos:defs.bzl", "kokkos_backend_tests")
load("//test:regression.bzl", "regression_test")

package(features = ["layering_check"])

COMPULSORY_TESTS = [
    "logger_max_messages",
    "logger_redirection",
    "logger_redirection_nonewline",
    "tee",
    "tee_fails",
    "test_error",
    "test_info",
    "test_metrics",
    "test_suppress_message",
]

EXCEPTION_TESTS = [
    "test_error_exception",
]

PASSFAIL_TESTS = [
]

ALL_TESTS = COMPULSORY_TESTS + PASSFAIL_TESTS + EXCEPTION_TESTS

filegroup(
    name = "regression_resources",
    # Dependencies could be specified more narrowly per test case,
    # but at least it is not a glob of everything and there are
    # per test glob patterns below.
    srcs = [
        "helpers.tcl",
        "logger_redirection_1.rptok",
        "logger_redirection_2.rptok",
        "logger_redirection_3.rptok",
        "logger_redirection_4.rptok",
        "logger_redirection_nonewline_1.rptok",
        "logger_redirection_nonewline_2.rptok",
        "metrics.jsonok",
        "tee_1.rptok",
        "tee_2.rptok",
        "tee_3.rptok",
        "tee_4.rptok",
        "tee_5.rptok",
        "tee_6.rptok",
        "tee_7.rptok",
        "tee_8.rptok",
    ],
)

[
    filegroup(
        name = test_name + "_resources",
        srcs = [":regression_resources"] + glob(
            [
                test_name + ".*",
            ],
        ),
    )
    for test_name in ALL_TESTS
]

[
    regression_test(
        name = test_name,
        check_passfail = True if test_name in PASSFAIL_TESTS else False,
        data = [":" + test_name + "_resources"],
        expected_exit_code = 1 if test_name in EXCEPTION_TESTS else 0,
        tags = [] if test_name in COMPULSORY_TESTS else ["manual"],
        visibility = ["//visibility:public"],
    )
    for test_name in ALL_TESTS
]

test_suite(
    name = "cpp_tests",
    tests = [
        ":TestAlgorithms",
        ":TestCFileUtils",
        ":TestCpuTopology",
        ":TestCsvParser",
        ":TestGpuRuntime",
        ":TestKokkosRuntime",
        ":TestKokkosRuntimeEnvOverride",
        ":TestKokkosRuntimeInvalidEnvEmpty",
        ":TestKokkosRuntimeInvalidEnvOverflow",
        ":TestKokkosRuntimeInvalidEnvTrailing",
        ":TestKokkosRuntimeKokkosEnvClamped",
        ":TestKokkosRuntimeOmpEnvClamped",
        ":TestKokkosRuntimeOmpEnvCommaList",
        ":TestKokkosRuntimeOmpEnvOverride",
        ":TestKokkosRuntimeThreadLimit",
        ":TestMetrics",
        ":TestRandomBytes",
        ":TestStackTrace",
        ":TestSuppressStdout",
    ],
)

cc_test(
    name = "utl_cfile_unittest",
    srcs = ["cpp/TestCFileUtils.cpp"],
    deps = [
        "//openroad/utl",
        "@boost.asio",
        "@boost.beast",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestCFileUtils",
    srcs = ["cpp/TestCFileUtils.cpp"],
    deps = [
        "//openroad/utl",
        "@boost.asio",
        "@boost.beast",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestMetrics",
    srcs = [
        "cpp/TestMetrics.cpp",
    ],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestCsvParser",
    srcs = ["cpp/TestCsvParser.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestGpuRuntime",
    srcs = ["cpp/TestGpuRuntime.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

KOKKOS_OPENMP_ONLY = select({
    "@kokkos//:openmp": [],
    "//conditions:default": ["@platforms//:incompatible"],
})

KOKKOS_BACKEND_DEFINES = select({
    "@kokkos//:openmp": ["UTL_TEST_KOKKOS_OPENMP"],
    "@kokkos//:threads": ["UTL_TEST_KOKKOS_THREADS"],
    "//conditions:default": [],
})

KOKKOS_RUNTIME_TESTS = [
    ("TestKokkosRuntime", {}, []),
    (
        "TestKokkosRuntimeEnvOverride",
        {"KOKKOS_NUM_THREADS": "1"},
        [],
    ),
    (
        "TestKokkosRuntimeInvalidEnvEmpty",
        {"KOKKOS_NUM_THREADS": ""},
        [],
    ),
    (
        "TestKokkosRuntimeInvalidEnvTrailing",
        {
            "KOKKOS_NUM_THREADS": "4x",
            "OMP_THREAD_LIMIT": "1",
        },
        [],
    ),
    (
        "TestKokkosRuntimeInvalidEnvOverflow",
        {"KOKKOS_NUM_THREADS": "999999999999"},
        [],
    ),
    (
        "TestKokkosRuntimeThreadLimit",
        {"OMP_THREAD_LIMIT": "1"},
        KOKKOS_OPENMP_ONLY,
    ),
    (
        "TestKokkosRuntimeKokkosEnvClamped",
        {
            "KOKKOS_NUM_THREADS": "4",
            "OMP_THREAD_LIMIT": "1",
        },
        KOKKOS_OPENMP_ONLY,
    ),
    (
        "TestKokkosRuntimeOmpEnvOverride",
        {"OMP_NUM_THREADS": "1"},
        KOKKOS_OPENMP_ONLY,
    ),
    (
        "TestKokkosRuntimeOmpEnvCommaList",
        {"OMP_NUM_THREADS": "1,2"},
        KOKKOS_OPENMP_ONLY,
    ),
    (
        "TestKokkosRuntimeOmpEnvClamped",
        {
            "OMP_NUM_THREADS": "4",
            "OMP_THREAD_LIMIT": "1",
        },
        KOKKOS_OPENMP_ONLY,
    ),
]

[
    cc_test(
        name = name,
        srcs = ["cpp/TestKokkosRuntime.cpp"],
        defines = KOKKOS_BACKEND_DEFINES,
        env = GPU_ENV_OFF | extra_env,
        target_compatible_with = compat,
        deps = [
            "//openroad/utl",
            "//openroad/utl:kokkos_runtime",
            "@googletest//:gtest",
            "@googletest//:gtest_main",
        ],
    )
    for name, extra_env, compat in KOKKOS_RUNTIME_TESTS
]

kokkos_backend_tests(
    tags = ["kokkos_backend"],
    tests = [
        ":TestKokkosRuntime",
    ],
)

cc_test(
    name = "TestKokkosRuntimeGpu",
    srcs = ["cpp/TestKokkosRuntime.cpp"],
    defines = KOKKOS_BACKEND_DEFINES,
    env = {"ENABLE_GPU": "1"},
    local_defines = ["ENABLE_GPU"],
    tags = ["gpu"],
    target_compatible_with = GPU_ONLY,
    deps = [
        "//openroad/utl",
        "//openroad/utl:kokkos_runtime",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestAlgorithms",
    srcs = [
        "cpp/TestAlgorithms.cpp",
    ],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestSuppressStdout",
    srcs = ["cpp/TestSuppressStdout.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestServiceRegistry",
    srcs = ["cpp/TestServiceRegistry.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

man_tcl_check_test(
    name = "utl_man_tcl_check",
    module = "utl",
)

readme_msgs_check_test(
    name = "utl_readme_msgs_check",
    data = [
        "//openroad/utl:doc_files",
        "//openroad/utl:messages_txt",
    ],
    visibility = ["//visibility:public"],
)

cc_test(
    name = "TestCpuTopology",
    srcs = ["cpp/TestCpuTopology.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestRandomBytes",
    srcs = ["cpp/TestRandomBytes.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestStackTrace",
    srcs = ["cpp/TestStackTrace.cpp"],
    deps = [
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_binary(
    name = "libcxx_hardening_probe",
    srcs = ["cpp/libcxx_hardening_probe.cpp"],
    deps = [
        "//:libcxx_abort",
        "//:ord",
        "//openroad/utl",
    ],
)

py_test(
    name = "libcxx_hardening_test",
    srcs = ["libcxx_hardening_test.py"],
    args = ["$(location :libcxx_hardening_probe)"],
    data = [":libcxx_hardening_probe"],
)
