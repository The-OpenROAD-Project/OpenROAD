# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2025, The OpenROAD Authors

load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("@rules_python//python:defs.bzl", "py_test")
load("//test:regression.bzl", "regression_test")
load("//test:regression_coverage_test.bzl", "regression_coverage_test")
load("//test:tsan_cc_test.bzl", "tsan_cc_test")

package(features = ["layering_check"])

cc_test(
    name = "TestWriteDb",
    srcs = ["TestWriteDb.cpp"],
    deps = [
        "//:openroad_lib",
        "//:ord",
        "@googletest//:gtest",
    ],
)

tsan_cc_test(
    name = "parallel_pd_flow_test",
    size = "large",
    srcs = ["parallel_pd_flow_test.cc"],
    # No gtest_main: ABC (linked via :openroad_lib) ships its own main() that
    # wins over gtest_main; parallel_pd_flow_test.cc defines its own.
    data = [
        "gcd_sky130hd.v",
        "sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib",
        "sky130hd/sky130_fd_sc_hd_merged.lef",
        "sky130hd/sky130hd.rcx_rules",
        "sky130hd/sky130hd.tlef",
        "sky130hd/sky130hd_std_cell.lef",
        "sky130hd/sky130hd_tt.lib",
        "//openroad/fin/test:fill.json",
    ],
    tags = [
        "cpu:4",
        "nobuilder",
        "norapid",
        "notap",
    ],
    deps = [
        "//:openroad_lib",
        "//:ord",
        "//openroad/ant",
        "//openroad/cts",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/drt",
        "//openroad/est",
        "//openroad/fin",
        "//openroad/gpl",
        "//openroad/grt",
        "//openroad/ifp",
        "//openroad/odb/src/db",
        "//openroad/pdn",
        "//openroad/ppl",
        "//openroad/rcx",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/tap",
        "@googletest//:gtest",
    ],
)

# --- Downstream API surface tests ---
# Verify visibility labels and dev_dependency markers by inspecting
# BUILD.bazel and MODULE.bazel directly. Instant, no downstream workspace.

py_test(
    name = "openroad_public_test",
    srcs = ["check_visibility.py"],
    args = [
        "--build-file=$(location //:BUILD.bazel)",
        "--rule-type=stamped_binary",
        "--target=openroad",
        "--expect=public",
    ],
    data = ["//:BUILD.bazel"],
    main = "check_visibility.py",
)

py_test(
    name = "openroad_py_public_test",
    srcs = ["check_visibility.py"],
    args = [
        "--build-file=$(location //:BUILD.bazel)",
        "--rule-type=py_library",
        "--target=openroad_py",
        "--expect=public",
    ],
    data = ["//:BUILD.bazel"],
    main = "check_visibility.py",
)

py_test(
    name = "openroad_lib_restricted_test",
    srcs = ["check_visibility.py"],
    args = [
        "--build-file=$(location //:BUILD.bazel)",
        "--rule-type=cc_library",
        "--target=openroad_lib",
        "--expect=not_public",
    ],
    data = ["//:BUILD.bazel"],
    main = "check_visibility.py",
)

regression_coverage_test(name = "regression_coverage_test")

exports_files(
    [
        "bazel_test.sh",
        "regression_test.sh",
    ],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "nangate45_data",
    srcs = [
        "Nangate45/Nangate45.lef",
        "Nangate45/Nangate45_lvt.lef",
        "Nangate45/Nangate45_lvt.lib",
        "Nangate45/Nangate45_typ.lib",
        "Nangate45/fakeram45_64x7.lef",
        "Nangate45/fakeram45_64x7.lib",
    ],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "sky130hd_data",
    srcs = [
        "sky130hd/sky130_fd_sc_hd_merged.lef",
        "sky130hd/sky130hd.tlef",
        "sky130hd/sky130hd_std_cell.lef",
    ],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "ihp-sg13g2_data",
    srcs = [
        "ihp-sg13g2/IOLib.lef",
        "ihp-sg13g2/IOLib_dummy.lib",
        "ihp-sg13g2/setRC.tcl",
        "ihp-sg13g2/sg13g2_stdcell.lef",
        "ihp-sg13g2/sg13g2_stdcell_typ_1p20V_25C.lib",
        "ihp-sg13g2/sg13g2_stdcell_typ_1p50V_25C.lib",
        "ihp-sg13g2/sg13g2_tech.lef",
    ],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "asap7_data",
    srcs = [
        "asap7/asap7.tracks.tcl",
        "asap7/asap7_tech_1x_201209.lef",
        "asap7/asap7sc7p5t_28_R_1x_220121a.lef",
    ],
    visibility = ["//visibility:public"],
)

