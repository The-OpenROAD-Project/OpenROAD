load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")
load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")
load("//test:regression.bzl", "regression_test")

package(features = ["layering_check"])

exports_files(
    ["upper_layer_net.def"],
    visibility = ["//openroad/dbSta/test:__pkg__"],
)

TESTS = [
    "bus_route",
    "check_antennas_cugr",
    "clock_route",
    "clock_route_cugr",
    "clock_route_cugr2",
    "clock_route_alpha",
    "clock_route_error1",
    "clock_route_error2",
    "colocated_pins",
    "congestion1",
    "congestion2",
    "congestion3",
    "congestion4",
    "congestion5",
    "congestion6",
    "congestion7",
    "critical_nets_percentage",
    "critical_nets_percentage_cugr",
    "cugr_adjustment1",
    "cugr_adjustment2",
    "cugr_adjustment3",
    "cugr_colocated_pins",
    "cugr_detour_limit",
    "cugr_rrr_accept_stop",
    "cugr_via_demand_disabled",
    "est_rc1",
    "est_rc2",
    "est_rc3",
    "est_rc4",
    "est_rc_cugr1",
    "est_rc_spef_pin_cap",
    "estimate_path_resistance",
    "gcd",
    "gcd_cugr",
    "gcd_flute",
    "global_route_above_max_layer_cugr",
    "global_route_rerun_cugr",
    "increase_capacity1",
    "incremental_deleted_net",
    "incremental_end_without_start",
    "incremental_from_odb",
    "incremental_repair_cugr",
    "incremental_update_net",
    "infinite_cap",
    "inst_pin_out_of_die",
    "invalid_pin_placement",
    "invalid_routing_layer",
    "macro_obs_not_aligned",
    "modeling_instance_obs",
    "multiple_calls",
    "ndr_1w_3s",
    "ndr_1w_3s_cugr",
    "ndr_2w_3s",
    "ndr_2w_3s_cugr",
    "ndr_multi_cugr",
    "ndr_rrr_cugr",
    "ndr_upper_layers_cugr",
    "no_tracks",
    "obs_out_of_die",
    "obstruction",
    "overlapping_edges",
    "pad_pin_edge",
    "pad_pin_edge_cugr",
    "pad_pin_edge_drt",
    "pad_pin_edge_odb_roundtrip",
    "pad_pin_edge_restore_cugr",
    "pd1",
    "pd2",
    "pd3",
    "pd4",
    "pin_access1",
    "pin_access1_cugr",
    "pin_access2",
    "pin_access2_cugr",
    "pin_access_fallback_cugr",
    "pin_access_failed_incremental",
    "pin_edge",
    "pin_track_not_aligned",
    "pre_routed1",
    "read_segments1",
    "read_segments2",
    "read_segments3",
    "read_segments4",
    "read_segments_error1",
    "read_segments_error2",
    "read_segments_error3",
    "read_segments_error4",
    "read_segments_error5",
    "read_segments_error6",
    "rectilinear_die_pin_edge",
    "rectilinear_macro_pin_edge",
    "rectilinear_macro_pin_edge_cugr",
    "region_adjustment",
    "remove_buffers1",
    "remove_buffers2",
    "remove_buffers1_cugr",
    "remove_buffers2_cugr",
    "remove_buffers3_cugr",
    "remove_buffers4_cugr",
    "remove_buffers5_cugr",
    "remove_buffers6_cugr",
    "remove_buffers3",
    "remove_buffers7",
    "remove_buffers8",
    "remove_buffers9",
    "repair_antennas1",
    "repair_antennas2",
    "repair_antennas2_cugr",
    "repair_antennas3",
    "repair_antennas4",
    "repair_antennas4_cugr",
    "repair_antennas_adjacent_jumpers",
    "repair_antennas_error1",
    "repair_antennas_error2",
    "repair_antennas_jumper_capacity_cugr",
    "repair_antennas_only_diodes",
    "repair_antennas_only_diodes_cugr",
    "repair_antennas_only_jumpers",
    "repair_antennas_only_jumpers_cugr",
    "repair_antennas_post_drt",
    "repair_antennas_post_drt_above_max_layer_cugr",
    "repair_antennas_post_drt_below_min_cugr",
    "repair_antennas_post_drt_cugr",
    "repair_antennas_post_drt_relief_cugr",
    "repair_antennas_post_drt_relief_ndr_cugr",
    "repair_antennas_post_drt_reroute_cugr",
    "repair_antennas_allow_congestion",
    "repair_antennas_cugr",
    "repair_antennas_from_odb",
    "repair_antennas_hier",
    "repair_antennas_hier_names",
    "repair_antennas_from_odb_cugr",
    "repair_antennas_odb_roundtrip",
    "report_wire_length1",
    "report_wire_length2",
    "report_wire_length3",
    "report_wire_length4",
    "report_wire_length5",
    "report_wire_length6",
    "report_wire_length7",
    "report_wire_length8",
    "resistance_aware_asap7_cong_cugr",
    "resistance_aware_asap7_cugr",
    "resistance_aware_asap7_fr",
    "resistance_aware_cugr",
    "resistance_aware_highres_cugr",
    "report_congestion1",
    "report_congestion_cugr",
    "report_net_detours1",
    "report_net_detours2",
    "report_net_detours2_cugr",
    "report_net_detours3",
    "report_net_detours4_cugr",
    "res_aware_nets_percentage",
    "set_nets_to_route1",
    "set_nets_to_route1_cugr",
    "silence",
    "single_row",
    "skip_large_fanout1",
    "skip_large_fanout1_cugr",
    "soft_ndr_4w_6s",
    "soft_ndr_4w_6s_cugr",
    "soft_ndr_escalation",
    "top_level_term1",
    "top_level_term2",
    "top_level_term3",
    "tracks1",
    "tracks2",
    "tracks3",
    "unplaced_inst",
    "upper_layer_net",
    "via_geometry_cugr",
    "via_multirect_cugr",
    "via_priority_cugr",
    "write_segments1",
    "write_segments2",
]

