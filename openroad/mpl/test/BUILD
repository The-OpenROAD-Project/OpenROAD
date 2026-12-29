# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2022-2025, The OpenROAD Authors

load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")
load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")
load("//test:regression.bzl", "regression_test")

package(features = ["layering_check"])

COMPULSORY_TESTS = [
    "boundary_push1",
    "centralization1",
    "clocked_macro",
    "fence_too_small",
    "fixed_cell_in_macro_placement_area",
    "fixed_covers",
    "fixed_ios1",
    "fixed_macros1",
    "fixed_macros2",
    "guides1",
    "guides2",
    "halos1",
    "halos2",
    "halos3",
    "halos4",
    "io_constraints1",
    "io_constraints10",
    "io_constraints2",
    "io_constraints3",
    "io_constraints4",
    "io_constraints5",
    "io_constraints6",
    "io_constraints7",
    "io_constraints8",
    "io_constraints9",
    "io_pads1",
    "keep_clustering_data1",
    "keep_clustering_data2",
    "macro_only",
    "macros_without_pins1",
    "min_channel_too_large",
    "mixed_ios1",
    "no_unfixed_macros",
    "no_unfixed_macros_and_fixed_cells",
    "orientation_improve1",
    "orientation_improve2",
    "orientation_improve3",
    "partition_macros",
    "partition_std_cells",
    "partition_std_cells_and_macros",
    "pin_aware_channels_fit",
    "place_macro_already_placed_overlap",
    "place_macro_right_angle_rotation",
    "place_macro_snap_to_site_grid",
    "placement_blockages1",
    "rerun1",
    "snap_to_site_grid",
    "target_utilization_out_of_range",
    "unfixed_cells_dont_fit_in_core",
    "virtual_utilization_above_one",
    "virtual_utilization_warning",
    "write_macro_placement",
]

ALL_TESTS = COMPULSORY_TESTS

PASSFAIL_TESTS = [
    "rerun1",
]

filegroup(
    name = "regression_resources",
    srcs = [
        "Nangate45/Nangate45.lef",
        "Nangate45/Nangate45_tech.lef",
        "helpers.tcl",
    ],
)