# asap7's NLDM liberty, for the cells' functions: the ram module's asap7
# tests find their cells by them.
filegroup(
    name = "asap7_nldm_data",
    srcs = [
        "asap7/asap7sc7p5t_AO_RVT_FF_nldm_211120.lib.gz",
        "asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz",
        "asap7/asap7sc7p5t_OA_RVT_FF_nldm_211120.lib.gz",
        "asap7/asap7sc7p5t_SEQ_RVT_FF_nldm_220123.lib",
        "asap7/asap7sc7p5t_SIMPLE_RVT_FF_nldm_211120.lib.gz",
    ],
    visibility = ["//visibility:public"],
)

# CCS (current source model) liberty. Required by delay calculators that need
# output current waveforms, e.g. prima; the asap7 libs above are NLDM only.
# Holds four cells: AND2x2, BUFx2, DFFHQx4, INVx2.
filegroup(
    name = "asap7_ccs_data",
    srcs = ["asap7/asap7_small_ccs.lib.gz"],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "regression_resources",
    # TODO Refine glob later.
    #
    # This is a very broad glob, but most of the data in size
    # comes from .lib files and we can't know which pdk files
    # to include for a test given the name only.
    srcs = glob(["**/*"]),
    visibility = ["//visibility:public"],
)

PASSFAIL_TESTS = [
    "cmd_file_error",
    "commands_without_load",
    "db_option_quoting",
    "init_file_error",
    "upf_aes",
    "est_placement_threads",
]

COMPULSORY_TESTS = [
    "error1",
    "flow_metrics_check",
    "get_core_die_areas",
    "ord_tclsh_completion",
    "place_inst",
    "report_fmax_metric_virtual_clock",
    "upf_test",
    "write_db",
] + PASSFAIL_TESTS

PYTHON_TESTS = [
    "timing_api",
    "timing_api_2",
    "timing_api_3",
    "timing_api_4",
    "two_designs",
]

# The local Bazel OpenROAD workflow for a quick smoketest
# is to run, in the relevant folder:
#
# "bazelisk test -c opt ..."
#
# By marking the tests tags=["manual"],
# the tests are available, but have to be invoked
# explicitly giving CI control over when they are executed,
# which can be useful because the tests are long running.
#
# TODO: Create golden ok files for these tests.
BIG_TESTS = [
    "aes_sky130hd",
    "aes_sky130hs",
    "gcd_sky130hd_fast_slow",
    "gcd_sky130hd",
    "gcd_sky130hs",
    "gcd_asap7",
    "aes_asap7",
    "ibex_sky130hd",
    "ibex_sky130hd_hier",
    "ibex_sky130hs",
    "jpeg_sky130hd",
    "jpeg_sky130hs",
    "aes_nangate45",
    "gcd_nangate45",
    "tinyRocket_nangate45",
]

# BIG_TESTS produce no golden log, so their QoR is what there is to check, and
# every one of them is metric checked. A new design has to save a
# <design>.metrics_limits file; without one the check fails with "missing metrics
# limits file" rather than quietly running the flow and asserting nothing.
#
[
    regression_test(
        name = test_name,
        size = "enormous" if test_name in BIG_TESTS else "medium",
        check_log = False if test_name in PASSFAIL_TESTS + BIG_TESTS else True,
        check_metrics = True if test_name in BIG_TESTS else False,
        check_passfail = True if test_name in PASSFAIL_TESTS else False,
        data = ["//openroad/odb/test:design_odb_data"] if test_name == "two_designs" else [],
        tags = ["manual"] if test_name in BIG_TESTS else [],
    )
    for test_name in COMPULSORY_TESTS + PYTHON_TESTS + BIG_TESTS
]

py_test(
    name = "timing_report_api_test",
    size = "medium",
    srcs = ["timing_report_api.py"],
    data = [":regression_resources"],
    main = "timing_report_api.py",
    deps = ["//python/openroad:openroadpy"],
)

# These tests take a long time, make them easy to explicitly invoke
test_suite(
    name = "flow_tests",
    tags = ["manual"],
    tests = [test_name + "-tcl_test" for test_name in BIG_TESTS],
)