filegroup(
    name = "test_resources",
    # overly broad glob, could be refined later, but
    # symlinks are cheap and OpenROAD binary changes, the common
    # use case is that all tests have to be re-run.
    srcs = glob(
        ["**/*"],
        exclude = [
            test + "." + ext
            for test in TESTS
            for ext in [
                "tcl",
                "py",
            ]
        ],
    ),
)

[regression_test(
    name = test_name,
    data = [":test_resources"],
) for test_name in TESTS]

regression_test(
    name = "snapshot_batched_bus_route",
    check_log = False,
    check_passfail = True,
    data = [
        "bus_route.tcl",
        ":test_resources",
    ],
)

regression_test(
    name = "snapshot_batched_incremental_state",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "snapshot_batched_smoke",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "snapshot_batched_single_thread_smoke",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "resistance_aware_asap7_fr_threads",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "load_guides_threads",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "critical_nets_percentage_cugr_threads",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "thread_count_reports",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_acceptance_is_recorded",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "route_around_cutout",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "incremental_partial",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congested_routes_are_reported",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "estimate_parasitics_droute_guides",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_markers_cugr",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_report_file_cugr",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_only",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_only_guides",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_only_reset",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

regression_test(
    name = "congestion_only_ndr",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
)

cc_test(
    name = "TestOverflow",
    size = "small",
    srcs = ["cpp/TestOverflow.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:abstract-fastroute",
        "//openroad/grt:fastroute",
        "//openroad/odb/src/db",
        "//openroad/stt",
        "//openroad/tst:db_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestGraph2D",
    size = "small",
    srcs = ["cpp/TestGraph2D.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:abstract-fastroute",
        "//openroad/grt:fastroute",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestCongestionNets",
    size = "small",
    srcs = ["cpp/TestCongestionNets.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:fastroute",
        "//openroad/odb/src/db",
        "//openroad/stt",
        "//openroad/tst:db_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestGCellUsage",
    size = "small",
    srcs = ["cpp/TestGCellUsage.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:fastroute",
        "//openroad/odb/src/db",
        "//openroad/stt",
        "//openroad/tst:db_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestGuideRestore",
    size = "small",
    srcs = ["cpp/TestGuideRestore.cpp"],
    data = [
        "gcd.def",
        "remove_buffers1.def",
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/ant",
        "//openroad/dbSta",
        "//openroad/dpl",
        "//openroad/grt",
        "//openroad/grt:groute",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/stt",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestMaze2DScratch",
    size = "small",
    srcs = ["cpp/TestMaze2DScratch.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:fastroute",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestMaze3D",
    size = "small",
    srcs = ["cpp/TestMaze3D.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:abstract-fastroute",
        "//openroad/grt:fastroute",
        "//openroad/grt:groute",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestResistanceMode",
    size = "small",
    srcs = ["cpp/TestResistanceMode.cpp"],
    deps = [
        "//openroad/grt",
        "//openroad/grt:abstract-fastroute",
        "//openroad/grt:fastroute",
        "//openroad/odb/src/db",
        "//openroad/stt",
        "//openroad/tst",
        "//openroad/tst:physical_builder",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestRoutingCongestion",
    size = "small",
    srcs = ["cpp/TestRoutingCongestion.cpp"],
    data = [":test_resources"],
    deps = [
        "//openroad/dbSta",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:integrated_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "TestGlobalRouter",
    size = "small",
    srcs = ["cpp/TestGlobalRouter.cpp"],
    data = [":test_resources"],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:integrated_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

man_tcl_check_test(
    name = "grt_man_tcl_check",
    module = "grt",
)

readme_msgs_check_test(
    name = "grt_readme_msgs_check",
    data = [
        "//openroad/grt:doc_files",
        "//openroad/grt:messages_txt",
    ],
    visibility = ["//visibility:public"],
)