[
    filegroup(
        name = test_name + "_resources",
        srcs = [":regression_resources"] + glob(
            [
                test_name + ".*",
            ] + {
                "boundary_push1": [
                    "testcases/boundary_push1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "centralization1": [
                    "testcases/centralization1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "clocked_macro": [
                    "testcases/clocked_macro.def",
                    "testcases/clocked_macro.lef",
                    "testcases/clocked_macro.lib",
                    "testcases/clocked_macro.v",
                ],
                "fence_too_small": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                ],
                "fixed_cell_in_macro_placement_area": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                ],
                "fixed_covers": [
                    "Nangate45_io/dummy_pads.lef",
                    "testcases/fixed_macros1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "fixed_ios1": [
                    "Nangate45/Nangate45_fast.lib",
                    "testcases/fixed_ios1.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "fixed_macros1": [
                    "testcases/fixed_macros1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "fixed_macros2": [
                    "testcases/fixed_macros2.def",
                    "testcases/orientation_improve1.lef",
                ],
                "guides1": [
                    "testcases/guides1.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "guides2": [
                    "testcases/macro_only.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                    "testcases/macro_only.v",
                ],
                "halos1": [
                    "testcases/halos1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "halos2": [
                    "testcases/halos1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "halos3": [
                    "testcases/halo3.def",
                    "testcases/orientation_improve1.lef",
                ],
                "halos4": [
                    "testcases/halos1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "io_constraints1": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_constraints10": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_constraints2": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_constraints3": [
                    "testcases/io_constraints3.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_constraints4": [
                    "testcases/io_constraints4.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_constraints5": [
                    "testcases/io_constraints4.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_constraints6": [
                    "Nangate45/Nangate45_fast.lib",
                    "testcases/io_constraints6.def",
                    "testcases/macro_only.lef",
                ],
                "io_constraints7": [
                    "Nangate45/Nangate45_fast.lib",
                    "testcases/io_constraints6.def",
                    "testcases/macro_only.lef",
                ],
                "io_constraints8": [
                    "Nangate45/Nangate45_fast.lib",
                    "testcases/io_constraints6.def",
                    "testcases/macro_only.lef",
                ],
                "io_constraints9": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                ],
                "io_pads1": [
                    "Nangate45_io/dummy_pads.lef",
                    "testcases/io_pads1.def",
                    "testcases/macro_only.lef",
                ],
                "keep_clustering_data1": [
                    "Nangate45/Nangate45_fast.lib",
                    "testcases/io_constraints6.def",
                    "testcases/macro_only.lef",
                ],
                "keep_clustering_data2": [
                    "testcases/keep_clustering_data2.v",
                    "testcases/macro_only.lef",
                ],
                "macro_only": [
                    "testcases/macro_only.def",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                    "testcases/macro_only.v",
                ],
                "macros_without_pins1": [
                    "Nangate45_io/dummy_pads.lef",
                    "testcases/macros_without_pins1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "min_channel_too_large": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                ],
                "mixed_ios1": [
                    "Nangate45/Nangate45_fast.lib",
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                    "testcases/mixed_ios1.def",
                ],
                "no_unfixed_macros": [
                    "testcases/macro_only.lef",
                    "testcases/macro_only.lib",
                    "testcases/macro_only.v",
                    "testcases/no_unfixed_macros.def",
                ],
                "no_unfixed_macros_and_fixed_cells": [
                    "testcases/macro_only.lef",
                    "testcases/no_unfixed_macros.def",
                ],
                "orientation_improve1": [
                    "testcases/orientation_improve1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "orientation_improve2": [
                    "testcases/orientation_improve1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "orientation_improve3": [
                    "testcases/orientation_improve1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "partition_macros": [
                    "testcases/macro_only.lef",
                    "testcases/partition_macros.v",
                ],
                "partition_std_cells": [
                    "testcases/macro_only.lef",
                    "testcases/partition_std_cells.v",
                ],
                "partition_std_cells_and_macros": [
                    "testcases/macro_only.lef",
                    "testcases/partition_std_cells_and_macros.v",
                ],
                "pin_aware_channels_fit": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                ],
                "place_macro_already_placed_overlap": [
                    "testcases/place_macro_already_placed_overlap.def",
                    "testcases/macro_only.lef",
                ],
                "place_macro_right_angle_rotation": [
                    "testcases/place_macro_right_angle_rotation.def",
                    "testcases/place_macro_right_angle_rotation.lef",
                ],
                "place_macro_snap_to_site_grid": [
                    "testcases/macros_without_pins1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "placement_blockages1": [
                    "testcases/macro_only.lef",
                    "testcases/placement_blockages1.def",
                ],
                "rerun1": [
                    "testcases/fixed_macros1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "snap_to_site_grid": [
                    "testcases/macros_without_pins1.def",
                    "testcases/orientation_improve1.lef",
                ],
                "target_utilization_out_of_range": [
                    "testcases/io_constraints1.def",
                    "testcases/macro_only.lef",
                ],
                "unfixed_cells_dont_fit_in_core": [
                    "testcases/macro_only.lef",
                    "testcases/unfixed_cells_dont_fit_in_core.def",
                ],
                "virtual_utilization_above_one": [
                    "testcases/io_constraints4.def",
                    "testcases/macro_only.lef",
                ],
                "virtual_utilization_warning": [
                    "testcases/io_constraints4.def",
                    "testcases/macro_only.lef",
                ],
                "write_macro_placement": [
                    "testcases/io_constraints1.def",
                    "testcases/orientation_improve1.lef",
                ],
            }.get(test_name, []),
        ),
    )
    for test_name in ALL_TESTS
]

[
    regression_test(
        name = test_name,
        check_log = test_name not in PASSFAIL_TESTS,
        check_passfail = test_name in PASSFAIL_TESTS,
        data = [":" + test_name + "_resources"],
        tags = [] if test_name in COMPULSORY_TESTS else ["manual"],
        visibility = ["//visibility:public"],
    )
    for test_name in ALL_TESTS
]

cc_test(
    name = "mpl_snapper_unittest",
    srcs = [
        "cpp/MplTest.h",
        "cpp/TestSnapper.cpp",
    ],
    deps = [
        "//openroad/mpl:snapper",
        "//openroad/odb/src/db",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "mpl_block_macro_channels_unittest",
    srcs = [
        "cpp/MplTest.h",
        "cpp/TestBlockMacroChannels.cpp",
    ],
    deps = [
        "//openroad/mpl",
        "//openroad/mpl:model",
        "//openroad/odb/src/db",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "mpl_global_fence_unittest",
    srcs = [
        "cpp/MplTest.h",
        "cpp/TestGlobalFence.cpp",
    ],
    deps = [
        "//openroad/mpl",
        "//openroad/odb/src/db",
        "//openroad/tst",
        "//openroad/tst:db_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "mpl_place_macro_unittest",
    srcs = [
        "cpp/MplTest.h",
        "cpp/TestPlaceMacro.cpp",
    ],
    deps = [
        "//openroad/mpl",
        "//openroad/odb/src/db",
        "//openroad/tst",
        "//openroad/tst:db_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "mpl_pusher_unittest",
    srcs = [
        "cpp/MplTest.h",
        "cpp/TestPusher.cpp",
    ],
    deps = [
        "//openroad/mpl:model",
        "//openroad/mpl:pusher",
        "//openroad/odb/src/db",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "mpl_sa_core_penalties_unittest",
    srcs = [
        "cpp/MplTest.h",
        "cpp/TestSACorePenalties.cpp",
    ],
    deps = [
        "//openroad/mpl:model",
        "//openroad/mpl:mpl_impl",
        "//openroad/odb/src/db",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

man_tcl_check_test(
    name = "mpl_man_tcl_check",
    module = "mpl",
)

readme_msgs_check_test(
    name = "mpl_readme_msgs_check",
    data = [
        "//openroad/mpl:doc_files",
        "//openroad/mpl:messages_txt",
    ],
    visibility = ["//visibility:public"],
)
