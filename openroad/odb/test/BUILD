load("@rules_python//python:defs.bzl", "py_library", "py_test")
load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")

# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2022-2025, The OpenROAD Authors

load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")
load("//test:regression.bzl", "doc_check_test", "regression_test")

package(features = ["layering_check"])

py_library(
    name = "helper",
    srcs = [
        "helper.py",
    ],
    imports = ["."],
)

py_library(
    name = "odbUnitTest",
    srcs = [
        "odbUnitTest.py",
    ],
    imports = ["."],
)

py_test(
    name = "test_block",
    srcs = [
        "test_block.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_bterm",
    srcs = [
        "test_bterm.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_destroy",
    srcs = [
        "test_destroy.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_group",
    srcs = [
        "test_group.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_inst",
    srcs = [
        "test_inst.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_iterm",
    srcs = [
        "test_iterm.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_module",
    srcs = [
        "test_module.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_net",
    srcs = [
        "test_net.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

py_test(
    name = "test_wire_codec",
    srcs = [
        "test_wire_codec.py",
    ],
    tags = ["py"],
    deps = [
        ":helper",
        ":odbUnitTest",
        "//openroad/odb:odb_py",
        "//python/openroad:openroadpy",
    ],
)

COMPULSORY_TESTS = [
    "abstract_origin",
    "abstract_polygon",
    "abstract_polygon_no_overlap",
    "abstract_lef_detailed",
    "abstract_lef_symmetry_odd_center",
    "abstract_lef_symmetry_single_track",
    "abstract_lef_symmetry_unalignable_pins",
    "all_pins_placed1",
    "all_pins_placed2",
    "bterm_hier_create",
    "check_3dblox",
    "check_modnet_pin_order",
    "check_routing_tracks",
    "create_blockage",
    "create_obstruction",
    "create_sboxes",
    "def_dup_net",
    "def_parser",
    "dont_touch",
    "dump_netlists",
    "dump_netlists_withfill",
    "dump_nets",
    "dump_via_rules",
    "dump_vias",
    "edit_def",
    "edit_via_params",
    "floorplan_initialize",
    "floorplan_initialize2",
    "floorplan_initialize3",
    "gcd_abstract_lef",
    "gcd_abstract_lef_with_power",
    "gcd_abstract_lef_via_only_layer",
    "gcd_def_access",
    "gcd_pdn_def_access",
    "import_package",
    "lef58_backside_bridge",
    "lef_data_access",
    "lef_mask",
    "link_hier_module1",
    "multi_tech",
    "ndr",
    "polygon",
    "read_abstract_lef",
    "read_3dbv",
    "read_3dbx",
    "read_db",
    "read_db_modnet_pin_order",
    "read_def",
    "read_def_units_not_divisor",
    "read_def_virtual",
    "read_def58",
    "read_lef",
    "read_lef_dup_macro",
    "read_lef_minwidth_wrongdirection",
    "read_lef_polygon_spacing",
    "read_zipped",
    "replace_hier_mod1",
    "replace_hier_mod2",
    "replace_hier_mod3",
    "replace_hier_mod4",
    "replace_hier_mod5",
    "replace_hier_mod6",
    "replace_hier_mod_report_checks",
    "rounding",
    "row_no_step",
    "row_settings",
    "row_site_overlap",
    "set_halo",
    "sky130hd_multi_patterned",
    "smash_vias",
    "transform",
    "wire_encoder",
    "write_cdl",
    "write_3dbv",
    "write_3dbx",
    "write_def58",
    "write_def58_gzip",
    "write_def_mask",
    "write_def_rect_mask",
    "write_lef_and_def",
    "write_lef_obs_spacing",
    "write_lef_polygon",
    "write_macro_placement",
]

PASSFAIL_TESTS = [
    # pass-fail
    "read_3dbv_fail",
    "read_3dbx_fail",
    "read_def_virtual_invalid",
    "test_block",
    "test_bterm",
    "test_destroy",
    "test_group",
    "test_inst",
    "test_iterm",
    "test_module",
    "test_net",
    "test_tcl_handles",
    "test_wire_codec",
]

ALL_TESTS = COMPULSORY_TESTS + PASSFAIL_TESTS

filegroup(
    name = "regression_resources",
    # Dependencies could be specified more narrowly per test case,
    # but at least it is not a glob of everything and there are
    # per test glob patterns below.
    srcs = [
        "Nangate45/Nangate45.lef",
        "Nangate45/Nangate45.pdn.tcl",
        "Nangate45/Nangate45.rc",
        "Nangate45/Nangate45.rcx_rules",
        "Nangate45/Nangate45.tracks",
        "Nangate45/Nangate45.vars",
        "Nangate45/Nangate45_fast.lib",
        "Nangate45/Nangate45_lvt.lef",
        "Nangate45/Nangate45_lvt.lib",
        "Nangate45/Nangate45_slow.lib",
        "Nangate45/Nangate45_stdcell.lef",
        "Nangate45/Nangate45_tech.lef",
        "Nangate45/Nangate45_typ.lib",
        "Nangate45/fake_bumps.lef",
        "Nangate45/fake_macros.lef",
        "Nangate45/fake_macros.lib",
        "Nangate45/fakeram45.cfg",
        "Nangate45/fakeram45_1024x32.lef",
        "Nangate45/fakeram45_1024x32.lib",
        "Nangate45/fakeram45_256x16.lef",
        "Nangate45/fakeram45_256x16.lib",
        "Nangate45/fakeram45_512x64.lef",
        "Nangate45/fakeram45_512x64.lib",
        "Nangate45/fakeram45_64x32.lef",
        "Nangate45/fakeram45_64x32.lib",
        "Nangate45/fakeram45_64x7.lef",
        "Nangate45/fakeram45_64x7.lib",
        "Nangate45/fakeram45_64x96.lef",
        "Nangate45/fakeram45_64x96.lib",
        "Nangate45/work_around_yosys/cells.v",
        "NangateOpenCellLibrary.cdl",
        "data/ICEWall/dummy_pads.lef",
        "data/ICEWall/octilinear.def",
        "data/design.def",
        "data/design.def.gz",
        "data/design.odb",
        "data/design58.def",
        "data/example.3dbv",
        "data/example.3dbx",
        "data/example.bmap",
        "data/example1.bmap",
        "data/example2.bmap",
        "data/example3.bmap",
        "data/example4.bmap",
        "data/example_no_coords.3dbv",
        "data/example_polygon.3dbv",
        "data/floorplan_initialize.def",
        "data/floorplan_initialize.v",
        "data/floorplan_initialize2.def",
        "data/floorplan_initialize2.v",
        "data/gcd/floorplan.def",
        "data/gcd/gcd.def",
        "data/gcd/gcd_nangate45_route.def",
        "data/gcd/gcd_nangate45_route_via_only_layer.def",
        "data/gcd/gcd_nangate45_route_with_power_pins.def",
        "data/gcd/gcd_pdn.def",
        "data/gscl45nm.lef",
        "data/gscl45nm.lef.gz",
        "data/gscl45nm_ext_macros.lef",
        "data/gscl45nm_polygon.lef",
        "data/lef58_antennagateplusdiff.lef",
        "data/lef58_celledgespacing_numeric.lef",
        "data/lef58_implant_rules.lef",
        "data/lef58_macro_edgetype_numeric.lef",
        "data/lef58_minwidth_wrongdirection.lef",
        "data/lef58_mustjoinallports.lef",
        "data/lef58_rectonly_exceptvia.lef",
        "data/lef58_spacingtable_prl_multi.lef",
        "data/lef58_voltagespacing_multi.lef",
        "data/lef58class_gscl45nm.lef",
        "data/lef_dup_macro.lef",
        "data/mask.lef",
        "data/modnet_pin_order_old.odb",
        "data/ndr.def",
        "data/parser_test.def",
        "data/path_assertions.3dbx",
        "data/rect_mask.def",
        "data/rounding.def",
        "data/row_no_step.def",
        "data/sky130_fd_sc_hd__inv_1.gds",
        "data/sky130hd_multi_patterned.def",
        "data/virtual_route.def",
        "data/virtual_route_invalid.def",
        "data/write_def_mask.def",
        "data/write_def_mask.lef",
        "dump_netlists.tcl",
        "dump_netlists_withfill.tcl",
        "fake_macros.def",
        "gcd_adder.v",
        "gcd_adder2.v",
        "gcd_adder4.v",
        "gcd_adder5.v",
        "helper.tcl",
        "helpers.tcl",
        "link_hier_module1.v",
        "replace_hier_mod1.v",
        "replace_hier_mod6.v",
        "replace_hier_mod_undo.tcl",
        "replace_hier_mod_undo2.tcl",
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
    visibility = ["//visibility:public"],
)

# Hierarchical Verilog reused as corpus input by
# //openroad/dbSta/test:dbsta_hier_conformance.
filegroup(
    name = "hier_corpus_netlists",
    srcs = ["replace_hier_mod1.v"],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "design_odb_data",
    srcs = ["data/design.odb"],
    visibility = ["//visibility:public"],
)

[
    filegroup(
        name = test_name + "_resources",
        srcs = [
            ":regression_resources",
            "//openroad/odb/test/data/sky130hd:lef-test-data",
        ] + glob(
            [
                test_name + ".*",
            ],
        ) + {
            "abstract_lef_symmetry_odd_center": [
                "asap7/asap7_tech_1x_201209.lef",
            ],
            "abstract_lef_symmetry_single_track": [
                "asap7/asap7_tech_1x_201209.lef",
            ],
            "abstract_lef_symmetry_unalignable_pins": [
                "asap7/asap7_tech_1x_201209.lef",
            ],
            "abstract_polygon": [
                "abstract_polygon_bloat.lefok",
            ],
            "abstract_polygon_no_overlap": [
                "abstract_polygon.def",
                "abstract_polygon_no_overlap_bloat.lefok",
            ],
            "all_pins_placed1": [
                "floorplan_initialize3.def",
            ],
            "create_obstruction": [
                "create_blockage.def",
            ],
            "dump_netlists": [
                "dump_netlists_cdl.ok",
            ],
            "dump_netlists_withfill": [
                "dump_netlists_withfill_cdl.ok",
            ],
            "read_abstract_lef": [
                "gcd_abstract_lef.lefok",
            ],
            "replace_hier_mod4": [
                "gcd_abstract_lef.lefok",
            ],
            "write_cdl": [
                "write_cdl_escaped.cdl",
            ],
        }.get(
            test_name,
            [],
        ),
    )
    for test_name in ALL_TESTS
]

[
    regression_test(
        name = test_name,
        check_log = False if test_name in PASSFAIL_TESTS else True,
        check_passfail = True if test_name in PASSFAIL_TESTS else False,
        data = [":" + test_name + "_resources"],
        visibility = ["//visibility:public"],
    )
    for test_name in ALL_TESTS
]

man_tcl_check_test(
    name = "odb_man_tcl_check",
    module = "odb",
)

readme_msgs_check_test(
    name = "odb_readme_msgs_check",
    data = [
        "//openroad/odb:doc_files",
        "//openroad/odb:messages_txt",
    ],
    visibility = ["//visibility:public"],
)

doc_check_test(
    name = "odb_messages_txt_check",
    check_log = False,
    data = ["//openroad/odb:messages_txt"],
)

test_suite(
    name = "cpp_tests",
    tests = [
        "//openroad/odb/test/cpp:Test3DBloxChecker",
        "//openroad/odb/test/cpp:Test3DBloxParser",
        "//openroad/odb/test/cpp:Test3DBloxVerilogWriter",
        "//openroad/odb/test/cpp:TestAbstractLef",
        "//openroad/odb/test/cpp:TestAccessPoint",
        "//openroad/odb/test/cpp:TestCallBacks",
        "//openroad/odb/test/cpp:TestChips",
        "//openroad/odb/test/cpp:TestDbStream",
        "//openroad/odb/test/cpp:TestDbWire",
        "//openroad/odb/test/cpp:TestGCellGrid",
        "//openroad/odb/test/cpp:TestGDSIn",
        "//openroad/odb/test/cpp:TestGeom",
        "//openroad/odb/test/cpp:TestGroup",
        "//openroad/odb/test/cpp:TestGuide",
        "//openroad/odb/test/cpp:TestJournal",
        "//openroad/odb/test/cpp:TestLef58Properties",
        "//openroad/odb/test/cpp:TestLefDefUnusedCallbacks",
        "//openroad/odb/test/cpp:TestLefIn",
        "//openroad/odb/test/cpp:TestMaster",
        "//openroad/odb/test/cpp:TestModule",
        "//openroad/odb/test/cpp:TestNetTrack",
        "//openroad/odb/test/cpp:TestObjectType",
        "//openroad/odb/test/cpp:TestPolygonalFloorplan",
        "//openroad/odb/test/cpp:TestShapeDestroy",
        "//openroad/odb/test/cpp:TestSwapMaster",
        "//openroad/odb/test/cpp:TestSwapMasterLeaf",
        "//openroad/odb/test/cpp:TestSwapMasterUnusedPort",
        "//openroad/odb/test/cpp:TestWriteReadDbHier",
    ],
)

# Standalone odbtcl shell (//openroad/odb/src/swig:odbtcl). Runs the scripts from
# the old test/regression-tcl.sh that still pass; the others use an old
# read_def signature or data that is no longer in the tree.
ODBTCL_SCRIPTS = [
    "tcl/01-import_package_test.tcl",
    "tcl/02-read_lef_test.tcl",
    "tcl/03-dump_via_rules_test.tcl",
    "tcl/04-dump_vias_test.tcl",
    "tcl/19-polygon_test.tcl",
]

sh_test(
    name = "odbtcl_test",
    size = "small",
    srcs = ["odbtcl_test.sh"],
    args = ["$(rootpath //openroad/odb/src/swig:odbtcl)"] +
           ["$(rootpath %s)" % script for script in ODBTCL_SCRIPTS],
    data = ODBTCL_SCRIPTS + [
        "data/gscl45nm.lef",
        "tcl/test_helpers.tcl",
        "//openroad/odb/src/swig:odbtcl",
    ],
)
