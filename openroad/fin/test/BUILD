load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")

# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2022-2025, The OpenROAD Authors
load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")
load("//test:regression.bzl", "regression_test")

package(features = ["layering_check"])

COMPULSORY_TESTS = [
    "gcd_fill",
]

PASSFAIL_TESTS = [
    "continuous_density_check",
    "discrete_density_check",
    "density_fill_obstruction",
]

MANUAL_TESTS = [
    "density_fill_obstruction",
]

GCD_LP_TESTS = [
    "gcd_lp_min_fill",
    "gcd_lp_min_var",
]

GCD_DENSITY_TESTS = [
    "gcd_continuous_density_check",
    "gcd_discrete_density_check",
]

ALL_TESTS = COMPULSORY_TESTS + PASSFAIL_TESTS + GCD_LP_TESTS + GCD_DENSITY_TESTS

filegroup(
    name = "regression_resources",
    # Dependencies could be specified more narrowly per test case,
    # but at least it is not a glob of everything and there are
    # per test glob patterns below.
    srcs = [
        "fill.json",
        "gcd_prefill.def",
        "helpers.tcl",
        "sky130hd/sky130_fd_sc_hd__ff_n40C_1v95.lib",
        "sky130hd/sky130_fd_sc_hd__ss_n40C_1v40.lib",
        "sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib",
        "sky130hd/sky130_fd_sc_hd_merged.lef",
        "sky130hd/sky130hd.pdn.tcl",
        "sky130hd/sky130hd.rc",
        "sky130hd/sky130hd.rcx_rules",
        "sky130hd/sky130hd.tlef",
        "sky130hd/sky130hd.tracks",
        "sky130hd/sky130hd.vars",
        "sky130hd/sky130hd_multi_patterned.tlef",
        "sky130hd/sky130hd_std_cell.lef",
        "sky130hd/sky130hd_std_cell_vt.lef",
        "sky130hd/sky130hd_tt.lib",
        "sky130hd/sky130hd_vt.tlef",
        "sky130hd/work_around_yosys/formal_pdk.v",
    ],
)

[
    filegroup(
        name = test_name + "_resources",
        srcs = [":regression_resources"] + (
            ["gcd_lp_min_fill.defok"] if test_name in GCD_DENSITY_TESTS else []
        ) + glob(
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
        check_log = test_name in COMPULSORY_TESTS + GCD_DENSITY_TESTS,
        check_passfail = test_name not in COMPULSORY_TESTS + GCD_DENSITY_TESTS,
        data = [":" + test_name + "_resources"],
        tags = ["manual"] if test_name in MANUAL_TESTS else [],
        visibility = ["//visibility:public"],
    )
    for test_name in ALL_TESTS
]

man_tcl_check_test(
    name = "fin_man_tcl_check",
    module = "fin",
)

readme_msgs_check_test(
    name = "fin_readme_msgs_check",
    data = [
        "//openroad/fin:doc_files",
        "//openroad/fin:messages_txt",
    ],
    visibility = ["//visibility:public"],
)

cc_test(
    name = "fill_grid_test",
    size = "small",
    srcs = ["FillGridTest.cpp"],
    deps = [
        "//openroad/fin",
        "//openroad/fin:fin_internal",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.polygon",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

filegroup(
    name = "asap7_benchmark_scripts",
    testonly = True,
    srcs = [
        "aes_cipher_top_asap7_density_fill.tcl",
        "aes_cipher_top_asap7_lp_fill_min_fill.tcl",
        "aes_cipher_top_asap7_lp_fill_min_var.tcl",
        "asap7_fill.json",
        "asap7_read_lefs.tcl",
        "jpeg_encoder_asap7_density_fill.tcl",
        "jpeg_encoder_asap7_lp_fill_min_fill.tcl",
        "jpeg_encoder_asap7_lp_fill_min_var.tcl",
        "tpu_asap7_density_fill.tcl",
        "tpu_asap7_lp_fill_min_fill.tcl",
        "tpu_asap7_lp_fill_min_var.tcl",
    ],
)
